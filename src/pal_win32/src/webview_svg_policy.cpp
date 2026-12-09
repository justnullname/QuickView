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
