#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_core/pixel_frame.h"
#include <algorithm>
#include <cstring>
#include <vector>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "wuffs_config.h"
#include "wuffs-v0.4.c"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace qv::codecs {

namespace {

constexpr uint32_t kMaxWuffsAnimAxis = 16384u;
constexpr uint64_t kMaxWuffsAnimMappedBytes = 1024ull * 1024ull * 1024ull; // 1 GiB zero-copy MMF cap
constexpr uint64_t kMaxWuffsAnimHeapBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kStreamNoPrescanThreshold = 16ull * 1024ull * 1024ull;  // >16 MiB streams on demand
constexpr uint64_t kMaxWuffsWorkbufBytes = 128ull * 1024ull * 1024ull;
constexpr uint32_t kMaxWuffsAnimFrames = 10000u;

uint32_t NormalizeDelayMs(wuffs_base__flicks flicks) noexcept {
    if (flicks <= 0) return 100u;
    const uint64_t ms = static_cast<uint64_t>(flicks) / WUFFS_BASE__FLICKS_PER_MILLISECOND;
    return (ms < 10u) ? 100u : static_cast<uint32_t>(std::min<uint64_t>(ms, 60000u));
}

template <typename DecoderT>
class WuffsAnimationDecoder final : public IAnimationDecoder {
public:
    DecodeError Init(qv::core::IByteSource& src, bool ignore_checksum) {
        ignore_checksum_ = ignore_checksum;
        const uint64_t sz = src.Size();
        if (sz < 8u) return DecodeError::CorruptData;

        if (src.IsMapped()) {
            if (sz > kMaxWuffsAnimMappedBytes) return DecodeError::BudgetExceeded;
            data_view_ = src.MappedView();
        } else {
            if (sz > kMaxWuffsAnimHeapBytes) return DecodeError::BudgetExceeded;
            owned_bytes_.resize(static_cast<size_t>(sz));
            const size_t got = src.ReadAt(0, owned_bytes_);
            owned_bytes_.resize(got);
            data_view_ = owned_bytes_;
        }
        if (data_view_.size() < 8u) return DecodeError::CorruptData;

        auto probe_dec = DecoderT::alloc();
        if (!probe_dec) return DecodeError::OutOfMemory;
        if (ignore_checksum_) probe_dec->set_quirk(WUFFS_BASE__QUIRK_IGNORE_CHECKSUM, 1);

        wuffs_base__io_buffer io = wuffs_base__ptr_u8__reader(
            const_cast<uint8_t*>(data_view_.data()), data_view_.size(), true);
        wuffs_base__image_config ic{};
        wuffs_base__status st = probe_dec->decode_image_config(&ic, &io);
        if (!wuffs_base__status__is_ok(&st)) return DecodeError::CorruptData;

        width_ = wuffs_base__pixel_config__width(&ic.pixcfg);
        height_ = wuffs_base__pixel_config__height(&ic.pixcfg);
        if (width_ == 0u || height_ == 0u || width_ > kMaxWuffsAnimAxis || height_ > kMaxWuffsAnimAxis) {
            return DecodeError::CorruptData;
        }
        has_alpha_ = (ic.pixcfg.pixel_format().transparency() != WUFFS_BASE__PIXEL_ALPHA_TRANSPARENCY__OPAQUE);
        loop_count_ = probe_dec->num_animation_loops();

        const uint64_t wb_len = probe_dec->workbuf_len().max_incl;
        if (wb_len > kMaxWuffsWorkbufBytes) return DecodeError::BudgetExceeded;
        workbuf_.resize(static_cast<size_t>(wb_len));

        wuffs_base__pixel_config__set(&ic.pixcfg, WUFFS_BASE__PIXEL_FORMAT__BGRA_NONPREMUL,
                                      WUFFS_BASE__PIXEL_SUBSAMPLING__NONE, width_, height_);
        const size_t canvas_bytes = static_cast<size_t>(width_) * height_ * 4u;
        canvas_.assign(canvas_bytes, 0u);
        prev_canvas_.assign(canvas_bytes, 0u);

        wuffs_base__pixel_buffer dummy_pb{};
        st = wuffs_base__pixel_buffer__set_from_slice(&dummy_pb, &ic.pixcfg,
                                                      wuffs_base__make_slice_u8(canvas_.data(), canvas_.size()));
        if (!wuffs_base__status__is_ok(&st)) return DecodeError::CorruptData;

        delays_ms_.clear();
        // Streaming fast-open for large files (>16 MiB): probe only 2 frames (zero full-file UI stall).
        streaming_mode_ = (data_view_.size() > kStreamNoPrescanThreshold);
        const size_t scan_limit = streaming_mode_ ? 2u : kMaxWuffsAnimFrames;
        while (delays_ms_.size() < scan_limit) {
            wuffs_base__frame_config fc{};
            st = probe_dec->decode_frame_config(&fc, &io);
            if (st.repr == wuffs_base__note__end_of_data) {
                stream_eof_known_ = true;
                break;
            }
            if (!wuffs_base__status__is_ok(&st)) break;
            delays_ms_.push_back(NormalizeDelayMs(fc.duration()));
            if (streaming_mode_ && delays_ms_.size() >= 2u) break;
            st = probe_dec->decode_frame(&dummy_pb, &io, WUFFS_BASE__PIXEL_BLEND__SRC,
                                         wuffs_base__make_slice_u8(workbuf_.data(), workbuf_.size()), nullptr);
            if (!wuffs_base__status__is_ok(&st)) break;
        }
        if (delays_ms_.size() <= 1u) return DecodeError::UnsupportedFormat;
        if (!streaming_mode_) stream_eof_known_ = true;

        return ResetStream() ? DecodeError::Ok : DecodeError::CorruptData;
    }

