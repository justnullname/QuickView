#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include "qv_core/pixel_frame.h"
#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <jxl/resizable_parallel_runner.h>
#include <jxl/resizable_parallel_runner_cxx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr size_t   kStreamChunkBytes = 2u * 1024u * 1024u;
constexpr size_t   kPreviewChunkBytes = 256u * 1024u;
constexpr uint64_t kPreviewPrefixCapBytes = 8ull * kMiB;
constexpr uint64_t kLargeJxlPrefixThreshold = 32ull * kMiB;
constexpr uint64_t kHugeNoDcFileThreshold = 128ull * kMiB;
constexpr uint64_t kHugeNoDcPixelThreshold = 100000000ull;
constexpr uint32_t kMaxJxlAxis = 262144u;
constexpr size_t   kMaxIccBytes = 4u * 1024u * 1024u;
constexpr uint64_t kThumbBudgetBytes = 256ull * kMiB;

inline bool IsCancelled(const bool* f) noexcept { return f && std::atomic_ref<const bool>(*f).load(std::memory_order_acquire); }

bool SwizzleRgbaToBgraParallel(uint8_t* ptr, size_t total_px, const bool* cancel_flag) {
    if (total_px < 4000000ull) {
        if (IsCancelled(cancel_flag)) return false;
        simd::SwizzleRgbaToBgraInPlace(ptr, total_px);
        return !IsCancelled(cancel_flag);
    }
    const uint32_t hw = std::thread::hardware_concurrency();
    const uint32_t nthreads = std::clamp<uint32_t>(hw ? hw : 4u, 2u, 8u);
    const size_t per_thread = (total_px + nthreads - 1u) / nthreads;
    std::vector<std::thread> workers;
    workers.reserve(nthreads - 1u);
    auto run_range = [ptr, cancel_flag](size_t beg, size_t end) {
        for (size_t p = beg; p < end; p += 1048576u) {
            if (IsCancelled(cancel_flag)) return;
            simd::SwizzleRgbaToBgraInPlace(ptr + p * 4u, std::min<size_t>(1048576u, end - p));
        }
    };
    for (uint32_t t = 1u; t < nthreads; ++t) {
        const size_t beg = static_cast<size_t>(t) * per_thread;
        if (beg < total_px) workers.emplace_back(run_range, beg, std::min(total_px, beg + per_thread));
    }
    run_range(0u, std::min(total_px, per_thread));
    for (auto& w : workers) w.join();
    return !IsCancelled(cancel_flag);
}

uint64_t HashFnv1a64(const uint8_t* data, size_t size) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) { h ^= data[i]; h *= 1099511628211ull; }
    return h;
}

uint32_t SelectJxlThreadCount(uint64_t pixels, bool is_preview) noexcept {
    uint32_t hw = std::clamp<uint32_t>(std::thread::hardware_concurrency() ? std::thread::hardware_concurrency() : 4u, 1u, 16u);
    if (pixels < 500000ull) return 1u;
    return (is_preview && pixels < 8000000ull) ? std::min<uint32_t>(hw, 4u) : hw;
}

