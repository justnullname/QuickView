#pragma once
#include "qv_core/config_store.h"
#include "qv_core/memory_governor.h"
#include "qv_core/theme_system.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "qv_ui/ui_root.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace qv::app {

struct AppServices;
class ViewerSession;
class ViewerUiBridge;
class ViewerColorBridge;
class ViewerConfigBridge;
class ViewerPanelSync;
class ViewerTitanBridge;
class ViewerMediaBridge;
class ViewerGalleryBridge;
class ViewerInputRouter;
class ViewerContextMenu;
class ViewerModalBridge;
class ViewerSettingsBridge;
class ViewerPluginBridge;

struct ToolbarCmdBindCtx {
    ViewerSession*  session = nullptr;
    ViewerUiBridge* ui = nullptr;
};

struct UiTelemetryProviders {
    AppServices*             services = nullptr;
    qv::pal::IWindow*        window = nullptr;
    const ViewerColorBridge* color = nullptr;
    const ViewerTitanBridge* titan = nullptr;
    const ViewerMediaBridge* media = nullptr;
    void (*request_redraw)(void* ctx) = nullptr;
    void*                    redraw_ctx = nullptr;
};

// Bridges pure C++23 UiRoot (Toolbar, OSD, F12 Debug HUD, tooltips), CommandBus commands,
// system theme/DWM border chrome, Mica/Acrylic backdrop, and GPU telemetry without
// modifying any of the 8 frozen .cpp files.
class ViewerUiBridge {
public:
    static constexpr uint32_t kTimerUiAnim = 120u;
    static constexpr uint32_t kTimerConfigSave = 121u;

    ViewerUiBridge();
    ~ViewerUiBridge();

    ViewerUiBridge(const ViewerUiBridge&) = delete;
    ViewerUiBridge& operator=(const ViewerUiBridge&) = delete;

    void WrapWindowCallbacks(qv::pal::WindowCallbacks& io_cb) noexcept;
    void AttachProviders(const UiTelemetryProviders& providers) noexcept;

    void OnPostFrame0Hydrated() noexcept;
    void OnGpuReady() noexcept;
    void OnActiveCodecChanged(std::string_view loader_name) noexcept;
    void RefreshSystemTheme() noexcept;
    void DetachFromRhi() noexcept;

    void ShowTransientOsd(std::string_view text_utf8, uint64_t now_ms,
                          uint64_t duration_ms = qv::ui::HudOsd::kDefaultTransientMs,
                          float progress_01 = -1.0f,
                          bool critical = false);
    void SetPersistentOsd(std::string_view text_utf8, float progress_01 = -1.0f);
    void ClearPersistentOsd() noexcept;

    void ToggleToolbarPinned() noexcept;
    bool IsToolbarPinned() const noexcept { return toolbar_pinned_; }
    bool ToggleAnimPlaying() noexcept;
    bool IsAnimPlaying() const noexcept { return anim_playing_; }
    float AnimSpeed() const noexcept { return anim_speed_; }

