#include "pch.h"
#include "CompareController.h"
#include <algorithm>
#include "AppStrings.h"
#include "ImageLoader.h"
#include "SettingsOverlay.h"
#include "OSDState.h"
#include "ImageTypes.h"
#include "ImageResource.h"
#include "SupportedExtensions.h"
#include "StringUtils.h"
#include "FilmstripPolicy.h"


extern bool g_isLeftPaneDecoding;
extern float g_uiScale;
extern AppConfig g_config;
extern OSDState g_osd;

extern CompareView GetRightCompareView();
extern int GetEffectiveExifOrientation(int orientation, const EditState& state);
extern void DrawResourceIntoViewport(ID2D1DeviceContext* ctx, const ImageResource& res, int exifOrientation, const CompareView& view, const D2D1_RECT_F& viewport, DXGI_FORMAT targetSurfaceFormat = DXGI_FORMAT_B8G8R8A8_UNORM, float targetSdrWhiteNits = 80.0f);
extern FireAndForget LoadImageAsync(HWND hwnd, std::wstring path, bool showOSD = true, QuickView::BrowseDirection dir = QuickView::BrowseDirection::IDLE);
extern void RequestRepaint(QuickView::PaintLayer layer);
extern float ClampCompareRatio(float ratio);
extern FireAndForget UpdateCompareLeftHistogramAsync(HWND hwnd, std::wstring path);
extern bool IsTelemetryNeeded();
extern void AdjustWindowForOverlay(HWND hwnd, bool restore);
extern void SnapWindowToCompareImages(HWND hwnd);
extern void RefreshImageDisplay(HWND hwnd);
extern void SyncDCompState(HWND hwnd, float w, float h, bool animate = false);
extern bool RenderImageToDComp(HWND hwnd, ImageResource& res, bool isFirst);
extern void SyncAnimationPlaybackTimers(HWND hwnd);
extern void DeactivateWebContentForCompare(HWND hwnd);
extern void RasterizeComplexSvgForComparePane(HWND hwnd, PaneSlot slot);
extern std::atomic<bool> g_forceTitanTileReseed;
extern bool g_animPlaying;
extern void SuspendFilmstripForMode(HWND hwnd, QuickView::FilmstripSuspendReason reason);
extern void ResumeFilmstripFromMode(HWND hwnd, QuickView::FilmstripSuspendReason reason);

#include "QuickView.h"

#include "PaneContext.h"
#include "Toolbar.h"
#include "GalleryOverlay.h"
#include "RenderEngine.h"
#include "UIRenderer.h"
#include "CoroutineTypes.h"


#include "ImageEngine.h"
#include "AppContext.h"
extern std::unique_ptr<ImageEngine> g_imageEngine;
#include "CompositionEngine.h"
extern CompositionEngine* g_compEngine;

extern CompareSlotCallback g_leftPaneReadyCallback;
extern void MarkCompareDirty();
extern void ReloadCurrentImage(HWND hwnd);
extern float ComputeZoomMultiplier(float delta, bool fineInterval);
extern void ApplyCompareZoomWithMultiplier([[maybe_unused]] HWND hwnd, ComparePane pane, float multiplier, const POINT* anchorPoint, bool syncZoom);

extern PaneContext g_panes[2];
extern Toolbar g_toolbar;
extern std::unique_ptr<CRenderEngine> g_renderEngine;
extern std::unique_ptr<UIRenderer> g_uiRenderer;
extern void AdjustWindowToImage(HWND hwnd);

CompareController::CompareController(AppContext& context) : m_context(context) {}

void CompareController::Render([[maybe_unused]] ID2D1DeviceContext* ctx) {
    if (m_hwnd) {
        RenderComposite(m_hwnd);
    }
}

std::optional<LRESULT> CompareController::HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    m_hwnd = hwnd;
    if (!IsActive()) return std::nullopt;

    switch (message) {
        case WM_LBUTTONDOWN: {
            int x = (short)LOWORD(lParam);
            int y = (short)HIWORD(lParam);
            return OnLButtonDown(hwnd, x, y);
        }
        case WM_LBUTTONUP: {
            int x = (short)LOWORD(lParam);
            int y = (short)HIWORD(lParam);
            return OnLButtonUp(hwnd, x, y);
        }
        case WM_MOUSEMOVE: {
            int x = (short)LOWORD(lParam);
            int y = (short)HIWORD(lParam);
            return OnMouseMove(hwnd, x, y);
        }
        case WM_KEYDOWN: {
            if (wParam == VK_ESCAPE && m_context.Compare.draggingDivider) {
                m_context.Compare.draggingDivider = false;
                ReleaseCapture();
                MarkDirty();
                return 0;
            }
            return OnKeyDown(hwnd, wParam);
        }
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (IsNearCompareDivider(hwnd, pt)) {
                    SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            break;
        }
        case WM_CAPTURECHANGED: {
            if (m_context.Compare.draggingDivider && (HWND)lParam != hwnd) {
                m_context.Compare.draggingDivider = false;
                MarkDirty();
                RequestRepaint(QuickView::PaintLayer::Image | QuickView::PaintLayer::Static);
            }
            break;
        }
        case WM_TIMER: {
            if (wParam == 999) {
                bool changed = false;
                const float step = 0.15f;
                if (m_context.Compare.showDividerHandle) {
                    if (m_context.Compare.dividerOpacity < 1.0f) {
                        m_context.Compare.dividerOpacity = std::min(1.0f, m_context.Compare.dividerOpacity + step);
                        changed = true;
                    }
                } else {
                    if (m_context.Compare.dividerOpacity > 0.0f) {
                        m_context.Compare.dividerOpacity = std::max(0.0f, m_context.Compare.dividerOpacity - step);
                        changed = true;
                    }
                }

                if (changed) {
                    MarkDirty();
                    RequestRepaint(QuickView::PaintLayer::Image | QuickView::PaintLayer::Dynamic);
                } else {
                    KillTimer(hwnd, 999);
                }
                return 0;
            }
            break;
        }
    }
    return std::nullopt;
}

std::optional<LRESULT> CompareController::OnLButtonDown(HWND hwnd, int x, int y) {
    POINT pt = { x, y };
    m_context.Compare.activePane = HitTest(hwnd, pt);
    m_context.Compare.selectedPane = m_context.Compare.activePane;
    UpdateRawButton();
    MarkDirty();
    RequestRepaint(QuickView::PaintLayer::Image | QuickView::PaintLayer::Static);

    if (IsNearCompareDivider(hwnd, pt)) {
        m_context.Compare.draggingDivider = true;
        SetCapture(hwnd);
        return 0; 
    }
    return std::nullopt;
}