    uint32_t TotalFrames() const noexcept override {
        if (stream_eof_known_) return static_cast<uint32_t>(delays_ms_.size());
        return std::max<uint32_t>(static_cast<uint32_t>(delays_ms_.size()), next_frame_ + 2u);
    }
    uint32_t LoopCount() const noexcept override { return loop_count_; }
    uint32_t FrameDelayMs(uint32_t frame_index) const noexcept override {
        if (delays_ms_.empty()) return 100u;
        return delays_ms_[std::min<uint32_t>(frame_index, static_cast<uint32_t>(delays_ms_.size() - 1u))];
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeNextFrame(const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (!dec_) return std::unexpected(DecodeError::CorruptData);
        if (stream_eof_known_ && next_frame_ >= delays_ms_.size()) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (!StepOneFrame()) return std::unexpected(DecodeError::CorruptData);
        return SnapshotCanvas();
    }

    std::expected<qv::core::PixelFrame, DecodeError> SeekToFrame(
        uint32_t frame_index, const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (delays_ms_.empty()) return std::unexpected(DecodeError::CorruptData);
        if (stream_eof_known_ && frame_index >= delays_ms_.size()) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (frame_index < next_frame_) {
            if (!ResetStream()) return std::unexpected(DecodeError::CorruptData);
        }
        while (next_frame_ <= frame_index) {
            if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
            if (!StepOneFrame()) return std::unexpected(DecodeError::CorruptData);
        }
        return SnapshotCanvas();
    }

private:
    bool ResetStream() {
        dec_ = DecoderT::alloc();
        if (!dec_) return false;
        if (ignore_checksum_) dec_->set_quirk(WUFFS_BASE__QUIRK_IGNORE_CHECKSUM, 1);
        io_ = wuffs_base__ptr_u8__reader(const_cast<uint8_t*>(data_view_.data()), data_view_.size(), true);
        wuffs_base__status st = dec_->decode_image_config(&img_cfg_, &io_);
        if (!wuffs_base__status__is_ok(&st)) return false;
        wuffs_base__pixel_config__set(&img_cfg_.pixcfg, WUFFS_BASE__PIXEL_FORMAT__BGRA_NONPREMUL,
                                      WUFFS_BASE__PIXEL_SUBSAMPLING__NONE, width_, height_);
        std::memset(canvas_.data(), 0, canvas_.size());
        std::memset(prev_canvas_.data(), 0, prev_canvas_.size());
        st = wuffs_base__pixel_buffer__set_from_slice(&pb_, &img_cfg_.pixcfg,
                                                      wuffs_base__make_slice_u8(canvas_.data(), canvas_.size()));
        if (!wuffs_base__status__is_ok(&st)) return false;
        pending_disposal_ = WUFFS_BASE__ANIMATION_DISPOSAL__NONE;
        pending_bounds_ = wuffs_base__rect_ie_u32{0, 0, 0, 0};
        next_frame_ = 0u;
        return true;
    }

    void ApplyPendingDisposal() noexcept {
        if (pending_disposal_ == WUFFS_BASE__ANIMATION_DISPOSAL__RESTORE_PREVIOUS) {
            std::memcpy(canvas_.data(), prev_canvas_.data(), canvas_.size());
        } else if (pending_disposal_ == WUFFS_BASE__ANIMATION_DISPOSAL__RESTORE_BACKGROUND) {
            const uint32_t x0 = std::min(pending_bounds_.min_incl_x, width_);
            const uint32_t y0 = std::min(pending_bounds_.min_incl_y, height_);
            const uint32_t x1 = std::min(pending_bounds_.max_excl_x, width_);
            const uint32_t y1 = std::min(pending_bounds_.max_excl_y, height_);
            if (x1 > x0 && y1 > y0) {
                const size_t row_bytes = static_cast<size_t>(x1 - x0) * 4u;
                for (uint32_t y = y0; y < y1; ++y) {
                    std::memset(canvas_.data() + (static_cast<size_t>(y) * width_ + x0) * 4u, 0, row_bytes);
                }
            }
        }
        pending_disposal_ = WUFFS_BASE__ANIMATION_DISPOSAL__NONE;
    }

    bool StepOneFrame() {
        ApplyPendingDisposal();
        wuffs_base__frame_config fc{};
        wuffs_base__status st = dec_->decode_frame_config(&fc, &io_);
        if (st.repr == wuffs_base__note__end_of_data) {
            stream_eof_known_ = true;
            if (delays_ms_.size() > next_frame_) delays_ms_.resize(next_frame_);
            return false;
        }
        if (!wuffs_base__status__is_ok(&st)) return false;

        const uint32_t delay = NormalizeDelayMs(fc.duration());
        if (next_frame_ >= delays_ms_.size()) {
            delays_ms_.push_back(delay);
        } else {
            delays_ms_[next_frame_] = delay;
        }

        const wuffs_base__animation_disposal disp = fc.disposal();
        if (disp == WUFFS_BASE__ANIMATION_DISPOSAL__RESTORE_PREVIOUS) {
            std::memcpy(prev_canvas_.data(), canvas_.data(), canvas_.size());
        }
        const wuffs_base__pixel_blend blend = fc.overwrite_instead_of_blend()
            ? WUFFS_BASE__PIXEL_BLEND__SRC
            : WUFFS_BASE__PIXEL_BLEND__SRC_OVER;
        st = dec_->decode_frame(&pb_, &io_, blend,
                                wuffs_base__make_slice_u8(workbuf_.data(), workbuf_.size()), nullptr);
        if (!wuffs_base__status__is_ok(&st)) return false;

        pending_disposal_ = disp;
        pending_bounds_ = fc.bounds();
        ++next_frame_;
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> SnapshotCanvas() const {
        auto frame = qv::core::AllocateBgra8Frame(width_, height_);
        if (!frame.IsValid()) return std::unexpected(DecodeError::OutOfMemory);
        const uint32_t stride = width_ * 4u;
        for (uint32_t y = 0; y < height_; ++y) {
            std::memcpy(frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride,
                        canvas_.data() + static_cast<size_t>(y) * stride, stride);
        }
        frame.color.nominal_bits = 8;
        frame.color.has_alpha = has_alpha_;
        frame.color.is_premultiplied = false;
        return frame;
    }

    std::span<const uint8_t>      data_view_;
    std::vector<uint8_t>          owned_bytes_;
    std::vector<uint8_t>          workbuf_;
    std::vector<uint8_t>          canvas_;
    std::vector<uint8_t>          prev_canvas_;
    std::vector<uint32_t>         delays_ms_;
    uint32_t                      width_ = 0;
    uint32_t                      height_ = 0;
    uint32_t                      loop_count_ = 0;
    uint32_t                      next_frame_ = 0;
    bool                          has_alpha_ = true;
    bool                          ignore_checksum_ = false;
    bool                          streaming_mode_ = false;
    bool                          stream_eof_known_ = false;
    wuffs_base__io_buffer         io_{};
    wuffs_base__image_config      img_cfg_{};
    wuffs_base__pixel_buffer      pb_{};
    wuffs_base__animation_disposal pending_disposal_ = WUFFS_BASE__ANIMATION_DISPOSAL__NONE;
    wuffs_base__rect_ie_u32       pending_bounds_{};
    decltype(DecoderT::alloc())   dec_{};
};

} // namespace

std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateGifAnimationDecoder(
    qv::core::IByteSource& src) {
    auto dec = std::make_unique<WuffsAnimationDecoder<wuffs_gif__decoder>>();
    const DecodeError err = dec->Init(src, false);
    if (err != DecodeError::Ok) return std::unexpected(err);
    return dec;
}

std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateApngAnimationDecoder(
    qv::core::IByteSource& src) {
    auto dec = std::make_unique<WuffsAnimationDecoder<wuffs_png__decoder>>();
    const DecodeError err = dec->Init(src, true);
    if (err != DecodeError::Ok) return std::unexpected(err);
    return dec;
}

} // namespace qv::codecs
