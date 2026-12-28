#pragma once
#include "qv_codecs/decoder.h"
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/tile_scheduler.h"
#include "qv_core/titan_policy.h"
#include "qv_core/view_state.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace qv::core { class IPluginHost; class ConfigStore; }

namespace qv::app {

enum class TitanTier : uint8_t {
    None = 0,
    Tier1_Random = 1,     // TIFF/BigTIFF, WebP (use_cropping), SVG
    Tier2_FreqCrop = 2,   // Baseline JPEG (DCT scale + tj3SetCroppingRegion)
    Tier3_FullStream = 3  // Giant PNG, JXL, AVIF, PSD/PSB, Progressive JPEG (decoupled Master cache)
};

// Real-time physical RAM survival guard callback compatible with DecodeRequest::memory_guard_fn.
bool IsTitanSystemMemorySafe(void* unused_ctx = nullptr) noexcept;

// Scoped background watchdog: polls avail physical RAM every 25ms during giant decode and atomically
// trips cancel_flag if avail RAM falls below 1.5 GiB (or if an optional upstream cancel_flag trips).
class ScopedSystemMemoryWatchdog {
public:
    ScopedSystemMemoryWatchdog(bool* target_cancel_flag,
                               const bool* upstream_cancel_flag = nullptr,
                               bool (*mem_safe_fn)(void*) = &IsTitanSystemMemorySafe,
                               void* mem_safe_ctx = nullptr);
    ~ScopedSystemMemoryWatchdog();
    ScopedSystemMemoryWatchdog(const ScopedSystemMemoryWatchdog&) = delete;
    ScopedSystemMemoryWatchdog& operator=(const ScopedSystemMemoryWatchdog&) = delete;
    bool TrippedByMemory() const noexcept { return mem_tripped_.load(std::memory_order_acquire); }

private:
    bool*                    target_cancel_ = nullptr;
    const bool*              upstream_cancel_ = nullptr;
    bool (*mem_safe_fn_)(void*) = &IsTitanSystemMemorySafe;
    void*                    mem_safe_ctx_ = nullptr;
    std::mutex               mtx_;
    std::condition_variable  cv_;
    bool                     stop_ = false;
    std::atomic<bool>        mem_tripped_{false};
    std::thread              worker_;
};

// Bridges MipPyramid + TileScheduler + TileAtlas for giant images (e.g. 377MP JXL/PNG/TIFF/JPEG).
// Strictly separates logical source dimensions from base GPU texture dimensions, supports 3-tier
// capability-driven multi-core decoding, decoupled Tier-3 Master caching with non-blocking atomic
// cancellation and VirtualFree(MEM_RELEASE) drain, and real-time title-bar telemetry.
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

    void SetPluginContext(qv::core::IPluginHost* host, const qv::core::ConfigStore* cfg_store) noexcept {
        plugin_host_ = host;
        plugin_cfg_ = cfg_store;
    }

    void Clear(qv::rhi::IRhiDevice* rhi) noexcept;

    bool IsActive() const noexcept { return active_; }
    TitanTier ActiveTier() const noexcept { return tier_.load(std::memory_order_acquire); }
    uint32_t LogicalWidth() const noexcept { return logical_w_; }
    uint32_t LogicalHeight() const noexcept { return logical_h_; }
    uint32_t BaseTexWidth() const noexcept { return base_w_; }
    uint32_t BaseTexHeight() const noexcept { return base_h_; }
    uint8_t ActiveLod() const noexcept { return active_lod_.load(std::memory_order_relaxed); }
    uint32_t VisibleReadyTiles() const noexcept { return visible_ready_.load(std::memory_order_relaxed); }
    uint32_t VisibleTotalTiles() const noexcept { return visible_total_.load(std::memory_order_relaxed); }
    bool IsMasterBuilding() const noexcept;
    bool IsMasterReady() const noexcept;
    bool IsMasterFailed() const noexcept;
    bool IsMasterRamGuardTripped() const noexcept;
    uint64_t MasterElapsedMs() const noexcept;
    float MasterProgress01() const noexcept;
    bool ConsumeUiStateDirty() noexcept;
    void ResetMasterFailureIfIdle() noexcept;

    static TitanTier ClassifyTier(qv::codecs::FormatKind fmt) noexcept;
    static bool IsRandomRegionFormat(qv::codecs::FormatKind fmt) noexcept;
    static float TriggerScaleMultiplier(TitanTier tier) noexcept;

    // Called on zoom/pan stop (debounced timer), auto-repump, or when Master build finishes.
    void OnViewportSettled(const qv::core::ViewState& view,
                           uint32_t client_w,
                           uint32_t client_h,
                           qv::pal::IPlatform& platform,
                           qv::codecs::CodecRegistry& codecs,
                           qv::core::JobScheduler& scheduler,
                           qv::pal::IWindow* notify_window,
                           uint32_t notify_msg_offset,
                           bool is_repump = false);