std::optional<LRESULT> CompareController::OnLButtonUp([[maybe_unused]] HWND hwnd, [[maybe_unused]] int x, [[maybe_unused]] int y) {
    if (m_context.Compare.draggingDivider) {
        m_context.Compare.draggingDivider = false;
        ReleaseCapture();
        MarkDirty();
        return 0; 
    }
    return std::nullopt;
}

std::optional<LRESULT> CompareController::OnMouseMove(HWND hwnd, int x, int y) {
    POINT pt = { x, y };
    if (m_context.Compare.draggingDivider) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (rc.right > 0) {
            m_context.Compare.splitRatio = std::max(0.05f, std::min((float)x / rc.right, 0.95f));
            GetPaneContext(PaneSlot::Primary).view.CompareSplitRatio = m_context.Compare.splitRatio;
            MarkDirty();
            SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom, false);
            RequestRepaint(QuickView::PaintLayer::Image | QuickView::PaintLayer::Static);
        }
        return 0; 
    }

    if (!GetPaneContext(PaneSlot::Primary).view.IsDragging && !GetPaneContext(PaneSlot::Primary).view.IsMiddleDragWindow) {
        m_context.Compare.activePane = HitTest(hwnd, pt);
    }

    if (IsNearCompareDivider(hwnd, pt)) {
        if (!m_context.Compare.showDividerHandle) {
            m_context.Compare.showDividerHandle = true;
            SetTimer(hwnd, 999, 16, nullptr); // Fade in timer
        }
    } else if (!m_context.Compare.draggingDivider) {
        if (m_context.Compare.showDividerHandle) {
            m_context.Compare.showDividerHandle = false;
            SetTimer(hwnd, 999, 16, nullptr); // Fade out timer
        }
    }
    return std::nullopt;
}

std::optional<LRESULT> CompareController::OnKeyDown([[maybe_unused]] HWND hwnd, [[maybe_unused]] WPARAM key) {
    return std::nullopt;
}

bool CompareController::IsNearCompareDivider(HWND hwnd, POINT ptClient, float threshold) const {
    if (!IsActive() || m_context.Compare.mode != ViewMode::CompareWipe) return false;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float w = (float)(rc.right - rc.left);
    if (w <= 1.0f) return false;
    const float splitX = ClampCompareRatio(m_context.Compare.splitRatio) * w;
    return fabsf((float)ptClient.x - splitX) <= threshold;
}

void CompareController::UpdateRawButton() {
    bool leftIsRaw = !GetPaneContext(PaneSlot::Left).path.empty() && QuickView::IsRawPath(GetPaneContext(PaneSlot::Left).path);
    bool rightIsRaw = !GetPaneContext(PaneSlot::Primary).path.empty() && QuickView::IsRawPath(GetPaneContext(PaneSlot::Primary).path);
    bool anyRaw = leftIsRaw || rightIsRaw;
    bool selectedIsRaw = (m_context.Compare.selectedPane == ComparePane::Left) ? leftIsRaw : rightIsRaw;
    
    // [Fix] Read isolated decode state from the metadata of the selected pane instead of global g_runtime.ForceRawDecode
    bool isFullDecode = false;
    if (m_context.Compare.selectedPane == ComparePane::Left) {
        if (leftIsRaw) isFullDecode = GetPaneContext(PaneSlot::Left).metadata.IsRawFullDecode;
    } else {
        if (rightIsRaw) isFullDecode = GetPaneContext(PaneSlot::Primary).metadata.IsRawFullDecode;
    }

    g_toolbar.SetCompareRawState(anyRaw, selectedIsRaw, isFullDecode);
}


void AdjustWindowToImage(HWND hwnd);





FireAndForget CompareController::LoadImageIntoLeftSlot([[maybe_unused]] HWND hwnd, std::wstring path, CompareSlotCallback callback) {
    const std::wstring localPath = path;
    if (localPath.empty() || !g_imageEngine) {
        callback.Invoke(false);
        callback.Reset();
        co_return;
    }

    g_leftPaneReadyCallback = std::move(callback);
    
    // Set left pane state to decoding/loading
    g_isLeftPaneDecoding = true;
    RequestRepaint(QuickView::PaintLayer::Dynamic);
    extern void SyncDecodeProgressTimer(HWND hwnd);
    SyncDecodeProgressTimer(hwnd);

    uintmax_t fileSize = 0;
    std::wstring archivePath;
    size_t entryIndex = 0;
    if (FileNavigator::ParseVirtualPath(localPath, archivePath, entryIndex)) {
        // Virtual archive entry
    } else {
        fileSize = QuickView::QueryFileSize(localPath.c_str());
    }

    // Increment generation ID on Left slot to invalidate stale loads
    auto& leftPane = GetPaneContext(PaneSlot::Left);
    leftPane.Reset(); // This increments generationId
    AppContext::GetInstance().Minimaps[1].ResetLayout();
    
    g_imageEngine->NavigateTo(localPath, fileSize, 0, PaneSlot::Left, leftPane.generationId);
    co_return;
}




bool CompareController::IsActive() const {
    return m_context.Compare.mode != ViewMode::Single;
}


float CompareController::GetSplitRatio() const {
    return (m_context.Compare.mode == ViewMode::CompareSideBySide) ? 0.5f : ClampCompareRatio(m_context.Compare.splitRatio);
}


void CompareController::MarkDirty() {
    m_context.Compare.dirty = true;
}


D2D1_RECT_F CompareController::GetViewport([[maybe_unused]] HWND hwnd, ComparePane pane) const {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float w = (float)(rc.right - rc.left);
    const float h = (float)(rc.bottom - rc.top);
    const float splitX = GetSplitRatio() * w;

    if (m_context.Compare.mode == ViewMode::CompareSideBySide) {
        if (pane == ComparePane::Left) {
            return D2D1::RectF(0.0f, 0.0f, splitX, h);
        }
        return D2D1::RectF(splitX, 0.0f, w, h);
    }

    // Wipe mode: both occupy full viewport.
    return D2D1::RectF(0.0f, 0.0f, w, h);
}


ComparePane CompareController::HitTest([[maybe_unused]] HWND hwnd, POINT ptClient) const {
    if (!IsActive()) return ComparePane::Right;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float w = (float)(rc.right - rc.left);
    const float splitX = GetSplitRatio() * w;
    return ((float)ptClient.x < splitX) ? ComparePane::Left : ComparePane::Right;
}


