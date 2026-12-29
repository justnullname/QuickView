#pragma once
#include "bench_hooks.h"
#include "viewer_color_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_titan_bridge.h"
#include "viewer_ui_bridge.h"
#include "qv_codecs/decoder.h"
#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_core/file_navigator.h"
#include "qv_core/format_registry.h"
#include "qv_core/frame_cache.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/memory_governor.h"
#include "qv_core/plugin_host.h"
#include "qv_core/view_state.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace qv::app {

// Shared services across all windows in the single-process multi-window runtime.
struct AppServices {
    std::unique_ptr<qv::pal::IPlatform>             platform;
    std::unique_ptr<qv::core::IFileSystem>          file_system;
    std::unique_ptr<qv::core::MemoryBudgetGovernor> governor;
    std::unique_ptr<qv::core::JobScheduler>         scheduler;
    std::unique_ptr<qv::codecs::CodecRegistry>      codecs;
    std::unique_ptr<qv::rhi::IRhiDevice>            rhi;
    std::unique_ptr<qv::core::IPluginLoader>        plugin_loader;
    std::unique_ptr<qv::core::IPluginHost>          plugin_host;
    qv::core::FormatRegistry                        format_registry;
    qv::core::ConfigStore                           config_store;
    std::string                                     config_path_utf8;
    BenchContext                                    bench;
    void (*on_last_window_closed)(void* ctx) = nullptr;
    void*                                           app_ctx = nullptr;
};

// Shared handoff slot between early parallel Lane 0 Frame 0 decode and ViewerSession.
struct BootFrameSlot {
    std::mutex                        mtx;
    qv::core::PixelFrame              frame;
    std::string                       loader_name;
    std::string                       path_utf8;
    uint64_t                          t_io_open_start_qpc = 0;
    uint64_t                          t_io_open_end_qpc = 0;
    uint64_t                          t_probe_start_qpc = 0;
    uint64_t                          t_probe_end_qpc = 0;
    uint64_t                          t_dec_start_qpc = 0;
    uint64_t                          t_dec_end_qpc = 0;
    bool                              was_downsampled = false;
    bool                              succeeded = false;
    bool                              ram_guard_skipped = false;
    bool                              is_webview_deferred = false;
    uint32_t                          deferred_w = 0;
    uint32_t                          deferred_h = 0;
    PluginDecodeMeta                  plugin_meta{};
    std::atomic<bool>                 completed{false};
    std::atomic<qv::pal::IWindow*>    bound_window{nullptr};
};

class ViewerSession {
    friend class ViewerUiBridge;
    friend class ViewerToolbarCommands;
    friend class ViewerGalleryBridge;
    friend class ViewerMetadataBridge;
    friend class ViewerInputRouter;
    friend class ViewerContextMenu;
    friend class ViewerModalBridge;
    friend class ViewerSettingsBridge;
    friend class ViewerPluginBridge;
    friend class ViewerBookMode;
    friend class ViewerSrBridge;
    friend class ViewerOcrBridge;
    friend struct ViewerSessionTestAccessor;
public:
    static constexpr uint32_t kMsgGpuReady = 1u;        // WM_APP + 1 (matches D3D11RhiDevice)
    static constexpr uint32_t kMsgFrame0Ready = 2u;     // WM_APP + 2
    static constexpr uint32_t kMsgDecodeReady = 3u;     // WM_APP + 3
    static constexpr uint32_t kMsgPrefetchReady = 4u;   // WM_APP + 4
    static constexpr uint32_t kMsgDeferredHydrate = 5u; // WM_APP + 5
    static constexpr uint32_t kMsgDirChanged = 6u;      // WM_APP + 6
    static constexpr uint32_t kMsgTitanReady = 7u;      // WM_APP + 7

    static constexpr uint32_t kTimerFrame0Fallback = 101u;
    static constexpr uint32_t kTimerInputArbiter   = 102u;
    static constexpr uint32_t kTimerRapidFlip      = 103u;
    static constexpr uint32_t kTimerBenchSettle    = 105u;
    static constexpr uint32_t kTimerTitanDebounce  = 106u;
    static constexpr uint32_t kTimerSvgRoi         = 107u;
    static constexpr uint32_t kTimerAnimFrame      = 108u;
    static constexpr uint32_t kTimerWebViewRetain  = 109u;

    explicit ViewerSession(AppServices& services);
    ~ViewerSession();

    ViewerSession(const ViewerSession&) = delete;
    ViewerSession& operator=(const ViewerSession&) = delete;

    bool CreateAndBoot(const qv::pal::WindowCreateDesc& wdesc,
                       std::string_view initial_path_utf8,
                       std::shared_ptr<BootFrameSlot> boot_slot);

    void OpenPathInSession(std::string_view path_utf8, bool bring_to_front);
    bool NavigateStep(int32_t delta);
    bool JumpToIndexAndDecode(size_t target_index);
    bool IsAlive() const noexcept { return alive_; }
    qv::pal::IWindow* Window() const noexcept { return window_.get(); }
    const qv::core::CommandBus* Commands() const noexcept { return cmd_bus_.get(); }

private:
    struct AsyncDecodeResult {
        uint64_t             generation = 0;
        int64_t              nav_index = -1;
        uint64_t             key_hash = 0;
        std::string          path_utf8;
        std::string          loader_name;
        qv::core::PixelFrame frame;
        PluginDecodeMeta     plugin_meta{};
        bool                 ok = false;
        bool                 ram_guard_skipped = false;
        bool                 is_webview_deferred = false;
        uint32_t             deferred_w = 0;
        uint32_t             deferred_h = 0;
        std::shared_ptr<const std::vector<uint8_t>> archive_entry_bytes;
        std::string                                 archive_entry_name;
    };

