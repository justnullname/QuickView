#include "viewer_ui_bridge.h"
#include "viewer_color_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_session.h"
#include "viewer_titan_bridge.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>

namespace qv::app {

namespace {

bool ReadEnvUtf8(const wchar_t* name, std::string& out) {
    wchar_t buf[512]{};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 512);
    if (n == 0 || n >= 512) return false;
    out = qv::pal::Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(buf), n));
    return !out.empty();
}

const char* BackdropName(qv::pal::BackdropStyle s) noexcept {
    switch (s) {
        case qv::pal::BackdropStyle::TransparentOverlay: return "TransparentOverlay";
        case qv::pal::BackdropStyle::Mica:               return "Mica";
        case qv::pal::BackdropStyle::MicaAlt:            return "MicaAlt";
        case qv::pal::BackdropStyle::Acrylic:            return "Acrylic";
        default:                                         return "Opaque";
    }
}

} // namespace

ViewerUiBridge::ViewerUiBridge() {
    std::string val;
    if (ReadEnvUtf8(L"QV7_HUD_OPEN", val) && val == "1") {
        hud_.SetVisible(true);
    }
    if (ReadEnvUtf8(L"QV7_GLASS_DEMO", val) && val == "1") {
        glass_demo_enabled_ = true;
    }
    if (ReadEnvUtf8(L"QV7_BACKDROP", val)) {
        if (val == "mica") {
            env_backdrop_override_ = qv::pal::BackdropStyle::Mica;
            has_env_backdrop_ = true;
        } else if (val == "mica_alt") {
            env_backdrop_override_ = qv::pal::BackdropStyle::MicaAlt;
            has_env_backdrop_ = true;
        } else if (val == "acrylic") {
            env_backdrop_override_ = qv::pal::BackdropStyle::Acrylic;
            has_env_backdrop_ = true;
        }
    }
    (void)ReadEnvUtf8(L"QV7_TELEMETRY_OUT", telemetry_out_path_);
}

ViewerUiBridge::~ViewerUiBridge() {
    if (providers_.services && providers_.services->rhi) {
        WriteTelemetryIfRequested(providers_.services->rhi->GetLastGpuFrameTimings());
    }
    DetachFromRhi();
}

void ViewerUiBridge::WrapWindowCallbacks(qv::pal::WindowCallbacks& io_cb) noexcept {
    orig_cb_ctx_ = io_cb.user_ctx;
    orig_on_input_ = io_cb.on_input;
    io_cb.on_input = &ViewerUiBridge::OnInputThunk;
    io_cb.on_theme_changed = &ViewerUiBridge::OnThemeChangedThunk;
    // Keep io_cb.user_ctx pointing to ViewerSession; we retrieve ViewerUiBridge via static map-free
    // pointer stored on ViewerSession? No — use a dedicated wrapper? Wait: io_cb.user_ctx is shared
    // by all callbacks (on_paint, on_resize, on_timer, etc.). Instead, we keep io_cb.user_ctx intact
    // and dispatch through a small static slot for the active window!
    // Better: ViewerSession forwards on_input/on_theme_changed OR we store active bridge pointer
    // in a lightweight fixed array (max 16 windows). Zero allocations, multi-window safe!
}

namespace {

struct BridgeBinding {
    void*           session_ctx = nullptr;
    ViewerUiBridge* bridge = nullptr;
};

constexpr size_t kMaxBindings = 16;
BridgeBinding g_bindings[kMaxBindings]{};

void RegisterBinding(void* session_ctx, ViewerUiBridge* bridge) noexcept {
    if (!session_ctx || !bridge) return;
    for (auto& b : g_bindings) {
        if (b.session_ctx == session_ctx || b.bridge == bridge) {
            b.session_ctx = session_ctx;
            b.bridge = bridge;
            return;
        }
    }
    for (auto& b : g_bindings) {
        if (!b.bridge) {
            b.session_ctx = session_ctx;
            b.bridge = bridge;
            return;
        }
    }
}

void UnregisterBinding(ViewerUiBridge* bridge) noexcept {
    for (auto& b : g_bindings) {
        if (b.bridge == bridge) {
            b.session_ctx = nullptr;
            b.bridge = nullptr;
        }
    }
}

ViewerUiBridge* FindBridge(void* session_ctx) noexcept {
    for (const auto& b : g_bindings) {
        if (b.session_ctx == session_ctx) return b.bridge;
    }
    return nullptr;
}

} // namespace

