#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <jxl/resizable_parallel_runner.h>
#include <jxl/resizable_parallel_runner_cxx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint64_t kMaxJxlHeaderScanBytes = 512ull * 1024ull;
constexpr size_t   kJxlHeaderChunkBytes = 64u * 1024u;
constexpr size_t   kJxlMasterStreamChunkBytes = 2u * 1024u * 1024u;

inline bool IsCancelled(const bool* flag) noexcept {
    return flag && std::atomic_ref<bool>(*const_cast<bool*>(flag)).load(std::memory_order_acquire);
}

enum class HeaderReadStatus : uint8_t {
    Ok = 0,
    Cancelled,
    Corrupt
};

HeaderReadStatus ReadJxlBasicInfoBounded(
    qv::core::IByteSource& src,
    JxlBasicInfo& out_info,
    const bool* cancel_flag) {
    if (IsCancelled(cancel_flag)) return HeaderReadStatus::Cancelled;
    const uint64_t file_size = src.Size();
    if (file_size < 2u) return HeaderReadStatus::Corrupt;

    auto dec = JxlDecoderMake(nullptr);
    if (!dec || JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO)) {
        return HeaderReadStatus::Corrupt;
    }

    const uint64_t limit = std::min<uint64_t>(file_size, kMaxJxlHeaderScanBytes);
    std::span<const uint8_t> mapped_view{};
    if (src.IsMapped()) {
        mapped_view = src.MappedView();
        if (mapped_view.size() > limit) {
            mapped_view = mapped_view.subspan(0u, static_cast<size_t>(limit));
        }
    }

    uint64_t offset = 0u;
    bool closed = false;
    std::vector<uint8_t> buf;

    auto feed_next = [&]() -> bool {
        const size_t unconsumed = JxlDecoderReleaseInput(dec.get());
        if (!mapped_view.empty()) {
            if (offset >= mapped_view.size()) {
                if (!closed) {
                    JxlDecoderCloseInput(dec.get());
                    closed = true;
                }
                return false;
            }
            const size_t base = static_cast<size_t>(offset) - unconsumed;
            const size_t next_end = std::min<size_t>(
                mapped_view.size(), static_cast<size_t>(offset) + kJxlHeaderChunkBytes);
            offset = next_end;
            if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec.get(), mapped_view.data() + base, next_end - base)) {
                return false;
            }
            if (offset >= mapped_view.size()) {
                JxlDecoderCloseInput(dec.get());
                closed = true;
            }
            return true;
        }

        if (offset >= limit) {
            if (!closed) {
                JxlDecoderCloseInput(dec.get());
                closed = true;
            }
            return false;
        }

        std::vector<uint8_t> next;
        if (unconsumed > 0u && unconsumed <= buf.size()) {
            next.assign(buf.end() - static_cast<ptrdiff_t>(unconsumed), buf.end());
        }
        const size_t keep = next.size();
        const size_t want = static_cast<size_t>(std::min<uint64_t>(kJxlHeaderChunkBytes, limit - offset));
        next.resize(keep + want);
        const size_t got = src.ReadAt(offset, std::span<uint8_t>(next.data() + keep, want));
        next.resize(keep + got);
        offset += got;
        buf = std::move(next);
        if (got == 0u) {
            if (!closed) {
                JxlDecoderCloseInput(dec.get());
                closed = true;
            }
            return false;
        }
        if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec.get(), buf.data(), buf.size())) {
            return false;
        }
        if (offset >= limit) {
            JxlDecoderCloseInput(dec.get());
            closed = true;
        }
        return true;
    };

    if (!feed_next()) return HeaderReadStatus::Corrupt;

    for (;;) {
        if (IsCancelled(cancel_flag)) return HeaderReadStatus::Cancelled;
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
        if (st == JXL_DEC_BASIC_INFO) {
            if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec.get(), &out_info)) {
                return HeaderReadStatus::Corrupt;
            }
            return HeaderReadStatus::Ok;
        }
        if (st == JXL_DEC_NEED_MORE_INPUT) {
            if (!feed_next()) return HeaderReadStatus::Corrupt;
        } else {
            return HeaderReadStatus::Corrupt;
        }
    }
}