void CompareController::CaptureCurrentImageAsLeft() {
    if (!GetPaneContext(PaneSlot::Primary).resource || GetPaneContext(PaneSlot::Primary).path.empty()) return;

    GetPaneContext(PaneSlot::Left).Reset();
    GetPaneContext(PaneSlot::Left).resource = GetPaneContext(PaneSlot::Primary).resource.Clone();
    GetPaneContext(PaneSlot::Left).metadata = GetPaneContext(PaneSlot::Primary).metadata;
    GetPaneContext(PaneSlot::Left).currentFrame = GetPaneContext(PaneSlot::Primary).currentFrame;

    // For Complex SVG (WebView2), clear single-pane overscan capture / partial D2D SVG
    // so Compare Mode rasterizes a clean aspect-accurate bitmap via WebViewThumbService.
    if (GetPaneContext(PaneSlot::Left).resource.isWebView) {
        GetPaneContext(PaneSlot::Left).resource.bitmap.Reset();
        GetPaneContext(PaneSlot::Left).resource.svgDoc.Reset();
        GetPaneContext(PaneSlot::Left).resource.webViewVisual.Reset();
    }

    // Ensure Left pane represents the pristine 1.0x unscaled original frame
    if (GetPaneContext(PaneSlot::Left).resource.baseNormalBitmap) {
        GetPaneContext(PaneSlot::Left).resource.bitmap = GetPaneContext(PaneSlot::Left).resource.baseNormalBitmap;
    }
    GetPaneContext(PaneSlot::Left).resource.srScale = 1.0f;
    GetPaneContext(PaneSlot::Left).resource.currentSrLevel = 1.0f;
    GetPaneContext(PaneSlot::Left).resource.promotedSrBitmap.Reset();
    GetPaneContext(PaneSlot::Left).resource.promotedSrTexture.Reset();
    GetPaneContext(PaneSlot::Left).metadata.HasSr = false;
    GetPaneContext(PaneSlot::Left).metadata.SrWidth = 0;
    GetPaneContext(PaneSlot::Left).metadata.SrHeight = 0;
    GetPaneContext(PaneSlot::Left).metadata.SrScale = 1.0f;

    GetPaneContext(PaneSlot::Left).path = GetPaneContext(PaneSlot::Primary).path;
    GetPaneContext(PaneSlot::Left).valid = true;
    GetPaneContext(PaneSlot::Left).view.Zoom = GetPaneContext(PaneSlot::Primary).view.Zoom;
    GetPaneContext(PaneSlot::Left).view.PanX = GetPaneContext(PaneSlot::Primary).view.PanX;
    GetPaneContext(PaneSlot::Left).view.PanY = GetPaneContext(PaneSlot::Primary).view.PanY;
    GetPaneContext(PaneSlot::Left).view.ExifOrientation = GetPaneContext(PaneSlot::Primary).view.ExifOrientation;
    GetPaneContext(PaneSlot::Left).metadata.ExifOrientation = GetPaneContext(PaneSlot::Primary).metadata.ExifOrientation;
    GetPaneContext(PaneSlot::Left).CmsModeOverride = g_runtime.CmsModeOverride;
    GetPaneContext(PaneSlot::Left).EnableSoftProofing = g_runtime.EnableSoftProofing;
    GetPaneContext(PaneSlot::Left).SoftProofProfilePath = g_runtime.SoftProofProfilePath;
    if (g_toolbar.IsBookOrComicMode()) {
        auto& leftEdit = GetPaneContext(PaneSlot::Left).editState;
        const auto& primaryEdit = GetPaneContext(PaneSlot::Primary).editState;
        leftEdit.TotalRotation = primaryEdit.TotalRotation;
        leftEdit.FlippedH = primaryEdit.FlippedH;
        leftEdit.FlippedV = primaryEdit.FlippedV;
        leftEdit.PendingTransforms = primaryEdit.PendingTransforms;
        leftEdit.IsDirty = false;
    }
}