void ViewerUiBridge::AttachProviders(const UiTelemetryProviders& providers) noexcept {
    providers_ = providers;
    if (orig_cb_ctx_) {
        RegisterBinding(orig_cb_ctx_, this);
    }
}

void ViewerUiBridge::OnPostFrame0Hydrated() noexcept {
    RefreshSystemTheme();
    if (!providers_.window || !providers_.services) return;

    const auto& cfg = providers_.services->config_store.Config();
    if (has_env_backdrop_) {
        if (providers_.window->SetBackdropStyle(env_backdrop_override_) && providers_.services->rhi) {
            providers_.services->rhi->SetTransparentBackdrop(providers_.window->NativeHandle(), true);
        }
    } else if (cfg.bg_mode == static_cast<uint32_t>(qv::rhi::CanvasBgMode::TransparentMica)) {
        if (providers_.window->SetBackdropStyle(qv::pal::BackdropStyle::Mica) && providers_.services->rhi) {
            providers_.services->rhi->SetTransparentBackdrop(providers_.window->NativeHandle(), true);
        }
    }
}

void ViewerUiBridge::OnGpuReady() noexcept {
    if (!providers_.services || !providers_.services->rhi || !providers_.services->platform) return;
    auto& rhi = *providers_.services->rhi;
    rhi.SetGlyphRasterizer(&providers_.services->platform->GlyphRasterizer());
    rhi.SetUiOverlayCallback(&ViewerUiBridge::OnUiOverlayThunk, this);
    if (auto* batcher = rhi.UiBatcher()) {
        const auto& cfg = providers_.services->config_store.Config();
        batcher->SetGlassBlurEnabled(cfg.glass_enabled, cfg.glass_blur_radius);
        if (providers_.window) {
            batcher->SetDpiScale(providers_.window->DpiScale());
        }
    }
}

void ViewerUiBridge::OnActiveCodecChanged(std::string_view loader_name) noexcept {
    if (!loader_name.empty()) {
        active_codec_name_.assign(loader_name);
    }
}

void ViewerUiBridge::RefreshSystemTheme() noexcept {
    if (!providers_.services || !providers_.window) return;
    const auto sys = qv::pal::QueryWin32SystemTheme();
    const auto mode = static_cast<qv::core::ThemeMode>(
        std::min<uint32_t>(providers_.services->config_store.Config().theme_mode, 2u));
    palette_ = qv::core::ResolveThemePalette(mode, sys);
    providers_.window->ApplyThemeChrome(palette_.is_dark, palette_.window_border);
}

void ViewerUiBridge::DetachFromRhi() noexcept {
    UnregisterBinding(this);
    if (providers_.services && providers_.services->rhi) {
        providers_.services->rhi->SetUiOverlayCallback(nullptr, nullptr);
    }
}

void ViewerUiBridge::OnInputThunk(void* ctx, const qv::core::InputEvent& ev) {
    if (auto* self = FindBridge(ctx)) {
        self->HandleInput(ev);
    }
}

void ViewerUiBridge::OnThemeChangedThunk(void* ctx, void*) {
    if (auto* self = FindBridge(ctx)) {
        self->RefreshSystemTheme();
        if (self->providers_.request_redraw) {
            self->providers_.request_redraw(self->providers_.redraw_ctx);
        }
    }
}

void ViewerUiBridge::OnUiOverlayThunk(void* ctx, void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher) {
    if (auto* self = static_cast<ViewerUiBridge*>(ctx)) {
        self->EmitUiOverlay(native_hwnd, batcher);
    }
}