void ExtractJxlColorMetaGuarded(JxlDecoder* dec, const JxlBasicInfo& info, qv::core::PixelFrame& frame) {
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
            icc_size >= 128u && icc_size <= internal::kMaxIccBytes) {
            std::vector<uint8_t> icc_tmp(icc_size);
            if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsICCProfile(
                    dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, icc_tmp.data(), icc_size)) {
                (void)internal::AttachValidatedIcc(icc_tmp, frame);
            }
        }
    }
}

struct GiantMasterCallbackCtx {
    static constexpr uint32_t kBandRows = 256u; // Matches JXL VarDCT 256x256 group height
    uint8_t*                                dst_pixels = nullptr;
    uint32_t                                width = 0;
    uint32_t                                height = 0;
    uint32_t                                stride = 0;
    uint32_t                                band_count = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> band_px_written;
    const bool*                             cancel_flag = nullptr;
    bool (*memory_guard_fn)(void*) = nullptr;
    void*                                   memory_guard_ctx = nullptr;
    void (*flush_range_fn)(void*, void*, size_t) = nullptr;
    void*                                   flush_range_ctx = nullptr;
    void (*progress_fn)(void*, float) = nullptr;
    void*                                   progress_ctx = nullptr;
    std::atomic<uint32_t>                   bands_done{0};
    std::atomic<bool>                       cancelled{false};
    std::atomic<bool>                       mem_failed{false};
    std::atomic<uint64_t>                   span_calls{0};
};

void GiantMasterRgbaToBgraCallback(void* opaque, size_t x, size_t y,
                                   size_t num_pixels, const void* pixels) noexcept {
    auto* ctx = static_cast<GiantMasterCallbackCtx*>(opaque);
    if (!ctx || !ctx->dst_pixels || !pixels || num_pixels == 0u) return;
    if (ctx->cancelled.load(std::memory_order_relaxed) ||
        ctx->mem_failed.load(std::memory_order_relaxed)) {
        return;
    }
    if (IsCancelled(ctx->cancel_flag)) {
        ctx->cancelled.store(true, std::memory_order_release);
        return;
    }
    if (ctx->memory_guard_fn &&
        ((ctx->span_calls.fetch_add(1u, std::memory_order_relaxed) & 1023u) == 0u)) {
        if (!ctx->memory_guard_fn(ctx->memory_guard_ctx)) {
            ctx->mem_failed.store(true, std::memory_order_release);
            return;
        }
    }
    if (y >= ctx->height || x >= ctx->width) return;
    const size_t avail = static_cast<size_t>(ctx->width) - x;
    const size_t count = std::min<size_t>(num_pixels, avail);
    if (count == 0u) return;
    uint8_t* dst = ctx->dst_pixels + y * static_cast<size_t>(ctx->stride) + x * 4u;
    simd::SwizzleRgbaToBgraRow(static_cast<const uint8_t*>(pixels), dst, static_cast<uint32_t>(count));

    if ((ctx->flush_range_fn || ctx->progress_fn) && ctx->band_px_written) {
        const uint32_t b = static_cast<uint32_t>(y / GiantMasterCallbackCtx::kBandRows);
        if (b < ctx->band_count) {
            const uint32_t y0 = b * GiantMasterCallbackCtx::kBandRows;
            const uint32_t rows = std::min<uint32_t>(GiantMasterCallbackCtx::kBandRows, ctx->height - y0);
            const uint64_t expected = static_cast<uint64_t>(ctx->width) * static_cast<uint64_t>(rows);
            const uint64_t done = ctx->band_px_written[b].fetch_add(count, std::memory_order_acq_rel) + count;
            if (done == expected) {
                if (ctx->flush_range_fn) {
                    uint8_t* band_ptr = ctx->dst_pixels + static_cast<size_t>(y0) * static_cast<size_t>(ctx->stride);
                    const size_t band_bytes = static_cast<size_t>(rows) * static_cast<size_t>(ctx->stride);
                    ctx->flush_range_fn(ctx->flush_range_ctx, band_ptr, band_bytes);
                }
                if (ctx->progress_fn && ctx->band_count > 0u) {
                    const uint32_t bd = ctx->bands_done.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    const float ratio = std::min(1.0f, static_cast<float>(bd) / static_cast<float>(ctx->band_count));
                    ctx->progress_fn(ctx->progress_ctx, ratio);
                }
            }
        }
    }
}

