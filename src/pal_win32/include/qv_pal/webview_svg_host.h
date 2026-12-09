#pragma once
#include "qv_core/pixel_frame.h"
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

// Pure tiered cap policy for complex SVGs:
//   heavy_filter_count >= 4 -> 1536px cap, no ROI (sharp gemini.svg while preventing Skia OOM)
//   heavy_filter_count 1..3 -> 2048px cap, no ROI
//   heavy_filter_count == 0 -> up to 4096px full-doc & viewBox ROI lossless reprojection
WebViewSurfacePolicy ComputeWebViewSurfaceCap(uint32_t heavy_filter_count) noexcept;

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

struct WebViewFrameMeta {
    bool     is_roi = false;
    float    roi_pan_x = 0.0f;
    float    roi_pan_y = 0.0f;
    uint32_t roi_dst_w = 0;
    uint32_t roi_dst_h = 0;
};

using WebViewFrameReadyFn = void (*)(void* ctx, uint64_t generation_id, qv::core::PixelFrame&& frame, const WebViewFrameMeta& meta);
using WebViewFailedFn = void (*)(void* ctx, uint64_t generation_id);

class IWebViewSvgHost {
public:
    static constexpr uint32_t kColdTtlMs = 30'000u;
    static constexpr uint32_t kWarmTtlMs = 180'000u;

    virtual ~IWebViewSvgHost() = default;

    // Presents (or hot-swaps inside existing ICoreWebView2) a complex SVG document.
    // Permanently locks RasterizationScale = 1.0 and ShouldDetectMonitorScaleChanges = FALSE.
    virtual bool PresentSvg(void* native_hwnd,
                            const WebViewSvgDocument& doc,
                            uint64_t generation_id,
                            float display_zoom,
                            uint32_t viewport_w,
                            uint32_t viewport_h,
                            uint32_t max_texture_dim,
                            WebViewFrameReadyFn on_frame,
                            WebViewFailedFn on_failed,
                            void* callback_ctx) = 0;

    // Updates viewBox ROI from normalized [nL, nT, nR, nB] rect & screen-aligned target box (only when heavy_filter_count == 0).
    virtual bool UpdateViewportRoiNorm(const float norm_rect[4],
                                       uint32_t dst_w, uint32_t dst_h,
                                       float pan_x, float pan_y,
                                       uint32_t max_texture_dim) = 0;

    // Marks host inactive and arms 30s (cold) or 180s (warm) idle retention release.
    virtual void NotifyInactive(bool directory_has_other_web_files, uint64_t now_ms) noexcept = 0;

    // Periodic tick to release Chromium runtime after idle TTL expires.
    virtual void TickRetention(uint64_t now_ms) noexcept = 0;

    virtual bool IsRuntimeAlive() const noexcept = 0;
    virtual uint64_t HotReuseCount() const noexcept = 0;
    virtual void Shutdown() noexcept = 0;
};

std::unique_ptr<IWebViewSvgHost> CreateWin32WebViewSvgHost();

} // namespace qv::pal
