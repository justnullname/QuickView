#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_core/pixel_frame.h"
#include <webp/decode.h>
#include <webp/demux.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

constexpr size_t   kMaxSnapshotBudgetBytes = 256ull * 1024ull * 1024ull;
constexpr uint32_t kInitialSnapshotInterval = 20u;
constexpr uint32_t kMaxAnimCanvasAxis = 16384u;

struct RectI {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

void ClearRectTransparent(std::vector<uint8_t>& canvas, uint32_t cw, uint32_t ch, const RectI& r) noexcept {
    const int x0 = std::clamp(r.x, 0, static_cast<int>(cw));
    const int y0 = std::clamp(r.y, 0, static_cast<int>(ch));
    const int x1 = std::clamp(r.x + r.w, 0, static_cast<int>(cw));
    const int y1 = std::clamp(r.y + r.h, 0, static_cast<int>(ch));
    if (x1 <= x0 || y1 <= y0) return;
    const size_t row_bytes = static_cast<size_t>(x1 - x0) * 4u;
    for (int y = y0; y < y1; ++y) {
        std::memset(canvas.data() + (static_cast<size_t>(y) * cw + static_cast<size_t>(x0)) * 4u, 0, row_bytes);
    }
}

// Straight-alpha BGRA8 composition onto canvas (v7 invariant: is_premultiplied = false).
void CompositeStraightBgra(std::vector<uint8_t>& canvas, uint32_t cw, uint32_t ch,
                           const uint8_t* src, int fw, int fh, int x_off, int y_off,
                           WebPMuxAnimBlend blend) noexcept {
    if (!src || fw <= 0 || fh <= 0) return;
    const int x0 = std::clamp(x_off, 0, static_cast<int>(cw));
    const int y0 = std::clamp(y_off, 0, static_cast<int>(ch));
    const int x1 = std::clamp(x_off + fw, 0, static_cast<int>(cw));
    const int y1 = std::clamp(y_off + fh, 0, static_cast<int>(ch));
    if (x1 <= x0 || y1 <= y0) return;

    const int copy_w = x1 - x0;
    const int src_x0 = x0 - x_off;

    if (blend == WEBP_MUX_NO_BLEND) {
        for (int y = y0; y < y1; ++y) {
            uint8_t* dst_row = canvas.data() + (static_cast<size_t>(y) * cw + static_cast<size_t>(x0)) * 4u;
            const uint8_t* src_row = src + (static_cast<size_t>(y - y_off) * fw + static_cast<size_t>(src_x0)) * 4u;
            std::memcpy(dst_row, src_row, static_cast<size_t>(copy_w) * 4u);
        }
        return;
    }

    for (int y = y0; y < y1; ++y) {
        uint8_t* dst_row = canvas.data() + (static_cast<size_t>(y) * cw + static_cast<size_t>(x0)) * 4u;
        const uint8_t* src_row = src + (static_cast<size_t>(y - y_off) * fw + static_cast<size_t>(src_x0)) * 4u;
        for (int x = 0; x < copy_w; ++x) {
            const uint8_t* sp = src_row + static_cast<size_t>(x) * 4u;
            uint8_t* dp = dst_row + static_cast<size_t>(x) * 4u;
            const uint32_t sa = sp[3];
            if (sa == 0u) continue;
            const uint32_t da = dp[3];
            if (sa == 255u || da == 0u) {
                std::memcpy(dp, sp, 4u);
                continue;
            }
            const uint32_t inv_sa = 255u - sa;
            const uint32_t da_scaled = (da * inv_sa + 127u) / 255u;
            const uint32_t out_a = sa + da_scaled;
            if (out_a == 0u) {
                dp[0] = dp[1] = dp[2] = dp[3] = 0u;
                continue;
            }
            for (int c = 0; c < 3; ++c) {
                const uint32_t num = sp[c] * sa + dp[c] * da_scaled;
                dp[c] = static_cast<uint8_t>(std::min<uint32_t>(255u, (num + out_a / 2u) / out_a));
            }
            dp[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, out_a));
        }
    }
}

class WebPAnimationDecoder final : public IAnimationDecoder {
public:
    WebPAnimationDecoder() = default;
    ~WebPAnimationDecoder() override {
        ReleaseIter();
        if (demux_) WebPDemuxDelete(demux_);
    }

