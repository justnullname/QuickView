#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <libraw/libraw.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace qv::codecs {

namespace {

// Hard memory cap when reading non-MMF byte sources into memory (prevents OOM).
constexpr uint64_t kMaxRawMemoryBytes = 256ull * 1024ull * 1024ull;

class SliceSource final : public qv::core::IByteSource {
public:
    explicit SliceSource(std::span<const uint8_t> s) : s_(s) {}
    uint64_t Size() const noexcept override { return s_.size(); }
    bool IsMapped() const noexcept override { return true; }
    std::span<const uint8_t> MappedView() const noexcept override { return s_; }
    size_t ReadAt(uint64_t o, std::span<uint8_t> d) noexcept override {
        if (o >= s_.size()) return 0;
        const size_t n = std::min<size_t>(d.size(), static_cast<size_t>(s_.size() - o));
        std::memcpy(d.data(), s_.data() + o, n);
        return n;
    }
private:
    std::span<const uint8_t> s_;
};

uint8_t LibRawFlipToExifOrientation(int flip) noexcept {
    switch (flip) {
        case 0: return 1u;
        case 3: return 3u;
        case 5: return 8u;
        case 6: return 6u;
        default: return 1u;
    }
}

std::expected<qv::core::PixelFrame, DecodeError> ExtractEmbeddedRawPreview(
    LibRaw& raw, uint32_t src_w, uint32_t src_h, uint8_t exif_ori, const DecodeRequest& req) {
    if (raw.unpack_thumb() != LIBRAW_SUCCESS) {
        return std::unexpected(DecodeError::UnsupportedFormat);
    }

    int err = 0;
    libraw_processed_image_t* img = raw.dcraw_make_mem_thumb(&err);
    if (!img || err != LIBRAW_SUCCESS) {
        if (img) LibRaw::dcraw_clear_mem(img);
        return std::unexpected(DecodeError::CorruptData);
    }
    struct ThumbGuard {
        libraw_processed_image_t* p;
        ~ThumbGuard() { if (p) LibRaw::dcraw_clear_mem(p); }
    } guard{img};

    if (img->type == LIBRAW_IMAGE_JPEG) {
        SliceSource js(std::span<const uint8_t>(img->data, img->data_size));
        auto jdec = CreateJpegDecoder();
        DecodeRequest jreq = req;
        jreq.allow_yuv_output = false;
        auto jf = jdec->Decode(js, jreq);
        if (!jf.has_value()) return jf;
        if (jf->exif_orientation <= 1u && exif_ori >= 2u && exif_ori <= 8u) {
            jf->exif_orientation = exif_ori;
        }
        if (src_w > 0u && src_h > 0u) {
            jf->source_width = src_w;
            jf->source_height = src_h;
        }
        return jf;
    }

    if (img->type == LIBRAW_IMAGE_BITMAP && img->colors == 3u && img->bits == 8u &&
        img->width > 0u && img->height > 0u) {
        const uint32_t w = img->width;
        const uint32_t h = img->height;
        const size_t expected = static_cast<size_t>(w) * h * 3u;
        if (img->data_size < expected) return std::unexpected(DecodeError::CorruptData);

        const uint32_t stride = w * 4u;
        const size_t out_bytes = static_cast<size_t>(stride) * h;
        uint8_t* out_mem = qv::core::AllocFrameBytes(out_bytes);
        if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);

        for (uint32_t y = 0; y < h; ++y) {
            simd::ConvertRgb24ToBgraRow(
                img->data + static_cast<size_t>(y) * w * 3u,
                out_mem + static_cast<size_t>(y) * stride, w);
        }

        qv::core::PixelFrame frame{};
        frame.width = w;
        frame.height = h;
        frame.source_width = (src_w > 0u) ? src_w : w;
        frame.source_height = (src_h > 0u) ? src_h : h;
        frame.exif_orientation = exif_ori;
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {out_mem, w, h, stride};
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = out_bytes;
        frame.color.nominal_bits = 8u;
        frame.color.has_alpha = false;
        frame.color.is_premultiplied = false;
        return frame;
    }

    return std::unexpected(DecodeError::UnsupportedFormat);
}

class RawDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "LibRaw"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::Raw) return false;
        out_info = ProbeInfo{};
        out_info.format = FormatKind::Raw;
        out_info.format_name = "RAW";
        out_info.has_embedded_preview = true;

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, kMaxRawMemoryBytes, data, owned)) return true;

        // Heap-allocated LibRaw prevents worker thread stack overflow (Audit 02 #5).
        auto raw = std::make_unique<LibRaw>();
        if (raw->open_buffer(data.data(), data.size()) == LIBRAW_SUCCESS) {
            out_info.width = raw->imgdata.sizes.width;
            out_info.height = raw->imgdata.sizes.height;
            out_info.exif_orientation = LibRawFlipToExifOrientation(raw->imgdata.sizes.flip);
            out_info.has_embedded_preview = (raw->imgdata.thumbnail.tlength > 0u);
        }
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, kMaxRawMemoryBytes, data, owned)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        // Heap-allocated LibRaw context (Audit 02 #5).
        auto raw = std::make_unique<LibRaw>();
        if (raw->open_buffer(data.data(), data.size()) != LIBRAW_SUCCESS) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const uint32_t src_w = raw->imgdata.sizes.width;
        const uint32_t src_h = raw->imgdata.sizes.height;
        const uint8_t exif_ori = LibRawFlipToExifOrientation(raw->imgdata.sizes.flip);

        // Audit 02 #5: Thumbnail path MUST ONLY extract embedded preview, NEVER demosaic.
        if (req.is_thumbnail) {
            if (raw->imgdata.thumbnail.tlength == 0u) {
                return std::unexpected(DecodeError::UnsupportedFormat);
            }
            return ExtractEmbeddedRawPreview(*raw, src_w, src_h, exif_ori, req);
        }

        // Main viewport default: prefer embedded preview unless force_full_raw is explicitly set.
        if (!req.force_full_raw && raw->imgdata.thumbnail.tlength > 0u) {
            auto prev = ExtractEmbeddedRawPreview(*raw, src_w, src_h, exif_ori, req);
            if (prev.has_value()) return prev;
        }

        // Demosaic path: half-size linear fallback if no preview, or full-size when forced.
        raw->imgdata.params.use_camera_wb = 1;
        raw->imgdata.params.output_color = 1; // sRGB
        raw->imgdata.params.output_bps = 8;
        raw->imgdata.params.user_flip = 0;    // Keep raw orientation for GPU zero-copy rotation
        raw->imgdata.params.half_size = req.force_full_raw ? 0 : 1;
        raw->imgdata.params.user_qual = req.force_full_raw ? 3 : 0;

        if (raw->unpack() != LIBRAW_SUCCESS || raw->dcraw_process() != LIBRAW_SUCCESS) {
            return std::unexpected(DecodeError::CorruptData);
        }

        int err = 0;
        libraw_processed_image_t* img = raw->dcraw_make_mem_image(&err);
        if (!img || err != LIBRAW_SUCCESS || img->type != LIBRAW_IMAGE_BITMAP || img->colors != 3u) {
            if (img) LibRaw::dcraw_clear_mem(img);
            return std::unexpected(DecodeError::CorruptData);
        }
        struct ImgGuard {
            libraw_processed_image_t* p;
            ~ImgGuard() { if (p) LibRaw::dcraw_clear_mem(p); }
        } guard{img};

        const uint32_t w = img->width;
        const uint32_t h = img->height;
        const uint32_t stride = w * 4u;
        const size_t out_bytes = static_cast<size_t>(stride) * h;
        uint8_t* out_mem = qv::core::AllocFrameBytes(out_bytes);
        if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);

        for (uint32_t y = 0; y < h; ++y) {
            simd::ConvertRgb24ToBgraRow(
                img->data + static_cast<size_t>(y) * w * 3u,
                out_mem + static_cast<size_t>(y) * stride, w);
        }

        qv::core::PixelFrame frame{};
        frame.width = w;
        frame.height = h;
        frame.source_width = (src_w > 0u) ? src_w : w;
        frame.source_height = (src_h > 0u) ? src_h : h;
        frame.exif_orientation = exif_ori;
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {out_mem, w, h, stride};
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = out_bytes;
        frame.color.nominal_bits = 8u;
        frame.color.primaries = qv::core::ColorPrimaries::SRGB;
        frame.color.transfer = qv::core::TransferFn::SRGB;
        frame.color.has_alpha = false;
        frame.color.is_premultiplied = false;
        return frame;
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateRawDecoder() {
    return std::make_unique<RawDecoder>();
}

} // namespace qv::codecs
