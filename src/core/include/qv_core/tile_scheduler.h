#pragma once
#include "qv_core/mip_pyramid.h"
#include <cstdint>
#include <memory>
#include <span>

namespace qv::core {

inline constexpr uint32_t kMaxTileUploadsPerFrame = 8;

struct TileUploadResult {
    bool          succeeded = false;
    TileAtlasSlot atlas_slot{};
};

using TileUploadFn = TileUploadResult (*)(void* ctx, const CpuReadyTile& tile);

struct TileScheduleStepResult {
    uint32_t planned_count = 0;
    bool     teleported_flushed = false;
    bool     lod_switched = false;
    uint8_t  active_lod = 0;
};

class TileScheduler {
public:
    virtual ~TileScheduler() = default;
    virtual void Reset(uint32_t full_w, uint32_t full_h, uint64_t generation_id,
                       float base_preview_ratio) = 0;
    virtual TileScheduleStepResult UpdateViewport(
        const ViewportRectNorm& vp,
        std::span<TileRequest> out_requests) = 0;
    virtual void SetUploadPaused(bool paused) noexcept = 0;
    virtual bool IsUploadPaused() const noexcept = 0;
    // Uploads at most min(max_uploads, kMaxTileUploadsPerFrame) ready CPU tiles per frame.
    // On upload failure, re-queues the tile for the next frame without crashing or losing data.
    virtual uint32_t PumpGpuUploads(
        TileUploadFn upload_fn,
        void* upload_ctx,
        uint32_t max_uploads = kMaxTileUploadsPerFrame) noexcept = 0;
    virtual MipPyramid& Pyramid() noexcept = 0;
    virtual const MipPyramid& Pyramid() const noexcept = 0;
};

std::unique_ptr<TileScheduler> CreateTileScheduler(
    std::unique_ptr<MipPyramid> pyramid);

} // namespace qv::core