// Single-pass BGRA8 giant master decode: streams directly into Sparse Temp-MMF via row callback
// (eliminating the post-decode 2.88 GiB RGBA->BGRA second memory pass) and caps runner threads <= 8.
std::expected<qv::core::PixelFrame, DecodeError> DecodeGiantMasterBgra8(
    qv::core::IByteSource& src, const DecodeRequest& req) {
    if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
    if (req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    const uint64_t file_size = src.Size();
    if (file_size < 2u) return std::unexpected(DecodeError::CorruptData);

    auto dec = JxlDecoderMake(nullptr);
    auto runner = JxlResizableParallelRunnerMake(nullptr);
    if (!dec || !runner) return std::unexpected(DecodeError::OutOfMemory);
    if (JXL_DEC_SUCCESS != JxlDecoderSetParallelRunner(dec.get(), JxlResizableParallelRunner, runner.get())) {
        return std::unexpected(DecodeError::CorruptData);
    }
    if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(
            dec.get(), JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE)) {
        return std::unexpected(DecodeError::CorruptData);
    }
    (void)JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE);
    (void)JxlDecoderSetCoalescing(dec.get(), JXL_TRUE);

    std::span<const uint8_t> mapped_view{};
    if (src.IsMapped()) mapped_view = src.MappedView();
    uint64_t offset = 0u;
    bool closed = false;
    std::vector<uint8_t> chunk_buf;

    auto feed_next = [&]() -> bool {
        const size_t unconsumed = JxlDecoderReleaseInput(dec.get());
        if (!mapped_view.empty()) {
            if (offset >= mapped_view.size()) {
                if (!closed) { JxlDecoderCloseInput(dec.get()); closed = true; }
                return false;
            }
            const size_t base = static_cast<size_t>(offset) - unconsumed;
            const size_t next_end = std::min<size_t>(
                mapped_view.size(), static_cast<size_t>(offset) + kJxlMasterStreamChunkBytes);
            offset = next_end;
            if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec.get(), mapped_view.data() + base, next_end - base)) {
                return false;
            }
            if (offset >= mapped_view.size()) { JxlDecoderCloseInput(dec.get()); closed = true; }
            return true;
        }
        if (offset >= file_size) {
            if (!closed) { JxlDecoderCloseInput(dec.get()); closed = true; }
            return false;
        }
        std::vector<uint8_t> next;
        if (unconsumed > 0u && unconsumed <= chunk_buf.size()) {
            next.assign(chunk_buf.end() - static_cast<ptrdiff_t>(unconsumed), chunk_buf.end());
        }
        const size_t keep = next.size();
        const size_t want = static_cast<size_t>(std::min<uint64_t>(kJxlMasterStreamChunkBytes, file_size - offset));
        next.resize(keep + want);
        const size_t got = src.ReadAt(offset, std::span<uint8_t>(next.data() + keep, want));
        next.resize(keep + got);
        offset += got;
        chunk_buf = std::move(next);
        if (got == 0u) {
            if (!closed) { JxlDecoderCloseInput(dec.get()); closed = true; }
            return false;
        }
        if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec.get(), chunk_buf.data(), chunk_buf.size())) {
            return false;
        }
        if (offset >= file_size) { JxlDecoderCloseInput(dec.get()); closed = true; }
        return true;
    };

    if (!feed_next()) return std::unexpected(DecodeError::CorruptData);

    JxlBasicInfo info{};
    bool have_basic = false;
    qv::core::PixelFrame frame{};
    frame.free_fn = &qv::core::FreeFrameBytes;
    GiantMasterCallbackCtx cb_ctx{};
    cb_ctx.cancel_flag = req.cancel_flag;
    cb_ctx.memory_guard_fn = req.memory_guard_fn;
    cb_ctx.memory_guard_ctx = req.memory_guard_ctx;
    cb_ctx.flush_range_fn = req.flush_range_fn;
    cb_ctx.flush_range_ctx = req.flush_range_ctx;
    cb_ctx.progress_fn = req.progress_fn;
    cb_ctx.progress_ctx = req.progress_ctx;

    for (;;) {
        if (IsCancelled(req.cancel_flag) || cb_ctx.cancelled.load(std::memory_order_acquire)) {
            return std::unexpected(DecodeError::Cancelled);
        }
        if (cb_ctx.mem_failed.load(std::memory_order_acquire) ||
            (req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx))) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
        if (st == JXL_DEC_BASIC_INFO) {
            if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec.get(), &info) ||
                info.xsize == 0u || info.ysize == 0u ||
                info.xsize > internal::kMaxJxlAxis || info.ysize > internal::kMaxJxlAxis) {
                return std::unexpected(DecodeError::CorruptData);
            }
            if (internal::ExceedsFrameBudget(info.xsize, info.ysize, 4u, req)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            have_basic = true;
            frame.source_width = info.xsize;
            frame.source_height = info.ysize;
            frame.exif_orientation = static_cast<uint8_t>(std::clamp<int>(info.orientation, 1, 8));
            if (info.alpha_premultiplied == JXL_TRUE) (void)JxlDecoderSetUnpremultiplyAlpha(dec.get(), JXL_TRUE);
            const uint32_t hw = std::thread::hardware_concurrency();
            const uint32_t nthreads = (req.max_decode_threads > 0u)
                                          ? static_cast<uint32_t>(req.max_decode_threads)
                                          : std::clamp<uint32_t>(hw ? hw : 4u, 2u, 8u);
            JxlResizableParallelRunnerSetThreads(runner.get(), nthreads);
        } else if (st == JXL_DEC_COLOR_ENCODING) {
            if (have_basic) ExtractJxlColorMetaGuarded(dec.get(), info, frame);
        } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!have_basic) return std::unexpected(DecodeError::CorruptData);
            if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
            if (req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            const uint64_t full_bytes = static_cast<uint64_t>(info.xsize) * static_cast<uint64_t>(info.ysize) * 4ull;
            uint8_t* dst = qv::core::AllocFrameBytes(static_cast<size_t>(full_bytes));
            if (!dst) return std::unexpected(DecodeError::OutOfMemory);
            frame.width = info.xsize;
            frame.height = info.ysize;
            frame.format = qv::core::PixelFormat::BGRA8;
            frame.planes[0] = {dst, info.xsize, info.ysize, info.xsize * 4u};
            frame.total_cpu_bytes = static_cast<size_t>(full_bytes);

            cb_ctx.dst_pixels = dst;
            cb_ctx.width = info.xsize;
            cb_ctx.height = info.ysize;
            cb_ctx.stride = info.xsize * 4u;
            if (cb_ctx.flush_range_fn || cb_ctx.progress_fn) {
                cb_ctx.band_count =
                    (info.ysize + GiantMasterCallbackCtx::kBandRows - 1u) / GiantMasterCallbackCtx::kBandRows;
                cb_ctx.band_px_written = std::make_unique<std::atomic<uint64_t>[]>(cb_ctx.band_count);
                for (uint32_t bi = 0u; bi < cb_ctx.band_count; ++bi) {
                    cb_ctx.band_px_written[bi].store(0u, std::memory_order_relaxed);
                }
                if (cb_ctx.progress_fn) cb_ctx.progress_fn(cb_ctx.progress_ctx, 0.0f);
            }
            JxlPixelFormat fmt{4u, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0u};
            if (JXL_DEC_SUCCESS != JxlDecoderSetImageOutCallback(
                    dec.get(), &fmt, &GiantMasterRgbaToBgraCallback, &cb_ctx)) {
                return std::unexpected(DecodeError::CorruptData);
            }
        } else if (st == JXL_DEC_FULL_IMAGE || st == JXL_DEC_SUCCESS) {
            if (IsCancelled(req.cancel_flag) || cb_ctx.cancelled.load(std::memory_order_acquire)) {
                return std::unexpected(DecodeError::Cancelled);
            }
            if (cb_ctx.mem_failed.load(std::memory_order_acquire)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            if (!frame.IsValid()) return std::unexpected(DecodeError::CorruptData);
            return frame;
        } else if (st == JXL_DEC_NEED_MORE_INPUT) {
            if (!feed_next()) return std::unexpected(DecodeError::CorruptData);
        } else {
            return std::unexpected(DecodeError::CorruptData);
        }
    }
}