void ExtractJxlColorMeta(JxlDecoder* dec, const JxlBasicInfo& info, qv::core::PixelFrame& frame) {
    frame.color.nominal_bits = static_cast<uint8_t>(std::clamp<uint32_t>(info.bits_per_sample, 8u, 32u));
    frame.color.has_alpha = (info.alpha_bits > 0u);
    frame.color.is_premultiplied = false;
    JxlColorEncoding ce{};
    if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &ce)) {
        if (ce.primaries == JXL_PRIMARIES_SRGB) frame.color.primaries = qv::core::ColorPrimaries::SRGB;
        else if (ce.primaries == JXL_PRIMARIES_2100) frame.color.primaries = qv::core::ColorPrimaries::Rec2020;
        else if (ce.primaries == JXL_PRIMARIES_P3) frame.color.primaries = qv::core::ColorPrimaries::DisplayP3;
        if (ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB) frame.color.transfer = qv::core::TransferFn::SRGB;
        else if (ce.transfer_function == JXL_TRANSFER_FUNCTION_LINEAR) frame.color.transfer = qv::core::TransferFn::Linear;
        else if (ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ) frame.color.transfer = qv::core::TransferFn::PQ;
        else if (ce.transfer_function == JXL_TRANSFER_FUNCTION_HLG) frame.color.transfer = qv::core::TransferFn::HLG;
        else if (ce.transfer_function == JXL_TRANSFER_FUNCTION_709) frame.color.transfer = qv::core::TransferFn::Rec709;
        else if (ce.transfer_function == JXL_TRANSFER_FUNCTION_GAMMA) {
            if (std::fabs(ce.gamma - (1.0 / 2.2)) < 0.05) frame.color.transfer = qv::core::TransferFn::Gamma22;
            else if (std::fabs(ce.gamma - (1.0 / 2.8)) < 0.05) frame.color.transfer = qv::core::TransferFn::Gamma28;
        }
    }
    if (frame.color.primaries == qv::core::ColorPrimaries::Unknown ||
        frame.color.transfer == qv::core::TransferFn::Unknown) {
        size_t icc_size = 0;
        if (JXL_DEC_SUCCESS == JxlDecoderGetICCProfileSize(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &icc_size) &&
            icc_size >= 128u && icc_size <= kMaxIccBytes) {
            if (uint8_t* icc_buf = qv::core::AllocFrameBytes(icc_size)) {
                if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsICCProfile(
                        dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, icc_buf, icc_size) &&
                    std::memcmp(icc_buf + 36, "acsp", 4) == 0) {
                    frame.owned_icc_buf = icc_buf; frame.color.icc_bytes = icc_buf;
                    frame.color.icc_size = static_cast<uint32_t>(icc_size);
                    frame.color.icc_hash64 = HashFnv1a64(icc_buf, icc_size);
                } else { qv::core::FreeFrameBytes(nullptr, icc_buf); }
            }
        }
    }
}

// Lock-free deterministic 1-to-1 row/col downsample or ROI crop callback for multithreaded libjxl.
struct StreamCallbackCtx {
    uint8_t*    dst_pixels = nullptr;
    uint32_t    dst_w = 0;
    uint32_t    dst_h = 0;
    uint32_t    dst_stride = 0;
    uint32_t    roi_x = 0;
    uint32_t    roi_y = 0;
    uint32_t    roi_w = 0;
    uint32_t    roi_h = 0;
    const bool* cancel_flag = nullptr;
    uint64_t    rows_written = 0;
};

void StreamSampleRgbaToBgraCallback(void* opaque, size_t x, size_t y,
                                    size_t num_pixels, const void* pixels) noexcept {
    auto* ctx = static_cast<StreamCallbackCtx*>(opaque);
    if (!ctx || !ctx->dst_pixels || !pixels || num_pixels == 0) return;
    if (IsCancelled(ctx->cancel_flag)) return;
    if (y < ctx->roi_y || y >= static_cast<size_t>(ctx->roi_y) + ctx->roi_h) return;

    const uint64_t rel_y = static_cast<uint64_t>(y - ctx->roi_y);
    const uint32_t dst_y = static_cast<uint32_t>((rel_y * ctx->dst_h) / ctx->roi_h);
    if (dst_y >= ctx->dst_h) return;
    // Exact ceiling inverse: first rel_y whose floor(rel_y * dst_h / roi_h) == dst_y.
    const uint64_t first_rel_y = (static_cast<uint64_t>(dst_y) * ctx->roi_h + ctx->dst_h - 1u) / ctx->dst_h;
    if (rel_y != first_rel_y) return;

    const size_t roi_x0 = ctx->roi_x;
    const size_t roi_x1 = static_cast<size_t>(ctx->roi_x) + ctx->roi_w;
    if (x + num_pixels <= roi_x0 || x >= roi_x1) return;

    const uint64_t ov_x0 = static_cast<uint64_t>(std::max(x, roi_x0) - roi_x0);
    const uint64_t ov_x1 = static_cast<uint64_t>(std::min(x + num_pixels, roi_x1) - roi_x0);
    if (ov_x1 <= ov_x0) return;

    uint32_t dx = static_cast<uint32_t>((ov_x0 * ctx->dst_w) / ctx->roi_w);
    while (dx < ctx->dst_w && ((static_cast<uint64_t>(dx) * ctx->roi_w) / ctx->dst_w) < ov_x0) ++dx;

    const auto* src_rgba = static_cast<const uint8_t*>(pixels);
    uint8_t* dst_row = ctx->dst_pixels + static_cast<size_t>(dst_y) * ctx->dst_stride;
    for (; dx < ctx->dst_w; ++dx) {
        const uint64_t rel_x = (static_cast<uint64_t>(dx) * ctx->roi_w) / ctx->dst_w;
        if (rel_x >= ov_x1) break;
        const size_t so = static_cast<size_t>(roi_x0 + rel_x - x) * 4u;
        uint8_t* dp = dst_row + static_cast<size_t>(dx) * 4u;
        dp[0] = src_rgba[so + 2]; dp[1] = src_rgba[so + 1]; dp[2] = src_rgba[so + 0]; dp[3] = src_rgba[so + 3];
    }
    std::atomic_ref<uint64_t>(ctx->rows_written).store(1u, std::memory_order_relaxed);
}

