/*
 * QuickView - WebContentHost (WebView2 × DirectComposition surface)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * Permanently locked to RasterizationScale = 1.0 (ShouldDetectMonitorScaleChanges = FALSE).
 * Unified root-viewBox ROI engine with atomic zero-jump transitions:
 *   - Full-Document mode: crisp 2K..4K Bounds (up to 4096px / 16MP) for instant
 *     window-resize sharpness and full-frame CapturePreview minimap/proxy capture.
 *   - Viewport ROI mode: SwapChain Bounds stay locked to a constant ~1.30x viewport tile
 *     (up to 4992px / 15MP, 100% 1:1 native pixels on 4K) while the root <svg> viewBox
 *     is directly reprojected in place (zero DOM reparenting, zero layout box bloat),
 *     enabling unbounded lossless vector zoom for all complex SVGs.
 *   - Every viewBox/Bounds transition uses an atomic DComp proxy cover synchronized with
 *     double-rAF ViewReady so cross-process Viz commits never cause 1-frame zoom/pan jumps.
 */

#pragma once

#include <dcomp.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <string>
#include <string_view>

#include "WebContentKinds.h"
#include "../third_party/webview2/WebView2.h"

namespace QuickView {

class WebContentHost {
public:
    static constexpr DWORD kColdTtlMs = 30'000;
    static constexpr DWORD kWarmTtlMs = 180'000;
    static constexpr UINT_PTR kRetentionTimerId = 1004;
    static constexpr UINT_PTR kViewportSettleTimerId = 1006;
    static constexpr UINT_PTR kRevealFallbackTimerId = 1007;
    // Wait 280ms after all zoom/pan input completely stops before triggering a single crisp ROI rebase.
    static constexpr DWORD kViewportSettleMs = 280;
    static constexpr DWORD kRevealFallbackMs = 1200;
    static constexpr DWORD kViewSyncFallbackMs = 4000;

    // Posted when document or viewport sync is ready to paint.
    // main.cpp must Commit DComp on this message.
    static constexpr UINT kCommitMessage = WM_APP + 55;
    // CapturePreview PNG stream ready for minimap/gallery thumb.
    static constexpr UINT kPreviewReadyMessage = WM_APP + 56;
    // Async initialization or queued navigation failed; main should fall back to static D2D.
    static constexpr UINT kInitFailedMessage = WM_APP + 57;
    // Show/Hide Proxy Layer synchronously (wParam: 1 = Show, 0 = Hide).
    static constexpr UINT kProxyStateMessage = WM_APP + 58;
    static constexpr float kOverscanFactor = kWebViewOverscanFactor;

    // Hysteresis thresholds for Full-Document Bounds upgrades/downgrades.
    static constexpr float kBoundsGrowRatio = 1.18f;
    static constexpr float kBoundsShrinkRatio = 1.95f;
    static constexpr UINT kBoundsGrowMinDeltaPx = 32u;
    static constexpr UINT kBoundsShrinkMinDeltaPx = 128u;

    WebContentHost() = default;
    ~WebContentHost();

    WebContentHost(const WebContentHost&) = delete;
    WebContentHost& operator=(const WebContentHost&) = delete;

    // Indicate whether a pixel-aligned high-res D2D/bitmap proxy covers m_imageA.
    void SetHasVisualProxy(bool hasProxy) noexcept { hasVisualProxy_ = hasProxy; }

    // Synchronize the active DComp image layer dimensions (pLayer->width / height) so
    // containerVisual_ cancels compScale exactly even for fractional or huge SVG sizes.
    void SetContainerLayerSize(UINT layerW, UINT layerH) noexcept;

    // Non-blocking async initialization (prewarms Environment + CompositionController
    // while creating the DComp visual tree synchronously so GetVisual() is valid immediately).
    HRESULT BeginInitAsync(HWND hwnd, IDCompositionDesktopDevice* dcompDevice);

    // Navigate immediately if ready, or enqueue payload and trigger BeginInitAsync.
    HRESULT PresentOrQueue(HWND hwnd, IDCompositionDesktopDevice* dcompDevice,
                           WebContentPayload payload, float initialDisplayZoom,
                           UINT maxTextureDim);

    static Microsoft::WRL::ComPtr<ICoreWebView2EnvironmentOptions> CreateLeanEnvironmentOptions();

    // Navigate with safe R=1.0 initial Bounds; opacity stays 0 until NavigationCompleted
    // AND ApplyOpenLayout (avoids residual previous SVG on shared host).
    HRESULT Present(const WebContentPayload& payload, float initialDisplayZoom,
                    UINT maxTextureDim);