bool CompareController::RenderComposite(HWND hwnd) {
    if (!g_compEngine || !g_compEngine->IsInitialized()) return false;
    if (!GetPaneContext(PaneSlot::Left).valid || !GetPaneContext(PaneSlot::Primary).resource) return false;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    const UINT winW = (UINT)(rc.right - rc.left);
    const UINT winH = (UINT)(rc.bottom - rc.top);
    if (winW == 0 || winH == 0) return false;

    DXGI_FORMAT compareSurfaceFormat = GetImageResourceSurfaceFormat(GetPaneContext(PaneSlot::Primary).resource);
    if (GetPaneContext(PaneSlot::Left).resource.bitmap) {
        const DXGI_FORMAT leftFormat = GetImageResourceSurfaceFormat(GetPaneContext(PaneSlot::Left).resource);
        if (leftFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            compareSurfaceFormat = leftFormat;
        }
    }

    const float rawSdrWhite = g_compEngine->GetDisplayColorState().sdrWhiteLevelNits;
    const float sdrWhiteNits = (rawSdrWhite > 0.0f) ? rawSdrWhite : 80.0f;
    const float uiWhite = (compareSurfaceFormat == DXGI_FORMAT_R16G16B16A16_FLOAT)
        ? (std::max)(1.0f, sdrWhiteNits / 80.0f)
        : 1.0f;

    const bool compareAlpha = GetPaneContext(PaneSlot::Primary).metadata.hasAlpha || GetPaneContext(PaneSlot::Left).metadata.hasAlpha;
    ID2D1DeviceContext* ctx = g_compEngine->BeginPendingUpdate(winW, winH, false, 0, 0, false, compareSurfaceFormat, compareAlpha);
    if (!ctx) return false;

    // [Fix] Capture initial transform (e.g. DComp Atlas offset) to avoid Double Translation
    D2D1_MATRIX_3X2_F origTransform;
    ctx->GetTransform(&origTransform);

    // [Geek Glass] Capture Compare results for UI backgrounds
    ComPtr<ID2D1CommandList> cmdList;
    ctx->CreateCommandList(&cmdList);
    ComPtr<ID2D1Image> origTarget;
    ctx->GetTarget(&origTarget);

    // Set recording target and reset transform to Identity for 'clean' command list
    ctx->SetTarget(cmdList.Get());
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());

    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    const CompareView rightView = GetRightCompareView();

    // Logic for drawing the composite (moved into cmdList recording)
    auto DrawDividerHandleInternal = [&](float splitX, float winH, float opacity) {
        const float s = g_uiScale;
        const float radius = 11.0f * s;
        const float centerY = winH * 0.5f;
        if (winH < radius * 2.0f + 4.0f) return;

        ComPtr<ID2D1SolidColorBrush> bgBrush;
        ComPtr<ID2D1SolidColorBrush> borderBrush;
        ComPtr<ID2D1SolidColorBrush> arrowBrush;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.50f * opacity), &bgBrush))) return;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(uiWhite, uiWhite, uiWhite, 0.85f * opacity), &borderBrush))) return;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(uiWhite, uiWhite, uiWhite, 0.95f * opacity), &arrowBrush))) return;

        D2D1_ELLIPSE ellipse = D2D1::Ellipse(D2D1::Point2F(splitX, centerY), radius, radius);
        ctx->FillEllipse(ellipse, bgBrush.Get());
        ctx->DrawEllipse(ellipse, borderBrush.Get(), 1.0f * s);

        const float chevron = 4.5f * s;
        const float gap = 2.0f * s;
        ComPtr<ID2D1Factory> factory;
        ctx->GetFactory(&factory);
        if (!factory) return;

        D2D1_STROKE_STYLE_PROPERTIES strokeProps = {};
        strokeProps.startCap = D2D1_CAP_STYLE_ROUND;
        strokeProps.endCap = D2D1_CAP_STYLE_ROUND;
        strokeProps.lineJoin = D2D1_LINE_JOIN_ROUND;
        ComPtr<ID2D1StrokeStyle> strokeStyle;
        factory->CreateStrokeStyle(strokeProps, nullptr, 0, &strokeStyle);

        float strokeWidth = 1.6f * s;
        ctx->DrawLine(D2D1::Point2F(splitX - gap, centerY - chevron), D2D1::Point2F(splitX - gap - chevron, centerY), arrowBrush.Get(), strokeWidth, strokeStyle.Get());
        ctx->DrawLine(D2D1::Point2F(splitX - gap - chevron, centerY), D2D1::Point2F(splitX - gap, centerY + chevron), arrowBrush.Get(), strokeWidth, strokeStyle.Get());
        ctx->DrawLine(D2D1::Point2F(splitX + gap, centerY - chevron), D2D1::Point2F(splitX + gap + chevron, centerY), arrowBrush.Get(), strokeWidth, strokeStyle.Get());
        ctx->DrawLine(D2D1::Point2F(splitX + gap + chevron, centerY), D2D1::Point2F(splitX + gap, centerY + chevron), arrowBrush.Get(), strokeWidth, strokeStyle.Get());
    };

    if (m_context.Compare.mode == ViewMode::CompareWipe) {
        const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, (float)winW, (float)winH);
        const float splitX = ClampCompareRatio(m_context.Compare.splitRatio) * (float)winW;
        const D2D1_RECT_F leftClip = D2D1::RectF(0.0f, 0.0f, splitX, (float)winH);
        const D2D1_RECT_F rightClip = D2D1::RectF(splitX, 0.0f, (float)winW, (float)winH);

        ctx->PushAxisAlignedClip(leftClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        int leftExif = GetEffectiveExifOrientation(GetPaneContext(PaneSlot::Left).view.ExifOrientation, GetPaneContext(PaneSlot::Left).editState);
        DrawResourceIntoViewport(ctx, GetPaneContext(PaneSlot::Left).resource, leftExif, GetPaneContext(PaneSlot::Left).view, full, compareSurfaceFormat, sdrWhiteNits);
        ctx->PopAxisAlignedClip();

        ctx->PushAxisAlignedClip(rightClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        int rightExif = GetEffectiveExifOrientation(GetPaneContext(PaneSlot::Primary).view.ExifOrientation, GetPaneContext(PaneSlot::Primary).editState);
        DrawResourceIntoViewport(ctx, GetPaneContext(PaneSlot::Primary).resource, rightExif, rightView, full, compareSurfaceFormat, sdrWhiteNits);
        ctx->PopAxisAlignedClip();

        ComPtr<ID2D1SolidColorBrush> dividerBrush;
        ctx->CreateSolidColorBrush(D2D1::ColorF(uiWhite, uiWhite, uiWhite, 0.85f), &dividerBrush);
        if (dividerBrush) {
            ctx->DrawLine(D2D1::Point2F(splitX, 0.0f), D2D1::Point2F(splitX, (float)winH), dividerBrush.Get(), 2.0f);
        }
        DrawDividerHandleInternal(splitX, (float)winH, m_context.Compare.dividerOpacity);
    } else {
        const float splitX = 0.5f * (float)winW;
        const D2D1_RECT_F leftVp = D2D1::RectF(0.0f, 0.0f, splitX, (float)winH);
        const D2D1_RECT_F rightVp = D2D1::RectF(splitX, 0.0f, (float)winW, (float)winH);
        int leftExif = GetEffectiveExifOrientation(GetPaneContext(PaneSlot::Left).view.ExifOrientation, GetPaneContext(PaneSlot::Left).editState);
        int rightExif = GetEffectiveExifOrientation(GetPaneContext(PaneSlot::Primary).view.ExifOrientation, GetPaneContext(PaneSlot::Primary).editState);
        DrawResourceIntoViewport(ctx, GetPaneContext(PaneSlot::Left).resource, leftExif, GetPaneContext(PaneSlot::Left).view, leftVp, compareSurfaceFormat, sdrWhiteNits);
        DrawResourceIntoViewport(ctx, GetPaneContext(PaneSlot::Primary).resource, rightExif, rightView, rightVp, compareSurfaceFormat, sdrWhiteNits);

        ComPtr<ID2D1SolidColorBrush> dividerBrush;
        ctx->CreateSolidColorBrush(D2D1::ColorF(uiWhite, uiWhite, uiWhite, 0.35f), &dividerBrush);
        if (dividerBrush) {
            ctx->DrawLine(D2D1::Point2F(splitX, 0.0f), D2D1::Point2F(splitX, (float)winH), dividerBrush.Get(), 1.0f);
        }
    }

    cmdList->Close();
    ctx->SetTarget(origTarget.Get());
    ctx->SetTransform(origTransform); // Restore offset transform
    ctx->DrawImage(cmdList.Get());

    if (g_uiRenderer) {
        g_uiRenderer->SetBackgroundCommandList(cmdList.Get());
    }

    g_compEngine->EndPendingUpdate();
    g_compEngine->SwapLayers();

    VisualState vs{};
    vs.PhysicalSize = D2D1::SizeF((float)winW, (float)winH);
    vs.VisualSize = vs.PhysicalSize;
    vs.TotalRotation = 0.0f;
    vs.IsRotated90 = false;
    vs.FlipX = 1.0f;
    vs.FlipY = 1.0f;
    g_compEngine->UpdateTransformMatrix(vs, (float)winW, (float)winH, 1.0f, 0.0f, 0.0f);
    // Defer DComp commit to OnPaint to present composite image and compare UI atomically
    return true;
}