void ViewerUiBridge::HandleInput(const qv::core::InputEvent& ev) noexcept {
    if (ev.type == qv::core::InputEventType::KeyDown && ev.vk_code == VK_F12 && !ev.is_auto_repeat) {
        hud_.ToggleVisible();
        if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
        return;
    }

    if (hud_.IsVisible() && providers_.window) {
        const float dpi = providers_.window->DpiScale();
        const float px = ev.x_dip * dpi;
        const float py = ev.y_dip * dpi;

        if (ev.type == qv::core::InputEventType::MouseMove) {
            const bool over = hud_.HitTestGridButton(px, py);
            static bool s_prev_over = false;
            if (over != s_prev_over) {
                s_prev_over = over;
                hud_.SetGridButtonHovered(over);
                if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            }
        } else if (ev.type == qv::core::InputEventType::MouseDown &&
                   ev.button == qv::core::MouseButton::Left &&
                   hud_.HitTestGridButton(px, py)) {
            hud_.ToggleTileGrid();
            if (providers_.services && providers_.services->rhi) {
                providers_.services->rhi->SetDebugTileBordersOverride(hud_.IsTileGridEnabled());
            }
            if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            return;
        }
    }

    if (orig_on_input_) {
        orig_on_input_(orig_cb_ctx_, ev);
    }
}

void ViewerUiBridge::EmitUiOverlay(void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher) noexcept {
    if (!providers_.services || !providers_.window) return;

    const uint64_t now_ms = qv::pal::SteadyClockMs();
    if (last_frame_ms_ > 0 && now_ms > last_frame_ms_) {
        const float dt = static_cast<float>(now_ms - last_frame_ms_);
        const float inst_fps = std::clamp(1000.0f / dt, 0.1f, 500.0f);
        smoothed_fps_ = (smoothed_fps_ <= 0.1f) ? inst_fps : (smoothed_fps_ * 0.85f + inst_fps * 0.15f);
    }
    last_frame_ms_ = now_ms;
    ++overlay_frame_count_;

    const auto timings = providers_.services->rhi->GetLastGpuFrameTimings();
    if (!telemetry_out_path_.empty() && timings.valid && overlay_frame_count_ >= 4u) {
        WriteTelemetryIfRequested(timings);
    }

    const bool need_hud = hud_.IsVisible();
    if (!need_hud && !glass_demo_enabled_) {
        return; // Strictly 0 primitives / 0.00 ms UI GPU cost when hidden!
    }

    uint32_t cw = 0, ch = 0;
    providers_.window->GetClientSizePx(cw, ch);
    const float dpi = providers_.window->DpiScale();
    batcher.SetDpiScale(dpi);

    if (glass_demo_enabled_ && cw >= 200u && ch >= 120u) {
        const float bar_w = std::min<float>(static_cast<float>(cw) - 32.0f * dpi, 420.0f * dpi);
        const float bar_h = 46.0f * dpi;
        qv::rhi::SdfPrimitive pill{};
        pill.rect[0] = (static_cast<float>(cw) - bar_w) * 0.5f;
        pill.rect[1] = static_cast<float>(ch) - bar_h - 18.0f * dpi;
        pill.rect[2] = bar_w;
        pill.rect[3] = bar_h;
        pill.corner_radius = 18.0f * dpi;
        pill.squircle_n = 4.5f;
        pill.fill_rgba8 = palette_.glass_tint;
        pill.border_rgba8 = palette_.border_subtle;
        pill.border_width = 1.0f * dpi;
        pill.shadow_sigma = 10.0f * dpi;
        pill.shadow_alpha = 0.28f;
        pill.glass_strength = 1.0f;
        pill.refraction_px = 14.0f * dpi;
        pill.dispersion_px = 1.5f * dpi;
        pill.specular_alpha = palette_.glass_specular_alpha;
        pill.noise_alpha = palette_.glass_noise_alpha;
        batcher.PushPrimitive(pill);
    }

    if (!need_hud) return;

    qv::ui::DebugHudSnapshot snap{};
    snap.fps = smoothed_fps_;
    snap.gpu_canvas_ms = timings.canvas_ms;
    snap.gpu_blur_ms = timings.blur_ms;
    snap.gpu_ui_ms = timings.ui_ms;
    snap.adapter_name = (timings.adapter_name[0] != '\0') ? std::string_view(timings.adapter_name) : "D3D11";

    snap.codec_name = active_codec_name_;
    if (providers_.titan) {
        snap.titan_tier = static_cast<uint8_t>(providers_.titan->ActiveTier());
        snap.titan_lod = providers_.titan->ActiveLod();
        snap.tiles_ready = providers_.titan->VisibleReadyTiles();
        snap.tiles_visible = providers_.titan->VisibleTotalTiles();
    }
    if (providers_.media) {
        snap.webview2_active = providers_.media->IsWebViewSvgActive();
    }

    snap.swapchain_fp16 = providers_.services->rhi->IsSwapChainHdrScRgb(native_hwnd);
    if (providers_.color) {
        snap.peak_nits = providers_.color->EffectivePeakNits();
        snap.tonemap_mode = providers_.color->IsHdrOutputActive() ? "scRGB" : "OKLab";
        snap.lut3d_active = providers_.color->HasLut3D();
    }

    if (providers_.services->scheduler) {
        const auto js = providers_.services->scheduler->GetStats();
        snap.fast_q = js.fast_queue_depth;
        snap.heavy_busy = js.heavy_busy_count;
        snap.dropped_jobs = js.dropped_stale_jobs;
        snap.cancelled_jobs = js.atomic_cancels;
    }
    if (providers_.services->governor) {
        constexpr float kToMb = 1.0f / (1024.0f * 1024.0f);
        snap.ram_frame_mb = static_cast<float>(
            providers_.services->governor->GetStats(qv::core::BudgetDomain::CpuFrameCache).current_bytes) * kToMb;
        snap.ram_tile_mb = static_cast<float>(
            providers_.services->governor->GetStats(qv::core::BudgetDomain::CpuTilePool).current_bytes) * kToMb;
        snap.ram_scratch_mb = static_cast<float>(
            providers_.services->governor->GetStats(qv::core::BudgetDomain::ScratchArena).current_bytes) * kToMb;
        snap.vram_mb = static_cast<float>(
            providers_.services->governor->GetStats(qv::core::BudgetDomain::GpuVramPool).current_bytes) * kToMb;
    }

    hud_.Emit(batcher, static_cast<float>(cw), static_cast<float>(ch), dpi, snap);
}