    // Post-layout: finalize initial Full-Doc Bounds for the laid-out window and arm reveal.
    HRESULT ApplyOpenLayout(float displayZoom, UINT maxTextureDim);

    // Central hook called from SyncDCompState on every zoom/pan/resize/rotate/flip update:
    // coalesces active wheel bursts / smooth animations via a 280ms settle timer, prefetches
    // only when panning nears the overscan border, and commits discrete jumps cleanly.
    HRESULT OnViewportChanged(float displayZoom, float displayPanX, float displayPanY,
                              float galleryH, float viewportW, float effViewportH,
                              float totalRotationDeg, float flipX, float flipY,
                              bool deferForContinuousZoom, bool isDragging,
                              UINT maxTextureDim);

    // Immediate viewport sync (called for discrete updates or when settle timer fires).
    HRESULT SyncViewToViewport(float displayZoom, float displayPanX, float displayPanY,
                               float galleryH, float viewportW, float effViewportH,
                               float totalRotationDeg, float flipX, float flipY,
                               bool isInteracting, bool isDragging, UINT maxTextureDim);

    bool IsReprojectionActive() const noexcept { return committed_.isRoi; }
    UINT GetContentWidth() const noexcept { return static_cast<UINT>((std::max)(1L, std::lround(contentW_))); }
    UINT GetContentHeight() const noexcept { return static_cast<UINT>((std::max)(1L, std::lround(contentH_))); }

    void SetSurfaceOpacity(float opacity);
    IDCompositionVisual2* GetVisual() const;

    bool IsReady() const;
    bool IsFailed() const;
    bool IsInitializing() const noexcept { return initializing_; }
    bool IsSurfaceActive() const noexcept { return surfaceActive_; }
    bool IsSurfaceRevealed() const noexcept {
        return contentReady_ && !pendingReveal_ && !transitionMasked_ && surfaceOpacity_ > 0.0f;
    }
    bool ShouldIgnoreRetentionTimer() const noexcept {
        return surfaceActive_ || initializing_;
    }

    void NotifySurfaceActive();
    void NotifySurfaceInactive(HWND hwnd, size_t webFriendlyFileCount);
    void OnRetentionTimer();
    void OnViewportSettleTimer();
    void OnRevealFallbackTimer();

    HRESULT PrepareForRemount();

    // After reveal: CapturePreview → PNG stream; main posts kPreviewReadyMessage.
    void RequestMinimapCapture();
    // Takes ownership of the last successful capture stream (PNG).
    Microsoft::WRL::ComPtr<IStream> TakeMinimapPreviewStream();
    uint32_t GetMinimapPreviewSerial() const noexcept { return minimapPreviewSerial_; }

    // Captures the live rendered viewport tile (including active ROI zoom) to PNG for E2E verification.
    HRESULT CaptureLiveTilePng(IStream* targetStream,
                               void (*onCompleted)(HRESULT hr, void* userData),
                               void* userData);

    void Shutdown();
    void ReleaseRuntime();

private:
    struct WebViewRasterState {
        bool isRoi = false;
        UINT boundsW = 1;
        UINT boundsH = 1;
        double renderScale = 1.0;
        float cxOffset = 0.0f;
        float cyOffset = 0.0f;
        double vbX = 0.0;
        double vbY = 0.0;
        double vbW = 1.0;
        double vbH = 1.0;
        float tileScreenW = 0.0f;
        float tileScreenH = 0.0f;
        float capScale = 1.0f;
        float zoom = 1.0f;
        float panX = 0.0f;
        float panY = 0.0f;
        float galleryH = 0.0f;
        float viewportW = 0.0f;
        float effViewportH = 0.0f;
        float rotDeg = 0.0f;
        float flipX = 1.0f;
        float flipY = 1.0f;
    };

    struct ViewportSnapshot {
        bool valid = false;
        float displayZoom = 1.0f;
        float displayPanX = 0.0f;
        float displayPanY = 0.0f;
        float galleryH = 0.0f;
        float viewportW = 0.0f;
        float effViewportH = 0.0f;
        float totalRotationDeg = 0.0f;
        float flipX = 1.0f;
        float flipY = 1.0f;
        bool isDragging = false;
        UINT maxTextureDim = 8192;
    };