    bool IsHudVisible() const noexcept { return ui_root_.Hud().IsVisible(); }
    float EffectiveUiScale() const noexcept;
    const qv::core::ThemePalette& Palette() const noexcept { return palette_; }
    qv::ui::Language ActiveLanguage() const noexcept;
    const qv::core::AppConfig* ActiveConfig() const noexcept;
    const qv::ui::UiTokens* ActiveTokens() const noexcept;
    void FlushPanelWritebacks(const qv::ui::UiPointerOutcome* outcome) noexcept;
    void EnsureHydrated(bool register_commands = true) noexcept;
    void BindUiGpuResourcesIfNeeded(qv::rhi::ISdfUiBatcher& batcher,
                                    const qv::ui::UiTokens& tokens) noexcept;
    void HandleWindowControlAction(qv::ui::WindowControlButton action) noexcept;
    bool ShouldSkipCleanCanvasOverlay(bool cfg_dirty, bool has_pending_save,
                                      bool titan_active, bool ctx_open, bool thumb_work) noexcept;
    qv::ui::UiRoot& Root() noexcept { return ui_root_; }
    const qv::ui::UiRoot& Root() const noexcept { return ui_root_; }
    ViewerGalleryBridge* GalleryBridge() noexcept { return gallery_bridge_.get(); }
    ViewerContextMenu* ContextMenu() noexcept { return context_menu_.get(); }
    ViewerModalBridge* ModalBridge() noexcept { return modal_bridge_.get(); }
    ViewerSettingsBridge* SettingsBridge() noexcept { return settings_bridge_.get(); }
    ViewerPluginBridge* PluginBridge() noexcept { return plugin_bridge_.get(); }
    void OpenContextMenuAtClientDip(float x_dip, float y_dip, uint64_t now_ms) noexcept;
    void DismissContextMenu(uint64_t now_ms, bool arm_guard) noexcept;
    bool IsContextMenuOpen() const noexcept;
    ToolbarCmdBindCtx& ToolbarCmdCtx() noexcept { return toolbar_cmd_ctx_; }
    void RequestUiAnimTick() noexcept { SyncUiAnimTimer(true); }

private:
    static void OnInputThunk(void* ctx, const qv::core::InputEvent& ev);
    static void OnImeCompositionThunk(void* ctx, std::string_view comp_utf8, uint32_t cursor_utf8_bytes);
    static void OnTimerThunk(void* ctx, uint32_t timer_id);
    static void OnAppMessageThunk(void* ctx, uint32_t msg_offset, uint64_t wparam, int64_t lparam);
    static void OnThemeChangedThunk(void* ctx, void* native_hwnd);
    static bool OnCloseRequestedThunk(void* ctx, void* native_hwnd);
    static void OnUiOverlayThunk(void* ctx, void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher);

    void HandleInput(const qv::core::InputEvent& ev) noexcept;
    void HandleTimer(uint32_t timer_id) noexcept;
    void SyncUiAnimTimer(bool need_ticks) noexcept;
    void SyncTitanOsdProgress() noexcept;
    void EmitUiOverlay(void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher) noexcept;
    void WriteTelemetryIfRequested(const qv::rhi::GpuFrameTimings& t) noexcept;

    qv::ui::UiRoot                        ui_root_{};
    std::unique_ptr<ViewerConfigBridge>   config_bridge_;
    std::unique_ptr<ViewerPanelSync>      panel_sync_;
    std::unique_ptr<ViewerGalleryBridge>  gallery_bridge_;
    std::unique_ptr<ViewerInputRouter>    input_router_;
    std::unique_ptr<ViewerContextMenu>    context_menu_;
    std::unique_ptr<ViewerModalBridge>    modal_bridge_;
    std::unique_ptr<ViewerSettingsBridge> settings_bridge_;
    std::unique_ptr<ViewerPluginBridge>   plugin_bridge_;
    qv::core::ThemePalette                palette_{};
    UiTelemetryProviders     providers_{};

    void*                    orig_cb_ctx_ = nullptr;
    void*                    registered_hwnd_ = nullptr;
    void (*orig_on_timer_)(void*, uint32_t) = nullptr;
    void (*orig_on_app_message_)(void*, uint32_t, uint64_t, int64_t) = nullptr;
    bool (*orig_on_close_requested_)(void*, void*) = nullptr;

    std::string              active_codec_name_ = "N/A";
    uint64_t                 last_frame_ms_ = 0;
    float                    smoothed_fps_ = 0.0f;
    uint32_t                 overlay_frame_count_ = 0;
    bool                     toolbar_pinned_ = false;
    bool                     env_toolbar_pin_ = false;
    bool                     anim_playing_ = true;
    float                    anim_speed_ = 1.0f;
    bool                     ui_timer_active_ = false;
    bool                     ui_hydrated_ = false;
    bool                     commands_registered_ = false;
    bool                     ui_gpu_resources_bound_ = false;
    uint32_t                 cached_sys_dblclick_ms_ = 500u;
    uint64_t                 last_synced_cfg_epoch_ = ~uint64_t{0};
    float                    last_overlay_raw_dpi_ = -1.0f;
    bool                     was_titan_loading_ = false;
    bool                     announced_titan_ram_guard_ = false;
    float                    last_observed_scale_ = -1.0f;
    qv::pal::BackdropStyle   env_backdrop_override_ = qv::pal::BackdropStyle::Opaque;
    bool                     has_env_backdrop_ = false;
    std::string              env_osd_text_;
    std::string              telemetry_out_path_;
    ToolbarCmdBindCtx        toolbar_cmd_ctx_{};
};

} // namespace qv::app