    void RegisterBuiltInCommands();
    void BindWindowCallbacks(qv::pal::WindowCallbacks& out_cb) noexcept;

    void OnPaint(void* native_hwnd) noexcept;
    void OnResize(uint32_t client_w, uint32_t client_h, bool is_min, bool is_max) noexcept;
    void OnInput(const qv::core::InputEvent& ev) noexcept;
    void OnTimer(uint32_t timer_id) noexcept;
    void OnAppMessage(uint32_t msg_offset, uint64_t wparam, int64_t lparam) noexcept;

    void ConsumeBootFrame0IfReady();
    void PresentFallbackBackgroundIfNeeded();
    void OnGpuReadyForTakeover();
    void RunDeferredHydration();

    void SubmitActiveDecode(int64_t nav_index, std::string_view path_utf8, bool allow_yuv);
    void ScheduleNeighborsPrefetch(int32_t last_step_dir);
    bool ApplyFrameToViewAndPresent(const qv::core::PixelFrame& frame,
                                    std::string_view path_utf8,
                                    bool adapt_window);
    bool TryStoreDecodeResult(std::unique_ptr<AsyncDecodeResult> res) noexcept;
    bool TrySwapPrimaryTexture(const qv::core::PixelFrame& frame) noexcept;
    void RenderCanvasGpu(bool vsync);
    void SyncWebViewVisualAtomic() noexcept;
    bool DirectoryHasOtherWebFiles(std::string_view current_path_utf8) const noexcept;
    void ActivateMediaForPath(std::string_view path_utf8, const qv::core::PixelFrame& frame);
    void RefreshWindowTitle() noexcept;
    void HandleDecodeFailure(const AsyncDecodeResult& res);
    void TeardownActiveMediaAndJobs() noexcept;
    void RebindDirectoryWatcherForDrop(std::string_view path_utf8) noexcept;
    void ResetCanvasForEmptyFolder() noexcept;
    void InvalidateSvgRoi() noexcept;
    void CompleteBenchFlipStep(bool error);
    void TriggerNextBenchFlipStep();

    AppServices&                                services_;
    std::unique_ptr<qv::pal::IWindow>           window_;
    void*                                       native_hwnd_ = nullptr;
    std::unique_ptr<qv::core::CommandBus>       cmd_bus_;
    std::unique_ptr<qv::core::InputArbiter>     input_arbiter_;
    std::unique_ptr<qv::core::FileNavigator>    navigator_;
    std::unique_ptr<qv::core::CpuFrameCache>    frame_cache_;
    std::unique_ptr<qv::pal::IFileWatcher>      dir_watcher_;
    std::unique_ptr<ViewerColorBridge>          color_bridge_;
    std::unique_ptr<ViewerTitanBridge>          titan_bridge_;
    std::unique_ptr<ViewerMediaBridge>          media_bridge_;
    std::unique_ptr<ViewerUiBridge>             ui_bridge_;
    std::shared_ptr<BootFrameSlot>              boot_slot_;

    qv::core::ViewState                         view_{};
    qv::rhi::RhiTextureHandle                   primary_tex_ = qv::rhi::kInvalidTexture;
    size_t                                      primary_tex_vram_bytes_ = 0;
    qv::rhi::RhiTextureHandle                   svg_roi_tex_ = qv::rhi::kInvalidTexture;
    float                                       svg_roi_pan_x_ = 0.0f;
    float                                       svg_roi_pan_y_ = 0.0f;
    uint32_t                                    svg_roi_w_ = 0;
    uint32_t                                    svg_roi_h_ = 0;
    bool                                        svg_roi_valid_ = false;
    qv::core::PixelFrame                        boot_full_frame_{};
    uint32_t                                    img_raw_w_ = 0;
    uint32_t                                    img_raw_h_ = 0;
    uint32_t                                    img_logical_w_ = 0;
    uint32_t                                    img_logical_h_ = 0;
    qv::core::PixelFormat                       img_pix_fmt_ = qv::core::PixelFormat::Unknown;
    qv::core::YuvMatrix                         img_yuv_mat_ = qv::core::YuvMatrix::BT601;
    bool                                        img_yuv_full_ = true;
    float                                       shannon_entropy_ = 7.0f;

    uint32_t                                    client_w_ = 800;
    uint32_t                                    client_h_ = 600;
    std::atomic<uint64_t>                       active_decode_gen_{0};
    int32_t                                     pending_coalesce_delta_ = 0;
    uint64_t                                    last_nav_tick_ms_ = 0;
    float                                       drag_last_x_dip_ = 0.0f;
    float                                       drag_last_y_dip_ = 0.0f;
    int32_t                                     win_drag_start_cursor_[2] = {};
    int32_t                                     win_drag_start_pos_[2] = {};

    bool                                        alive_ = false;
    bool                                        frame0_presented_ = false;
    bool                                        hydrated_ = false;
    bool                                        window_locked_ = false;
    bool                                        overlay_transparent_ = false;
    bool                                        in_programmatic_resize_ = false;
    bool                                        dragging_window_ = false;

    std::mutex                                  completed_mtx_;
    std::unique_ptr<AsyncDecodeResult>          latest_decode_;
};

} // namespace qv::app