    HRESULT CreateVisualTree(IDCompositionDesktopDevice* dcompDevice);
    HRESULT StartCreateControllerAsync(uint32_t expectedEpoch);
    void NotifyInitFailedIfPending();
    HRESULT ApplyLayoutForBounds(UINT targetW, UINT targetH);
    void ApplyDensityCompensation();
    void ScheduleViewportSettleTimer(DWORD delayMs = kViewportSettleMs);
    void KillViewportSettleTimer();
    void ScheduleRevealFallbackTimer(DWORD delayMs = kRevealFallbackMs);
    void KillRevealFallbackTimer();
    void AdvancePaintHandshake();
    void OnViewReadyCallback(uint32_t msgSerial);
    void RequestVizSyncFence(uint32_t expectedViewSerial);
    void FinalizeViewReadyReveal();
    void RequestCaptureInternal(bool publishMinimap);
    void FlushPendingViewSync();
    bool IsPanApproachingRoiEdge(float displayZoom, float displayPanX, float displayPanY,
                                 float galleryH, float viewportW, float effViewportH,
                                 float totalRotationDeg, float edgeRatio) const noexcept;
    HRESULT DispatchRasterTransition(const WebViewRasterState& target);
    void TryRevealSurface();
    void HideSurface();
    void ResetControllerState();
    void ResetStateInternal(bool releaseEnvironment);
    void KillRetentionTimer();
    void ResetViewportSyncState();
    static std::string BuildComplexSvgHtmlUtf8(std::string_view utf8Svg,
                                               float contentW, float contentH);
    static std::wstring GetUserDataFolder();
    static std::wstring BuildBlankHtml();

    static constexpr const wchar_t* kVirtualSvgOrigin = L"https://quickview.invalid/*";
    static constexpr const wchar_t* kVirtualSvgUrlPrefix = L"https://quickview.invalid/svg";
    // Below this UTF-8 size, UTF-16 conversion stays well under WebView2's 2 MB NavigateToString limit.
    static constexpr size_t kMaxNavigateToStringUtf8Bytes = 750u * 1024u;

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> environment_;
    Microsoft::WRL::ComPtr<ICoreWebView2CompositionController> compositionController_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller3> controller3_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> containerVisual_;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> webviewVisual_;
    Microsoft::WRL::ComPtr<IDCompositionScaleTransform> scaleTransform_;

    IDCompositionDesktopDevice* dcompDevice_ = nullptr;
    HWND hwnd_ = nullptr;

    std::atomic<bool> ready_{false};
    std::atomic<bool> failed_{false};
    bool initializing_ = false;
    uint32_t initEpoch_ = 0;
    std::shared_ptr<std::atomic<bool>> aliveToken_ = std::make_shared<std::atomic<bool>>(true);
    bool surfaceActive_ = false;
    float surfaceOpacity_ = 1.0f;

    // Queued presentation while async environment/controller initialization is in flight.
    bool hasPendingPresentation_ = false;
    WebContentPayload pendingPayload_{};
    float pendingInitialDisplayZoom_ = 1.0f;
    UINT pendingMaxTexDim_ = 8192;
    bool hasPendingOpenLayout_ = false;
    float pendingDisplayZoom_ = 1.0f;
    UINT pendingOpenTexDim_ = 8192;

    // Document & viewport handshake state
    bool contentReady_ = false;
    bool domReady_ = false;
    bool paintedReady_ = false;
    bool previewVerified_ = false;
    bool hasVisualProxy_ = false;
    bool pendingReveal_ = false;
    bool transitionMasked_ = false;
    bool viewHandshakePending_ = false;
    bool viewPresented_ = false;
    uint32_t navSerial_ = 0;
    uint32_t pendingNavSerial_ = 0;
    uint32_t viewSerial_ = 0;
    EventRegistrationToken navCompletedToken_{};
    bool hasNavCompletedToken_ = false;
    EventRegistrationToken navStartingToken_{};
    bool hasNavStartingToken_ = false;
    EventRegistrationToken newWindowToken_{};
    bool hasNewWindowToken_ = false;
    EventRegistrationToken webMessageToken_{};
    bool hasWebMessageToken_ = false;
    EventRegistrationToken webResToken_{};
    bool hasWebResToken_ = false;
    std::string pendingHtmlUtf8_;
    std::wstring pendingNavUrl_;

    // Minimap thumb via CapturePreview (one-shot per Present in Full-Doc mode).
    bool minimapCapturePending_ = false;
    bool hasPublishedMinimap_ = false;
    uint32_t minimapPreviewSerial_ = 0;
    Microsoft::WRL::ComPtr<IStream> minimapPreviewStream_;

    float contentW_ = 0.0f;
    float contentH_ = 0.0f;
    UINT containerLayerW_ = 0;
    UINT containerLayerH_ = 0;
    UINT maxTextureDim_ = 8192;

    WebViewRasterState committed_{};
    WebViewRasterState inFlight_{};
    ViewportSnapshot latestViewport_{};
    bool viewportDirtyWhileLoading_ = false;
    bool pendingViewSync_ = false;
    ViewportSnapshot deferredViewSync_{};
};

} // namespace QuickView