class GuardedJxlDecoder final : public IDecoder {
public:
    explicit GuardedJxlDecoder(std::unique_ptr<IDecoder> inner)
        : inner_(inner ? std::move(inner) : CreateJxlDecoder()) {}

    std::string_view Name() const noexcept override {
        return inner_ ? inner_->Name() : std::string_view("libjxl");
    }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        return inner_ ? inner_->Probe(src, ext_utf8, out_info) : false;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
        if (!inner_) return std::unexpected(DecodeError::UnsupportedFormat);

        JxlBasicInfo info{};
        const HeaderReadStatus hdr_st = ReadJxlBasicInfoBounded(src, info, req.cancel_flag);
        if (hdr_st == HeaderReadStatus::Cancelled) return std::unexpected(DecodeError::Cancelled);
        if (hdr_st != HeaderReadStatus::Ok) return std::unexpected(DecodeError::CorruptData);

        if (info.xsize == 0u || info.ysize == 0u) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (info.xsize > internal::kMaxJxlAxis || info.ysize > internal::kMaxJxlAxis) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        const bool preview_mode = req.is_thumbnail || req.fast_first_frame_preview || (req.target_max_edge > 0u);
        if (!preview_mode) {
            const bool fp16 = (info.bits_per_sample > 8u) && !req.is_thumbnail && req.prefer_hdr_fp16;
            const uint32_t bpp = fp16 ? 8u : 4u;
            if (internal::ExceedsFrameBudget(info.xsize, info.ysize, bpp, req)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            if (req.allow_giant_master && !req.prefer_hdr_fp16) {
                return DecodeGiantMasterBgra8(src, req);
            }
        } else {
            const uint64_t px = static_cast<uint64_t>(info.xsize) * static_cast<uint64_t>(info.ysize);
            if (px > internal::kGiantFrameBudgetBytes / 4ull) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            const bool need_ds =
                (px > 2000000ull ||
                 (req.target_max_edge > 0u && std::max(info.xsize, info.ysize) > req.target_max_edge));
            uint32_t dw = info.xsize;
            uint32_t dh = info.ysize;
            if (need_ds) {
                uint32_t cap = (req.target_max_edge > 0u) ? req.target_max_edge : 4096u;
                if (req.fast_first_frame_preview && req.target_max_edge == 0u) {
                    cap = std::clamp<uint32_t>(
                        std::max<uint32_t>(1u, std::max(info.xsize, info.ysize) / 8u), 512u, 4096u);
                }
                const uint32_t max_src = std::max(info.xsize, info.ysize);
                if (max_src > cap) {
                    const double sc = static_cast<double>(cap) / static_cast<double>(max_src);
                    dw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(info.xsize * sc)));
                    dh = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(info.ysize * sc)));
                }
            }
            if (internal::ExceedsThumbnailBudget(dw, dh, 4u)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
        }

        return inner_->Decode(src, req);
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) override {
        if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
        if (!inner_) return std::unexpected(DecodeError::UnsupportedFormat);
        if (req.dst_width == 0u || req.dst_height == 0u) {
            return std::unexpected(DecodeError::CorruptData);
        }

        JxlBasicInfo info{};
        const HeaderReadStatus hdr_st = ReadJxlBasicInfoBounded(src, info, req.cancel_flag);
        if (hdr_st == HeaderReadStatus::Cancelled) return std::unexpected(DecodeError::Cancelled);
        if (hdr_st != HeaderReadStatus::Ok) return std::unexpected(DecodeError::CorruptData);

        if (info.xsize == 0u || info.ysize == 0u) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (internal::ExceedsRegionBudget(
                info.xsize, info.ysize, req.dst_width, req.dst_height, internal::kMaxJxlAxis)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        return inner_->DecodeRegion(src, req);
    }

private:
    std::unique_ptr<IDecoder> inner_;
};

} // namespace

std::unique_ptr<IDecoder> CreateGuardedJxlDecoder(std::unique_ptr<IDecoder> inner) {
    return std::make_unique<GuardedJxlDecoder>(std::move(inner));
}

} // namespace qv::codecs