void ViewerUiBridge::WriteTelemetryIfRequested(const qv::rhi::GpuFrameTimings& t) noexcept {
    if (telemetry_out_path_.empty()) return;
    FILE* f = nullptr;
    if (fopen_s(&f, telemetry_out_path_.c_str(), "wb") != 0 || !f) return;
    const auto bstyle = providers_.window ? providers_.window->GetBackdropStyle()
                                          : qv::pal::BackdropStyle::Opaque;
    std::fprintf(
        f,
        "{\n"
        "  \"valid\": %s,\n"
        "  \"adapter\": \"%s\",\n"
        "  \"canvas_ms\": %.4f,\n"
        "  \"blur_ms\": %.4f,\n"
        "  \"ui_ms\": %.4f,\n"
        "  \"blur_reused_snapshot\": %s,\n"
        "  \"hud_visible\": %s,\n"
        "  \"glass_demo\": %s,\n"
        "  \"backdrop_style\": \"%s\",\n"
        "  \"frames\": %u\n"
        "}\n",
        t.valid ? "true" : "false",
        t.adapter_name,
        static_cast<double>(t.canvas_ms),
        static_cast<double>(t.blur_ms),
        static_cast<double>(t.ui_ms),
        t.blur_reused_snapshot ? "true" : "false",
        hud_.IsVisible() ? "true" : "false",
        glass_demo_enabled_ ? "true" : "false",
        BackdropName(bstyle),
        static_cast<unsigned>(overlay_frame_count_));
    std::fclose(f);
}

} // namespace qv::app