void CompareController::EnterMode(HWND hwnd) {
    m_hwnd = hwnd;
    if (IsActive() || !GetPaneContext(PaneSlot::Primary).resource) return;
    if (g_slideshowState.IsActive) {
        g_slideshowState.Reset();
        KillTimer(hwnd, IDT_SLIDESHOW);
        g_toolbar.SetSlideshowMode(false, false);
    }
    DeactivateWebContentForCompare(hwnd);
    SuspendFilmstripForMode(hwnd, QuickView::FilmstripSuspendReason::Compare);
    if (!GetPaneContext(PaneSlot::Primary).resource.IsAnimated()) {
        g_animPlaying = true;
    }
    if (g_imageEngine) {
        g_imageEngine->SetCompareMode(true);
    }
    m_context.Compare.mode = ViewMode::CompareSideBySide;
    m_context.Compare.splitRatio = ClampCompareRatio(m_context.Compare.splitRatio);


    if (g_toolbar.IsBookOrComicMode() && GetPaneContext(PaneSlot::Primary).navigator.Count() > 0) {
        int currentIndex = GetPaneContext(PaneSlot::Primary).navigator.Index();

        // Standard (0,1), (2,3) pairing
        int leftIndex = currentIndex & ~1;
        int rightIndex = leftIndex + 1;

        std::wstring leftPath;
        if (leftIndex >= 0 && leftIndex < (int)GetPaneContext(PaneSlot::Primary).navigator.Count()) {
            leftPath = GetPaneContext(PaneSlot::Primary).navigator.GetFile(leftIndex);
        }

        std::wstring rightPath;
        if (rightIndex >= 0 && rightIndex < (int)GetPaneContext(PaneSlot::Primary).navigator.Count()) {
            rightPath = GetPaneContext(PaneSlot::Primary).navigator.GetFile(rightIndex);
        }

        if (GetPaneContext(PaneSlot::Primary).path == leftPath && GetPaneContext(PaneSlot::Primary).resource) {
            // Optimization: Current image is the left page, capture it immediately
            CaptureCurrentImageAsLeft();
            GetPaneContext(PaneSlot::Primary).navigator.SetIndex(rightIndex);
            if (!rightPath.empty()) {
                LoadImageAsync(hwnd, rightPath, false);
            }
        }
        else {
            // Standard path: Load left page asynchronously
            if (rightPath.empty()) {
                rightPath = leftPath;
                leftPath = L"";
                GetPaneContext(PaneSlot::Primary).navigator.SetIndex(leftIndex);
            }
            else {
                GetPaneContext(PaneSlot::Primary).navigator.SetIndex(rightIndex);
            }

            if (!leftPath.empty()) {
                struct LeftSlotLoadCtx {
                    HWND hwnd;
                    std::wstring rightPath;
                    CompareController* ctrl;
                };
                auto* ctx = new LeftSlotLoadCtx{ hwnd, std::move(rightPath), this };
                CompareSlotCallback cb;
                cb.userCtx = ctx;
                cb.pfn = [](void* u, bool success) {
                    auto* c = static_cast<LeftSlotLoadCtx*>(u);
                    if (IsWindow(c->hwnd)) {
                        if (success) {
                            c->ctrl->MarkDirty();
                        }
                        if (!c->rightPath.empty() && c->rightPath != GetPaneContext(PaneSlot::Primary).path) {
                            LoadImageAsync(c->hwnd, c->rightPath, false);
                        }
                    }
                };
                cb.cleanup = [](void* u) {
                    delete static_cast<LeftSlotLoadCtx*>(u);
                };
                LoadImageIntoLeftSlot(hwnd, leftPath, std::move(cb));
            }
            else {
                GetPaneContext(PaneSlot::Left).Reset();
                MarkDirty();
                if (!rightPath.empty() && rightPath != GetPaneContext(PaneSlot::Primary).path) {
                    LoadImageAsync(hwnd, rightPath, false);
                }
            }
        }
    } else {
        CaptureCurrentImageAsLeft();
        if (!GetPaneContext(PaneSlot::Left).valid) {
            m_context.Compare.mode = ViewMode::Single;
            return;
        }
    }

    // [v6.8] Special Route: If soft-proofing is enabled, automatically compare Before vs After.
    if (g_runtime.EnableSoftProofing) {
        GetPaneContext(PaneSlot::Left).EnableSoftProofing = false; // Left pane is the "Before Proofing" version
        g_runtime.LockWindowSize = false;         // [Fix] Allow window to adapt for side-by-side view
        
        g_osd.ShowCompare(hwnd, AppStrings::g.OSD_CompareBefore, AppStrings::g.OSD_CompareAfter, D2D1::ColorF(D2D1::ColorF::White), 2500);
    }

    m_context.Compare.syncZoom = true;
    m_context.Compare.syncPan = true;
    m_context.Compare.draggingDivider = false;
    m_context.Compare.activePane = ComparePane::Right;
    m_context.Compare.contextPane = ComparePane::Right;
    m_context.Compare.selectedPane = ComparePane::Right;
    m_context.Compare.dividerOpacity = 0.0f;
    m_context.Compare.showDividerHandle = false;
    MarkDirty();

    GetPaneContext(PaneSlot::Primary).view.CompareActive = true;
    
    // [v10.0] Trigger Metrics for Left Image (A) if HUD is active
    // [Fix] Must call AFTER CompareActive=true so IsActive() check passes
    if (g_runtime.ShowCompareInfo && IsTelemetryNeeded() && (GetPaneContext(PaneSlot::Left).metadata.HistL.empty() || !GetPaneContext(PaneSlot::Left).metadata.IsFullMetadataLoaded)) {
        UpdateCompareLeftHistogramAsync(hwnd, GetPaneContext(PaneSlot::Left).path);
    }

    GetPaneContext(PaneSlot::Primary).view.CompareSplitRatio = GetSplitRatio();
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverLeft = 0;
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverRight = 0;

    // [v10.0] Seamless Info Transition: Sync Normal Info state to Compare HUD
    if (g_runtime.ShowInfoPanel) {
        g_runtime.ShowInfoPanel = false;
        g_runtime.ShowCompareInfo = true;
        g_runtime.CompareHudMode = g_runtime.InfoPanelExpanded ? 1 : 0;
        AdjustWindowForOverlay(hwnd, true); // Restore image layout as Normal info closes
    }

    g_toolbar.SetCompareMode(true);
    g_toolbar.SetCompareSyncStates(m_context.Compare.syncZoom, m_context.Compare.syncPan);
    g_toolbar.SetCompareInfoState(g_runtime.ShowCompareInfo);
    RECT rcToolbar{};
    GetClientRect(hwnd, &rcToolbar);
    g_toolbar.UpdateLayout((float)rcToolbar.right, (float)rcToolbar.bottom);
    // [Compare RAW] Initial state: right pane is selected by default
    RefreshCompareRawUI(hwnd);

    // Auto-load next image into right pane if possible.
    // [v6.8] If we are in "Before vs After Soft Proofing" mode, do NOT load next image.
    bool loadingNextRight = false;
    if (!g_runtime.EnableSoftProofing && GetPaneContext(PaneSlot::Primary).navigator.Count() > 1) {
        m_context.Compare.pendingSnap = true;
        std::wstring nextPath = GetPaneContext(PaneSlot::Primary).navigator.PeekNext();
        if (!nextPath.empty() && nextPath != GetPaneContext(PaneSlot::Primary).path) {
            loadingNextRight = true;
            GetPaneContext(PaneSlot::Primary).view.Reset();
            LoadImageAsync(hwnd, nextPath, false, QuickView::BrowseDirection::FORWARD);
        }
    } else if (g_runtime.EnableSoftProofing) {
        // [Fix] Immediately adjust window size for side-by-side comparison
        SnapWindowToCompareImages(hwnd);
        m_context.Compare.pendingSnap = false;

        // Force refresh to re-render left pane without soft-proofing
        RefreshImageDisplay(hwnd);
    }

    if (GetPaneContext(PaneSlot::Left).valid && GetPaneContext(PaneSlot::Left).resource.isWebView && !GetPaneContext(PaneSlot::Left).resource.bitmap) {
        RasterizeComplexSvgForComparePane(hwnd, PaneSlot::Left);
    }
    if (!loadingNextRight && GetPaneContext(PaneSlot::Primary).resource.isWebView) {
        GetPaneContext(PaneSlot::Primary).resource.bitmap.Reset();
        GetPaneContext(PaneSlot::Primary).resource.svgDoc.Reset();
        GetPaneContext(PaneSlot::Primary).resource.webViewVisual.Reset();
        RasterizeComplexSvgForComparePane(hwnd, PaneSlot::Primary);
    }
    SyncAnimationPlaybackTimers(hwnd);
}