struct StreamFeeder {
    qv::core::IByteSource&   src;
    uint64_t                 limit_bytes = 0;
    size_t                   chunk_bytes = kStreamChunkBytes;
    uint64_t                 offset = 0;
    bool                     closed = false;
    std::vector<uint8_t>     buf;
    std::span<const uint8_t> mapped_view{};

    StreamFeeder(qv::core::IByteSource& s, uint64_t cap, size_t chunk = kStreamChunkBytes) noexcept
        : src(s), limit_bytes(std::min<uint64_t>(s.Size(), cap)), chunk_bytes(chunk) {
        if (s.IsMapped()) {
            mapped_view = s.MappedView();
            if (mapped_view.size() > limit_bytes) {
                mapped_view = mapped_view.subspan(0, static_cast<size_t>(limit_bytes));
            }
        }
    }

    bool FeedNext(JxlDecoder* dec) {
        const size_t unconsumed = JxlDecoderReleaseInput(dec);
        if (!mapped_view.empty()) {
            if (offset >= mapped_view.size()) { if (!closed) { JxlDecoderCloseInput(dec); closed = true; } return false; }
            const size_t base = static_cast<size_t>(offset) - unconsumed;
            const size_t next_end = std::min<size_t>(mapped_view.size(), static_cast<size_t>(offset) + chunk_bytes);
            offset = next_end;
            if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec, mapped_view.data() + base, next_end - base)) return false;
            if (offset >= mapped_view.size()) { JxlDecoderCloseInput(dec); closed = true; }
            return true;
        }
        if (offset >= limit_bytes) { if (!closed) { JxlDecoderCloseInput(dec); closed = true; } return false; }
        std::vector<uint8_t> next;
        if (unconsumed > 0 && unconsumed <= buf.size()) next.assign(buf.end() - static_cast<ptrdiff_t>(unconsumed), buf.end());
        const size_t keep = next.size();
        const size_t want = static_cast<size_t>(std::min<uint64_t>(chunk_bytes, limit_bytes - offset));
        next.resize(keep + want);
        const size_t got = src.ReadAt(offset, std::span<uint8_t>(next.data() + keep, want));
        next.resize(keep + got);
        offset += got;
        buf = std::move(next);
        if (got == 0) { if (!closed) { JxlDecoderCloseInput(dec); closed = true; } return false; }
        if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec, buf.data(), buf.size())) return false;
        if (offset >= limit_bytes) { JxlDecoderCloseInput(dec); closed = true; }
        return true;
    }
};

// Zero-pixel frame count scan to reject single-frame fake animations (Audit 02 #9).
bool VerifyJxlHasMultipleFrames(qv::core::IByteSource& src) {
    auto dec = JxlDecoderMake(nullptr);
    if (!dec || JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_FRAME)) return false;
    StreamFeeder feeder(src, src.Size());
    if (!feeder.FeedNext(dec.get())) return false;
    uint32_t frames = 0;
    for (;;) {
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
        if (st == JXL_DEC_FRAME) {
            if (++frames > 1u) return true;
        } else if (st == JXL_DEC_NEED_MORE_INPUT) {
            if (!feeder.FeedNext(dec.get())) break;
        } else {
            break;
        }
    }
    return frames > 1u;
}

