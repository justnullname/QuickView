#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace qv::pal {

struct WebViewSurfacePolicy {
    uint32_t max_axis_px = 4096u;
    uint64_t max_pixels = 16'000'000ull;
    bool     allow_viewbox_roi = true;
};

struct WebViewInitialSurfaceSize {
    uint32_t width = 1;
    uint32_t height = 1;
    bool     is_track_b = false;
};

struct WebViewRoiProjection {
    bool     use_roi = false;
    uint32_t bounds_w = 1;
    uint32_t bounds_h = 1;
    double   render_scale = 1.0;
    double   vb_x = 0.0;
    double   vb_y = 0.0;
    double   vb_w = 1.0;
    double   vb_h = 1.0;
};

struct WebViewSvgDocument {
    std::string utf8_svg;
    float       intrinsic_w = 0.0f;
    float       intrinsic_h = 0.0f;
    uint32_t    heavy_filter_count = 0;
    bool        has_animation = false;
};

struct WebViewSvgSurfaceInfo {
    uint32_t bounds_w = 0;
    uint32_t bounds_h = 0;
    uint32_t rendered_svg_w = 0;
    uint32_t rendered_svg_h = 0;
    bool     is_roi = false;
    float    roi_norm[4] = {0.0f, 0.0f, 1.0f, 1.0f};
};

struct WebViewVisualTransform {
    float offset_x = 0.0f;
    float offset_y = 0.0f;
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    float clip_w = 0.0f;
    float clip_h = 0.0f;
};

// Pure tiered cap policy for complex SVGs:
//   heavy_filter_count >= 4 -> 1536px cap, no ROI (sharp gemini.svg while preventing Skia OOM)
//   heavy_filter_count 1..3 -> 2048px cap, no ROI
//   heavy_filter_count == 0 -> up to 4096px full-doc & viewBox ROI lossless reprojection
WebViewSurfacePolicy ComputeWebViewSurfaceCap(uint32_t heavy_filter_count) noexcept;

// Pure initial WebView2 backing surface size calculation (Track A vs Track B).
// Track B renders directly at capped full resolution (e.g. 65x65 gemini.svg -> 1536x1536 @ R=1.0).
WebViewInitialSurfaceSize ComputeWebViewInitialSurfaceSize(
    float intrinsic_w, float intrinsic_h,
    uint32_t heavy_filter_count,
    uint32_t viewport_w, uint32_t viewport_h,
    uint32_t max_texture_dim) noexcept;

// Fixed Track A backing surface bounds (~1.25x viewport, capped to hardware/policy limits)
// so ROI reprojections only update JS viewBox without calling put_Bounds and clearing surfaces.
WebViewInitialSurfaceSize ComputeWebViewTrackABounds(
    uint32_t viewport_w, uint32_t viewport_h,
    uint32_t max_texture_dim) noexcept;

// Pure DComp visual affine transform from SVG logical viewport state & active surface (full or ROI).
WebViewVisualTransform ComputeWebViewVisualTransform(
    float intrinsic_w, float intrinsic_h,
    float view_scale, float pan_x, float pan_y,
    uint32_t client_w, uint32_t client_h,
    const WebViewSvgSurfaceInfo& surface) noexcept;

// Pure 403 network sandbox URI allowlist:
// Allows only about:, data:, blob:, and the exact active virtual document URL.
bool IsWebViewUriAllowed(std::string_view uri_utf8, std::string_view active_doc_url_utf8) noexcept;

// Pure root-<svg> viewBox ROI projection math (R = 1.0 physical pixels, 1.30x overscan).
WebViewRoiProjection ComputeWebViewSvgRoi(
    float content_w, float content_h,
    float display_zoom, float pan_x, float pan_y,
    float viewport_w, float viewport_h,
    uint32_t max_texture_dim,
    uint32_t heavy_filter_count,
    bool currently_in_roi) noexcept;

using WebViewSurfaceReadyFn = void (*)(void* ctx, uint64_t generation_id, const WebViewSvgSurfaceInfo& info);
using WebViewFailedFn = void (*)(void* ctx, uint64_t generation_id);

class IWebViewSvgHost {
public:
    static constexpr uint32_t kColdTtlMs = 30'000u;
    static constexpr uint32_t kWarmTtlMs = 180'000u;

    virtual ~IWebViewSvgHost() = default;

    // Presents (or hot-swaps inside existing ICoreWebView2CompositionController) a complex SVG directly
    // onto the supplied DComp visual. Permanently locks RasterizationScale = 1.0,
    // ShouldDetectMonitorScaleChanges = FALSE, and DefaultBackgroundColor = {0, 0, 0, 0}.
    virtual bool PresentSvg(void* native_hwnd,
                            void* dcomp_visual,
                            const WebViewSvgDocument& doc,
                            uint64_t generation_id,
                            uint32_t viewport_w,
                            uint32_t viewport_h,
                            uint32_t max_texture_dim,
                            WebViewSurfaceReadyFn on_ready,
                            WebViewFailedFn on_failed,
                            void* callback_ctx) = 0;

    // Updates viewBox ROI from normalized [nL, nT, nR, nB] rect (only when heavy_filter_count == 0).
    // Never mutates WebView2 put_Bounds during zoom/pan ROI to prevent surface clear flicker.
    virtual bool UpdateViewportRoiNorm(const float norm_rect[4],
                                       uint32_t dst_w, uint32_t dst_h,
                                       uint32_t max_texture_dim) = 0;

    // Restores full-document viewBox without mutating put_Bounds after zooming back out.
    virtual bool ResetViewportRoi() = 0;

    // Updates Track A backing surface bounds only when the host window viewport actually resizes.
    virtual void OnViewportResized(uint32_t viewport_w, uint32_t viewport_h,
                                   uint32_t max_texture_dim) noexcept = 0;

    // Immediately hides WebView2, detaches DComp RootVisualTarget, and drops any in-flight callbacks.
    virtual void Deactivate() noexcept = 0;

    // Marks host inactive (calls Deactivate) and arms 30s (cold) or 180s (warm) idle retention release.
    virtual void NotifyInactive(bool directory_has_other_web_files, uint64_t now_ms) noexcept = 0;

    // Periodic tick to release Chromium runtime after idle TTL expires.
    virtual void TickRetention(uint64_t now_ms) noexcept = 0;

    virtual bool IsRuntimeAlive() const noexcept = 0;
    virtual uint64_t HotReuseCount() const noexcept = 0;
    virtual void Shutdown() noexcept = 0;
};

std::unique_ptr<IWebViewSvgHost> CreateWin32WebViewSvgHost();

} // namespace qv::pal