void CompareController::EnterSrCompareMode(HWND hwnd) {
    m_hwnd = hwnd;
    if (!GetPaneContext(PaneSlot::Primary).resource) return;

    if (g_slideshowState.IsActive) {
        g_slideshowState.Reset();
        KillTimer(hwnd, IDT_SLIDESHOW);
        g_toolbar.SetSlideshowMode(false, false);
    }
    DeactivateWebContentForCompare(hwnd);
    SuspendFilmstripForMode(hwnd, QuickView::FilmstripSuspendReason::Compare);
    if (g_imageEngine) {
        g_imageEngine->SetCompareMode(true);
    }

    // 1. Capture current un-upscaled 1.0x image as Left
    CaptureCurrentImageAsLeft();
    if (!GetPaneContext(PaneSlot::Left).valid) return;

    // 2. Set to Wipe Mode (split-screen curtain)
    m_context.Compare.mode = ViewMode::CompareWipe;
    m_context.Compare.splitRatio = 0.5f;
    m_context.Compare.syncZoom = true;
    m_context.Compare.syncPan = true;
    m_context.Compare.draggingDivider = false;
    m_context.Compare.activePane = ComparePane::Right;
    m_context.Compare.contextPane = ComparePane::Right;
    m_context.Compare.selectedPane = ComparePane::Right;
    m_context.Compare.dividerOpacity = 1.0f;
    m_context.Compare.showDividerHandle = true;
    MarkDirty();

    GetPaneContext(PaneSlot::Primary).view.CompareActive = true;
    GetPaneContext(PaneSlot::Primary).view.CompareSplitRatio = 0.5f;

    // Synchronize Left pane view to Primary pane view (zoom, pan)
    GetPaneContext(PaneSlot::Left).view.Zoom = GetPaneContext(PaneSlot::Primary).view.Zoom;
    GetPaneContext(PaneSlot::Left).view.PanX = GetPaneContext(PaneSlot::Primary).view.PanX;
    GetPaneContext(PaneSlot::Left).view.PanY = GetPaneContext(PaneSlot::Primary).view.PanY;

    g_toolbar.SetCompareMode(true);
    g_toolbar.SetCompareSyncStates(m_context.Compare.syncZoom, m_context.Compare.syncPan);
    g_toolbar.SetCompareInfoState(g_runtime.ShowCompareInfo);
    RECT rcToolbar{};
    GetClientRect(hwnd, &rcToolbar);
    g_toolbar.UpdateLayout((float)rcToolbar.right, (float)rcToolbar.bottom);
    RefreshCompareRawUI(hwnd);

    // Show OSD banner
    g_osd.ShowCompare(hwnd, AppStrings::g.OSD_CompareBefore, AppStrings::g.OSD_CompareAfter, D2D1::ColorF(D2D1::ColorF::White), 2500);
    if (GetPaneContext(PaneSlot::Left).valid && GetPaneContext(PaneSlot::Left).resource.isWebView && !GetPaneContext(PaneSlot::Left).resource.bitmap) {
        RasterizeComplexSvgForComparePane(hwnd, PaneSlot::Left);
    }
    SyncAnimationPlaybackTimers(hwnd);
}

void CompareController::ExitMode(HWND hwnd) {
    if (!IsActive()) return;

    m_context.Compare.mode = ViewMode::Single;
    m_context.Compare.draggingDivider = false;
    m_context.Compare.contextPane = ComparePane::Right;
    m_context.Compare.activePane = ComparePane::Right;
    m_context.Compare.selectedPane = ComparePane::Right;
    m_context.Compare.dirty = false;

    if (g_imageEngine) {
        g_imageEngine->SetCompareMode(false);
    }
    KillTimer(hwnd, IDT_ANIMATION_LEFT);
    GetPaneContext(PaneSlot::Left).Reset();
    g_isLeftPaneDecoding = false;
    g_leftPaneReadyCallback.Reset();

    GetPaneContext(PaneSlot::Primary).view.CompareActive = false;
    GetPaneContext(PaneSlot::Primary).view.CompareSplitRatio = 0.5f;
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverLeft = 0;
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverRight = 0;
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverState = 0;

    // [v10.0] Seamless Info Transition: Restore Compare HUD state to Normal Info
    if (g_runtime.ShowCompareInfo) {
        g_runtime.ShowCompareInfo = false;
        g_runtime.ShowInfoPanel = true;
        g_runtime.InfoPanelExpanded = (g_runtime.CompareHudMode > 0);
        AdjustWindowForOverlay(hwnd, false); // Space out for Normal info as it opens
    }

    g_toolbar.SetCompareMode(false);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    g_toolbar.UpdateLayout((float)rc.right, (float)rc.bottom);

    auto& primaryPane = GetPaneContext(PaneSlot::Primary);
    if (primaryPane.resource) {
        std::wstring fmtUpper = primaryPane.metadata.Format;
        std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::toupper);
        const uint32_t maxStandardAxis = g_imageEngine
            ? g_imageEngine->GetMaxStandardSurfaceSize()
            : QuickView::kDefaultStandardAxisLimit;
        const bool isTitanPrimary =
            primaryPane.metadata.Width > 0 && primaryPane.metadata.Height > 0 &&
            (QuickView::IsTitanSupportedFormat(fmtUpper) ||
             (!primaryPane.metadata.DecoderPluginId.empty() && !primaryPane.metadata.SupportsVectorRoi)) &&
            QuickView::ShouldTriggerTitanByDimensions(
                primaryPane.metadata.Width, primaryPane.metadata.Height, maxStandardAxis);
        if ((isTitanPrimary && !primaryPane.path.empty() &&
             (!g_imageEngine || !g_imageEngine->IsTitanModeEnabled() || g_imageEngine->GetCurrentNavPath() != primaryPane.path)) ||
            (primaryPane.resource.isWebView && !primaryPane.path.empty())) {
            ReloadCurrentImage(hwnd);
        } else {
            g_forceTitanTileReseed.store(true, std::memory_order_release);
            RenderImageToDComp(hwnd, primaryPane.resource, false);
            AdjustWindowToImage(hwnd);
            RECT updatedRc{};
            GetClientRect(hwnd, &updatedRc);
            SyncDCompState(hwnd, (float)updatedRc.right, (float)updatedRc.bottom);
            g_compEngine->Commit();
        }
    }
    SyncAnimationPlaybackTimers(hwnd);
    ResumeFilmstripFromMode(hwnd, QuickView::FilmstripSuspendReason::Compare);
}