void DownsampleBgraBox(const uint8_t* src, uint32_t sw, uint32_t sh,
                       uint8_t* dst, uint32_t dw, uint32_t dh) noexcept {
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t sy0 = static_cast<uint32_t>((static_cast<uint64_t>(y) * sh) / dh);
        const uint32_t sy1 = std::max<uint32_t>(sy0 + 1u, std::min<uint32_t>(sh, static_cast<uint32_t>((static_cast<uint64_t>(y + 1u) * sh) / dh)));
        uint8_t* drow = dst + static_cast<size_t>(y) * dw * 4u;
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t sx0 = static_cast<uint32_t>((static_cast<uint64_t>(x) * sw) / dw);
            const uint32_t sx1 = std::max<uint32_t>(sx0 + 1u, std::min<uint32_t>(sw, static_cast<uint32_t>((static_cast<uint64_t>(x + 1u) * sw) / dw)));
            uint32_t b = 0, g = 0, r = 0, a = 0, cnt = 0;
            for (uint32_t sy = sy0; sy < sy1; ++sy) {
                const uint8_t* srow = src + static_cast<size_t>(sy) * sw * 4u;
                for (uint32_t sx = sx0; sx < sx1; ++sx) {
                    const uint8_t* sp = srow + static_cast<size_t>(sx) * 4u;
                    b += sp[0]; g += sp[1]; r += sp[2]; a += sp[3]; ++cnt;
                }
            }
            uint8_t* dp = drow + static_cast<size_t>(x) * 4u;
            dp[0] = static_cast<uint8_t>((b + cnt / 2u) / cnt);
            dp[1] = static_cast<uint8_t>((g + cnt / 2u) / cnt);
            dp[2] = static_cast<uint8_t>((r + cnt / 2u) / cnt);
            dp[3] = static_cast<uint8_t>((a + cnt / 2u) / cnt);
        }
    }
}

bool TryFlushNativeDcFrame(JxlDecoder* dec, const DecodeRequest& req, qv::core::PixelFrame& frame) {
    JxlPixelFormat dc_fmt{4u, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0u};
    size_t dc_w = 0, dc_h = 0;
    if (JXL_DEC_SUCCESS != JxlDecoderFlushDCImage(dec, &dc_fmt, nullptr, 0, &dc_w, &dc_h)) {
        return false;
    }
    if (dc_w == 0 || dc_h == 0 || dc_w > kMaxJxlAxis || dc_h > kMaxJxlAxis) return false;
    const uint64_t dc_bytes = static_cast<uint64_t>(dc_w) * dc_h * 4ull;
    if (dc_bytes > kThumbBudgetBytes) return false;

    uint8_t* dc_buf = nullptr;
    bool reused_frame_buf = false;
    if (frame.planes[0].ptr && frame.total_cpu_bytes >= static_cast<size_t>(dc_bytes)) {
        dc_buf = frame.planes[0].ptr;
        reused_frame_buf = true;
    } else {
        dc_buf = qv::core::AllocFrameBytes(static_cast<size_t>(dc_bytes));
        if (!dc_buf) return false;
    }
    if (JXL_DEC_SUCCESS != JxlDecoderFlushDCImage(dec, &dc_fmt, dc_buf, static_cast<size_t>(dc_bytes), &dc_w, &dc_h)) {
        if (!reused_frame_buf) qv::core::FreeFrameBytes(nullptr, dc_buf);
        return false;
    }
    simd::SwizzleRgbaToBgraInPlace(dc_buf, dc_w * dc_h);

    const uint32_t sw = static_cast<uint32_t>(dc_w);
    const uint32_t sh = static_cast<uint32_t>(dc_h);
    const uint32_t max_dc = std::max(sw, sh);
    uint8_t* final_buf = dc_buf;
    uint32_t fw = sw, fh = sh;
    size_t final_bytes = static_cast<size_t>(dc_bytes);
    if (req.target_max_edge > 0u && max_dc > req.target_max_edge) {
        const double sc = static_cast<double>(req.target_max_edge) / static_cast<double>(max_dc);
        fw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(sw * sc)));
        fh = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(sh * sc)));
        final_bytes = static_cast<size_t>(fw) * fh * 4u;
        final_buf = qv::core::AllocFrameBytes(final_bytes);
        if (!final_buf) {
            if (!reused_frame_buf) qv::core::FreeFrameBytes(nullptr, dc_buf);
            return false;
        }
        DownsampleBgraBox(dc_buf, sw, sh, final_buf, fw, fh);
        if (!reused_frame_buf) qv::core::FreeFrameBytes(nullptr, dc_buf);
    }

    if (frame.planes[0].ptr && frame.planes[0].ptr != final_buf) {
        qv::core::FreeFrameBytes(frame.alloc_ctx, frame.planes[0].ptr);
    }
    frame.width = fw; frame.height = fh; frame.format = qv::core::PixelFormat::BGRA8;
    frame.planes[0] = {final_buf, fw, fh, fw * 4u};
    frame.total_cpu_bytes = final_bytes; frame.is_partial_preview = true;
    return true;
}

