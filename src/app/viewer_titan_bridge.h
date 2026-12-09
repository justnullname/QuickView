#pragma once
#include "qv_codecs/decoder.h"
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/tile_scheduler.h"
#include "qv_core/view_state.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace qv::app {

enum class TitanTier : uint8_t {
    None = 0,
    Tier1_Random = 1,     // TIFF/BigTIFF, WebP (use_cropping), SVG
    Tier2_FreqCrop = 2,   // Baseline JPEG (DCT scale + merged-bbox tj3SetCroppingRegion)
    Tier3_FullStream = 3  // Giant PNG, JXL, AVIF, PSD/PSB, Progressive JPEG (decoupled Master cache)
};

// Bridges MipPyramid + TileScheduler + TileAtlas for giant images (e.g. 377MP JXL/PNG/TIFF/JPEG).
// Strictly separates logical source dimensions from base GPU texture dimensions, supports 3-tier
// capability-driven decoding, decoupled Tier-3 Master caching with VirtualFree(MEM_RELEASE) drain,
// and zero-UI title-bar progress formatting.
class ViewerTitanBridge {
public:
    static constexpr uint32_t kTitanDebounceMs = 120u;

    explicit ViewerTitanBridge(qv::core::MemoryBudgetGovernor* governor);
    ~ViewerTitanBridge();

    ViewerTitanBridge(const ViewerTitanBridge&) = delete;
    ViewerTitanBridge& operator=(const ViewerTitanBridge&) = delete;

    void BindImage(std::string_view path_utf8,
                   qv::codecs::FormatKind format,
                   uint32_t logical_w,
                   uint32_t logical_h,
                   uint32_t base_tex_w,
                   uint32_t base_tex_h,
                   qv::rhi::IRhiDevice* rhi);

    void Clear(qv::rhi::IRhiDevice* rhi) noexcept;

    bool IsActive() const noexcept { return active_; }
    TitanTier ActiveTier() const noexcept { return tier_; }
    uint32_t LogicalWidth() const noexcept { return logical_w_; }
    uint32_t LogicalHeight() const noexcept { return logical_h_; }
    uint32_t BaseTexWidth() const noexcept { return base_w_; }
    uint32_t BaseTexHeight() const noexcept { return base_h_; }

    static TitanTier ClassifyTier(qv::codecs::FormatKind fmt) noexcept;
    static bool IsRandomRegionFormat(qv::codecs::FormatKind fmt) noexcept;

    // Called on zoom/pan stop (debounced timer) or when Master build finishes.
    void OnViewportSettled(const qv::core::ViewState& view,
                           uint32_t client_w,
                           uint32_t client_h,
                           qv::pal::IPlatform& platform,
                           qv::codecs::CodecRegistry& codecs,
                           qv::core::JobScheduler& scheduler,
                           qv::pal::IWindow* notify_window,
                           uint32_t notify_msg_offset);

    // Pumps up to kMaxTileUploadsPerFrame ready CPU tiles per frame into RHI TileAtlas and refreshes TileIndirectionView.
    bool PumpUploadsAndRefreshIndirection(qv::rhi::IRhiDevice& rhi, bool* out_has_more = nullptr);

    // Returns pointer to active TileIndirectionView if at least one tile is GPU-resident.
    const qv::rhi::TileIndirectionView* ActiveTileView() const noexcept;

    // Formats zero-UI window title bar: "file — WxH | zoom% | T3 LOD X | progress".
    std::string FormatWindowTitle(std::string_view file_name_utf8,
                                  uint32_t logical_w,
                                  uint32_t logical_h,
                                  float zoom_scale,
                                  bool debug_borders) const;

private:
    struct PendingSlicedTile {
        qv::core::TileKey    key{};
        uint64_t             gen_id = 0;
        qv::core::PixelFrame frame;
    };

    struct CancelledKeyRec {
        qv::core::TileKey key{};
        uint64_t          gen_id = 0;
    };

    void EvictRetiredGpuTiles(qv::rhi::IRhiDevice& rhi) noexcept;
    void DrainCancelledKeys() noexcept;
    void ReleaseMasterBuffer() noexcept;
    void StartMasterBuildAsync(qv::pal::IPlatform& platform,
                               qv::codecs::CodecRegistry& codecs,
                               qv::pal::IWindow* notify_window,
                               uint32_t notify_msg_offset);
    bool SliceBatchFromMaster(const std::vector<qv::core::TileKey>& keys, uint8_t lod);

    std::unique_ptr<qv::core::TileScheduler> tile_scheduler_;
    std::string                              path_utf8_;
    qv::codecs::FormatKind                   format_ = qv::codecs::FormatKind::Unknown;
    TitanTier                                tier_ = TitanTier::None;
    uint32_t                                 logical_w_ = 0;
    uint32_t                                 logical_h_ = 0;
    uint32_t                                 base_w_ = 0;
    uint32_t                                 base_h_ = 0;
    uint8_t                                  base_min_lod_ = 0;
    uint64_t                                 generation_ = 0;
    bool                                     active_ = false;
    bool                                     has_resident_tiles_ = false;
    qv::rhi::TileIndirectionView             tile_view_{};

    // Per-viewport-operation cancel token (Tier 1/2 & low-RAM Tier 3 fallback only).
    std::shared_ptr<std::atomic<bool>>       in_flight_cancel_;
    std::mutex                               pending_mtx_;
    std::vector<PendingSlicedTile>           pending_tiles_;
    std::vector<CancelledKeyRec>             cancelled_keys_;

    // Decoupled Tier-3 Master cache (cancelled ONLY on Clear() / image switch / dtor, NEVER on zoom/pan).
    std::thread                              master_thread_;
    std::shared_ptr<std::atomic<bool>>       master_cancel_;
    std::mutex                               master_mtx_;
    uint8_t*                                 master_pixels_ = nullptr; // Dedicated VirtualAlloc (MEM_RELEASE on Clear)
    uint32_t                                 master_w_ = 0;
    uint32_t                                 master_h_ = 0;
    uint32_t                                 master_stride_ = 0;
    std::atomic<bool>                        master_building_{false};
    std::atomic<bool>                        master_ready_{false};
    std::atomic<bool>                        master_failed_{false};

    // Lightweight atomic status for zero-UI title bar progress.
    std::atomic<uint8_t>                     active_lod_{0};
    std::atomic<uint32_t>                    decoding_count_{0};
    std::atomic<uint32_t>                    resident_count_{0};
};

} // namespace qv::app
