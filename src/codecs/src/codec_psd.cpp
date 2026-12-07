#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint32_t kMaxPsdEdge = 65536u;
constexpr uint64_t kMaxPsdPixels = 128ull * 1024ull * 1024ull;

uint16_t RdU16BE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t RdU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint64_t RdU64BE(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(RdU32BE(p)) << 32) | RdU32BE(p + 4u);
}

struct PsdHeader {
    bool     is_psb = false;
    uint16_t channels = 0;
    uint32_t height = 0;
    uint32_t width = 0;
    uint16_t depth = 0;
    uint16_t color_mode = 0; // 1 = Grayscale, 3 = RGB
};

bool ParsePsdHeader(std::span<const uint8_t> data, PsdHeader& out) noexcept {
    if (data.size() < 26u || std::memcmp(data.data(), "8BPS", 4) != 0) return false;
    const uint16_t ver = RdU16BE(data.data() + 4u);
    if (ver != 1u && ver != 2u) return false;
    out.is_psb = (ver == 2u);
    out.channels = RdU16BE(data.data() + 12u);
    out.height = RdU32BE(data.data() + 14u);
    out.width = RdU32BE(data.data() + 18u);
    out.depth = RdU16BE(data.data() + 22u);
    out.color_mode = RdU16BE(data.data() + 24u);
    return out.width > 0u && out.height > 0u && out.channels > 0u;
}

struct PsdResources {
    std::span<const uint8_t> icc;
    std::span<const uint8_t> thumb_jpeg;
    bool thumb_is_bgr = false;
};

void ParsePsdImageResources(std::span<const uint8_t> block, PsdResources& out) noexcept {
    size_t pos = 0;
    while (pos + 12u <= block.size()) {
        if (std::memcmp(block.data() + pos, "8BIM", 4) != 0) break;
        const uint16_t res_id = RdU16BE(block.data() + pos + 4u);
        const uint8_t name_len = block[pos + 6u];
        size_t p = pos + 7u + name_len;
        if ((name_len & 1u) == 0u) ++p; // Pascal string padded to even length
        if (p + 4u > block.size()) break;
        const uint32_t res_size = RdU32BE(block.data() + p);
        p += 4u;
        if (res_size > block.size() - p) break;

        if (res_id == 0x040Fu && res_size >= 128u && res_size <= internal::kMaxIccBytes) {
            out.icc = block.subspan(p, res_size);
        } else if ((res_id == 0x040Cu || res_id == 0x0409u) && res_size > 28u) {
            const uint32_t fmt = RdU32BE(block.data() + p);
            if (fmt == 1u) { // kJpegRGB
                const bool is_bgr = (res_id == 0x0409u);
                if (out.thumb_jpeg.empty() || (!is_bgr && out.thumb_is_bgr)) {
                    out.thumb_jpeg = block.subspan(p + 28u, res_size - 28u);
                    out.thumb_is_bgr = is_bgr;
                }
            }
        }
        pos = p + res_size + (res_size & 1u);
    }
}

