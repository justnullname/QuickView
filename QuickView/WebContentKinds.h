/*
 * QuickView - WebContent kind helpers & unified root-viewBox ROI math
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * Pure, unified, lossless vector scaling for WebView2:
 *   - SwapChain Bounds stay strictly capped to a lightweight ~1.30x viewport overscan tile
 *     (up to 4992px / 15MP, delivering 100% 1:1 native pixels on 4K displays).
 *   - Inside that constant viewport tile, the root <svg> viewBox is directly reprojected
 *     with double-precision coordinates (zero DOM reparenting, zero CSS layout box bloat),
 *     enabling unbounded lossless vector zoom for all complex SVGs (filters, masks,
 *     patterns, text, foreignObject, SMIL/CSS animations) without vendor workarounds.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include "SupportedExtensions.h"

namespace QuickView {

enum class WebContentKind : uint8_t {
    None = 0,
    ComplexSvg, // D2D-incompatible SVG via WebView2 DirectComposition
    Pdf,        // planned
    Markdown,   // planned
    Epub,       // planned
};

struct WebContentPayload {
    WebContentKind kind = WebContentKind::None;
    float intrinsicW = 0.0f;
    float intrinsicH = 0.0f;
    std::string utf8Document; // SVG xml / future MD source
    std::wstring filePath;    // future PDF / EPUB / file navigation
};

// Suffixes that justify keeping WebView2 warm while browsing a folder.
inline constexpr std::array<std::wstring_view, 6> WEB_CONTENT_EXTENSIONS = {
    L".svg", L".svgz", L".pdf", L".md", L".markdown", L".epub"
};

constexpr bool IsWebContentExtension(std::wstring_view ext) {
    for (const auto& e : WEB_CONTENT_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, e)) return true;
    }
    return false;
}

constexpr bool IsWebContentPath(std::wstring_view path) {
    return IsWebContentExtension(ExtensionOf(path));
}

inline constexpr float kWebViewOverscanFactor = 1.30f;
inline constexpr uint32_t kMaxWebViewFullDocAxis = 4096u;
inline constexpr uint64_t kMaxWebViewFullDocPixels = 16ull * 1000ull * 1000ull;
inline constexpr uint32_t kWebViewMinOpenLongEdge = 2048u;
// 4992 x 2808 = 14.02MP covers a full 4K (3840x2160) 1.30x overscan tile at 100% 1:1 native pixels.
inline constexpr uint32_t kMaxWebViewTileAxis = 4992u;
inline constexpr uint64_t kMaxWebViewSurfacePixels = 15ull * 1000ull * 1000ull;

struct SvgRoiProjection {
    bool useRoi = false;
    uint32_t boundsW = 1;
    uint32_t boundsH = 1;
    float tileScreenW = 1.0f;
    float tileScreenH = 1.0f;
    float capScale = 1.0f;
    double renderScale = 1.0; // Unbounded physical pixels per SVG intrinsic unit
    float cxOffset = 0.0f;
    float cyOffset = 0.0f;
    double vbX = 0.0;
    double vbY = 0.0;
    double vbW = 1.0;
    double vbH = 1.0;
};

inline void ComputeSafeWebViewTileDims(float viewportW, float effViewportH,
                                       uint32_t maxTextureDim,
                                       float& outTileW, float& outTileH,
                                       float& outCapScale,
                                       float overscanFactor = kWebViewOverscanFactor) noexcept {
    const uint32_t hwMax = (maxTextureDim >= 256u) ? maxTextureDim : 256u;
    const uint32_t maxAxisLimit = (std::min)(hwMax, kMaxWebViewTileAxis);
    const float safeOverscan = (overscanFactor >= 1.0f) ? overscanFactor : 1.0f;
    const float rawW = (std::max)(1.0f, viewportW * safeOverscan);
    const float rawH = (std::max)(1.0f, effViewportH * safeOverscan);
    const float maxAxis = static_cast<float>(maxAxisLimit);
    const double maxArea = static_cast<double>(kMaxWebViewSurfacePixels);

    float cap = 1.0f;
    const float peak = (std::max)(rawW, rawH);
    if (peak > maxAxis) {
        cap = (std::min)(cap, maxAxis / peak);
    }
    const double area = static_cast<double>(rawW) * static_cast<double>(rawH);
    if (area > maxArea) {
        const float areaCap = static_cast<float>(std::sqrt(maxArea / area));
        cap = (std::min)(cap, areaCap);
    }
    outCapScale = (std::max)(0.05f, cap);
    outTileW = (std::max)(1.0f, rawW * outCapScale);
    outTileH = (std::max)(1.0f, rawH * outCapScale);
}

inline void ComputeFullDocBounds(float contentW, float contentH, float displayZoom,
                                 uint32_t maxTextureDim, bool isInitialOpen,
                                 uint32_t& outW, uint32_t& outH) noexcept {
    const uint32_t hwMax = (maxTextureDim >= 256u) ? maxTextureDim : 256u;
    const uint32_t maxAxisLimit = (std::min)(hwMax, kMaxWebViewFullDocAxis);
    const float safeW = (contentW > 1.0f) ? contentW : 1.0f;
    const float safeH = (contentH > 1.0f) ? contentH : 1.0f;
    const float maxAxis = static_cast<float>(maxAxisLimit);
    const double maxArea = static_cast<double>(kMaxWebViewFullDocPixels);

    const float byAxis = (std::min)(maxAxis / safeW, maxAxis / safeH);
    const float byArea = static_cast<float>(
        std::sqrt(maxArea / (static_cast<double>(safeW) * static_cast<double>(safeH))));
    const float hardCapScale = (std::max)(0.01f, (std::min)(byAxis, byArea));

    const float safeZoom = (displayZoom > 0.05f) ? displayZoom : 0.05f;
    const float baselineZoom = isInitialOpen ? (std::max)(safeZoom, 1.0f) : safeZoom;
    float desired = baselineZoom * 1.25f;

    // Give small/medium SVGs a crisp 2K full-document floor from frame 0 so window resize zoom
    // stays razor-sharp on GPU with zero SwapChain reallocations and gives CapturePreview a sharp proxy.
    const float longEdge = (std::max)(safeW, safeH);
    const float minOpenScale =
        static_cast<float>((std::min)(maxAxisLimit, kWebViewMinOpenLongEdge)) / longEdge;
    desired = (std::max)(desired, minOpenScale);

    const float scale = (std::clamp)(desired, 0.01f, hardCapScale);
    const uint32_t rawW = static_cast<uint32_t>((std::max)(1L, std::lround(safeW * scale)));
    const uint32_t rawH = static_cast<uint32_t>((std::max)(1L, std::lround(safeH * scale)));
    outW = (std::clamp)(rawW, 1u, maxAxisLimit);
    outH = (std::clamp)(rawH, 1u, maxAxisLimit);
}

inline SvgRoiProjection ComputeSvgRoiProjection(
    float contentW, float contentH,
    float displayZoom, float displayPanX, float displayPanY, float galleryH,
    float viewportW, float effViewportH,
    float totalRotationDeg, float flipX, float flipY,
    uint32_t maxTextureDim, bool currentlyInRoi) noexcept {

    SvgRoiProjection out{};
    const uint32_t hwMax = (maxTextureDim >= 256u) ? maxTextureDim : 256u;
    const uint32_t fdMaxAxisLimit = (std::min)(hwMax, kMaxWebViewFullDocAxis);

    const float safeW = (contentW > 1.0f) ? contentW : 1.0f;
    const float safeH = (contentH > 1.0f) ? contentH : 1.0f;
    const float safeZoom = (displayZoom > 0.0001f) ? displayZoom : 0.0001f;
    const float safeVpW = (viewportW > 1.0f) ? viewportW : 1.0f;
    const float safeEffH = (effViewportH > 1.0f) ? effViewportH : 1.0f;

    // Project screen viewport AABB back into unrotated SVG axis orientation so arbitrary
    // 0/90/180/270 (or free-angle) rotations size the tile cleanly with zero corner clipping.
    const float normRot = std::fmod(std::fmod(totalRotationDeg, 360.0f) + 360.0f, 360.0f);
    constexpr float kDegToRad = 0.01745329251994329577f;
    const float rad = normRot * kDegToRad;
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    const float absC = std::fabs(c);
    const float absS = std::fabs(s);

    const float svgAxisVpW = safeVpW * absC + safeEffH * absS;
    const float svgAxisVpH = safeVpW * absS + safeEffH * absC;

    ComputeSafeWebViewTileDims(svgAxisVpW, svgAxisVpH, hwMax,
                               out.tileScreenW, out.tileScreenH, out.capScale,
                               kWebViewOverscanFactor);

    const float imgScaledW = safeW * safeZoom;
    const float imgScaledH = safeH * safeZoom;

    // Enter ROI when scaled artwork exceeds the viewport overscan tile OR exceeds the
    // Full-Document native resolution cap (e.g. ultra-wide banners at 1:1).
    const float fdMaxAxis = static_cast<float>(fdMaxAxisLimit);
    const double fdMaxArea = static_cast<double>(kMaxWebViewFullDocPixels);
    const float fdScale = (std::min)(
        (std::min)(fdMaxAxis / safeW, fdMaxAxis / safeH),
        static_cast<float>(std::sqrt(fdMaxArea / (static_cast<double>(safeW) * static_cast<double>(safeH)))));
    const float fdCapW = safeW * fdScale;
    const float fdCapH = safeH * fdScale;

    const float enterExitFactor = currentlyInRoi ? 0.90f : 1.05f;
    const float vpLimitW = (out.tileScreenW / out.capScale) * enterExitFactor;
    const float vpLimitH = (out.tileScreenH / out.capScale) * enterExitFactor;
    const bool exceedsViewportTile = (imgScaledW > vpLimitW || imgScaledH > vpLimitH);
    const bool exceedsFullDocCap =
        (imgScaledW > fdCapW * enterExitFactor || imgScaledH > fdCapH * enterExitFactor);

    out.useRoi = exceedsViewportTile || exceedsFullDocCap;
    if (!out.useRoi) {
        return out;
    }

    out.boundsW = static_cast<uint32_t>((std::max)(1L, std::lround(out.tileScreenW)));
    out.boundsH = static_cast<uint32_t>((std::max)(1L, std::lround(out.tileScreenH)));

    // Effective viewport center in m_imageContainer screen space (relative to window center)
    const float rx = (0.0f - displayPanX) / safeZoom;
    const float ry = (galleryH * 0.5f - displayPanY) / safeZoom;

    // Inverse M = Flip * Rot(angle) -> M^-1 = Rot(-angle) * Flip
    const float ux = rx * c + ry * s;
    const float uy = -rx * s + ry * c;
    out.cxOffset = ux * (flipX < 0.0f ? -1.0f : 1.0f);
    out.cyOffset = uy * (flipY < 0.0f ? -1.0f : 1.0f);

    // Unbounded double-precision renderScale: root <svg> viewBox shrinks cleanly at ANY zoom!
    out.renderScale = (std::max)(
        1.0e-5, static_cast<double>(safeZoom) * static_cast<double>(out.capScale));

    const double centerSvgX = static_cast<double>(safeW) * 0.5 + static_cast<double>(out.cxOffset);
    const double centerSvgY = static_cast<double>(safeH) * 0.5 + static_cast<double>(out.cyOffset);

    out.vbW = (std::max)(1.0e-9, static_cast<double>(out.boundsW) / out.renderScale);
    out.vbH = (std::max)(1.0e-9, static_cast<double>(out.boundsH) / out.renderScale);
    out.vbX = centerSvgX - out.vbW * 0.5;
    out.vbY = centerSvgY - out.vbH * 0.5;
    return out;
}

} // namespace QuickView