    DecodeError Init(qv::core::IByteSource& src) {
        if (src.Size() > internal::kMaxInMemorySourceBytes) return DecodeError::BudgetExceeded;
        std::span<const uint8_t> view;
        if (!internal::LoadSourceBytesBounded(src, internal::kMaxInMemorySourceBytes, view, bytes_)) {
            return DecodeError::CorruptData;
        }
        if (bytes_.empty()) {
            bytes_.assign(view.begin(), view.end());
        }
        if (bytes_.size() < 16u) return DecodeError::CorruptData;

        WebPData wd{bytes_.data(), bytes_.size()};
        demux_ = WebPDemux(&wd);
        if (!demux_) return DecodeError::CorruptData;

        const uint32_t flags = WebPDemuxGetI(demux_, WEBP_FF_FORMAT_FLAGS);
        total_frames_ = WebPDemuxGetI(demux_, WEBP_FF_FRAME_COUNT);
        if (!(flags & ANIMATION_FLAG) || total_frames_ <= 1u) {
            return DecodeError::UnsupportedFormat;
        }
        width_ = WebPDemuxGetI(demux_, WEBP_FF_CANVAS_WIDTH);
        height_ = WebPDemuxGetI(demux_, WEBP_FF_CANVAS_HEIGHT);
        if (width_ == 0u || height_ == 0u) {
            return DecodeError::CorruptData;
        }
        if (width_ > kMaxAnimCanvasAxis || height_ > kMaxAnimCanvasAxis ||
            internal::ExceedsAnimCanvasBudget(width_, height_)) {
            return DecodeError::BudgetExceeded;
        }
        loop_count_ = WebPDemuxGetI(demux_, WEBP_FF_LOOP_COUNT);
        has_alpha_ = (flags & ALPHA_FLAG) != 0u;

        // Pre-scan frame delays (0ms or <10ms -> 100ms).
        delays_ms_.resize(total_frames_, 100u);
        WebPIterator it{};
        if (WebPDemuxGetFrame(demux_, 1, &it)) {
            uint32_t idx = 0;
            do {
                if (idx < total_frames_) {
                    const uint32_t d = static_cast<uint32_t>(std::max(0, it.duration));
                    delays_ms_[idx] = (d < 10u) ? 100u : d;
                }
                ++idx;
            } while (WebPDemuxNextFrame(&it));
            WebPDemuxReleaseIterator(&it);
        }

        canvas_.assign(static_cast<size_t>(width_) * height_ * 4u, 0u);
        if (!WebPDemuxGetFrame(demux_, 1, &iter_)) return DecodeError::CorruptData;
        iter_valid_ = true;
        return DecodeError::Ok;
    }

