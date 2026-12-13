#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include <webp/decode.h>
#include <webp/demux.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

void ExtractWebPIccAndExif(std::span<const uint8_t> data, qv::core::PixelFrame& frame) noexcept {
    WebPData wp_data{data.data(), data.size()};
    WebPDemuxer* demux = WebPDemux(&wp_data);
    if (!demux) return;

    WebPChunkIterator iter{};
    if (WebPDemuxGetChunk(demux, "ICCP", 1, &iter)) {
        if (iter.chunk.bytes && iter.chunk.size >= 128u &&
            iter.chunk.size <= 4u * 1024u * 1024u &&
            std::memcmp(iter.chunk.bytes + 36, "acsp", 4) == 0) {
            auto* buf = qv::core::AllocFrameBytes(iter.chunk.size);
            if (buf) {
                std::memcpy(buf, iter.chunk.bytes, iter.chunk.size);
                frame.owned_icc_buf = buf;
                frame.color.icc_bytes = buf;
                frame.color.icc_size = static_cast<uint32_t>(iter.chunk.size);
                frame.color.icc_hash64 = internal::Fnv1a64(std::span<const uint8_t>(buf, iter.chunk.size));
            }
        }
        WebPDemuxReleaseChunkIterator(&iter);
    }

    if (WebPDemuxGetChunk(demux, "EXIF", 1, &iter)) {
        if (iter.chunk.bytes && iter.chunk.size >= 14u) {
            ExifData exif{};
            std::span<const uint8_t> raw(iter.chunk.bytes, iter.chunk.size);
            if (ParseExifSegment(raw, exif) && exif.valid) {
                frame.exif_orientation = exif.orientation;
            }
        }
        WebPDemuxReleaseChunkIterator(&iter);
    }

    WebPDemuxDelete(demux);
}

class WebPDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "libwebp"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::WebP) return false;
        const FastHeaderProbe fast = ProbeImageHeaderFast(src, ext_utf8);
        out_info = ProbeInfo{};
        out_info.format = FormatKind::WebP;
        out_info.format_name = "WebP";
        out_info.width = fast.width;
        out_info.height = fast.height;
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) {
            return std::unexpected(DecodeError::Cancelled);
        }

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned_bytes;
        if (src.Size() > internal::kMaxInMemorySourceBytes) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        if (!internal::LoadSourceBytesBounded(src, internal::kMaxInMemorySourceBytes, data, owned_bytes) || data.size() < 16u) {
            return std::unexpected(DecodeError::CorruptData);
        }

        WebPDecoderConfig config{};
        if (!WebPInitDecoderConfig(&config)) {
            return std::unexpected(DecodeError::OutOfMemory);
        }
        if (WebPGetFeatures(data.data(), data.size(), &config.input) != VP8_STATUS_OK) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (config.input.width <= 0 || config.input.height <= 0) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const uint32_t src_w = static_cast<uint32_t>(config.input.width);
        const uint32_t src_h = static_cast<uint32_t>(config.input.height);
        if (internal::ExceedsFrameBudget(src_w, src_h, 4u, req)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        uint32_t dst_w = src_w;
        uint32_t dst_h = src_h;

        if (req.target_max_edge > 0u && (src_w > req.target_max_edge || src_h > req.target_max_edge)) {
            if (src_w >= src_h) {
                dst_w = req.target_max_edge;
                dst_h = std::max<uint32_t>(
                    1u, static_cast<uint32_t>((static_cast<uint64_t>(src_h) * req.target_max_edge) / src_w));
            } else {
                dst_h = req.target_max_edge;
                dst_w = std::max<uint32_t>(
                    1u, static_cast<uint32_t>((static_cast<uint64_t>(src_w) * req.target_max_edge) / src_h));
            }
            config.options.use_scaling = 1;
            config.options.scaled_width = static_cast<int>(dst_w);
            config.options.scaled_height = static_cast<int>(dst_h);
        }
        if (internal::ExceedsFrameBudget(dst_w, dst_h, 4u, req)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        // MODE_BGRA is Straight Alpha (non-premultiplied) in libwebp (MODE_bgrA is premultiplied).
        const uint32_t stride = dst_w * 4u;
        const size_t total_bytes = static_cast<size_t>(stride) * static_cast<size_t>(dst_h);
        auto* mem = qv::core::AllocFrameBytes(total_bytes);
        if (!mem) return std::unexpected(DecodeError::OutOfMemory);

        VP8StatusCode rc = VP8_STATUS_OK;
        if (config.input.has_animation != 0) {
            std::memset(mem, 0, total_bytes);
            WebPData wp_data{data.data(), data.size()};
            WebPDemuxer* demux = WebPDemux(&wp_data);
            if (!demux) {
                qv::core::FreeFrameBytes(nullptr, mem);
                return std::unexpected(DecodeError::CorruptData);
            }
            WebPIterator fiter{};
            if (!WebPDemuxGetFrame(demux, 1, &fiter)) {
                WebPDemuxDelete(demux);
                qv::core::FreeFrameBytes(nullptr, mem);
                return std::unexpected(DecodeError::CorruptData);
            }

            WebPDecoderConfig fcfg{};
            if (!WebPInitDecoderConfig(&fcfg)) {
                WebPDemuxReleaseIterator(&fiter);
                WebPDemuxDelete(demux);
                qv::core::FreeFrameBytes(nullptr, mem);
                return std::unexpected(DecodeError::OutOfMemory);
            }
            fcfg.output.colorspace = MODE_BGRA;
            fcfg.output.is_external_memory = 1;

            if (config.options.use_scaling != 0 ||
                (fiter.x_offset == 0 && fiter.y_offset == 0 &&
                 static_cast<uint32_t>(fiter.width) == src_w &&
                 static_cast<uint32_t>(fiter.height) == src_h)) {
                fcfg.options.use_scaling = config.options.use_scaling;
                fcfg.options.scaled_width = config.options.scaled_width;
                fcfg.options.scaled_height = config.options.scaled_height;
                fcfg.output.u.RGBA.rgba = mem;
                fcfg.output.u.RGBA.stride = static_cast<int>(stride);
                fcfg.output.u.RGBA.size = total_bytes;
            } else {
                const uint32_t fx = static_cast<uint32_t>(std::max(0, fiter.x_offset));
                const uint32_t fy = static_cast<uint32_t>(std::max(0, fiter.y_offset));
                if (fx >= dst_w || fy >= dst_h) {
                    WebPDemuxReleaseIterator(&fiter);
                    WebPDemuxDelete(demux);
                    qv::core::FreeFrameBytes(nullptr, mem);
                    return std::unexpected(DecodeError::CorruptData);
                }
                const size_t sub_off = static_cast<size_t>(fy) * stride + static_cast<size_t>(fx) * 4u;
                fcfg.output.u.RGBA.rgba = mem + sub_off;
                fcfg.output.u.RGBA.stride = static_cast<int>(stride);
                fcfg.output.u.RGBA.size = total_bytes - sub_off;
            }

            rc = WebPDecode(fiter.fragment.bytes, fiter.fragment.size, &fcfg);
            WebPFreeDecBuffer(&fcfg.output);
            WebPDemuxReleaseIterator(&fiter);
            WebPDemuxDelete(demux);
        } else {
            config.output.colorspace = MODE_BGRA;
            config.output.u.RGBA.rgba = mem;
            config.output.u.RGBA.stride = static_cast<int>(stride);
            config.output.u.RGBA.size = total_bytes;
            config.output.is_external_memory = 1;
            rc = WebPDecode(data.data(), data.size(), &config);
            WebPFreeDecBuffer(&config.output);
        }

        if (rc != VP8_STATUS_OK) {
            qv::core::FreeFrameBytes(nullptr, mem);
            return std::unexpected(DecodeError::CorruptData);
        }

        qv::core::PixelFrame frame{};
        frame.width = dst_w;
        frame.height = dst_h;
        frame.source_width = src_w;
        frame.source_height = src_h;
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0].ptr = mem;
        frame.planes[0].width = dst_w;
        frame.planes[0].height = dst_h;
        frame.planes[0].stride = stride;
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = total_bytes;
        frame.color.nominal_bits = 8;
        frame.color.has_alpha = (config.input.has_alpha != 0);
        frame.color.is_premultiplied = false;

        ExtractWebPIccAndExif(data, frame);
        return frame;
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (req.dst_width == 0u || req.dst_height == 0u) return std::unexpected(DecodeError::CorruptData);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned_bytes;
        if (src.Size() > internal::kMaxInMemorySourceBytes) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        if (!internal::LoadSourceBytesBounded(src, internal::kMaxInMemorySourceBytes, data, owned_bytes) || data.size() < 16u) {
            return std::unexpected(DecodeError::CorruptData);
        }

        WebPDecoderConfig config{};
        if (!WebPInitDecoderConfig(&config)) return std::unexpected(DecodeError::OutOfMemory);
        if (WebPGetFeatures(data.data(), data.size(), &config.input) != VP8_STATUS_OK ||
            config.input.width <= 0 || config.input.height <= 0 || config.input.has_animation != 0) {
            return std::unexpected(DecodeError::Declined);
        }

        const uint32_t src_w = static_cast<uint32_t>(config.input.width);
        const uint32_t src_h = static_cast<uint32_t>(config.input.height);
        if (internal::ExceedsRegionBudget(src_w, src_h, req.dst_width, req.dst_height, 16384u)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        const float l = std::clamp(req.norm_rect[0], 0.0f, 1.0f);
        const float t = std::clamp(req.norm_rect[1], 0.0f, 1.0f);
        const float r = std::clamp(req.norm_rect[2], l, 1.0f);
        const float b = std::clamp(req.norm_rect[3], t, 1.0f);
        const uint32_t cx = std::min(src_w - 1u, static_cast<uint32_t>(l * src_w));
        const uint32_t cy = std::min(src_h - 1u, static_cast<uint32_t>(t * src_h));
        const uint32_t cx1 = std::max(cx + 1u, std::min(src_w, static_cast<uint32_t>(r * src_w + 0.999f)));
        const uint32_t cy1 = std::max(cy + 1u, std::min(src_h, static_cast<uint32_t>(b * src_h + 0.999f)));

        config.options.use_cropping = 1;
        config.options.crop_left = static_cast<int>(cx);
        config.options.crop_top = static_cast<int>(cy);
        config.options.crop_width = static_cast<int>(cx1 - cx);
        config.options.crop_height = static_cast<int>(cy1 - cy);
        config.options.use_scaling = 1;
        config.options.scaled_width = static_cast<int>(req.dst_width);
        config.options.scaled_height = static_cast<int>(req.dst_height);
        config.options.no_fancy_upsampling = 1;

        const uint32_t stride = req.dst_width * 4u;
        const size_t total_bytes = static_cast<size_t>(stride) * req.dst_height;
        auto* mem = qv::core::AllocFrameBytes(total_bytes);
        if (!mem) return std::unexpected(DecodeError::OutOfMemory);

        config.output.colorspace = MODE_BGRA;
        config.output.u.RGBA.rgba = mem;
        config.output.u.RGBA.stride = static_cast<int>(stride);
        config.output.u.RGBA.size = total_bytes;
        config.output.is_external_memory = 1;

        const VP8StatusCode rc = WebPDecode(data.data(), data.size(), &config);
        WebPFreeDecBuffer(&config.output);
        if (rc != VP8_STATUS_OK) {
            qv::core::FreeFrameBytes(nullptr, mem);
            return std::unexpected(DecodeError::CorruptData);
        }

        qv::core::PixelFrame frame{};
        frame.width = req.dst_width;
        frame.height = req.dst_height;
        frame.source_width = src_w;
        frame.source_height = src_h;
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {mem, req.dst_width, req.dst_height, stride};
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = total_bytes;
        frame.color.nominal_bits = 8;
        frame.color.has_alpha = (config.input.has_alpha != 0);
        frame.color.is_premultiplied = false;
        return frame;
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateWebPDecoder() {
    return std::make_unique<WebPDecoder>();
}

} // namespace qv::codecs
