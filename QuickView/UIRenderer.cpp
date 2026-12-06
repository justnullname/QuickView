#include "UIRenderer.h"
#include "RatingStore.h"
#include "StringUtils.h"
#include "AppStrings.h"
#include <Shlwapi.h>
#pragma comment(lib, "Shlwapi.lib")
#include "SupportedExtensions.h"
#include <optional>
#include "CompareController.h"
#include "DebugMetrics.h"
#include "DialogController.h"
#include "EditState.h"
#include "GalleryOverlay.h"
#include "HelpOverlay.h"
#include "ImageLoaderSimd.h"
#include "SettingsOverlay.h"
#include "PrintPreviewUI.h"
#include "ExportPanel.h"
#include "AiActionOverlay.h"
#include "OcrOverlay.h"
#include "GeekWidgets.h"
#include "ThemePalette.h"
#include "SystemInfo.h"
#include <functional> // For std::hash

extern bool GetPrimaryImageDisplayMetrics(HWND hwnd, ImageDisplayMetrics& out);

namespace {
    template <class T>
    inline void CombineHash(uint64_t& seed, const T& v) {
        std::hash<T> hasher;
        seed ^= hasher(v) + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
    }

#ifdef __clang__
    __attribute__((minsize, noinline))
#else
    __declspec(noinline)
#endif
    void RenderOcrOverlayCold(
        ID2D1DeviceContext* dc,
        HWND hwnd,
        float winW,
        float winH,
        float uiScale)
    {
        ImageDisplayMetrics metrics{};
        GetPrimaryImageDisplayMetrics(hwnd, metrics);
        QuickView::UI::OcrViewportMetrics ovp{};
        ovp.imgDrawX = metrics.imgDrawX;
        ovp.imgDrawY = metrics.imgDrawY;
        ovp.totalScale = metrics.totalScale;
        ovp.visualW = metrics.visualW;
        ovp.visualH = metrics.visualH;
        ovp.winW = winW;
        ovp.winH = winH;
        ovp.valid = metrics.valid;
        QuickView::UI::OcrOverlay::Instance().SetUIScale(uiScale > 0.0f ? uiScale : 1.0f);
        QuickView::UI::OcrOverlay::Instance().Render(dc, ovp);
    }
}
#include "Toolbar.h"
#include <algorithm>
#include <cmath>
#include <vector>

#include "ImageEngine.h" // [v3.1] Access for HasEmbeddedThumb
#include "GeekIconRenderer.h"
#include "AppContext.h"   // [Loupe] loupe + compare state
#include "PaneContext.h"  // [Loupe] per-pane image + view transform

// External globals (retained - these are global state needed by overlays)
extern Toolbar g_toolbar;
extern GalleryOverlay g_gallery;
extern SettingsOverlay g_settingsOverlay;
extern HelpOverlay g_helpOverlay;
extern ImageEngine* g_pImageEngine; // [v3.1] Accessor (renamed from g_imageEngine)

#include "FileNavigator.h"
extern FileNavigator& g_navigator;
extern RatingStore g_ratingStore;

// Dialog rendering is handled by DialogController

extern RuntimeConfig g_runtime;
 // [Fix] Loading indicator for progress bar
extern bool g_isLeftPaneDecoding; // [Fix] Left pane decoding status
extern bool g_isNavigatingToTitan; // [Fix] Restrict decode progress bar to Titan images
extern ViewState& g_viewState;  // [v3.2] For Nav Indicators
extern CImageLoader::ImageMetadata& g_currentMetadata;  // [v3.2] For Info Panel
extern std::wstring& g_imagePath;  // [v3.2] For Info Panel
extern AppConfig g_config;
extern int GetCurrentZoomPercent(); // [v3.2.3] For Info Panel Zoom Display
extern bool GetCompareIndicatorState(int& outPane, float& outSplitRatio, bool& outIsWipe);
extern bool GetCompareInfoSnapshot(CImageLoader::ImageMetadata& left, CImageLoader::ImageMetadata& right);
extern bool GetAdaptiveUiPaneSnapshot(int paneIndex, AdaptiveUiPaneSnapshot& outSnapshot);
extern int GetNavigatorPaneCount();
extern bool ComputeNavigatorPaneMetrics(PaneSlot slot, float winW, float winH, int numPanes, bool useSmoothZoom, NavigatorPaneMetrics& outMetrics);

static void GetMaximizedWindowPaddings(HWND hwnd, bool isFullscreen, float& outPadX, float& outPadY) {
    outPadX = 0.0f;
    outPadY = 0.0f;
    if (!hwnd || isFullscreen || !IsZoomed(hwnd)) return;

    // Measure actual client-area overflow past the monitor work area.
    // When WM_NCCALCSIZE clamps maximized bounds to rcWork, this resolves to 0.
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!hMon) return;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    POINT ptClientOrigin{ 0, 0 };
    if (GetMonitorInfoW(hMon, &mi) && ClientToScreen(hwnd, &ptClientOrigin)) {
        outPadX = static_cast<float>((std::max)(0L, mi.rcWork.left - ptClientOrigin.x));
        outPadY = static_cast<float>((std::max)(0L, mi.rcWork.top - ptClientOrigin.y));
    }
}

static bool PointInRect(float x, float y, const D2D1_RECT_F& rect) {
    return x >= rect.left && x <= rect.right && y >= rect.top && y <= rect.bottom;
}

static void DrawFallbackGlassBorder(
    ID2D1DeviceContext* dc,
    ID2D1SolidColorBrush* reusableBrush,
    const D2D1_ROUNDED_RECT& roundedRect,
    float uiScale,
    float opacity = 1.0f) {
    if (!dc || !reusableBrush || !g_config.GlassShowBorders) return;
    const float strokeW = g_config.GetVectorStrokeWeight() * uiScale;
    if (strokeW <= 0.0f) return;

    const bool isLight = IsLightThemeActive();
    const D2D1_COLOR_F borderColor = isLight
        ? D2D1::ColorF(0.12f, 0.16f, 0.24f, 0.24f)
        : D2D1::ColorF(0.78f, 0.84f, 0.96f, 0.22f);

    const D2D1_COLOR_F prevColor = reusableBrush->GetColor();
    const float prevOpacity = reusableBrush->GetOpacity();
    reusableBrush->SetColor(borderColor);
    reusableBrush->SetOpacity(opacity);
    dc->DrawRoundedRectangle(roundedRect, reusableBrush, strokeW);
    reusableBrush->SetColor(prevColor);
    reusableBrush->SetOpacity(prevOpacity);
}

namespace {
inline void ApplyStarAccent(IDWriteTextLayout* layout, std::wstring_view text, ID2D1Brush* accentBrush) {
    if (!layout || !accentBrush) return;
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == L'\u2605') {
            size_t start = i;
            while (i < text.size() && text[i] == L'\u2605') {
                i++;
            }
            DWRITE_TEXT_RANGE range{ (UINT32)start, (UINT32)(i - start) };
            layout->SetDrawingEffect(accentBrush, range);
        } else {
            i++;
        }
    }
}

// Delegate to shared StringUtils
static std::vector<std::wstring> SplitString(const std::wstring& str, wchar_t delim) {
    return QuickView::SplitAndTrimCSV(str, delim);
}

static std::wstring FormatHdrNits(float nits);
static std::wstring FormatHdrStops(float stops);
static bool IsHdrLikeContent(const CImageLoader::ImageMetadata& metadata);
static std::wstring BuildDynamicRangeLabel(const CImageLoader::ImageMetadata& metadata);
static std::wstring BuildHdrSummary(const CImageLoader::ImageMetadata& metadata);
static std::wstring BuildHdrDetail(const QuickView::HdrStaticMetadata& hdr);

static int ClampToInt(float value, int low, int high) {
    if (high < low) return low;
    const int rounded = static_cast<int>(std::lround(value));
    return (std::clamp)(rounded, low, high);
}

[[maybe_unused]] static void DrawTextWithFourWayShadow(
    ID2D1DeviceContext* dc,
    const wchar_t* text,
    UINT32 length,
    IDWriteTextFormat* format,
    const D2D1_RECT_F& rect,
    ID2D1Brush* textBrush,
    ID2D1Brush* shadowBrush,
    float shadowOffset)
{
    if (!dc || !text || !format || !textBrush) return;
    if (shadowBrush && shadowOffset > 0.0f) {
        dc->DrawText(text, length, format, D2D1::RectF(rect.left - shadowOffset, rect.top, rect.right - shadowOffset, rect.bottom), shadowBrush);
        dc->DrawText(text, length, format, D2D1::RectF(rect.left + shadowOffset, rect.top, rect.right + shadowOffset, rect.bottom), shadowBrush);
        dc->DrawText(text, length, format, D2D1::RectF(rect.left, rect.top - shadowOffset, rect.right, rect.bottom - shadowOffset), shadowBrush);
        dc->DrawText(text, length, format, D2D1::RectF(rect.left, rect.top + shadowOffset, rect.right, rect.bottom + shadowOffset), shadowBrush);
    }
    dc->DrawText(text, length, format, rect, textBrush);
}
}

// ============================================================================
// UIRenderer Implementation - 3-Layer Architecture
// ============================================================================

HRESULT UIRenderer::Initialize(CompositionEngine* compEngine, IDWriteFactory* dwriteFactory) {
    if (!compEngine || !dwriteFactory) return E_INVALIDARG;
    
    m_compEngine = compEngine;
    m_dwriteFactory = dwriteFactory;
    
    // Mark all layers dirty for initial render
    m_isStaticDirty = true;
    m_isDynamicDirty = true;
    m_isGalleryDirty = true;
    
    return S_OK;
}

void UIRenderer::SetUIScale(float scale) {
    if (scale < 0.75f) scale = 0.75f;
    if (scale > 4.0f) scale = 4.0f;
    if (fabsf(m_uiScale - scale) < 0.001f) return;

    m_uiScale = scale;
    m_osdFormat.Reset();
    m_debugFormat.Reset();
    m_panelFormat.Reset();
    m_welcomeTitleFormat.Reset();
    m_welcomeSubtitleFormat.Reset();
    m_welcomeBtnFormat.Reset();
    MarkStaticDirty();
    MarkDynamicDirty();
    MarkGalleryDirty();
}

float UIRenderer::GetInfoPanelScale() const {
    switch (g_config.InfoPanelScale) {
        case 1: return 1.0f;
        case 2: return 1.25f;
        case 3: return 1.50f;
        case 4: return 1.75f;
        case 5: return 2.0f;
        default: return m_uiScale;
    }
}

// ============================================================================
// State Injection Methods (Decoupling from main.cpp globals)
// ============================================================================

void UIRenderer::UpdateMetadata(const CImageLoader::ImageMetadata& metadata, const std::wstring& imagePath) {
    m_metadata = metadata;
    m_imagePath = imagePath;
    g_imagePath = imagePath; 
    m_lastInfoStateHash = 0; // Force cache invalidation
    m_lastCompactInfoStateHash = 0; // Force compact cache invalidation
    m_lastCompareStateHash = 0; // Force compare cache invalidation
    BuildInfoGrid();  // Rebuild grid when metadata changes
    MarkStaticDirty();
}

void UIRenderer::UpdateViewState(const ViewState& viewState) {
    m_viewState = viewState;
}

void UIRenderer::UpdateHoverState(POINT mousePos, int hoverRowIndex) {
  m_lastMousePos = mousePos;

  if (g_imagePath.empty() && !g_gallery.IsVisible()) {
    int oldHover = m_hoverWelcomeBtn;
    if (PointInRect((float)mousePos.x, (float)mousePos.y,
                    m_welcomeOpenFileRect)) {
      m_hoverWelcomeBtn = 1;
    } else if (PointInRect((float)mousePos.x, (float)mousePos.y,
                           m_welcomeOpenFolderRect)) {
      m_hoverWelcomeBtn = 2;
    } else {
      m_hoverWelcomeBtn = 0;
    }
    if (m_hoverWelcomeBtn != oldHover) {
      MarkStaticDirty();
      extern void RequestRepaint(QuickView::PaintLayer layer);
      RequestRepaint(QuickView::PaintLayer::Static);
    }
    return;
  }

  bool changed = (m_hoverRowIndex != hoverRowIndex);
  m_hoverRowIndex = hoverRowIndex;
  if (changed)
    MarkStaticDirty(); // Tooltip/hover highlight change
}

void UIRenderer::UpdateAnimationState(const AnimationPlaybackState& animState) {
    bool dirty = false;
    if (m_animState.IsAnimated != animState.IsAnimated) dirty = true;
    if (m_animState.IsPlaying != animState.IsPlaying) dirty = true;
    if (m_animState.CurrentFrameIndex != animState.CurrentFrameIndex) dirty = true;
    
    m_animState = animState;
    if (dirty) {
        MarkStaticDirty();  // Toolbar buttons might change
        MarkDynamicDirty(); // Scrubber and UI might change
    }
}

// ============================================================================
// Hit Testing
// ============================================================================

HitTestResult UIRenderer::HitTest(float x, float y) {
    HitTestResult result;
    const float s = m_uiScale;
    
    // Every hit test should start by resetting the hover state
    m_hoverRowIndex = -1;

    // Welcome Screen Hit Testing (Cold start empty state)
    if (g_imagePath.empty() && !g_gallery.IsVisible()) {
      if (PointInRect(x, y, m_welcomeOpenFileRect)) {
        result.type = UIHitResult::WelcomeOpenFile;
        return result;
      }
      if (PointInRect(x, y, m_welcomeOpenFolderRect)) {
        result.type = UIHitResult::WelcomeOpenFolder;
        return result;
      }
      return result;
    }

    // Only hit test if info panel OR HUD is visible
    extern GalleryOverlay g_gallery;
    extern SettingsOverlay g_settingsOverlay;
    extern HelpOverlay g_helpOverlay;
    float cx = m_width / 2.0f;
    float neckH = 40.0f * s;
    float neckW = 200.0f * s;
    bool isInNeck = (m_lastMousePos.y >= 0 && m_lastMousePos.y < neckH &&
                     m_lastMousePos.x >= cx - neckW && m_lastMousePos.x <= cx + neckW);
    bool isHotspotShowing = !g_imagePath.empty() && !g_gallery.IsVisible() && !g_settingsOverlay.IsVisible() && !g_helpOverlay.IsVisible() && !g_cropState.IsActive && (g_config.GalleryTriggerMode == 1 || g_config.GalleryTriggerMode == 2) && (m_width >= 300.0f * s) && (m_height >= 200.0f * s) && isInNeck;

    bool isFilmstripActive = g_gallery.IsVisible() && g_gallery.GetMode() == GalleryMode::Filmstrip;
    bool hideInfoPanel = g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || (g_gallery.IsVisible() && !isFilmstripActive);
    bool hideHud = g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || g_gallery.IsVisible() || AppContext::GetInstance().Dialog.IsVisible;

    bool isMouseInPanel = (m_lastInfoPanelRect.right > m_lastInfoPanelRect.left &&
                           x >= m_lastInfoPanelRect.left && x <= m_lastInfoPanelRect.right &&
                           y >= m_lastInfoPanelRect.top && y <= m_lastInfoPanelRect.bottom);
    bool isMouseInHud = (m_lastHUDRect.right > m_lastHUDRect.left &&
                         x >= m_lastHUDRect.left && x <= m_lastHUDRect.right &&
                         y >= m_lastHUDRect.top && y <= m_lastHUDRect.bottom);

    bool hudVisible = IsCompareModeActive() && g_runtime.ShowCompareInfo && !hideHud;
    if (hudVisible) {
        bool overlapsHotspot = (m_lastHUDRect.top < neckH && m_lastHUDRect.right > cx - neckW && m_lastHUDRect.left < cx + neckW);
        if (isHotspotShowing && overlapsHotspot && !isMouseInHud) {
            hudVisible = false;
        }
    }
    
    bool infoPanelVisible = g_runtime.ShowInfoPanel && !hideInfoPanel;
    if (infoPanelVisible) {
        bool overlapsHotspot = (m_lastInfoPanelRect.top < neckH && m_lastInfoPanelRect.right > cx - neckW && m_lastInfoPanelRect.left < cx + neckW);
        if (isHotspotShowing && overlapsHotspot && !isMouseInPanel) {
            infoPanelVisible = false;
        }
    }

    if (!infoPanelVisible && !hudVisible) return result;

    // HUD Hit Test (if visible)
    if (hudVisible) {
        m_lastMousePos = { (long)x, (long)y }; // [Fix] Update mouse pos for HUD internal hit test
        
        // HUD Toggle Buttons
        if (PointInRect(x, y, m_hudToggleLiteRect)) {
            result.type = UIHitResult::HudToggleLite;
            return result;
        }
        if (PointInRect(x, y, m_hudToggleExpandRect)) {
            result.type = UIHitResult::HudToggleExpand;
            return result;
        }
        
        if (PointInRect(x, y, m_panelToggleRect)) {
            result.type = UIHitResult::HudToggleLite;
            return result;
        }

        if (PointInRect(x, y, m_panelCloseRect)) {
            result.type = UIHitResult::PanelClose;
            return result;
        }

        if (PointInRect(x, y, m_hdrDetailsToggleRect)) {
            result.type = UIHitResult::HdrDetailsToggle;
            return result;
        }

        if (PointInRect(x, y, m_lastHUDRect)) {
            result.type = UIHitResult::InfoRow; 
            result.rowIndex = -2; // Default for empty HUD space

            // Check individual rows to trigger repaint on hover change
            for (size_t i = 0; i < m_compareRowRects.size(); ++i) {
                if (PointInRect(x, y, m_compareRowRects[i])) {
                    result.rowIndex = -100 - (int)i; // Unique ID for Compare HUD rows
                    break;
                }
            }

            m_hoverRowIndex = result.rowIndex; // Set hover state here for prompt tooltip
            return result;
        }
    }
    
    if (!infoPanelVisible) return result;
    
    // Panel Toggle Button
    if (x >= m_panelToggleRect.left && x <= m_panelToggleRect.right &&
        y >= m_panelToggleRect.top && y <= m_panelToggleRect.bottom) {
        result.type = UIHitResult::PanelToggle;
        return result;
    }
    
    // Panel Close Button
    if (x >= m_panelCloseRect.left && x <= m_panelCloseRect.right &&
        y >= m_panelCloseRect.top && y <= m_panelCloseRect.bottom) {
        result.type = UIHitResult::PanelClose;
        return result;
    }

    if (x >= m_hdrDetailsToggleRect.left && x <= m_hdrDetailsToggleRect.right &&
        y >= m_hdrDetailsToggleRect.top && y <= m_hdrDetailsToggleRect.bottom) {
        result.type = UIHitResult::HdrDetailsToggle;
        return result;
    }
    
    // GPS Coordinates (when expanded)
    if (g_runtime.InfoPanelExpanded && g_currentMetadata.HasGPS) {
        if (x >= m_gpsCoordRect.left && x <= m_gpsCoordRect.right &&
            y >= m_gpsCoordRect.top && y <= m_gpsCoordRect.bottom) {
            result.type = UIHitResult::GPSCoord;
            wchar_t buf[64];
            swprintf_s(buf, L"%.5f, %.5f", g_currentMetadata.Latitude, g_currentMetadata.Longitude);
            result.payload = buf;
            return result;
        }
        
        // GPS Link
        if (x >= m_gpsLinkRect.left && x <= m_gpsLinkRect.right &&
            y >= m_gpsLinkRect.top && y <= m_gpsLinkRect.bottom) {
            result.type = UIHitResult::GPSLink;
            wchar_t url[256];
            swprintf_s(url, L"https://www.bing.com/maps?q=%.5f,%.5f", 
                g_currentMetadata.Latitude, g_currentMetadata.Longitude);
            result.payload = url;
            return result;
        }
    }
    
    // Info Grid Rows (when expanded)
    if (g_runtime.InfoPanelExpanded && !m_infoGrid.empty()) {
        for (size_t i = 0; i < m_infoGrid.size(); i++) {
            const D2D1_RECT_F& rowRect = m_infoGrid[i].hitRect;
            if (x >= rowRect.left && x <= rowRect.right &&
                y >= rowRect.top && y <= rowRect.bottom) {
                result.type = UIHitResult::InfoRow;
                result.rowIndex = (int)i;
                
                const auto& row = m_infoGrid[i];
                if (row.label && wcscmp(row.label, L"HDR Pro") == 0) {
                    result.type = UIHitResult::HdrDetailsToggle;
                    m_hoverRowIndex = (int)i;
                    return result;
                }
                // Determine what to copy
                if (row.label && wcscmp(row.label, L"File") == 0) {
                    result.payload = g_imagePath;
                } else if (!row.fullText.empty()) {
                    result.payload = row.fullText;
                } else {
                    result.payload = row.valueMain;
                }
                
                // Update hover state
                m_hoverRowIndex = (int)i;
                return result;
            }
        }
    }
    
    // Draggable Panel Body
    if (x >= m_lastInfoPanelRect.left && x <= m_lastInfoPanelRect.right &&
        y >= m_lastInfoPanelRect.top && y <= m_lastInfoPanelRect.bottom) {
        result.type = UIHitResult::InfoPanelDrag;
        return result;
    }

    // Not on any clickable element, reset hover
    m_hoverRowIndex = -1;
    
    return result;
}

// ============================================================================
// Text Measurement Helpers
// ============================================================================

float UIRenderer::MeasureTextWidth(std::wstring_view text, IDWriteTextFormat* format) const {
    IDWriteTextFormat* useFormat = format ? format : m_panelFormat.Get();
    if (text.empty() || !useFormat || !m_dwriteFactory) return 0.0f;
    
    ComPtr<IDWriteTextLayout> layout;
    m_dwriteFactory->CreateTextLayout(
        text.data(), (UINT32)text.length(),
        useFormat, 2000.0f, 100.0f, &layout
    );
    
    if (!layout) return 0.0f;
    
    DWRITE_TEXT_METRICS metrics;
    if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        return metrics.widthIncludingTrailingWhitespace;
    }
    return 0.0f;
}

float UIRenderer::MeasureTextHeight(std::wstring_view text, IDWriteTextFormat* format, float maxWidth) {
    IDWriteTextFormat* useFormat = format ? format : m_panelFormat.Get();
    if (text.empty() || !useFormat || !m_dwriteFactory) return 0.0f;
    
    ComPtr<IDWriteTextLayout> layout;
    m_dwriteFactory->CreateTextLayout(
        text.data(), (UINT32)text.length(),
        useFormat, maxWidth, 1000.0f, &layout
    );
    
    if (!layout) return 0.0f;
    
    DWRITE_TEXT_METRICS metrics;
    if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        return metrics.height;
    }
    return 0.0f;
}

std::wstring UIRenderer::MakeMiddleEllipsis(float maxWidth, std::wstring_view text, IDWriteTextFormat* format) {
    if (text.empty()) return std::wstring(text);
    
    // Quick check full text
    float fullWidth = MeasureTextWidth(text, format);
    if (fullWidth <= maxWidth) return std::wstring(text);
    
    float ellipsisWidth = MeasureTextWidth(L"...", format);
    float availWidth = maxWidth - ellipsisWidth;
    if (availWidth <= 0) return L"...";
    
    // Binary Search for Maximum 'Keep Characters'
    size_t minLen = 2; // At least 1 char on each side
    size_t maxLen = text.length() - 1; 
    std::wstring bestResult = std::wstring(text.substr(0, 1)) + L"..." + std::wstring(text.substr(text.length() - 1)); // Baseline fallback
    
    while (minLen <= maxLen) {
        size_t mid = minLen + (maxLen - minLen) / 2;
        size_t keepEnd = mid / 2;
        size_t keepStart = mid - keepEnd;
        
        std::wstring candidate = std::wstring(text.substr(0, keepStart)) + L"..." + std::wstring(text.substr(text.length() - keepEnd));
        float w = MeasureTextWidth(candidate, format);
        
        if (w <= maxWidth) {
            bestResult = candidate;
            minLen = mid + 1; // Try more chars
        } else {
            maxLen = mid - 1; // Too long, try fewer
        }
    }
    
    return bestResult;
}

std::wstring UIRenderer::MakeEndEllipsis(float maxWidth, std::wstring_view text, IDWriteTextFormat* format) {
    if (text.empty()) return std::wstring(text);
    
    float fullWidth = MeasureTextWidth(text, format);
    if (fullWidth <= maxWidth) return std::wstring(text);
    
    float ellipsisWidth = MeasureTextWidth(L"...", format);
    float availWidth = maxWidth - ellipsisWidth;
    if (availWidth <= 0) return L"...";
    
    // Binary search for optimal length
    size_t lo = 0, hi = text.length();
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        float w = MeasureTextWidth(text.substr(0, mid), format);
        if (w <= availWidth) lo = mid;
        else hi = mid - 1;
    }
    
    return std::wstring(text.substr(0, lo)) + L"...";
}

void UIRenderer::SetOSD(const std::wstring& text, float opacity, D2D1_COLOR_F color, OSDPosition pos, float progress) {
    m_osdText = text;
    m_osdOpacity = opacity;
    m_osdColor = color;
    m_osdPos = pos;
    m_osdProgress = progress;
    // Reset compare fields
    m_osdTextLeft = L"";
    m_osdTextRight = L"";
    m_isCompareOSD = false;
    MarkOSDDirty();
}

void UIRenderer::SetCompareOSD(const std::wstring& left, const std::wstring& right, float opacity, D2D1_COLOR_F color) {
    m_osdTextLeft = left;
    m_osdTextRight = right;
    m_osdOpacity = opacity;
    m_osdColor = color;
    m_osdPos = OSDPosition::Bottom;
    m_osdProgress = -1.0f;
    m_isCompareOSD = true;
    m_osdText = L"COMPARE"; // dummy
    MarkOSDDirty();
}

RECT UIRenderer::CalculateOSDDirtyRect() {
    const float s = m_uiScale;
    float paddingH = 30.0f * s; (void)paddingH;
    float paddingV = 15.0f * s; (void)paddingV;
    float maxOSDWidth = 800.0f * s;  // Estimated max
    float maxOSDHeight = 80.0f * s;  // Estimated max
    
    // Conservative coverage
    float toastW = std::min(maxOSDWidth, (float)m_width * 0.8f);
    float toastH = maxOSDHeight;
    
    float x = (m_width - toastW) / 2.0f;
    float y = 0.0f;
    
    if (m_osdPos == OSDPosition::Top) {
        y = 60.0f * s; // Top offset
    } else if (m_osdPos == OSDPosition::TopRight) {
        x = m_width - toastW - 20.0f * s;
        y = 55.0f * s;
    } else {
        y = m_height - toastH - 100.0f * s; // Bottom offset
    }
    
    // Expand margin
    const float MARGIN = 10.0f * s;
    x = std::max(0.0f, x - MARGIN);
    y = std::max(0.0f, y - MARGIN);
    float right = std::min((float)m_width, x + toastW + MARGIN * 2);
    float bottom = std::min((float)m_height, y + toastH + MARGIN * 2);
    
    // Merge with previous frame rect (to clear old position)
    if (m_lastOSDRect.right > 0) {
        x = std::min(x, m_lastOSDRect.left);
        y = std::min(y, m_lastOSDRect.top);
        right = std::max(right, m_lastOSDRect.right);
        bottom = std::max(bottom, m_lastOSDRect.bottom);
    }
    
    // Save current rect
    m_lastOSDRect = D2D1::RectF(x, y, right, bottom);
    
    return RECT{ (LONG)x, (LONG)y, (LONG)right, (LONG)bottom };
}

void UIRenderer::EnsureTextFormats() {
    if (!m_dwriteFactory) return;
    const float s = m_uiScale;
    
    if (!m_osdFormat) {
        m_dwriteFactory->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.0f * s, AppStrings::g.CurrentLocale, &m_osdFormat
        );
        if (m_osdFormat) {
            m_osdFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_osdFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    }
    
    if (!m_debugFormat) {
        m_dwriteFactory->CreateTextFormat(
            L"Consolas", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            12.0f, AppStrings::g.CurrentLocale, &m_debugFormat
        );
        if (m_debugFormat) {
            m_debugFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    
    float currentPanelScale = GetInfoPanelScale();
    if (m_panelFormat && fabsf(m_lastPanelScale - currentPanelScale) > 0.001f) {
        m_panelFormat.Reset();
    }

    if (!m_panelFormat) {
        m_lastPanelScale = currentPanelScale;
        m_dwriteFactory->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f * currentPanelScale, AppStrings::g.CurrentLocale, &m_panelFormat
        );
        if (m_panelFormat) {
            m_panelFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            m_panelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    if (!m_welcomeTitleFormat) {
      m_dwriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 24.0f * s,
          AppStrings::g.CurrentLocale, &m_welcomeTitleFormat);
      if (m_welcomeTitleFormat) {
        m_welcomeTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        m_welcomeTitleFormat->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }

    if (!m_welcomeSubtitleFormat) {
      m_dwriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f * s,
          AppStrings::g.CurrentLocale, &m_welcomeSubtitleFormat);
      if (m_welcomeSubtitleFormat) {
        m_welcomeSubtitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        m_welcomeSubtitleFormat->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }

    if (!m_welcomeBtnFormat) {
      m_dwriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f * s,
          AppStrings::g.CurrentLocale, &m_welcomeBtnFormat);
      if (m_welcomeBtnFormat) {
        m_welcomeBtnFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        m_welcomeBtnFormat->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
      }
    }
}

void UIRenderer::OnResize(UINT width, UINT height) {
    if (width == m_width && height == m_height) return;
    
    m_width = width;
    m_height = height;
    
    if (m_compEngine && width > 0 && height > 0) {
        m_compEngine->Resize(width, height);
    }
    
    g_toolbar.UpdateLayout((float)width, (float)height);
    
    MarkStaticDirty();
    MarkDynamicDirty();
    MarkGalleryDirty();
}
// ============================================================================
// Main Render Entry Point
// ============================================================================

bool UIRenderer::RenderAll(HWND hwnd, float deltaTime) {
    if (!m_compEngine || !m_compEngine->IsInitialized()) return false;
    
    bool rendered = false;
    
    EnsureTextFormats();
    
    // [v6.0.8.2] Animation Updates (Must run even if layers aren't dirty yet to drive animation flags)
    g_gallery.Update(deltaTime, hwnd);

    // Note: Dirty flags are now managed by RequestRepaint() system.
    // DO NOT add auto-dirty checks here - they can block initial rendering.
    // RequestRepaint() should be called when UI state changes.
    
    // ===== Static Layer (Low-frequency updates) =====
    if (m_isStaticDirty) {
        ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Static, nullptr);
        if (dc) {
            QuickView::UI::GeekWidgets::BeginMarqueePass();
            RenderStaticLayer(dc, hwnd);
            m_marqueeStaticActive = QuickView::UI::GeekWidgets::EndMarqueePass();
            m_compEngine->EndLayerUpdate(UILayer::Static);
            m_isStaticDirty = false;
            rendered = true;
        }
    }
    
    // ===== Gallery Layer =====
    if (m_isGalleryDirty) {
        ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Gallery, nullptr);
        if (dc) {
            QuickView::UI::GeekWidgets::BeginMarqueePass();
            RenderGalleryLayer(dc);
            m_marqueeGalleryActive = QuickView::UI::GeekWidgets::EndMarqueePass();
            m_compEngine->EndLayerUpdate(UILayer::Gallery);
            m_isGalleryDirty = false;
            rendered = true;
        }
    }

    // ===== Dynamic Layer (Topmost, High Freq) =====
    if (m_isDynamicDirty) {
        // Smart Dirty Rects: Only use local updates when OSD changes
        bool useOSDDirtyRect = m_osdDirty && !m_dynamicFullDirty && !m_tooltipDirty && !AppContext::GetInstance().Loupe.active && !AppContext::GetInstance().GestureWheel.active && !m_borderGlowActive;
        
        if (useOSDDirtyRect && m_osdOpacity > 0.01f) {
            // Only OSD needs update - use Dirty Rects
            RECT osdRect = CalculateOSDDirtyRect();
            ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Dynamic, &osdRect);
            if (dc) {
                // Create brushes
                ComPtr<ID2D1SolidColorBrush> whiteBrush;
                dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &whiteBrush);
                m_whiteBrush = whiteBrush;
                
                DrawOSD(dc, hwnd); // Local draw
                m_compEngine->EndLayerUpdate(UILayer::Dynamic);
                rendered = true;
            }
        } else {
            // Full update
            ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Dynamic, nullptr);
            if (dc) {
                QuickView::UI::GeekWidgets::BeginMarqueePass();
                RenderDynamicLayer(dc, hwnd);
                m_marqueeDynamicActive = QuickView::UI::GeekWidgets::EndMarqueePass();
                m_compEngine->EndLayerUpdate(UILayer::Dynamic);
                rendered = true;
            }
        }
        
        // Reset all dirty flags
        m_isDynamicDirty = false;
        m_osdDirty = false;
        m_tooltipDirty = false;
        m_dynamicFullDirty = false;
    }

    const bool wantMarquee =
        (m_marqueeStaticActive && (g_settingsOverlay.IsVisible() || QuickView::ExportPanel::GetInstance().IsVisible())) ||
        (m_marqueeGalleryActive && g_gallery.IsVisible()) ||
        (m_marqueeDynamicActive && AppContext::GetInstance().Dialog.IsVisible);
    if (wantMarquee && !m_marqueeTimerActive) {
        ::SetTimer(hwnd, 3003, 33, nullptr);
        m_marqueeTimerActive = true;
    } else if (!wantMarquee && m_marqueeTimerActive) {
        ::KillTimer(hwnd, 3003);
        m_marqueeTimerActive = false;
    }
    
    return rendered;
}

// ============================================================================
// Static Layer: Toolbar, Window Controls, Info Panel, Settings
// ============================================================================

void UIRenderer::RenderStaticLayer(ID2D1DeviceContext* dc, HWND hwnd) {
    // Create brushes (each layer has a separate context and needs separate creation)
    // [Fix] Clear surface before drawing to prevent "ghosting" of previous state (e.g. pinned vs unpinned background)
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));

    // [Geek Glass] Initialize lazily here (we have valid context on the UI static layer)
    m_geekGlass.InitializeResources(dc);
    const auto& themePal = QuickView::UI::Theme::GetThemePalette();
    ComPtr<ID2D1SolidColorBrush> whiteBrush, blackBrush, accentBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &whiteBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.6f), &blackBrush);
    dc->CreateSolidColorBrush(themePal.accentFill, &accentBrush);
    
    m_whiteBrush = whiteBrush;
    m_blackBrush = blackBrush;
    m_accentBrush = accentBrush;

    // Welcome Screen (If no image loaded and gallery not active)
    if (g_imagePath.empty() && !g_gallery.IsVisible()) {
      extern bool g_isBootingWithImage;
      if (!g_isBootingWithImage) {
        DrawWelcomeScreen(dc);

        // Render overlays even on welcome screen if visible
        if (g_settingsOverlay.IsVisible()) {
          g_settingsOverlay.SetGeekGlassData(
              m_bgCommandList.Get(), m_compEngine
                                         ? m_compEngine->GetScreenTransform()
                                         : D2D1::Matrix3x2F::Identity());
          g_settingsOverlay.Render(dc, (float)m_width, (float)m_height);
        }
        if (g_helpOverlay.IsVisible()) {
          g_helpOverlay.SetGeekGlassData(m_bgCommandList.Get(),
                                         m_compEngine
                                             ? m_compEngine->GetScreenTransform()
                                             : D2D1::Matrix3x2F::Identity());
          g_helpOverlay.Render(dc, (float)m_width, (float)m_height);
        }
        
        // [Topmost Guarantee] Window Controls drawn last on welcome screen
        DrawWindowControls(dc, hwnd);
        DrawWin10WindowBorder(dc, hwnd);
      }
      return;
    }

    bool isFullGridGallery = g_gallery.IsVisible() && g_gallery.GetMode() == GalleryMode::FullGrid;
    bool isAnyOverlayActive = g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || isFullGridGallery;


    // Compare Selected Pane Indicator
    DrawComparePaneIndicator(dc, hwnd);
    
    // Crop Overlay Layer (Drawn BEFORE Toolbar, ExportPanel, Window Controls so UI sits on top of mask)
    if (g_cropState.IsActive) {
        DrawCropOverlay(dc, hwnd);
    }

    // Toolbar (Hidden if full grid gallery, settings, or help is open; remains visible for filmstrip)
    if (g_toolbar.IsVisible() && !isAnyOverlayActive) {
        g_toolbar.SetGeekGlassData(m_bgCommandList.Get(), m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity());
        g_toolbar.Render(dc);
    }

    // ExportPanel (Save As Panel - Rendered on top of overlay mask and toolbar)
    if (QuickView::ExportPanel::GetInstance().IsVisible()) {
        EnsureTextFormats();
        QuickView::ExportPanel::GetInstance().Render(dc, (float)m_width, (float)m_height, m_panelFormat.Get(), m_dwriteFactory);
    }
    bool hudVisible = IsCompareModeActive() && g_runtime.ShowCompareInfo;

    // Info Panel or HUD - Hide when gallery (any mode) or settings/help is visible
    // However, keep the Info Panel visible if we are in Filmstrip mode.
    bool isFilmstripActive = g_gallery.IsVisible() && g_gallery.GetMode() == GalleryMode::Filmstrip;
    bool hideInfoPanel = g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || (g_gallery.IsVisible() && !isFilmstripActive);
    if ((g_runtime.ShowInfoPanel || hudVisible) && !hideInfoPanel) {
        // [v5.3] Lazy Metadata Trigger (Split Strategy)
        // If panel or HUD is visible, ensure we have full metadata (Async)
        // [v5.3] Debounce now handled by ImageEngine
        if (!g_currentMetadata.IsFullMetadataLoaded && g_pImageEngine) {
             g_pImageEngine->RequestFullMetadata();
        }

        if (g_runtime.ShowInfoPanel) {
            if (g_runtime.InfoPanelExpanded) {
                DrawInfoPanel(dc);
            } else {
                DrawCompactInfo(dc);
            }
        }
    }
    
    // Minimap / Navigator (disabled in Crop Mode and Overlays)
    if (!isAnyOverlayActive && !g_cropState.IsActive) {
        DrawNavigator(dc);
    } else {
        AppContext::GetInstance().Minimaps[0].ClearRects();
        AppContext::GetInstance().Minimaps[1].ClearRects();
    }

    // OCR / Live Text Interactive Overlay (above image & canvas, beneath modal Settings/Help overlays)
    if (QuickView::UI::OcrOverlay::Instance().IsVisible() &&
        !isAnyOverlayActive && !IsCompareModeActive() && !g_cropState.IsActive) {
        RenderOcrOverlayCold(dc, hwnd, (float)m_width, (float)m_height, m_uiScale);
    }

    // Settings Overlay
    if (g_settingsOverlay.IsVisible()) {
        g_settingsOverlay.SetGeekGlassData(m_bgCommandList.Get(), m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity());
        g_settingsOverlay.Render(dc, (float)m_width, (float)m_height);
    }
    
    if (QuickView::PrintPreviewUI::GetInstance().IsVisible()) {
        QuickView::PrintPreviewUI::GetInstance().Render(dc, (float)m_width, (float)m_height);
    }
    
    // Help Overlay (Top of Static Layer)
    if (g_helpOverlay.IsVisible()) {
        g_helpOverlay.SetGeekGlassData(m_bgCommandList.Get(), m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity());
        g_helpOverlay.Render(dc, (float)m_width, (float)m_height);
    }

    // AI Actions HUD Overlay
    if (QuickView::UI::AiActionOverlay::Instance().IsVisible()) {
        QuickView::UI::AiActionOverlay::Instance().SetGeekGlassData(m_bgCommandList.Get(), m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity());
        QuickView::UI::AiActionOverlay::Instance().Render(dc, (float)m_width, (float)m_height);
    }
    
    // [Topmost Guarantee] Window Controls strictly drawn at the very end of Static Layer
    DrawWindowControls(dc, hwnd);
    DrawWin10WindowBorder(dc, hwnd);
}

// ============================================================================
// Dynamic Layer: Debug HUD, OSD, Tooltip, Dialog
// ============================================================================

extern int GetEffectiveExifOrientation(int orientation, const EditState& state);

// [Loupe] Press-and-hold magnifier. Maps the cursor to an image pixel via the
// inverse of the on-screen draw transform, then renders a crisp (nearest-
// neighbour) magnified patch of the source bitmap in a box at the cursor. In
// Compare mode the same image location is magnified on both panes at once.
void UIRenderer::DrawLoupe(ID2D1DeviceContext* dc, HWND hwnd) {
    AppContext& app = AppContext::GetInstance();
    if (!app.Loupe.active || !g_config.LoupeEnabled || app.Loupe.isViewportMode) return;

    RECT rcClient; GetClientRect(hwnd, &rcClient);
    const float winW = (float)(rcClient.right - rcClient.left);
    const float winH = (float)(rcClient.bottom - rcClient.top);
    if (winW < 2.0f || winH < 2.0f) return;

    const float cursorX = (float)app.Loupe.cursorClient.x;
    const float cursorY = (float)app.Loupe.cursorClient.y;

    const float uiScale = (m_uiScale > 0.0f) ? m_uiScale : 1.0f;
    const float loupeRatio = std::clamp(g_config.LoupeSizeRatio, 0.1f, 0.5f);
    const float loupeZoom = std::clamp(g_config.LoupeZoom, 1.0f, 8.0f);

    // Oriented (display) size: EXIF 5-8 swap width/height.
    auto orientedSize = [](const D2D1_SIZE_F& raw, int exif) -> D2D1_SIZE_F {
        if (exif >= 5 && exif <= 8) return D2D1::SizeF(raw.height, raw.width);
        return raw;
    };
    // Forward transform (native bitmap pixels -> screen), mirroring
    // DrawResourceIntoViewport() so our inverse matches what is actually drawn.
    auto buildForward = [](const D2D1_SIZE_F& raw, int exif, float scale,
                           float centerX, float centerY) -> D2D1::Matrix3x2F {
        D2D1::Matrix3x2F m = D2D1::Matrix3x2F::Translation(-raw.width * 0.5f, -raw.height * 0.5f);
        switch (exif) {
            case 2: m = m * D2D1::Matrix3x2F::Scale(-1.0f, 1.0f); break;
            case 3: m = m * D2D1::Matrix3x2F::Rotation(180.0f); break;
            case 4: m = m * D2D1::Matrix3x2F::Scale(1.0f, -1.0f); break;
            case 5: m = m * D2D1::Matrix3x2F::Scale(-1.0f, 1.0f) * D2D1::Matrix3x2F::Rotation(270.0f); break;
            case 6: m = m * D2D1::Matrix3x2F::Rotation(90.0f); break;
            case 7: m = m * D2D1::Matrix3x2F::Scale(-1.0f, 1.0f) * D2D1::Matrix3x2F::Rotation(90.0f); break;
            case 8: m = m * D2D1::Matrix3x2F::Rotation(270.0f); break;
            default: break;
        }
        m = m * D2D1::Matrix3x2F::Scale(scale, scale);
        m = m * D2D1::Matrix3x2F::Translation(centerX, centerY);
        return m;
    };

    struct LoupeTarget { PaneSlot slot; D2D1_RECT_F viewport; };
    std::array<LoupeTarget, 2> targets{};
    int targetCount = 0;
    const bool compare = (app.Compare.mode != ViewMode::Single) && app.CompareCtrl;
    if (compare) {
        targets[targetCount++] = { PaneSlot::Left,    app.CompareCtrl->GetViewport(hwnd, ComparePane::Left) };
        targets[targetCount++] = { PaneSlot::Primary, app.CompareCtrl->GetViewport(hwnd, ComparePane::Right) };
    } else {
        targets[targetCount++] = { PaneSlot::Primary, D2D1::RectF(0.0f, 0.0f, winW, winH) };
    }

    // On-screen forward transform for a target at its true zoom (for inverse-mapping).
    auto computeForward = [&](const LoupeTarget& t, D2D1::Matrix3x2F& outM, D2D1_SIZE_F& outRaw) -> bool {
        PaneContext& pane = GetPaneContext(t.slot);
        if (!pane.resource.bitmap) return false;

        // Resolve original image dimension (use Metadata if available for large images/Titan)
        const uint32_t maxStandardAxis = m_compEngine
            ? m_compEngine->GetMaxStandardSurfaceSize()
            : QuickView::kDefaultStandardAxisLimit;
        bool isTitan = (!compare && m_compEngine && m_compEngine->IsActiveLayerTitan()) ||
                       (pane.metadata.Width > 0 && pane.metadata.Height > 0 &&
                        QuickView::ShouldTriggerTitanByDimensions(
                            pane.metadata.Width, pane.metadata.Height, maxStandardAxis));
        if (isTitan && pane.metadata.Width > 0 && pane.metadata.Height > 0) {
            outRaw = D2D1::SizeF((float)pane.metadata.Width, (float)pane.metadata.Height);
        } else {
            outRaw = pane.resource.GetSize();
        }
        if (outRaw.width <= 0.0f || outRaw.height <= 0.0f) return false;

        // [Loupe Fix] In Single View mode, use CompositionEngine's exact screen transform.
        // This ensures 100% alignment with DComp rendering (animations, downscaling, gallery pin offsets).
        if (!compare && m_compEngine && m_compEngine->IsInitialized()) {
            D2D1_MATRIX_3X2_F st = m_compEngine->GetScreenTransform();
            UINT w = 0, h = 0;
            m_compEngine->GetLayerSpecs(m_compEngine->GetActiveLayerIndex(), &w, &h);
            if (w > 0 && h > 0) {
                const D2D1_SIZE_F rawT = pane.resource.GetSize();
                if (!pane.resource.isSvg && !isTitan && rawT.width > 0.0f && rawT.height > 0.0f &&
                    ((float)w != rawT.width || (float)h != rawT.height))
                {
                    float imgW = rawT.width;
                    float imgH = rawT.height;
                    float drawScale = std::min((float)w / imgW, (float)h / imgH);

                    D2D1::Matrix3x2F fitM = D2D1::Matrix3x2F::Translation(-imgW / 2.0f, -imgH / 2.0f) *
                                           D2D1::Matrix3x2F::Scale(drawScale, drawScale) *
                                           D2D1::Matrix3x2F::Translation((float)w / 2.0f, (float)h / 2.0f);

                    st = fitM * st;
                    outRaw = rawT;
                } else {
                    outRaw = D2D1::SizeF((float)w, (float)h);
                }
                outM = D2D1::Matrix3x2F(st._11, st._12, st._21, st._22, st._31, st._32);
                return true;
            }
        }

        const int baseExif = pane.view.ExifOrientation;
        const int effExif = GetEffectiveExifOrientation(baseExif, pane.editState);
        const D2D1_SIZE_F osz = orientedSize(outRaw, effExif);
        const float vpW = t.viewport.right - t.viewport.left;
        const float vpH = t.viewport.bottom - t.viewport.top;
        if (vpW < 1.0f || vpH < 1.0f) return false;
        float fitScale = std::min(vpW / osz.width, vpH / osz.height);
        const bool isVector = (pane.resource.isSvg || pane.resource.isWebView);
        if (ShouldGuardSmallImageUpscale(osz.width, osz.height, isVector, m_uiScale) && fitScale > 1.0f) fitScale = 1.0f;
        const float totalScale = fitScale * (std::max)(0.02f, pane.view.Zoom);
        const float centerX = (t.viewport.left + t.viewport.right) * 0.5f + pane.view.PanX;
        const float centerY = (t.viewport.top + t.viewport.bottom) * 0.5f + pane.view.PanY;
        outM = buildForward(outRaw, effExif, totalScale, centerX, centerY);
        return true;
    };

    // Which pane is the cursor over? Map it to a normalized image location there.
    int hoveredIdx = 0;
    for (int i = 0; i < targetCount; ++i) {
        const D2D1_RECT_F& vp = targets[i].viewport;
        if (cursorX >= vp.left && cursorX < vp.right && cursorY >= vp.top && cursorY < vp.bottom) {
            hoveredIdx = i; break;
        }
    }
    D2D1::Matrix3x2F hovM; D2D1_SIZE_F hovRaw;
    if (!computeForward(targets[hoveredIdx], hovM, hovRaw)) return;
    if (!hovM.Invert()) return; // hovM becomes screen->image
    const D2D1_POINT_2F imgPt = hovM.TransformPoint(D2D1::Point2F(cursorX, cursorY));
    const float fracX = imgPt.x / hovRaw.width;
    const float fracY = imgPt.y / hovRaw.height;

    // Reusable brushes (crisp white border, dark backing, high contrast border shadow).
    ComPtr<ID2D1SolidColorBrush> borderBrush, backBrush, borderShadowBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.9f), &borderBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.85f), &backBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.5f), &borderShadowBrush);

    D2D1_MATRIX_3X2_F identity; dc->GetTransform(&identity);

    for (int i = 0; i < targetCount; ++i) {
        PaneContext& pane = GetPaneContext(targets[i].slot);
        if (!pane.resource.bitmap) continue;
        const D2D1_SIZE_F rawT = pane.resource.GetSize();
        if (rawT.width <= 0.0f || rawT.height <= 0.0f) continue;
        const D2D1_RECT_F& vp = targets[i].viewport;
        const float vpW = vp.right - vp.left;
        const float vpH = vp.bottom - vp.top;
        if (vpW < 1.0f || vpH < 1.0f) continue;

        // Resolution-adaptive box size: a fraction of this viewport's short side.
        const float shortSide = std::min(vpW, vpH);
        const float boxSize = std::clamp(shortSide * loupeRatio, 80.0f, shortSide * 0.9f);

        // Same scene location in this pane's native pixels.
        const D2D1_POINT_2F tImgPt = D2D1::Point2F(fracX * rawT.width, fracY * rawT.height);

        // Where that pixel currently appears on screen in this pane -> box center.
        D2D1::Matrix3x2F fwdT; D2D1_SIZE_F rawTmp;
        if (!computeForward(targets[i], fwdT, rawTmp)) continue;
        const D2D1_POINT_2F targetSurfacePt = D2D1::Point2F(fracX * rawTmp.width, fracY * rawTmp.height);
        const D2D1_POINT_2F screenPt = fwdT.TransformPoint(targetSurfacePt);

        const float half = boxSize * 0.5f;
        float cx = screenPt.x, cy = screenPt.y;
        cx = (vpW <= boxSize) ? (vp.left + vp.right) * 0.5f : std::clamp(cx, vp.left + half, vp.right - half);
        cy = (vpH <= boxSize) ? (vp.top + vp.bottom) * 0.5f : std::clamp(cy, vp.top + half, vp.bottom - half);
        const D2D1_RECT_F box = D2D1::RectF(cx - half, cy - half, cx + half, cy + half);

        // Loupe transform: native bitmap -> magnified, centered so tImgPt lands at box center.
        const int baseExif = pane.view.ExifOrientation;
        const int effExif = GetEffectiveExifOrientation(baseExif, pane.editState);
        D2D1::Matrix3x2F L0 = buildForward(rawT, effExif, loupeZoom, cx, cy);
        const D2D1_POINT_2F p = L0.TransformPoint(tImgPt);
        D2D1::Matrix3x2F L = L0 * D2D1::Matrix3x2F::Translation(cx - p.x, cy - p.y);

        // Create Rounded Rectangle Geometry (covers both rounded square and circle)
        ComPtr<ID2D1RoundedRectangleGeometry> geometry;
        D2D1_ROUNDED_RECT roundedBox = {};
        roundedBox.rect = box;
        if (g_config.LoupeShape == 1) {
            // Circle
            roundedBox.radiusX = half;
            roundedBox.radiusY = half;
        } else {
            // Rounded Square (standard window corner radius: 8.0f scaled, clamped)
            roundedBox.radiusX = std::min(8.0f * uiScale, half);
            roundedBox.radiusY = roundedBox.radiusX;
        }

        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        HRESULT hr = factory->CreateRoundedRectangleGeometry(&roundedBox, &geometry);

        ComPtr<ID2D1Layer> clipLayer;
        HRESULT hrLayer = dc->CreateLayer(&clipLayer);

        if (SUCCEEDED(hr) && SUCCEEDED(hrLayer)) {
            D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters();
            params.contentBounds = box;
            params.geometricMask = geometry.Get();
            params.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
            dc->PushLayer(params, clipLayer.Get());

            // Dark backing (covers regions outside the image near edges).
            dc->FillRectangle(box, backBrush.Get());

            // Magnified patch, clipped to the box, drawn with the loupe transform.
            dc->SetTransform(L * identity);
            dc->DrawBitmap(pane.resource.bitmap.Get(),
                           D2D1::RectF(0.0f, 0.0f, rawT.width, rawT.height),
                           1.0f,
                           D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            dc->SetTransform(identity);

            dc->PopLayer();
        } else {
            // Fallback (Axis aligned rectangular clip)
            dc->FillRectangle(box, backBrush.Get());
            dc->PushAxisAlignedClip(box, D2D1_ANTIALIAS_MODE_ALIASED);
            dc->SetTransform(L * identity);
            dc->DrawBitmap(pane.resource.bitmap.Get(),
                           D2D1::RectF(0.0f, 0.0f, rawT.width, rawT.height),
                           1.0f,
                           D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            dc->SetTransform(identity);
            dc->PopAxisAlignedClip();
        }

        // Border
        if (g_config.LoupeShape == 1) {
            D2D1_ELLIPSE ell = D2D1::Ellipse(D2D1::Point2F(cx, cy), half, half);
            dc->DrawEllipse(ell, borderShadowBrush.Get(), 3.0f * uiScale);
            dc->DrawEllipse(ell, borderBrush.Get(), 1.5f * uiScale);
        } else {
            dc->DrawRoundedRectangle(roundedBox, borderShadowBrush.Get(), 3.0f * uiScale);
            dc->DrawRoundedRectangle(roundedBox, borderBrush.Get(), 1.5f * uiScale);
        }
    }
}

void UIRenderer::DrawAutoPanAnchor(ID2D1DeviceContext* dc, [[maybe_unused]] HWND hwnd) {
    const auto& autoPan = AppContext::GetInstance().AutoPan;
    if (!autoPan.active || !dc) return;

    const float s = (m_uiScale > 0.0f) ? m_uiScale : 1.0f;
    const float ax = static_cast<float>(autoPan.anchorClient.x);
    const float ay = static_cast<float>(autoPan.anchorClient.y);
    const float cx = static_cast<float>(autoPan.cursorClient.x);
    const float cy = static_cast<float>(autoPan.cursorClient.y);
    const float dx = cx - ax;
    const float dy = cy - ay;
    const float dz = (std::max)(autoPan.deadzonePx, 4.0f * s);
    const float radius = (std::max)(dz + 3.0f * s, 15.0f * s);

    ComPtr<ID2D1SolidColorBrush> bgBrush, ringBrush, dimArrowBrush, tetherBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.62f), &bgBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.88f), &ringBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f), &dimArrowBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f), &tetherBrush);
    if (!bgBrush || !ringBrush || !dimArrowBrush || !tetherBrush) return;

    // Subtle vector tether from anchor perimeter to cursor when outside the disc
    const float dist = std::sqrt(dx * dx + dy * dy);
    if (dist > radius + 2.0f * s) {
        const float ux = dx / dist;
        const float uy = dy / dist;
        dc->DrawLine(
            D2D1::Point2F(ax + ux * radius, ay + uy * radius),
            D2D1::Point2F(cx, cy),
            tetherBrush.Get(),
            1.25f * s);
    }

    // Translucent circular anchor + crisp white ring + center dot
    const D2D1_ELLIPSE disc = D2D1::Ellipse(D2D1::Point2F(ax, ay), radius, radius);
    dc->FillEllipse(disc, bgBrush.Get());
    dc->DrawEllipse(disc, ringBrush.Get(), 1.5f * s);

    const bool activeAny = (std::fabs(dx) > dz) || (std::fabs(dy) > dz);
    ID2D1Brush* centerBrush = (activeAny && m_accentBrush) ? static_cast<ID2D1Brush*>(m_accentBrush.Get())
                                                           : static_cast<ID2D1Brush*>(ringBrush.Get());
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ax, ay), 2.3f * s, 2.3f * s), centerBrush);

    // 4 directional chevrons inside the anchor disc (highlights active axis direction)
    const float arrowOffset = radius * 0.56f;
    const float tip = 2.8f * s;
    const float stroke = 1.6f * s;
    ID2D1Brush* activeBrush = m_accentBrush ? static_cast<ID2D1Brush*>(m_accentBrush.Get())
                                            : static_cast<ID2D1Brush*>(ringBrush.Get());

    auto drawChevron = [&](float px, float py, float vx, float vy, bool active) {
        ID2D1Brush* b = active ? activeBrush : static_cast<ID2D1Brush*>(dimArrowBrush.Get());
        // Perpendicular vector (-vy, vx)
        const float p0x = px - vx * tip - vy * tip;
        const float p0y = py - vy * tip + vx * tip;
        const float p1x = px + vx * tip * 0.6f;
        const float p1y = py + vy * tip * 0.6f;
        const float p2x = px - vx * tip + vy * tip;
        const float p2y = py - vy * tip - vx * tip;
        dc->DrawLine(D2D1::Point2F(p0x, p0y), D2D1::Point2F(p1x, p1y), b, stroke);
        dc->DrawLine(D2D1::Point2F(p1x, p1y), D2D1::Point2F(p2x, p2y), b, stroke);
    };

    drawChevron(ax, ay - arrowOffset,  0.0f, -1.0f, dy < -dz); // Up
    drawChevron(ax, ay + arrowOffset,  0.0f,  1.0f, dy >  dz); // Down
    drawChevron(ax - arrowOffset, ay, -1.0f,  0.0f, dx < -dz); // Left
    drawChevron(ax + arrowOffset, ay,  1.0f,  0.0f, dx >  dz); // Right
}

void UIRenderer::DrawGestureWheel(ID2D1DeviceContext* dc, HWND hwnd) {
    const auto& gw = AppContext::GetInstance().GestureWheel;
    if (!gw.active || !dc) return;

    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96u;
    const float dpiScale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
    const float s = (m_uiScale > 0.5f) ? m_uiScale : dpiScale;

    QuickView::UI::GestureWheelDrawParams params{};
    params.center = gw.centerClient;
    params.innerRadiusPx = gw.innerRadiusPx;
    params.outerRadiusPx = gw.outerRadiusPx;
    params.triggerRadiusPx = gw.triggerRadiusPx;
    params.sectorCount = gw.sectorCount;
    params.activeSector = gw.activeSector;
    params.slotActions = std::span<const MouseActionTarget>(
        gw.slotActions.data(),
        static_cast<size_t>((gw.sectorCount == 8) ? 8 : 4));
    params.uiScale = s;
    params.editorMode = false;
    params.crossingMode = gw.crossingMode;
    params.cursorOffset = gw.cursorOffset;
    params.viewportHeight = static_cast<float>(m_height);
    params.glassEngine = &GetGlassEngine("quick_wheel");
    params.pillGlassEngine = &GetGlassEngine("quick_wheel_pill");
    params.bgCommandList = m_bgCommandList.Get();
    params.bgTransform = m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity();

    QuickView::UI::DrawRadialGestureWheel(
        dc,
        m_dwriteFactory,
        m_gestureWheelCache,
        QuickView::UI::Theme::GetThemePalette(),
        params);
}

void UIRenderer::RenderDynamicLayer(ID2D1DeviceContext* dc, HWND hwnd) {
    // Create brushes
    const auto& themePal = QuickView::UI::Theme::GetThemePalette();
    ComPtr<ID2D1SolidColorBrush> whiteBrush, blackBrush, accentBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &whiteBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.6f), &blackBrush);
    dc->CreateSolidColorBrush(themePal.accentFill, &accentBrush);
    
    m_whiteBrush = whiteBrush;
    m_blackBrush = blackBrush;
    m_accentBrush = accentBrush;

    // Edge Overflow Vignette Glow (FPS hit-indicator style, pan/zoom triggered)
    DrawBorderIndicators(dc, hwnd);

    // OSD
    DrawOSD(dc, hwnd);

    // [Loupe] press-and-hold magnifier (drawn above OSD, below dialogs)
    DrawLoupe(dc, hwnd);

    // [Auto Pan] crisp vector anchor disc & directional indicator
    DrawAutoPanAnchor(dc, hwnd);

    // [Gesture Wheel] radial 4/8-direction gesture overlay
    DrawGestureWheel(dc, hwnd);

    // [Edge Focus] Tile decode status line
    DrawDecodingStatus(dc, hwnd);

    // Compare Info HUD
    DrawCompareInfoHUD(dc);
    
    // Debug HUD
    if (m_showDebugHUD) DrawDebugHUD(dc);
    
    // [v10.5] Animation overlays (scrubber is now in Toolbar)
    if (m_animState.IsAnimated) {
        
        // [v10.5] Dirty Rect Overlay - Red pulsing border for sub-rect updates
        if (m_animState.ShowDirtyRect && m_animState.HasDirtyRect) {
            float s2 = m_uiScale;
            
            // Transform image-space dirty rect to screen-space
            float fScale = m_animState.FitScale;
            float fOfsX = m_animState.FitOffsetX; (void)fOfsX;
            float fOfsY = m_animState.FitOffsetY; (void)fOfsY;
            
            // Apply DComp zoom/pan
            float zoom = m_viewState.Zoom;
            float panX = m_viewState.PanX;
            float panY = m_viewState.PanY;

            // Correct projection: Match DComp Transform Chain (Scale -> Translate to Center -> Pan)
            float targetScaleX = fScale * zoom;
            float targetScaleY = fScale * zoom;

            float cx = m_animState.WindowWidth / 2.0f;
            float cy = m_animState.WindowHeight / 2.0f;

            float sx = (m_animState.DirtyRcLeft - m_animState.ImageWidth / 2.0f) * targetScaleX + cx + panX;
            float sy = (m_animState.DirtyRcTop - m_animState.ImageHeight / 2.0f) * targetScaleY + cy + panY;
            float ex = (m_animState.DirtyRcRight - m_animState.ImageWidth / 2.0f) * targetScaleX + cx + panX;
            float ey = (m_animState.DirtyRcBottom - m_animState.ImageHeight / 2.0f) * targetScaleY + cy + panY;            
            // [Fix] Slight inset (2px) to ensure visibility at window edges or when zoomed out
            float inset = 2.0f * s2;
            D2D1_RECT_F dirtyRect = D2D1::RectF(sx + inset, sy + inset, ex - inset, ey - inset);
            
            // Pulsing alpha (breathing effect)
            float t = (float)(GetTickCount() % 1200) / 1200.0f;
            float alpha = 0.5f + 0.4f * sinf(t * 6.2831853f);
            
            ComPtr<ID2D1SolidColorBrush> dirtyBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.15f, 0.1f, alpha), &dirtyBrush);
            dc->DrawRectangle(dirtyRect, dirtyBrush.Get(), 2.0f * s2);
            
            // Corner markers (thick 6px corners for emphasis)
            float cornerLen = 8.0f * s2;
            ComPtr<ID2D1SolidColorBrush> cornerBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.3f, 0.2f, alpha * 1.2f), &cornerBrush);
            float cw = 3.0f * s2;
            // Top-left
            dc->DrawLine(D2D1::Point2F(sx, sy), D2D1::Point2F(sx + cornerLen, sy), cornerBrush.Get(), cw);
            dc->DrawLine(D2D1::Point2F(sx, sy), D2D1::Point2F(sx, sy + cornerLen), cornerBrush.Get(), cw);
            // Top-right
            dc->DrawLine(D2D1::Point2F(ex, sy), D2D1::Point2F(ex - cornerLen, sy), cornerBrush.Get(), cw);
            dc->DrawLine(D2D1::Point2F(ex, sy), D2D1::Point2F(ex, sy + cornerLen), cornerBrush.Get(), cw);
            // Bottom-left
            dc->DrawLine(D2D1::Point2F(sx, ey), D2D1::Point2F(sx + cornerLen, ey), cornerBrush.Get(), cw);
            dc->DrawLine(D2D1::Point2F(sx, ey), D2D1::Point2F(sx, sy - cornerLen), cornerBrush.Get(), cw);
            // Bottom-right
            dc->DrawLine(D2D1::Point2F(ex, ey), D2D1::Point2F(ex - cornerLen, ey), cornerBrush.Get(), cw);
            dc->DrawLine(D2D1::Point2F(ex, ey), D2D1::Point2F(ex, ey - cornerLen), cornerBrush.Get(), cw);
        }
    }
    
    // Nav Indicators
    DrawNavIndicators(dc);
    
    // Grid Tooltip
    DrawGridTooltip(dc);
    
    // Modal Dialog (Topmost)
    if (AppContext::GetInstance().DialogCtrl->IsActive()) {
        AppContext::GetInstance().DialogCtrl->Render(dc, m_dwriteFactory);
    }

    // Draw Top Gallery Hotspot: Vector Icon + Material Ripple (Disabled in Crop Mode)
    if (!g_imagePath.empty() && !g_gallery.IsVisible() && !g_settingsOverlay.IsVisible() && !g_helpOverlay.IsVisible() && !g_cropState.IsActive && (g_config.GalleryTriggerMode == 1 || g_config.GalleryTriggerMode == 2) && m_width >= 300.0f * m_uiScale && m_height >= 200.0f * m_uiScale) {
        float cx = m_width / 2.0f;
        float neckH = 40.0f * m_uiScale;
        float neckW = 200.0f * m_uiScale;
        
        bool isInNeck = (m_lastMousePos.y >= 0 && m_lastMousePos.y < neckH &&
                         m_lastMousePos.x >= cx - neckW && m_lastMousePos.x <= cx + neckW);
        
        if (isInNeck) {
            float iconSize = 18.0f * m_uiScale;
            float iconY = 8.0f * m_uiScale;
            D2D1_RECT_F iconRect = D2D1::RectF(cx - iconSize / 2.0f, iconY, cx + iconSize / 2.0f, iconY + iconSize);
            
            // Check if mouse is directly over the icon (hover button)
            bool iconHovered = (m_lastMousePos.x >= iconRect.left - 4.0f && m_lastMousePos.x <= iconRect.right + 4.0f &&
                                m_lastMousePos.y >= iconRect.top - 4.0f && m_lastMousePos.y <= iconRect.bottom + 4.0f);
            
            D2D1_COLOR_F oldAccentColor = m_accentBrush->GetColor();
            float oldAccentOpacity = m_accentBrush->GetOpacity();
            float oldWhiteOpacity = m_whiteBrush->GetOpacity();
            
            // Ripple effect (Mode 1: hover trigger with expanding ring) - always draws if progress > 0
            if (g_config.GalleryTriggerMode == 1) {
                float progress = g_gallery.GetHoverProgress();
                if (progress > 0.0f) {
                    float maxRadius = iconSize * 2.2f;
                    float rippleRadius = maxRadius * progress;
                    float ringAlpha = (1.0f - progress) * 0.6f;
                    
                    D2D1_ELLIPSE ring = D2D1::Ellipse(D2D1::Point2F(cx, iconY + iconSize / 2.0f), rippleRadius, rippleRadius);
                    m_accentBrush->SetColor(QuickView::UI::Theme::GetThemePalette().accentText);
                    m_accentBrush->SetOpacity(ringAlpha);
                    dc->DrawEllipse(ring, m_accentBrush.Get(), 1.5f * m_uiScale);
                    
                    m_accentBrush->SetOpacity(ringAlpha * 0.25f);
                    dc->FillEllipse(ring, m_accentBrush.Get());
                }
            }
            
            // Icon color: semi-transparent white normally, theme accentText opaque when hovered
            ID2D1SolidColorBrush* pIconBrush = nullptr;
            if (iconHovered) {
                m_accentBrush->SetColor(QuickView::UI::Theme::GetThemePalette().accentText);
                m_accentBrush->SetOpacity(1.0f);
                pIconBrush = m_accentBrush.Get();
            } else {
                m_whiteBrush->SetOpacity(0.55f);
                pIconBrush = m_whiteBrush.Get();
            }
            if (pIconBrush) {
                // Draw drop shadow for readability on light backgrounds
                float shadowOffset = 1.0f * m_uiScale;
                D2D1_RECT_F shadowRect = D2D1::RectF(iconRect.left + shadowOffset, iconRect.top + shadowOffset, iconRect.right + shadowOffset, iconRect.bottom + shadowOffset);
                float oldBlackOpacity = m_blackBrush->GetOpacity();
                m_blackBrush->SetOpacity(0.45f);
                QuickView::UI::GeekIconRenderer::DrawVectorIcon(dc, GeekIcons::GalleryVector, shadowRect, m_blackBrush.Get());
                m_blackBrush->SetOpacity(oldBlackOpacity);

                // Draw main icon
                QuickView::UI::GeekIconRenderer::DrawVectorIcon(dc, GeekIcons::GalleryVector, iconRect, pIconBrush);
            }
            
            m_accentBrush->SetColor(oldAccentColor);
            m_accentBrush->SetOpacity(oldAccentOpacity);
            m_whiteBrush->SetOpacity(oldWhiteOpacity);
        }
    }
}

// ============================================================================
// Gallery Layer: Gallery Overlay
// ============================================================================

void UIRenderer::RenderGalleryLayer(ID2D1DeviceContext* dc) {
    if (g_gallery.IsVisible() && !g_settingsOverlay.IsVisible() && !g_helpOverlay.IsVisible()) {
        D2D1_SIZE_F rtSize = D2D1::SizeF((float)m_width, (float)m_height);
        g_gallery.Render(dc, rtSize, m_bgCommandList.Get(), m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity());
    }
}

// ============================================================================
// Drawing Functions
// ============================================================================

void UIRenderer::DrawOSD(ID2D1DeviceContext* dc, HWND hwnd) {
    if (m_osdOpacity <= 0.01f) return;
    const float s = m_uiScale;
    // Background brushes
    ComPtr<ID2D1SolidColorBrush> bgBrush, textBrush;
    // Directly map GlassOsdOpacity (0-100%) to OSD background alpha in traditional mode.
    float osdAlpha = (g_config.GlassOsdOpacity / 100.0f) * m_osdOpacity;
    D2D1_COLOR_F bgColor = IsLightThemeActive() ? D2D1::ColorF(0.95f, 0.95f, 0.97f, osdAlpha) : D2D1::ColorF(0.08f, 0.08f, 0.10f, osdAlpha);
    dc->CreateSolidColorBrush(bgColor, &bgBrush);
    
    // [Fix] Theme-aware OSD Text: Automatically flip White text to Dark Grey in Light Mode
    D2D1_COLOR_F finalOsdColor = m_osdColor;
    if (IsLightThemeActive()) {
        float luminance = m_osdColor.r * 0.299f + m_osdColor.g * 0.587f + m_osdColor.b * 0.114f;
        if (luminance > 0.6f) { // If original is light (like the default White)
            finalOsdColor = D2D1::ColorF(0.12f, 0.12f, 0.12f, 1.0f);
        }
    }
    
    D2D1_COLOR_F textColor = finalOsdColor;
    textColor.a *= m_osdOpacity;
    dc->CreateSolidColorBrush(textColor, &textBrush);

    if (m_isCompareOSD) {
        // --- DUAL OSD FOR COMPARE MODE ---
        int pane = 0; float splitRatio = 0.5f; bool isWipe = false;
        GetCompareIndicatorState(pane, splitRatio, isWipe);
        float splitX = m_width * splitRatio;

        auto drawSingleOSD = [&](const std::wstring& text, float centerX, float centerY, int index) {
            if (text.empty()) return;
            ComPtr<IDWriteTextLayout> layout;
            m_dwriteFactory->CreateTextLayout(text.c_str(), (UINT32)text.length(), m_osdFormat.Get(), 1000.0f*s, 100.0f*s, &layout);
            if (!layout) return;

            if (text.find(L'\u2605') != std::wstring::npos) {
                ComPtr<ID2D1SolidColorBrush> starAccentBrush;
                const auto& tp = QuickView::UI::Theme::GetThemePalette();
                D2D1_COLOR_F accentClr = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, m_osdOpacity);
                dc->CreateSolidColorBrush(accentClr, &starAccentBrush);
                ApplyStarAccent(layout.Get(), text, starAccentBrush.Get());
            }

            DWRITE_TEXT_METRICS tm; layout->GetMetrics(&tm);
            float padV = 8.0f * s;
            float th = tm.height + padV * 2.0f;
            float pillRadius = th * 0.5f;
            float padH = std::max(20.0f * s, th * 0.55f);
            float tw = tm.width + padH * 2.0f;
            D2D1_RECT_F r = D2D1::RectF(centerX - tw/2, centerY - th/2, centerX + tw/2, centerY + th/2);
            
            bool glassDrawn = false;
            if (m_bgCommandList) {
                char buf[32];
                sprintf_s(buf, "OSD_%d", index);
                std::string key = buf;
                auto& geekGlass = GetGlassEngine(key);
                geekGlass.InitializeResources(dc);
                QuickView::UI::GeekGlass::GeekGlassConfig config;
                config.theme = IsLightThemeActive() ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
                config.panelBounds = r;
                config.cornerRadius = pillRadius;
                config.enableGeekGlass = g_config.EnableGeekGlass;
                config.tintProfile = g_config.GlassTintProfile;
                config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
                config.tintAlpha = g_config.GlassTintAlpha;
                config.specularOpacity = g_config.GlassSpecularOpacity;
                config.blurStandardDeviation = g_config.GlassBlurSigma * s;
                config.shadowOpacity = g_config.GlassShadowOpacity;
                config.opacity = g_config.GlassOsdOpacity / 100.0f;
                
                if (g_config.EnableGeekGlass) {
                    // Compensate shadow intensity to remain invariant to concentration balancing
                    // but maintain consistency with the OSD Density scaling used in other windows.
                    float density = g_config.GlassOsdOpacity / 100.0f;
                    config.shadowOpacity = g_config.GlassShadowOpacity * density;

                    config.pBackgroundCommandList = m_bgCommandList.Get();
                    config.backgroundTransform = m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity();
                    
                    // Draw blurred background first
                    geekGlass.DrawGeekGlassPanel(dc, config);

                    // Material Booster Layer (Theme-Aware and Full Range) - Draw on top of blurred background
                    ComPtr<ID2D1SolidColorBrush> boosterBrush;
                    bool isLight = (config.theme == QuickView::UI::GeekGlass::ThemeMode::Light);
                    D2D1_COLOR_F fillerBase = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
                    float baseAlpha = (g_config.GlassOsdOpacity / 100.0f);
                    D2D1_COLOR_F boosterColor = D2D1::ColorF(fillerBase.r, fillerBase.g, fillerBase.b, baseAlpha);
                    dc->CreateSolidColorBrush(boosterColor, &boosterBrush);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(r, pillRadius, pillRadius), boosterBrush.Get());
                    
                    // Draw reflections and borders last
                    geekGlass.DrawGeekGlassToppings(dc, config);
                    glassDrawn = true;
                }
            }

            if (!glassDrawn && bgBrush) {
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, pillRadius, pillRadius);
                dc->FillRoundedRectangle(rr, bgBrush.Get());
                DrawFallbackGlassBorder(dc, bgBrush.Get(), rr, s, m_osdOpacity);
            }
            dc->DrawTextLayout(D2D1::Point2F(r.left + padH, r.top + padV), layout.Get(), textBrush.Get());
        };

        float centerYVal = m_height - 100.0f * s;
        drawSingleOSD(m_osdTextLeft, splitX * 0.5f, centerYVal, 0);
        drawSingleOSD(m_osdTextRight, splitX + (m_width - splitX) * 0.5f, centerYVal, 1);
        return;
    }

    if (m_osdText.empty()) return;

    // Standard OSD Drawing
    float paddingV = 10.0f * s;
    
    ComPtr<IDWriteTextLayout> textLayout;
    if (m_osdFormat && m_dwriteFactory) {
        m_dwriteFactory->CreateTextLayout(
            m_osdText.c_str(), (UINT32)m_osdText.length(),
            m_osdFormat.Get(), 2000.0f * s, 120.0f * s, &textLayout
        );
    }
    if (textLayout && m_osdText.find(L'\u2605') != std::wstring::npos) {
        ComPtr<ID2D1SolidColorBrush> starAccentBrush;
        const auto& tp = QuickView::UI::Theme::GetThemePalette();
        D2D1_COLOR_F accentClr = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, m_osdOpacity);
        dc->CreateSolidColorBrush(accentClr, &starAccentBrush);
        ApplyStarAccent(textLayout.Get(), m_osdText, starAccentBrush.Get());
    }
    
    float toastW = 300.0f * s, toastH = 50.0f * s;
    float paddingH = 24.0f * s;
    if (textLayout) {
        DWRITE_TEXT_METRICS metrics;
        textLayout->GetMetrics(&metrics);
        toastH = metrics.height + paddingV * 2.0f;
        paddingH = std::max(24.0f * s, toastH * 0.55f);
        toastW = metrics.width + paddingH * 2.0f;
    }

    float pillRadius = toastH * 0.5f;

    // Calculate Window Width/Height for alignment
    RECT rc; GetClientRect(hwnd, &rc);
    float winW = (float)(rc.right - rc.left);

    float x = 0, y = 0;
    if (m_osdPos == OSDPosition::Bottom) {
        x = (winW - toastW) / 2.0f;
        y = (float)m_height - toastH - 80.0f * s;
    } else if (m_osdPos == OSDPosition::TopRight) {
        x = winW - toastW - 20.0f * s;
        y = 60.0f * s;
    } else {
        x = (winW - toastW) / 2.0f;
        y = 40.0f * s;
    }

    D2D1_RECT_F bgRect = D2D1::RectF(x, y, x + toastW, y + toastH);
    bool glassDrawnMain = false;
    
    if (m_bgCommandList) {
        auto& geekGlass = GetGlassEngine("OSD_0");
        geekGlass.InitializeResources(dc);
        QuickView::UI::GeekGlass::GeekGlassConfig config;
        config.theme = IsLightThemeActive() ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
        config.panelBounds = bgRect;
        config.cornerRadius = pillRadius;
        config.enableGeekGlass = g_config.EnableGeekGlass;
        config.tintProfile = g_config.GlassTintProfile;
        config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
        config.tintAlpha = g_config.GlassTintAlpha;
        config.specularOpacity = g_config.GlassSpecularOpacity;
        config.blurStandardDeviation = g_config.GlassBlurSigma * s;
        config.shadowOpacity = g_config.GlassShadowOpacity;
        config.opacity = g_config.GlassOsdOpacity / 100.0f;

        if (g_config.EnableGeekGlass) {
            // Compensate shadow intensity to remain invariant to concentration balancing
            // but maintain consistency with the OSD Density scaling used in other windows.
            float density = g_config.GlassOsdOpacity / 100.0f;
            config.shadowOpacity = g_config.GlassShadowOpacity * density;

            config.pBackgroundCommandList = m_bgCommandList.Get();
            config.backgroundTransform = m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity();
            
            // Draw blurred background first
            geekGlass.DrawGeekGlassPanel(dc, config);

            // Material Booster Layer (Theme-Aware and Full Range) - Draw on top of blurred background
            ComPtr<ID2D1SolidColorBrush> boosterBrush;
            bool isLight = (config.theme == QuickView::UI::GeekGlass::ThemeMode::Light);
            D2D1_COLOR_F fillerBase = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
            float baseAlpha = (g_config.GlassOsdOpacity / 100.0f);
            D2D1_COLOR_F boosterColor = D2D1::ColorF(fillerBase.r, fillerBase.g, fillerBase.b, baseAlpha);
            dc->CreateSolidColorBrush(boosterColor, &boosterBrush);
            dc->FillRoundedRectangle(D2D1::RoundedRect(bgRect, pillRadius, pillRadius), boosterBrush.Get());

            // Draw reflections and borders last
            geekGlass.DrawGeekGlassToppings(dc, config);
            glassDrawnMain = true;
        }
    }

    if (!glassDrawnMain && bgBrush) {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(bgRect, pillRadius, pillRadius);
        dc->FillRoundedRectangle(rr, bgBrush.Get());
        DrawFallbackGlassBorder(dc, bgBrush.Get(), rr, s, m_osdOpacity);
    }
    
    if (textLayout && textBrush) {
        dc->DrawTextLayout(D2D1::Point2F(x + paddingH, y + paddingV), textLayout.Get(), textBrush.Get());
    }

    // [Glow Progress Underline] Inset 2px luminous sleek progress bar at the bottom inner edge of OSD pill
    if (m_osdProgress >= 0.0f) {
        float p = std::clamp(m_osdProgress, 0.0f, 1.0f);
        float trackInsetH = std::max(16.0f * s, pillRadius * 0.75f);
        float trackLeft = x + trackInsetH;
        float trackRight = x + toastW - trackInsetH;
        float trackW = trackRight - trackLeft;
        float barH = 2.0f * s;
        float barY = y + toastH - barH - 3.5f * s;

        if (trackW > 0.0f) {
            // Track rail (Subtle dark background)
            D2D1_RECT_F railRect = D2D1::RectF(trackLeft, barY, trackRight, barY + barH);
            ComPtr<ID2D1SolidColorBrush> railBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.25f * m_osdOpacity), &railBrush);
            dc->FillRoundedRectangle(D2D1::RoundedRect(railRect, barH * 0.5f, barH * 0.5f), railBrush.Get());

            // Active progress fill with theme-accent luminous glow
            float fillRight = trackLeft + trackW * p;
            if (fillRight > trackLeft + 1.0f) {
                D2D1_RECT_F fillRect = D2D1::RectF(trackLeft, barY, fillRight, barY + barH);
                D2D1_RECT_F glowRect = D2D1::RectF(trackLeft, barY - 1.0f * s, fillRight, barY + barH + 1.0f * s);

                const auto& tp = QuickView::UI::Theme::GetThemePalette();
                ComPtr<ID2D1SolidColorBrush> workBrush;
                D2D1_COLOR_F glowColor = D2D1::ColorF(tp.accentGlow.r, tp.accentGlow.g, tp.accentGlow.b, 0.40f * m_osdOpacity);
                D2D1_COLOR_F barColor  = D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.95f * m_osdOpacity);

                dc->CreateSolidColorBrush(glowColor, &workBrush);
                if (workBrush) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(glowRect, (barH + 2.0f * s) * 0.5f, (barH + 2.0f * s) * 0.5f), workBrush.Get());
                    workBrush->SetColor(barColor);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(fillRect, barH * 0.5f, barH * 0.5f), workBrush.Get());
                }
            }
        }
    }
}


void UIRenderer::DrawDecodingStatus(ID2D1DeviceContext* dc, HWND hwnd) {
    const int totalTiles = (m_telemetry.tileCount > 0) ? m_telemetry.tileCount : 0;
    int readyTiles = m_telemetry.tilesReady;
    if (readyTiles < 0) readyTiles = 0;
    if (readyTiles > totalTiles) readyTiles = totalTiles;

    const bool hasViewportTiles = totalTiles > 0;
    const bool hasTileProgressGap = hasViewportTiles && (readyTiles < totalTiles);
    const bool tilePipelineActive = hasViewportTiles || (m_telemetry.activeTileJobs > 0);
    const bool baseLoading =
        !tilePipelineActive &&
        !m_telemetry.baseLayerReady &&
        (m_telemetry.heavyBusyWorkers > 0);
    // [Fix] g_isLoading is the authoritative "load in progress" flag from main thread.
    // It bypasses telemetry conditions which can be stale (e.g. Phase 1 skeleton sets
    // baseLayerReady=true before Phase 2 resets it, leaving no OnPaint trigger between).
    bool decodingActive = hasTileProgressGap || baseLoading || (g_isLoading && !tilePipelineActive) || 
                          g_isLeftPaneDecoding || m_telemetry.masterWarmupActive;
    
    // [Fix] Only show decode progress bar for Titan images as per user requirement.
    // However, if we are actively full-decoding on the main/background thread (g_isLeftPaneDecoding),
    // we MUST show the progress bar to provide visual feedback.
    if (!g_isNavigatingToTitan && !hasTileProgressGap && !baseLoading && !g_isLeftPaneDecoding) {
        decodingActive = false;
    }


    const DWORD now = GetTickCount();
    if (m_decodeWasActive && !decodingActive) {
        m_decodeFinishTime = now;
        m_decodeDisplayedProgress = 1.0f;
    }
    m_decodeWasActive = decodingActive;


    float alpha = 0.0f;
    float progress = 0.0f;
    bool scanningMode = false;
    bool finishingMode = false;

    if (decodingActive) {

        alpha = 0.90f;

        if (hasTileProgressGap && readyTiles > 0) {
            progress = std::clamp((float)readyTiles / (float)totalTiles, 0.0f, 1.0f);
            m_decodeDisplayedProgress = progress;
        } else {
            scanningMode = true;
            m_decodeDisplayedProgress = 0.0f;
        }
    } else if (m_decodeFinishTime != 0) {
        const DWORD elapsed = now - m_decodeFinishTime;
        if (elapsed >= 500) {
            m_decodeFinishTime = 0;
            m_decodeDisplayedProgress = 0.0f;
            m_decodeLastScanTickMs = 0;
            m_decodeNeedsAnimTimer = false;
            return;
        }
        finishingMode = true;

        alpha = 1.0f - ((float)elapsed / 500.0f);
        progress = 1.0f;
    } else {
        m_decodeDisplayedProgress = 0.0f;
        // Continue: one-shot forced test bar may still need to draw.
    }

    D2D1_SIZE_F rtSize = dc->GetSize();
    float drawW = (m_width > 0) ? (float)m_width : rtSize.width;
    float drawH = (m_height > 0) ? (float)m_height : rtSize.height;
    float padX = 0.0f;
    float topInset = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, padX, topInset);
    (void)padX;

    // Adaptive thickness for high-DPI / high-resolution displays.
    // Keep enough visual presence while preserving "edge focus" subtlety.
    float dpiScale = m_uiScale;
    if (dpiScale < 1.0f) dpiScale = 1.0f;
    float resBoost = 1.0f;
    if (drawW >= 3000.0f || drawH >= 1700.0f) resBoost = 1.18f;
    if (drawW >= 3800.0f || drawH >= 2100.0f) resBoost = 1.30f;
    float barThickness = 3.0f * dpiScale * resBoost;
    if (barThickness < 3.0f) barThickness = 3.0f;
    if (barThickness > 6.0f) barThickness = 6.0f;
    const float glowPad = barThickness * 0.45f;
    const float barY = topInset + 1.0f;
    D2D1_RECT_F fullBar = D2D1::RectF(0.0f, barY, drawW, barY + barThickness);
    D2D1_RECT_F fullBarShadow = D2D1::RectF(0.0f, barY + 1.0f, drawW, barY + barThickness + 2.0f);

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    ComPtr<ID2D1SolidColorBrush> workBrush;
    D2D1_COLOR_F trackColor = D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.25f * alpha);
    if (alpha > 0.0f) {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.10f, 0.16f, 0.90f * alpha), &workBrush);
        if (!workBrush) return;
        dc->FillRectangle(fullBarShadow, workBrush.Get());

        workBrush->SetColor(trackColor);
        dc->FillRectangle(fullBar, workBrush.Get());

        workBrush->SetColor(D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, 0.40f * alpha));
        dc->FillRectangle(D2D1::RectF(0.0f, barY, drawW, barY + 1.0f), workBrush.Get());
    }

    if (alpha > 0.0f && scanningMode && workBrush) {
        // Electric-arc flow: wall-clock progression independent of paint cadence.
        const uint64_t nowMs = ::GetTickCount64();
        if (m_decodeLastScanTickMs == 0 || nowMs <= m_decodeLastScanTickMs) {
            m_decodeLastScanTickMs = nowMs;
        } else {
            const uint64_t dtMs = (std::min<uint64_t>)(nowMs - m_decodeLastScanTickMs, 100ull);
            m_decodeLastScanTickMs = nowMs;
            m_decodeScanPhase += static_cast<float>(dtMs) * 0.00055f;
            if (m_decodeScanPhase >= 1.0f) m_decodeScanPhase -= std::floor(m_decodeScanPhase);
        }

        float packetW = drawW * 0.18f;
        if (packetW < 64.0f) packetW = 64.0f;
        if (packetW > 220.0f) packetW = 220.0f;

        float xHead = m_decodeScanPhase * (drawW + packetW) - packetW;

        auto DrawArcSegment = [&](float left, float right, float bodyAlpha, float glowAlpha) {
            if (right <= 0.0f || left >= drawW) return;
            if (left < 0.0f) left = 0.0f;
            if (right > drawW) right = drawW;

            D2D1_RECT_F seg = D2D1::RectF(left, barY, right, barY + barThickness);
            D2D1_RECT_F segGlow = D2D1::RectF(left, barY - glowPad, right, barY + barThickness + glowPad);
            D2D1_RECT_F segShadow = D2D1::RectF(left, barY + 1.0f, right, barY + barThickness + 2.0f);

            workBrush->SetColor(D2D1::ColorF(0.06f, 0.10f, 0.16f, 0.90f * alpha));
            dc->FillRectangle(segShadow, workBrush.Get());

            workBrush->SetColor(D2D1::ColorF(tp.accentGlow.r, tp.accentGlow.g, tp.accentGlow.b, (glowAlpha + 0.06f) * alpha));
            dc->FillRectangle(segGlow, workBrush.Get());

            workBrush->SetColor(D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, (bodyAlpha + 0.04f) * alpha));
            dc->FillRectangle(seg, workBrush.Get());
        };

        // Head and trailing arc fragments
        DrawArcSegment(xHead - packetW * 0.55f, xHead, 0.36f, 0.14f);
        DrawArcSegment(xHead - packetW * 0.22f, xHead + packetW * 0.15f, 0.66f, 0.22f);
        DrawArcSegment(xHead + packetW * 0.02f, xHead + packetW * 0.44f, 0.96f, 0.30f);

        // Spark fragment near head for "arc" feel.
        float sparkOffset = sinf((float)now * 0.006f) * packetW * 0.08f;
        DrawArcSegment(xHead + packetW * 0.46f + sparkOffset, xHead + packetW * 0.56f + sparkOffset, 0.98f, 0.34f);
    } else if (alpha > 0.0f && workBrush) {
        float fillW = progress * drawW;
        if (fillW < 0.0f) fillW = 0.0f;
        if (fillW > drawW) fillW = drawW;

        D2D1_RECT_F fillRect = D2D1::RectF(0.0f, barY, fillW, barY + barThickness);
        D2D1_RECT_F fillGlow = D2D1::RectF(0.0f, barY - glowPad, fillW, barY + barThickness + glowPad);
        D2D1_RECT_F fillShadow = D2D1::RectF(0.0f, barY + 1.0f, fillW, barY + barThickness + 2.0f);

        float flashBoost = 0.0f;
        if (finishingMode) {
            DWORD elapsed = now - m_decodeFinishTime;
            if (elapsed < 120) {
                float t = (float)elapsed / 120.0f;
                flashBoost = (1.0f - t) * 0.30f;
            }
        }

        D2D1_COLOR_F fillColor = D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, (std::min)(1.0f, alpha + flashBoost));
        D2D1_COLOR_F glowColor = D2D1::ColorF(tp.accentGlow.r, tp.accentGlow.g, tp.accentGlow.b, (std::min)(1.0f, 0.40f * alpha + flashBoost * 0.40f));

        workBrush->SetColor(D2D1::ColorF(0.06f, 0.10f, 0.16f, 0.90f * alpha));
        dc->FillRectangle(fillShadow, workBrush.Get());
        workBrush->SetColor(glowColor);
        dc->FillRectangle(fillGlow, workBrush.Get());
        workBrush->SetColor(fillColor);
        dc->FillRectangle(fillRect, workBrush.Get());

        D2D1_COLOR_F fillStroke = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, (std::min)(1.0f, 0.46f * alpha + flashBoost * 0.50f));
        workBrush->SetColor(fillStroke);
        dc->FillRectangle(D2D1::RectF(0.0f, barY, fillW, barY + 1.0f), workBrush.Get());

        // Progress head highlight: improves readability on bright/complex images.
        if (fillW > 1.0f && fillW < drawW) {
            float headW = barThickness * 1.4f;
            if (headW < 2.0f) headW = 2.0f;
            if (headW > 6.0f) headW = 6.0f;
            D2D1_RECT_F headRect = D2D1::RectF(fillW - headW, barY - glowPad * 0.35f, fillW, barY + barThickness + glowPad * 0.35f);
            D2D1_COLOR_F headColor = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, (std::min)(1.0f, 0.52f * alpha + flashBoost * 0.35f));
            workBrush->SetColor(headColor);
            dc->FillRectangle(headRect, workBrush.Get());
        }
    }

    if (!(alpha > 0.0f && scanningMode)) {
        m_decodeLastScanTickMs = 0;
    }
    m_decodeNeedsAnimTimer = (decodingActive && scanningMode) || (m_decodeFinishTime != 0);
}

RECT UIRenderer::CalculateDecodeProgressDirtyRect(HWND hwnd) const noexcept {
    if (m_width == 0 || m_height == 0) {
        return RECT{ 0, 0, 0, 0 };
    }
    float padX = 0.0f;
    float topInset = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, padX, topInset);
    (void)padX;

    const float drawW = static_cast<float>(m_width);
    const float drawH = static_cast<float>(m_height);
    float dpiScale = m_uiScale;
    if (dpiScale < 1.0f) dpiScale = 1.0f;
    float resBoost = 1.0f;
    if (drawW >= 3000.0f || drawH >= 1700.0f) resBoost = 1.18f;
    if (drawW >= 3800.0f || drawH >= 2100.0f) resBoost = 1.30f;
    float barThickness = 3.0f * dpiScale * resBoost;
    if (barThickness < 3.0f) barThickness = 3.0f;
    if (barThickness > 6.0f) barThickness = 6.0f;
    const float glowPad = barThickness * 0.45f;
    const float barY = topInset + 1.0f;
    const LONG dirtyBottom = (std::min)(
        static_cast<LONG>(m_height),
        static_cast<LONG>(std::ceil(barY + barThickness + glowPad + 6.0f)));
    return RECT{ 0, 0, static_cast<LONG>(m_width), dirtyBottom };
}

bool UIRenderer::RenderDecodeProgressOnly(HWND hwnd, const ImageEngine::TelemetrySnapshot& telemetry) {
    m_telemetry = telemetry;
    if (!m_compEngine || !m_compEngine->IsInitialized() || m_width == 0 || m_height == 0) {
        return false;
    }

    const int totalTiles = (m_telemetry.tileCount > 0) ? m_telemetry.tileCount : 0;
    const int readyTiles = std::clamp(m_telemetry.tilesReady, 0, totalTiles);
    const bool hasViewportTiles = totalTiles > 0;
    const bool hasTileProgressGap = hasViewportTiles && (readyTiles < totalTiles);
    const bool tilePipelineActive = hasViewportTiles || (m_telemetry.activeTileJobs > 0);
    const bool baseLoading =
        !tilePipelineActive &&
        !m_telemetry.baseLayerReady &&
        (m_telemetry.heavyBusyWorkers > 0);
    bool decodingActive = hasTileProgressGap || baseLoading || (g_isLoading && !tilePipelineActive) ||
                          g_isLeftPaneDecoding || m_telemetry.masterWarmupActive;
    if (!g_isNavigatingToTitan && !hasTileProgressGap && !baseLoading && !g_isLeftPaneDecoding) {
        decodingActive = false;
    }

    if (!decodingActive && !m_decodeWasActive && m_decodeFinishTime == 0) {
        m_decodeNeedsAnimTimer = false;
        m_decodeLastScanTickMs = 0;
        return true;
    }

    const bool canUseLocalDirtyRect =
        !m_isDynamicDirty &&
        !m_borderGlowActive &&
        !m_showDebugHUD &&
        !g_runtime.ShowCompareInfo &&
        !AppContext::GetInstance().Loupe.active &&
        !AppContext::GetInstance().Dialog.IsVisible;

    if (canUseLocalDirtyRect) {
        const RECT barRect = CalculateDecodeProgressDirtyRect(hwnd);
        if (barRect.right > barRect.left && barRect.bottom > barRect.top) {
            ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Dynamic, &barRect);
            if (dc) {
                DrawDecodingStatus(dc, hwnd);
                m_compEngine->EndLayerUpdate(UILayer::Dynamic);
                m_compEngine->Commit();
                return true;
            }
        }
    }

    MarkDynamicDirty();
    return false;
}

void UIRenderer::DrawWin10WindowBorder(ID2D1DeviceContext* dc, HWND hwnd) {
    if (SystemInfo::IsWindows11OrGreater() || !dc || !hwnd ||
        m_width < 2 || m_height < 2 || m_isFullscreen || IsZoomed(hwnd)) {
        return;
    }

    extern uint32_t GetWin10WindowBorderState(HWND hwnd, bool* outVisible, bool* outActive) noexcept;
    extern bool IsLightThemeActive();

    bool visible = false;
    bool isActive = false;
    const uint32_t colorRef = GetWin10WindowBorderState(hwnd, &visible, &isActive);
    constexpr uint32_t kDwmColorNone = 0xFFFFFFFEu;
    constexpr uint32_t kDwmColorDefault = 0xFFFFFFFFu;
    if (!visible || colorRef == kDwmColorNone) {
        return;
    }

    D2D1_COLOR_F strokeColor{};
    if (colorRef == kDwmColorDefault) {
        const bool isLight = IsLightThemeActive();
        if (isLight) {
            strokeColor = isActive
                ? D2D1::ColorF(0.44f, 0.44f, 0.44f, 0.78f)
                : D2D1::ColorF(0.67f, 0.67f, 0.67f, 0.60f);
        } else {
            strokeColor = isActive
                ? D2D1::ColorF(0.32f, 0.32f, 0.34f, 0.90f)
                : D2D1::ColorF(0.24f, 0.24f, 0.26f, 0.70f);
        }
    } else {
        strokeColor = D2D1::ColorF(
            static_cast<float>(colorRef & 0xFFu) / 255.0f,
            static_cast<float>((colorRef >> 8) & 0xFFu) / 255.0f,
            static_cast<float>((colorRef >> 16) & 0xFFu) / 255.0f,
            1.0f);
    }

    ComPtr<ID2D1SolidColorBrush> borderBrush;
    if (FAILED(dc->CreateSolidColorBrush(strokeColor, &borderBrush)) || !borderBrush) {
        return;
    }

    // Static layer context uses 96 DPI (1:1 physical pixels); scale border thickness with window DPI
    // to match native Windows 10 frames (1px @ 100%, 2px @ 200%).
    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) {
        dpi = 96;
    }
    int borderPx = GetSystemMetricsForDpi(SM_CXBORDER, dpi);
    if (borderPx < 1) {
        borderPx = (std::max)(1, static_cast<int>(std::lround(static_cast<float>(dpi) / 96.0f)));
    }
    const UINT minExtent = static_cast<UINT>(borderPx * 2);
    if (m_width < minExtent || m_height < minExtent) {
        return;
    }

    const float strokeW = static_cast<float>(borderPx);
    const float halfStroke = strokeW * 0.5f;
    const D2D1_ANTIALIAS_MODE prevAA = dc->GetAntialiasMode();
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    const D2D1_RECT_F borderRect = D2D1::RectF(
        halfStroke,
        halfStroke,
        static_cast<float>(m_width) - halfStroke,
        static_cast<float>(m_height) - halfStroke);
    dc->DrawRectangle(borderRect, borderBrush.Get(), strokeW);
    dc->SetAntialiasMode(prevAA);
}

void UIRenderer::DrawWindowControls(ID2D1DeviceContext* dc, HWND hwnd) {
    if (!m_showControls && m_winCtrlHover == -1) return;
    const float s = m_uiScale;
    float btnW = 28.0f * s;
    float btnH = 28.0f * s;

    // Do not draw if there is not even enough space for the buttons
    if (m_width < btnW * 4) return;
    
    // [Fix] Only apply offset when MAXIMIZED (has hidden border)
    // Fullscreen has NO border, so no offset needed
    float xOffset = 0.0f;
    float yOffset = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, xOffset, yOffset);
    
    // Designer Dynamic Island Margins & Padding
    float marginX = 4.0f * s; // Extremely close to the edge
    float marginY = 4.0f * s;
    float padX = 2.0f * s;
    float padY = 2.0f * s;
    
    // Position buttons honoring the window border (xOffset/yOffset)
    float rightEdge = (float)m_width - xOffset - marginX - padX;
    float topEdge = yOffset + marginY + padY;

    D2D1_RECT_F closeRect = D2D1::RectF(rightEdge - btnW, topEdge, rightEdge, btnH + topEdge);
    D2D1_RECT_F maxRect = D2D1::RectF(rightEdge - btnW * 2, topEdge, rightEdge - btnW, btnH + topEdge);
    D2D1_RECT_F minRect = D2D1::RectF(rightEdge - btnW * 3, topEdge, rightEdge - btnW * 2, btnH + topEdge);
    D2D1_RECT_F pinRect = D2D1::RectF(rightEdge - btnW * 4, topEdge, rightEdge - btnW * 3, btnH + topEdge);
    
    // True Pill Shape (Perfect semicircles on ends)
    D2D1_RECT_F capsuleRect = D2D1::RectF(
        pinRect.left - padX,
        pinRect.top - padY, 
        closeRect.right + padX, 
        closeRect.bottom + padY
    );
    float cornerRadius = (capsuleRect.bottom - capsuleRect.top) * 0.5f;

    ComPtr<ID2D1Layer> layer;
    bool useLayer = false;
    if (SUCCEEDED(dc->CreateLayer(&layer))) {
        D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters();
        params.contentBounds = capsuleRect;
        // Expand layer bounds to accommodate shadow diffusion exactly like Toolbar
        float shadowMargin = 60.0f * s;
        params.contentBounds.left -= shadowMargin;
        params.contentBounds.top -= shadowMargin;
        params.contentBounds.right += shadowMargin;
        params.contentBounds.bottom += shadowMargin;
        params.opacity = 1.0f;
        dc->PushLayer(params, layer.Get());
        useLayer = true;
    }

    bool isLight = IsLightThemeActive();
    if (m_bgCommandList) {
        auto& geekGlass = GetGlassEngine("WindowControls");
        geekGlass.InitializeResources(dc);
        QuickView::UI::GeekGlass::GeekGlassConfig config;
        config.theme = isLight ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
        config.panelBounds = capsuleRect;
        config.cornerRadius = cornerRadius;
        config.enableGeekGlass = g_config.EnableGeekGlass;
        config.tintProfile = g_config.GlassTintProfile;
        config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
        config.tintAlpha = g_config.GlassTintAlpha;
        config.specularOpacity = g_config.GlassSpecularOpacity;
        config.blurStandardDeviation = g_config.GlassBlurSigma * s;
        config.opacity = g_config.GlassPanelsOpacity / 100.0f;
        if (g_config.EnableGeekGlass) {
            config.opacity = g_config.GlassPanelsOpacity / 100.0f;
        }
        config.strokeWeight = g_config.GetVectorStrokeWeight() * s;
        config.shadowOpacity = g_config.GlassShadowOpacity;
        config.pBackgroundCommandList = m_bgCommandList.Get();
        config.backgroundTransform = m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity();
        
        geekGlass.DrawGeekGlassPanel(dc, config);

        // [Material Boost] Consistency with Toolbar
        if (g_config.EnableGeekGlass) {
            float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;
            D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
            ComPtr<ID2D1SolidColorBrush> boosterBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(fillerColor.r, fillerColor.g, fillerColor.b, masterOpacity), &boosterBrush);
            dc->FillRoundedRectangle(D2D1::RoundedRect(capsuleRect, config.cornerRadius, config.cornerRadius), boosterBrush.Get());
            
            // Restore High-end Reflexes (Exact match with Toolbar: draw toppings again over filler)
            geekGlass.DrawGeekGlassToppings(dc, config);
        }
    } else {
        ComPtr<ID2D1SolidColorBrush> bgBrush;
        float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;
        D2D1_COLOR_F fallbackBg = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, masterOpacity) : D2D1::ColorF(0.08f, 0.08f, 0.10f, masterOpacity);
        dc->CreateSolidColorBrush(fallbackBg, &bgBrush);
        if (bgBrush) {
            const D2D1_ROUNDED_RECT capsuleRR = D2D1::RoundedRect(capsuleRect, cornerRadius, cornerRadius);
            dc->FillRoundedRectangle(capsuleRR, bgBrush.Get());
            DrawFallbackGlassBorder(dc, bgBrush.Get(), capsuleRR, s);
        }
    }
    
    // [NEW] Cache hit rects for HitTestWindowControls
    m_winCloseRect = closeRect;
    m_winMaxRect = maxRect;
    m_winMinRect = minRect;
    m_winPinRect = pinRect;
    
    // Hover backgrounds (Glow / Halo Effect)
    auto DrawHover = [&](const D2D1_RECT_F& r, D2D1_COLOR_F color) {
        float cx = (r.left + r.right) * 0.5f;
        float cy = (r.top + r.bottom) * 0.5f;
        // The capsule height is 32px (28 + 2*padY).
        // A radius of 0.5f * 28 = 14px (diameter 28px) ensures the glow stays perfectly inside the capsule.
        float radius = std::min(r.right - r.left, r.bottom - r.top) * 0.5f;
        
        ComPtr<ID2D1GradientStopCollection> stops;
        D2D1_GRADIENT_STOP stopData[2];
        stopData[0].position = 0.0f;
        stopData[0].color = color;
        stopData[1].position = 1.0f;
        stopData[1].color = D2D1::ColorF(color.r, color.g, color.b, 0.0f); // fade to transparent
        
        dc->CreateGradientStopCollection(stopData, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &stops);
        
        if (stops) {
            ComPtr<ID2D1RadialGradientBrush> radialBrush;
            D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES radialProps = D2D1::RadialGradientBrushProperties(
                D2D1::Point2F(cx, cy),
                D2D1::Point2F(0, 0),
                radius,
                radius
            );
            dc->CreateRadialGradientBrush(radialProps, stops.Get(), &radialBrush);
            if (radialBrush) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), radialBrush.Get());
            }
        }
    };

    if (m_winCtrlHover == 0) {
        // macOS Red
        DrawHover(closeRect, D2D1::ColorF(1.0f, 0.37f, 0.34f, 0.85f));
    } else if (m_winCtrlHover == 1) {
        // macOS Green
        DrawHover(maxRect, D2D1::ColorF(0.15f, 0.79f, 0.25f, 0.85f));
    } else if (m_winCtrlHover == 2) {
        // Vibrant Blue for Min
        DrawHover(minRect, D2D1::ColorF(0.0f, 0.48f, 1.0f, 0.85f));
    } else if (m_winCtrlHover == 3) {
        // macOS Yellow for Pin
        DrawHover(pinRect, D2D1::ColorF(1.0f, 0.74f, 0.18f, 0.85f));
    }

    ComPtr<ID2D1SolidColorBrush> foregroundBrush, accentBrush;
    dc->CreateSolidColorBrush(isLight ? D2D1::ColorF(D2D1::ColorF::Black) : D2D1::ColorF(D2D1::ColorF::White), &foregroundBrush);
    dc->CreateSolidColorBrush(QuickView::UI::Theme::GetThemePalette().accentText, &accentBrush);
    
    auto DrawIcon = [&](Icons::IconGlyph icon, D2D1_RECT_F rect, ID2D1Brush* brush, float iconScale) {
        if (!icon) return;
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        const float side = (std::min)(w, h) * iconScale;
        const float cx = (rect.left + rect.right) * 0.5f;
        const float cy = (rect.top + rect.bottom) * 0.5f;
        D2D1_RECT_F iconRect = D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f);
        
        // Zero-cost abstraction: direct rendering without 4-way shadow
        QuickView::UI::GeekIconRenderer::DrawVectorIcon(dc, *icon, iconRect, brush);
    };
    
    Icons::IconGlyph pinIcon = m_pinActive ? Icons::Unpin : Icons::Pin;
    ID2D1Brush* pinBrush = m_pinActive ? accentBrush.Get() : foregroundBrush.Get();
    DrawIcon(pinIcon, pinRect, pinBrush, 0.44f);
    
    DrawIcon(Icons::Minimize, minRect, foregroundBrush.Get(), 0.43f);
    DrawIcon((IsZoomed(hwnd) || m_isFullscreen) ? Icons::Restore : Icons::Maximize, maxRect, foregroundBrush.Get(), 0.43f);
    
    // For close button, if hovered, make icon white for contrast against red circle
    ComPtr<ID2D1SolidColorBrush> whiteBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBrush);
    ID2D1Brush* closeBrush = (m_winCtrlHover == 0) ? whiteBrush.Get() : foregroundBrush.Get();
    DrawIcon(Icons::ExitToolbar, closeRect, closeBrush, 0.43f);
    if (useLayer) dc->PopLayer();
}

float UIRenderer::ComputeBorderGlowAlpha() noexcept {
    if (!m_borderGlowActive) return 0.0f;
    if (g_config.ShowBorderIndicator == 0) {
        m_borderGlowActive = false;
        return 0.0f;
    }

    const uint64_t now = ::GetTickCount64();
    const auto& app = AppContext::GetInstance();
    const bool keepLit =
        app.SmoothZoom.Active ||
        g_viewState.IsDragging ||
        g_viewState.IsRightButtonDragZoom ||
        (app.Loupe.active && app.Loupe.isViewportMode);

    if (keepLit) {
        m_borderGlowLastTriggerMs = now;
        return 1.0f;
    }

    const uint64_t elapsed = (now >= m_borderGlowLastTriggerMs) ? (now - m_borderGlowLastTriggerMs) : 0;
    constexpr uint64_t kHoldMs = 450;
    constexpr uint64_t kFadeMs = 350;
    if (elapsed <= kHoldMs) {
        return 1.0f;
    }
    if (elapsed < kHoldMs + kFadeMs) {
        const float t = static_cast<float>(elapsed - kHoldMs) / static_cast<float>(kFadeMs);
        const float inv = 1.0f - t;
        return inv * inv; // Quadratic ease-out
    }

    m_borderGlowActive = false;
    return 0.0f;
}

void UIRenderer::DrawBorderIndicators(ID2D1DeviceContext* dc, HWND hwnd) {
    if (g_config.ShowBorderIndicator == 0) {
        m_borderGlowActive = false;
        return;
    }
    const bool isFullGridGallery = g_gallery.IsVisible() && g_gallery.GetMode() == GalleryMode::FullGrid;
    if (g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || isFullGridGallery ||
        IsCompareModeActive() || g_cropState.IsActive) {
        return;
    }

    const float glowAlpha = ComputeBorderGlowAlpha();
    if (glowAlpha <= 0.001f) return;
    if (!dc || m_width <= 0 || m_height <= 0) return;

    const float winW = (float)m_width;
    const float winH = (float)m_height;

    NavigatorPaneMetrics metrics{};
    if (!ComputeNavigatorPaneMetrics(PaneSlot::Primary, winW, winH, 1, true, metrics) ||
        !metrics.valid) {
        return;
    }

    // Effective image viewport inside window after subtracting pinned filmstrip insets (top/bottom).
    const auto insets = g_gallery.GetPinnedViewportInsets(winH);
    const float vpLeft = 0.0f;
    const float vpRight = winW;
    const float vpTop = insets.top;
    const float vpBottom = winH - insets.bottom;
    if (vpBottom <= vpTop + 1.0f) return;

    const float centerX = (vpLeft + vpRight) * 0.5f;
    const float centerY = (vpTop + vpBottom) * 0.5f;
    const float imgLeft = centerX - (metrics.scaledW * 0.5f) + metrics.panX;
    const float imgRight = centerX + (metrics.scaledW * 0.5f) + metrics.panX;
    const float imgTop = centerY - (metrics.scaledH * 0.5f) + metrics.panY;
    const float imgBottom = centerY + (metrics.scaledH * 0.5f) + metrics.panY;

    // Buffer to avoid flickering at exact edge bounds
    constexpr float edgeBuffer = 1.0f;

    const bool drawLeft = (imgLeft < vpLeft - edgeBuffer);
    const bool drawRight = (imgRight > vpRight + edgeBuffer);
    const bool drawTop = (imgTop < vpTop - edgeBuffer);
    const bool drawBottom = (imgBottom > vpBottom + edgeBuffer);

    if (!drawLeft && !drawRight && !drawTop && !drawBottom) return;

    D2D1_COLOR_F indicatorClr;
    if (g_config.ShowBorderIndicator == 2) {
        indicatorClr = D2D1::ColorF(g_config.BorderIndicatorCustomR, g_config.BorderIndicatorCustomG, g_config.BorderIndicatorCustomB, 1.0f);
    } else {
        indicatorClr = QuickView::UI::Theme::GetThemePalette().accentFill;
    }

    const float s = m_uiScale;
    float padX = 0.0f;
    float padY = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, padX, padY);

    const float L = padX;
    const float T = (std::max)(padY, vpTop);
    const float R = winW - padX;
    const float B = (std::min)(winH - padY, vpBottom);
    const float drawW = R - L;
    const float drawH = B - T;
    if (drawW < 16.0f || drawH < 16.0f) return;

    const float glowDepth = (std::min)(32.0f * s, (std::min)(drawW, drawH) * 0.28f);
    if (glowDepth <= 1.0f) return;

    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;

    const bool brushColorChanged =
        (m_borderGlowCachedDc != dc) ||
        (fabsf(m_borderGlowCachedColor.r - indicatorClr.r) > 0.002f) ||
        (fabsf(m_borderGlowCachedColor.g - indicatorClr.g) > 0.002f) ||
        (fabsf(m_borderGlowCachedColor.b - indicatorClr.b) > 0.002f);

    if (!m_borderGlowBrush || brushColorChanged) {
        m_borderGlowBrush.Reset();
        const D2D1_GRADIENT_STOP stops[5] = {
            { 0.00f, D2D1::ColorF(indicatorClr.r, indicatorClr.g, indicatorClr.b, 0.42f) },
            { 0.06f, D2D1::ColorF(indicatorClr.r, indicatorClr.g, indicatorClr.b, 0.30f) },
            { 0.28f, D2D1::ColorF(indicatorClr.r, indicatorClr.g, indicatorClr.b, 0.14f) },
            { 0.62f, D2D1::ColorF(indicatorClr.r, indicatorClr.g, indicatorClr.b, 0.035f) },
            { 1.00f, D2D1::ColorF(indicatorClr.r, indicatorClr.g, indicatorClr.b, 0.00f) },
        };

        ComPtr<ID2D1GradientStopCollection> stopCollection;
        if (FAILED(dc->CreateGradientStopCollection(stops, 5, D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &stopCollection)) || !stopCollection) {
            return;
        }

        D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES brushProps = D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(glowDepth, 0));
        if (FAILED(dc->CreateLinearGradientBrush(brushProps, stopCollection.Get(), &m_borderGlowBrush)) || !m_borderGlowBrush) {
            return;
        }
        m_borderGlowCachedDc = dc;
        m_borderGlowCachedColor = indicatorClr;
    }

    m_borderGlowBrush->SetOpacity(glowAlpha);

    const uint8_t edgeMask =
        (drawLeft ? 1u : 0u) |
        (drawRight ? 2u : 0u) |
        (drawTop ? 4u : 0u) |
        (drawBottom ? 8u : 0u);

    const bool geoDirty =
        (m_borderGlowCachedMask != edgeMask) ||
        (fabsf(m_borderGlowCachedL - L) > 0.1f) ||
        (fabsf(m_borderGlowCachedT - T) > 0.1f) ||
        (fabsf(m_borderGlowCachedR - R) > 0.1f) ||
        (fabsf(m_borderGlowCachedB - B) > 0.1f) ||
        (fabsf(m_borderGlowCachedDepth - glowDepth) > 0.1f) ||
        (drawLeft && !m_borderGlowGeos[0]) ||
        (drawRight && !m_borderGlowGeos[1]) ||
        (drawTop && !m_borderGlowGeos[2]) ||
        (drawBottom && !m_borderGlowGeos[3]);

    if (geoDirty) {
        for (auto& g : m_borderGlowGeos) g.Reset();

        auto buildMiteredEdge = [&](size_t slot, D2D1_POINT_2F p0, D2D1_POINT_2F p1, D2D1_POINT_2F p2, D2D1_POINT_2F p3) {
            ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(factory->CreatePathGeometry(&geo)) || !geo) return;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(&sink)) || !sink) return;
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(p1);
            sink->AddLine(p2);
            sink->AddLine(p3);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) {
                m_borderGlowGeos[slot] = std::move(geo);
            }
        };

        const float miterL = drawLeft ? glowDepth : 0.0f;
        const float miterR = drawRight ? glowDepth : 0.0f;
        const float miterT = drawTop ? glowDepth : 0.0f;
        const float miterB = drawBottom ? glowDepth : 0.0f;

        if (drawLeft) {
            buildMiteredEdge(0,
                D2D1::Point2F(L, T), D2D1::Point2F(L + glowDepth, T + miterT),
                D2D1::Point2F(L + glowDepth, B - miterB), D2D1::Point2F(L, B));
        }
        if (drawRight) {
            buildMiteredEdge(1,
                D2D1::Point2F(R, T), D2D1::Point2F(R, B),
                D2D1::Point2F(R - glowDepth, B - miterB), D2D1::Point2F(R - glowDepth, T + miterT));
        }
        if (drawTop) {
            buildMiteredEdge(2,
                D2D1::Point2F(L, T), D2D1::Point2F(R, T),
                D2D1::Point2F(R - miterR, T + glowDepth), D2D1::Point2F(L + miterL, T + glowDepth));
        }
        if (drawBottom) {
            buildMiteredEdge(3,
                D2D1::Point2F(L + miterL, B - glowDepth), D2D1::Point2F(R - miterR, B - glowDepth),
                D2D1::Point2F(R, B), D2D1::Point2F(L, B));
        }

        m_borderGlowCachedL = L;
        m_borderGlowCachedT = T;
        m_borderGlowCachedR = R;
        m_borderGlowCachedB = B;
        m_borderGlowCachedDepth = glowDepth;
        m_borderGlowCachedMask = edgeMask;
    }

    auto fillCachedEdge = [&](size_t slot, D2D1_POINT_2F gradStart, D2D1_POINT_2F gradEnd) {
        if (!m_borderGlowGeos[slot]) return;
        m_borderGlowBrush->SetStartPoint(gradStart);
        m_borderGlowBrush->SetEndPoint(gradEnd);
        dc->FillGeometry(m_borderGlowGeos[slot].Get(), m_borderGlowBrush.Get());
    };

    if (drawLeft)   fillCachedEdge(0, D2D1::Point2F(L, T), D2D1::Point2F(L + glowDepth, T));
    if (drawRight)  fillCachedEdge(1, D2D1::Point2F(R, T), D2D1::Point2F(R - glowDepth, T));
    if (drawTop)    fillCachedEdge(2, D2D1::Point2F(L, T), D2D1::Point2F(L, T + glowDepth));
    if (drawBottom) fillCachedEdge(3, D2D1::Point2F(L, B), D2D1::Point2F(L, B - glowDepth));
}

// ============================================================================
// Window Controls Hit Testing (Unified with DrawWindowControls)
// ============================================================================
WindowControlHit UIRenderer::HitTestWindowControls(float x, float y) {
    if (!m_showControls) return WindowControlHit::None;
    
    // Helper: Point in rect
    auto PtInRect = [](float px, float py, const D2D1_RECT_F& r) {
        return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
    };
    
    if (PtInRect(x, y, m_winCloseRect)) return WindowControlHit::Close;
    if (PtInRect(x, y, m_winMaxRect)) return WindowControlHit::Maximize;
    if (PtInRect(x, y, m_winMinRect)) return WindowControlHit::Minimize;
    if (PtInRect(x, y, m_winPinRect)) return WindowControlHit::Pin;
    
    return WindowControlHit::None;
}

float UIRenderer::GetWindowControlsWidth() const {
    if (!m_showControls && m_winCtrlHover == -1) return 0.0f;
    const float s = m_uiScale;
    float btnW = 28.0f * s;
    if (m_width < btnW * 4) return 0.0f;

    float xOffset = 0.0f;
    float yOffset = 0.0f;
    extern HWND g_mainHwnd;
    if (g_mainHwnd) {
        GetMaximizedWindowPaddings(g_mainHwnd, m_isFullscreen, xOffset, yOffset);
    }

    float marginX = 4.0f * s;
    float padX = 2.0f * s;
    float rightEdge = (float)m_width - xOffset - marginX - padX;
    float pinLeft = rightEdge - btnW * 4;
    float capsuleLeft = pinLeft - padX;
    
    float controlsWidth = (float)m_width - capsuleLeft;
    return (controlsWidth > 0.0f) ? controlsWidth : 0.0f;
}

// ============================================================================
// HUD V4: Full-Stack Observability (Native D2D)
// ============================================================================
void UIRenderer::DrawDebugHUD(ID2D1DeviceContext* dc) {
    if (!m_debugFormat) return;
    // 0. Resources
    ComPtr<ID2D1SolidColorBrush> redBrush, yellowBrush, greenBrush, blueBrush, grayBrush, blackTransBrush, whiteBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Red), &redBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Yellow), &yellowBrush);
    dc->CreateSolidColorBrush(QuickView::UI::Theme::GetThemePalette().accentText, &blueBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Lime), &greenBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.3f, 0.3f, 0.3f), &grayBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.8f), &blackTransBrush); // Darker
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &whiteBrush);

    const auto& s = m_telemetry;
    
    // ------------------------------------------------------------------------
    // Refined HUD V4 Layout (Top-Center) [Dual Timing] Width expanded
    // ------------------------------------------------------------------------

    // 1. Layout & Background
    float hudW = 400.0f; // [Dual Timing] Wider for Dec/Tot display
    float hudX = (m_width - hudW) / 2.0f;
    if (hudX < 0) hudX = 10;
    float hudY = 20.0f; 
    
    // Use larger background for Verification Info + More Stats + Topology Strip + Arena Bars + Oscilloscope
    float bgHeight = 500.0f; 
    
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hudX, hudY, hudX + hudW, hudY + bgHeight), 8.0f, 8.0f), blackTransBrush.Get());
    
    // 2b. Toggle Indicators (Ctrl+1/2/3) - MOVED TO TOP-RIGHT
    float toggleX = hudX + hudW - 90.0f;
    float toggleY = hudY + 10.0f;
    float toggleSize = 10.0f;
    
    auto DrawToggle = [&](const wchar_t* label, bool enabled) {
        D2D1_RECT_F rect = D2D1::RectF(toggleX, toggleY, toggleX + toggleSize, toggleY + toggleSize);
        if (enabled) {
            dc->FillRectangle(rect, greenBrush.Get());
        } else {
            dc->FillRectangle(rect, redBrush.Get());
        }
        dc->DrawText(label, (UINT32)wcslen(label), m_debugFormat.Get(), 
                D2D1::RectF(toggleX + toggleSize + 4, toggleY - 2, toggleX + 90, toggleY + 14), m_whiteBrush.Get());
        toggleY += 16.0f;
    };
    
    DrawToggle(L"Fast [Ctl1]", g_runtime.EnableScout);
    DrawToggle(L"Heavy[Ctl2]", g_runtime.EnableHeavy);
    DrawToggle(L"Grid [Ctl4]", m_showTileGrid);
    DrawToggle(L"HdrSm[Ctl5]", g_runtime.ForceHdrSimulation);
    DrawToggle(L"GPU TM", g_runtime.LastFrameGpuToneMapped);
    
    // [Direct D2D] Pipeline Indicator - Shows which path was used for last upload
    toggleY += 6.0f;  // Small gap
    {
        int channel = g_debugMetrics.lastUploadChannel.load();
        // 0=Unknown, 1=DirectD2D, 2=WIC, 3=Scout
        D2D1_RECT_F pipeRect = D2D1::RectF(toggleX, toggleY, toggleX + 80, toggleY + 14);
        
        if (channel == 1) {
            // Green = Direct D2D path (Zero-Copy)
            dc->FillRoundedRectangle(D2D1::RoundedRect(pipeRect, 3, 3), greenBrush.Get());
            dc->DrawText(L"Direct D2D", 10, m_debugFormat.Get(), 
                    D2D1::RectF(pipeRect.left + 4, pipeRect.top, pipeRect.right, pipeRect.bottom), blackTransBrush.Get());
        } else if (channel == 2) {
            // Yellow = WIC Fallback path
            dc->FillRoundedRectangle(D2D1::RoundedRect(pipeRect, 3, 3), yellowBrush.Get());
            dc->DrawText(L"WIC Path", 8, m_debugFormat.Get(), 
                    D2D1::RectF(pipeRect.left + 4, pipeRect.top, pipeRect.right, pipeRect.bottom), blackTransBrush.Get());
        } else if (channel == 3) {
            // Blue = Scout path (Thumbnail)
            dc->FillRoundedRectangle(D2D1::RoundedRect(pipeRect, 3, 3), blueBrush.Get());
            dc->DrawText(L"Scout", 5, m_debugFormat.Get(), 
                    D2D1::RectF(pipeRect.left + 4, pipeRect.top, pipeRect.right, pipeRect.bottom), whiteBrush.Get());
        } else {
            // Gray = Unknown/Initial
            dc->DrawRoundedRectangle(D2D1::RoundedRect(pipeRect, 3, 3), grayBrush.Get());
            dc->DrawText(L"---", 3, m_debugFormat.Get(), 
                    D2D1::RectF(pipeRect.left + 4, pipeRect.top, pipeRect.right, pipeRect.bottom), grayBrush.Get());
        }
        
        // Statistics line below: D=Direct D2D, W=WIC Fallback
        toggleY += 18.0f;
        wchar_t statBuf[64];
        swprintf_s(statBuf, L"D:%d W:%d", 
            g_debugMetrics.rawFrameUploadCount.load(), 
            g_debugMetrics.wicFallbackCount.load());
        dc->DrawText(statBuf, (UINT32)wcslen(statBuf), m_debugFormat.Get(), 
                D2D1::RectF(toggleX, toggleY, toggleX + 100, toggleY + 14), whiteBrush.Get());
    }

    // 2. Traffic Lights (Triggers)
    float x = hudX + 10.0f;
    float y = hudY + 45.0f; (void)y; 
    float size = 14.0f;
    float gap = 40.0f;
    float trafficY = hudY + 90.0f;

    auto DrawLight = [&](const wchar_t* label, std::atomic<int>& counter, ID2D1SolidColorBrush* brightBrush) {
        int c = counter.load();
        bool isLit = (c > 0);
        
        D2D1_RECT_F rect = D2D1::RectF(x, trafficY, x + size, trafficY + size);
        if (isLit) {
            dc->FillRectangle(rect, brightBrush);
            counter--; // Decay
        } else {
            dc->DrawRectangle(rect, grayBrush.Get(), 1.0f);
        }
        
        // Label
        dc->DrawText(label, (UINT32)wcslen(label), m_debugFormat.Get(), 
                D2D1::RectF(x, trafficY + size + 2, x + size + 30, trafficY + size + 20), m_whiteBrush.Get());

        x += gap;
    };

    DrawLight(L"IMGA", g_debugMetrics.dirtyTriggerImageA, redBrush.Get());
    DrawLight(L"IMGB", g_debugMetrics.dirtyTriggerImageB, redBrush.Get());
    DrawLight(L"GAL", g_debugMetrics.dirtyTriggerGallery, yellowBrush.Get());
    DrawLight(L"STA", g_debugMetrics.dirtyTriggerStatic, blueBrush.Get()); 
    DrawLight(L"DYN", g_debugMetrics.dirtyTriggerDynamic, greenBrush.Get());

    // Traffic Lights (Triggers)
    // (Toggle indicators already drawn above)

    wchar_t buffer[256];
    wchar_t buf[256]; 

    // 3. Text Data (Vitals)
    swprintf_s(buffer, 
        L"FPS: %.1f\n"
        L"%s%s\n"
        L"Titan: %d/%d", 
        s.fps,
        s.loaderName[0] == 0 ? L"-" : s.loaderName,
        s.isScaled ? L"  [Scaled]" : L"",
        s.tilesReady, s.tileCount);
    
    dc->DrawText(buffer, (UINT32)wcslen(buffer), m_debugFormat.Get(), 
            D2D1::RectF(hudX + 10, hudY + 5, hudX + hudW - 10, hudY + 75), m_whiteBrush.Get());

    // 4. Matrix (Scout + Heavy)
    float px = hudX + 10.0f;
    float py = hudY + 146.0f; 

    // Scout Stats + Time [Dual Timing] - Use full width, status moved below
    // FastLane Stats + Time
    swprintf_s(buffer, L"[ FAST ] Queue:%d  Drop:%d  Dec: %dms   Tot: %dms", 
        s.fastQueue, s.fastDropped, s.fastDecodeTime, s.fastTotalTime);
    dc->DrawText(buffer, wcslen(buffer), m_debugFormat.Get(), D2D1::RectF(px, py, px + hudW - 20, py+20), whiteBrush.Get());
    
    // Scout Status Indicator (moved to right side of same line)
    D2D1_RECT_F scoutStatusRect = D2D1::RectF(px + hudW - 70, py, px + hudW - 20, py + 16);
    if (s.fastWorking) {
        dc->FillRectangle(scoutStatusRect, greenBrush.Get());
        dc->DrawText(L"WORK", 4, m_debugFormat.Get(), D2D1::RectF(scoutStatusRect.left+5, scoutStatusRect.top, scoutStatusRect.right, scoutStatusRect.bottom), blackTransBrush.Get());
    } else {
        dc->DrawRectangle(scoutStatusRect, grayBrush.Get());
        dc->DrawText(L"IDLE", 4, m_debugFormat.Get(), D2D1::RectF(scoutStatusRect.left+5, scoutStatusRect.top, scoutStatusRect.right, scoutStatusRect.bottom), grayBrush.Get());
    }
    
    // Heavy
    py += 25.0f;
    swprintf_s(buffer, L"[ HEAVY ] Pool: %d  Cncl: %d", s.heavyWorkerCount, g_debugMetrics.heavyCancellations.load());
    dc->DrawText(buffer, wcslen(buffer), m_debugFormat.Get(), D2D1::RectF(px, py, px + hudW - 20, py+20), whiteBrush.Get());
    
    py += 20.0f;
    // Draw dynamic slots based on actual count
    float boxSize = 42.0f; 
    float boxGap = 6.0f;
    
    int count = s.heavyWorkerCount;
    if (count > 32) count = 32; 
    
    for (int i = 0; i < count; ++i) { 
        int row = i / 8;
        int col = i % 8;
        D2D1_RECT_F box = D2D1::RectF(
            px + col*(boxSize+boxGap), 
            py + row*(boxSize+boxGap), 
            px + col*(boxSize+boxGap) + boxSize, 
            py + row*(boxSize+boxGap) + boxSize
        );
        
        auto& w = s.heavyWorkers[i];
        bool isCopyPath = w.isCopyOnly ||
            (w.lastDecodeMs == 0 && w.lastTotalMs > 0 &&
             (wcsstr(w.loaderName, L"LODCache Slice") != nullptr ||
              wcsstr(w.loaderName, L"Zero-Copy") != nullptr ||
              wcsstr(w.loaderName, L"MMF Copy") != nullptr ||
              wcsstr(w.loaderName, L"RAM Copy") != nullptr));

        if (w.busy) {
            dc->FillRectangle(box, redBrush.Get());
            if (w.lastDecodeMs > 0 || w.lastTotalMs > 0) {
                 wchar_t tBuf[24];
                 if (isCopyPath) swprintf_s(tBuf, L"C:0\nT:%d", w.lastTotalMs);
                 else swprintf_s(tBuf, L"D:%d\nT:%d", w.lastDecodeMs, w.lastTotalMs); // [Dual Timing]
                 dc->DrawText(tBuf, wcslen(tBuf), m_debugFormat.Get(), box, whiteBrush.Get());
            }
        } else if (w.alive) {
            dc->FillRectangle(box, yellowBrush.Get()); 
            if (w.lastDecodeMs > 0 || w.lastTotalMs > 0) {
                 wchar_t tBuf[24];
                 if (isCopyPath) swprintf_s(tBuf, L"C:0\nT:%d", w.lastTotalMs);
                 else swprintf_s(tBuf, L"D:%d\nT:%d", w.lastDecodeMs, w.lastTotalMs); // [Dual Timing]
                 dc->DrawText(tBuf, wcslen(tBuf), m_debugFormat.Get(), box, blackTransBrush.Get()); 
            }
        } else {
            dc->DrawRectangle(box, grayBrush.Get());
        }
    }
    py += 42.0f; 
    if (count > 8) py += 42.0f; // Larger rows
    
    // ------------------------------------------------------------------------
    // Zone C: Logic Strip (Cache)
    // ------------------------------------------------------------------------
    // ------------------------------------------------------------------------
    // Zone C: Logic Strip (Cache) - Refactored V2
    // ------------------------------------------------------------------------
    py += 45.0f; // [HUD Adjust] Down 5px
    
    // 1. Status Line (Hit/Miss)
    int curIdx = ImageEngine::TelemetrySnapshot::TOPO_OFFSET; // Index 5
    bool isHit = (s.cacheSlots[curIdx] == ImageEngine::CacheStatus::HEAVY);
    
    if (isHit) {
        dc->DrawText(L"CACHE HIT \u26A1", 11, m_debugFormat.Get(), D2D1::RectF(px, py, px+150, py+20), greenBrush.Get());
    } else {
        dc->DrawText(L"LOADING... \u23F3", 12, m_debugFormat.Get(), D2D1::RectF(px, py, px+150, py+20), yellowBrush.Get());
    }
    
    // Draw Lookahead Info
    wchar_t laBuf[32]; swprintf_s(laBuf, L"Lookahead: +%d", s.prefetchLookAhead);
    dc->DrawText(laBuf, wcslen(laBuf), m_debugFormat.Get(), D2D1::RectF(px+160, py, px+300, py+20), whiteBrush.Get());
    
    py += 20.0f;
    
    // 2. The Strip (32 Slots)
    // Fit 32 slots into ~380px width
    float slotW = 10.0f;
    float stripGap = 2.0f;
    float stripX = px;
    
    for (int i = 0; i < 32; ++i) {
        float sx = stripX + i * (slotW + stripGap);
        D2D1_RECT_F slt = D2D1::RectF(sx, py, sx + slotW, py + 16);
        
        auto st = s.cacheSlots[i];
        
        // Target Window Highlight (Underline/Border)
        // [v8.12] Directional: Use browseDirection to determine which slots to highlight
        // browseDirection: -1=Backward, 0=Idle, 1=Forward
        bool isTarget = false;
        if (s.browseDirection > 0) {
            // Forward: highlight [curIdx+1 ... curIdx+lookAhead]
            isTarget = (i > curIdx && i <= curIdx + s.prefetchLookAhead);
        } else if (s.browseDirection < 0) {
            // Backward: highlight [curIdx-lookAhead ... curIdx-1]
            isTarget = (i < curIdx && i >= curIdx - s.prefetchLookAhead);
        } else {
            // IDLE: Highlight immediate neighbors only (+/- 1)
            // This matches strict IDLE prefetch logic
            isTarget = (abs(i - curIdx) == 1);
        }
        
        if (i == curIdx) {
            // Current Cursor Highlight
            dc->DrawRectangle(D2D1::RectF(slt.left-1, slt.top-1, slt.right+1, slt.bottom+1), whiteBrush.Get(), 2.0f);
        } else if (isTarget) {
            // Expected Zone Underline
            dc->FillRectangle(D2D1::RectF(slt.left, slt.bottom+2, slt.right, slt.bottom+4), grayBrush.Get());
        }
        
        if (st == ImageEngine::CacheStatus::HEAVY) dc->FillRectangle(slt, (ID2D1Brush*)greenBrush.Get()); 
        else if (st == ImageEngine::CacheStatus::PENDING) dc->FillRectangle(slt, (ID2D1Brush*)blueBrush.Get());
        else {
             // Empty but Target?
             if (isTarget) dc->DrawRectangle(slt, (ID2D1Brush*)grayBrush.Get(), 1.0f); // Hollow
             else dc->FillRectangle(slt, (ID2D1Brush*)blackTransBrush.Get()); // Faint
        }
    }
    
    // [HUD Refinement] Cache Metrics
    if (g_pImageEngine) {
        size_t used = g_pImageEngine->GetCacheMemoryUsage();
        size_t limit = g_pImageEngine->GetPrefetchPolicy().maxCacheMemory;
        int count = g_pImageEngine->GetCacheItemCount();
        
        wchar_t cacheBuf[128];
        swprintf_s(cacheBuf, L"Cache: %llu / %llu MB (%d Items)", used/1024/1024, limit/1024/1024, count);
        
        // Draw below the slots (py is currently at top of slots)
        // [HUD Adjust] +5px gap between slot strip and Cache text
        dc->DrawText(cacheBuf, (UINT32)wcslen(cacheBuf), m_debugFormat.Get(), 
            D2D1::RectF(px, py + 23, px + hudW, py + 43), whiteBrush.Get());
    }

    // ------------------------------------------------------------------------
    // Zone D: Memory (PMR)
    // ------------------------------------------------------------------------
    py += 45.0f; // [HUD Adjust] +10px gap between Cache and Arena
    float barW = 320.0f;
    float barH = 14.0f;
    // Capacity
    dc->FillRectangle(D2D1::RectF(px, py, px+barW, py+barH), grayBrush.Get());
    // Used
    if (s.pmrCapacity > 0) {
        float ratio = (float)s.pmrUsed / (float)s.pmrCapacity;
        if (ratio > 1.0f) ratio = 1.0f;
        dc->FillRectangle(D2D1::RectF(px, py, px+barW*ratio, py+barH), greenBrush.Get()); // Cyan/Green
    }
    // Text (Arena + Sys)
    swprintf_s(buf, L"Arena: %llu / %llu MB    Sys: %llu MB", 
        s.pmrUsed / 1024/1024, s.pmrCapacity / 1024/1024,
        s.sysMemory / 1024/1024);
        
    // Use simple Shadow/Text approach for readability
    dc->DrawText(buf, wcslen(buf), m_debugFormat.Get(), D2D1::RectF(px+1, py-1, px+barW+1, py+17), blackTransBrush.Get()); // Shadow
    dc->DrawText(buf, wcslen(buf), m_debugFormat.Get(), D2D1::RectF(px, py-2, px+barW, py+16), whiteBrush.Get()); // Text
}

namespace {
    static std::wstring ExtractQualityEstimate(const std::wstring& details);
    static std::wstring ExtractBitDepth(const std::wstring& details);
    static std::wstring ExtractChroma(const std::wstring& details, int& rank);
    static std::wstring BuildFormatFlagsSummary(const std::wstring& details);
    static std::wstring StripQualityFromFormatDetails(const std::wstring& details);
    static void AppendFormatToken(std::wstring& target, const std::wstring& token);
    static std::wstring FormatHdrNits(float nits);
    static std::wstring FormatHdrStops(float stops);
    static std::wstring FormatHdrRatio(float ratio);
    static bool IsHdrLikeContent(const CImageLoader::ImageMetadata& metadata);
    static std::wstring BuildHdrSummary(const CImageLoader::ImageMetadata& metadata);
    static std::wstring BuildHdrDetail(const QuickView::HdrStaticMetadata& hdr);
    static int ExtractNominalBitDepth(const CImageLoader::ImageMetadata& metadata);
    static std::wstring BuildDynamicRangeLabel(const CImageLoader::ImageMetadata& metadata);
    static std::wstring BuildRenderPathLabel(const CImageLoader::ImageMetadata& metadata,
                                             const QuickView::DisplayColorState& displayState);
    static std::wstring BuildDisplayHeadroomLabel(const QuickView::DisplayColorState& displayState);
    static std::wstring BuildMasteringDisplayLabel(const QuickView::HdrStaticMetadata& hdr);
    static std::wstring BuildGainRatioLabel(const QuickView::HdrStaticMetadata& hdr);
    static std::wstring BuildGainBlendWeightLabel(const QuickView::HdrStaticMetadata& hdr,
                                                  const QuickView::DisplayColorState& displayState);
    static std::wstring BuildTooltipHelpText(const std::wstring& description,
                                             const std::wstring& highMeaning,
                                             const std::wstring& lowMeaning,
                                             const std::wstring& reference);
    static std::optional<std::wstring> FormatLiteField(
        const std::wstring& key,
        const CImageLoader::ImageMetadata& meta,
        const std::wstring& path,
        const CImageLoader::ImageMetadata* other,
        float s,
        UIRenderer* renderer,
        float maxFileW = 0.0f);
    static void QueryFilePosition(const std::wstring& path, int& outIndex, size_t& outCount);
}

namespace {
    static std::optional<std::wstring> FormatLiteField(
        const std::wstring& key,
        const CImageLoader::ImageMetadata& meta,
        const std::wstring& path,
        const CImageLoader::ImageMetadata* other,
        float s,
        UIRenderer* renderer,
        float maxFileW)
    {
        (void)s;
        if (key == L"Zoom") {
            return std::to_wstring(GetCurrentZoomPercent()) + L"%";
        }
        else if (key == L"Position" || key == L"Progress") {
            int idx = -1;
            size_t total = 0;
            std::wstring p = path.empty() ? meta.SourcePath : path;
            if (!p.empty()) {
                QueryFilePosition(p, idx, total);
            }
            std::wstring baseStr;
            if (idx >= 0 && total > 0) {
                baseStr = std::to_wstring(idx + 1) + L"/" + std::to_wstring(total);
            } else if (g_navigator.Count() > 0) {
                baseStr = std::to_wstring(g_navigator.Index() + 1) + L"/" + std::to_wstring(g_navigator.Count());
            }
            if (!g_navigator.IsBookModeActive() && meta.PageCount > 1 && !meta.IsIcoOverview) {
                std::wstring pageTag = L"P" + std::to_wstring(meta.CurrentPage + 1) + L"/" + std::to_wstring(meta.PageCount);
                if (!baseStr.empty()) return baseStr + L" (" + pageTag + L")";
                return pageTag;
            }
            if (!baseStr.empty()) return baseStr;
            return std::nullopt;
        }
        else if (key == L"File") {
            std::wstring rawPath = path.empty() ? meta.SourcePath : path;
            if (rawPath.empty()) return std::nullopt;
            std::wstring p = FileNavigator::GetPhysicalPath(rawPath);
            std::wstring fname = p.substr(p.find_last_of(L"\\/") + 1);
            std::wstring displayFname;
            if (maxFileW > 0.0f) {
                displayFname = renderer->MakeMiddleEllipsis(maxFileW, fname);
            } else {
                displayFname = fname;
            }
            if (const auto* pairedRaw = g_navigator.GetPairedRaw(FileNavigator::PathToImageID(rawPath))) {
                displayFname += L" (" + FileNavigator::PairedRawLabel(*pairedRaw) + L")";
            }
            // [QVX-SR] Append scale badge for super-resolved images
            if (meta.HasSr && meta.SrScale > 1.0f) {
                wchar_t srBadge[16];
                swprintf_s(srBadge, L" \u2605%.0fx", meta.SrScale);
                displayFname += srBadge;
            }
            return displayFname;
        }
        else if (key == L"Size") {
            if (meta.Format == L"ICO" && meta.IsIcoOverview && meta.PageCount > 1) {
                wchar_t sz[48];
                swprintf_s(sz, L"%u sizes", meta.PageCount);
                return std::wstring(sz);
            }
            const auto& editState = GetPaneContext(PaneSlot::Primary).editState;
            // [QVX-SR] Use super-resolution dimensions when available
            UINT displayW = (meta.HasSr && meta.SrWidth > 0) ? meta.SrWidth : meta.Width;
            UINT displayH = (meta.HasSr && meta.SrHeight > 0) ? meta.SrHeight : meta.Height;
            if (editState.HasCrop) {
                float cropScale = (meta.HasSr && meta.SrScale > 1.0f) ? meta.SrScale : 1.0f;
                displayW = (UINT)std::round((editState.CropRight - editState.CropLeft) * cropScale);
                displayH = (UINT)std::round((editState.CropBottom - editState.CropTop) * cropScale);
            } else {
                int baseExif = GetPaneContext(PaneSlot::Primary).view.ExifOrientation;
                int effExif = GetEffectiveExifOrientation(baseExif, editState);
                if (effExif >= 5 && effExif <= 8) {
                    std::swap(displayW, displayH);
                }
            }
            if (displayW > 0 && displayH > 0) {
                wchar_t sz[64];
                if (meta.HasSr && meta.SrScale > 1.0f) {
                    swprintf_s(sz, L"%u\u00d7%u \u2605%.0fx", displayW, displayH, meta.SrScale);
                } else {
                    swprintf_s(sz, L"%u\u00d7%u", displayW, displayH);
                }
                return sz;
            }
            return std::nullopt;
        }
        else if (key == L"Disk") {
            if (meta.FileSize > 0) {
                wchar_t sz[64];
                if (other != nullptr) {
                    swprintf_s(sz, L"%.2fMB", meta.FileSize / (1024.0 * 1024.0));
                } else {
                    UINT64 bytes = meta.FileSize;
                    if (bytes >= 1024 * 1024) {
                        swprintf_s(sz, L"%.2fMB", bytes / (1024.0 * 1024.0));
                    } else if (bytes >= 1024) {
                        swprintf_s(sz, L"%.2fKB", bytes / 1024.0);
                    } else {
                        swprintf_s(sz, L"%lluB", bytes);
                    }
                }
                return sz;
            }
            return std::nullopt;
        }
        else if (key == L"Rating") {
            // Only a rated photo takes up room in the compact strip; the
            // detailed panel is where an unrated one still shows its row.
            const std::wstring p = path.empty() ? meta.SourcePath : path;
            if (p.empty()) return std::nullopt;
            const auto rating = g_ratingStore.TryGet(FileNavigator::PathToImageID(p));
            if (!rating || rating->stars <= 0) return std::nullopt;
            const int starCount = std::clamp(rating->stars, 1, 5);
            wchar_t sz[16];
            swprintf_s(sz, L"%d\u2605", starCount);
            return std::wstring(sz);
        }
        else if (key == L"Format") {
            std::wstring fmtStr;
            if (!meta.FormatDetails.empty()) {
                std::wstring compactDetails = StripQualityFromFormatDetails(meta.FormatDetails);
                if (!compactDetails.empty()) {
                    fmtStr = L"[" + compactDetails + L"]";
                }
            }
            if (IsHdrLikeContent(meta)) {
                const std::wstring dynamicRange = BuildDynamicRangeLabel(meta);
                if (!dynamicRange.empty()) {
                    if (!fmtStr.empty()) fmtStr += L" ";
                    fmtStr += L"[" + dynamicRange + L"]";
                }
            }
            if (!fmtStr.empty()) {
                return fmtStr;
            }
            return std::nullopt;
        }
        else if (key == L"Sharp") {
            if (meta.HasSharpness) {
                wchar_t sz[64];
                swprintf_s(sz, L"S:%.0f", meta.Sharpness);
                return sz;
            }
            return std::nullopt;
        }
        else if (key == L"Ent") {
            if (meta.HasEntropy) {
                wchar_t sz[64];
                swprintf_s(sz, L"E:%.2f", meta.Entropy);
                return sz;
            }
            return std::nullopt;
        }
        else if (key == L"BPP") {
            if (meta.Width > 0 && meta.Height > 0 && meta.FileSize > 0) {
                double bppValue = (double)(meta.FileSize * 8) / ((double)meta.Width * meta.Height);
                wchar_t sz[64];
                swprintf_s(sz, L"%.2fbpp", bppValue);
                return sz;
            }
            return std::nullopt;
        }
        else if (key == L"Camera") {
            std::wstring camera = meta.Make;
            if (!meta.Model.empty()) {
                if (!camera.empty()) camera += L" ";
                camera += meta.Model;
            }
            if (!camera.empty()) return camera;
            return std::nullopt;
        }
        else if (key == L"Exp") {
            if (!meta.ISO.empty()) {
                std::wstring exp = L"ISO " + meta.ISO + L"  " + meta.Aperture + L"  " + meta.Shutter;
                if (!meta.ExposureBias.empty()) {
                    exp += L" " + meta.ExposureBias;
                }
                return exp;
            }
            return std::nullopt;
        }
        else if (key == L"Lens") {
            if (!meta.Lens.empty()) return meta.Lens;
            return std::nullopt;
        }
        else if (key == L"Focal") {
            if (!meta.Focal.empty()) return meta.Focal;
            return std::nullopt;
        }
        else if (key == L"Date") {
            if (!meta.Date.empty()) return meta.Date;
            return std::nullopt;
        }
        else if (key == L"Flash") {
            if (!meta.Flash.empty()) return meta.Flash;
            return std::nullopt;
        }
        else if (key == L"GPS") {
            if (meta.HasGPS) {
                wchar_t gpsBuf[64];
                swprintf_s(gpsBuf, L"GPS: %.5f, %.5f", meta.Latitude, meta.Longitude);
                return gpsBuf;
            }
            return std::nullopt;
        }
        else if (key == L"Profile") {
            std::wstring colorText = meta.ColorSpace;
            if (IsHdrLikeContent(meta) &&
                (colorText.empty() ||
                 colorText == L"sRGB" ||
                 colorText == L"Embedded Profile" ||
                 colorText == L"Uncalibrated")) {
                const wchar_t* primaries = QuickView::ToString(
                    meta.colorInfo.primaries != QuickView::ColorPrimaries::Unknown
                        ? meta.colorInfo.primaries
                        : meta.hdrMetadata.primaries);
                if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                    colorText = primaries;
                }
            }
            if (colorText.empty()) {
                const wchar_t* primaries = QuickView::ToString(meta.hdrMetadata.primaries);
                if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                    colorText = primaries;
                }
            }
            if (!colorText.empty()) {
                if (meta.HasEmbeddedColorProfile.has_value()) {
                    colorText += (*meta.HasEmbeddedColorProfile) ? L" [ICC]" : L" (Untagged)";
                }
                return colorText;
            }
            return std::nullopt;
        }
        else if (key == L"RAW") {
            if (g_navigator.GetPairedRaw(FileNavigator::PathToImageID(path)) != nullptr) {
                return L"RAW";
            }
            return std::nullopt;
        }
        else if (key == L"W.Bal") {
            if (!meta.WhiteBalance.empty()) return meta.WhiteBalance;
            return std::nullopt;
        }
        else if (key == L"Meter") {
            if (!meta.MeteringMode.empty()) return meta.MeteringMode;
            return std::nullopt;
        }
        else if (key == L"Prog") {
            if (!meta.ExposureProgram.empty()) return meta.ExposureProgram;
            return std::nullopt;
        }
        else if (key == L"Program") {
            if (!meta.Software.empty()) return meta.Software;
            return std::nullopt;
        }
        else if (key == L"HDR") {
            if (IsHdrLikeContent(meta)) {
                return BuildHdrSummary(meta);
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    static void QueryFilePosition(const std::wstring& path, int& outIndex, size_t& outCount) {
        outIndex = -1;
        outCount = 0;
        if (path.empty()) return;
        
        // 1. Check if the path is active in the primary navigator
        int idx = g_navigator.FindIndex(path);
        if (idx != -1) {
            outIndex = idx;
            outCount = g_navigator.Count();
            return;
        }
        
        // 2. Parse virtual path if it's within archive or multi-page virtual host
        if (FileNavigator::IsMultiPageVirtualPath(path)) {
            const std::wstring physical = FileNavigator::GetPhysicalPath(path);
            int pIdx = g_navigator.FindIndex(physical);
            if (pIdx != -1) {
                outIndex = pIdx;
                outCount = g_navigator.Count();
                return;
            }
        }
        std::wstring archivePath;
        size_t entryIndex = (size_t)-1;
        if (!FileNavigator::IsMultiPageVirtualPath(path) &&
            FileNavigator::ParseVirtualPath(path, archivePath, entryIndex)) {
            if (archivePath == g_navigator.m_archivePath) {
                outIndex = (int)entryIndex;
                outCount = g_navigator.Count();
            }
            return;
        }
        
        // 3. Scan directory (native Win32 FindFirstFileExW)
        const std::wstring diskPath = FileNavigator::IsMultiPageVirtualPath(path)
            ? FileNavigator::GetPhysicalPath(path) : path;
        if (!QuickView::IsExistingRegularFile(diskPath.c_str())) return;

        const std::wstring_view dir = QuickView::ParentPathView(path);
        if (dir.empty()) return;

        const std::wstring pattern = QuickView::JoinPath(dir, L"*");
        WIN32_FIND_DATAW ffd{};
        HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        std::vector<std::wstring> files;
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                const std::wstring_view name(ffd.cFileName);
                if (!QuickView::IsPlaylistImageExtension(QuickView::ExtensionOf(name))) continue;
                files.push_back(QuickView::JoinPath(dir, name));
            } while (FindNextFileW(hFind, &ffd));
            FindClose(hFind);
        }
        
        std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) {
            return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
        });
        
        auto it = std::find(files.begin(), files.end(), path);
        if (it != files.end()) {
            outIndex = (int)std::distance(files.begin(), it);
            outCount = files.size();
        }
    }
}

// ============================================================================
// Info Panel Functions (Migrated from main.cpp)
// ============================================================================

D2D1_SIZE_F UIRenderer::GetRequiredInfoPanelSize() const {
    const float s = GetInfoPanelScale();
    const_cast<UIRenderer*>(this)->EnsureTextFormats();

    if (g_runtime.ShowInfoPanel && g_runtime.InfoPanelExpanded) {
        const_cast<UIRenderer*>(this)->BuildInfoGrid();
        const std::vector<InfoRow>& rows = m_infoGrid;
        float width = 0.0f;
        const float baseWidth = (GRID_ICON_WIDTH + GRID_LABEL_WIDTH + GRID_PADDING) * s;
        for (const auto& row : rows) {
            float rowWidth = baseWidth + MeasureTextWidth(row.valueMain) + 16.0f * s;
            if (!row.valueSub.empty()) rowWidth += MeasureTextWidth(row.valueSub) + 16.0f * s;
            width = (std::max)(width, rowWidth);
        }
        width = (std::clamp)(width, 220.0f * s, 430.0f * s);
        float height = 26.0f * s + (float)rows.size() * GRID_ROW_HEIGHT * s + 14.0f * s;

        const std::wstring& allowedItems = g_runtime.ShowCompareInfo ? g_config.InfoPanelFullItemsCompare : g_config.InfoPanelFullItemsNormal;
        const bool showGPS = (allowedItems.find(L"GPS") != std::wstring::npos);
        if (g_currentMetadata.HasGPS && showGPS) height += 50.0f * s;
        if (!g_currentMetadata.HistL.empty() && allowedItems.find(L"Histogram") != std::wstring::npos) height += 100.0f * s;

        // Return required total window space
        // startX = 16 * s, startY = 32 * s
        // Add 32 padding for right/bottom margin + 152 to avoid window controls
        return D2D1::SizeF(16.0f * s + width + 32.0f * s + 152.0f * s, 32.0f * s + height + 32.0f * s);
    } else if (g_runtime.ShowInfoPanel && !g_runtime.InfoPanelExpanded) {
        std::wstring info = BuildCompactInfoText();
        float textW = m_panelFormat ? MeasureTextWidth(info) : 400.0f;
        // Padding(16) + text + Gap(6) + ExpandBtn(24) + Gap(4) + CloseBtn(24) + RightPad(32) + WindowControls(152)
        float totalW = textW + 106.0f * s + 152.0f * s;
        return D2D1::SizeF(totalW, 45.0f * s);
    }

    return D2D1::SizeF(0, 0);
}

std::wstring UIRenderer::BuildCompactInfoText(float maxFileW) const {
    int currentZoom = GetCurrentZoomPercent();
    bool hasHistR = !g_currentMetadata.HistR.empty();
    
    uint64_t stateHash = 0;
    CombineHash(stateHash, currentZoom);
    CombineHash(stateHash, g_imagePath);
    CombineHash(stateHash, g_navigator.Index());
    CombineHash(stateHash, g_navigator.Count());
    CombineHash(stateHash, g_navigator.IsBookModeActive());
    CombineHash(stateHash, g_currentMetadata.CurrentPage);
    CombineHash(stateHash, g_currentMetadata.PageCount);
    CombineHash(stateHash, g_currentMetadata.IsIcoOverview);
    CombineHash(stateHash, g_currentMetadata.IcoFrameSummary);
    CombineHash(stateHash, g_navigator.HasPairedRaw(FileNavigator::PathToImageID(g_imagePath)));
    CombineHash(stateHash, g_config.InfoPanelLiteItemsNormal);
    // [Ratings] Same reason as the full panel: the read lands asynchronously,
    // so it must be part of the cache key or the strip would never update.
    if (const auto rating = g_ratingStore.TryGet(FileNavigator::PathToImageID(g_imagePath))) {
        CombineHash(stateHash, rating->stars);
    } else {
        CombineHash(stateHash, -1);
    }
    CombineHash(stateHash, maxFileW);
    CombineHash(stateHash, g_currentMetadata.Width);
    CombineHash(stateHash, g_currentMetadata.Height);
    CombineHash(stateHash, g_currentMetadata.FileSize);
    CombineHash(stateHash, g_currentMetadata.Date);
    CombineHash(stateHash, g_currentMetadata.Make);
    CombineHash(stateHash, g_currentMetadata.Model);
    CombineHash(stateHash, g_currentMetadata.Software);
    CombineHash(stateHash, g_currentMetadata.ColorSpace);
    CombineHash(stateHash, g_currentMetadata.IsFullMetadataLoaded);
    CombineHash(stateHash, g_currentMetadata.HasSharpness);
    CombineHash(stateHash, g_currentMetadata.HasEntropy);
    CombineHash(stateHash, hasHistR);
    CombineHash(stateHash, g_currentMetadata.HasSr);
    if (g_currentMetadata.HasSr) {
        CombineHash(stateHash, g_currentMetadata.SrWidth);
        CombineHash(stateHash, g_currentMetadata.SrHeight);
        CombineHash(stateHash, g_currentMetadata.SrScale);
    }
    const auto& editState = GetPaneContext(PaneSlot::Primary).editState;
    CombineHash(stateHash, editState.HasCrop);
    if (editState.HasCrop) {
        CombineHash(stateHash, (int)(editState.CropRight - editState.CropLeft));
        CombineHash(stateHash, (int)(editState.CropBottom - editState.CropTop));
    }

    if (m_lastCompactInfoStateHash == stateHash && !m_lastCompactInfoText.empty()) {
        return m_lastCompactInfoText;
    }
    
    std::vector<std::wstring> items = SplitString(g_config.InfoPanelLiteItemsNormal, L',');
    std::vector<std::wstring> parts;
    for (const auto& itemKey : items) {
        auto valOpt = FormatLiteField(itemKey, g_currentMetadata, g_imagePath, nullptr, m_uiScale, const_cast<UIRenderer*>(this), maxFileW);
        if (valOpt.has_value()) {
            parts.push_back(*valOpt);
        }
    }
    std::wstring info;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            info += g_config.InfoPanelLiteSeparator;
        }
        info += parts[i];
    }
    
    if (!info.empty() && info.back() == L' ' && info.length() >= 3) {
        info = info.substr(0, info.length() - 3);
    }
    
    const_cast<UIRenderer*>(this)->m_lastCompactInfoStateHash = stateHash;
    const_cast<UIRenderer*>(this)->m_lastCompactInfoText = info;
    
    return info;
}

/*
static std::wstring FormatBytesWithCommas(UINT64 bytes) {
    std::wstring num = std::to_wstring(bytes);
    std::wstring result;
    int count = 0;
    for (auto it = num.rbegin(); it != num.rend(); ++it) {
        if (count > 0 && count % 3 == 0) result = L',' + result;
        result = *it + result;
        count++;
    }
    return result + L" B";
}
*/

 
UIRenderer::TooltipInfo UIRenderer::GetTooltipInfo(std::wstring_view label) const {
    if (label == L"Sharp") return { AppStrings::g.HUD_Tip_Sharp_Desc, AppStrings::g.HUD_Tip_Sharp_High, AppStrings::g.HUD_Tip_Sharp_Low, AppStrings::g.HUD_Tip_Sharp_Ref };
    if (label == L"Ent") return { AppStrings::g.HUD_Tip_Ent_Desc, AppStrings::g.HUD_Tip_Ent_High, AppStrings::g.HUD_Tip_Ent_Low, AppStrings::g.HUD_Tip_Ent_Ref };
    if (label == L"BPP") return { AppStrings::g.HUD_Tip_BPP_Desc, AppStrings::g.HUD_Tip_BPP_High, AppStrings::g.HUD_Tip_BPP_Low, AppStrings::g.HUD_Tip_BPP_Ref };
    if (label == L"File") return { L"Internal Filename", L"Source path of comparison image", L"N/A", L"N/A" };
    return { L"", L"", L"", L"" };
}

static void PushInfoRow(std::vector<InfoRow>& rows,
                        const wchar_t* icon,
                        const wchar_t* label,
                        std::wstring_view valueMain,
                        std::wstring_view valueSub = {},
                        std::wstring_view fullText = {},
                        TruncateMode mode = TruncateMode::None,
                        bool isClickable = false) {
    InfoRow row;
    row.icon = icon;
    row.label = label;
    row.valueMain.assign(valueMain);
    row.valueSub.assign(valueSub);
    row.fullText.assign(fullText);
    row.mode = mode;
    row.isClickable = isClickable;
    rows.push_back(std::move(row));
}

static bool HasCsvToken(std::wstring_view csv, std::wstring_view token) noexcept {
    size_t pos = 0;
    while (pos <= csv.size()) {
        const size_t comma = csv.find(L',', pos);
        const std::wstring_view part = (comma == std::wstring_view::npos) ? csv.substr(pos) : csv.substr(pos, comma - pos);
        if (part == token) return true;
        if (comma == std::wstring_view::npos) break;
        pos = comma + 1;
    }
    return false;
}

std::vector<InfoRow> UIRenderer::BuildGridRows(const CImageLoader::ImageMetadata& metadata, const std::wstring& imagePath, bool showAdvanced, int positionIndex, size_t positionTotal) const {
    std::vector<InfoRow> rows;
    if (imagePath.empty()) return rows;
    rows.reserve(24);

    const std::wstring& allowedItems = g_runtime.ShowCompareInfo ? g_config.InfoPanelFullItemsCompare : g_config.InfoPanelFullItemsNormal;

    // Row 1: Filename
    std::wstring displayPath = imagePath;
    if ((imagePath == L"Left" || imagePath == L"Right") && !metadata.SourcePath.empty()) {
        displayPath = metadata.SourcePath;
    }
    const std::wstring cleanPath = FileNavigator::GetPhysicalPath(displayPath);
    std::wstring filename = cleanPath.substr(cleanPath.find_last_of(L"\\/") + 1);
    // [QVX-SR] Append scale badge for super-resolved images
    if (metadata.HasSr && metadata.SrScale > 1.0f) {
        wchar_t srBadge[16];
        swprintf_s(srBadge, L" \u2605%.0fx", metadata.SrScale);
        filename += srBadge;
    }
    PushInfoRow(rows, L"\U0001F4C4", L"File", filename, {}, filename, TruncateMode::MiddleEllipsis, true);

    // Position: Folder or Multi-Page progress (e.g. 33/999) (Disabled in compare mode via showAdvanced flag)
    if (!showAdvanced) {
        std::wstring posMain;
        if (positionIndex >= 0 && positionTotal > 0) {
            wchar_t progBuf[64];
            swprintf_s(progBuf, L"%d/%zu", positionIndex + 1, positionTotal);
            posMain = progBuf;
        } else if (g_navigator.Count() > 0) {
            wchar_t progBuf[64];
            swprintf_s(progBuf, L"%d/%zu", g_navigator.Index() + 1, g_navigator.Count());
            posMain = progBuf;
        }
        if (!posMain.empty()) {
            std::wstring posSub;
            std::wstring posFull;
            if (g_navigator.IsBookModeActive()) {
                posSub = L"Multi-Page";
                if (metadata.Format == L"ICO" && !metadata.IcoFrameSummary.empty()) {
                    posFull = metadata.IcoFrameSummary;
                }
            } else if (metadata.Format == L"ICO" && metadata.PageCount > 1) {
                wchar_t subBuf[64];
                if (metadata.IsIcoOverview) {
                    swprintf_s(subBuf, L"All \u00B7 %u sizes", metadata.PageCount);
                } else {
                    swprintf_s(subBuf, L"P%u/%u", metadata.CurrentPage + 1, metadata.PageCount);
                }
                posSub = subBuf;
                posFull = metadata.IcoFrameSummary;
            } else if (metadata.PageCount > 1) {
                wchar_t subBuf[48];
                swprintf_s(subBuf, L"P%u/%u", metadata.CurrentPage + 1, metadata.PageCount);
                posSub = subBuf;
            }
            PushInfoRow(rows, L"\U0001F4C1", L"Position", posMain, posSub, posFull,
                        posFull.empty() ? TruncateMode::None : TruncateMode::EndEllipsis);
        }
    }
    
    // [Ratings] Star rating, read off the decode pipeline by RatingStore; the
    // row only appears once that background read has landed. Icon: glowing
    // star is taken by HDR, so the plain star (U+2B50) marks this row.
    // Shown as soon as the read has landed, unrated included, so that enabling
    // the item does not make the row appear and vanish from photo to photo.
    if (const auto rating = g_ratingStore.TryGet(FileNavigator::PathToImageID(imagePath))) {
        static constexpr std::wstring_view FIVE_STAR_BARS[] = {
            L"\u2606\u2606\u2606\u2606\u2606",
            L"\u2605\u2606\u2606\u2606\u2606",
            L"\u2605\u2605\u2606\u2606\u2606",
            L"\u2605\u2605\u2605\u2606\u2606",
            L"\u2605\u2605\u2605\u2605\u2606",
            L"\u2605\u2605\u2605\u2605\u2605"
        };
        const int starCount = std::clamp(rating->stars, 0, 5);
        const std::wstring_view stars = FIVE_STAR_BARS[starCount];

        // The hot path stays silent about a disagreement between the two files
        // of a pair; the full panel is where it is spelled out.
        std::wstring detail;
        if (rating->conflict) {
            std::wstring_view ext = QuickView::ExtensionOf(imagePath);
            if (!ext.empty() && ext.front() == L'.') ext.remove_prefix(1);
            wchar_t detBuf[64];
            swprintf_s(detBuf, L"(sidecar; %.*s has %d)", static_cast<int>(ext.size()), ext.data(), rating->otherStars);
            detail = detBuf;
        }
        std::wstring full(stars);
        if (!detail.empty()) {
            full += L" ";
            full += detail;
        }
        PushInfoRow(rows, L"\u2B50", L"Rating", stars, detail, full);
    }

    // [RAW+JPEG Pairing] Hidden RAW sibling of this photo. Icon: link
    // (U+1F517) = "file paired with this photo"; the film-frames icon is
    // already taken by the Format row.
    if (const auto* pairedRaw = g_navigator.GetPairedRaw(FileNavigator::PathToImageID(imagePath))) {
        std::wstring rawName = pairedRaw->path.substr(pairedRaw->path.find_last_of(L"\\/") + 1);
        wchar_t rawSizeBuf[32] = L"";
        if (pairedRaw->size >= 1024 * 1024) {
            swprintf_s(rawSizeBuf, L"%.2f MB", pairedRaw->size / (1024.0 * 1024.0));
        } else if (pairedRaw->size > 0) {
            swprintf_s(rawSizeBuf, L"%I64u KB", pairedRaw->size / 1024);
        }
        PushInfoRow(rows, L"\U0001F517", L"RAW", rawName, rawSizeBuf, rawName, TruncateMode::MiddleEllipsis);
    } else if (std::wstring rendered = g_navigator.GetResolvedPath(imagePath); rendered != imagePath) {
        std::wstring rname = rendered.substr(rendered.find_last_of(L"\\/") + 1);
        const wchar_t* rlabel = L"Pair";
        std::wstring_view rext = QuickView::ExtensionOf(rendered);
        if (!rext.empty()) {
            rext.remove_prefix(1);
            if (_wcsnicmp(rext.data(), L"jpg", rext.length()) == 0 || _wcsnicmp(rext.data(), L"jpeg", rext.length()) == 0) rlabel = L"JPG";
            else if (_wcsnicmp(rext.data(), L"png", rext.length()) == 0) rlabel = L"PNG";
            else if (_wcsnicmp(rext.data(), L"webp", rext.length()) == 0) rlabel = L"WEBP";
            else if (_wcsnicmp(rext.data(), L"bmp", rext.length()) == 0) rlabel = L"BMP";
            else if (_wcsnicmp(rext.data(), L"gif", rext.length()) == 0) rlabel = L"GIF";
            else if (_wcsnicmp(rext.data(), L"tif", rext.length()) == 0 || _wcsnicmp(rext.data(), L"tiff", rext.length()) == 0) rlabel = L"TIFF";
            else {
                thread_local static wchar_t s_extCache[16];
                size_t len = (std::min)(rext.length(), (size_t)14);
                for (size_t i = 0; i < len; ++i) s_extCache[i] = (wchar_t)std::towupper(rext[i]);
                s_extCache[len] = L'\0';
                rlabel = s_extCache;
            }
        }
        const int ridx = g_navigator.FindIndex(rendered);
        wchar_t rSizeBuf[32] = L"";
        uintmax_t rsize = g_navigator.GetFileSize(ridx);
        if (rsize == 0 && !rendered.empty()) {
            rsize = QuickView::QueryFileSize(rendered.c_str());
        }
        if (rsize >= 1024 * 1024) {
            swprintf_s(rSizeBuf, L"%.2f MB", rsize / (1024.0 * 1024.0));
        } else if (rsize > 0) {
            swprintf_s(rSizeBuf, L"%.2f KB", rsize / 1024.0);
        }
        std::wstring rawPairMain = std::wstring(L"[") + rlabel + L"] " + rname;
        PushInfoRow(rows, L"\U0001F517", L"RAW", rawPairMain, rSizeBuf, rawPairMain, TruncateMode::MiddleEllipsis);
    }

    // Row 2: Dimensions + Megapixels
    const auto& pane = (showAdvanced && imagePath == GetPaneContext(PaneSlot::Left).path)
                       ? GetPaneContext(PaneSlot::Left)
                       : GetPaneContext(PaneSlot::Primary);
    const auto& editState = pane.editState;
    // [QVX-SR] Use super-resolution dimensions when available
    UINT displayW = (metadata.HasSr && metadata.SrWidth > 0) ? metadata.SrWidth : metadata.Width;
    UINT displayH = (metadata.HasSr && metadata.SrHeight > 0) ? metadata.SrHeight : metadata.Height;
    if (editState.HasCrop) {
        float cropScale = (metadata.HasSr && metadata.SrScale > 1.0f) ? metadata.SrScale : 1.0f;
        displayW = (UINT)std::round((editState.CropRight - editState.CropLeft) * cropScale);
        displayH = (UINT)std::round((editState.CropBottom - editState.CropTop) * cropScale);
    } else {
        int baseExif = pane.view.ExifOrientation;
        int effExif = GetEffectiveExifOrientation(baseExif, editState);
        if (effExif >= 5 && effExif <= 8) {
            std::swap(displayW, displayH);
        }
    }
    if (metadata.Format == L"ICO" && metadata.IsIcoOverview && metadata.PageCount > 1) {
        wchar_t szCount[48];
        swprintf_s(szCount, L"%u sizes", metadata.PageCount);
        PushInfoRow(rows, L"\U0001F4D0", L"Size", szCount, {}, metadata.IcoFrameSummary, TruncateMode::EndEllipsis);
    } else if (displayW > 0 && displayH > 0) {
        UINT64 totalPixels = (UINT64)displayW * displayH;
        double megapixels = totalPixels / 1000000.0;
        wchar_t dimBuf[64];
        swprintf_s(dimBuf, L"%u\u00d7%u", displayW, displayH);
        wchar_t mpBuf[48];
        if (metadata.HasSr && metadata.SrScale > 1.0f) {
            swprintf_s(mpBuf, L"(%.1fMP) SR %.0fx", megapixels, metadata.SrScale);
        } else {
            swprintf_s(mpBuf, L"(%.1fMP)@%d%%", megapixels, GetCurrentZoomPercent());
        }
        PushInfoRow(rows, L"\U0001F4D0", L"Size", dimBuf, mpBuf);
    }

    // Row 3: File Size
    if (metadata.FileSize > 0) {
        UINT64 bytes = metadata.FileSize;
        wchar_t sizeBuf[32];
        if (bytes >= 1024 * 1024) {
            swprintf_s(sizeBuf, L"%.2f MB", bytes / (1024.0 * 1024.0));
        } else if (bytes >= 1024) {
            swprintf_s(sizeBuf, L"%.2f KB", bytes / 1024.0);
        } else {
            swprintf_s(sizeBuf, L"%llu B", bytes);
        }
        PushInfoRow(rows, L"\U0001F4BE", L"Disk", sizeBuf);
    }

    if (!metadata.Date.empty()) {
        PushInfoRow(rows, L"\U0001F4C5", L"Date", metadata.Date, {}, {}, TruncateMode::EndEllipsis);
    }

    if (!metadata.Make.empty() || !metadata.Model.empty()) {
        std::wstring camera = metadata.Make;
        if (!metadata.Model.empty()) {
            if (!camera.empty()) camera += L" ";
            camera += metadata.Model;
        }
        PushInfoRow(rows, L"\U0001F4F7", L"Camera", camera, {}, camera, TruncateMode::EndEllipsis);
    }

    if (!metadata.ISO.empty() || !metadata.Aperture.empty() || !metadata.Shutter.empty()) {
        std::wstring exp;
        auto appendExp = [&](const std::wstring& part) {
            if (part.empty()) return;
            if (!exp.empty()) exp += L"  ";
            exp += part;
        };
        if (!metadata.ISO.empty()) {
            appendExp(L"ISO " + metadata.ISO);
        }
        appendExp(metadata.Aperture);
        appendExp(metadata.Shutter);
        PushInfoRow(rows, L"\U000026A1", L"Exp", exp, metadata.ExposureBias,
                    metadata.ExposureBias.empty() ? exp : (exp + L" " + metadata.ExposureBias),
                    TruncateMode::EndEllipsis);
    }

    if (!metadata.Lens.empty()) {
        PushInfoRow(rows, L"\U0001F52D", L"Lens", metadata.Lens, {}, metadata.Lens, TruncateMode::EndEllipsis);
    }

    if (!metadata.Focal.empty()) {
        std::wstring_view focalSub;
        if (!metadata.Focal35mm.empty() && !metadata.Focal.contains(metadata.Focal35mm)) {
            focalSub = metadata.Focal35mm;
        }
        PushInfoRow(rows, L"\U0001F3AF", L"Focal", metadata.Focal, focalSub);
    }

    {
        std::wstring colorText = metadata.ColorSpace;
        const bool hdrLikeContent = IsHdrLikeContent(metadata);
        if (hdrLikeContent &&
            (colorText.empty() ||
             colorText == L"sRGB" ||
             colorText == L"Embedded Profile" ||
             colorText == L"Uncalibrated")) {
            const wchar_t* primaries = QuickView::ToString(
                metadata.colorInfo.primaries != QuickView::ColorPrimaries::Unknown
                    ? metadata.colorInfo.primaries
                    : metadata.hdrMetadata.primaries);
            if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                colorText = primaries;
            }
        }
        if (colorText.empty()) {
            const wchar_t* primaries = QuickView::ToString(metadata.hdrMetadata.primaries);
            if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                colorText = primaries;
            }
        }
        if (!colorText.empty()) {
            // Suffix: determined solely by HasEmbeddedColorProfile state
            if (metadata.HasEmbeddedColorProfile.has_value()) {
                colorText += (*metadata.HasEmbeddedColorProfile) ? L" [ICC]" : L" (Untagged)";
            }
            PushInfoRow(rows, L"\U0001F3A8", L"Profile", colorText);
        }
    }

    if (IsHdrLikeContent(metadata)) {
        const std::wstring hdrSummary = BuildHdrSummary(metadata);
        const std::wstring hdrDetailTooltip = BuildHdrDetail(metadata.hdrMetadata);
        
        // Very minimal detail for the summary line: Only show GainMap Alt stops if present
        std::wstring hdrSummaryDetail; 
        if (metadata.hdrMetadata.hasGainMap) {
            const std::wstring altStops = FormatHdrStops(metadata.hdrMetadata.gainMapAlternateHeadroom);
            if (!altStops.empty()) hdrSummaryDetail = L"Alt " + altStops;
        }

        if (!hdrSummary.empty() || !hdrDetailTooltip.empty()) {
            PushInfoRow(rows, L"\U0001F31F", L"HDR",
                hdrSummary.empty() ? std::wstring_view(L"Metadata") : std::wstring_view(hdrSummary),
                g_runtime.ShowHdrDetailsExpanded ? std::wstring_view{} : std::wstring_view(hdrSummaryDetail),
                hdrSummary + (hdrDetailTooltip.empty() ? L"" : L"\n" + hdrDetailTooltip),
                TruncateMode::EndEllipsis);
        }
        PushInfoRow(rows, L"\U0001F9EA", L"HDR Pro",
            g_runtime.ShowHdrDetailsExpanded ? L"Hide professional details" : L"Show professional details",
            g_runtime.ShowHdrDetailsExpanded ? L"\u25BE" : L"\u25B8",
            {}, TruncateMode::EndEllipsis, true);

        if (g_runtime.ShowHdrDetailsExpanded) {
            const auto& displayState = m_compEngine->GetDisplayColorState();
            const int bitDepth = ExtractNominalBitDepth(metadata);

            PushInfoRow(rows, L"\U0001F4CC", L"D.Range", BuildDynamicRangeLabel(metadata), {}, {}, TruncateMode::EndEllipsis);
            if (bitDepth > 0) {
                wchar_t bitBuf[48];
                const bool isFloatFormat = (metadata.FormatDetails.find(L"EXR") != std::wstring::npos ||
                                            metadata.FormatDetails.find(L"Radiance") != std::wstring::npos ||
                                            metadata.FormatDetails.find(L"Float") != std::wstring::npos ||
                                            metadata.FormatDetails.find(L"RAW") != std::wstring::npos ||
                                            metadata.FormatDetails.find(L"DDS") != std::wstring::npos);
                swprintf_s(bitBuf, (metadata.colorInfo.IsSceneLinear() && isFloatFormat) ? L"%d-bit Float" : L"%d-bit", bitDepth);
                PushInfoRow(rows, L"\U0001F522", L"BitDepth", bitBuf);
            }
            const QuickView::TransferFunction effectiveTransfer =
                metadata.hdrMetadata.transfer != QuickView::TransferFunction::Unknown
                    ? metadata.hdrMetadata.transfer
                    : metadata.colorInfo.transfer;
            PushInfoRow(rows, L"\U0001F4A0", L"Transfer", QuickView::ToString(effectiveTransfer));
            if (metadata.ColorSpace.empty()) {
                const wchar_t* primaries = QuickView::ToString(metadata.hdrMetadata.primaries);
                if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                    PushInfoRow(rows, L"\U0001F308", L"Gamut", primaries);
                }
            }
            if (metadata.hdrMetadata.maxCLLNits > 0.0f) {
                PushInfoRow(rows, L"\U00002600", L"MaxCLL", FormatHdrNits(metadata.hdrMetadata.maxCLLNits));
            }
            if (metadata.hdrMetadata.maxFALLNits > 0.0f) {
                PushInfoRow(rows, L"\U0001F525", L"MaxFALL", FormatHdrNits(metadata.hdrMetadata.maxFALLNits));
            }
            const std::wstring mastering = BuildMasteringDisplayLabel(metadata.hdrMetadata);
            if (!mastering.empty()) {
                PushInfoRow(rows, L"\U0001F5A5", L"Mastering", mastering, {}, mastering, TruncateMode::EndEllipsis);
            }
            PushInfoRow(rows, L"\U0001F6E0", L"Pipeline", BuildRenderPathLabel(metadata, displayState), {}, {}, TruncateMode::EndEllipsis);
            if (metadata.MeasuredPeakNits > 0.0f) {
                PushInfoRow(rows, L"\U00002600", L"ImagePeak", FormatHdrNits(metadata.MeasuredPeakNits), {}, L"Max content luminance detected by SIMD scan");
            }
            PushInfoRow(rows, L"\U0001F4A1", L"Display", BuildDisplayHeadroomLabel(displayState), {}, {}, TruncateMode::EndEllipsis);

            if (metadata.hdrMetadata.hasGainMap) {
                PushInfoRow(rows, L"\U0001F5BC", L"Base", L"SDR Base Layer", {}, {}, TruncateMode::EndEllipsis);
                PushInfoRow(rows, L"\U0001F4C8", L"GainMap", L"Present (ISO 21496-1)", metadata.hdrMetadata.gainMapApplied ? L"Applied" : L"Detected", {}, TruncateMode::EndEllipsis);
                const std::wstring gainRatio = BuildGainRatioLabel(metadata.hdrMetadata);
                if (!gainRatio.empty()) {
                    PushInfoRow(rows, L"\U00002696", L"GainRatio", gainRatio, {}, gainRatio, TruncateMode::EndEllipsis);
                }
                const std::wstring gainWeight = BuildGainBlendWeightLabel(metadata.hdrMetadata, displayState);
                if (!gainWeight.empty()) {
                    PushInfoRow(rows, L"\U0001F500", L"Blend", gainWeight, {}, gainWeight, TruncateMode::EndEllipsis);
                }
            }
        }
    }

    // Restore Missing EXIF Rows for Info Panel
    if (!metadata.Flash.empty()) {
        PushInfoRow(rows, L"\U0001F4A1", L"Flash", metadata.Flash);
    }
    if (!metadata.WhiteBalance.empty()) {
        PushInfoRow(rows, L"\U0001F321", L"W.Bal", metadata.WhiteBalance);
    }
    if (!metadata.MeteringMode.empty()) {
        PushInfoRow(rows, L"\U000025CE", L"Meter", metadata.MeteringMode);
    }
    if (!metadata.ExposureProgram.empty()) {
        PushInfoRow(rows, L"\U0001F4CA", L"Prog", metadata.ExposureProgram, {}, metadata.ExposureProgram, TruncateMode::EndEllipsis);
    }
    if (!metadata.Software.empty()) {
        PushInfoRow(rows, L"\U0001F4BB", L"Program", metadata.Software, {}, metadata.Software, TruncateMode::EndEllipsis);
    }

	    if (!metadata.Format.empty() || !metadata.FormatDetails.empty()) {
	        std::wstring formatText = metadata.Format.empty() ? L"Image" : metadata.Format;
	        std::wstring formatTokens;

	        int chromaRank = -1;
	        std::wstring chroma = ExtractChroma(metadata.FormatDetails, chromaRank);
	        std::wstring bitDepth = ExtractBitDepth(metadata.FormatDetails);
	        std::wstring quality = ExtractQualityEstimate(metadata.FormatDetails);
	        std::wstring formatFlags = BuildFormatFlagsSummary(metadata.FormatDetails);

	        AppendFormatToken(formatTokens, bitDepth == L"-" ? L"" : bitDepth);
	        AppendFormatToken(formatTokens, chroma == L"-" ? L"" : chroma);
	        AppendFormatToken(formatTokens, quality == L"-" ? L"" : quality);
	        AppendFormatToken(formatTokens, formatFlags);

	        if (formatTokens.empty() && !metadata.FormatDetails.empty() && metadata.FormatDetails != metadata.Format) {
	            formatTokens = metadata.FormatDetails;
	        }

	        AppendFormatToken(formatText, formatTokens);
	        PushInfoRow(rows, L"\U0001F39E", L"Format", formatText, {}, metadata.FormatDetails, TruncateMode::EndEllipsis);
	    }

    // Advanced Metrics at the very bottom
    if (metadata.HasSharpness) {
        wchar_t buf[32]; swprintf_s(buf, L"%.0f", metadata.Sharpness);
        PushInfoRow(rows, L"\U0001F3AF", L"Sharp", buf);
    }
    if (metadata.HasEntropy) {
        wchar_t buf[32]; swprintf_s(buf, L"%.2f", metadata.Entropy);
        PushInfoRow(rows, L"\U0001F4CA", L"Ent", buf);
    }
    
    // BPP (Bits Per Pixel)
    if (metadata.Width > 0 && metadata.Height > 0 && metadata.FileSize > 0) {
        double bpp = (double)(metadata.FileSize * 8) / ((double)metadata.Width * metadata.Height);
        wchar_t bppBuf[32]; swprintf_s(bppBuf, L"%.2f bpp", bpp);
        PushInfoRow(rows, L"\U0001F4C8", L"BPP", bppBuf);
    }

    // Add extra tooltips based on label
    for (auto& row : rows) {
        TooltipInfo info = row.label ? GetTooltipInfo(row.label) : TooltipInfo{ L"", L"", L"", L"" };
        if (!info.description.empty()) {
            const std::wstring helpText = BuildTooltipHelpText(
                info.description,
                info.highMeaning,
                info.lowMeaning,
                info.reference);
            if (row.fullText.empty()) {
                row.fullText = std::wstring(row.label ? row.label : L"") + L": " + row.valueMain;
                if (!row.valueSub.empty()) row.fullText += L" " + row.valueSub;
            }
            row.fullText += L"\n\n";
            row.fullText += helpText;
        }
    }

    
    auto isHdrItem = [](const wchar_t* lbl) {
        if (!lbl) return false;
        static constexpr const wchar_t* hdrItems[] = {
            L"HDR Pro", L"D.Range", L"BitDepth", L"Transfer", L"Gamut", L"MaxCLL",
            L"MaxFALL", L"Mastering", L"Pipeline", L"ImagePeak", L"Display",
            L"Base", L"GainMap", L"GainRatio", L"Blend"
        };
        for (const auto* h : hdrItems) {
            if (wcscmp(lbl, h) == 0) return true;
        }
        return false;
    };

    rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const InfoRow& r) {
        if (isHdrItem(r.label)) {
            return !HasCsvToken(allowedItems, L"HDR");
        }
        return !r.label || !HasCsvToken(allowedItems, r.label);
    }), rows.end());

    return rows;
}

namespace {
    static bool IsHdrLikeContent(const CImageLoader::ImageMetadata& metadata) {
        return metadata.hdrMetadata.hasGainMap ||
               metadata.colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr ||
               metadata.colorInfo.IsSceneLinear() ||
               (metadata.hdrMetadata.isHdr && metadata.hdrMetadata.isValid);
    }

    static std::wstring FormatHdrNits(float nits) {
        if (!(nits > 0.0f)) return L"";
        wchar_t buf[32];
        swprintf_s(buf, (nits >= 1000.0f || floorf(nits) == nits) ? L"%.0f nits" : L"%.1f nits", nits);
        return buf;
    }

    static std::wstring FormatHdrStops(float stops) {
        if (!(stops > 0.0f)) return L"";
        wchar_t buf[32];
        swprintf_s(buf, L"%+.2f st", stops);
        return buf;
    }

    static std::wstring FormatHdrRatio(float ratio) {
        if (!(ratio > 0.0f)) return L"";
        wchar_t buf[32];
        swprintf_s(buf, L"%.2fx", ratio);
        return buf;
    }

    static int ExtractNominalBitDepth(const CImageLoader::ImageMetadata& metadata) {
        if (metadata.colorInfo.nominalBitDepth > 0) return metadata.colorInfo.nominalBitDepth;

        const size_t bitPos = metadata.FormatDetails.find(L"-bit");
        if (bitPos != std::wstring::npos) {
            size_t start = bitPos;
            while (start > 0 && iswdigit(metadata.FormatDetails[start - 1])) {
                --start;
            }
            if (start < bitPos) {
                return _wtoi(metadata.FormatDetails.substr(start, bitPos - start).c_str());
            }
        }
        return 0;
    }

    static std::wstring BuildDynamicRangeLabel(const CImageLoader::ImageMetadata& metadata) {
        const auto& hdr = metadata.hdrMetadata;
        if (metadata.FormatDetails.find(L"Ultra HDR") != std::wstring::npos || hdr.hasGainMap) {
            return L"Ultra HDR (Gain Map)";
        }
        if (hdr.transfer == QuickView::TransferFunction::PQ) return L"HDR10 (PQ)";
        if (hdr.transfer == QuickView::TransferFunction::HLG) return L"HLG";
        if (metadata.colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr) {
            return L"HDR";
        }
        if (metadata.colorInfo.IsSceneLinear()) {
            return L"HDR (Linear)";
        }
        return L"SDR";
    }

    static std::wstring BuildRenderPathLabel(const CImageLoader::ImageMetadata& metadata,
                                             const QuickView::DisplayColorState& displayState) {
        const bool hdrContent = IsHdrLikeContent(metadata);
        if (hdrContent) {
            if (displayState.advancedColorActive && g_config.IsAdvancedColorEnabled(displayState.advancedColorActive)) {
                return L"[HDR Direct] DirectComposition scRGB (FP16)";
            }
            return L"[SDR Fallback] GPU Tone Mapped to SDR";
        }
        return L"[SDR Native] D2D Color Management";
    }

    static float ResolveDisplayPeakNitsForLabel(const QuickView::DisplayColorState& displayState) {
        const float sdrWhite = displayState.sdrWhiteLevelNits > 0.0f ? displayState.sdrWhiteLevelNits : 80.0f;
        if (g_config.HdrPeakNitsOverride > 0.0f) {
            return g_config.HdrPeakNitsOverride;
        }
        if (displayState.maxLuminanceNits > 0.0f) {
            return displayState.maxLuminanceNits;
        }
        return sdrWhite;
    }

    static std::wstring BuildDisplayHeadroomLabel(const QuickView::DisplayColorState& displayState) {
        const float sdrWhite = displayState.sdrWhiteLevelNits > 0.0f ? displayState.sdrWhiteLevelNits : 80.0f;
        const float peak = ResolveDisplayPeakNitsForLabel(displayState);
        const float full = displayState.maxFullFrameLuminanceNits > 0.0f
            ? displayState.maxFullFrameLuminanceNits
            : peak;

        std::wstring peakSuffix = L"";
        if (g_config.HdrPeakNitsOverride > 0.0f) {
            peakSuffix = L" (Override)";
        } else if (displayState.advancedColorActive && displayState.maxLuminanceNits > 0.0f && displayState.maxLuminanceNits < 400.0f) {
            peakSuffix = L" (EDID Fix)";
        }

        std::wstring label = FormatHdrRatio(peak / sdrWhite);
        if (!label.empty()) label += L" ";
        wchar_t buf[128];
        swprintf_s(buf, L"(%.0f SDR / %.0f Max / %.0f Full)", sdrWhite, peak, full);
        label += buf;
        label += peakSuffix;
        return label;
    }

    static std::wstring BuildMasteringDisplayLabel(const QuickView::HdrStaticMetadata& hdr) {
        if (!(hdr.masteringMinNits > 0.0f) && !(hdr.masteringMaxNits > 0.0f)) return L"";
        std::wstring label;
        if (hdr.masteringMinNits > 0.0f) {
            label += L"Min ";
            label += FormatHdrNits(hdr.masteringMinNits);
        }
        if (hdr.masteringMaxNits > 0.0f) {
            if (!label.empty()) label += L", ";
            label += L"Max ";
            label += FormatHdrNits(hdr.masteringMaxNits);
        }
        return label;
    }

    static std::wstring BuildGainRatioLabel(const QuickView::HdrStaticMetadata& hdr) {
        if (!hdr.hasGainMap) return L"";
        const float minRatio = exp2f(hdr.gainMapBaseHeadroom);
        const float maxRatio = exp2f((hdr.gainMapAlternateHeadroom > hdr.gainMapBaseHeadroom) ? hdr.gainMapAlternateHeadroom : hdr.gainMapBaseHeadroom);
        std::wstring label = L"Min ";
        label += FormatHdrRatio(minRatio);
        label += L", Max ";
        label += FormatHdrRatio(maxRatio);
        return label;
    }

    static std::wstring BuildGainBlendWeightLabel(const QuickView::HdrStaticMetadata& hdr,
                                                  const QuickView::DisplayColorState& displayState) {
        if (!hdr.hasGainMap) return L"";
        const float baseStops = hdr.gainMapBaseHeadroom;
        const float altStops = hdr.gainMapAlternateHeadroom;
        const float currentStops = hdr.gainMapAppliedHeadroom > 0.0f ? hdr.gainMapAppliedHeadroom : displayState.GetHdrHeadroomStops(g_config.HdrPeakNitsOverride);
        float weight = 0.0f;
        if (altStops > baseStops + 0.001f) {
            weight = (currentStops - baseStops) / (altStops - baseStops);
        } else if (currentStops > 0.0f) {
            weight = 1.0f;
        }
        weight = (std::clamp)(weight, 0.0f, 1.0f);
        wchar_t buf[80];
        swprintf_s(buf, L"%.2f (%.2f st target)", weight, currentStops);
        return buf;
    }

    static std::wstring BuildTooltipHelpText(const std::wstring& description,
                                             const std::wstring& highMeaning,
                                             const std::wstring& lowMeaning,
                                             const std::wstring& reference) {
        if (description.empty()) return L"";
        std::wstring text = description;
        if (!highMeaning.empty()) {
            text += L"\n";
            text += AppStrings::g.HUD_Label_High;
            text += highMeaning;
        }
        if (!lowMeaning.empty()) {
            text += L"\n";
            text += AppStrings::g.HUD_Label_Low;
            text += lowMeaning;
        }
        if (!reference.empty()) {
            text += L"\n";
            text += AppStrings::g.HUD_Label_Ref;
            text += reference;
        }
        return text;
    }

    static std::wstring BuildHdrSummary(const CImageLoader::ImageMetadata& metadata) {
        const auto& hdr = metadata.hdrMetadata;
        if (!hdr.isValid && !hdr.hasGainMap) return L"";

        std::wstring summary = QuickView::ToString(hdr.transfer);
        if (summary == L"Unknown") summary.clear();

        const wchar_t* primaries = QuickView::ToString(hdr.primaries);
        if (primaries && wcscmp(primaries, L"Unknown") != 0) {
            if (!summary.empty()) summary += L" ";
            summary += primaries;
        }

        if (hdr.gainMapApplied) {
            // Already handled by showing "Ultra HDR" or "Applied" in details
            // Keep it simple for summary
        } else if (hdr.hasGainMap) {
            if (!summary.empty()) summary += L" ";
            summary += L"[GainMap]";
        }

        return summary;
    }

    static std::wstring BuildHdrDetail(const QuickView::HdrStaticMetadata& hdr) {
        std::wstring detail;

        if (hdr.maxCLLNits > 0.0f || hdr.maxFALLNits > 0.0f) {
            if (hdr.maxCLLNits > 0.0f) {
                detail += L"MaxCLL ";
                detail += FormatHdrNits(hdr.maxCLLNits);
            }
            if (hdr.maxFALLNits > 0.0f) {
                if (!detail.empty()) detail += L"  ";
                detail += L"MaxFALL ";
                detail += FormatHdrNits(hdr.maxFALLNits);
            }
        }

        if (hdr.hasGainMap) {
            const std::wstring baseStops = FormatHdrStops(hdr.gainMapBaseHeadroom);
            const std::wstring altStops = FormatHdrStops(hdr.gainMapAlternateHeadroom);
            const std::wstring appliedStops = FormatHdrStops(hdr.gainMapAppliedHeadroom);

            if (!baseStops.empty() || !altStops.empty() || !appliedStops.empty()) {
                if (!detail.empty()) detail += L"  ";
                if (!baseStops.empty()) {
                    detail += L"Base ";
                    detail += baseStops;
                }
                if (!altStops.empty()) {
                    if (!detail.empty() && detail.back() != L' ') detail += L"  ";
                    detail += L"Alt ";
                    detail += altStops;
                }
                if (!appliedStops.empty()) {
                    if (!detail.empty() && detail.back() != L' ') detail += L"  ";
                    detail += L"Applied ";
                    detail += appliedStops;
                }
            }
        }

        return detail;
    }
}

void UIRenderer::BuildInfoGrid() {
    int currentZoom = GetCurrentZoomPercent();
    bool hasHistR = !g_currentMetadata.HistR.empty();
    
    uint64_t stateHash = 0;
    CombineHash(stateHash, currentZoom);
    CombineHash(stateHash, g_imagePath);
    CombineHash(stateHash, g_navigator.Index());
    CombineHash(stateHash, g_navigator.Count());
    CombineHash(stateHash, g_navigator.IsBookModeActive());
    CombineHash(stateHash, g_currentMetadata.CurrentPage);
    CombineHash(stateHash, g_currentMetadata.PageCount);
    CombineHash(stateHash, g_currentMetadata.IsIcoOverview);
    CombineHash(stateHash, g_currentMetadata.IcoFrameSummary);
    CombineHash(stateHash, g_navigator.HasPairedRaw(FileNavigator::PathToImageID(g_imagePath)));
    CombineHash(stateHash, g_config.InfoPanelFullItemsNormal);
    CombineHash(stateHash, g_config.InfoPanelFullItemsCompare);
    CombineHash(stateHash, g_runtime.ShowCompareInfo);
    CombineHash(stateHash, g_runtime.ShowHdrDetailsExpanded);
    CombineHash(stateHash, g_currentMetadata.Width);
    CombineHash(stateHash, g_currentMetadata.Height);
    CombineHash(stateHash, g_currentMetadata.FileSize);
    CombineHash(stateHash, g_currentMetadata.Date);
    CombineHash(stateHash, g_currentMetadata.Make);
    CombineHash(stateHash, g_currentMetadata.Model);
    CombineHash(stateHash, g_currentMetadata.Software);
    CombineHash(stateHash, g_currentMetadata.ColorSpace);
    CombineHash(stateHash, g_currentMetadata.IsFullMetadataLoaded);
    CombineHash(stateHash, g_currentMetadata.HasSharpness);
    CombineHash(stateHash, g_currentMetadata.HasEntropy);
    CombineHash(stateHash, hasHistR);
    CombineHash(stateHash, g_currentMetadata.HasSr);
    if (g_currentMetadata.HasSr) {
        CombineHash(stateHash, g_currentMetadata.SrWidth);
        CombineHash(stateHash, g_currentMetadata.SrHeight);
        CombineHash(stateHash, g_currentMetadata.SrScale);
    }
    // [Ratings] The background read lands after the panel has already been
    // built for this photo, so the rating has to take part in the hash --
    // otherwise the cached rows would never pick the star row up.
    if (const auto rating = g_ratingStore.TryGet(FileNavigator::PathToImageID(g_imagePath))) {
        CombineHash(stateHash, rating->stars);
        CombineHash(stateHash, rating->conflict);
        CombineHash(stateHash, (int)rating->source);
    } else {
        CombineHash(stateHash, -1); // not read yet
    }
    const auto& editState = GetPaneContext(PaneSlot::Primary).editState;
    CombineHash(stateHash, editState.HasCrop);
    if (editState.HasCrop) {
        CombineHash(stateHash, (int)(editState.CropRight - editState.CropLeft));
        CombineHash(stateHash, (int)(editState.CropBottom - editState.CropTop));
    }

    if (!m_infoGrid.empty() && m_lastInfoStateHash == stateHash) {
        return; // Cache hit
    }

    m_lastInfoStateHash = stateHash;
    
    m_hdrDetailsToggleRect = {};
    m_infoGrid = BuildGridRows(g_currentMetadata, g_imagePath, false);
}

void UIRenderer::DrawInfoGrid(ID2D1DeviceContext* dc, float startX, float startY, float width, const AdaptiveUiPalette& palette) {
    if (m_infoGrid.empty() || !m_panelFormat) return;
    const float s = GetInfoPanelScale();
    ComPtr<ID2D1SolidColorBrush> brushMain, brushDim, brushHover, brushStarAccent;
    dc->CreateSolidColorBrush(palette.foreground, &brushMain);
    dc->CreateSolidColorBrush(palette.textDim, &brushDim);
    dc->CreateSolidColorBrush(palette.hoverFill, &brushHover);
    
    const float iconW = GRID_ICON_WIDTH * s;
    const float labelW = GRID_LABEL_WIDTH * s;
    const float rowH = GRID_ROW_HEIGHT * s;
    const float gridPad = GRID_PADDING * s;
    float valueColStart = startX + iconW + labelW;
    float valueColWidth = width - iconW - labelW - gridPad;
    float y = startY;
    m_hdrDetailsToggleRect = {};
    
    for (size_t i = 0; i < m_infoGrid.size(); i++) {
        auto& row = m_infoGrid[i];
        
        // Calculate hit rect
        row.hitRect = D2D1::RectF(startX, y, startX + width, y + rowH);
        if (row.label && wcscmp(row.label, L"HDR Pro") == 0) {
            m_hdrDetailsToggleRect = row.hitRect;
        }
        
        // Hover highlight
        if ((int)i == m_hoverRowIndex) {
            dc->FillRectangle(row.hitRect, brushHover.Get());
        }
        
        // Icon column
        D2D1_RECT_F iconRect = D2D1::RectF(startX, y, startX + iconW, y + rowH);
        if (row.icon) {
            dc->DrawText(row.icon, (UINT32)wcslen(row.icon), m_panelFormat.Get(), iconRect, brushMain.Get());
        }
        
        // Label column (theme-aware dim)
        D2D1_RECT_F labelRect = D2D1::RectF(startX + iconW, y, valueColStart, y + rowH);
        const float labelMaxWidth = (labelW > 6.0f * s) ? (labelW - 6.0f * s) : labelW;
        const std::wstring displayLabel = MakeEndEllipsis(labelMaxWidth, row.label ? row.label : L"");
        const bool labelTruncated = row.label ? (displayLabel != row.label) : false;
        dc->DrawText(displayLabel.c_str(), (UINT32)displayLabel.length(), m_panelFormat.Get(), labelRect, brushDim.Get());
        
        // Value column - apply truncation
        const float mainW = MeasureTextWidth(row.valueMain) + 4.0f * s;
        const float subW = row.valueSub.empty() ? 0.0f : MeasureTextWidth(row.valueSub) + 8.0f * s;
        
        float mainMaxWidth = mainW;
        float subWidth = subW;
        
        if (mainW + subW > valueColWidth) {
            // Priority: Give main at least 40%, then sub, then rest to main.
            float minMain = valueColWidth * 0.40f;
            if (subW < valueColWidth - minMain) {
                subWidth = subW;
                mainMaxWidth = valueColWidth - subWidth;
            } else {
                mainMaxWidth = (std::max)(minMain, valueColWidth * 0.5f);
                subWidth = valueColWidth - mainMaxWidth;
            }
        } else {
            // Plenty of space: just use natural widths
            mainMaxWidth = valueColWidth - subW; 
            subWidth = subW;
        }
        if (mainMaxWidth < 30.0f * s) mainMaxWidth = 30.0f * s;
        
        if (row.mode == TruncateMode::MiddleEllipsis) {
            row.displayText = MakeMiddleEllipsis(mainMaxWidth, row.valueMain);
        } else if (row.mode == TruncateMode::EndEllipsis) {
            row.displayText = MakeEndEllipsis(mainMaxWidth, row.valueMain);
        } else {
            row.displayText = MakeEndEllipsis(mainMaxWidth, row.valueMain);
        }
        const std::wstring displaySub = row.valueSub.empty() ? L"" : MakeEndEllipsis(subWidth, row.valueSub);
        row.isTruncated = (row.displayText != row.valueMain) || (displaySub != row.valueSub) || labelTruncated;

        if (row.fullText.empty()) {
            row.fullText = std::wstring(row.label ? row.label : L"") + L": " + row.valueMain;
            if (!row.valueSub.empty()) {
                row.fullText += L" " + row.valueSub;
            }
        }
        
        // Draw main value
        D2D1_RECT_F valueRect = D2D1::RectF(valueColStart, y, valueColStart + mainMaxWidth, y + rowH);
        const bool isRatingRow = (row.label && wcscmp(row.label, L"Rating") == 0);
        if (row.displayText.find(L'\u2605') != std::wstring::npos || isRatingRow) {
            ComPtr<IDWriteTextLayout> valLayout;
            if (m_dwriteFactory && m_panelFormat) {
                m_dwriteFactory->CreateTextLayout(
                    row.displayText.c_str(), (UINT32)row.displayText.length(),
                    m_panelFormat.Get(), mainMaxWidth, rowH, &valLayout
                );
            }
            if (valLayout) {
                if (!brushStarAccent) {
                    const D2D1_COLOR_F accentClr = QuickView::UI::Theme::GetThemePalette().accentText;
                    dc->CreateSolidColorBrush(accentClr, &brushStarAccent);
                }
                if (brushStarAccent) {
                    ApplyStarAccent(valLayout.Get(), row.displayText, brushStarAccent.Get());
                }
                ID2D1SolidColorBrush* defaultBrush = isRatingRow ? brushDim.Get() : brushMain.Get();
                dc->DrawTextLayout(D2D1::Point2F(valueRect.left, valueRect.top), valLayout.Get(), defaultBrush);
            } else {
                dc->DrawText(row.displayText.c_str(), (UINT32)row.displayText.length(), m_panelFormat.Get(), valueRect, brushMain.Get());
            }
        } else {
            dc->DrawText(row.displayText.c_str(), (UINT32)row.displayText.length(), m_panelFormat.Get(), valueRect, brushMain.Get());
        }
        
        // Draw sub value (theme-aware dim)
        if (!row.valueSub.empty()) {
            D2D1_RECT_F subRect = D2D1::RectF(valueColStart + mainMaxWidth, y, startX + width, y + rowH);
            dc->DrawText(displaySub.c_str(), (UINT32)displaySub.length(), m_panelFormat.Get(), subRect, brushDim.Get());
        }
        
        y += rowH;
    }
}

void UIRenderer::DrawHistogram(ID2D1DeviceContext* dc, D2D1_RECT_F rect) {
    if (g_currentMetadata.HistR.empty()) return;
    // Get factory from device context
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;
    
    // Find max across all channels
    uint32_t maxVal = 1;
    for (int i = 0; i < 256; i++) {
        if (g_currentMetadata.HistR[i] > maxVal) maxVal = g_currentMetadata.HistR[i];
        if (g_currentMetadata.HistG[i] > maxVal) maxVal = g_currentMetadata.HistG[i];
        if (g_currentMetadata.HistB[i] > maxVal) maxVal = g_currentMetadata.HistB[i];
    }
    
    float stepX = (rect.right - rect.left) / 256.0f;
    float bottom = rect.bottom;
    float height = rect.bottom - rect.top;
    
    auto drawChannel = [&](const std::vector<uint32_t>& hist, D2D1::ColorF color) {
        ComPtr<ID2D1PathGeometry> path;
        factory->CreatePathGeometry(&path);
        ComPtr<ID2D1GeometrySink> sink;
        path->Open(&sink);
        
        sink->BeginFigure(D2D1::Point2F(rect.left, bottom), D2D1_FIGURE_BEGIN_FILLED);
        for (int i = 0; i < 256; i++) {
            float val = (float)hist[i] / maxVal;
            float y = bottom - val * height;
            sink->AddLine(D2D1::Point2F(rect.left + i * stepX, y));
        }
        sink->AddLine(D2D1::Point2F(rect.right, bottom));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        
        ComPtr<ID2D1SolidColorBrush> brush;
        dc->CreateSolidColorBrush(color, &brush);
        dc->FillGeometry(path.Get(), brush.Get());
    };
    
    drawChannel(g_currentMetadata.HistB, D2D1::ColorF(0.0f, 0.4f, 1.0f, 0.4f));
    drawChannel(g_currentMetadata.HistG, D2D1::ColorF(0.2f, 0.9f, 0.3f, 0.4f));
    drawChannel(g_currentMetadata.HistR, D2D1::ColorF(1.0f, 0.3f, 0.3f, 0.4f));

    // Draw HDR threshold indicator if applicable
    if (g_currentMetadata.HistMapRange > 1.001f) {
        float whiteRatio = 1.0f / g_currentMetadata.HistMapRange;
        float whiteX = rect.left + whiteRatio * (rect.right - rect.left);
        
        ComPtr<ID2D1SolidColorBrush> dashBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.5f), &dashBrush);
        
        ComPtr<ID2D1StrokeStyle> dashStyle;
        float dashes[] = {2.0f, 2.0f};
        D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_ROUND, 
            D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f);
        factory->CreateStrokeStyle(strokeProps, dashes, 2, &dashStyle);
        
        dc->DrawLine(D2D1::Point2F(whiteX, rect.top), D2D1::Point2F(whiteX, bottom), dashBrush.Get(), 1.0f * m_uiScale, dashStyle.Get());
    }
}

void UIRenderer::DrawCompareHistogram(ID2D1DeviceContext* dc, D2D1_RECT_F rect, const CImageLoader::ImageMetadata& leftMeta, const CImageLoader::ImageMetadata& rightMeta) {
    // Get factory from device context
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;

    // Use combined RGB overlay (max of R, G, B per bin) to match standalone visual envelope
    std::vector<uint32_t> leftHist(256, 0);
    std::vector<uint32_t> rightHist(256, 0);

    bool hasLeft = !leftMeta.HistR.empty() && !leftMeta.HistG.empty() && !leftMeta.HistB.empty();
    bool hasRight = !rightMeta.HistR.empty() && !rightMeta.HistG.empty() && !rightMeta.HistB.empty();

    if (!hasLeft && !hasRight) {
        // Fallback to Luminance if RGB not available (unlikely)
        hasLeft = !leftMeta.HistL.empty();
        hasRight = !rightMeta.HistL.empty();
        if (!hasLeft && !hasRight) return;
        if (hasLeft) leftHist = leftMeta.HistL;
        if (hasRight) rightHist = rightMeta.HistL;
    } else {
        for (int i = 0; i < 256; i++) {
            if (hasLeft) leftHist[i] = std::max({leftMeta.HistR[i], leftMeta.HistG[i], leftMeta.HistB[i]});
            if (hasRight) rightHist[i] = std::max({rightMeta.HistR[i], rightMeta.HistG[i], rightMeta.HistB[i]});
        }
    }

    // Find independent max values to normalize shapes
    uint32_t maxLeft = 1;
    uint32_t maxRight = 1;
    for (int i = 0; i < 256; i++) {
        if (hasLeft && leftHist[i] > maxLeft) maxLeft = leftHist[i];
        if (hasRight && rightHist[i] > maxRight) maxRight = rightHist[i];
    }

    float stepX = (rect.right - rect.left) / 255.0f; // 256 bins means 255 intervals
    float bottom = rect.bottom - 12.0f * m_uiScale; // Leave space for legend
    float height = bottom - rect.top;

    auto drawLine = [&](const std::vector<uint32_t>& hist, uint32_t maxH, D2D1::ColorF color, float strokeWidth) {
        if (hist.empty()) return;

        ComPtr<ID2D1PathGeometry> path;
        factory->CreatePathGeometry(&path);
        ComPtr<ID2D1GeometrySink> sink;
        path->Open(&sink);

        sink->BeginFigure(D2D1::Point2F(rect.left, bottom - ((float)hist[0] / maxH) * height), D2D1_FIGURE_BEGIN_HOLLOW);
        for (int i = 1; i < 256; i++) {
            float val = (float)hist[i] / maxH;
            float y = bottom - val * height;
            sink->AddLine(D2D1::Point2F(rect.left + i * stepX, y));
        }
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();

        ComPtr<ID2D1SolidColorBrush> brush;
        dc->CreateSolidColorBrush(color, &brush);
        dc->DrawGeometry(path.Get(), brush.Get(), strokeWidth);
    };

    // Left (Blue-ish)
    D2D1::ColorF leftColor(0.2f, 0.6f, 1.0f, 0.8f);
    drawLine(leftHist, maxLeft, leftColor, 1.5f * m_uiScale);

    // Right (Orange-ish)
    D2D1::ColorF rightColor(1.0f, 0.6f, 0.2f, 0.8f);
    drawLine(rightHist, maxRight, rightColor, 1.5f * m_uiScale);

    // Draw HDR threshold indicator if applicable
    float mapRange = std::max(leftMeta.HistMapRange, rightMeta.HistMapRange);
    if (mapRange > 1.001f) {
        float whiteRatio = 1.0f / mapRange;
        float whiteX = rect.left + whiteRatio * (rect.right - rect.left);
        
        ComPtr<ID2D1SolidColorBrush> dashBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.5f), &dashBrush);
        
        ComPtr<ID2D1StrokeStyle> dashStyle;
        float dashes[] = {2.0f, 2.0f};
        D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_ROUND, 
            D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f);
        factory->CreateStrokeStyle(strokeProps, dashes, 2, &dashStyle);
        
        dc->DrawLine(D2D1::Point2F(whiteX, rect.top), D2D1::Point2F(whiteX, bottom), dashBrush.Get(), 1.0f * m_uiScale, dashStyle.Get());
    }

    // Draw Background Grid / Baseline
    ComPtr<ID2D1SolidColorBrush> gridBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.1f), &gridBrush);
    dc->DrawLine(D2D1::Point2F(rect.left, bottom), D2D1::Point2F(rect.right, bottom), gridBrush.Get(), 1.0f * m_uiScale);

    // Draw Legend
    if (m_panelFormat) {
        ComPtr<ID2D1SolidColorBrush> leftBrush, rightBrush;
        dc->CreateSolidColorBrush(leftColor, &leftBrush);
        dc->CreateSolidColorBrush(rightColor, &rightBrush);

        float legendY = bottom + 2.0f * m_uiScale;
        float center = rect.left + (rect.right - rect.left) / 2.0f;

        m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        dc->DrawText(L"Left Histogram \x25A0", 16, m_panelFormat.Get(),
                     D2D1::RectF(rect.left, legendY, center - 10.0f * m_uiScale, legendY + 14.0f * m_uiScale), leftBrush.Get());

        m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        dc->DrawText(L"\x25A0 Right Histogram", 17, m_panelFormat.Get(),
                     D2D1::RectF(center + 10.0f * m_uiScale, legendY, rect.right, legendY + 14.0f * m_uiScale), rightBrush.Get());

        // Reset Alignment
        m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
}

void UIRenderer::DrawCompactInfo(ID2D1DeviceContext* dc) {
    if (IsCompareModeActive()) return;
    if (g_imagePath.empty() || !m_panelFormat) return;
    const float s = m_uiScale;
    std::wstring info;
    
    // Initial build with full filename (no truncation)
    if (m_animState.IsAnimated) {
        wchar_t frameBuf[256];
        const wchar_t* dispName = L"Keep";
        if (m_animState.CurrentDisposal == QuickView::FrameDisposalMode::RestoreBackground) dispName = L"BG";
        else if (m_animState.CurrentDisposal == QuickView::FrameDisposalMode::RestorePrevious) dispName = L"Prev";
        
        std::wstring fileName = g_imagePath.substr(g_imagePath.find_last_of(L"\\/") + 1);
        if (m_animState.TotalFrames > 0) {
            swprintf_s(frameBuf, L"%u / %u   |   %u ms   |   %s   |   %u\u00d7%u   |   %s",
                m_animState.CurrentFrameIndex + 1, m_animState.TotalFrames,
                m_animState.CurrentFrameDelayTime, dispName,
                g_currentMetadata.Width, g_currentMetadata.Height,
                fileName.c_str());
        } else {
            swprintf_s(frameBuf, L"%u / ?   |   %u ms   |   %s   |   %u\u00d7%u   |   %s",
                m_animState.CurrentFrameIndex + 1,
                m_animState.CurrentFrameDelayTime, dispName,
                g_currentMetadata.Width, g_currentMetadata.Height,
                fileName.c_str());
        }
        info = frameBuf;
    } else {
        info = BuildCompactInfoText(0.0f);
    }

    float textW = MeasureTextWidth(info);
    float nonTextW = 70.0f * s;
    float panelW = nonTextW + textW;
    float margin = 8.0f * s;
    float minAllowedLeft = margin;
    float winCtrlW = (g_runtime.InfoPanelAlignY == 0) ? GetWindowControlsWidth() : 0.0f;
    float maxAllowedRight = (float)m_width - winCtrlW - margin;

    // Determine available horizontal space based on anchor alignment
    float availablePanelW = 0.0f;
    if (g_runtime.InfoPanelAlignX == 0) {
        // Left-aligned: anchor at startX, expand towards the right up to maxAllowedRight
        float targetStartX = (std::max)(minAllowedLeft, g_runtime.InfoPanelX * s);
        availablePanelW = (std::max)(0.0f, maxAllowedRight - targetStartX);
    } else {
        // Right-aligned: anchor at targetEndX, expand towards the left down to minAllowedLeft
        float targetEndX = (std::min)(maxAllowedRight, (float)m_width - g_runtime.InfoPanelX * s);
        availablePanelW = (std::max)(0.0f, targetEndX - minAllowedLeft);
    }

    if (!m_animState.IsAnimated && panelW > availablePanelW && availablePanelW > 0.0f) {
        auto fullFileOpt = FormatLiteField(L"File", g_currentMetadata, g_imagePath, nullptr, s, this, 0.0f);
        if (fullFileOpt.has_value()) {
            float fullFileW = MeasureTextWidth(*fullFileOpt);
            float otherW = textW - fullFileW;
            float maxFileW = availablePanelW - nonTextW - otherW;
            maxFileW = (std::max)(30.0f * s, maxFileW);

            info = BuildCompactInfoText(maxFileW);
            textW = MeasureTextWidth(info);
            panelW = nonTextW + textW;
        }
    }
    
    float startX = 0.0f;
    float panelH = 22.0f * s;
    
    if (g_runtime.InfoPanelAlignX == 0) {
        startX = g_runtime.InfoPanelX * s;
    } else {
        startX = (float)m_width - panelW - g_runtime.InfoPanelX * s;
    }
    
    float startY = 0.0f;
    float topBoundary = 0.0f;
    extern GalleryOverlay g_gallery;
    float galleryH = g_gallery.IsVisible() ? g_gallery.GetVisualHeight((float)m_height) : 0.0f;
    if (galleryH > 0.0f) {
        topBoundary = galleryH;
    }
    
    if (g_runtime.InfoPanelAlignY == 0) {
        startY = topBoundary + g_runtime.InfoPanelY * s;
    } else {
        startY = (float)m_height - panelH - g_runtime.InfoPanelY * s;
    }
    
    startX = std::clamp(startX, minAllowedLeft, (std::max)(minAllowedLeft, maxAllowedRight - panelW));
    startY = std::clamp(startY, topBoundary + margin, (std::max)(topBoundary + margin, (float)m_height - panelH - margin));
    
    // Layout and Geometry
    float paddingLeft = 12.0f * s;
    float paddingRight = 12.0f * s;
    float paddingTop = 1.0f * s;
    float itemHeight = 20.0f * s;
    float totalHeight = 22.0f * s;
    
    // Horizontal positions
    float textLeft = startX + paddingLeft;
    float textRight = textLeft + textW;
    
    float btnTop = startY + 3.0f * s;
    float btnBottom = btnTop + 16.0f * s;
    
    // Expand Button [+] -> draw as "+"
    float toggleLeft = textRight + 8.0f * s;
    float toggleRight = toggleLeft + 16.0f * s;
    m_panelToggleRect = D2D1::RectF(toggleLeft, btnTop, toggleRight, btnBottom);
    
    // Close Button [x] -> draw as "x"
    float closeLeft = toggleRight + 6.0f * s;
    float closeRight = closeLeft + 16.0f * s;
    m_panelCloseRect = D2D1::RectF(closeLeft, btnTop, closeRight, btnBottom);
    
    float totalWidth = (closeRight + paddingRight) - startX;
    D2D1_RECT_F panelRect = D2D1::RectF(startX, startY, startX + totalWidth, startY + totalHeight);
    
    // Smart Overlap Avoidance: Hide if overlaps with top gallery trigger hotspot
    float cx = m_width / 2.0f;
    float neckH = 40.0f * s;
    float neckW = 200.0f * s;
    bool isInNeck = (m_lastMousePos.y >= 0 && m_lastMousePos.y < neckH &&
                     m_lastMousePos.x >= cx - neckW && m_lastMousePos.x <= cx + neckW);
    bool isHotspotShowing = !g_imagePath.empty() && !g_gallery.IsVisible() && !g_settingsOverlay.IsVisible() && !g_helpOverlay.IsVisible() && !g_cropState.IsActive && (g_config.GalleryTriggerMode == 1 || g_config.GalleryTriggerMode == 2) && (m_width >= 300.0f * s) && (m_height >= 200.0f * s) && isInNeck;
    bool overlapsHotspot = (panelRect.top < neckH && panelRect.right > cx - neckW && panelRect.left < cx + neckW);
    bool isMouseInPanel = (m_lastMousePos.x >= panelRect.left && m_lastMousePos.x <= panelRect.right && 
                           m_lastMousePos.y >= panelRect.top && m_lastMousePos.y <= panelRect.bottom);
    if (isHotspotShowing && overlapsHotspot && !isMouseInPanel) {
        m_lastInfoPanelRect = {};
        return;
    }
    m_lastInfoPanelRect = panelRect;
    
    // [Geek Glass] Panel Background Render
    QuickView::UI::GeekGlass::GeekGlassConfig glassConfig;
    glassConfig.theme = IsLightThemeActive() ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
    glassConfig.panelBounds = panelRect;
    glassConfig.cornerRadius = 6.0f * s;
    glassConfig.enableGeekGlass = g_config.EnableGeekGlass;
    glassConfig.tintProfile = g_config.GlassTintProfile;
    glassConfig.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
    glassConfig.tintAlpha = g_config.GlassTintAlpha;
    glassConfig.specularOpacity = g_config.GlassSpecularOpacity;
    glassConfig.blurStandardDeviation = g_config.GlassBlurSigma * s;
    glassConfig.opacity = g_config.GlassPanelsOpacity / 100.0f;
    glassConfig.strokeWeight = g_config.GetVectorStrokeWeight() * s;
    glassConfig.shadowOpacity = g_config.GlassShadowOpacity;
    glassConfig.pBackgroundCommandList = m_bgCommandList.Get();
    
    if (m_compEngine) {
        glassConfig.backgroundTransform = m_compEngine->GetScreenTransform();
    }
    
    m_geekGlass.DrawGeekGlassPanel(dc, glassConfig);

    // [Material Boost] Consistency
    if (g_config.EnableGeekGlass) {
        float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;
        ComPtr<ID2D1SolidColorBrush> materialBrush;
        
        bool isLight = IsLightThemeActive();
        D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
        
        dc->CreateSolidColorBrush(fillerColor, &materialBrush);
        if (materialBrush) {
            materialBrush->SetOpacity(masterOpacity);
            dc->FillRoundedRectangle(D2D1::RoundedRect(panelRect, glassConfig.cornerRadius, glassConfig.cornerRadius), materialBrush.Get());
        }
        
        m_geekGlass.DrawGeekGlassToppings(dc, glassConfig);
    }
    
    // Theme-aware Text Colors
    float panelLuma = IsLightThemeActive() ? 1.0f : 0.0f; 
    float unusedBlend;
    const AdaptiveUiPalette palette = BuildAdaptivePalette(panelLuma, &unusedBlend);

    ComPtr<ID2D1SolidColorBrush> brushText, brushYellow, brushRed;
    dc->CreateSolidColorBrush(palette.foreground, &brushText);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.7f, 0.0f, 1.0f), &brushYellow);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.35f, 0.35f, 1.0f), &brushRed);
    
    // Text drawing
    D2D1_RECT_F textRect = D2D1::RectF(textLeft, startY + paddingTop, textRight, startY + paddingTop + itemHeight);
    if (info.find(L'\u2605') != std::wstring::npos) {
        ComPtr<IDWriteTextLayout> infoLayout;
        if (m_dwriteFactory && m_panelFormat) {
            m_dwriteFactory->CreateTextLayout(
                info.c_str(), (UINT32)info.length(),
                m_panelFormat.Get(), textRight - textLeft, itemHeight, &infoLayout
            );
        }
        if (infoLayout) {
            ComPtr<ID2D1SolidColorBrush> starAccentBrush;
            D2D1_COLOR_F accentClr = QuickView::UI::Theme::GetThemePalette().accentText;
            dc->CreateSolidColorBrush(accentClr, &starAccentBrush);
            ApplyStarAccent(infoLayout.Get(), info, starAccentBrush.Get());
            dc->DrawTextLayout(D2D1::Point2F(textRect.left, textRect.top), infoLayout.Get(), brushText.Get());
        } else {
            dc->DrawText(info.c_str(), (UINT32)info.length(), m_panelFormat.Get(), textRect, brushText.Get());
        }
    } else {
        dc->DrawText(info.c_str(), (UINT32)info.length(), m_panelFormat.Get(), textRect, brushText.Get());
    }
    
    // Draw expand button "+"
    dc->DrawText(L"+", 1, m_panelFormat.Get(), D2D1::RectF(m_panelToggleRect.left + 4.0f * s, m_panelToggleRect.top, m_panelToggleRect.right, m_panelToggleRect.bottom), brushYellow.Get());
    
    // Draw close button "x"
    dc->DrawText(L"x", 1, m_panelFormat.Get(), D2D1::RectF(m_panelCloseRect.left + 4.0f * s, m_panelCloseRect.top, m_panelCloseRect.right, m_panelCloseRect.bottom), brushRed.Get());
}

float UIRenderer::EstimateCanvasLuminance() const {
    D2D1_COLOR_F bgColor = D2D1::ColorF(0.18f, 0.18f, 0.18f);
    switch (g_config.CanvasColor) {
        case 0: bgColor = D2D1::ColorF(0.08f, 0.08f, 0.08f); break;
        case 1: bgColor = D2D1::ColorF(0.95f, 0.95f, 0.95f); break;
        case 2: bgColor = D2D1::ColorF(0.18f, 0.18f, 0.18f); break;
        case 3: bgColor = D2D1::ColorF(g_config.CanvasCustomR, g_config.CanvasCustomG, g_config.CanvasCustomB); break;
        default: break;
    }
    return bgColor.r * 0.299f + bgColor.g * 0.587f + bgColor.b * 0.114f;
}

float UIRenderer::EstimateRectLuminance(const D2D1_RECT_F& screenRect) const {
    if (!g_pImageEngine) return -1.0f;

    double weightedLuma = 0.0;
    double totalWeight = 0.0;

    for (int paneIndex = 0; paneIndex < 2; ++paneIndex) {
        AdaptiveUiPaneSnapshot pane;
        if (!GetAdaptiveUiPaneSnapshot(paneIndex, pane) || pane.path.empty()) continue;

        const auto frame = g_pImageEngine->GetCachedImage(pane.path);
        if (!frame || !frame->IsValid()) continue;

        const D2D1_RECT_F clipped = D2D1::RectF(
            (std::max)(screenRect.left, pane.viewport.left),
            (std::max)(screenRect.top, pane.viewport.top),
            (std::min)(screenRect.right, pane.viewport.right),
            (std::min)(screenRect.bottom, pane.viewport.bottom));
        const float overlapArea = (std::max)(0.0f, clipped.right - clipped.left) * (std::max)(0.0f, clipped.bottom - clipped.top);
        if (overlapArea <= 0.5f) continue;

        weightedLuma += EstimateFrameLuminance(*frame, pane, screenRect) * overlapArea;
        totalWeight += overlapArea;
    }

    if (totalWeight <= 0.0) return -1.0f;
    return static_cast<float>(weightedLuma / totalWeight);
}

float UIRenderer::EstimateFrameLuminance(const QuickView::RawImageFrame& frame, const AdaptiveUiPaneSnapshot& pane, const D2D1_RECT_F& screenRect) const {
    const D2D1_SIZE_F visualSize = pane.visualSize;
    const float viewportW = pane.viewport.right - pane.viewport.left;
    const float viewportH = pane.viewport.bottom - pane.viewport.top;
    if (visualSize.width <= 1.0f || visualSize.height <= 1.0f || viewportW <= 1.0f || viewportH <= 1.0f) {
        return EstimateCanvasLuminance();
    }

    float fitScale = std::min(viewportW / visualSize.width, viewportH / visualSize.height);
    if (ShouldGuardSmallImageUpscale(visualSize.width, visualSize.height, pane.isVector, m_uiScale) && !g_runtime.LockWindowSize && fitScale > 1.0f) {
        fitScale = 1.0f;
    } else if (g_runtime.LockWindowSize && !g_config.AllowUpscaleSmallImagesWhenLocked() && fitScale > 1.0f) {
        fitScale = 1.0f;
    }

    const float totalScale = fitScale * (std::max)(0.02f, pane.zoom);
    if (totalScale <= 0.0001f) return EstimateCanvasLuminance();

    const float imageLeft = (pane.viewport.left + pane.viewport.right) * 0.5f + pane.panX - visualSize.width * totalScale * 0.5f;
    const float imageTop = (pane.viewport.top + pane.viewport.bottom) * 0.5f + pane.panY - visualSize.height * totalScale * 0.5f;
    const float imageRight = imageLeft + visualSize.width * totalScale;
    const float imageBottom = imageTop + visualSize.height * totalScale;

    const D2D1_RECT_F imageRect = D2D1::RectF(imageLeft, imageTop, imageRight, imageBottom);
    const D2D1_RECT_F clipped = D2D1::RectF(
        (std::max)(screenRect.left, imageRect.left),
        (std::max)(screenRect.top, imageRect.top),
        (std::min)(screenRect.right, imageRect.right),
        (std::min)(screenRect.bottom, imageRect.bottom));

    const float rectArea = (std::max)(0.0f, screenRect.right - screenRect.left) * (std::max)(0.0f, screenRect.bottom - screenRect.top);
    const float overlapArea = (std::max)(0.0f, clipped.right - clipped.left) * (std::max)(0.0f, clipped.bottom - clipped.top);
    if (overlapArea <= 0.5f || rectArea <= 0.5f) return EstimateCanvasLuminance();

    const float nx0 = (clipped.left - imageLeft) / (visualSize.width * totalScale);
    const float ny0 = (clipped.top - imageTop) / (visualSize.height * totalScale);
    const float nx1 = (clipped.right - imageLeft) / (visualSize.width * totalScale);
    const float ny1 = (clipped.bottom - imageTop) / (visualSize.height * totalScale);

    const int frameW = frame.width;
    const int frameH = frame.height;
    if (frameW <= 0 || frameH <= 0) return EstimateCanvasLuminance();

    const int x0 = ClampToInt(nx0 * frameW, 0, frameW - 1);
    const int y0 = ClampToInt(ny0 * frameH, 0, frameH - 1);
    const int x1 = ClampToInt(nx1 * frameW, x0 + 1, frameW);
    const int y1 = ClampToInt(ny1 * frameH, y0 + 1, frameH);
    if (x1 <= x0 || y1 <= y0) return EstimateCanvasLuminance();

    const int sampleH = y1 - y0;
    const int stepY = (std::max)(1, sampleH / 12);

    double sum = 0.0;
    int count = 0;

    if (frame.format == QuickView::PixelFormat::R32G32B32A32_FLOAT) {
        for (int y = y0; y < y1; y += stepY) {
            const float* row = reinterpret_cast<const float*>(frame.pixels + static_cast<size_t>(y) * frame.stride);
            sum += static_cast<double>(ImageLoaderSimd::SumLuminanceFloatRange(row, x0, x1));
            count += (x1 - x0);
        }
    } else {
        const bool isRgbaOrder = (frame.format == QuickView::PixelFormat::RGBA8888);
        for (int y = y0; y < y1; y += stepY) {
            const uint8_t* row = frame.pixels + static_cast<size_t>(y) * frame.stride;
            sum += static_cast<double>(ImageLoaderSimd::SumLuminance8BitRange(row, x0, x1, isRgbaOrder)) / 255.0;
            count += (x1 - x0);
        }
    }

    if (count <= 0) return EstimateCanvasLuminance();

    const float frameLuma = static_cast<float>(sum / count);
    const float overlapWeight = (std::clamp)(overlapArea / rectArea, 0.0f, 1.0f);
    return EstimateCanvasLuminance() * (1.0f - overlapWeight) + frameLuma * overlapWeight;
}

UIRenderer::AdaptiveUiPalette UIRenderer::BuildAdaptivePalette(float luminance, float* ioBlend) const {
    if (luminance < 0.0f) {
        AdaptiveUiPalette palette;
        if (ioBlend) *ioBlend = 0.0f;
        return palette;
    }

    const float targetBlend = luminance >= 0.58f ? 1.0f : 0.0f;
    const float blend = targetBlend;
    if (ioBlend) *ioBlend = blend;

    AdaptiveUiPalette palette;
    palette.foreground = LerpColor(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
        D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f),
        blend);
    palette.textDim = LerpColor(
        D2D1::ColorF(0.75f, 0.75f, 0.75f, 1.0f),
        D2D1::ColorF(0.20f, 0.22f, 0.25f, 1.0f), // [Fix] Darker secondary text for Light Mode
        blend);
    palette.shadow = LerpColor(
        D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.92f),
        D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.15f), // [Fix] Subtle dark shadow instead of glow for Light Mode
        blend);
    palette.hoverFill = LerpColor(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f),
        D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f),
        blend);
    palette.capsuleFill = LerpColor(
        D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f),
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f),
        blend);
    palette.capsuleStroke = LerpColor(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f),
        D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f),
        blend);
    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    palette.accent = tp.isLight ? tp.accentFill : tp.accentText;
    palette.success = LerpColor(
        D2D1::ColorF(0.20f, 0.90f, 0.40f, 1.00f),
        D2D1::ColorF(0.02f, 0.45f, 0.15f, 0.98f),
        blend);
    palette.warning = LerpColor(
        D2D1::ColorF(1.0f, 0.86f, 0.10f, 1.0f),
        D2D1::ColorF(0.52f, 0.37f, 0.02f, 0.96f),
        blend);
    palette.danger = LerpColor(
        D2D1::ColorF(1.0f, 0.32f, 0.32f, 1.0f),
        D2D1::ColorF(0.62f, 0.14f, 0.14f, 0.98f),
        blend);
    return palette;
}

D2D1_COLOR_F UIRenderer::LerpColor(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) {
    const float clamped = (std::clamp)(t, 0.0f, 1.0f);
    return D2D1::ColorF(
        a.r + (b.r - a.r) * clamped,
        a.g + (b.g - a.g) * clamped,
        a.b + (b.b - a.b) * clamped,
        a.a + (b.a - a.a) * clamped);
}

void UIRenderer::DrawInfoPanel(ID2D1DeviceContext* dc) {
    if (!g_runtime.ShowInfoPanel || !m_panelFormat) return;
    m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    m_panelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const float s = GetInfoPanelScale();
    BuildInfoGrid();  // Populate m_infoGrid from g_currentMetadata before sizing.
    
    // Panel Rect
    float padding = 8.0f * s;
    float width = 0.0f;
    const float baseWidth = (GRID_ICON_WIDTH + GRID_LABEL_WIDTH + GRID_PADDING) * s;
    for (const auto& row : m_infoGrid) {
        float rowWidth = baseWidth + MeasureTextWidth(row.valueMain) + 16.0f * s;
        if (!row.valueSub.empty()) rowWidth += MeasureTextWidth(row.valueSub) + 16.0f * s;
        width = (std::max)(width, rowWidth);
    }
    width = (std::clamp)(width, 220.0f * s, 300.0f * s);
    float height = 26.0f * s + (float)m_infoGrid.size() * GRID_ROW_HEIGHT * s + 14.0f * s;
    float startX = 0.0f;
    if (g_runtime.InfoPanelAlignX == 0) {
        startX = g_runtime.InfoPanelX * s;
    } else {
        startX = (float)m_width - width - g_runtime.InfoPanelX * s;
    }
    
    float startY = 0.0f;
    float topBoundary = 0.0f;
    extern GalleryOverlay g_gallery;
    float galleryH = g_gallery.IsVisible() ? g_gallery.GetVisualHeight((float)m_height) : 0.0f;
    if (galleryH > 0.0f) {
        topBoundary = galleryH;
    }
    
    if (g_runtime.InfoPanelAlignY == 0) {
        startY = topBoundary + g_runtime.InfoPanelY * s;
    } else {
        startY = (float)m_height - height - g_runtime.InfoPanelY * s;
    }
    
    float margin = 8.0f * s;
    float winCtrlW = (g_runtime.InfoPanelAlignY == 0) ? GetWindowControlsWidth() : 0.0f;
    float maxAllowedRight = (float)m_width - winCtrlW - margin;
    startX = std::clamp(startX, margin, (std::max)(margin, maxAllowedRight - width));
    startY = std::clamp(startY, topBoundary + margin, (std::max)(topBoundary + margin, (float)m_height - height - margin));
    
    const std::wstring& allowedItems = g_runtime.ShowCompareInfo ? g_config.InfoPanelFullItemsCompare : g_config.InfoPanelFullItemsNormal;
    const std::wstring wrappedAllowed = L"," + allowedItems + L",";
    const bool showGPS = (wrappedAllowed.find(L",GPS,") != std::wstring::npos);
    if (g_currentMetadata.HasGPS && showGPS) height += 45.0f * s;
    const bool showHistogram = (wrappedAllowed.find(L",Histogram,") != std::wstring::npos);
    if (g_runtime.InfoPanelExpanded && !g_currentMetadata.HistR.empty() && showHistogram) height += 80.0f * s;

    D2D1_RECT_F panelRect = D2D1::RectF(startX, startY, startX + width, startY + height);
    
    // Smart Overlap Avoidance: Hide if overlaps with top gallery trigger hotspot
    float cx = m_width / 2.0f;
    float neckH = 40.0f * s;
    float neckW = 200.0f * s;
    bool isInNeck = (m_lastMousePos.y >= 0 && m_lastMousePos.y < neckH &&
                     m_lastMousePos.x >= cx - neckW && m_lastMousePos.x <= cx + neckW);
    bool isHotspotShowing = !g_imagePath.empty() && !g_gallery.IsVisible() && !g_settingsOverlay.IsVisible() && !g_helpOverlay.IsVisible() && !g_cropState.IsActive && (g_config.GalleryTriggerMode == 1 || g_config.GalleryTriggerMode == 2) && (m_width >= 300.0f * s) && (m_height >= 200.0f * s) && isInNeck;
    bool overlapsHotspot = (panelRect.top < neckH && panelRect.right > cx - neckW && panelRect.left < cx + neckW);
    bool isMouseInPanel = (m_lastMousePos.x >= panelRect.left && m_lastMousePos.x <= panelRect.right && 
                           m_lastMousePos.y >= panelRect.top && m_lastMousePos.y <= panelRect.bottom);
    if (isHotspotShowing && overlapsHotspot && !isMouseInPanel) {
        m_lastInfoPanelRect = {};
        return;
    }
    m_lastInfoPanelRect = panelRect;
    
    // [Geek Glass] Panel Background Render
    QuickView::UI::GeekGlass::GeekGlassConfig glassConfig;
    glassConfig.theme = IsLightThemeActive() ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
    glassConfig.panelBounds = panelRect;
    glassConfig.cornerRadius = 8.0f * s;
    glassConfig.enableGeekGlass = g_config.EnableGeekGlass;
    glassConfig.tintProfile = g_config.GlassTintProfile;
    glassConfig.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
    glassConfig.tintAlpha = g_config.GlassTintAlpha;
    glassConfig.specularOpacity = g_config.GlassSpecularOpacity;
    glassConfig.blurStandardDeviation = g_config.GlassBlurSigma * s;
    glassConfig.opacity = g_config.GlassPanelsOpacity / 100.0f;
    if (g_config.EnableGeekGlass) {
        glassConfig.opacity = g_config.GlassPanelsOpacity / 100.0f;
    }
    glassConfig.strokeWeight = g_config.GetVectorStrokeWeight() * s;
    glassConfig.shadowOpacity = g_config.GlassShadowOpacity;
    glassConfig.pBackgroundCommandList = m_bgCommandList.Get();
    
    if (m_compEngine) {
        glassConfig.backgroundTransform = m_compEngine->GetScreenTransform();
    }
    
    m_geekGlass.DrawGeekGlassPanel(dc, glassConfig);

    // [Material Boost] Consistency
    if (g_config.EnableGeekGlass) {
        float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;
        ComPtr<ID2D1SolidColorBrush> materialBrush;
        
        // Theme-aware Material Filler (Ensures consistency and kills undesired transparency)
        bool isLight = IsLightThemeActive();
        D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
        
        dc->CreateSolidColorBrush(fillerColor, &materialBrush);
        if (materialBrush) {
            materialBrush->SetOpacity(masterOpacity);
            // [Fix] Ensure corner radius matches exactly to prevent straight-edge leaking
            dc->FillRoundedRectangle(D2D1::RoundedRect(panelRect, glassConfig.cornerRadius, glassConfig.cornerRadius), materialBrush.Get());
        }
        
        // Restore High-end Reflexes
        m_geekGlass.DrawGeekGlassToppings(dc, glassConfig);
    }
    
    // [Visual Consistency] Follow UI theme instead of image luma
    float panelLuma = IsLightThemeActive() ? 1.0f : 0.0f; 
    float unusedBlend;
    const AdaptiveUiPalette palette = BuildAdaptivePalette(panelLuma, &unusedBlend);

    // Create base brushes
    ComPtr<ID2D1SolidColorBrush> brushMain;
    dc->CreateSolidColorBrush(palette.foreground, &brushMain);
    
    // Buttons
    m_panelCloseRect = D2D1::RectF(startX + width - 20.0f * s, startY + 4.0f * s, startX + width - 4.0f * s, startY + 20.0f * s);
    dc->DrawText(L"x", 1, m_panelFormat.Get(), D2D1::RectF(m_panelCloseRect.left + 4.0f * s, m_panelCloseRect.top, m_panelCloseRect.right, m_panelCloseRect.bottom), brushMain.Get());
    
    m_panelToggleRect = D2D1::RectF(startX + width - 40.0f * s, startY + 4.0f * s, startX + width - 24.0f * s, startY + 20.0f * s);
    dc->DrawText(L"-", 1, m_panelFormat.Get(), D2D1::RectF(m_panelToggleRect.left + 5.0f * s, m_panelToggleRect.top, m_panelToggleRect.right, m_panelToggleRect.bottom), brushMain.Get());

    // Grid
    float gridStartY = startY + 26.0f * s;
    DrawInfoGrid(dc, startX + padding, gridStartY, width - padding * 2, palette);
    
    float currentY = startY + 26.0f * s + (float)m_infoGrid.size() * GRID_ROW_HEIGHT * s + 6.0f * s;

    // Histogram
    if (g_runtime.InfoPanelExpanded && showHistogram && !g_currentMetadata.HistR.empty()) {
        float histH = 70.0f * s;
        DrawHistogram(dc, D2D1::RectF(startX + padding, currentY, startX + width - padding, currentY + histH));
        currentY += 80.0f * s;
    }
    
    // GPS
    m_gpsLinkRect = {}; 
    m_gpsCoordRect = {};
    if (g_currentMetadata.HasGPS && showGPS) {
        float gpsY = currentY;
        
        wchar_t gpsBuf[128];
        swprintf_s(gpsBuf, L"GPS: %.5f, %.5f", g_currentMetadata.Latitude, g_currentMetadata.Longitude);
        m_gpsCoordRect = D2D1::RectF(startX + padding, gpsY, startX + width - padding, gpsY + 18.0f * s);
        dc->DrawText(gpsBuf, (UINT32)wcslen(gpsBuf), m_panelFormat.Get(), m_gpsCoordRect, brushMain.Get());
        
        float line2Y = gpsY + 20.0f * s;
        if (g_currentMetadata.Altitude != 0) {
            wchar_t altBuf[64]; swprintf_s(altBuf, L"Alt: %.1fm", g_currentMetadata.Altitude);
            dc->DrawText(altBuf, (UINT32)wcslen(altBuf), m_panelFormat.Get(), D2D1::RectF(startX + padding, line2Y, startX + width - 90.0f * s, line2Y + 18.0f * s), brushMain.Get());
        }
        
        m_gpsLinkRect = D2D1::RectF(startX + width - 85.0f * s, line2Y, startX + width - padding, line2Y + 18.0f * s);
        ComPtr<ID2D1SolidColorBrush> brushLink;
        dc->CreateSolidColorBrush(palette.accent, &brushLink);
        dc->DrawText(L"OpenMap", 7, m_panelFormat.Get(), m_gpsLinkRect, brushLink.Get());
        currentY += 45.0f * s;
    }
}

void UIRenderer::DrawGridTooltip(ID2D1DeviceContext* dc) {
    if (!m_panelFormat) return;
    InfoRow row;
    if (m_hoverRowIndex >= 0 && m_hoverRowIndex < (int)m_infoGrid.size()) {
        row = m_infoGrid[m_hoverRowIndex];
        if (!row.isTruncated || row.fullText.empty()) return;
    } else if (m_hoverRowIndex <= -2) { // Changed to <= -2 to pick up unique IDs like -100
        row = m_hoverInfoRow;
        if (row.fullText.empty()) return;
    } else {
        return;
    }
    
    const float s = m_uiScale;
    float x = (float)m_lastMousePos.x + 10.0f * s;
    float y = (float)m_lastMousePos.y + 20.0f * s;
    
    float textWidth = MeasureTextWidth(row.fullText);
    float boxWidth = std::min(textWidth + 12.0f * s, 400.0f * s);
    float padding = 6.0f * s;
    float boxHeight = MeasureTextHeight(row.fullText, m_panelFormat.Get(), boxWidth - padding * 2) + padding * 2;
    
    if (x + boxWidth > m_width - 10.0f * s) x = m_width - boxWidth - 10.0f * s;
    if (y + boxHeight > m_height - 10.0f * s) y = m_height - boxHeight - 10.0f * s;
    
    D2D1_RECT_F boxRect = D2D1::RectF(x, y, x + boxWidth, y + boxHeight);
    
    ComPtr<ID2D1SolidColorBrush> brushBg, brushBorder, brushText;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.1f, 0.1f, 0.12f, 0.95f), &brushBg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.4f, 0.4f, 0.45f), &brushBorder);
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &brushText);
    
    dc->FillRoundedRectangle(D2D1::RoundedRect(boxRect, 4.0f * s, 4.0f * s), brushBg.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(boxRect, 4.0f * s, 4.0f * s), brushBorder.Get(), 1.0f * s);
    
    D2D1_RECT_F textRect = D2D1::RectF(x + padding, y + 2.0f * s, x + boxWidth - padding, y + boxHeight);
    dc->DrawText(row.fullText.c_str(), (UINT32)row.fullText.length(), m_panelFormat.Get(), textRect, brushText.Get());
}

void UIRenderer::DrawNavIndicators(ID2D1DeviceContext* dc) {
    // Only draw for Edge Arrow mode (ClickNavZone == 0 && NavIndicator == 0)
    if (g_config.NavIndicator != 0 || g_config.ClickNavZone != 0) return;
    if (g_viewState.CompareActive && g_config.DisableEdgeNavInCompare) return;
    bool isFullGridGallery = g_gallery.IsVisible() && g_gallery.GetMode() == GalleryMode::FullGrid;
    if (g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || isFullGridGallery || g_imagePath.empty()) return;

    const float s = m_uiScale;
    float circleRadius = 16.0f * s;
    float arrowSize = 8.0f * s;
    float strokeWidth = 2.0f * s;
    float margin = 32.0f * s;

    bool isLight = IsLightThemeActive();
    float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;

    ComPtr<ID2D1SolidColorBrush> brushArrow;
    D2D1_COLOR_F arrowColor = isLight ? D2D1::ColorF(0.12f, 0.12f, 0.14f, 0.95f) : D2D1::ColorF(0.98f, 0.98f, 0.98f, 0.95f);
    dc->CreateSolidColorBrush(arrowColor, &brushArrow);

    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;

    auto drawArrow = [&](float arrowCenterX, float arrowCenterY, bool isLeft) {
        D2D1_RECT_F circleBounds = D2D1::RectF(arrowCenterX - circleRadius, arrowCenterY - circleRadius, arrowCenterX + circleRadius, arrowCenterY + circleRadius);
        D2D1_ELLIPSE ellipse = D2D1::Ellipse(D2D1::Point2F(arrowCenterX, arrowCenterY), circleRadius, circleRadius);

        ComPtr<ID2D1Layer> layer;
        bool useLayer = false;
        if (SUCCEEDED(dc->CreateLayer(&layer))) {
            D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters();
            params.contentBounds = circleBounds;
            float shadowMargin = 60.0f * s;
            params.contentBounds.left -= shadowMargin;
            params.contentBounds.top -= shadowMargin;
            params.contentBounds.right += shadowMargin;
            params.contentBounds.bottom += shadowMargin;
            params.opacity = 1.0f;
            dc->PushLayer(params, layer.Get());
            useLayer = true;
        }

        if (m_bgCommandList) {
            std::string key = isLeft ? "Arrow_Left" : "Arrow_Right";
            auto& geekGlass = GetGlassEngine(key);
            geekGlass.InitializeResources(dc);
            QuickView::UI::GeekGlass::GeekGlassConfig config;
            config.theme = isLight ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
            config.panelBounds = circleBounds;
            config.cornerRadius = circleRadius;
            config.enableGeekGlass = g_config.EnableGeekGlass;
            config.tintProfile = g_config.GlassTintProfile;
            config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
            config.tintAlpha = g_config.GlassTintAlpha;
            config.specularOpacity = g_config.GlassSpecularOpacity;
            config.blurStandardDeviation = g_config.GlassBlurSigma * s;
            config.opacity = masterOpacity;
            if (g_config.EnableGeekGlass) {
                config.opacity = masterOpacity;
            }
            config.strokeWeight = g_config.GetVectorStrokeWeight() * s;
            config.shadowOpacity = g_config.GlassShadowOpacity;
            config.pBackgroundCommandList = m_bgCommandList.Get();
            config.backgroundTransform = m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity();
            
            geekGlass.DrawGeekGlassPanel(dc, config);

            // [Material Booster Layer] Consistent with Toolbar & Window Controls
            if (g_config.EnableGeekGlass) {
                D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
                ComPtr<ID2D1SolidColorBrush> boosterBrush;
                dc->CreateSolidColorBrush(D2D1::ColorF(fillerColor.r, fillerColor.g, fillerColor.b, masterOpacity), &boosterBrush);
                dc->FillEllipse(ellipse, boosterBrush.Get());
                
                geekGlass.DrawGeekGlassToppings(dc, config);
            }
        } else {
            ComPtr<ID2D1SolidColorBrush> fallbackBrush;
            D2D1_COLOR_F fallbackColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, masterOpacity) : D2D1::ColorF(0.08f, 0.08f, 0.10f, masterOpacity);
            dc->CreateSolidColorBrush(fallbackColor, &fallbackBrush);
            dc->FillEllipse(ellipse, fallbackBrush.Get());
        }

        ComPtr<ID2D1PathGeometry> path;
        factory->CreatePathGeometry(&path);
        ComPtr<ID2D1GeometrySink> sink;
        path->Open(&sink);

        if (isLeft) {
            sink->BeginFigure(D2D1::Point2F(arrowCenterX + arrowSize * 0.3f, arrowCenterY - arrowSize * 0.7f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(arrowCenterX - arrowSize * 0.3f, arrowCenterY));
            sink->AddLine(D2D1::Point2F(arrowCenterX + arrowSize * 0.3f, arrowCenterY + arrowSize * 0.7f));
        } else {
            sink->BeginFigure(D2D1::Point2F(arrowCenterX - arrowSize * 0.3f, arrowCenterY - arrowSize * 0.7f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(arrowCenterX + arrowSize * 0.3f, arrowCenterY));
            sink->AddLine(D2D1::Point2F(arrowCenterX - arrowSize * 0.3f, arrowCenterY + arrowSize * 0.7f));
        }
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();

        D2D1_STROKE_STYLE_PROPERTIES strokeProps = {};
        strokeProps.startCap = D2D1_CAP_STYLE_ROUND;
        strokeProps.endCap = D2D1_CAP_STYLE_ROUND;
        strokeProps.lineJoin = D2D1_LINE_JOIN_ROUND;

        ComPtr<ID2D1StrokeStyle> strokeStyle;
        factory->CreateStrokeStyle(strokeProps, nullptr, 0, &strokeStyle);

        dc->DrawGeometry(path.Get(), brushArrow.Get(), strokeWidth, strokeStyle.Get());
        if (useLayer) dc->PopLayer();
    };

    if (g_viewState.CompareActive) {
        if (g_config.DisableEdgeNavInCompare) return;
        float splitRatio = g_viewState.CompareSplitRatio;
        if (splitRatio <= 0.05f || splitRatio >= 0.95f) splitRatio = 0.5f;
        float splitX = m_width * splitRatio;
        float leftW = splitX;
        float rightW = m_width - splitX;
        float arrowCenterY = m_height * 0.5f;
        bool drawn = false;

        if (g_viewState.EdgeHoverLeft != 0 && leftW > 1.0f) {
            float arrowCenterX = (g_viewState.EdgeHoverLeft == -1)
                ? margin
                : (splitX - margin);
            drawArrow(arrowCenterX, arrowCenterY, g_viewState.EdgeHoverLeft == -1);
            drawn = true;
        }
        if (g_viewState.EdgeHoverRight != 0 && rightW > 1.0f) {
            float arrowCenterX = (g_viewState.EdgeHoverRight == -1)
                ? (splitX + margin)
                : (m_width - margin);
            drawArrow(arrowCenterX, arrowCenterY, g_viewState.EdgeHoverRight == -1);
            drawn = true;
        }
        if (!drawn) return;
        return;
    }

    if (!g_viewState.EdgeHoverState) return;

    float arrowCenterY = m_height * 0.5f;
    float arrowCenterX = (g_viewState.EdgeHoverState == -1) ? margin : (m_width - margin);
    drawArrow(arrowCenterX, arrowCenterY, g_viewState.EdgeHoverState == -1);
}

void UIRenderer::DrawComparePaneIndicator(ID2D1DeviceContext* dc, HWND hwnd) {
    int pane = 0;
    float splitRatio = 0.5f;
    bool isWipe = false;
    if (!GetCompareIndicatorState(pane, splitRatio, isWipe)) return;

    if (m_width < 20.0f || m_height < 20.0f) return;

    const float s = m_uiScale;
    float padX = 0.0f;
    float padY = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, padX, padY);

    const float drawWidth = (float)m_width - padX * 2.0f;
    const float drawHeight = (float)m_height - padY * 2.0f;
    const auto insets = g_gallery.GetPinnedViewportInsets((float)m_height);
    const float effTop = (std::max)(padY, insets.top);
    const float effBottom = (std::min)(padY + drawHeight, (float)m_height - insets.bottom);
    const float effHeight = effBottom - effTop;
    if (drawWidth < 40.0f || effHeight < 40.0f) return;

    const float margin = (std::min)(5.0f * s, (std::min)(drawWidth, effHeight) * 0.1f);
    const float thickness = 3.0f * s;
    const float armLen = (std::min)(11.0f * s, (std::min)(drawWidth, effHeight) * 0.25f);

    const bool hasRoundCorner = (SystemInfo::IsWindows11OrGreater() && !m_isFullscreen && !IsZoomed(hwnd) && g_config.RoundedCorners);
    const float cornerR = (std::min)(hasRoundCorner ? (5.0f * s) : (3.0f * s), armLen * 0.6f);

    D2D1_COLOR_F accentClr = QuickView::UI::Theme::GetThemePalette().accentFill;
    ComPtr<ID2D1SolidColorBrush> brush;
    dc->CreateSolidColorBrush(accentClr, &brush);
    if (!brush) return;

    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;

    if (!m_roundStrokeStyle) {
        D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND);
        factory->CreateStrokeStyle(strokeProps, nullptr, 0, &m_roundStrokeStyle);
    }

    auto drawCornerBracket = [&](float x0, float y0, float dirX, float dirY) {
        ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(factory->CreatePathGeometry(&geo)) || !geo) return;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(&sink)) || !sink) return;

        const D2D1_POINT_2F pStart = D2D1::Point2F(x0 + dirX * armLen, y0);
        const D2D1_POINT_2F pArcStart = D2D1::Point2F(x0 + dirX * cornerR, y0);
        const D2D1_POINT_2F pArcEnd = D2D1::Point2F(x0, y0 + dirY * cornerR);
        const D2D1_POINT_2F pEnd = D2D1::Point2F(x0, y0 + dirY * armLen);

        const D2D1_SWEEP_DIRECTION sweep = (dirX * dirY > 0.0f)
            ? D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE
            : D2D1_SWEEP_DIRECTION_CLOCKWISE;

        sink->BeginFigure(pStart, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(pArcStart);
        sink->AddArc(D2D1::ArcSegment(
            pArcEnd,
            D2D1::SizeF(cornerR, cornerR),
            0.0f,
            sweep,
            D2D1_ARC_SIZE_SMALL));
        sink->AddLine(pEnd);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (FAILED(sink->Close())) return;

        dc->DrawGeometry(geo.Get(), brush.Get(), thickness, m_roundStrokeStyle.Get());
    };

    const float topY = effTop + margin;
    const float botY = effBottom - margin;

    if (pane == 0) {
        const float leftX = padX + margin;
        drawCornerBracket(leftX, topY, 1.0f, 1.0f);   // Top-left inset corner
        drawCornerBracket(leftX, botY, 1.0f, -1.0f);  // Bottom-left inset corner
    } else {
        const float rightX = padX + drawWidth - margin;
        const bool controlsVisible = (m_showControls || m_winCtrlHover != -1);
        if (!controlsVisible) {
            drawCornerBracket(rightX, topY, -1.0f, 1.0f); // Top-right inset corner (hidden when WindowControls pill is shown)
        }
        drawCornerBracket(rightX, botY, -1.0f, -1.0f);     // Bottom-right inset corner
    }
}

namespace {
/*
    static std::wstring FormatBytesShortLocal(UINT64 bytes) {
        const double kb = 1024.0;
        const double mb = kb * 1024.0;
        const double gb = mb * 1024.0;
        wchar_t buf[64]{};
        if (bytes >= (UINT64)gb) {
            swprintf_s(buf, L"%.2f GB", bytes / gb);
        } else if (bytes >= (UINT64)mb) {
            swprintf_s(buf, L"%.2f MB", bytes / mb);
        } else if (bytes >= (UINT64)kb) {
            swprintf_s(buf, L"%.2f KB", bytes / kb);
        } else {
            swprintf_s(buf, L"%llu B", (unsigned long long)bytes);
        }
        return buf;
    }
*/

/*
    static std::wstring FormatDouble(double value, int decimals = 2) {
        wchar_t buf[64]{};
        swprintf_s(buf, L"%.*f", decimals, value);
        return buf;
    }
*/

    static std::wstring ExtractBitDepth(const std::wstring& details) {
        size_t pos = details.find(L"-bit");
        if (pos == std::wstring::npos) return L"-";
        size_t start = pos;
        while (start > 0 && iswdigit(details[start - 1])) start--;
        if (start == pos) return L"-";
        return details.substr(start, pos - start) + L"-bit";
    }

    static std::wstring ExtractChroma(const std::wstring& details, int& rank) {
        const std::wstring tokens[] = { L"4:4:4", L"4:2:2", L"4:2:0", L"4:0:0" };
        const int ranks[] = { 3, 2, 1, 0 };
        for (size_t i = 0; i < 4; ++i) {
            if (details.contains(tokens[i])) {
                rank = ranks[i];
                return tokens[i];
            }
        }
        rank = -1;
        return L"-";
    }

    static std::wstring ExtractQualityEstimate(const std::wstring& details) {
        size_t pos = details.find(L"Q~");
        size_t tokenLen = 2;
        if (pos == std::wstring::npos) {
            pos = details.find(L"Q=");
            tokenLen = 2;
        }
        if (pos == std::wstring::npos) return L"-";
        size_t end = pos + tokenLen;
        while (end < details.size() && iswdigit(details[end])) end++;
        if (end == pos + tokenLen) return L"-";
        return L"Q~" + details.substr(pos + tokenLen, end - (pos + tokenLen));
    }

    static bool HasFormatFlag(const std::wstring& details, const wchar_t* token) {
        return token && *token && details.contains(token);
    }

    static std::wstring BuildFormatFlagsSummary(const std::wstring& details) {
        std::wstring summary;
        auto append = [&](const wchar_t* token) {
            if (!HasFormatFlag(details, token)) return;
            if (!summary.empty()) summary += L" ";
            summary += token;
        };

        append(L"Lossless");
        append(L"Lossy");
        append(L"Alpha");
        append(L"Anim");
        append(L"Prog");
        append(L"Scaled");
        return summary;
    }

    static std::wstring StripQualityFromFormatDetails(const std::wstring& details) {
        std::wstring stripped = details;
        size_t pos = stripped.find(L"Q~");
        size_t tokenLen = 2;
        if (pos == std::wstring::npos) {
            pos = stripped.find(L"Q=");
            tokenLen = 2;
        }
        if (pos == std::wstring::npos) return stripped;

        size_t end = pos + tokenLen;
        while (end < stripped.size() && iswdigit(stripped[end])) end++;
        while (end < stripped.size() && stripped[end] == L' ') end++;

        if (pos > 0 && stripped[pos - 1] == L' ') pos--;
        stripped.erase(pos, end - pos);

        while (stripped.contains(L"  ")) {
            stripped.replace(stripped.find(L"  "), 2, L" ");
        }
        if (!stripped.empty() && stripped.front() == L' ') stripped.erase(stripped.begin());
        if (!stripped.empty() && stripped.back() == L' ') stripped.pop_back();
        return stripped;
    }

    static void AppendFormatToken(std::wstring& target, const std::wstring& token) {
        if (token.empty()) return;
        if (!target.empty()) target += L" ";
        target += token;
    }
}

void UIRenderer::DrawCompareInfoHUD(ID2D1DeviceContext* dc) {
    const float s = GetInfoPanelScale();
    const float sUI = m_uiScale; // Window-level geometry (neck/hotspot) uses system DPI scale
    if (!g_runtime.ShowCompareInfo) {
        m_lastHUDRect = {};
        return;
    }
    
    extern GalleryOverlay g_gallery;
    if (g_gallery.IsVisible() || g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || AppContext::GetInstance().Dialog.IsVisible) {
        m_lastHUDRect = {};
        m_hudToggleLiteRect = {};
        m_panelToggleRect = {};
        m_panelCloseRect = {};
        return;
    }
    CImageLoader::ImageMetadata leftMeta, rightMeta;
    if (!GetCompareInfoSnapshot(leftMeta, rightMeta)) return;

    EnsureTextFormats();
    if (!m_panelFormat) return;

    // --- LITE MODE (Single Line, Center Aligned) ---
    if (g_runtime.CompareHudMode == 0) {
        int pane = 0; float splitRatio = 0.5f; bool isWipe = false;
        GetCompareIndicatorState(pane, splitRatio, isWipe);
        float splitX = m_width * splitRatio;

        struct LiteMetric {
            std::wstring label;
            std::wstring val;
            bool isWinner = false;
        };

        auto buildMetrics = [&](const CImageLoader::ImageMetadata& m, const std::wstring& path, const CImageLoader::ImageMetadata& other, float maxFileW = 0.0f) {
            std::vector<LiteMetric> v;
            std::vector<std::wstring> configItems = SplitString(g_config.InfoPanelLiteItemsCompare, L',');

            for (const auto& itemKey : configItems) {
                auto valOpt = FormatLiteField(itemKey, m, path, &other, s, this, maxFileW);
                if (valOpt.has_value()) {
                    bool win = false;
                    if (itemKey == L"Size") {
                        UINT64 myArea = (m.HasSr && m.SrWidth > 0) ? ((UINT64)m.SrWidth * m.SrHeight) : ((UINT64)m.Width * m.Height);
                        UINT64 otherArea = (other.HasSr && other.SrWidth > 0) ? ((UINT64)other.SrWidth * other.SrHeight) : ((UINT64)other.Width * other.Height);
                        win = myArea > otherArea;
                    }
                    else if (itemKey == L"Disk") {
                        win = m.FileSize > other.FileSize;
                    }
                    else if (itemKey == L"Sharp") {
                        win = m.HasSharpness && other.HasSharpness && (m.Sharpness > other.Sharpness);
                    }
                    else if (itemKey == L"Ent") {
                        win = m.HasEntropy && other.HasEntropy && (m.Entropy > other.Entropy);
                    }
                    else if (itemKey == L"Rating") {
                        auto getStars = [](const std::wstring& p, const CImageLoader::ImageMetadata& meta) {
                            const std::wstring realPath = p.empty() ? meta.SourcePath : p;
                            if (realPath.empty()) return 0;
                            const auto r = g_ratingStore.TryGet(FileNavigator::PathToImageID(realPath));
                            return r ? r->stars : 0;
                        };
                        int myStars = getStars(path, m);
                        int otherStars = getStars(other.SourcePath, other);
                        win = (myStars > otherStars && myStars > 0);
                    }
                    v.push_back({ L"", *valOpt, win });
                }
            }
            return v;
        };

        auto leftMetrics = buildMetrics(leftMeta, leftMeta.SourcePath, rightMeta, 0.0f);
        auto rightMetrics = buildMetrics(rightMeta, rightMeta.SourcePath, leftMeta, 0.0f);

        // Layout and Geometry (Synced with DrawCompactInfo)
        float y = 16.0f * s;
        float paddingLeft = 12.0f * s;
        float paddingRight = 12.0f * s;
        float paddingTop = 1.0f * s;
        float itemHeight = 20.0f * s;
        float totalHeight = 22.0f * s;
        float gap = 8.0f * s;
        float centerGap = 16.0f * s;
        
        float btnTop = y + 3.0f * s;
        float btnBottom = btnTop + 16.0f * s;

        float sepW = g_config.InfoPanelLiteSeparator.empty() ? 0.0f : MeasureTextWidth(g_config.InfoPanelLiteSeparator, m_panelFormat.Get());
        
        auto GetMetricsTotalWidth = [&](const std::vector<LiteMetric>& metrics) -> float {
            if (metrics.empty()) return 0.0f;
            float total = 0.0f;
            for (size_t i = 0; i < metrics.size(); ++i) {
                total += MeasureTextWidth(metrics[i].val, m_panelFormat.Get());
                if (i < metrics.size() - 1) {
                    total += g_config.InfoPanelLiteSeparator.empty() ? gap : sepW;
                }
            }
            return total;
        };

        float leftTotalW = GetMetricsTotalWidth(leftMetrics);
        float rightTotalW = GetMetricsTotalWidth(rightMetrics);

        // Calculate available physical boundaries
        float margin = 8.0f * s;
        float winCtrlW = GetWindowControlsWidth();
        float maxRightX = (float)m_width - winCtrlW - margin;
        float minLeftX = margin;

        // Dynamic truncation for Left Metrics if width is insufficient
        float maxLeftAllowedTextW = (splitX - centerGap) - (minLeftX + paddingLeft);
        if (leftTotalW > maxLeftAllowedTextW && maxLeftAllowedTextW > 0.0f) {
            auto fullLeftFileOpt = FormatLiteField(L"File", leftMeta, leftMeta.SourcePath, &rightMeta, s, this, 0.0f);
            if (fullLeftFileOpt.has_value()) {
                float fullLeftFileW = MeasureTextWidth(*fullLeftFileOpt, m_panelFormat.Get());
                float otherLeftW = leftTotalW - fullLeftFileW;
                float targetLeftFileW = maxLeftAllowedTextW - otherLeftW;
                targetLeftFileW = (std::max)(30.0f * s, targetLeftFileW);

                leftMetrics = buildMetrics(leftMeta, leftMeta.SourcePath, rightMeta, targetLeftFileW);
                leftTotalW = GetMetricsTotalWidth(leftMetrics);
            }
        }

        // Dynamic truncation for Right Metrics if width is insufficient
        float maxRightAllowedTextW = (maxRightX - 58.0f * s) - (splitX + centerGap);
        if (rightTotalW > maxRightAllowedTextW && maxRightAllowedTextW > 0.0f) {
            auto fullRightFileOpt = FormatLiteField(L"File", rightMeta, rightMeta.SourcePath, &leftMeta, s, this, 0.0f);
            if (fullRightFileOpt.has_value()) {
                float fullRightFileW = MeasureTextWidth(*fullRightFileOpt, m_panelFormat.Get());
                float otherRightW = rightTotalW - fullRightFileW;
                float targetRightFileW = maxRightAllowedTextW - otherRightW;
                targetRightFileW = (std::max)(30.0f * s, targetRightFileW);

                rightMetrics = buildMetrics(rightMeta, rightMeta.SourcePath, leftMeta, targetRightFileW);
                rightTotalW = GetMetricsTotalWidth(rightMetrics);
            }
        }

        // Calculate panel dimensions
        float leftTextStart = splitX - centerGap - leftTotalW;
        float rightTextStart = splitX + centerGap;
        float rightTextEnd = rightTextStart + rightTotalW;

        // Expand Button [+] -> draw as "+"
        float toggleLeft = rightTextEnd + 8.0f * s;
        float toggleRight = toggleLeft + 16.0f * s;
        m_panelToggleRect = D2D1::RectF(toggleLeft, btnTop, toggleRight, btnBottom);

        // Close Button [x] -> draw as "x"
        float closeLeft = toggleRight + 6.0f * s;
        float closeRight = closeLeft + 16.0f * s;
        m_panelCloseRect = D2D1::RectF(closeLeft, btnTop, closeRight, btnBottom);

        D2D1_RECT_F panelRect = D2D1::RectF(
            leftTextStart - paddingLeft,
            y,
            closeRight + paddingRight,
            y + totalHeight);

        // Smart Overlap Avoidance: Hide if overlaps with top gallery trigger hotspot
        float cx = m_width / 2.0f;
        float neckH = 40.0f * sUI;
        float neckW = 200.0f * sUI;
        extern GalleryOverlay g_gallery;
        bool isInNeck = (m_lastMousePos.y >= 0 && m_lastMousePos.y < neckH &&
                         m_lastMousePos.x >= cx - neckW && m_lastMousePos.x <= cx + neckW);
        bool isHotspotShowing = !g_imagePath.empty() && !g_gallery.IsVisible() && !g_settingsOverlay.IsVisible() && !g_helpOverlay.IsVisible() && !g_cropState.IsActive && (g_config.GalleryTriggerMode == 1 || g_config.GalleryTriggerMode == 2) && (m_width >= 300.0f * sUI) && (m_height >= 200.0f * sUI) && isInNeck;
        bool overlapsHotspot = (panelRect.top < neckH && panelRect.right > cx - neckW && panelRect.left < cx + neckW);
        bool isMouseInPanel = (m_lastMousePos.x >= panelRect.left && m_lastMousePos.x <= panelRect.right && 
                               m_lastMousePos.y >= panelRect.top && m_lastMousePos.y <= panelRect.bottom);
        if (isHotspotShowing && overlapsHotspot && !isMouseInPanel) {
            m_lastHUDRect = {};
            m_hudToggleLiteRect = {};
            return;
        }

        // --- Render Background Glass (Single Connected Panel) ---
        auto drawGlassBackground = [&](const D2D1_RECT_F& targetRect) {
            QuickView::UI::GeekGlass::GeekGlassConfig glassConfig;
            glassConfig.theme = IsLightThemeActive() ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
            glassConfig.panelBounds = targetRect;
            glassConfig.cornerRadius = 6.0f * s;
            glassConfig.enableGeekGlass = g_config.EnableGeekGlass;
            glassConfig.tintProfile = g_config.GlassTintProfile;
            glassConfig.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
            glassConfig.tintAlpha = g_config.GlassTintAlpha;
            glassConfig.specularOpacity = g_config.GlassSpecularOpacity;
            glassConfig.blurStandardDeviation = g_config.GlassBlurSigma * s;
            glassConfig.opacity = g_config.GlassPanelsOpacity / 100.0f;
            glassConfig.strokeWeight = g_config.GetVectorStrokeWeight() * s;
            glassConfig.shadowOpacity = g_config.GlassShadowOpacity;
            glassConfig.pBackgroundCommandList = m_bgCommandList.Get();
            if (m_compEngine) {
                glassConfig.backgroundTransform = m_compEngine->GetScreenTransform();
            }
            
            m_geekGlass.DrawGeekGlassPanel(dc, glassConfig);

            if (g_config.EnableGeekGlass) {
                float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;
                ComPtr<ID2D1SolidColorBrush> materialBrush;
                
                bool isLight = IsLightThemeActive();
                D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
                
                dc->CreateSolidColorBrush(fillerColor, &materialBrush);
                if (materialBrush) {
                    materialBrush->SetOpacity(masterOpacity);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(targetRect, glassConfig.cornerRadius, glassConfig.cornerRadius), materialBrush.Get());
                }
                
                m_geekGlass.DrawGeekGlassToppings(dc, glassConfig);
            }
        };

        drawGlassBackground(panelRect);

        // Theme-aware Text Colors (Synced with DrawCompactInfo)
        float panelLuma = IsLightThemeActive() ? 1.0f : 0.0f;
        float unusedBlend;
        const AdaptiveUiPalette leftPalette = BuildAdaptivePalette(panelLuma, &unusedBlend);
        const AdaptiveUiPalette rightPalette = BuildAdaptivePalette(panelLuma, &unusedBlend);

        ComPtr<ID2D1SolidColorBrush> leftTextBrush, leftWinBrush;
        ComPtr<ID2D1SolidColorBrush> rightTextBrush, rightWinBrush, rightYellowBrush, rightRedBrush;
        dc->CreateSolidColorBrush(leftPalette.foreground, &leftTextBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.2f, 0.9f, 0.4f), &leftWinBrush);
        dc->CreateSolidColorBrush(rightPalette.foreground, &rightTextBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.2f, 0.9f, 0.4f), &rightWinBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.7f, 0.0f, 1.0f), &rightYellowBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.35f, 0.35f, 1.0f), &rightRedBrush);
        m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        m_panelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        auto DrawMetrics = [&](const std::vector<LiteMetric>& metrics, float startX, bool alignRight,
                               ID2D1SolidColorBrush* textBrush,
                               ID2D1SolidColorBrush* winBrush) {
            float currentX = startX;
            float totalW = GetMetricsTotalWidth(metrics);
            if (alignRight) {
                currentX = startX - totalW;
            }

            for (size_t i = 0; i < metrics.size(); ++i) {
                const auto& m = metrics[i];
                float tw = MeasureTextWidth(m.val, m_panelFormat.Get());
                D2D1_RECT_F r = D2D1::RectF(currentX, y + paddingTop, currentX + tw, y + paddingTop + itemHeight);
                ID2D1SolidColorBrush* b = m.isWinner ? winBrush : textBrush;
                
                if (m.val.find(L'\u2605') != std::wstring::npos) {
                    ComPtr<IDWriteTextLayout> metricLayout;
                    if (m_dwriteFactory && m_panelFormat) {
                        m_dwriteFactory->CreateTextLayout(
                            m.val.c_str(), (UINT32)m.val.length(),
                            m_panelFormat.Get(), tw, itemHeight, &metricLayout
                        );
                    }
                    if (metricLayout) {
                        ComPtr<ID2D1SolidColorBrush> starAccentBrush;
                        D2D1_COLOR_F accentClr = QuickView::UI::Theme::GetThemePalette().accentText;
                        dc->CreateSolidColorBrush(accentClr, &starAccentBrush);
                        ApplyStarAccent(metricLayout.Get(), m.val, starAccentBrush.Get());
                        dc->DrawTextLayout(D2D1::Point2F(r.left, r.top), metricLayout.Get(), b);
                    } else {
                        dc->DrawText(m.val.c_str(), (UINT32)m.val.length(), m_panelFormat.Get(), r, b);
                    }
                } else {
                    dc->DrawText(m.val.c_str(), (UINT32)m.val.length(), m_panelFormat.Get(), r, b);
                }
                currentX += tw;

                if (i < metrics.size() - 1) {
                    if (!g_config.InfoPanelLiteSeparator.empty()) {
                        D2D1_RECT_F sepRect = D2D1::RectF(currentX, y + paddingTop, currentX + sepW, y + paddingTop + itemHeight);
                        dc->DrawText(g_config.InfoPanelLiteSeparator.c_str(), (UINT32)g_config.InfoPanelLiteSeparator.length(), m_panelFormat.Get(), sepRect, textBrush);
                        currentX += sepW;
                    } else {
                        currentX += gap;
                    }
                }
            }
        };

        DrawMetrics(leftMetrics, splitX - centerGap, true, leftTextBrush.Get(), leftWinBrush.Get());
        DrawMetrics(rightMetrics, splitX + centerGap, false, rightTextBrush.Get(), rightWinBrush.Get());

        // Draw expand button "+" and close button "x" with warning / danger color
        dc->DrawText(L"+", 1, m_panelFormat.Get(), D2D1::RectF(m_panelToggleRect.left + 4.0f * s, m_panelToggleRect.top, m_panelToggleRect.right, m_panelToggleRect.bottom), rightYellowBrush.Get());
        dc->DrawText(L"x", 1, m_panelFormat.Get(), D2D1::RectF(m_panelCloseRect.left + 4.0f * s, m_panelCloseRect.top, m_panelCloseRect.right, m_panelCloseRect.bottom), rightRedBrush.Get());

        // Update Hit Rect for the whole Lite HUD line (prevent click-through)
        m_lastHUDRect = D2D1::RectF(0, 0, (float)m_width, y + totalHeight);
        m_hudToggleExpandRect = {};
        return;
    }

    // --- NORMAL / FULL MODE ---
    
    // Use centralized row building
    // Note: We need some context for these (like path) if we want tooltips to work fully
    // But for comparison, labeling is key.
    int leftIndex = -1; size_t leftTotal = 0;
    QueryFilePosition(leftMeta.SourcePath, leftIndex, leftTotal);
    int rightIndex = -1; size_t rightTotal = 0;
    QueryFilePosition(rightMeta.SourcePath, rightIndex, rightTotal);

    int currentZoom = GetCurrentZoomPercent();
    bool leftHistR = !leftMeta.HistR.empty();
    bool rightHistR = !rightMeta.HistR.empty();
    
    uint64_t stateHash = 0;
    CombineHash(stateHash, currentZoom);
    CombineHash(stateHash, leftMeta.SourcePath);
    CombineHash(stateHash, rightMeta.SourcePath);
    CombineHash(stateHash, g_config.InfoPanelFullItemsCompare);
    CombineHash(stateHash, leftMeta.IsFullMetadataLoaded);
    CombineHash(stateHash, rightMeta.IsFullMetadataLoaded);
    CombineHash(stateHash, leftHistR);
    CombineHash(stateHash, rightHistR);
    CombineHash(stateHash, leftMeta.HasSharpness);
    CombineHash(stateHash, rightMeta.HasSharpness);
    CombineHash(stateHash, leftMeta.HasEntropy);
    CombineHash(stateHash, rightMeta.HasEntropy);
    CombineHash(stateHash, leftMeta.HasSr);
    if (leftMeta.HasSr) {
        CombineHash(stateHash, leftMeta.SrWidth);
        CombineHash(stateHash, leftMeta.SrHeight);
        CombineHash(stateHash, leftMeta.SrScale);
    }
    CombineHash(stateHash, rightMeta.HasSr);
    if (rightMeta.HasSr) {
        CombineHash(stateHash, rightMeta.SrWidth);
        CombineHash(stateHash, rightMeta.SrHeight);
        CombineHash(stateHash, rightMeta.SrScale);
    }
    CombineHash(stateHash, g_runtime.ShowHdrDetailsExpanded);
    if (const auto r = g_ratingStore.TryGet(FileNavigator::PathToImageID(leftMeta.SourcePath))) {
        CombineHash(stateHash, r->stars);
        CombineHash(stateHash, r->conflict);
        CombineHash(stateHash, (int)r->source);
    } else {
        CombineHash(stateHash, -1);
    }
    if (const auto r = g_ratingStore.TryGet(FileNavigator::PathToImageID(rightMeta.SourcePath))) {
        CombineHash(stateHash, r->stars);
        CombineHash(stateHash, r->conflict);
        CombineHash(stateHash, (int)r->source);
    } else {
        CombineHash(stateHash, -1);
    }
    
    if (m_compareLeftRows.empty() || m_lastCompareStateHash != stateHash) {
        
        m_lastCompareStateHash = stateHash;
        
        m_compareLeftRows = BuildGridRows(leftMeta, leftMeta.SourcePath, true, leftIndex, leftTotal);
        m_compareRightRows = BuildGridRows(rightMeta, rightMeta.SourcePath, true, rightIndex, rightTotal);
    }
    
    auto& leftRows = m_compareLeftRows;
    auto& rightRows = m_compareRightRows;

    // --- Smart Logic (Quality Assessment) ---
    auto GetQualityTag = [](const CImageLoader::ImageMetadata& meta, int& outColor) -> std::wstring {
        outColor = 0; // 0=Good, 1=Bad, 2=Warn
        if (!meta.HasSharpness || !meta.HasEntropy) return L"";
        
        // 1. Fake High-Res Detection (High Res but Extremely Low Sharpness)
        // This is a strong indicator of upscaling, checked first.
        if (meta.Width >= 3000 && meta.Sharpness < 100.0) {
            outColor = 1; // Bad
            return L"⚠️ Fake High-Res";
        }
        
        // 2. Noisy / Raw (Extreme Sharpness and Entropy)
        // Must be checked before "Photo (Perfect)" to avoid being swallowed.
        if (meta.Sharpness > 1000.0 && meta.Entropy > 7.5) {
            outColor = 2; // Warn
            return L"⚡ Noisy / Raw";
        }
        
        // 3. Soft / Blurry (Low Sharpness and Entropy)
        if (meta.Sharpness < 150.0 && meta.Entropy < 6.8) {
            outColor = 2; // Warn
            return L"💨 Soft / Blurry";
        }
        
        // 4. Photo (Perfect) (High Entropy and Solid Sharpness)
        if (meta.Entropy > 7.0 && meta.Sharpness > 400.0) {
            outColor = 0; // Good
            return L"🏆 Photo (Perfect)";
        }
        
        return L"";
    };
    int leftColor = 0, rightColor = 0;
    std::wstring leftTag = GetQualityTag(leftMeta, leftColor);
    std::wstring rightTag = GetQualityTag(rightMeta, rightColor);

	    EnsureTextFormats();
	    if (!m_panelFormat) return;
	
	    // --- Dynamic Height Calculation ---
	    std::vector<std::wstring_view> labels;
    auto addLabels = [&](const std::vector<InfoRow>& r) {
        for (const auto& row : r) {
            if (row.label) {
                if (std::find(labels.begin(), labels.end(), row.label) == labels.end())
                    labels.push_back(row.label);
            }
        }
    };
    addLabels(leftRows);
    addLabels(rightRows);

	    struct Group {
	        std::wstring_view name;
	        std::vector<std::wstring_view> labels;
		    };
		    std::vector<Group> hudGroups;
			    auto GetHudRowText = [](const InfoRow* row) -> std::wstring {
			        if (!row) return L"";
			        if (row->label && wcscmp(row->label, L"Size") == 0) return row->valueMain + row->valueSub;
			        if (row->valueSub.empty()) return row->valueMain;
			        if (row->valueMain.empty()) return row->valueSub;
			        return row->valueMain + L" " + row->valueSub;
			    };
			    int hudMode = g_runtime.CompareHudMode; // 0=Lite, 1=Normal, 2=Full

	    if (hudMode == 0) {
	        // Lite Mode
	        hudGroups = {
	            { L"LITE MODE", { L"File", L"RAW", L"Rating", L"Size", L"Disk", L"Sharp", L"Ent", L"BPP", L"Date", L"HDR" } }
	        };
	    } else {
	        hudGroups = {
	            { AppStrings::g.HUD_Group_Physical, { L"File", L"RAW", L"Rating", L"Size", L"Disk", L"Date", L"Format" } },
	            { AppStrings::g.HUD_Group_Scientific, { L"Sharp", L"Ent", L"BPP" } }
	        };
	        if (hudMode == 2) {
	            // Full mode includes optics plus richer encoding/color information.
	            hudGroups.push_back({ AppStrings::g.HUD_Group_Encoding, { L"Camera", L"Exp", L"Lens", L"Focal", L"Profile", L"Flash", L"W.Bal", L"Meter", L"Prog", L"Program" } });
	            hudGroups.push_back({ L"HDR & GainMap", { L"HDR Pro", L"D.Range", L"BitDepth", L"Transfer", L"Gamut", L"MaxCLL", L"MaxFALL", L"Mastering", L"Pipeline", L"ImagePeak", L"Display", L"Base", L"GainMap", L"GainRatio", L"Blend" } });
	        }
	    }

		    const float rowH = 20.0f * s;
		    const float padding = 6.0f * s;
		    const float headerH = (leftTag.empty() && rightTag.empty()) ? 0 : 24.0f * s;
		    const float labelW = 64.0f * s;
		    const float valGap = 4.0f * s;

			    float desiredValW = 120.0f * s;
			    const InfoRow* leftSizeRow = nullptr;
			    const InfoRow* rightSizeRow = nullptr;
			    for (const auto& r : leftRows) if (r.label && wcscmp(r.label, L"Size") == 0) { leftSizeRow = &r; break; }
			    for (const auto& r : rightRows) if (r.label && wcscmp(r.label, L"Size") == 0) { rightSizeRow = &r; break; }
			    std::wstring leftSizeText = GetHudRowText(leftSizeRow);
			    std::wstring rightSizeText = GetHudRowText(rightSizeRow);
			    float sizeArrowReserve = MeasureTextWidth(L" ↑", m_panelFormat.Get()) + 4.0f * s;
			    float sizeSafetyPadding = 6.0f * s;
			    if (!leftSizeText.empty()) desiredValW = (std::max)(desiredValW, MeasureTextWidth(leftSizeText, m_panelFormat.Get()) + sizeArrowReserve + sizeSafetyPadding);
			    if (!rightSizeText.empty()) desiredValW = (std::max)(desiredValW, MeasureTextWidth(rightSizeText, m_panelFormat.Get()) + sizeArrowReserve + sizeSafetyPadding);

		    const float minPanelW = 400.0f * s;
		    const float maxPanelW = m_width - 20.0f * s;
		    float rawPanelW = labelW + 24.0f * s + 2.0f * (desiredValW + valGap);
		    const float panelW = (std::clamp)(rawPanelW, minPanelW, maxPanelW);
	    const float panelX = (m_width - panelW) * 0.5f;
	    float panelY = 0.0f; 

	    // Geeky Layout: [ Left Value | Label | Right Value ]
	    const float labelX = panelX + (panelW - labelW) * 0.5f;
	    const float valW = (panelW - labelW - 24.0f * s) * 0.5f - valGap; 
	    
	    const float leftX = labelX - valGap - valW;
	    const float rightX = labelX + labelW + valGap;

	    int activeGroups = 0;
	    int activeRows = 0;
    for (const auto& group : hudGroups) {
        bool hasData = false;
        for (const auto& l : group.labels) {
            if (std::ranges::contains(labels, l)) { 
                
                // In Lite(0) and Normal(1) mode, hide identical metrics (except File)
                if (hudMode < 2 && l != L"File") {
                    const InfoRow* lRow = nullptr;
                    const InfoRow* rRow = nullptr;
                    for (const auto& r : leftRows) if (r.label && r.label == l) { lRow = &r; break; }
                    for (const auto& r : rightRows) if (r.label && r.label == l) { rRow = &r; break; }
	                    if (lRow && rRow && GetHudRowText(lRow) == GetHudRowText(rRow)) {
	                        continue; // Skip identical data
	                    }
                }
                
                hasData = true; 
                activeRows++; 
            }
        }
        if (hasData) activeGroups++;
    }

    // Add Histogram Space
    const std::wstring& allowedItemsCompare = g_config.InfoPanelFullItemsCompare;
    const std::wstring wrappedAllowedCompare = L"," + allowedItemsCompare + L",";
    const bool showHistogramCompare = (wrappedAllowedCompare.find(L",Histogram,") != std::wstring::npos);
    bool hasHistogram = hudMode > 0 && showHistogramCompare && (!leftMeta.HistR.empty() || !rightMeta.HistR.empty());
    const float histH = hasHistogram ? (60.0f * s) : 0;
    const float histMargin = hasHistogram ? (8.0f * s) : 0;

    // Add extra space at bottom for toggle icons
    const float bottomBarH = 20.0f * s;
    const float panelH = padding * 2 + headerH + (activeGroups * rowH) + (activeRows * rowH) + histH + histMargin + bottomBarH + 4.0f * s;
    D2D1_RECT_F panelRect = D2D1::RectF(panelX, panelY, panelX + panelW, panelY + panelH);
    m_lastHUDRect = panelRect; // Store for hit test

    // Adaptive background palette for the whole HUD
    // [Visual Consistency] HUD should follow UI theme instead of underlying image luma
    float hudLuma = IsLightThemeActive() ? 1.0f : 0.0f;
    const AdaptiveUiPalette basePalette = BuildAdaptivePalette(hudLuma, nullptr);

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    ComPtr<ID2D1SolidColorBrush> brushBg, brushBorder, brushText, brushLabel, brushGood, brushBad, brushWarn, brushWinner;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.005f, 0.005f, 0.008f, g_config.GlassPanelsOpacity / 100.0f), &brushBg); // [HUD Adjust] Apply User Alpha
    dc->CreateSolidColorBrush(D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, 0.55f), &brushBorder);
    dc->CreateSolidColorBrush(basePalette.foreground, &brushText);
    dc->CreateSolidColorBrush(basePalette.textDim, &brushLabel);
    dc->CreateSolidColorBrush(basePalette.success, &brushGood);
    dc->CreateSolidColorBrush(basePalette.danger, &brushBad);
    dc->CreateSolidColorBrush(basePalette.warning, &brushWarn);
    dc->CreateSolidColorBrush(basePalette.success, &brushWinner);

    // Top-roll: No top corners rounded
    D2D1_RECT_F clipRect = D2D1::RectF(panelX, panelY - 10 * s, panelX + panelW, panelY + panelH);
    if (m_bgCommandList) {
        auto& geekGlass = GetGlassEngine("CompareHUD_0");
        geekGlass.InitializeResources(dc);
        QuickView::UI::GeekGlass::GeekGlassConfig config;
        config.panelBounds = clipRect;
        config.cornerRadius = 8.0f * s;
        config.enableGeekGlass = g_config.EnableGeekGlass;
        config.tintProfile = g_config.GlassTintProfile;
        config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
        config.tintAlpha = g_config.GlassTintAlpha;
        config.specularOpacity = g_config.GlassSpecularOpacity;
        config.blurStandardDeviation = g_config.GlassBlurSigma * s;
        config.opacity = g_config.GlassPanelsOpacity / 100.0f;
        config.shadowOpacity = g_config.GlassShadowOpacity;
        config.pBackgroundCommandList = m_bgCommandList.Get();
        config.backgroundTransform = m_compEngine ? m_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity();
        geekGlass.DrawGeekGlassPanel(dc, config);
        
        // --- [Geek Upgrade] Restore Material Filler & Toppings for HUD Consistency ---
        float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;
        ComPtr<ID2D1SolidColorBrush> materialBrush;
        bool isLight = IsLightThemeActive();
        D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
        
        dc->CreateSolidColorBrush(fillerColor, &materialBrush);
        if (materialBrush) {
            materialBrush->SetOpacity(masterOpacity);
            // [Fix] Consistent corner radius
            dc->FillRoundedRectangle(D2D1::RoundedRect(clipRect, config.cornerRadius, config.cornerRadius), materialBrush.Get());
        }
        
        geekGlass.DrawGeekGlassToppings(dc, config);
    } else {
        dc->FillRoundedRectangle(D2D1::RoundedRect(clipRect, 8.0f * s, 8.0f * s), brushBg.Get());
    }
    // [HUD Adjust] Removed blue border

    float y = panelY + padding;
    
    // Draw Quality Tags
    auto getBrush = [&](int colorType) {
        if (colorType == 1) return brushBad.Get();
        if (colorType == 2) return brushWarn.Get();
        return brushGood.Get();
    };

    m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    if (!leftTag.empty()) dc->DrawText(leftTag.c_str(), (UINT32)leftTag.length(), m_panelFormat.Get(), D2D1::RectF(panelX + padding, y, panelX + 300*s, y + headerH), getBrush(leftColor));
    m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    if (!rightTag.empty()) dc->DrawText(rightTag.c_str(), (UINT32)rightTag.length(), m_panelFormat.Get(), D2D1::RectF(panelX + panelW - 300*s, y, panelX + panelW - padding, y + headerH), getBrush(rightColor));
    m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    y += headerH;

    m_compareRowRects.clear();
    m_hdrDetailsToggleRect = {};
    m_hoverInfoRow = InfoRow{}; // Clear previous hover state to prevent sticky tooltips

    for (const auto& group : hudGroups) {
        // Group visibility check taking identical hiding into account
        bool groupHasData = false;
        for (const auto& l : group.labels) {
            if (std::ranges::contains(labels, l)) {
                if (hudMode < 2 && l != L"File") {
                    const InfoRow* lRow = nullptr;
                    const InfoRow* rRow = nullptr;
                    for (const auto& r : leftRows) if (r.label && r.label == l) { lRow = &r; break; }
                    for (const auto& r : rightRows) if (r.label && r.label == l) { rRow = &r; break; }
	                    if (lRow && rRow && GetHudRowText(lRow) == GetHudRowText(rRow)) continue;
                }
                groupHasData = true; 
                break; 
            }
        }
        if (!groupHasData) continue;

        // Draw Group Header
        if (hudMode != 0) { // Don't draw group header in Lite mode to save space
            D2D1_RECT_F groupRect = D2D1::RectF(panelX + padding, y + 4*s, panelX + panelW - padding, y + rowH);
            dc->DrawText(group.name.data(), (UINT32)group.name.length(), m_panelFormat.Get(), groupRect, brushLabel.Get());
            dc->DrawLine(D2D1::Point2F(panelX + padding, y + rowH - 2*s), D2D1::Point2F(panelX + panelW - padding, y + rowH - 2*s), brushLabel.Get(), 0.5f * s);
            y += rowH;
        }

        for (const auto& label : group.labels) {
            if (std::find(labels.begin(), labels.end(), label) == labels.end()) continue;
            
            // Find corresponding rows
            const InfoRow* lRow = nullptr;
            const InfoRow* rRow = nullptr;
            for (const auto& r : leftRows) if (r.label && r.label == label) { lRow = &r; break; }
            for (const auto& r : rightRows) if (r.label && r.label == label) { rRow = &r; break; }

	            // In Lite(0) and Normal(1) mode, hide identical metrics (except File)
	            if (hudMode < 2 && label != L"File") {
	                if (lRow && rRow && GetHudRowText(lRow) == GetHudRowText(rRow)) continue;
	            }

            D2D1_RECT_F rowRect = D2D1::RectF(panelX + 4*s, y, panelX + panelW - 4*s, y + rowH);
            m_compareRowRects.push_back(rowRect);
            if (label == L"HDR Pro") {
                m_hdrDetailsToggleRect = rowRect;
            }

            if (PointInRect((float)m_lastMousePos.x, (float)m_lastMousePos.y, rowRect)) {
                ComPtr<ID2D1SolidColorBrush> brushHover;
                dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.05f), &brushHover);
                dc->FillRectangle(rowRect, brushHover.Get());
                
                // Rely on HitTest to set m_hoverRowIndex
                m_hoverInfoRow = lRow ? *lRow : (rRow ? *rRow : InfoRow{});
                
                // If this is the File row, ensure tooltip shows full filename
                if (label == L"File") {
                    std::wstring fullPath = lRow ? leftMeta.SourcePath : (rRow ? rightMeta.SourcePath : L"");
                    size_t lastSlash = fullPath.find_last_of(L"\\/");
                    m_hoverInfoRow.fullText = (lastSlash != std::wstring::npos) ? fullPath.substr(lastSlash + 1) : fullPath;
                }
            }

            // Draw Label + Icon
            const wchar_t* icon = lRow ? lRow->icon : (rRow ? rRow->icon : nullptr);
            
            // Reset text alignment to LEADING to prevent state leak from previous row's DrawValue (e.g. when right value is missing)
            m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            
            // [Layout Fix] Re-sync with DrawInfoGrid: Use Segoe UI (panelFormat) for icons to avoid box glyphs
            float iconSize = 16.0f * s;
            D2D1_RECT_F iconRect = D2D1::RectF(labelX, y, labelX + iconSize, y + rowH);
            D2D1_RECT_F nameRect = D2D1::RectF(labelX + iconSize, y, labelX + labelW, y + rowH);
            
            // Use brushText (basePalette.foreground) for icons, and m_panelFormat for better fallback support
            if (icon) {
                dc->DrawText(icon, (UINT32)wcslen(icon), m_panelFormat.Get(), iconRect, brushText.Get());
            }
            dc->DrawText(label.data(), (UINT32)label.length(), m_panelFormat.Get(), nameRect, brushLabel.Get());

            // Draw Values
	            auto DrawValue = [&](const InfoRow* row, float x, float w, bool isLeft) {
	                if (!row) return;
	                
		                bool diff = false;
		                if (lRow && rRow) {
		                    diff = (GetHudRowText(lRow) != GetHudRowText(rRow));
		                }

	                ID2D1SolidColorBrush* brush = brushText.Get();
	                ID2D1SolidColorBrush* winBrush = brushWinner.Get(); // Red
	                std::wstring winnerMark = L"";
                
                if (diff && label != L"File") { // [Fix] No green highlight for File row
                    brush = brushGood.Get(); 
                    
                    // Winning logic (Higher/Quality is better)
                    auto IsBetter = [&](std::wstring_view lbl, const std::wstring& val1, const std::wstring& val2) -> bool {
                        if (lbl == L"Disk") return leftMeta.FileSize > rightMeta.FileSize;
                        if (lbl == L"Size") return (leftMeta.Width * leftMeta.Height) > (rightMeta.Width * rightMeta.Height);
                    if (val1.empty() || val2.empty()) return false;
                    float v1 = std::wcstof(val1.c_str(), nullptr); 
                    float v2 = std::wcstof(val2.c_str(), nullptr);
                    if (lbl == L"Sharp" || lbl == L"Ent" || lbl == L"BPP") return v1 > v2;
                        return false;
                    };
                    
                    if (lRow && rRow) {
                        // For Disk, we need to pass true/false correctly since IsBetter now hardcodes leftMeta/rightMeta
                        if (label == L"Disk") {
                            if (isLeft && leftMeta.FileSize > rightMeta.FileSize) winnerMark = L" ↑";
                            if (!isLeft && rightMeta.FileSize > leftMeta.FileSize) winnerMark = L" ↑";
                        } else if (label == L"Size") {
                            UINT64 lSize = (UINT64)leftMeta.Width * leftMeta.Height;
                            UINT64 rSize = (UINT64)rightMeta.Width * rightMeta.Height;
                            if (isLeft && lSize > rSize) winnerMark = L" ↑";
                            if (!isLeft && rSize > lSize) winnerMark = L" ↑";
                        } else if (label == L"Rating") {
                            auto getStars = [](const std::wstring& p) {
                                if (p.empty()) return 0;
                                const auto r = g_ratingStore.TryGet(FileNavigator::PathToImageID(p));
                                return r ? r->stars : 0;
                            };
                            int lStars = getStars(leftMeta.SourcePath);
                            int rStars = getStars(rightMeta.SourcePath);
                            if (isLeft && lStars > rStars) winnerMark = L" ↑";
                            if (!isLeft && rStars > lStars) winnerMark = L" ↑";
                        } else {
	                            if (isLeft && IsBetter(label, GetHudRowText(lRow), GetHudRowText(rRow))) winnerMark = L" ↑";
	                            if (!isLeft && IsBetter(label, GetHudRowText(rRow), GetHudRowText(lRow))) winnerMark = L" ↑";
		                        }
		                    }
	                }

		                std::wstring originalVal = GetHudRowText(row);
		                std::wstring val;
		                float arrowWidth = winnerMark.empty() ? 0.0f : MeasureTextWidth(winnerMark, m_panelFormat.Get());
		                float textMaxW = winnerMark.empty() ? w : (std::max)(0.0f, w - arrowWidth - 2.0f * s);

		                if (label == L"File") {
		                    const auto& meta = isLeft ? leftMeta : rightMeta;
		                    std::wstring badge = L"";
		                    if (meta.HasSr && meta.SrScale > 1.0f) {
		                        wchar_t badgeBuf[16];
		                        swprintf_s(badgeBuf, L" \u2605%.0fx", meta.SrScale);
		                        badge = badgeBuf;
		                    }
		                    std::wstring fullPath = isLeft ? leftMeta.SourcePath : rightMeta.SourcePath;
		                    size_t lastSlash = fullPath.find_last_of(L"\\/");
		                    std::wstring baseName = (lastSlash != std::wstring::npos) ? fullPath.substr(lastSlash + 1) : fullPath;
		                    originalVal = baseName + badge;
		                    float badgeW = badge.empty() ? 0.0f : MeasureTextWidth(badge, m_panelFormat.Get());
		                    float fnameMaxW = (std::max)(0.0f, textMaxW - badgeW);
		                    val = MakeMiddleEllipsis(fnameMaxW, baseName, m_panelFormat.Get()) + badge;
		                } else {
		                    val = MakeMiddleEllipsis(textMaxW, originalVal, m_panelFormat.Get());
		                }
		                
	                D2D1_RECT_F rect = D2D1::RectF(x, y, x + w, y + rowH);
	                
	                // Truncation detection for Tooltip
	                if (PointInRect((float)m_lastMousePos.x, (float)m_lastMousePos.y, rect)) {
	                    if (val != originalVal) {
	                        m_hoverInfoRow.fullText = originalVal;
	                    }
	                }
	                
	                std::wstring finalVal = val;
                
                // Add Volume Diff for Disk row
                if (label == L"Disk" && leftMeta.FileSize > 0 && rightMeta.FileSize > 0) {
                    double diffPct = ((double)rightMeta.FileSize - (double)leftMeta.FileSize) / (double)leftMeta.FileSize * 100.0;
                    wchar_t diffBuf[32]; 
                    if (!isLeft) { // Show on the right side
                        swprintf_s(diffBuf, L" (%+.1f%%)", diffPct);
                        finalVal += diffBuf;
                    }
                }
                
                // Draw logic with separate arrow color
	                m_panelFormat->SetTextAlignment(isLeft ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
	                
	                if (val.find(L'\u2605') != std::wstring::npos || label == L"Rating") {
	                    float valWidth = MeasureTextWidth(val, m_panelFormat.Get());
	                    D2D1_RECT_F valRect = rect;
	                    if (!winnerMark.empty()) {
	                        if (isLeft) valRect.right -= arrowWidth;
	                        else valRect.right = (std::min)(rect.right, rect.left + valWidth);
	                    }
	                    float layoutW = (std::max)(0.0f, valRect.right - valRect.left);
	                    ComPtr<IDWriteTextLayout> valLayout;
	                    if (m_dwriteFactory && m_panelFormat && layoutW > 0.0f) {
	                        m_dwriteFactory->CreateTextLayout(val.c_str(), (UINT32)val.length(), m_panelFormat.Get(), layoutW, rowH, &valLayout);
	                    }
	                    if (valLayout) {
	                        valLayout->SetTextAlignment(isLeft ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
	                        ComPtr<ID2D1SolidColorBrush> starAccentBrush;
	                        D2D1_COLOR_F accentClr = QuickView::UI::Theme::GetThemePalette().accentText;
	                        dc->CreateSolidColorBrush(accentClr, &starAccentBrush);
	                        if (starAccentBrush) {
	                            ApplyStarAccent(valLayout.Get(), val, starAccentBrush.Get());
	                        }
	                        dc->DrawTextLayout(D2D1::Point2F(valRect.left, valRect.top), valLayout.Get(), brush);
	                        if (!winnerMark.empty()) {
	                            D2D1_RECT_F arrowRect = rect;
	                            if (isLeft) arrowRect.left = rect.right - arrowWidth;
	                            else arrowRect.left = valRect.right;
	                            dc->DrawText(winnerMark.c_str(), (UINT32)winnerMark.length(), m_panelFormat.Get(), arrowRect, winBrush);
	                        }
	                        return;
	                    }
	                }

	                if (!winnerMark.empty()) {
	                    float valWidth = MeasureTextWidth(val, m_panelFormat.Get());
	                    
	                    if (isLeft) {
	                        D2D1_RECT_F valRect = rect; valRect.right -= arrowWidth;
	                        D2D1_RECT_F arrowRect = rect; arrowRect.left = rect.right - arrowWidth;
	                        dc->DrawText(val.c_str(), (UINT32)val.length(), m_panelFormat.Get(), valRect, brush);
	                        dc->DrawText(winnerMark.c_str(), (UINT32)winnerMark.length(), m_panelFormat.Get(), arrowRect, winBrush);
	                    } else {
	                        dc->DrawText(val.c_str(), (UINT32)val.length(), m_panelFormat.Get(), rect, brush);
	                        D2D1_RECT_F arrowRect = rect; arrowRect.left += valWidth;
	                        dc->DrawText(winnerMark.c_str(), (UINT32)winnerMark.length(), m_panelFormat.Get(), arrowRect, winBrush);
	                    }
	                } else {
	                    dc->DrawText(val.c_str(), (UINT32)val.length(), m_panelFormat.Get(), rect, brush);
	                }
            };

            DrawValue(lRow, leftX, valW, true);
            DrawValue(rRow, rightX, valW, false);

            y += rowH;
        }
    }
    
    // Reset alignment
    m_panelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    
    // Draw Compare Histogram
    if (hasHistogram) {
        y += histMargin;
        D2D1_RECT_F histRect = D2D1::RectF(panelX + padding, y, panelX + panelW - padding, y + histH);
        DrawCompareHistogram(dc, histRect, leftMeta, rightMeta);
        y += histH;
    }

    // Draw Toggle Icons (Bottom Right)
    float iconAreaY = panelRect.bottom - bottomBarH;
    float iconSize = 16.0f * s;
    float liteIconX = panelRect.right - padding - iconSize * 3 - 16.0f * s;
    float expandIconX = panelRect.right - padding - iconSize * 2 - 8.0f * s;
    float closeIconX = panelRect.right - padding - iconSize;

    m_hudToggleLiteRect = D2D1::RectF(liteIconX - 4 * s, iconAreaY, liteIconX + iconSize + 4 * s, iconAreaY + bottomBarH);
    m_hudToggleExpandRect = D2D1::RectF(expandIconX - 4 * s, iconAreaY, expandIconX + iconSize + 4 * s, iconAreaY + bottomBarH);
    m_panelCloseRect = D2D1::RectF(closeIconX - 4 * s, iconAreaY, closeIconX + iconSize + 4 * s, iconAreaY + bottomBarH);
    auto FitHudIconRect = [](const D2D1_RECT_F& r, float scale) {
        const float w = r.right - r.left;
        const float h = r.bottom - r.top;
        const float side = (std::min)(w, h) * scale;
        const float cx = (r.left + r.right) * 0.5f;
        const float cy = (r.top + r.bottom) * 0.5f;
        return D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f);
    };

    // Lite Mode Icon: keep it simple and stable (horizontal minus)
    ID2D1SolidColorBrush* liteBrush = (hudMode == 0) ? brushGood.Get() : brushLabel.Get();
    D2D1_RECT_F liteRect = FitHudIconRect(m_hudToggleLiteRect, 0.44f);
    const float liteY = (liteRect.top + liteRect.bottom) * 0.5f;
    dc->DrawLine(
        D2D1::Point2F(liteRect.left, liteY),
        D2D1::Point2F(liteRect.right, liteY),
        liteBrush,
        1.8f * s);

    // Expand Mode Icon
    Icons::IconGlyph expandIcon = (hudMode == 2) ? Icons::ChevronUp : Icons::ChevronDown;
    ID2D1SolidColorBrush* expandBrush = (hudMode == 2) ? brushGood.Get() : brushLabel.Get();
    QuickView::UI::GeekIconRenderer::DrawVectorIcon(dc, *expandIcon, FitHudIconRect(m_hudToggleExpandRect, 0.42f), expandBrush);

    // Close Icon
    QuickView::UI::GeekIconRenderer::DrawVectorIcon(dc, *Icons::Close, FitHudIconRect(m_panelCloseRect, 0.44f), brushLabel.Get());

    // Reset hover if outside HUD
    if (!PointInRect((float)m_lastMousePos.x, (float)m_lastMousePos.y, m_lastHUDRect)) {
        if (m_hoverRowIndex <= -2) m_hoverRowIndex = -1;
    }
}

static void GetCleanButtonText(const wchar_t *src, wchar_t *dest,
                               size_t destSize) {
  if (destSize == 0 || !dest) return;
  size_t i = 0;
  while (src[i] != L'\0' && src[i] != L'\t' && i < destSize - 1) {
    dest[i] = src[i];
    i++;
  }
  dest[i] = L'\0';
  size_t len = i;
  if (len >= 3 && dest[len - 1] == L'.' && dest[len - 2] == L'.' &&
      dest[len - 3] == L'.') {
    dest[len - 3] = L'\0';
  }
}

static const wchar_t *GetWelcomeSubtitle() {
  if (AppStrings::g.Context_OpenFolder) {
    if (wcscmp(AppStrings::g.Context_OpenFolder, L"打开文件夹") == 0) {
      return L"极致性能的现代图像浏览器";
    }
    if (wcscmp(AppStrings::g.Context_OpenFolder, L"開啟資料夾") == 0) {
      return L"極致性能的現代圖像瀏覽器";
    }
    if (wcscmp(AppStrings::g.Context_OpenFolder, L"フォルダーを開く") == 0) {
      return L"極限性能の現代的な画像ビューア";
    }
    if (wcscmp(AppStrings::g.Context_OpenFolder, L"Открыть папку") == 0) {
      return L"Современный просмотрщик изображений с экстремальной "
             L"производительностью";
    }
    if (wcscmp(AppStrings::g.Context_OpenFolder, L"Ordner öffnen") == 0) {
      return L"Moderner Bildbetrachter mit extremer Leistung";
    }
    if (wcscmp(AppStrings::g.Context_OpenFolder, L"Abrir carpeta") == 0) {
      return L"Visor de imágenes moderno con rendimiento extremo";
    }
  }
  return L"Extreme performance modern image viewer";
}

void UIRenderer::DrawWelcomeScreen(ID2D1DeviceContext *dc) {
  // Ensure DWrite text formats are initialized with current UI scale
  EnsureTextFormats();

  const auto& tp = QuickView::UI::Theme::GetThemePalette();
  const D2D1_COLOR_F af = tp.accentFill;

  // 1. Draw Smooth Linear Gradient Window Background (No Color Banding)
  {
    ComPtr<ID2D1LinearGradientBrush> bgBrush;
    ComPtr<ID2D1GradientStopCollection> bgStopCollection;
    std::array<D2D1_GRADIENT_STOP, 3> bgStops;
    if (IsLightThemeActive()) {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(0.98f, 0.98f, 0.99f, 1.0f)};
      bgStops[1] = D2D1_GRADIENT_STOP{0.72f, D2D1::ColorF(0.955f + af.r * 0.01f, 0.960f + af.g * 0.01f, 0.975f + af.b * 0.01f, 1.0f)};
      bgStops[2] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(0.92f + af.r * 0.03f, 0.93f + af.g * 0.03f, 0.95f + af.b * 0.03f, 1.0f)};
    } else {
      // Deep space void softly tinted by subtle ambient accent atmosphere
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(0.006f, 0.006f, 0.008f, 1.0f)};
      bgStops[1] = D2D1_GRADIENT_STOP{0.72f, D2D1::ColorF(0.008f + af.r * 0.014f, 0.009f + af.g * 0.014f, 0.012f + af.b * 0.014f, 1.0f)};
      bgStops[2] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(0.012f + af.r * 0.060f, 0.014f + af.g * 0.060f, 0.018f + af.b * 0.060f, 1.0f)};
    }

    if (SUCCEEDED(
            dc->CreateGradientStopCollection(bgStops.data(), static_cast<UINT32>(bgStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &bgStopCollection))) {
      if (SUCCEEDED(dc->CreateLinearGradientBrush(
              D2D1::LinearGradientBrushProperties(
                  D2D1::Point2F(m_width / 2.0f, 0.0f),
                  D2D1::Point2F(m_width / 2.0f, (float)m_height)),
              bgStopCollection.Get(), &bgBrush))) {
        dc->FillRectangle(D2D1::RectF(0, 0, (float)m_width, (float)m_height),
                          bgBrush.Get());
      }
    }
  }

  // 2. Draw Space Station Horizon Glow (Smooth Gaussian falloff with linear gamma blending)
  {
    float w = (float)m_width;
    float h = (float)m_height;
    float s = m_uiScale;

    float curvePeakY = h - 57.5f * s;
    const D2D1_COLOR_F skyGlowBase = tp.isLight ? tp.accentFill : tp.accentText;
    const D2D1_COLOR_F horizonGlowColor = tp.isLight ? tp.accentFill : tp.accentGlow;

    // Smooth 6-stop Gaussian-like falloff in linear light (D2D1_GAMMA_1_0) to eliminate banding & edge cutoff
    ComPtr<ID2D1RadialGradientBrush> upGlowBrush;
    {
      ComPtr<ID2D1GradientStopCollection> upStopsCol;
      const float peakA = tp.isLight ? 0.24f : 0.34f;
      const std::array<D2D1_GRADIENT_STOP, 6> upStops = {{
          { 0.00f, D2D1::ColorF(skyGlowBase.r, skyGlowBase.g, skyGlowBase.b, peakA) },
          { 0.16f, D2D1::ColorF(horizonGlowColor.r, horizonGlowColor.g, horizonGlowColor.b, peakA * 0.62f) },
          { 0.34f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.28f) },
          { 0.56f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.10f) },
          { 0.78f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.025f) },
          { 1.00f, D2D1::ColorF(af.r, af.g, af.b, 0.0f) }
      }};
      if (SUCCEEDED(dc->CreateGradientStopCollection(upStops.data(), static_cast<UINT32>(upStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &upStopsCol))) {
        dc->CreateRadialGradientBrush(
            D2D1::RadialGradientBrushProperties(D2D1::Point2F(w * 0.5f, curvePeakY), D2D1::Point2F(0.0f, 0.0f), w * 0.50f, 68.0f * s),
            upStopsCol.Get(), &upGlowBrush);
      }
    }

    ComPtr<ID2D1RadialGradientBrush> downGlowBrush;
    {
      ComPtr<ID2D1GradientStopCollection> downStopsCol;
      const float peakA = tp.isLight ? 0.48f : 0.65f;
      const std::array<D2D1_GRADIENT_STOP, 6> downStops = {{
          { 0.00f, D2D1::ColorF(skyGlowBase.r, skyGlowBase.g, skyGlowBase.b, peakA) },
          { 0.16f, D2D1::ColorF(horizonGlowColor.r, horizonGlowColor.g, horizonGlowColor.b, peakA * 0.58f) },
          { 0.34f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.26f) },
          { 0.56f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.09f) },
          { 0.78f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.02f) },
          { 1.00f, D2D1::ColorF(af.r, af.g, af.b, 0.0f) }
      }};
      if (SUCCEEDED(dc->CreateGradientStopCollection(downStops.data(), static_cast<UINT32>(downStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &downStopsCol))) {
        dc->CreateRadialGradientBrush(
            D2D1::RadialGradientBrushProperties(D2D1::Point2F(w * 0.5f, curvePeakY), D2D1::Point2F(0.0f, 0.0f), w * 0.50f, 48.0f * s),
            downStopsCol.Get(), &downGlowBrush);
      }
    }

    // --- 2. Linear Gradient Brush for fading out at left/right ends with
    // center highlight ---
    ComPtr<ID2D1LinearGradientBrush> lineBrush;
    ComPtr<ID2D1GradientStopCollection> linearStopsCol;
    std::array<D2D1_GRADIENT_STOP, 7> linearStops;

    D2D1_COLOR_F coreColor = D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 1.0f);
    D2D1_COLOR_F highlightColor = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, 1.0f);
    D2D1_COLOR_F fadeColor = coreColor;
    fadeColor.a = 0.0f;

    linearStops[0] = D2D1_GRADIENT_STOP{0.0f, fadeColor};
    linearStops[1] = D2D1_GRADIENT_STOP{0.25f, coreColor};
    linearStops[2] = D2D1_GRADIENT_STOP{0.35f, coreColor};
    linearStops[3] = D2D1_GRADIENT_STOP{0.5f, highlightColor};
    linearStops[4] = D2D1_GRADIENT_STOP{0.65f, coreColor};
    linearStops[5] = D2D1_GRADIENT_STOP{0.75f, coreColor};
    linearStops[6] = D2D1_GRADIENT_STOP{1.0f, fadeColor};

    if (SUCCEEDED(dc->CreateGradientStopCollection(linearStops.data(), static_cast<UINT32>(linearStops.size()),
                                                   &linearStopsCol))) {
      dc->CreateLinearGradientBrush(
          D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f),
                                              D2D1::Point2F(w, 0.0f)),
          linearStopsCol.Get(), &lineBrush);
    }

    // --- 3. Path Geometry for the curved horizon line ---
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);

    if (factory && lineBrush) {
      float horizonBaseY = h - 20.0f * s;
      float horizonCurveY = h - 95.0f * s;

      // Render upward atmospheric scatter BEFORE Earth core so the upper edge has zero geometry clipping
      if (upGlowBrush) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(w * 0.5f, curvePeakY), w * 0.50f, 68.0f * s), upGlowBrush.Get());
      }

      // Draw Earth dark core (solid block strictly below horizon curve)
      ComPtr<ID2D1PathGeometry> earthGeometry;
      if (SUCCEEDED(factory->CreatePathGeometry(&earthGeometry))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(earthGeometry->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(0.0f, horizonBaseY),
                            D2D1_FIGURE_BEGIN_FILLED);
          sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
              D2D1::Point2F(w / 2.0f, horizonCurveY),
              D2D1::Point2F(w, horizonBaseY)));
          sink->AddLine(D2D1::Point2F(w, h));
          sink->AddLine(D2D1::Point2F(0.0f, h));
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
        }
        ComPtr<ID2D1SolidColorBrush> earthBrush;
        const D2D1_COLOR_F earthColor = IsLightThemeActive()
            ? D2D1::ColorF(0.92f + af.r * 0.025f, 0.93f + af.g * 0.025f, 0.95f + af.b * 0.025f, 1.0f)
            : D2D1::ColorF(0.004f + af.r * 0.008f, 0.004f + af.g * 0.008f, 0.006f + af.b * 0.008f, 1.0f);
        dc->CreateSolidColorBrush(earthColor, &earthBrush);
        dc->FillGeometry(earthGeometry.Get(), earthBrush.Get());

        // Inner planetary glow strictly inside Earth geometry (generous ry ensures fade completes before bottom clip)
        if (downGlowBrush) {
          ComPtr<ID2D1PathGeometry> downGeo;
          if (SUCCEEDED(factory->CreatePathGeometry(&downGeo))) {
            ComPtr<ID2D1GeometrySink> downSink;
            if (SUCCEEDED(downGeo->Open(&downSink))) {
              downSink->BeginFigure(D2D1::Point2F(0.0f, horizonBaseY), D2D1_FIGURE_BEGIN_FILLED);
              downSink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                  D2D1::Point2F(w * 0.5f, horizonCurveY),
                  D2D1::Point2F(w, horizonBaseY)));
              downSink->AddLine(D2D1::Point2F(w, h));
              downSink->AddLine(D2D1::Point2F(0.0f, h));
              downSink->EndFigure(D2D1_FIGURE_END_CLOSED);
              downSink->Close();
            }
            dc->FillGeometry(downGeo.Get(), downGlowBrush.Get());
          }
        }
      }

      // Draw Core Geometry (the sharp bright horizon line)
      ComPtr<ID2D1PathGeometry> coreGeometry;
      if (SUCCEEDED(factory->CreatePathGeometry(&coreGeometry))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(coreGeometry->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(0.0f, horizonBaseY),
                            D2D1_FIGURE_BEGIN_FILLED);
          sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
              D2D1::Point2F(w / 2.0f, horizonCurveY),
              D2D1::Point2F(w, horizonBaseY)));
          sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
              D2D1::Point2F(w / 2.0f, horizonCurveY + 3.0f * s),
              D2D1::Point2F(0.0f, horizonBaseY)));
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
        }
      }
      if (coreGeometry) {
        lineBrush->SetOpacity(1.0f); // Maximize sharpness and intensity
        dc->FillGeometry(coreGeometry.Get(), lineBrush.Get());
      }
    }
  }

  // 3. Compact Vertical Layout Metrics
  float centerX = m_width / 2.0f;
  float centerY = m_height / 2.0f;

  float iconSize = 64.0f * m_uiScale;
  float iconX = centerX - iconSize / 2.0f;
  float iconY = centerY - 110.0f * m_uiScale;
  D2D1_RECT_F iconRect =
      D2D1::RectF(iconX, iconY, iconX + iconSize, iconY + iconSize);

  // 4. Draw Icons Neon Glow Backlight (Radial Gradient)
  {
    ComPtr<ID2D1RadialGradientBrush> glowBrush;
    ComPtr<ID2D1GradientStopCollection> glowStopsCol;
    std::array<D2D1_GRADIENT_STOP, 4> glowStops;
    const D2D1_COLOR_F iconGlow = tp.isLight ? tp.accentFill : tp.accentText;
    const float iconPeakAlpha = IsLightThemeActive() ? 0.14f : 0.20f;
    glowStops[0] = D2D1_GRADIENT_STOP{0.00f, D2D1::ColorF(iconGlow.r, iconGlow.g, iconGlow.b, iconPeakAlpha)};
    glowStops[1] = D2D1_GRADIENT_STOP{0.35f, D2D1::ColorF(af.r, af.g, af.b, iconPeakAlpha * 0.45f)};
    glowStops[2] = D2D1_GRADIENT_STOP{0.70f, D2D1::ColorF(af.r, af.g, af.b, iconPeakAlpha * 0.10f)};
    glowStops[3] = D2D1_GRADIENT_STOP{1.00f, D2D1::ColorF(af.r, af.g, af.b, 0.0f)};

    if (SUCCEEDED(
            dc->CreateGradientStopCollection(glowStops.data(), static_cast<UINT32>(glowStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &glowStopsCol))) {
      float glowCenterX = iconX + iconSize / 2.0f;
      float glowCenterY = iconY + iconSize / 2.0f;
      float glowRadius = iconSize * 1.5f;

      if (SUCCEEDED(dc->CreateRadialGradientBrush(
              D2D1::RadialGradientBrushProperties(
                  D2D1::Point2F(glowCenterX, glowCenterY), D2D1::Point2F(0, 0),
                  glowRadius, glowRadius),
              glowStopsCol.Get(), &glowBrush))) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(glowCenterX, glowCenterY),
                                      glowRadius, glowRadius),
                        glowBrush.Get());
      }
    }
  }

  // 5. Draw App Icon (Rendered via high-fidelity native D2D vectors)
  QuickView::UI::GeekIconRenderer::DrawLogo(dc, iconRect);

  // 6. Draw Title "QuickView"
  const wchar_t *title = L"QuickView";
  float titleY = iconY + iconSize + 15.0f * m_uiScale;
  float titleH = 32.0f * m_uiScale;
  D2D1_RECT_F titleRect =
      D2D1::RectF(0, titleY, (float)m_width, titleY + titleH);

  if (m_welcomeTitleFormat) {
    D2D1_COLOR_F textColor = IsLightThemeActive()
                                 ? D2D1::ColorF(0.1f, 0.1f, 0.1f, 0.95f)
                                 : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f);
    ComPtr<ID2D1SolidColorBrush> textBrush;
    dc->CreateSolidColorBrush(textColor, &textBrush);
    dc->DrawText(title, 9, m_welcomeTitleFormat.Get(), titleRect,
                 textBrush.Get());
  }

  // 7. Draw Subtitle (Localized with zero-overhead fallback)
  const wchar_t *subtitle = GetWelcomeSubtitle();
  float subtitleY = titleY + titleH + 10.0f * m_uiScale;
  float subtitleH = 20.0f * m_uiScale;
  D2D1_RECT_F subtitleRect =
      D2D1::RectF(0, subtitleY, (float)m_width, subtitleY + subtitleH);

  if (m_welcomeSubtitleFormat) {
    D2D1_COLOR_F textColor = IsLightThemeActive()
                                 ? D2D1::ColorF(0.4f, 0.4f, 0.4f, 0.8f)
                                 : D2D1::ColorF(0.7f, 0.7f, 0.7f, 0.8f);
    ComPtr<ID2D1SolidColorBrush> textBrush;
    dc->CreateSolidColorBrush(textColor, &textBrush);
    dc->DrawText(subtitle, (UINT32)wcslen(subtitle),
                 m_welcomeSubtitleFormat.Get(), subtitleRect, textBrush.Get());
  }

  // 8. Draw "Open File" and "Open Folder" Buttons (Compacted distance of 25px)
  float btnW = 150.0f * m_uiScale;
  float btnH = 36.0f * m_uiScale;
  float gap = 20.0f * m_uiScale;

  float btnY = subtitleY + subtitleH + 25.0f * m_uiScale;
  float btn1X = centerX - btnW - gap / 2.0f;
  float btn2X = centerX + gap / 2.0f;

  m_welcomeOpenFileRect = D2D1::RectF(btn1X, btnY, btn1X + btnW, btnY + btnH);
  m_welcomeOpenFolderRect = D2D1::RectF(btn2X, btnY, btn2X + btnW, btnY + btnH);

  // Extract clean localized text without keyboard shortcuts and ellipsis
  std::array<wchar_t, 64> cleanOpenText = {};
  if (AppStrings::g.Context_Open) {
    GetCleanButtonText(AppStrings::g.Context_Open, cleanOpenText.data(), cleanOpenText.size());
  } else {
    wcscpy_s(cleanOpenText.data(), cleanOpenText.size(), L"Open");
  }

  const wchar_t *openFolderText = AppStrings::g.Context_OpenFolder
                                      ? AppStrings::g.Context_OpenFolder
                                      : L"Open Folder";

  DrawWelcomeButton(dc, m_welcomeOpenFileRect, cleanOpenText.data(), Icons::OpenVector,
                    m_hoverWelcomeBtn == 1);
  DrawWelcomeButton(dc, m_welcomeOpenFolderRect, openFolderText,
                    Icons::FolderVector, m_hoverWelcomeBtn == 2);
}

void UIRenderer::DrawWelcomeButton(ID2D1DeviceContext *dc, const D2D1_RECT_F &r,
                                   const wchar_t *text,
                                   const GeekIcons::VectorIcon &icon,
                                   int hoverState) {
  // Create Linear Gradient Brush for button background (0-overhead premium
  // touch)
  ComPtr<ID2D1LinearGradientBrush> btnBgBrush;
  ComPtr<ID2D1GradientStopCollection> btnBgStopsCol;
  std::array<D2D1_GRADIENT_STOP, 2> bgStops;
  const float s = m_uiScale;

  const auto& tp = QuickView::UI::Theme::GetThemePalette();
  const D2D1_COLOR_F af = tp.accentFill;

  if (hoverState != 0) {
    if (tp.isLight) {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(af.r, af.g, af.b, 0.24f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(af.r, af.g, af.b, 0.34f)};
    } else {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(af.r, af.g, af.b, 0.38f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(af.r, af.g, af.b, 0.48f)};
    }
  } else {
    if (tp.isLight) {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.03f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.07f)};
    } else {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.04f)};
    }
  }

  if (SUCCEEDED(dc->CreateGradientStopCollection(bgStops.data(), static_cast<UINT32>(bgStops.size()), &btnBgStopsCol))) {
    dc->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.left, r.top),
                                            D2D1::Point2F(r.right, r.bottom)),
        btnBgStopsCol.Get(), &btnBgBrush);
  }

  const float pillRadius = (r.bottom - r.top) * 0.5f;

  if (btnBgBrush) {
    dc->FillRoundedRectangle(D2D1::RoundedRect(r, pillRadius, pillRadius),
                             btnBgBrush.Get());
  } else {
    ComPtr<ID2D1SolidColorBrush> fallbackBrush;
    D2D1_COLOR_F fallbackColor = tp.isLight
                                     ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f)
                                     : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f);
    if (hoverState != 0)
      fallbackColor = tp.isLight
                          ? D2D1::ColorF(af.r, af.g, af.b, 0.20f)
                          : D2D1::ColorF(af.r, af.g, af.b, 0.35f);
    dc->CreateSolidColorBrush(fallbackColor, &fallbackBrush);
    dc->FillRoundedRectangle(D2D1::RoundedRect(r, pillRadius, pillRadius),
                             fallbackBrush.Get());
  }

  // Button border
  D2D1_COLOR_F btnBorderColor = tp.isLight
                                    ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.1f)
                                    : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f);
  if (hoverState != 0) {
    btnBorderColor = D2D1::ColorF(af.r, af.g, af.b, 0.65f);
  }
  ComPtr<ID2D1SolidColorBrush> borderBrush;
  dc->CreateSolidColorBrush(btnBorderColor, &borderBrush);
  dc->DrawRoundedRectangle(D2D1::RoundedRect(r, pillRadius, pillRadius),
                           borderBrush.Get(), 1.0f);

  // Interactive Micro-displacement (0-overhead elastic touch)
  float hoverOffset = (hoverState != 0) ? (1.0f * s) : 0.0f;

  D2D1_COLOR_F contentColor = tp.isLight
                                  ? D2D1::ColorF(0.15f, 0.15f, 0.15f, 0.9f)
                                  : D2D1::ColorF(0.9f, 0.9f, 0.9f, 0.95f);
  if (hoverState != 0) {
    contentColor = tp.accentText;
  }
  ComPtr<ID2D1SolidColorBrush> contentBrush;
  dc->CreateSolidColorBrush(contentColor, &contentBrush);

  if (m_welcomeBtnFormat) {
    // Calculate absolute horizontal centering (0-overhead balance)
    float textW = 0.0f;
    float textH = 14.0f * s;
    UINT32 textLen = (UINT32)wcslen(text);
    ComPtr<IDWriteTextLayout> textLayout;
    float btnW = r.right - r.left;
    float btnH = r.bottom - r.top;
    HRESULT hrLayout = m_dwriteFactory->CreateTextLayout(
        text, textLen, m_welcomeBtnFormat.Get(), btnW, btnH, &textLayout);
    if (SUCCEEDED(hrLayout) && textLayout) {
      DWRITE_TEXT_METRICS metrics = {};
      if (SUCCEEDED(textLayout->GetMetrics(&metrics))) {
        textW = metrics.widthIncludingTrailingWhitespace;
        textH = metrics.height;
      }
    } else {
      textW = (float)textLen * 12.0f * s;
    }

    float subIconSize = 14.0f * s;
    float gapW = 8.0f * s;
    float contentW = subIconSize + gapW + textW;

    // Layout offsets
    float startX = r.left + (btnW - contentW) / 2.0f;
    float subIconX = startX + hoverOffset;
    float subIconY = r.top + (btnH - subIconSize) / 2.0f + hoverOffset;

    // Draw Icon
    QuickView::UI::GeekIconRenderer::DrawVectorIcon(
        dc, icon,
        D2D1::RectF(subIconX, subIconY, subIconX + subIconSize,
                    subIconY + subIconSize),
        contentBrush.Get());

    // Draw Text Layout
    float textX = startX + subIconSize + gapW + hoverOffset;
    float textY = r.top + (btnH - textH) / 2.0f + hoverOffset;

    if (textLayout) {
      dc->DrawTextLayout(D2D1::Point2F(textX, textY), textLayout.Get(),
                         contentBrush.Get());
    } else {
      D2D1_RECT_F textRect = D2D1::RectF(textX, r.top + hoverOffset, r.right,
                                         r.bottom + hoverOffset);
      dc->DrawText(text, textLen, m_welcomeBtnFormat.Get(), textRect,
                   contentBrush.Get());
    }
  }
}

void UIRenderer::DrawNavigator(ID2D1DeviceContext* dc) {
    auto& app = AppContext::GetInstance();
    app.Minimaps[0].ClearRects();
    app.Minimaps[1].ClearRects();

    if (m_width <= 0 || m_height <= 0) return;
    const float s = m_uiScale;

    const int numPanes = GetNavigatorPaneCount();
    if (numPanes <= 0) return;

    for (int i = 0; i < numPanes; ++i) {
        PaneSlot slot = (i == 0 && numPanes == 2) ? PaneSlot::Left : PaneSlot::Primary;
        int minimapIdx = (slot == PaneSlot::Left) ? 1 : 0;

        auto& minimap = app.Minimaps[minimapIdx];
        auto& pane = GetPaneContext(slot);

        NavigatorPaneMetrics metrics;
        if (!ComputeNavigatorPaneMetrics(slot, (float)m_width, (float)m_height, numPanes, true, metrics)) {
            continue;
        }

        bool shouldShow = false;
        if (metrics.isOverflow) {
            if (minimap.overrideState == MinimapOverride::Show) {
                shouldShow = true;
            } else if (minimap.overrideState == MinimapOverride::Hide) {
                shouldShow = false;
            } else if (g_config.ShowNavigator == 0) {
                shouldShow = metrics.shouldShowByDefault;
            } else if (g_config.ShowNavigator == 1) {
                shouldShow = true;
            }
        }

        if (!shouldShow) continue;

        const D2D1_RECT_F vpRect = metrics.vpRect;
        const D2D1_SIZE_F orientedSize = metrics.orientedSize;
        const float totalScale = metrics.totalScale;
        const int exifOrientation = GetEffectiveExifOrientation(pane.view.ExifOrientation, pane.editState);
        
        float maxDim = 150.0f * s;
        float minimapW = maxDim;
        float minimapH = maxDim;
        float aspectRatio = orientedSize.width / orientedSize.height;
        if (aspectRatio > 1.0f) {
            minimapH = maxDim / aspectRatio;
        } else {
            minimapW = maxDim * aspectRatio;
        }
        minimapW = (std::max)(minimapW, 40.0f * s);
        minimapH = (std::max)(minimapH, 40.0f * s);
        
        // Horizontal position
        float minimapX = 0.0f;
        if (g_config.NavigatorAlignX == 0) {
            minimapX = vpRect.left + g_config.NavigatorOffsetX * s;
        } else {
            minimapX = vpRect.right - minimapW - g_config.NavigatorOffsetX * s;
        }
        
        // Vertical position - keep coordinate system anchored strictly to vpRect.top
        float minimapY = 0.0f;
        if (g_config.NavigatorAlignY == 0) {
            minimapY = vpRect.top + g_config.NavigatorOffsetY * s;
        } else {
            minimapY = vpRect.bottom - minimapH - g_config.NavigatorOffsetY * s;
        }
        
        // Clamp to keep it fully within the viewport
        float margin = 8.0f * s;
        float minX = vpRect.left + margin;
        float maxX = vpRect.right - minimapW - margin;
        float minY = vpRect.top + margin;
        if (g_config.NavigatorAlignX == 1 && g_config.NavigatorAlignY == 0 && vpRect.right >= (float)m_width - 1.0f) {
            minY = vpRect.top + 32.0f * s + margin;
        }
        float maxY = vpRect.bottom - minimapH - margin;
        
        minimapX = std::clamp(minimapX, minX, (std::max)(minX, maxX));
        minimapY = std::clamp(minimapY, minY, (std::max)(minY, maxY));
        
        minimap.layoutRect = D2D1::RectF(minimapX, minimapY, minimapX + minimapW, minimapY + minimapH);
        
        float closeBtnSize = 16.0f * s;
        minimap.closeBtnRect = D2D1::RectF(minimap.layoutRect.right - closeBtnSize, minimap.layoutRect.top, minimap.layoutRect.right, minimap.layoutRect.top + closeBtnSize);
        minimap.innerRect = minimap.layoutRect;
        
        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        if (!factory) continue;
        
        float radius = 6.0f * s;
        D2D1_ROUNDED_RECT roundedRect = D2D1::RoundedRect(minimap.layoutRect, radius, radius);
        ComPtr<ID2D1RoundedRectangleGeometry> roundedGeo;
        factory->CreateRoundedRectangleGeometry(roundedRect, &roundedGeo);

        ComPtr<ID2D1SolidColorBrush> bgBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.05f, 0.05f, 0.75f), &bgBrush);
        ComPtr<ID2D1SolidColorBrush> borderBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.9f), &borderBrush);
        ComPtr<ID2D1SolidColorBrush> borderShadowBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.5f), &borderShadowBrush);
        
        dc->FillRoundedRectangle(roundedRect, bgBrush.Get());
        
        D2D1_MATRIX_3X2_F oldTransform{};
        dc->GetTransform(&oldTransform);
        
        ComPtr<ID2D1Layer> clipLayer;
        dc->CreateLayer(&clipLayer);
        D2D1_LAYER_PARAMETERS layerParams = D2D1::LayerParameters(
            D2D1::InfiniteRect(),
            roundedGeo.Get(),
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
            D2D1::IdentityMatrix(),
            1.0f,
            nullptr,
            D2D1_LAYER_OPTIONS_NONE
        );
        dc->PushLayer(layerParams, clipLayer.Get());
        
        MinimapGeometry geo = CalculateMinimapGeometry(minimap.innerRect, orientedSize);
        float minimapCenterX = (minimap.innerRect.left + minimap.innerRect.right) * 0.5f;
        float minimapCenterY = (minimap.innerRect.top + minimap.innerRect.bottom) * 0.5f;
        
        // Thumb content: prefer bitmap (includes WebView2 CapturePreview).
        // Native SVG may use svgDoc; complex WebView SVG often has no usable D2D svgDoc.
        if (pane.resource.isWebView && pane.resource.bitmap) {
            D2D1_RECT_F dest = D2D1::RectF(geo.imgDrawX, geo.imgDrawY,
                                           geo.imgDrawX + geo.drawW, geo.imgDrawY + geo.drawH);
            dc->DrawBitmap(pane.resource.bitmap.Get(), &dest, 1.0f,
                           D2D1_INTERPOLATION_MODE_LINEAR);
        } else if (pane.resource.svgDoc && (pane.resource.isSvg || pane.resource.isWebView)) {
            ComPtr<ID2D1DeviceContext5> ctx5;
            if (SUCCEEDED(dc->QueryInterface(IID_PPV_ARGS(&ctx5)))) {
                D2D1::Matrix3x2F m = D2D1::Matrix3x2F::Scale(geo.fitScale, geo.fitScale) *
                                     D2D1::Matrix3x2F::Translation(geo.imgDrawX, geo.imgDrawY);
                ctx5->SetTransform(m * oldTransform);
                ctx5->DrawSvgDocument(pane.resource.svgDoc.Get());
                ctx5->SetTransform(oldTransform);
            }
        } else if (pane.resource.bitmap) {
            const float imgW = pane.resource.GetSize().width;
            const float imgH = pane.resource.GetSize().height;
            const bool rotated = (exifOrientation >= 2 && exifOrientation <= 8);
            const bool swapped90 = (exifOrientation >= 5 && exifOrientation <= 8);
            const float bmpOrientedW = swapped90 ? imgH : imgW;
            const float bmpOrientedH = swapped90 ? imgW : imgH;
            
            D2D1_INTERPOLATION_MODE interpMode = D2D1_INTERPOLATION_MODE_LINEAR;
            
            if (!rotated) {
                D2D1_RECT_F dest = D2D1::RectF(geo.imgDrawX, geo.imgDrawY, geo.imgDrawX + geo.drawW, geo.imgDrawY + geo.drawH);
                dc->DrawBitmap(pane.resource.bitmap.Get(), &dest, 1.0f, interpMode);
            } else if (bmpOrientedW > 0.0f && bmpOrientedH > 0.0f) {
                const float thumbScaleX = geo.drawW / bmpOrientedW;
                const float thumbScaleY = geo.drawH / bmpOrientedH;
                D2D1::Matrix3x2F m = D2D1::Matrix3x2F::Translation(-imgW * 0.5f, -imgH * 0.5f);
                switch (exifOrientation) {
                    case 2: m = m * D2D1::Matrix3x2F::Scale(-1.0f, 1.0f); break;
                    case 3: m = m * D2D1::Matrix3x2F::Rotation(180.0f); break;
                    case 4: m = m * D2D1::Matrix3x2F::Scale(1.0f, -1.0f); break;
                    case 5: m = m * D2D1::Matrix3x2F::Scale(-1.0f, 1.0f) * D2D1::Matrix3x2F::Rotation(270.0f); break;
                    case 6: m = m * D2D1::Matrix3x2F::Rotation(90.0f); break;
                    case 7: m = m * D2D1::Matrix3x2F::Scale(-1.0f, 1.0f) * D2D1::Matrix3x2F::Rotation(90.0f); break;
                    case 8: m = m * D2D1::Matrix3x2F::Rotation(270.0f); break;
                    default: break;
                }
                m = m * D2D1::Matrix3x2F::Scale(thumbScaleX, thumbScaleY);
                m = m * D2D1::Matrix3x2F::Translation(minimapCenterX, minimapCenterY);
                dc->SetTransform(m * oldTransform);
                D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, imgW, imgH);
                dc->DrawBitmap(pane.resource.bitmap.Get(), &src, 1.0f, interpMode);
                dc->SetTransform(oldTransform);
            }
        }
        
        float vpCenterX = orientedSize.width * 0.5f - metrics.panX / totalScale;
        float vpCenterY = orientedSize.height * 0.5f - metrics.panY / totalScale;
        float vpWInImg = metrics.effVpW / totalScale;
        float vpHInImg = metrics.effVpH / totalScale;
        
        D2D1_RECT_F viewRect = D2D1::RectF(
            geo.imgDrawX + (vpCenterX - vpWInImg * 0.5f) * geo.fitScale,
            geo.imgDrawY + (vpCenterY - vpHInImg * 0.5f) * geo.fitScale,
            geo.imgDrawX + (vpCenterX + vpWInImg * 0.5f) * geo.fitScale,
            geo.imgDrawY + (vpCenterY + vpHInImg * 0.5f) * geo.fitScale
        );
        
        const auto& tp = QuickView::UI::Theme::GetThemePalette();
        ComPtr<ID2D1SolidColorBrush> viewRectBgBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.15f), &viewRectBgBrush);
        ComPtr<ID2D1SolidColorBrush> viewRectBorderBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.85f), &viewRectBorderBrush);
        
        dc->FillRectangle(viewRect, viewRectBgBrush.Get());
        dc->DrawRectangle(viewRect, viewRectBorderBrush.Get(), 1.5f * s);
        
        ComPtr<ID2D1SolidColorBrush> closeBrush;
        if (minimap.isCloseHovered) {
            dc->CreateSolidColorBrush(D2D1::ColorF(0.9f, 0.1f, 0.1f, 0.8f), &closeBrush);
            dc->FillRectangle(minimap.closeBtnRect, closeBrush.Get());
        }
        
        ComPtr<ID2D1SolidColorBrush> xBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, minimap.isCloseHovered ? 1.0f : 0.6f), &xBrush);
        float padding = 4.0f * s;
        D2D1_RECT_F r = minimap.closeBtnRect;
        dc->DrawLine(
            D2D1::Point2F(r.left + padding, r.top + padding),
            D2D1::Point2F(r.right - padding, r.bottom - padding),
            borderShadowBrush.Get(), 3.0f * s
        );
        dc->DrawLine(
            D2D1::Point2F(r.right - padding, r.top + padding),
            D2D1::Point2F(r.left + padding, r.bottom - padding),
            borderShadowBrush.Get(), 3.0f * s
        );
        
        dc->DrawLine(
            D2D1::Point2F(r.left + padding, r.top + padding),
            D2D1::Point2F(r.right - padding, r.bottom - padding),
            xBrush.Get(), 1.5f * s
        );
        dc->DrawLine(
            D2D1::Point2F(r.right - padding, r.top + padding),
            D2D1::Point2F(r.left + padding, r.bottom - padding),
            xBrush.Get(), 1.5f * s
        );
        
        dc->PopLayer();
        dc->SetTransform(oldTransform);
        
        dc->DrawRoundedRectangle(roundedRect, borderShadowBrush.Get(), 3.0f * s);
        dc->DrawRoundedRectangle(roundedRect, borderBrush.Get(), 1.5f * s);
    }
}

// ============================================================================
// Crop Overlay Layer
void UIRenderer::DrawCropOverlay(ID2D1DeviceContext* dc, HWND hwnd) {
    if (!g_cropState.IsActive) return;
    // Hide crop overlay when Ctrl is held down while not dragging, providing clean raw image view before drawing new region
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 && !g_cropState.IsDragging) return;

    extern bool GetPrimaryImageDisplayMetrics(HWND hwnd, ImageDisplayMetrics& out);
    ImageDisplayMetrics metrics{};
    if (!GetPrimaryImageDisplayMetrics(hwnd, metrics) || !metrics.valid) return;

    const float vpW = metrics.winW;
    const float vpH = metrics.winH;
    const float totalScale = metrics.totalScale;
    const float imgDrawX = metrics.imgDrawX;
    const float imgDrawY = metrics.imgDrawY;

    float sLeft = static_cast<float>((std::min)(g_cropState.CropLeft, g_cropState.CropRight)) * totalScale + imgDrawX;
    float sTop = static_cast<float>((std::min)(g_cropState.CropTop, g_cropState.CropBottom)) * totalScale + imgDrawY;
    float sRight = static_cast<float>((std::max)(g_cropState.CropLeft, g_cropState.CropRight)) * totalScale + imgDrawX;
    float sBottom = static_cast<float>((std::max)(g_cropState.CropTop, g_cropState.CropBottom)) * totalScale + imgDrawY;

    D2D1_RECT_F cropRect = D2D1::RectF(sLeft, sTop, sRight, sBottom);
    bool hasSelection = (sRight - sLeft > 2.0f && sBottom - sTop > 2.0f);

    // --- Mode Branch: AI Inpaint Mode vs Traditional Crop Mode ---
    if (g_cropState.Mode == RegionInteractionMode::AiInpaint) {
        g_cropState.WidthCapsuleRect = {};
        g_cropState.HeightCapsuleRect = {};
        g_cropState.InpaintCapsuleRect = {};
        g_cropState.InpaintExecuteBtnRect = {};
        g_cropState.InpaintCancelBtnRect = {};

        if (!hasSelection) {
            return;
        }

        // 1. Semi-transparent dimming outside selection
        ComPtr<ID2D1SolidColorBrush> dimBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f), &dimBrush);
        dc->FillRectangle(D2D1::RectF(0, 0, vpW, sTop), dimBrush.Get());
        dc->FillRectangle(D2D1::RectF(0, sBottom, vpW, vpH), dimBrush.Get());
        dc->FillRectangle(D2D1::RectF(0, sTop, sLeft, sBottom), dimBrush.Get());
        dc->FillRectangle(D2D1::RectF(sRight, sTop, vpW, sBottom), dimBrush.Get());

        // 2. Selection border & soft tint
        const auto& tp = QuickView::UI::Theme::GetThemePalette();
        ComPtr<ID2D1SolidColorBrush> inpaintBorderBrush, inpaintFillBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, 0.95f), &inpaintBorderBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.08f), &inpaintFillBrush);
        dc->FillRectangle(cropRect, inpaintFillBrush.Get());
        dc->DrawRectangle(cropRect, inpaintBorderBrush.Get(), 1.5f * m_uiScale);

        // 3. Handles for fine-tuning (only when not creating initial box drag)
        if (!g_cropState.IsDragging || g_cropState.ActiveHandle != 9) {
            float cw = (sRight - sLeft) / 3.0f;
            float ch = (sBottom - sTop) / 3.0f;
            auto drawInpaintHandle = [&](float hx, float hy, int handleId) {
                float hSize = 4.0f * m_uiScale;
                D2D1_RECT_F hr = D2D1::RectF(hx - hSize, hy - hSize, hx + hSize, hy + hSize);
                ID2D1SolidColorBrush* b = (g_cropState.ActiveHandle == handleId) ? m_accentBrush.Get() : inpaintBorderBrush.Get();
                dc->FillRectangle(hr, b);
                dc->DrawRectangle(hr, m_blackBrush.Get(), 1.0f);
            };
            drawInpaintHandle(sLeft, sTop, 0); // TopLeft
            drawInpaintHandle(sRight, sTop, 1); // TopRight
            drawInpaintHandle(sLeft, sBottom, 2); // BottomLeft
            drawInpaintHandle(sRight, sBottom, 3); // BottomRight
            drawInpaintHandle(sLeft + cw * 1.5f, sTop, 5); // Top
            drawInpaintHandle(sLeft + cw * 1.5f, sBottom, 6); // Bottom
            drawInpaintHandle(sLeft, sTop + ch * 1.5f, 7); // Left
            drawInpaintHandle(sRight, sTop + ch * 1.5f, 8); // Right
        }

        // 4. Interactive Action Capsule (Minimalist Geek Capsule: [ ✨ 开始重绘 (Enter) ] [ ✕ 取消 (Esc) ])
        float selW = sRight - sLeft;
        float selH = sBottom - sTop;
        if (!g_cropState.IsDragging && selW > 15.0f && selH > 15.0f) {
            float execBtnW = 120.0f * m_uiScale;
            float closeBtnW = 68.0f * m_uiScale;
            float padH = 6.0f * m_uiScale;
            float capW = execBtnW + closeBtnW + padH * 3.0f;
            float capH = 36.0f * m_uiScale;
            float capX = sLeft + (selW - capW) * 0.5f;
            const float marginX = 15.0f * m_uiScale;
            const float maxCapX = vpW - capW - marginX;
            capX = (maxCapX >= marginX) ? std::clamp(capX, marginX, maxCapX) : (std::max)(0.0f, (vpW - capW) * 0.5f);

            float capY = sBottom + 10.0f * m_uiScale;
            if (capY + capH > vpH - 15.0f * m_uiScale) {
                capY = sTop - capH - 10.0f * m_uiScale;
                if (capY < 10.0f * m_uiScale) {
                    capY = sBottom - capH - 8.0f * m_uiScale;
                }
            }

            D2D1_RECT_F capRect = D2D1::RectF(capX, capY, capX + capW, capY + capH);
            g_cropState.InpaintCapsuleRect = capRect;

            const auto& tp = QuickView::UI::Theme::GetThemePalette();
            ComPtr<ID2D1SolidColorBrush> capBg, capBorder, btnBg, btnHover;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.10f, 0.13f, 0.94f), &capBg);
            dc->CreateSolidColorBrush(D2D1::ColorF(0.25f, 0.30f, 0.40f, 0.85f), &capBorder);
            dc->CreateSolidColorBrush(tp.accentFill, &btnBg);
            dc->CreateSolidColorBrush(D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.85f), &btnHover);

            D2D1_ROUNDED_RECT roundCap = D2D1::RoundedRect(capRect, 8.0f * m_uiScale, 8.0f * m_uiScale);
            dc->FillRoundedRectangle(roundCap, capBg.Get());
            dc->DrawRoundedRectangle(roundCap, capBorder.Get(), 1.0f * m_uiScale);

            // Execute Button
            D2D1_RECT_F execBtnRect = D2D1::RectF(capRect.left + padH, capRect.top + padH * 0.7f,
                                                 capRect.left + padH + execBtnW, capRect.bottom - padH * 0.7f);
            g_cropState.InpaintExecuteBtnRect = execBtnRect;

            D2D1_ROUNDED_RECT roundExec = D2D1::RoundedRect(execBtnRect, 5.0f * m_uiScale, 5.0f * m_uiScale);
            dc->FillRoundedRectangle(roundExec, g_cropState.InpaintHoverExecute ? btnHover.Get() : btnBg.Get());
            dc->DrawRoundedRectangle(roundExec, m_accentBrush.Get(), 1.0f * m_uiScale);

            const wchar_t* execText = L"✨ 开始重绘 ↵";
            ComPtr<IDWriteTextLayout> execLayout;
            if (m_dwriteFactory && m_osdFormat) {
                m_dwriteFactory->CreateTextLayout(execText, static_cast<UINT32>(wcslen(execText)), m_osdFormat.Get(), execBtnW, execBtnRect.bottom - execBtnRect.top, &execLayout);
            }
            if (execLayout) {
                execLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                execLayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ComPtr<ID2D1SolidColorBrush> onAccentBrush;
                dc->CreateSolidColorBrush(tp.onAccentText, &onAccentBrush);
                dc->DrawTextLayout(D2D1::Point2F(execBtnRect.left, execBtnRect.top), execLayout.Get(), onAccentBrush ? onAccentBrush.Get() : m_whiteBrush.Get());
            }

            // Close Button (✕ 取消)
            D2D1_RECT_F closeBtnRect = D2D1::RectF(execBtnRect.right + padH, execBtnRect.top,
                                                  execBtnRect.right + padH + closeBtnW, execBtnRect.bottom);
            g_cropState.InpaintCancelBtnRect = closeBtnRect;

            D2D1_ROUNDED_RECT roundClose = D2D1::RoundedRect(closeBtnRect, 5.0f * m_uiScale, 5.0f * m_uiScale);
            if (g_cropState.InpaintHoverCancel) {
                ComPtr<ID2D1SolidColorBrush> redHover;
                dc->CreateSolidColorBrush(D2D1::ColorF(0.85f, 0.25f, 0.25f, 0.9f), &redHover);
                dc->FillRoundedRectangle(roundClose, redHover.Get());
            } else {
                ComPtr<ID2D1SolidColorBrush> cancelBg;
                dc->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.20f, 0.25f, 0.85f), &cancelBg);
                dc->FillRoundedRectangle(roundClose, cancelBg.Get());
            }
            dc->DrawRoundedRectangle(roundClose, capBorder.Get(), 0.8f * m_uiScale);
            const wchar_t* cancelText = L"✕ 取消";
            ComPtr<IDWriteTextLayout> closeLayout;
            if (m_dwriteFactory && m_osdFormat) {
                m_dwriteFactory->CreateTextLayout(cancelText, static_cast<UINT32>(wcslen(cancelText)), m_osdFormat.Get(), closeBtnW, closeBtnRect.bottom - closeBtnRect.top, &closeLayout);
            }
            if (closeLayout) {
                closeLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                closeLayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                dc->DrawTextLayout(D2D1::Point2F(closeBtnRect.left, closeBtnRect.top), closeLayout.Get(), m_whiteBrush.Get());
            }
        }
        return;
    }

    // --- Standard Crop Mode Rendering ---
    // 1. Darken outside
    dc->FillRectangle(D2D1::RectF(0, 0, vpW, sTop), m_blackBrush.Get());
    dc->FillRectangle(D2D1::RectF(0, sBottom, vpW, vpH), m_blackBrush.Get());
    dc->FillRectangle(D2D1::RectF(0, sTop, sLeft, sBottom), m_blackBrush.Get());
    dc->FillRectangle(D2D1::RectF(sRight, sTop, vpW, sBottom), m_blackBrush.Get());

    // 2. White border
    dc->DrawRectangle(cropRect, m_whiteBrush.Get(), 1.5f * m_uiScale);

    // 3. Rule of Thirds
    float cw = (sRight - sLeft) / 3.0f;
    float ch = (sBottom - sTop) / 3.0f;
    ComPtr<ID2D1SolidColorBrush> gridBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.4f), &gridBrush);
    
    dc->DrawLine(D2D1::Point2F(sLeft + cw, sTop), D2D1::Point2F(sLeft + cw, sBottom), gridBrush.Get(), 1.0f * m_uiScale);
    dc->DrawLine(D2D1::Point2F(sLeft + 2*cw, sTop), D2D1::Point2F(sLeft + 2*cw, sBottom), gridBrush.Get(), 1.0f * m_uiScale);
    dc->DrawLine(D2D1::Point2F(sLeft, sTop + ch), D2D1::Point2F(sRight, sTop + ch), gridBrush.Get(), 1.0f * m_uiScale);
    dc->DrawLine(D2D1::Point2F(sLeft, sTop + 2*ch), D2D1::Point2F(sRight, sTop + 2*ch), gridBrush.Get(), 1.0f * m_uiScale);

    // 4. Handles
    auto drawCropHandle = [&](float hx, float hy, int handleId) {
        float hSize = 5.0f * m_uiScale;
        D2D1_RECT_F hr = D2D1::RectF(hx - hSize, hy - hSize, hx + hSize, hy + hSize);
        ID2D1SolidColorBrush* b = (g_cropState.ActiveHandle == handleId) ? m_accentBrush.Get() : m_whiteBrush.Get();
        dc->FillRectangle(hr, b);
        dc->DrawRectangle(hr, m_blackBrush.Get(), 1.0f);
    };
    drawCropHandle(sLeft, sTop, 0); // TopLeft
    drawCropHandle(sRight, sTop, 1); // TopRight
    drawCropHandle(sLeft, sBottom, 2); // BottomLeft
    drawCropHandle(sRight, sBottom, 3); // BottomRight
    drawCropHandle(sLeft + cw * 1.5f, sTop, 5); // Top
    drawCropHandle(sLeft + cw * 1.5f, sBottom, 6); // Bottom
    drawCropHandle(sLeft, sTop + ch * 1.5f, 7); // Left
    drawCropHandle(sRight, sTop + ch * 1.5f, 8); // Right

    // 5. Dimension Label Input Badge (Interactive Width & Height Capsules for Crop Mode)
    int cropW = (int)std::round(g_cropState.CropRight - g_cropState.CropLeft);
    int cropH = (int)std::round(g_cropState.CropBottom - g_cropState.CropTop);
    
    uint64_t ms = GetTickCount64();
    bool showCaret = ((ms / 500) % 2 == 0);

    wchar_t wStr[32], hStr[32];
    if (g_cropState.FocusedField == CropState::InputField::Width) {
        swprintf_s(wStr, L"%s%s", g_cropState.InputBuffer, showCaret ? L"|" : L"");
    } else {
        swprintf_s(wStr, L"%d", cropW);
    }
    
    if (g_cropState.FocusedField == CropState::InputField::Height) {
        swprintf_s(hStr, L"%s%s", g_cropState.InputBuffer, showCaret ? L"|" : L"");
    } else {
        swprintf_s(hStr, L"%d", cropH);
    }

    ComPtr<IDWriteTextLayout> wLayout, hLayout, timesLayout, unitLayout;
    if (m_dwriteFactory && m_osdFormat) {
        m_dwriteFactory->CreateTextLayout(wStr, (UINT32)wcslen(wStr), m_osdFormat.Get(), 200.0f * m_uiScale, 30.0f * m_uiScale, &wLayout);
        m_dwriteFactory->CreateTextLayout(hStr, (UINT32)wcslen(hStr), m_osdFormat.Get(), 200.0f * m_uiScale, 30.0f * m_uiScale, &hLayout);
        m_dwriteFactory->CreateTextLayout(L"×", 1, m_osdFormat.Get(), 50.0f * m_uiScale, 30.0f * m_uiScale, &timesLayout);
        m_dwriteFactory->CreateTextLayout(L"px", 2, m_osdFormat.Get(), 50.0f * m_uiScale, 30.0f * m_uiScale, &unitLayout);
    }

    if (wLayout && hLayout) {
        DWRITE_TEXT_METRICS wTm{}, hTm{}, xTm{}, uTm{};
        wLayout->GetMetrics(&wTm);
        hLayout->GetMetrics(&hTm);
        if (timesLayout) timesLayout->GetMetrics(&xTm);
        if (unitLayout) unitLayout->GetMetrics(&uTm);

        float padH = 8.0f * m_uiScale;
        float capH = 26.0f * m_uiScale;

        float wCapWidth = (std::max)(36.0f * m_uiScale, wTm.width + padH * 2.0f);
        float hCapWidth = (std::max)(36.0f * m_uiScale, hTm.width + padH * 2.0f);
        float timesWidth = xTm.width + 8.0f * m_uiScale;
        float unitWidth = uTm.width + 8.0f * m_uiScale;

        float startX = sLeft;
        float startY = sTop - capH - 8.0f * m_uiScale;
        if (startY < 6.0f * m_uiScale) {
            startY = sTop + 8.0f * m_uiScale; // Move inside crop box top-left if too close to window top
        }

        D2D1_RECT_F wRect = D2D1::RectF(startX, startY, startX + wCapWidth, startY + capH);
        D2D1_RECT_F xRect = D2D1::RectF(wRect.right, startY, wRect.right + timesWidth, startY + capH);
        D2D1_RECT_F hRect = D2D1::RectF(xRect.right, startY, xRect.right + hCapWidth, startY + capH);
        D2D1_RECT_F uRect = D2D1::RectF(hRect.right, startY, hRect.right + unitWidth, startY + capH);

        // Store interactive hit test rects in g_cropState
        g_cropState.WidthCapsuleRect = wRect;
        g_cropState.HeightCapsuleRect = hRect;

        ComPtr<ID2D1SolidColorBrush> capBgBrush, redBrush;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.12f, 0.12f, 0.14f, 0.92f), &capBgBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.25f, 0.25f, 1.0f), &redBrush);

        // 1. Draw Width Capsule
        D2D1_ROUNDED_RECT wCap = D2D1::RoundedRect(wRect, 4.0f * m_uiScale, 4.0f * m_uiScale);
        bool wFocused = (g_cropState.FocusedField == CropState::InputField::Width);
        bool wHovered = (g_cropState.HoverField == CropState::InputField::Width);
        bool wInvalid = wFocused && g_cropState.IsInputInvalid;

        dc->FillRoundedRectangle(wCap, capBgBrush.Get());
        ID2D1SolidColorBrush* wBorderBrush = wInvalid ? redBrush.Get() : (wFocused ? m_accentBrush.Get() : (wHovered ? m_whiteBrush.Get() : m_blackBrush.Get()));
        float wBorderThick = (wInvalid || wFocused || wHovered) ? 1.5f * m_uiScale : 1.0f * m_uiScale;
        dc->DrawRoundedRectangle(wCap, wBorderBrush, wBorderThick);

        float textY = startY + (capH - wTm.height) * 0.5f;
        dc->DrawTextLayout(D2D1::Point2F(wRect.left + (wCapWidth - wTm.width) * 0.5f, textY), wLayout.Get(), m_whiteBrush.Get());

        // 2. Draw "×"
        if (timesLayout) {
            dc->DrawTextLayout(D2D1::Point2F(xRect.left + 4.0f * m_uiScale, startY + (capH - xTm.height) * 0.5f), timesLayout.Get(), m_whiteBrush.Get());
        }

        // 3. Draw Height Capsule
        D2D1_ROUNDED_RECT hCap = D2D1::RoundedRect(hRect, 4.0f * m_uiScale, 4.0f * m_uiScale);
        bool hFocused = (g_cropState.FocusedField == CropState::InputField::Height);
        bool hHovered = (g_cropState.HoverField == CropState::InputField::Height);
        bool hInvalid = hFocused && g_cropState.IsInputInvalid;

        dc->FillRoundedRectangle(hCap, capBgBrush.Get());
        ID2D1SolidColorBrush* hBorderBrush = hInvalid ? redBrush.Get() : (hFocused ? m_accentBrush.Get() : (hHovered ? m_whiteBrush.Get() : m_blackBrush.Get()));
        float hBorderThick = (hInvalid || hFocused || hHovered) ? 1.5f * m_uiScale : 1.0f * m_uiScale;
        dc->DrawRoundedRectangle(hCap, hBorderBrush, hBorderThick);

        dc->DrawTextLayout(D2D1::Point2F(hRect.left + (hCapWidth - hTm.width) * 0.5f, textY), hLayout.Get(), m_whiteBrush.Get());

        // 4. Draw "px"
        if (unitLayout) {
            dc->DrawTextLayout(D2D1::Point2F(uRect.left + 4.0f * m_uiScale, startY + (capH - uTm.height) * 0.5f), unitLayout.Get(), m_whiteBrush.Get());
        }
    }
}
