#pragma once
#include "qv_core/config_store.h"
#include "qv_core/memory_governor.h"
#include "qv_core/theme_system.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "qv_ui/debug_hud.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace qv::app {

struct AppServices;
class ViewerColorBridge;
class ViewerTitanBridge;
class ViewerMediaBridge;

struct UiTelemetryProviders {
    AppServices*             services = nullptr;
    qv::pal::IWindow*        window = nullptr;
    const ViewerColorBridge* color = nullptr;
    const ViewerTitanBridge* titan = nullptr;
    const ViewerMediaBridge* media = nullptr;
    void (*request_redraw)(void* ctx) = nullptr;
    void*                    redraw_ctx = nullptr;
};

// Bridges M3-A pure C++23 UI (F12 Debug HUD, clickable [Grid: OFF/ON] button,
// system theme/DWM border chrome, Mica/Acrylic backdrop, and GPU telemetry)
// without modifying frozen src/app/viewer_session_input.cpp.
class ViewerUiBridge {
public:
    ViewerUiBridge();
    ~ViewerUiBridge();

    ViewerUiBridge(const ViewerUiBridge&) = delete;
    ViewerUiBridge& operator=(const ViewerUiBridge&) = delete;

    // Wraps WindowCallbacks::on_input and on_theme_changed before window creation.
    void WrapWindowCallbacks(qv::pal::WindowCallbacks& io_cb) noexcept;

    // Binds live session providers after window creation.
    void AttachProviders(const UiTelemetryProviders& providers) noexcept;

    // Applies OS theme chrome, optional Mica/Acrylic backdrop, and registers RHI UI overlay.
    void OnPostFrame0Hydrated() noexcept;
    void OnGpuReady() noexcept;
    void OnActiveCodecChanged(std::string_view loader_name) noexcept;
    void RefreshSystemTheme() noexcept;
    void DetachFromRhi() noexcept;

    bool IsHudVisible() const noexcept { return hud_.IsVisible(); }
    const qv::core::ThemePalette& Palette() const noexcept { return palette_; }

private:
    static void OnInputThunk(void* ctx, const qv::core::InputEvent& ev);
    static void OnThemeChangedThunk(void* ctx, void* native_hwnd);
    static void OnUiOverlayThunk(void* ctx, void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher);

    void HandleInput(const qv::core::InputEvent& ev) noexcept;
    void EmitUiOverlay(void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher) noexcept;
    void WriteTelemetryIfRequested(const qv::rhi::GpuFrameTimings& t) noexcept;

    qv::ui::DebugHud         hud_{};
    qv::core::ThemePalette   palette_{};
    UiTelemetryProviders     providers_{};

    void*                    orig_cb_ctx_ = nullptr;
    void (*orig_on_input_)(void*, const qv::core::InputEvent&) = nullptr;

    std::string              active_codec_name_ = "N/A";
    uint64_t                 last_frame_ms_ = 0;
    float                    smoothed_fps_ = 0.0f;
    uint32_t                 overlay_frame_count_ = 0;
    bool                     glass_demo_enabled_ = false;
    qv::pal::BackdropStyle   env_backdrop_override_ = qv::pal::BackdropStyle::Opaque;
    bool                     has_env_backdrop_ = false;
    std::string              telemetry_out_path_;
};

} // namespace qv::app
