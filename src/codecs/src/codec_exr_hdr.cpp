#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <exr.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

// Single stb_image implementation TU for HDR / PIC / PNM fallback.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_JPEG
#define STBI_NO_PNG
#define STBI_NO_GIF
#define STBI_NO_BMP
#define STBI_NO_TGA
#define STBI_NO_PSD

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "stb_image.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace qv::codecs {

namespace {

constexpr uint32_t kMaxHdrEdge = 65536u;

struct ExrReaderGuard {
    exr_reader* r = nullptr;
    ~ExrReaderGuard() { if (r) exr_reader_close(r); }
};

struct ExrPartGuard {
    exr_part p{};
    ~ExrPartGuard() { exr_part_free(nullptr, &p); }
};

void InitExrThreadsOnce() noexcept {
    static std::once_flag once;
    std::call_once(once, []() {
        const unsigned hw = std::thread::hardware_concurrency();
        const int n = std::clamp<int>(hw > 0u ? static_cast<int>(hw) : 4, 1, 16);
        exr_set_num_threads(n);
    });
}

int FindFirstFlatPart(const exr_reader* r) noexcept {
    const int32_t n = exr_reader_num_parts(r);
    for (int32_t i = 0; i < n; ++i) {
        const exr_header* h = exr_reader_part_header(r, i);
        if (h && (h->part_type == EXR_PART_SCANLINE || h->part_type == EXR_PART_TILED)) return i;
    }
    return -1;
}

qv::core::ColorPrimaries MatchExrChromaticities(const exr_header& h) noexcept {
    if (!h.has_chromaticities) return qv::core::ColorPrimaries::SRGB;
    auto near_xy = [](float ax, float ay, float bx, float by) noexcept {
        return std::fabs(ax - bx) <= 0.015f && std::fabs(ay - by) <= 0.015f;
    };
    const float rx = h.chromaticities[0], ry = h.chromaticities[1];
    const float gx = h.chromaticities[2], gy = h.chromaticities[3];
    const float bx = h.chromaticities[4], by = h.chromaticities[5];
    if (near_xy(rx, ry, 0.708f, 0.292f) && near_xy(gx, gy, 0.170f, 0.797f) && near_xy(bx, by, 0.131f, 0.046f)) {
        return qv::core::ColorPrimaries::Rec2020;
    }
    if (near_xy(rx, ry, 0.680f, 0.320f) && near_xy(gx, gy, 0.265f, 0.690f) && near_xy(bx, by, 0.150f, 0.060f)) {
        return qv::core::ColorPrimaries::DisplayP3;
    }
    if (near_xy(rx, ry, 0.7347f, 0.2653f) && near_xy(gx, gy, 0.0f, 1.0f) && near_xy(bx, by, 0.0001f, -0.077f)) {
        return qv::core::ColorPrimaries::ACES;
    }
    return qv::core::ColorPrimaries::SRGB;
}

float LoadExrSample(const void* plane, exr_pixel_type t, size_t idx) noexcept {
    if (!plane) return 0.0f;
    if (t == EXR_PIXEL_HALF) {
        float out = 0.0f;
        exr_half_to_float(static_cast<const uint16_t*>(plane) + idx, &out, 1u);
        return out;
    }
    if (t == EXR_PIXEL_FLOAT) return static_cast<const float*>(plane)[idx];
    return static_cast<float>(static_cast<const uint32_t*>(plane)[idx]);
}

int FindChannel(const exr_header& hdr, std::string_view name) noexcept {
    for (int32_t i = 0; i < hdr.num_channels; ++i) {
        if (std::string_view(hdr.channels[i].name) == name) return i;
    }
    return -1;
}

int64_t ExrFloorDiv(int64_t a, int64_t b) noexcept {
    int64_t q = a / b;
    const int64_t r = a % b;
    if ((r != 0) && ((r < 0) != (b < 0))) --q;
    return q;
}

int32_t ExrNumSamples(int64_t lo, int64_t hi, int32_t s) noexcept {
    if (s <= 0 || hi < lo) return 0;
    const int64_t n = (s == 1)
        ? (hi - lo + 1)
        : (ExrFloorDiv(hi, s) - ExrFloorDiv(lo - 1, s));
    return (n > 0 && n <= INT32_MAX) ? static_cast<int32_t>(n) : 0;
}

uint32_t ExrSampledIndex(int32_t origin, uint32_t pos, int32_t step, int32_t count) noexcept {
    const int64_t first = -ExrFloorDiv(-static_cast<int64_t>(origin), step) * step;
    const int64_t i = ExrFloorDiv(static_cast<int64_t>(origin) + static_cast<int64_t>(pos) - first, step);
    if (i <= 0) return 0u;
    if (i >= count) return static_cast<uint32_t>(count - 1);
    return static_cast<uint32_t>(i);
}

struct ExrChannelPlane {
    const void*    ptr = nullptr;
    exr_pixel_type type = EXR_PIXEL_FLOAT;
    int32_t        xs = 1;
    int32_t        ys = 1;
    int32_t        cw = 0;
    int32_t        ch = 0;
};

bool BindExrChannel(const exr_part& part, int idx, uint32_t w, uint32_t h,
                    ExrChannelPlane& out, bool& all_unit) noexcept {
    if (idx < 0) return true;
    if (idx >= part.header.num_channels || !part.header.channels || !part.images) return false;
    const exr_channel& ch = part.header.channels[idx];
    if (ch.x_sampling <= 0 || ch.y_sampling <= 0) return false;
    const void* ptr = part.images[idx];
    if (!ptr) return false;
    const exr_box2i& dw = part.header.data_window;
    const int32_t cw = ExrNumSamples(dw.min_x, dw.max_x, ch.x_sampling);
    const int32_t ch_h = ExrNumSamples(dw.min_y, dw.max_y, ch.y_sampling);
    if (cw <= 0 || ch_h <= 0) return false;
    out = ExrChannelPlane{ptr, ch.pixel_type, ch.x_sampling, ch.y_sampling, cw, ch_h};
    if (ch.x_sampling != 1 || ch.y_sampling != 1 ||
        static_cast<uint32_t>(cw) != w || static_cast<uint32_t>(ch_h) != h) {
        all_unit = false;
    }
    return true;
}

std::expected<qv::core::PixelFrame, DecodeError> FinalizeFloatFrame(
    float* rgba32f, uint32_t w, uint32_t h,
    qv::core::ColorPrimaries primaries, bool has_alpha,
    const DecodeRequest& req) {
    const size_t pixels = static_cast<size_t>(w) * h;
    simd::SanitizeRgba32F(rgba32f, pixels);

    qv::core::PixelFrame frame{};
    frame.width = w;
    frame.height = h;
    frame.source_width = w;
    frame.source_height = h;
    frame.color.primaries = primaries;
    frame.color.transfer = qv::core::TransferFn::Linear;
    frame.color.has_alpha = has_alpha;
    frame.color.is_premultiplied = false;
    frame.free_fn = &qv::core::FreeFrameBytes;

    if (req.is_thumbnail) {
        const uint32_t stride = w * 4u;
        const size_t bytes = static_cast<size_t>(stride) * h;
        uint8_t* out8 = qv::core::AllocFrameBytes(bytes);
        if (!out8) {
            qv::core::FreeFrameBytes(nullptr, rgba32f);
            return std::unexpected(DecodeError::OutOfMemory);
        }
        simd::ConvertLinearRgba32FToBgra8(rgba32f, w * 4u, out8, stride, w, h, 1.0f);
        qv::core::FreeFrameBytes(nullptr, rgba32f);
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {out8, w, h, stride};
        frame.total_cpu_bytes = bytes;
        frame.color.nominal_bits = 8u;
        frame.color.transfer = qv::core::TransferFn::SRGB;
        return frame;
    }

    // Always output RGBA16F for non-thumbnail EXR/HDR: cuts VRAM in half (e.g. 5184x3456: 273->137 MiB)
    // while preserving full FP16 linear HDR dynamic range (up to 65504.0).
    const uint32_t stride = w * 8u;
    const size_t bytes = static_cast<size_t>(stride) * h;
    uint8_t* out16 = qv::core::AllocFrameBytes(bytes);
    if (!out16) {
        qv::core::FreeFrameBytes(nullptr, rgba32f);
        return std::unexpected(DecodeError::OutOfMemory);
    }
    simd::ConvertRgba32FToRgba16F(rgba32f, reinterpret_cast<uint16_t*>(out16), pixels);
    qv::core::FreeFrameBytes(nullptr, rgba32f);
    frame.format = qv::core::PixelFormat::RGBA16F;
    frame.planes[0] = {out16, w, h, stride};
    frame.total_cpu_bytes = bytes;
    frame.color.nominal_bits = 16u;
    return frame;
}

class ExrHdrDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "TinyEXR+HDR"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        const FormatKind kind = DetectFormat(src, ext_utf8);
        if (kind != FormatKind::Exr && kind != FormatKind::Hdr) return false;
        out_info = ProbeInfo{};
        out_info.format = kind;
        out_info.format_name = FormatKindName(kind);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 256ull * 1024ull * 1024ull, data, owned)) return true;

        if (kind == FormatKind::Exr) {
            ExrReaderGuard rg;
            if (EXR_OK(exr_reader_open_memory(data.data(), data.size(), nullptr, &rg.r)) &&
                EXR_OK(exr_reader_parse_header(rg.r))) {
                const int pidx = std::max(0, FindFirstFlatPart(rg.r));
                if (const exr_header* h = exr_reader_part_header(rg.r, pidx)) {
                    const int64_t w = static_cast<int64_t>(h->data_window.max_x) - h->data_window.min_x + 1;
                    const int64_t ht = static_cast<int64_t>(h->data_window.max_y) - h->data_window.min_y + 1;
                    if (w > 0 && ht > 0 && w <= kMaxHdrEdge && ht <= kMaxHdrEdge) {
                        out_info.width = static_cast<uint32_t>(w);
                        out_info.height = static_cast<uint32_t>(ht);
                    }
                }
            }
        } else {
            int w = 0, h = 0, c = 0;
            if (stbi_info_from_memory(data.data(), static_cast<int>(data.size()), &w, &h, &c) && w > 0 && h > 0) {
                out_info.width = static_cast<uint32_t>(w);
                out_info.height = static_cast<uint32_t>(h);
            }
        }
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);
        const FormatKind kind = DetectFormat(src, "");
        if (kind != FormatKind::Exr && kind != FormatKind::Hdr) {
            return std::unexpected(DecodeError::UnsupportedFormat);
        }

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 256ull * 1024ull * 1024ull, data, owned)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        if (kind == FormatKind::Hdr) {
            int w = 0, h = 0, c = 0;
            if (!stbi_info_from_memory(data.data(), static_cast<int>(data.size()), &w, &h, &c) ||
                w <= 0 || h <= 0) {
                return std::unexpected(DecodeError::CorruptData);
            }
            const uint32_t info_w = static_cast<uint32_t>(w);
            const uint32_t info_h = static_cast<uint32_t>(h);
            if (info_w > kMaxHdrEdge || info_h > kMaxHdrEdge ||
                internal::ExceedsFrameBudget(info_w, info_h, 16u, req)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            float* stbi_px = stbi_loadf_from_memory(data.data(), static_cast<int>(data.size()), &w, &h, &c, 4);
            if (!stbi_px || w <= 0 || h <= 0 || static_cast<uint32_t>(w) > kMaxHdrEdge || static_cast<uint32_t>(h) > kMaxHdrEdge) {
                if (stbi_px) stbi_image_free(stbi_px);
                return std::unexpected(DecodeError::CorruptData);
            }
            const uint32_t uw = static_cast<uint32_t>(w);
            const uint32_t uh = static_cast<uint32_t>(h);
            const size_t pixels = static_cast<size_t>(uw) * uh;
            if (!req.is_thumbnail) {
                simd::SanitizeRgba32F(stbi_px, pixels);
                const uint32_t stride = uw * 8u;
                const size_t bytes16 = static_cast<size_t>(stride) * uh;
                uint8_t* out16 = qv::core::AllocFrameBytes(bytes16);
                if (!out16) {
                    stbi_image_free(stbi_px);
                    return std::unexpected(DecodeError::OutOfMemory);
                }
                simd::ConvertRgba32FToRgba16F(stbi_px, reinterpret_cast<uint16_t*>(out16), pixels);
                stbi_image_free(stbi_px);

                qv::core::PixelFrame frame{};
                frame.width = uw;
                frame.height = uh;
                frame.source_width = uw;
                frame.source_height = uh;
                frame.format = qv::core::PixelFormat::RGBA16F;
                frame.planes[0] = {out16, uw, uh, stride};
                frame.total_cpu_bytes = bytes16;
                frame.color.nominal_bits = 16u;
                frame.color.primaries = qv::core::ColorPrimaries::SRGB;
                frame.color.transfer = qv::core::TransferFn::Linear;
                frame.color.has_alpha = false;
                frame.color.is_premultiplied = false;
                frame.free_fn = &qv::core::FreeFrameBytes;
                return frame;
            }
            const size_t bytes = pixels * 16u;
            uint8_t* mem = qv::core::AllocFrameBytes(bytes);
            if (!mem) {
                stbi_image_free(stbi_px);
                return std::unexpected(DecodeError::OutOfMemory);
            }
            std::memcpy(mem, stbi_px, bytes);
            stbi_image_free(stbi_px);
            return FinalizeFloatFrame(reinterpret_cast<float*>(mem), uw, uh,
                                      qv::core::ColorPrimaries::SRGB, false, req);
        }

        // OpenEXR decode
        InitExrThreadsOnce();
        ExrReaderGuard rg;
        if (!EXR_OK(exr_reader_open_memory(data.data(), data.size(), nullptr, &rg.r)) ||
            !EXR_OK(exr_reader_parse_header(rg.r))) {
            return std::unexpected(DecodeError::CorruptData);
        }
        const int pidx = FindFirstFlatPart(rg.r);
        if (pidx < 0) return std::unexpected(DecodeError::UnsupportedFormat);
        const exr_header* hdr = exr_reader_part_header(rg.r, pidx);
        if (!hdr) return std::unexpected(DecodeError::CorruptData);

        const int64_t iw = static_cast<int64_t>(hdr->data_window.max_x) - hdr->data_window.min_x + 1;
        const int64_t ih = static_cast<int64_t>(hdr->data_window.max_y) - hdr->data_window.min_y + 1;
        if (iw <= 0 || ih <= 0) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (iw > kMaxHdrEdge || ih > kMaxHdrEdge) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        const uint32_t w = static_cast<uint32_t>(iw);
        const uint32_t h = static_cast<uint32_t>(ih);
        if (internal::ExceedsFrameBudget(w, h, 16u, req)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        const qv::core::ColorPrimaries primaries = MatchExrChromaticities(*hdr);
        ExrPartGuard pg;
        if (!EXR_OK(exr_reader_read_part(rg.r, pidx, &pg.p))) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const bool is_yc = (exr_part_is_luminance_chroma(&pg.p) != 0);
        ExrChannelPlane pr{}, pgp{}, pb{}, pa{};
        bool all_unit = true;
        bool has_alpha = false;
        if (!is_yc) {
            if (!pg.p.images ||
                pg.p.width != static_cast<int32_t>(w) ||
                pg.p.height != static_cast<int32_t>(h)) {
                return std::unexpected(DecodeError::CorruptData);
            }
            int cr = FindChannel(pg.p.header, "R");
            int cg = FindChannel(pg.p.header, "G");
            int cb = FindChannel(pg.p.header, "B");
            int ca = FindChannel(pg.p.header, "A");
            if (cr < 0 && cg < 0 && cb < 0) {
                const int cy = FindChannel(pg.p.header, "Y");
                if (cy >= 0) { cr = cg = cb = cy; }
                else if (pg.p.header.num_channels > 0) { cr = cg = cb = 0; }
            }
            if (!BindExrChannel(pg.p, cr, w, h, pr, all_unit) ||
                !BindExrChannel(pg.p, cg, w, h, pgp, all_unit) ||
                !BindExrChannel(pg.p, cb, w, h, pb, all_unit) ||
                !BindExrChannel(pg.p, ca, w, h, pa, all_unit)) {
                return std::unexpected(DecodeError::CorruptData);
            }
            has_alpha = (pa.ptr != nullptr);
        }

        const size_t pixels = static_cast<size_t>(w) * h;
        uint8_t* mem = qv::core::AllocFrameBytes(pixels * 16u);
        if (!mem) return std::unexpected(DecodeError::OutOfMemory);
        auto* out_f = reinterpret_cast<float*>(mem);

        if (is_yc) {
            float* yc = nullptr;
            int ycw = 0, ych = 0;
            if (!EXR_OK(exr_part_yc_to_rgba_float(nullptr, &pg.p, &yc, &ycw, &ych)) ||
                !yc || static_cast<uint32_t>(ycw) != w || static_cast<uint32_t>(ych) != h) {
                if (yc) std::free(yc);
                qv::core::FreeFrameBytes(nullptr, mem);
                return std::unexpected(DecodeError::CorruptData);
            }
            std::memcpy(out_f, yc, pixels * 16u);
            std::free(yc);
        } else if (all_unit) {
            for (size_t i = 0; i < pixels; ++i) {
                out_f[i * 4u + 0u] = pr.ptr ? LoadExrSample(pr.ptr, pr.type, i) : 0.0f;
                out_f[i * 4u + 1u] = pgp.ptr ? LoadExrSample(pgp.ptr, pgp.type, i) : 0.0f;
                out_f[i * 4u + 2u] = pb.ptr ? LoadExrSample(pb.ptr, pb.type, i) : 0.0f;
                out_f[i * 4u + 3u] = pa.ptr ? LoadExrSample(pa.ptr, pa.type, i) : 1.0f;
            }
        } else {
            const int32_t min_x = pg.p.header.data_window.min_x;
            const int32_t min_y = pg.p.header.data_window.min_y;
            for (uint32_t y = 0; y < h; ++y) {
                const size_t ry = pr.ptr
                    ? static_cast<size_t>(ExrSampledIndex(min_y, y, pr.ys, pr.ch)) * static_cast<size_t>(pr.cw) : 0u;
                const size_t gy = pgp.ptr
                    ? static_cast<size_t>(ExrSampledIndex(min_y, y, pgp.ys, pgp.ch)) * static_cast<size_t>(pgp.cw) : 0u;
                const size_t by = pb.ptr
                    ? static_cast<size_t>(ExrSampledIndex(min_y, y, pb.ys, pb.ch)) * static_cast<size_t>(pb.cw) : 0u;
                const size_t ay = pa.ptr
                    ? static_cast<size_t>(ExrSampledIndex(min_y, y, pa.ys, pa.ch)) * static_cast<size_t>(pa.cw) : 0u;
                float* row_out = out_f + static_cast<size_t>(y) * w * 4u;
                for (uint32_t x = 0; x < w; ++x) {
                    row_out[x * 4u + 0u] = pr.ptr
                        ? LoadExrSample(pr.ptr, pr.type, ry + ExrSampledIndex(min_x, x, pr.xs, pr.cw)) : 0.0f;
                    row_out[x * 4u + 1u] = pgp.ptr
                        ? LoadExrSample(pgp.ptr, pgp.type, gy + ExrSampledIndex(min_x, x, pgp.xs, pgp.cw)) : 0.0f;
                    row_out[x * 4u + 2u] = pb.ptr
                        ? LoadExrSample(pb.ptr, pb.type, by + ExrSampledIndex(min_x, x, pb.xs, pb.cw)) : 0.0f;
                    row_out[x * 4u + 3u] = pa.ptr
                        ? LoadExrSample(pa.ptr, pa.type, ay + ExrSampledIndex(min_x, x, pa.xs, pa.cw)) : 1.0f;
                }
            }
        }

        return FinalizeFloatFrame(out_f, w, h, primaries, has_alpha, req);
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateExrHdrDecoder() {
    return std::make_unique<ExrHdrDecoder>();
}

} // namespace qv::codecs