    // Pumps up to kMaxTileUploadsPerFrame ready CPU tiles per frame into RHI TileAtlas and refreshes TileIndirectionView.
    bool PumpUploadsAndRefreshIndirection(qv::rhi::IRhiDevice& rhi,
                                          bool* out_has_more = nullptr,
                                          bool* out_need_repump = nullptr);

    // Returns pointer to active TileIndirectionView if at least one tile is GPU-resident.
    const qv::rhi::TileIndirectionView* ActiveTileView() const noexcept;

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

    struct MasterCancelToken {
        bool              flag = false;
        std::atomic<bool> done{false};
    };

    struct MasterSharedState {
        std::mutex           mtx;
        qv::core::PixelFrame frame;
        uint32_t             w = 0;
        uint32_t             h = 0;
        uint32_t             stride = 0;
        uint64_t             generation = 0;
        std::atomic<bool>    building{false};
        std::atomic<bool>    ready{false};
        std::atomic<bool>    failed{false};
        std::atomic<bool>    ram_guard_tripped{false};
        std::atomic<bool>    ui_state_dirty{false};
        std::atomic<bool>    bridge_alive{true};
        std::atomic<uint64_t> start_ms{0};
        std::atomic<uint64_t> elapsed_ms{0};
        std::atomic<float>    progress_01{-1.0f};
    };

    struct RetiringMaster {
        std::thread                        thread;
        std::shared_ptr<MasterCancelToken> token;
    };

    void DecrementDecodingCount() noexcept;
    void EvictRetiredGpuTiles(qv::rhi::IRhiDevice& rhi) noexcept;
    void DrainCancelledKeys() noexcept;
    void ReapFinishedMasters(bool wait_all) noexcept;
    void ReleaseMasterBuffer() noexcept;
    void StartMasterBuildAsync(qv::pal::IPlatform& platform,
                               qv::codecs::CodecRegistry& codecs,
                               qv::pal::IWindow* notify_window,
                               uint32_t notify_msg_offset);
    bool SliceBatchFromMaster(const std::vector<qv::core::TileKey>& keys, uint8_t lod);

    std::unique_ptr<qv::core::TileScheduler> tile_scheduler_;
    qv::core::IPluginHost*                   plugin_host_ = nullptr;
    const qv::core::ConfigStore*             plugin_cfg_ = nullptr;
    std::string                              tile_plugin_id_;
    std::string                              path_utf8_;
    qv::codecs::FormatKind                   format_ = qv::codecs::FormatKind::Unknown;
    std::atomic<TitanTier>                   tier_{TitanTier::None};
    uint32_t                                 logical_w_ = 0;
    uint32_t                                 logical_h_ = 0;
    uint32_t                                 base_w_ = 0;
    uint32_t                                 base_h_ = 0;
    uint8_t                                  base_min_lod_ = 0;
    uint64_t                                 owner_id_ = 0;
    uint64_t                                 generation_ = 0;
    bool                                     active_ = false;
    bool                                     has_resident_tiles_ = false;
    qv::core::ViewportRectNorm               last_vp_{};
    bool                                     has_last_vp_ = false;
    qv::rhi::TileIndirectionView             tile_view_{};

    // Per-viewport-operation cancel token (Tier 1/2 & low-RAM Tier 3 fallback).
    std::shared_ptr<std::atomic<bool>>       in_flight_cancel_;
    std::mutex                               pending_mtx_;
    std::vector<PendingSlicedTile>           pending_tiles_;
    std::vector<CancelledKeyRec>             cancelled_keys_;

    // Decoupled Tier-3 Master cache (non-blocking atomic cancel on Clear; reaped in dtor).
    std::shared_ptr<MasterSharedState>       master_state_;
    std::shared_ptr<MasterCancelToken>       master_cancel_;
    std::thread                              master_thread_;
    std::vector<RetiringMaster>              retiring_masters_;
    bool (*master_mem_guard_fn_)(void*) = &IsTitanSystemMemorySafe;
    void*                                    master_mem_guard_ctx_ = nullptr;

    // Lightweight atomic status for real-time title bar telemetry.
    std::atomic<uint8_t>                     active_lod_{0};
    std::atomic<uint32_t>                    decoding_count_{0};
    std::atomic<uint32_t>                    resident_count_{0};
    std::atomic<uint32_t>                    visible_total_{0};
    std::atomic<uint32_t>                    visible_ready_{0};
    std::atomic<uint64_t>                    decode_start_ms_{0};
    std::atomic<uint64_t>                    decode_elapsed_ms_{0};

    friend struct ViewerTitanBridgeTestAccessor;
};

} // namespace qv::app