bool DecodePackBitsRow(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept {
    size_t si = 0;
    size_t di = 0;
    while (si < src_len && di < dst_len) {
        const int8_t n = static_cast<int8_t>(src[si++]);
        if (n >= 0) {
            const size_t cnt = static_cast<size_t>(n) + 1u;
            if (si + cnt > src_len || di + cnt > dst_len) return false;
            std::memcpy(dst + di, src + si, cnt);
            si += cnt;
            di += cnt;
        } else if (n != -128) {
            const size_t cnt = static_cast<size_t>(-static_cast<int>(n)) + 1u;
            if (si >= src_len || di + cnt > dst_len) return false;
            std::memset(dst + di, src[si++], cnt);
            di += cnt;
        }
    }
    return di == dst_len;
}

class PsdDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "NativePSD"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::Psd) return false;
        uint8_t hdr_buf[26]{};
        if (src.ReadAt(0, hdr_buf) < 26u) return false;
        PsdHeader h{};
        if (!ParsePsdHeader(hdr_buf, h)) return false;
        out_info = ProbeInfo{};
        out_info.format = FormatKind::Psd;
        out_info.format_name = h.is_psb ? "PSB" : "PSD";
        out_info.width = h.width;
        out_info.height = h.height;
        out_info.has_embedded_preview = true;
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 512ull * 1024ull * 1024ull, data, owned)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        PsdHeader h{};
        if (!ParsePsdHeader(data, h)) return std::unexpected(DecodeError::CorruptData);
        if (h.width > kMaxPsdEdge || h.height > kMaxPsdEdge) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        // Walk sections: Color Mode Data -> Image Resources -> Layer and Mask -> Image Data.
        size_t pos = 26u;
        if (pos + 4u > data.size()) return std::unexpected(DecodeError::CorruptData);
        const uint32_t color_len = RdU32BE(data.data() + pos);
        pos += 4u;
        if (color_len > data.size() - pos) return std::unexpected(DecodeError::CorruptData);
        pos += color_len;

        if (pos + 4u > data.size()) return std::unexpected(DecodeError::CorruptData);
        const uint32_t res_len = RdU32BE(data.data() + pos);
        pos += 4u;
        if (res_len > data.size() - pos) return std::unexpected(DecodeError::CorruptData);
        PsdResources res{};
        ParsePsdImageResources(data.subspan(pos, res_len), res);
        pos += res_len;

        // Thumbnail fast-path: use embedded 8BIM JPEG preview if present.
        if (req.is_thumbnail && !res.thumb_jpeg.empty()) {
            class SliceSrc final : public qv::core::IByteSource {
            public:
                explicit SliceSrc(std::span<const uint8_t> s) : s_(s) {}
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
            } thumb_src(res.thumb_jpeg);

            auto jdec = CreateJpegDecoder();
            DecodeRequest jreq = req;
            jreq.allow_yuv_output = false;
            auto jf = jdec->Decode(thumb_src, jreq);
            if (jf.has_value()) {
                if (res.thumb_is_bgr && jf->format == qv::core::PixelFormat::BGRA8) {
                    simd::SwizzleRgbaToBgraInPlace(jf->planes[0].ptr, static_cast<size_t>(jf->width) * jf->height);
                }
                jf->source_width = h.width;
                jf->source_height = h.height;
                return jf;
            }
        }

        if (h.color_mode != 1u && h.color_mode != 3u) return std::unexpected(DecodeError::Declined);
        if (h.depth != 8u && h.depth != 16u && h.depth != 32u) return std::unexpected(DecodeError::Declined);

        const uint32_t out_bpp = (h.depth == 32u) ? 16u : 4u;
        if (req.is_thumbnail && internal::ExceedsThumbnailBudget(h.width, h.height, out_bpp)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        const uint64_t pixels = static_cast<uint64_t>(h.width) * h.height;
        if (pixels > kMaxPsdPixels) return std::unexpected(DecodeError::BudgetExceeded);

        const size_t layer_len_sz = h.is_psb ? 8u : 4u;
        if (pos + layer_len_sz > data.size()) return std::unexpected(DecodeError::CorruptData);
        const uint64_t layer_len = h.is_psb ? RdU64BE(data.data() + pos) : RdU32BE(data.data() + pos);
        pos += layer_len_sz;
        if (layer_len > data.size() - pos) return std::unexpected(DecodeError::CorruptData);
        pos += static_cast<size_t>(layer_len);

        if (pos + 2u > data.size()) return std::unexpected(DecodeError::CorruptData);
        const uint16_t comp = RdU16BE(data.data() + pos);
        pos += 2u;
        if (comp != 0u && comp != 1u) return std::unexpected(DecodeError::Declined);

        const uint32_t needed_ch = (h.color_mode == 1u)
            ? std::min<uint32_t>(h.channels, 2u)
            : std::min<uint32_t>(h.channels, 4u);
        const size_t bpc = h.depth / 8u;
        const size_t plane_row_bytes = static_cast<size_t>(h.width) * bpc;

        std::vector<uint32_t> rle_counts;
        if (comp == 1u) {
            const size_t total_rows = static_cast<size_t>(h.channels) * h.height;
            const size_t cnt_sz = h.is_psb ? 4u : 2u;
            if (total_rows * cnt_sz > data.size() - pos) return std::unexpected(DecodeError::CorruptData);
            rle_counts.resize(total_rows);
            for (size_t i = 0; i < total_rows; ++i) {
                rle_counts[i] = h.is_psb ? RdU32BE(data.data() + pos + i * 4u) : RdU16BE(data.data() + pos + i * 2u);
            }
            pos += total_rows * cnt_sz;
        }

        const uint32_t dst_stride = h.width * out_bpp;
        const size_t out_bytes = static_cast<size_t>(dst_stride) * h.height;
        uint8_t* out_mem = qv::core::AllocFrameBytes(out_bytes);
        if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);

        // Initialize default alpha.
        if (h.depth == 32u) {
            auto* f = reinterpret_cast<float*>(out_mem);
            for (size_t i = 0; i < pixels; ++i) {
                f[i * 4u + 0u] = 0.0f; f[i * 4u + 1u] = 0.0f; f[i * 4u + 2u] = 0.0f; f[i * 4u + 3u] = 1.0f;
            }
        } else {
            for (size_t i = 0; i < pixels; ++i) {
                out_mem[i * 4u + 0u] = 0u; out_mem[i * 4u + 1u] = 0u; out_mem[i * 4u + 2u] = 0u; out_mem[i * 4u + 3u] = 255u;
            }
        }

        std::vector<uint8_t> row_buf(plane_row_bytes);
        for (uint32_t ch = 0; ch < needed_ch; ++ch) {
            for (uint32_t y = 0; y < h.height; ++y) {
                if ((y & 63u) == 0u && req.cancel_flag && *req.cancel_flag) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::Cancelled);
                }
                const uint8_t* src_row = nullptr;
                if (comp == 0u) {
                    if (plane_row_bytes > data.size() - pos) {
                        qv::core::FreeFrameBytes(nullptr, out_mem);
                        return std::unexpected(DecodeError::CorruptData);
                    }
                    src_row = data.data() + pos;
                    pos += plane_row_bytes;
                } else {
                    const uint32_t rlen = rle_counts[static_cast<size_t>(ch) * h.height + y];
                    if (rlen > data.size() - pos || !DecodePackBitsRow(data.data() + pos, rlen, row_buf.data(), plane_row_bytes)) {
                        qv::core::FreeFrameBytes(nullptr, out_mem);
                        return std::unexpected(DecodeError::CorruptData);
                    }
                    pos += rlen;
                    src_row = row_buf.data();
                }

                if (h.depth == 32u) {
                    auto* dst_f = reinterpret_cast<float*>(out_mem + static_cast<size_t>(y) * dst_stride);
                    for (uint32_t x = 0; x < h.width; ++x) {
                        const uint32_t bits = RdU32BE(src_row + static_cast<size_t>(x) * 4u);
                        float val = 0.0f;
                        std::memcpy(&val, &bits, sizeof(val));
                        if (h.color_mode == 1u) {
                            if (ch == 0u) { dst_f[x * 4u + 0u] = val; dst_f[x * 4u + 1u] = val; dst_f[x * 4u + 2u] = val; }
                            else dst_f[x * 4u + 3u] = val;
                        } else {
                            dst_f[x * 4u + ch] = val;
                        }
                    }
                } else {
                    uint8_t* dst_b = out_mem + static_cast<size_t>(y) * dst_stride;
                    for (uint32_t x = 0; x < h.width; ++x) {
                        const uint8_t v = src_row[static_cast<size_t>(x) * bpc]; // BE high byte for 16-bit
                        if (h.color_mode == 1u) {
                            if (ch == 0u) { dst_b[x * 4u + 0u] = v; dst_b[x * 4u + 1u] = v; dst_b[x * 4u + 2u] = v; }
                            else dst_b[x * 4u + 3u] = v;
                        } else {
                            // Map RGB(A) channel index -> BGRA byte index
                            static constexpr uint32_t kMap[4] = {2u, 1u, 0u, 3u};
                            dst_b[x * 4u + kMap[ch]] = v;
                        }
                    }
                }
            }
        }

        if (h.depth == 32u) {
            simd::SanitizeRgba32F(reinterpret_cast<float*>(out_mem), static_cast<size_t>(pixels));
        }

        qv::core::PixelFrame frame{};
        frame.width = h.width;
        frame.height = h.height;
        frame.source_width = h.width;
        frame.source_height = h.height;
        frame.format = (h.depth == 32u) ? qv::core::PixelFormat::RGBA32F : qv::core::PixelFormat::BGRA8;
        frame.planes[0].ptr = out_mem;
        frame.planes[0].width = h.width;
        frame.planes[0].height = h.height;
        frame.planes[0].stride = dst_stride;
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = out_bytes;
        frame.color.nominal_bits = static_cast<uint8_t>(h.depth == 32u ? 32u : 8u);
        frame.color.transfer = (h.depth == 32u) ? qv::core::TransferFn::Linear : qv::core::TransferFn::Unknown;
        frame.color.has_alpha = (h.color_mode == 1u && h.channels >= 2u) || (h.color_mode == 3u && h.channels >= 4u);
        frame.color.is_premultiplied = false;
        if (!res.icc.empty()) {
            (void)internal::AttachValidatedIcc(res.icc, frame);
        }
        return frame;
    }
};

} // namespace

std::unique_ptr<IDecoder> CreatePsdDecoder() {
    return std::make_unique<PsdDecoder>();
}

} // namespace qv::codecs