void CompareController::ReloadPaneForDisplayChange([[maybe_unused]] HWND hwnd, ComparePane pane) {
    if (pane == ComparePane::Left) {
        if (!IsActive() || !GetPaneContext(PaneSlot::Left).valid || GetPaneContext(PaneSlot::Left).path.empty() ||
            !GetPaneContext(PaneSlot::Left).metadata.hdrMetadata.hasGainMap) {
            return;
        }

        LoadImageIntoLeftSlot(hwnd, GetPaneContext(PaneSlot::Left).path, CompareSlotCallback(
            [](void* u, bool success) {
                if (success) {
                    auto* self = static_cast<CompareController*>(u);
                    self->MarkDirty();
                    RequestRepaint(QuickView::PaintLayer::Image | QuickView::PaintLayer::Dynamic);
                }
            },
            this
        ));
        return;
    }

    if (!GetPaneContext(PaneSlot::Primary).path.empty() && GetPaneContext(PaneSlot::Primary).metadata.hdrMetadata.hasGainMap) {
        ReloadCurrentImage(hwnd);
    }
}


void CompareController::ApplyZoomStep([[maybe_unused]] HWND hwnd, float delta, bool fineInterval) {
    if (!IsActive()) return;
    const ComparePane pane = m_context.Compare.selectedPane;
    float multiplier = ComputeZoomMultiplier(delta, fineInterval);
    ApplyCompareZoomWithMultiplier(hwnd, pane, multiplier, nullptr, m_context.Compare.syncZoom);
}



void CompareController::RefreshRawUI(HWND hwnd) {
    if (!IsActive()) return;
    UpdateRawButton();
    RECT rc{};
    GetClientRect(hwnd, &rc);
    g_toolbar.UpdateLayout((float)rc.right, (float)rc.bottom);
}

bool CompareController::GetPaneRawState(ComparePane pane, bool& isRaw, bool& isFullDecode) const {
    if (!IsActive()) {
        isRaw = false;
        isFullDecode = false;
        return false;
    }

    if (pane == ComparePane::Left) {
        isRaw = !GetPaneContext(PaneSlot::Left).path.empty() && QuickView::IsRawPath(GetPaneContext(PaneSlot::Left).path);
        isFullDecode = isRaw && GetPaneContext(PaneSlot::Left).metadata.IsRawFullDecode;
        return GetPaneContext(PaneSlot::Left).valid;
    }

    isRaw = !GetPaneContext(PaneSlot::Primary).path.empty() && QuickView::IsRawPath(GetPaneContext(PaneSlot::Primary).path);
    isFullDecode = isRaw && GetPaneContext(PaneSlot::Primary).metadata.IsRawFullDecode;
    return static_cast<bool>(GetPaneContext(PaneSlot::Primary).resource);
}

void CompareController::CenterDialogOnPaneIfNeeded(HWND hwnd, ComparePane pane) {
    if (!IsActive()) return;
    const D2D1_RECT_F vp = GetViewport(hwnd, pane);
    m_context.Dialog.UseCustomCenter = true;
    m_context.Dialog.CustomCenter = D2D1::Point2F((vp.left + vp.right) * 0.5f, (vp.top + vp.bottom) * 0.5f);
}

bool CompareController::HitTestEdgeNav(HWND hwnd, POINT ptClient) const {
    if (!IsActive() || g_config.ClickNavZone != 0 || g_config.NavIndicator == 2) return false;
    RECT rcv{};
    GetClientRect(hwnd, &rcv);
    const float w = (float)(rcv.right - rcv.left);
    const float h = (float)(rcv.bottom - rcv.top);
    const float splitX = GetSplitRatio() * w;

    const D2D1_RECT_F leftRect = D2D1::RectF(0.0f, 0.0f, splitX, h);
    const D2D1_RECT_F rightRect = D2D1::RectF(splitX, 0.0f, w, h);
    
    const ComparePane pane = HitTest(hwnd, ptClient);
    const D2D1_RECT_F paneRect = (pane == ComparePane::Left) ? leftRect : rightRect;
    
    extern int HitTestNavButtonInPane(POINT pt, const D2D1_RECT_F& rect);
    return HitTestNavButtonInPane(ptClient, paneRect) != 0;
}

void CompareController::UpdateEdgeHoverStates(HWND hwnd, POINT ptClient) {
    if (!IsActive()) return;
    
    if (g_config.ClickNavZone != 0 || m_context.Compare.draggingDivider || GetPaneContext(PaneSlot::Primary).view.IsDragging) {
        if (GetPaneContext(PaneSlot::Primary).view.EdgeHoverLeft != 0 || GetPaneContext(PaneSlot::Primary).view.EdgeHoverRight != 0) {
            GetPaneContext(PaneSlot::Primary).view.EdgeHoverLeft = 0;
            GetPaneContext(PaneSlot::Primary).view.EdgeHoverRight = 0;
            RequestRepaint(QuickView::PaintLayer::Static);
        }
        return;
    }

    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float w = (float)(rc.right - rc.left);
    const float h = (float)(rc.bottom - rc.top);

    const int oldLeft = GetPaneContext(PaneSlot::Primary).view.EdgeHoverLeft;
    const int oldRight = GetPaneContext(PaneSlot::Primary).view.EdgeHoverRight;
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverState = 0;
    GetPaneContext(PaneSlot::Primary).view.CompareActive = true;

    const float splitX = GetSplitRatio() * w;
    GetPaneContext(PaneSlot::Primary).view.CompareSplitRatio = (w > 1.0f) ? (splitX / w) : 0.5f;

    const D2D1_RECT_F leftRect = D2D1::RectF(0.0f, 0.0f, splitX, h);
    const D2D1_RECT_F rightRect = D2D1::RectF(splitX, 0.0f, w, h);

    extern int ComputeEdgeHoverForPane(POINT pt, const D2D1_RECT_F& rect);
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverLeft = ComputeEdgeHoverForPane(ptClient, leftRect);
    GetPaneContext(PaneSlot::Primary).view.EdgeHoverRight = ComputeEdgeHoverForPane(ptClient, rightRect);

    if (GetPaneContext(PaneSlot::Primary).view.EdgeHoverLeft != oldLeft || GetPaneContext(PaneSlot::Primary).view.EdgeHoverRight != oldRight) {
        RequestRepaint(QuickView::PaintLayer::Static);
    }
}