class JxlDecoderImpl final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "libjxl"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::Jxl) return false;
        auto dec = JxlDecoderMake(nullptr);
        if (!dec || JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO)) return false;
        StreamFeeder feeder(src, std::min<uint64_t>(src.Size(), 512ull * 1024ull));
        if (!feeder.FeedNext(dec.get())) return false;

        for (;;) {
            const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
            if (st == JXL_DEC_BASIC_INFO) {
                JxlBasicInfo info{};
                if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec.get(), &info)) return false;
                if (info.xsize == 0 || info.ysize == 0 || info.xsize > kMaxJxlAxis || info.ysize > kMaxJxlAxis) return false;
                out_info.format = FormatKind::Jxl; out_info.format_name = "JXL";
                out_info.width = info.xsize; out_info.height = info.ysize;
                out_info.exif_orientation = static_cast<uint8_t>(std::clamp<int>(info.orientation, 1, 8));
                out_info.has_embedded_preview = (info.have_preview == JXL_TRUE && info.preview.xsize > 1u && info.preview.ysize > 1u);
                out_info.is_animated = (info.have_animation == JXL_TRUE) ? VerifyJxlHasMultipleFrames(src) : false;
                return true;
            }
            if (st == JXL_DEC_NEED_MORE_INPUT) {
                if (!feeder.FeedNext(dec.get())) return false;
            } else {
                return false;
            }
        }
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
        const uint64_t file_size = src.Size();
        if (file_size < 2u) return std::unexpected(DecodeError::CorruptData);

        const bool preview_mode = req.is_thumbnail || req.fast_first_frame_preview || (req.target_max_edge > 0u);
        // Only cap prefix bytes for thumbnails; main viewer previews stream the full file into row-callback downsampling
        // (and still exit early as soon as a VarDCT DC frame arrives) so lossless Modular giant JXLs never fail!
        const uint64_t feed_cap = (req.is_thumbnail && file_size > kLargeJxlPrefixThreshold) ? kPreviewPrefixCapBytes : file_size;

        auto dec = JxlDecoderMake(nullptr);
        auto runner = JxlResizableParallelRunnerMake(nullptr);
        if (!dec || !runner) return std::unexpected(DecodeError::OutOfMemory);
        if (JXL_DEC_SUCCESS != JxlDecoderSetParallelRunner(dec.get(), JxlResizableParallelRunner, runner.get())) {
            return std::unexpected(DecodeError::CorruptData);
        }

        int events = JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE;
        if (preview_mode) events |= JXL_DEC_FRAME | JXL_DEC_FRAME_PROGRESSION | JXL_DEC_PREVIEW_IMAGE;
        if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec.get(), events)) return std::unexpected(DecodeError::CorruptData);
        (void)JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE);
        (void)JxlDecoderSetCoalescing(dec.get(), JXL_TRUE);
        if (preview_mode) (void)JxlDecoderSetProgressiveDetail(dec.get(), JxlProgressiveDetail::kDC);

        const size_t chunk_sz = (req.is_thumbnail || file_size <= kLargeJxlPrefixThreshold)
                                    ? (preview_mode ? kPreviewChunkBytes : kStreamChunkBytes)
                                    : kStreamChunkBytes;
        StreamFeeder feeder(src, feed_cap, chunk_sz);
        if (!feeder.FeedNext(dec.get())) return std::unexpected(DecodeError::CorruptData);

        JxlBasicInfo info{};
        bool have_basic = false;
        bool using_callback = false;
        bool have_embedded_preview = false;
        StreamCallbackCtx cb_ctx{};
        qv::core::PixelFrame frame{};
        frame.free_fn = &qv::core::FreeFrameBytes;
        qv::core::PixelFrame preview_fb{};
        preview_fb.free_fn = &qv::core::FreeFrameBytes;

        auto return_preview_fb = [&]() -> qv::core::PixelFrame {
            preview_fb.color = frame.color;
            preview_fb.owned_icc_buf = frame.owned_icc_buf;
            frame.owned_icc_buf = nullptr;
            return std::move(preview_fb);
        };

        for (;;) {
            if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
            const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());

            if (st == JXL_DEC_BASIC_INFO) {
                if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec.get(), &info) ||
                    info.xsize == 0 || info.ysize == 0 || info.xsize > kMaxJxlAxis || info.ysize > kMaxJxlAxis) {
                    return std::unexpected(DecodeError::CorruptData);
                }
                have_basic = true;
                frame.source_width = info.xsize; frame.source_height = info.ysize;
                frame.exif_orientation = static_cast<uint8_t>(std::clamp<int>(info.orientation, 1, 8));
                if (info.alpha_premultiplied == JXL_TRUE) (void)JxlDecoderSetUnpremultiplyAlpha(dec.get(), JXL_TRUE);
                JxlResizableParallelRunnerSetThreads(
                    runner.get(), SelectJxlThreadCount(static_cast<uint64_t>(info.xsize) * info.ysize, preview_mode));
            } else if (st == JXL_DEC_COLOR_ENCODING) {
                if (have_basic) ExtractJxlColorMeta(dec.get(), info, frame);
            } else if (st == JXL_DEC_FRAME) {
                continue;
            } else if (st == JXL_DEC_NEED_PREVIEW_OUT_BUFFER) {
                if (have_basic && info.have_preview == JXL_TRUE && info.preview.xsize > 1u && info.preview.ysize > 1u) {
                    const uint64_t pb = static_cast<uint64_t>(info.preview.xsize) * info.preview.ysize * 4ull;
                    if (pb <= kThumbBudgetBytes) {
                        if (uint8_t* pbuf = qv::core::AllocFrameBytes(static_cast<size_t>(pb))) {
                            preview_fb.width = info.preview.xsize; preview_fb.height = info.preview.ysize;
                            preview_fb.source_width = info.xsize; preview_fb.source_height = info.ysize;
                            preview_fb.exif_orientation = frame.exif_orientation; preview_fb.is_partial_preview = true;
                            preview_fb.format = qv::core::PixelFormat::BGRA8;
                            preview_fb.planes[0] = {pbuf, info.preview.xsize, info.preview.ysize, info.preview.xsize * 4u};
                            preview_fb.total_cpu_bytes = static_cast<size_t>(pb);
                            JxlPixelFormat pfmt{4u, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0u};
                            (void)JxlDecoderSetPreviewOutBuffer(dec.get(), &pfmt, pbuf, static_cast<size_t>(pb));
                        }
                    }
                }
            } else if (st == JXL_DEC_PREVIEW_IMAGE) {
                if (preview_fb.IsValid()) {
                    simd::SwizzleRgbaToBgraInPlace(preview_fb.planes[0].ptr,
                                                   static_cast<size_t>(preview_fb.width) * preview_fb.height);
                    have_embedded_preview = true;
                    if (req.is_thumbnail && req.target_max_edge > 0u &&
                        std::max(preview_fb.width, preview_fb.height) >= req.target_max_edge) {
                        return return_preview_fb();
                    }
                }
            } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
                if (!have_basic) return std::unexpected(DecodeError::CorruptData);
                const uint64_t px = static_cast<uint64_t>(info.xsize) * info.ysize;
                const bool need_ds = preview_mode &&
                    (px > 2000000ull || (req.target_max_edge > 0u && std::max(info.xsize, info.ysize) > req.target_max_edge));

                if (need_ds) {
                    uint32_t cap = req.target_max_edge > 0u ? req.target_max_edge : 4096u;
                    if (req.fast_first_frame_preview && req.target_max_edge == 0u) {
                        cap = std::clamp<uint32_t>(std::max<uint32_t>(1u, std::max(info.xsize, info.ysize) / 8u), 512u, 4096u);
                    }
                    const uint32_t max_src = std::max(info.xsize, info.ysize);
                    uint32_t dw = info.xsize, dh = info.ysize;
                    if (max_src > cap) {
                        const double sc = static_cast<double>(cap) / static_cast<double>(max_src);
                        dw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(info.xsize * sc)));
                        dh = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(info.ysize * sc)));
                    }
                    const uint64_t ob = static_cast<uint64_t>(dw) * dh * 4ull;
                    if (ob > kThumbBudgetBytes) return std::unexpected(DecodeError::BudgetExceeded);
                    uint8_t* dst = qv::core::AllocFrameBytes(static_cast<size_t>(ob));
                    if (!dst) return std::unexpected(DecodeError::OutOfMemory);
                    std::memset(dst, 0, static_cast<size_t>(ob));

                    frame.width = dw; frame.height = dh; frame.is_partial_preview = true;
                    frame.format = qv::core::PixelFormat::BGRA8;
                    frame.planes[0] = {dst, dw, dh, dw * 4u}; frame.total_cpu_bytes = static_cast<size_t>(ob);
                    cb_ctx = {dst, dw, dh, dw * 4u, 0u, 0u, info.xsize, info.ysize, req.cancel_flag};
                    using_callback = true;
                    JxlPixelFormat fmt{4u, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0u};
                    if (JXL_DEC_SUCCESS != JxlDecoderSetImageOutCallback(dec.get(), &fmt, &StreamSampleRgbaToBgraCallback, &cb_ctx)) {
                        return std::unexpected(DecodeError::CorruptData);
                    }
                } else {
                    const bool fp16 = (info.bits_per_sample > 8u) && !req.is_thumbnail && req.prefer_hdr_fp16;
                    const uint32_t bpp = fp16 ? 8u : 4u;
                    const uint64_t ob = px * bpp;
                    if (req.is_thumbnail && ob > kThumbBudgetBytes) return std::unexpected(DecodeError::BudgetExceeded);
                    uint8_t* dst = qv::core::AllocFrameBytes(static_cast<size_t>(ob));
                    if (!dst) return std::unexpected(DecodeError::OutOfMemory);
                    frame.width = info.xsize; frame.height = info.ysize;
                    frame.format = fp16 ? qv::core::PixelFormat::RGBA16F : qv::core::PixelFormat::BGRA8;
                    frame.planes[0] = {dst, info.xsize, info.ysize, info.xsize * bpp};
                    frame.total_cpu_bytes = static_cast<size_t>(ob);
                    JxlPixelFormat fmt{4u, fp16 ? JXL_TYPE_FLOAT16 : JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0u};
                    if (JXL_DEC_SUCCESS != JxlDecoderSetImageOutBuffer(dec.get(), &fmt, dst, static_cast<size_t>(ob))) {
                        return std::unexpected(DecodeError::CorruptData);
                    }
                }
            } else if (st == JXL_DEC_FRAME_PROGRESSION) {
                if (preview_mode) {
                    const size_t ratio = JxlDecoderGetIntendedDownsamplingRatio(dec.get());
                    if (ratio >= 4u && ratio <= 16u) {
                        if (TryFlushNativeDcFrame(dec.get(), req, frame)) {
                            if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
                            return frame;
                        }
                        if (using_callback && JXL_DEC_SUCCESS == JxlDecoderFlushImage(dec.get()) && cb_ctx.rows_written > 0u) {
                            if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
                            frame.is_partial_preview = true;
                            return frame;
                        }
                    }
                }
            } else if (st == JXL_DEC_FULL_IMAGE || st == JXL_DEC_SUCCESS) {
                if (frame.IsValid()) {
                    if (!using_callback && frame.format == qv::core::PixelFormat::BGRA8 &&
                        !SwizzleRgbaToBgraParallel(frame.planes[0].ptr, static_cast<size_t>(frame.width) * frame.height, req.cancel_flag)) {
                        return std::unexpected(DecodeError::Cancelled);
                    }
                    return frame;
                }
                if (have_embedded_preview) return return_preview_fb();
                return std::unexpected(DecodeError::CorruptData);
            } else if (st == JXL_DEC_NEED_MORE_INPUT) {
                if (!feeder.FeedNext(dec.get())) {
                    if (req.is_thumbnail && have_basic && file_size > kHugeNoDcFileThreshold &&
                        (static_cast<uint64_t>(info.xsize) * info.ysize) > kHugeNoDcPixelThreshold) {
                        return std::unexpected(DecodeError::BudgetExceeded);
                    }
                    if (have_embedded_preview) return return_preview_fb();
                    return std::unexpected(DecodeError::CorruptData);
                }
            } else {
                return std::unexpected(DecodeError::CorruptData);
            }
        }
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) override {
        if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
        if (req.dst_width == 0 || req.dst_height == 0) return std::unexpected(DecodeError::CorruptData);

        auto dec = JxlDecoderMake(nullptr);
        auto runner = JxlResizableParallelRunnerMake(nullptr);
        if (!dec || !runner) return std::unexpected(DecodeError::OutOfMemory);
        if (JXL_DEC_SUCCESS != JxlDecoderSetParallelRunner(dec.get(), JxlResizableParallelRunner, runner.get()) ||
            JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(
                dec.get(), JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE)) {
            return std::unexpected(DecodeError::CorruptData);
        }
        (void)JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE);

        StreamFeeder feeder(src, src.Size());
        if (!feeder.FeedNext(dec.get())) return std::unexpected(DecodeError::CorruptData);

        JxlBasicInfo info{};
        bool have_basic = false;
        qv::core::PixelFrame frame{};
        frame.free_fn = &qv::core::FreeFrameBytes;
        StreamCallbackCtx cb_ctx{};

        for (;;) {
            if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
            const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
            if (st == JXL_DEC_BASIC_INFO) {
                if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec.get(), &info) || info.xsize == 0 || info.ysize == 0) {
                    return std::unexpected(DecodeError::CorruptData);
                }
                have_basic = true;
                frame.source_width = info.xsize; frame.source_height = info.ysize;
                frame.exif_orientation = static_cast<uint8_t>(std::clamp<int>(info.orientation, 1, 8));
                if (info.alpha_premultiplied == JXL_TRUE) (void)JxlDecoderSetUnpremultiplyAlpha(dec.get(), JXL_TRUE);
                JxlResizableParallelRunnerSetThreads(
                    runner.get(), SelectJxlThreadCount(static_cast<uint64_t>(info.xsize) * info.ysize, false));
            } else if (st == JXL_DEC_COLOR_ENCODING) {
                if (have_basic) ExtractJxlColorMeta(dec.get(), info, frame);
            } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
                if (!have_basic) return std::unexpected(DecodeError::CorruptData);
                const float l = std::clamp(req.norm_rect[0], 0.0f, 1.0f), t = std::clamp(req.norm_rect[1], 0.0f, 1.0f);
                const float r = std::clamp(req.norm_rect[2], l, 1.0f), b = std::clamp(req.norm_rect[3], t, 1.0f);
                const uint32_t rx = std::min<uint32_t>(info.xsize - 1u, static_cast<uint32_t>(l * info.xsize));
                const uint32_t ry = std::min<uint32_t>(info.ysize - 1u, static_cast<uint32_t>(t * info.ysize));
                const uint32_t rx1 = std::max<uint32_t>(rx + 1u, std::min<uint32_t>(info.xsize, static_cast<uint32_t>(std::ceil(r * info.xsize))));
                const uint32_t ry1 = std::max<uint32_t>(ry + 1u, std::min<uint32_t>(info.ysize, static_cast<uint32_t>(std::ceil(b * info.ysize))));
                const uint64_t ob = static_cast<uint64_t>(req.dst_width) * req.dst_height * 4ull;
                uint8_t* dst = qv::core::AllocFrameBytes(static_cast<size_t>(ob));
                if (!dst) return std::unexpected(DecodeError::OutOfMemory);
                std::memset(dst, 0, static_cast<size_t>(ob));

                frame.width = req.dst_width; frame.height = req.dst_height;
                frame.format = qv::core::PixelFormat::BGRA8;
                frame.planes[0] = {dst, req.dst_width, req.dst_height, req.dst_width * 4u};
                frame.total_cpu_bytes = static_cast<size_t>(ob);
                cb_ctx = {dst, req.dst_width, req.dst_height, req.dst_width * 4u, rx, ry, rx1 - rx, ry1 - ry, req.cancel_flag};
                JxlPixelFormat fmt{4u, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0u};
                if (JXL_DEC_SUCCESS != JxlDecoderSetImageOutCallback(dec.get(), &fmt, &StreamSampleRgbaToBgraCallback, &cb_ctx)) {
                    return std::unexpected(DecodeError::CorruptData);
                }
            } else if (st == JXL_DEC_FULL_IMAGE || st == JXL_DEC_SUCCESS) {
                return frame.IsValid() ? std::expected<qv::core::PixelFrame, DecodeError>(std::move(frame))
                                       : std::unexpected(DecodeError::CorruptData);
            } else if (st == JXL_DEC_NEED_MORE_INPUT) {
                if (!feeder.FeedNext(dec.get())) return std::unexpected(DecodeError::CorruptData);
            } else {
                return std::unexpected(DecodeError::CorruptData);
            }
        }
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateJxlDecoder() {
    return std::make_unique<JxlDecoderImpl>();
}

} // namespace qv::codecs
