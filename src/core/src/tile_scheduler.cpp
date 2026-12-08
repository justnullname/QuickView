#include "qv_core/tile_scheduler.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace qv::core {

namespace {

class TileSchedulerImpl final : public TileScheduler {
public:
    explicit TileSchedulerImpl(std::unique_ptr<MipPyramid> pyramid)
        : pyramid_(std::move(pyramid)) {
        if (!pyramid_) {
            pyramid_ = CreateMipPyramid(nullptr, 0);
        }
    }

    void Reset(uint32_t full_w, uint32_t full_h, uint64_t generation_id,
               float base_preview_ratio) override {
        base_preview_ratio_ = base_preview_ratio > 0.0f ? base_preview_ratio : 0.0f;
        has_last_vp_ = false;
        last_vp_ = {};
        last_lod_ = 0xFFu;
        pyramid_->Reset(full_w, full_h, generation_id);
        pyramid_->SetBasePreviewRatio(base_preview_ratio_);
    }

    TileScheduleStepResult UpdateViewport(
        const ViewportRectNorm& vp,
        std::span<TileRequest> out_requests) override {
        TileScheduleStepResult result{};

        const float scale = std::max(vp.scale_x, vp.scale_y);
        if (base_preview_ratio_ > 0.0f && scale <= base_preview_ratio_ * 1.0001f) {
            has_last_vp_ = false;
            return result;
        }

        // Smart teleportation detection: if viewport center jumps > 0.5 * max(w, h), flush pending queue.
        if (has_last_vp_) {
            const float old_cx = (last_vp_.left + last_vp_.right) * 0.5f;
            const float old_cy = (last_vp_.top + last_vp_.bottom) * 0.5f;
            const float new_cx = (vp.left + vp.right) * 0.5f;
            const float new_cy = (vp.top + vp.bottom) * 0.5f;
            const float dx = new_cx - old_cx;
            const float dy = new_cy - old_cy;
            const float vp_w = std::max(0.0f, vp.right - vp.left);
            const float vp_h = std::max(0.0f, vp.bottom - vp.top);
            const float thresh = std::max(vp_w, vp_h) * 0.5f;
            if (thresh > 0.0f && (dx * dx + dy * dy) > (thresh * thresh)) {
                (void)pyramid_->ResetAllPending();
                result.teleported_flushed = true;
            }
        }

        uint8_t base_min_lod = kMaxLodLevel;
        if (base_preview_ratio_ > 0.0f) {
            const int computed = static_cast<int>(std::floor(std::log2(1.0f / base_preview_ratio_)));
            base_min_lod = static_cast<uint8_t>(std::clamp(computed, 0, static_cast<int>(kMaxLodLevel)));
        }
        const uint8_t new_lod = pyramid_->SelectBestLod(scale, base_min_lod);
        if (last_lod_ != 0xFFu && new_lod != last_lod_) {
            (void)pyramid_->ResetQueuedForLod(last_lod_);
            result.lod_switched = true;
        }
        last_lod_ = new_lod;
        result.active_lod = new_lod;

        result.planned_count = pyramid_->PlanVisibleRequests(vp, out_requests);
        last_vp_ = vp;
        has_last_vp_ = true;
        return result;
    }

    void SetUploadPaused(bool paused) noexcept override {
        upload_paused_ = paused;
    }

    bool IsUploadPaused() const noexcept override {
        return upload_paused_;
    }

    uint32_t PumpGpuUploads(
        TileUploadFn upload_fn,
        void* upload_ctx,
        uint32_t max_uploads) noexcept override {
        if (upload_paused_ || !upload_fn || max_uploads == 0) return 0;

        // Hard cap: never upload more than kMaxTileUploadsPerFrame (8) tiles in a single frame.
        const uint32_t budget = std::min<uint32_t>(max_uploads, kMaxTileUploadsPerFrame);
        std::array<CpuReadyTile, kMaxTileUploadsPerFrame> batch{};
        const uint32_t count = pyramid_->PopCpuReadyTiles(std::span<CpuReadyTile>(batch.data(), budget));

        uint32_t uploaded = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const TileUploadResult res = upload_fn(upload_ctx, batch[i]);
            if (res.succeeded && res.atlas_slot.valid) {
                pyramid_->MarkTileGpuResident(batch[i].key, batch[i].generation_id, res.atlas_slot);
                ++uploaded;
            } else {
                // Re-queue failed tile and remaining batch for next frame without losing CPU data.
                for (uint32_t j = count; j > i; --j) {
                    pyramid_->RequeueCpuReadyTile(batch[j - 1u]);
                }
                break;
            }
        }
        return uploaded;
    }

    MipPyramid& Pyramid() noexcept override { return *pyramid_; }
    const MipPyramid& Pyramid() const noexcept override { return *pyramid_; }

private:
    std::unique_ptr<MipPyramid> pyramid_;
    float                       base_preview_ratio_ = 0.0f;
    ViewportRectNorm            last_vp_{};
    bool                        has_last_vp_ = false;
    uint8_t                     last_lod_ = 0xFFu;
    bool                        upload_paused_ = false;
};

} // namespace

std::unique_ptr<TileScheduler> CreateTileScheduler(
    std::unique_ptr<MipPyramid> pyramid) {
    return std::make_unique<TileSchedulerImpl>(std::move(pyramid));
}

} // namespace qv::core