bool CompareController::HitTestEdgeZone(HWND hwnd, POINT ptClient) const {
    if (!IsActive() || g_config.ClickNavZone != 0) return false;
    RECT rcCheck{};
    GetClientRect(hwnd, &rcCheck);
    const float w = (float)(rcCheck.right - rcCheck.left);
    const float h = (float)(rcCheck.bottom - rcCheck.top);
    const float splitX = GetSplitRatio() * w;

    const D2D1_RECT_F leftRect = D2D1::RectF(0.0f, 0.0f, splitX, h);
    const D2D1_RECT_F rightRect = D2D1::RectF(splitX, 0.0f, w, h);
    
    const ComparePane pane = HitTest(hwnd, ptClient);
    const D2D1_RECT_F paneRect = (pane == ComparePane::Left) ? leftRect : rightRect;

    extern int HitTestNavButtonInPane(POINT pt, const D2D1_RECT_F& rect);
    extern int ComputeEdgeHoverForPane(POINT pt, const D2D1_RECT_F& rect);
    if (g_config.NavIndicator == 0) {
        return HitTestNavButtonInPane(ptClient, paneRect) != 0;
    } else {
        return ComputeEdgeHoverForPane(ptClient, paneRect) != 0;
    }
}

int CompareController::HandleEdgeNavClick(HWND hwnd, POINT ptClient) {
    if (!IsActive()) return 0;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float w = (float)(rc.right - rc.left);
    const float h = (float)(rc.bottom - rc.top);
    const float splitX = GetSplitRatio() * w;

    const D2D1_RECT_F leftRect = D2D1::RectF(0.0f, 0.0f, splitX, h);
    const D2D1_RECT_F rightRect = D2D1::RectF(splitX, 0.0f, w, h);
    
    const ComparePane pane = HitTest(hwnd, ptClient);
    const D2D1_RECT_F paneRect = (pane == ComparePane::Left) ? leftRect : rightRect;

    extern int HitTestNavButtonInPane(POINT pt, const D2D1_RECT_F& rect);
    extern int ComputeEdgeHoverForPane(POINT pt, const D2D1_RECT_F& rect);
    int direction = (g_config.NavIndicator == 0)
        ? HitTestNavButtonInPane(ptClient, paneRect)
        : ComputeEdgeHoverForPane(ptClient, paneRect);

    if (direction != 0) {
        ReleaseCapture();
        m_context.Compare.selectedPane = pane;
        m_context.Compare.contextPane = pane;
        MarkDirty();
        RequestRepaint(QuickView::PaintLayer::Image | QuickView::PaintLayer::Static);
        return direction;
    }
    return 0;
}

int CompareController::ResolveSplitClickNav(HWND hwnd, POINT ptClient, ComparePane& outPane) const {
    if (!IsActive()) return 0;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float w = static_cast<float>(rc.right - rc.left);
    const float h = static_cast<float>(rc.bottom - rc.top);
    if (w <= 50.0f || h <= 100.0f) return 0;

    const float splitX = GetSplitRatio() * w;
    const ComparePane pane = HitTest(hwnd, ptClient);
    const float paneLeft = (pane == ComparePane::Left) ? 0.0f : splitX;
    const float paneRight = (pane == ComparePane::Left) ? splitX : w;
    if ((paneRight - paneLeft) <= 50.0f) return 0;

    outPane = pane;
    const float midX = paneLeft + (paneRight - paneLeft) * 0.5f;
    return (static_cast<float>(ptClient.x) < midX) ? -1 : 1;
}

int HitTestNavButtonInPane(POINT pt, const D2D1_RECT_F& paneRect) {
    if (g_config.NavIndicator != 0) return 0;
    const float w = paneRect.right - paneRect.left;
    const float h = paneRect.bottom - paneRect.top;
    if (w <= 50.0f || h <= 100.0f) return 0;
    if (pt.x < paneRect.left || pt.x > paneRect.right || pt.y < paneRect.top || pt.y > paneRect.bottom) return 0;

    const float centerY = paneRect.top + h * 0.5f;
    // The hot area is larger than the visual button (16.0f) to make it easier to click.
    const float radius = 24.0f * g_uiScale;
    const float radiusSq = radius * radius;
    const float margin = 32.0f * g_uiScale;

    auto hitCircle = [&](float cx) -> bool {
        const float dx = (float)pt.x - cx;
        const float dy = (float)pt.y - centerY;
        return (dx * dx + dy * dy) <= radiusSq;
    };

    const float leftX = paneRect.left + margin;
    if (hitCircle(leftX)) return -1;
    const float rightX = paneRect.right - margin;
    if (hitCircle(rightX)) return 1;
    return 0;
}

int ComputeEdgeHoverForPane(POINT pt, const D2D1_RECT_F& paneRect) {
    const float w = paneRect.right - paneRect.left;
    const float h = paneRect.bottom - paneRect.top;
    if (w <= 50.0f || h <= 100.0f) return 0;
    if (pt.x < paneRect.left || pt.x > paneRect.right || pt.y < paneRect.top || pt.y > paneRect.bottom) return 0;

    const float edgeMargin = 64.0f * g_uiScale;
    const bool inHRange = (pt.x < paneRect.left + edgeMargin) ||
                          (pt.x > paneRect.right - edgeMargin);
    bool inVRange = false;
    if (g_config.NavIndicator == 0) {
        inVRange = (pt.y > paneRect.top + h * 0.20f) && (pt.y < paneRect.bottom - h * 0.20f);
    } else {
        inVRange = (pt.y > paneRect.top + h * 0.30f) && (pt.y < paneRect.bottom - h * 0.30f);
    }

    if (inHRange && inVRange) {
        return (pt.x < paneRect.left + edgeMargin) ? -1 : 1;
    }
    return 0;
}


