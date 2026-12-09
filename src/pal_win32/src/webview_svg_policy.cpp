#include "qv_pal/webview_svg_host.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>

namespace qv::pal {

namespace {

constexpr float    kOverscanFactor = 1.30f;
constexpr uint32_t kMaxTileAxis = 4992u;
constexpr uint64_t kMaxTilePixels = 15'000'000ull;

bool StartsWithAsciiI(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    return qv::core::EqualsIgnoreCaseAscii(s.substr(0, prefix.size()), prefix);
}

} // namespace

WebViewSurfacePolicy ComputeWebViewSurfaceCap(uint32_t heavy_filter_count) noexcept {
    WebViewSurfacePolicy pol{};
    if (heavy_filter_count >= 4u) {
        pol.max_axis_px = 1536u;
        pol.max_pixels = 1536ull * 1536ull;
        pol.allow_viewbox_roi = false;
    } else if (heavy_filter_count >= 1u) {
        pol.max_axis_px = 2048u;
        pol.max_pixels = 2048ull * 2048ull;
        pol.allow_viewbox_roi = false;
    } else {
        pol.max_axis_px = 4096u;
        pol.max_pixels = 16'000'000ull;
        pol.allow_viewbox_roi = true;
    }
    return pol;
}

WebViewInitialSurfaceSize ComputeWebViewInitialSurfaceSize(
    float intrinsic_w, float intrinsic_h,
    uint32_t heavy_filter_count,
    uint32_t viewport_w, uint32_t viewport_h,
    uint32_t max_texture_dim) noexcept {
    const auto cap = ComputeWebViewSurfaceCap(heavy_filter_count);
    const uint32_t limit = std::min(cap.max_axis_px, std::max(256u, max_texture_dim));
    const float cw = std::max(1.0f, intrinsic_w > 0.0f ? intrinsic_w : 512.0f);
    const float ch = std::max(1.0f, intrinsic_h > 0.0f ? intrinsic_h : 512.0f);
    const float max_c = std::max(cw, ch);

    const bool track_b = (heavy_filter_count > 0u);
    double target_long = static_cast<double>(limit);
    if (!track_b) {
        const float vp_long = static_cast<float>(std::max(viewport_w, viewport_h));
        const float desired = std::max({max_c, vp_long, 512.0f});
        target_long = static_cast<double>(std::clamp(desired, 256.0f, static_cast<float>(limit)));
    }

    double scale = target_long / static_cast<double>(max_c);
    const double area = (static_cast<double>(cw) * scale) * (static_cast<double>(ch) * scale);
    if (area > static_cast<double>(cap.max_pixels)) {
        scale *= std::sqrt(static_cast<double>(cap.max_pixels) / area);
    }

    WebViewInitialSurfaceSize out{};
    out.width = std::clamp(static_cast<uint32_t>(std::lround(static_cast<double>(cw) * scale)), 16u, limit);
    out.height = std::clamp(static_cast<uint32_t>(std::lround(static_cast<double>(ch) * scale)), 16u, limit);
    out.is_track_b = track_b;
    return out;
}

WebViewInitialSurfaceSize ComputeWebViewTrackABounds(
    uint32_t viewport_w, uint32_t viewport_h,
    uint32_t max_texture_dim) noexcept {
    const auto cap = ComputeWebViewSurfaceCap(0u);
    const uint32_t limit = std::min(cap.max_axis_px, std::max(256u, max_texture_dim));
    const double raw_w = std::max(256.0, static_cast<double>(std::max(1u, viewport_w)) * 1.25);
    const double raw_h = std::max(256.0, static_cast<double>(std::max(1u, viewport_h)) * 1.25);
    double scale = 1.0;
    const double peak = std::max(raw_w, raw_h);
    if (peak > static_cast<double>(limit)) {
        scale = std::min(scale, static_cast<double>(limit) / peak);
    }
    const double area = (raw_w * scale) * (raw_h * scale);
    if (area > static_cast<double>(cap.max_pixels)) {
        scale *= std::sqrt(static_cast<double>(cap.max_pixels) / area);
    }
    WebViewInitialSurfaceSize out{};
    out.width = std::clamp(static_cast<uint32_t>(std::lround(raw_w * scale)), 256u, limit);
    out.height = std::clamp(static_cast<uint32_t>(std::lround(raw_h * scale)), 256u, limit);
    out.is_track_b = false;
    return out;
}

WebViewVisualTransform ComputeWebViewVisualTransform(
    float intrinsic_w, float intrinsic_h,
    float view_scale, float pan_x, float pan_y,
    uint32_t client_w, uint32_t client_h,
    const WebViewSvgSurfaceInfo& surface) noexcept {
    const float iw = std::max(1.0f, intrinsic_w);
    const float ih = std::max(1.0f, intrinsic_h);
    const float sw = iw * std::max(0.0001f, view_scale);
    const float sh = ih * std::max(0.0001f, view_scale);
    const float img_l = (static_cast<float>(client_w) - sw) * 0.5f + pan_x;
    const float img_t = (static_cast<float>(client_h) - sh) * 0.5f + pan_y;

    const float nL = surface.is_roi ? surface.roi_norm[0] : 0.0f;
    const float nT = surface.is_roi ? surface.roi_norm[1] : 0.0f;
    const float nR = surface.is_roi ? surface.roi_norm[2] : 1.0f;
    const float nB = surface.is_roi ? surface.roi_norm[3] : 1.0f;

    const float dst_x = img_l + nL * sw;
    const float dst_y = img_t + nT * sh;
    const float dst_w = std::max(1.0f, (nR - nL) * sw);
    const float dst_h = std::max(1.0f, (nB - nT) * sh);
    const float bw = static_cast<float>(std::max(1u, surface.bounds_w));
    const float bh = static_cast<float>(std::max(1u, surface.bounds_h));

    WebViewVisualTransform out{};
    out.offset_x = dst_x;
    out.offset_y = dst_y;
    out.scale_x = dst_w / bw;
    out.scale_y = dst_h / bh;
    out.clip_w = bw;
    out.clip_h = bh;
    return out;
}

bool IsWebViewUriAllowed(std::string_view uri_utf8, std::string_view active_doc_url_utf8) noexcept {
    if (uri_utf8.empty()) return false;
    if (StartsWithAsciiI(uri_utf8, "about:") ||
        StartsWithAsciiI(uri_utf8, "data:") ||
        StartsWithAsciiI(uri_utf8, "blob:")) {
        return true;
    }
    return !active_doc_url_utf8.empty() && uri_utf8 == active_doc_url_utf8;
}

WebViewRoiProjection ComputeWebViewSvgRoi(
    float content_w, float content_h,
    float display_zoom, float pan_x, float pan_y,
    float viewport_w, float viewport_h,
    uint32_t max_texture_dim,
    uint32_t heavy_filter_count,
    bool currently_in_roi) noexcept {
    WebViewRoiProjection out{};
    const auto cap = ComputeWebViewSurfaceCap(heavy_filter_count);
    if (!cap.allow_viewbox_roi) return out;

    const uint32_t hw_max = std::max(256u, max_texture_dim);
    const uint32_t tile_axis = std::min(hw_max, kMaxTileAxis);
    const float cw = std::max(1.0f, content_w);
    const float ch = std::max(1.0f, content_h);
    const float zoom = std::max(0.0001f, display_zoom);
    const float raw_w = std::max(1.0f, std::max(1.0f, viewport_w) * kOverscanFactor);
    const float raw_h = std::max(1.0f, std::max(1.0f, viewport_h) * kOverscanFactor);

    float tile_cap = 1.0f;
    const float peak = std::max(raw_w, raw_h);
    if (peak > static_cast<float>(tile_axis)) {
        tile_cap = std::min(tile_cap, static_cast<float>(tile_axis) / peak);
    }
    const double area = static_cast<double>(raw_w) * static_cast<double>(raw_h);
    if (area > static_cast<double>(kMaxTilePixels)) {
        tile_cap = std::min(tile_cap, static_cast<float>(std::sqrt(static_cast<double>(kMaxTilePixels) / area)));
    }
    tile_cap = std::max(0.05f, tile_cap);
    const float tile_w = std::max(1.0f, raw_w * tile_cap);
    const float tile_h = std::max(1.0f, raw_h * tile_cap);

    const float enter_exit = currently_in_roi ? 0.90f : 1.05f;
    const float scaled_w = cw * zoom;
    const float scaled_h = ch * zoom;
    if (scaled_w <= (tile_w / tile_cap) * enter_exit &&
        scaled_h <= (tile_h / tile_cap) * enter_exit) {
        return out;
    }

    out.use_roi = true;
    out.bounds_w = static_cast<uint32_t>(std::max(1L, std::lround(tile_w)));
    out.bounds_h = static_cast<uint32_t>(std::max(1L, std::lround(tile_h)));
    out.render_scale = std::max(1.0e-5, static_cast<double>(zoom) * static_cast<double>(tile_cap));
    out.vb_w = std::max(1.0e-9, static_cast<double>(out.bounds_w) / out.render_scale);
    out.vb_h = std::max(1.0e-9, static_cast<double>(out.bounds_h) / out.render_scale);
    const double cx = static_cast<double>(cw) * 0.5 - static_cast<double>(pan_x) / static_cast<double>(zoom);
    const double cy = static_cast<double>(ch) * 0.5 - static_cast<double>(pan_y) / static_cast<double>(zoom);
    out.vb_x = cx - out.vb_w * 0.5;
    out.vb_y = cy - out.vb_h * 0.5;
    return out;
}

} // namespace qv::pal