    uint32_t TotalFrames() const noexcept override { return total_frames_; }
    uint32_t LoopCount() const noexcept override { return loop_count_; }
    uint32_t FrameDelayMs(uint32_t frame_index) const noexcept override {
        if (frame_index >= delays_ms_.size()) return 100u;
        return delays_ms_[frame_index];
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeNextFrame(const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (!iter_valid_ || current_index_ >= total_frames_) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (!AdvanceOneFrame(cancel_flag)) {
            if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
            return std::unexpected(DecodeError::CorruptData);
        }
        return CloneCanvasToFrame();
    }

    std::expected<qv::core::PixelFrame, DecodeError> SeekToFrame(
        uint32_t frame_index, const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (total_frames_ == 0u) return std::unexpected(DecodeError::CorruptData);
        if (frame_index >= total_frames_) frame_index = total_frames_ - 1u;

        // Lazily activate 256 MiB sparse snapshot index on first backward seek.
        if (frame_index < current_index_) {
            snapshots_enabled_ = true;
        }
        if (frame_index == current_index_) {
            return DecodeNextFrame(cancel_flag);
        }

        // Choose nearest starting point: current_index_ (if <= target) or best sparse snapshot <= target.
        const Snapshot* best_snap = nullptr;
        for (size_t i = snapshots_.size(); i > 0; --i) {
            if (snapshots_[i - 1u].index <= frame_index) {
                best_snap = &snapshots_[i - 1u];
                break;
            }
        }

        const bool use_current = (current_index_ <= frame_index);
        if (best_snap && (!use_current || best_snap->index > current_index_)) {
            current_index_ = best_snap->index;
            canvas_ = best_snap->canvas;
            last_disposal_ = WEBP_MUX_DISPOSE_NONE;
            last_rect_ = {};
            ReleaseIter();
            iter_valid_ = WebPDemuxGetFrame(demux_, static_cast<int>(current_index_ + 1u), &iter_) != 0;
        } else if (!use_current) {
            current_index_ = 0u;
            std::memset(canvas_.data(), 0, canvas_.size());
            last_disposal_ = WEBP_MUX_DISPOSE_NONE;
            last_rect_ = {};
            ReleaseIter();
            iter_valid_ = WebPDemuxGetFrame(demux_, 1, &iter_) != 0;
        }

        while (current_index_ < frame_index) {
            if (!AdvanceOneFrame(cancel_flag)) {
                if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
                return std::unexpected(DecodeError::CorruptData);
            }
        }
        return DecodeNextFrame(cancel_flag);
    }

private:
    struct Snapshot {
        uint32_t             index = 0;
        std::vector<uint8_t> canvas;
    };

    void ReleaseIter() noexcept {
        if (iter_valid_) {
            WebPDemuxReleaseIterator(&iter_);
            std::memset(&iter_, 0, sizeof(iter_));
            iter_valid_ = false;
        }
    }

    void MaybeRecordSnapshot() {
        if (!snapshots_enabled_) return;
        if ((current_index_ % snapshot_interval_) != 0u) return;
        for (const auto& s : snapshots_) {
            if (s.index == current_index_) return;
        }
        Snapshot snap{};
        snap.index = current_index_;
        snap.canvas = canvas_;
        snapshot_bytes_ += snap.canvas.size();
        snapshots_.push_back(std::move(snap));
        std::sort(snapshots_.begin(), snapshots_.end(),
                  [](const Snapshot& a, const Snapshot& b) { return a.index < b.index; });

        // Enforce 256 MiB memory wall: decimate by half and double interval.
        if (snapshot_bytes_ > kMaxSnapshotBudgetBytes && snapshots_.size() > 1u) {
            std::vector<Snapshot> thinned;
            thinned.reserve((snapshots_.size() + 1u) / 2u);
            snapshot_bytes_ = 0;
            for (size_t i = 0; i < snapshots_.size(); i += 2u) {
                snapshot_bytes_ += snapshots_[i].canvas.size();
                thinned.push_back(std::move(snapshots_[i]));
            }
            snapshots_ = std::move(thinned);
            snapshot_interval_ *= 2u;
        }
    }

    bool AdvanceOneFrame(const bool* cancel_flag) {
        if (cancel_flag && *cancel_flag) return false;
        if (!iter_valid_ || current_index_ >= total_frames_) return false;

        if (current_index_ > 0u && last_disposal_ == WEBP_MUX_DISPOSE_BACKGROUND) {
            ClearRectTransparent(canvas_, width_, height_, last_rect_);
        }
        MaybeRecordSnapshot();

        int fw = 0;
        int fh = 0;
        uint8_t* bgra = WebPDecodeBGRA(iter_.fragment.bytes, iter_.fragment.size, &fw, &fh);
        if (!bgra) return false;

        CompositeStraightBgra(canvas_, width_, height_, bgra, fw, fh,
                              iter_.x_offset, iter_.y_offset, iter_.blend_method);
        WebPFree(bgra);

        last_disposal_ = iter_.dispose_method;
        last_rect_ = RectI{iter_.x_offset, iter_.y_offset, fw, fh};
        ++current_index_;
        if (current_index_ < total_frames_) {
            iter_valid_ = (WebPDemuxNextFrame(&iter_) != 0);
        }
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> CloneCanvasToFrame() const {
        const size_t nbytes = canvas_.size();
        uint8_t* dst = qv::core::AllocFrameBytes(nbytes);
        if (!dst) return std::unexpected(DecodeError::OutOfMemory);
        std::memcpy(dst, canvas_.data(), nbytes);

        qv::core::PixelFrame frame{};
        frame.width = width_;
        frame.height = height_;
        frame.source_width = width_;
        frame.source_height = height_;
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {dst, width_, height_, width_ * 4u};
        frame.color.primaries = qv::core::ColorPrimaries::SRGB;
        frame.color.transfer = qv::core::TransferFn::SRGB;
        frame.color.has_alpha = has_alpha_;
        frame.color.is_premultiplied = false;
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = nbytes;
        return frame;
    }

    std::vector<uint8_t>  bytes_;
    WebPDemuxer*          demux_ = nullptr;
    WebPIterator          iter_{};
    bool                  iter_valid_ = false;
    uint32_t              width_ = 0;
    uint32_t              height_ = 0;
    uint32_t              total_frames_ = 0;
    uint32_t              loop_count_ = 0;
    uint32_t              current_index_ = 0;
    bool                  has_alpha_ = false;
    WebPMuxAnimDispose    last_disposal_ = WEBP_MUX_DISPOSE_NONE;
    RectI                 last_rect_{};
    std::vector<uint32_t> delays_ms_;
    std::vector<uint8_t>  canvas_;
    bool                  snapshots_enabled_ = false;
    uint32_t              snapshot_interval_ = kInitialSnapshotInterval;
    size_t                snapshot_bytes_ = 0;
    std::vector<Snapshot> snapshots_;
};

} // namespace

std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateWebPAnimationDecoder(
    qv::core::IByteSource& src) {
    auto anim = std::make_unique<WebPAnimationDecoder>();
    const DecodeError err = anim->Init(src);
    if (err != DecodeError::Ok) return std::unexpected(err);
    return anim;
}

} // namespace qv::codecs
