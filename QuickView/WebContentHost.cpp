/*
 * QuickView - WebContentHost implementation
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * Viewport-150% tile: viewBox owns the committed view; DComp owns the delta.
 * See WebContentHost.h.
 */

#include "pch.h"
#include "WebContentHost.h"

#include <wrl/event.h>
#include <wrl/implements.h>
#include <algorithm>
#include <cmath>
#include <string>
#include "StringUtils.h"
#include "SystemInfo.h"

using namespace Microsoft::WRL;

namespace QuickView {

namespace {

void SetVisualOpacitySafe(IDCompositionVisual2* visual, float opacity) {
    if (!visual) return;
    ComPtr<IDCompositionVisual3> v3;
    if (SUCCEEDED(visual->QueryInterface(IID_PPV_ARGS(&v3))) && v3) {
        v3->SetOpacity(opacity);
    }
}

LPWSTR AllocCoTaskWideString(const wchar_t* s) noexcept {
    if (!s) return nullptr;
    const size_t len = wcslen(s);
    const size_t bytes = (len + 1) * sizeof(wchar_t);
    auto* buf = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
    if (buf) memcpy(buf, s, bytes);
    return buf;
}

class LeanEnvironmentOptions final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          ICoreWebView2EnvironmentOptions,
                          ICoreWebView2EnvironmentOptions5,
                          ICoreWebView2EnvironmentOptions6> {
public:
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* value) override {
        if (!value) return E_POINTER;
        *value = AllocCoTaskWideString(args_.c_str());
        return *value ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR value) override {
        args_ = value ? value : L"";
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* value) override {
        if (!value) return E_POINTER;
        *value = lang_.empty() ? nullptr : AllocCoTaskWideString(lang_.c_str());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR value) override {
        lang_ = value ? value : L"";
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* value) override {
        if (!value) return E_POINTER;
        *value = AllocCoTaskWideString(targetVersion_.c_str());
        return *value ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR value) override {
        targetVersion_ = value ? value : L"";
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* allow) override {
        if (!allow) return E_POINTER;
        *allow = allowSso_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL allow) override {
        allowSso_ = allow;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_EnableTrackingPrevention(BOOL* value) override {
        if (!value) return E_POINTER;
        *value = enableTrackingPrevention_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_EnableTrackingPrevention(BOOL value) override {
        enableTrackingPrevention_ = value;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_AreBrowserExtensionsEnabled(BOOL* value) override {
        if (!value) return E_POINTER;
        *value = extensionsEnabled_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_AreBrowserExtensionsEnabled(BOOL value) override {
        extensionsEnabled_ = value;
        return S_OK;
    }

private:
    std::wstring args_{
        L"--no-first-run "
        L"--disable-background-networking "
        L"--disable-component-update "
        L"--disable-domain-reliability "
        L"--disable-sync "
        L"--disable-default-apps "
        L"--disable-features=msWebOOUI,msPdfOOUI,Translate,OptimizationHints,MediaRouter"};
    std::wstring lang_;
    std::wstring targetVersion_{L"131.0.2903.40"};
    BOOL allowSso_ = FALSE;
    BOOL enableTrackingPrevention_ = FALSE;
    BOOL extensionsEnabled_ = FALSE;
};

} // namespace

std::wstring WebContentHost::GetUserDataFolder() {
    wchar_t base[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        if (!GetTempPathW(MAX_PATH, base)) {
            return L"QuickView_WV2";
        }
        return std::wstring(base) + L"QuickView_WV2";
    }
    return std::wstring(base) + L"\\QuickView\\WebView2";
}

std::wstring WebContentHost::BuildBlankHtml() {
    // Transparent empty page — clears residual SVG when leaving the surface.
    return L"<!DOCTYPE html><html><head><meta charset=\"utf-8\"></head>"
           L"<body style=\"margin:0;padding:0;background:transparent\"></body></html>";
}

std::string WebContentHost::BuildComplexSvgHtmlUtf8(std::string_view utf8Svg) {
    // Single root <svg> (no nesting). CSS forces it to Bounds (1.5× window).
    // Never assign contentW×contentH as element size — Chromium would raster
    // a full-document layer and freeze on large SVGs.
    static constexpr std::string_view kHead =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<style>"
        "html,body{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:transparent;}"
        "svg{width:100% !important;height:100% !important;display:block;}"
        "</style></head><body>";
    static constexpr std::string_view kTail =
        "<script>(function(){var w=window,r=w.requestAnimationFrame;"
        "function n(){if(w.chrome&&w.chrome.webview)w.chrome.webview.postMessage('SvgPainted');}"
        "if(r){r(function(){r(n);});}else{n();}})();</script></body></html>";

    std::string html;
    html.reserve(kHead.size() + utf8Svg.size() + kTail.size());
    html.append(kHead);
    html.append(utf8Svg);
    html.append(kTail);
    return html;
}

WebContentHost::~WebContentHost() {
    Shutdown();
}

float WebContentHost::ComputeMaxRasterScale(float contentW, float contentH, UINT maxTextureDim) {
    if (contentW < 1.0f) contentW = 1.0f;
    if (contentH < 1.0f) contentH = 1.0f;
    if (maxTextureDim < 256) maxTextureDim = 256;
    const float maxByW = static_cast<float>(maxTextureDim) / contentW;
    const float maxByH = static_cast<float>(maxTextureDim) / contentH;
    return (std::max)(0.25f, (std::min)(maxByW, maxByH) * 0.98f);
}

float WebContentHost::ComputeViewportRasterCap(float contentW, float contentH,
                                               float viewportW, float viewportH) {
    if (contentW < 1.0f) contentW = 1.0f;
    if (contentH < 1.0f) contentH = 1.0f;
    if (viewportW < 1.0f) viewportW = 1.0f;
    if (viewportH < 1.0f) viewportH = 1.0f;
    return kOverscanFactor * (std::min)(viewportW / contentW, viewportH / contentH);
}

float WebContentHost::ComputeOpenRasterScale(float displayZoom, float contentW, float contentH,
                                             UINT maxTextureDim) {
    const float rMax = ComputeMaxRasterScale(contentW, contentH, maxTextureDim);
    if (displayZoom < 0.05f) displayZoom = 0.05f;

    // Cover open display density with modest headroom; never exceed GPU cap.
    const float baseline = (std::max)(displayZoom, 1.0f);
    float r = baseline * kOpenRasterHeadroom;
    if (r < displayZoom) r = displayZoom;
    return (std::clamp)(r, 0.25f, rMax);
}

float WebContentHost::ComputeTrackedRasterScale(float displayZoom, float contentW, float contentH,
                                                UINT maxTextureDim) {
    const float rMax = ComputeMaxRasterScale(contentW, contentH, maxTextureDim);
    if (displayZoom < 0.05f) displayZoom = 0.05f;
    // Track current on-screen density (not open-time absolute floor of 1.0).
    float r = displayZoom * kTrackHeadroom;
    if (r < displayZoom) r = displayZoom;
    return (std::clamp)(r, 0.25f, rMax);
}

float WebContentHost::GetMaxRasterScale() const {
    if (contentW_ == 0 || contentH_ == 0) return 1.0f;
    return ComputeMaxRasterScale(static_cast<float>(contentW_), static_cast<float>(contentH_),
                                 maxTextureDim_);
}

HRESULT WebContentHost::CreateVisualTree(IDCompositionDesktopDevice* dcompDevice) {
    if (!dcompDevice) return E_INVALIDARG;

    containerVisual_.Reset();
    webviewVisual_.Reset();
    scaleTransform_.Reset();

    HRESULT hr = dcompDevice->CreateVisual(&containerVisual_);
    if (FAILED(hr)) return hr;

    hr = dcompDevice->CreateVisual(&webviewVisual_);
    if (FAILED(hr)) {
        containerVisual_.Reset();
        return hr;
    }

    hr = containerVisual_->AddVisual(webviewVisual_.Get(), FALSE, nullptr);
    if (FAILED(hr)) {
        webviewVisual_.Reset();
        containerVisual_.Reset();
        return hr;
    }

    hr = dcompDevice->CreateScaleTransform(&scaleTransform_);
    if (FAILED(hr) || !scaleTransform_) {
        webviewVisual_.Reset();
        containerVisual_.Reset();
        return FAILED(hr) ? hr : E_FAIL;
    }

    // invScale compensates composition visual growth with RasterizationScale.
    scaleTransform_->SetScaleX(1.0f);
    scaleTransform_->SetScaleY(1.0f);
    scaleTransform_->SetCenterX(0.0f);
    scaleTransform_->SetCenterY(0.0f);
    containerVisual_->SetTransform(scaleTransform_.Get());
    containerVisual_->SetOffsetX(0.0f);
    containerVisual_->SetOffsetY(0.0f);
    webviewVisual_->SetOffsetX(0.0f);
    webviewVisual_->SetOffsetY(0.0f);
    SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
    rasterScale_ = 1.0f;
    return S_OK;
}

void WebContentHost::ApplyDensityCompensation() {
    const float r = (rasterScale_ > 0.0f) ? rasterScale_ : 1.0f;

    // Viewport tile: visual ≈ (tileW·R, tileH·R), top-left at local (0,0).
    // Offset by half so ImageContainer (window center) sees a centered tile.
    if (scaleTransform_) {
        const float inv = 1.0f / r;
        scaleTransform_->SetCenterX(0.0f);
        scaleTransform_->SetCenterY(0.0f);
        
        // When masked or hidden, physically scale to zero to prevent WebView2 
        // from showing stretched residual frames from a previous navigation.
        if (surfaceOpacity_ <= 0.0f || densityMasked_) {
            scaleTransform_->SetScaleX(0.0f);
            scaleTransform_->SetScaleY(0.0f);
        } else {
            scaleTransform_->SetScaleX(inv);
            scaleTransform_->SetScaleY(inv);
        }
    }
    if (containerVisual_) {
        containerVisual_->SetOffsetX(0.0f);
        containerVisual_->SetOffsetY(0.0f);
    }
    if (webviewVisual_) {
        float visW = static_cast<float>(contentW_);
        float visH = static_cast<float>(contentH_);
        if (visW > 0.0f && visH > 0.0f) {
            webviewVisual_->SetOffsetX(-0.5f * visW * r);
            webviewVisual_->SetOffsetY(-0.5f * visH * r);
        }
    }
}


Microsoft::WRL::ComPtr<ICoreWebView2EnvironmentOptions> WebContentHost::CreateLeanEnvironmentOptions() {
    auto opts = Make<LeanEnvironmentOptions>();
    if (!opts) return nullptr;

    ComPtr<ICoreWebView2EnvironmentOptions> out;
    opts.As(&out);
    return out;
}

void WebContentHost::NotifyInitFailedIfPending() {
    const bool hadPending = hasPendingPresentation_;
    hasPendingPresentation_ = false;
    hasPendingOpenRaster_ = false;
    pendingPayload_ = {};
    if (hadPending && surfaceActive_ && hwnd_ && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, kInitFailedMessage, 0, 0);
    }
}

HRESULT WebContentHost::StartCreateControllerAsync(uint32_t expectedEpoch) {
    if (!environment_ || !hwnd_ || !webviewVisual_) return E_FAIL;

    ComPtr<ICoreWebView2Environment3> env3;
    if (FAILED(environment_->QueryInterface(IID_PPV_ARGS(&env3))) || !env3) {
        return E_NOINTERFACE;
    }

    auto alive = aliveToken_;
    return env3->CreateCoreWebView2CompositionController(
        hwnd_,
        Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
            [this, alive, expectedEpoch](HRESULT hrCtrl,
                                         ICoreWebView2CompositionController* compCtrl) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire) ||
                    expectedEpoch != initEpoch_ || !hwnd_ || !IsWindow(hwnd_)) {
                    return S_OK;
                }

                if (FAILED(hrCtrl) || !compCtrl) {
                    ResetControllerState();
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    NotifyInitFailedIfPending();
                    return S_OK;
                }

                compositionController_ = compCtrl;

                if (FAILED(compositionController_.As(&controller_)) || !controller_) {
                    ResetControllerState();
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    NotifyInitFailedIfPending();
                    return S_OK;
                }

                controller_.As(&controller3_);

                if (FAILED(controller_->get_CoreWebView2(&webview_)) || !webview_) {
                    ResetControllerState();
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    NotifyInitFailedIfPending();
                    return S_OK;
                }

                if (FAILED(compositionController_->put_RootVisualTarget(webviewVisual_.Get()))) {
                    ResetControllerState();
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    NotifyInitFailedIfPending();
                    return S_OK;
                }

                ComPtr<ICoreWebView2Controller2> controller2;
                if (SUCCEEDED(controller_.As(&controller2))) {
                    COREWEBVIEW2_COLOR color = {0, 0, 0, 0};
                    controller2->put_DefaultBackgroundColor(color);
                }

                if (controller3_) {
                    // App owns density via RasterizationScale (not monitor DPI auto).
                    // Bounds are logical CSS pixels; R multiplies to raw pixels.
                    controller3_->put_ShouldDetectMonitorScaleChanges(FALSE);
                    controller3_->put_BoundsMode(
                        COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE);
                    controller3_->put_RasterizationScale(1.0);
                }

                controller_->put_IsVisible(TRUE);

                ComPtr<ICoreWebView2Settings> settings;
                if (SUCCEEDED(webview_->get_Settings(&settings)) && settings) {
                    settings->put_AreDefaultContextMenusEnabled(FALSE);
                    settings->put_AreDevToolsEnabled(FALSE);
                    settings->put_IsStatusBarEnabled(FALSE);
                    settings->put_IsZoomControlEnabled(FALSE);
                    settings->put_AreDefaultScriptDialogsEnabled(FALSE);
                    settings->put_IsBuiltInErrorPageEnabled(FALSE);
                    settings->put_IsScriptEnabled(TRUE);
                    settings->put_IsWebMessageEnabled(TRUE);
                }
                // Reveal only after the *current* document finishes loading so a
                // shared host never paints the previous SVG (a→b→c residual).
                if (hasNavCompletedToken_) {
                    webview_->remove_NavigationCompleted(navCompletedToken_);
                    hasNavCompletedToken_ = false;
                }
                if (hasWebMessageToken_) {
                    webview_->remove_WebMessageReceived(webMessageToken_);
                    hasWebMessageToken_ = false;
                }
                if (hasWebResToken_) {
                    webview_->remove_WebResourceRequested(webResToken_);
                    hasWebResToken_ = false;
                }
                if (SUCCEEDED(webview_->AddWebResourceRequestedFilter(
                        kVirtualSvgOrigin, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT))) {
                    if (SUCCEEDED(webview_->add_WebResourceRequested(
                            Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                                [this, alive](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                                    if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                                    if (!args || !environment_) return S_OK;
                                    ComPtr<ICoreWebView2WebResourceRequest> req;
                                    if (FAILED(args->get_Request(&req)) || !req) return S_OK;
                                    LPWSTR uri = nullptr;
                                    if (SUCCEEDED(req->get_Uri(&uri)) && uri) {
                                        const bool match = (_wcsnicmp(
                                            uri, kVirtualSvgUrlPrefix, wcslen(kVirtualSvgUrlPrefix)) == 0);
                                        CoTaskMemFree(uri);
                                        if (match) {
                                            ComPtr<IStream> stream;
                                            const BYTE* dataPtr = pendingHtmlUtf8_.empty()
                                                ? nullptr
                                                : reinterpret_cast<const BYTE*>(pendingHtmlUtf8_.data());
                                            stream.Attach(SHCreateMemStream(
                                                dataPtr, static_cast<UINT>(pendingHtmlUtf8_.size())));
                                            ComPtr<ICoreWebView2WebResourceResponse> resp;
                                            if (SUCCEEDED(environment_->CreateWebResourceResponse(
                                                    stream.Get(), 200, L"OK",
                                                    L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store",
                                                    &resp)) && resp) {
                                                args->put_Response(resp.Get());
                                            }
                                        }
                                    }
                                    return S_OK;
                                }).Get(),
                            &webResToken_))) {
                        hasWebResToken_ = true;
                    }
                }
                if (SUCCEEDED(webview_->add_WebMessageReceived(
                        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                            [this, alive](ICoreWebView2* /*sender*/, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                                LPWSTR message = nullptr;
                                if (SUCCEEDED(args->TryGetWebMessageAsString(&message)) && message) {
                                    if (wcscmp(message, L"ReprojectionReady") == 0 && hwnd_) {
                                        // Snap DComp delta first (main handler), then reveal.
                                        PostMessageW(hwnd_, kReprojectionReadyMessage, 0, 0);
                                    } else if (wcscmp(message, L"SvgPainted") == 0) {
                                        if (pendingNavSerial_ != 0 && pendingNavSerial_ == navSerial_ && surfaceActive_) {
                                            paintedReady_ = true;
                                            AdvancePaintHandshake();
                                        }
                                    }
                                    CoTaskMemFree(message);
                                }
                                return S_OK;
                            }).Get(),
                        &webMessageToken_))) {
                    hasWebMessageToken_ = true;
                }

                if (SUCCEEDED(webview_->add_NavigationCompleted(
                        Callback<ICoreWebView2NavigationCompletedEventHandler>(
                            [this, alive](ICoreWebView2* /*sender*/,
                                          ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                                BOOL ok = FALSE;
                                if (args) args->get_IsSuccess(&ok);
                                if (!ok) return S_OK;
                                // Stale navigations (blank clear, superseded Present).
                                if (pendingNavSerial_ == 0 || pendingNavSerial_ != navSerial_) {
                                    return S_OK;
                                }
                                if (!surfaceActive_) return S_OK;
                                domReady_ = true;
                                ScheduleRevealFallbackTimer();
                                AdvancePaintHandshake();
                                return S_OK;
                            }).Get(),
                        &navCompletedToken_))) {
                    hasNavCompletedToken_ = true;
                }

                ready_ = true;
                failed_ = false;
                initializing_ = false;
                rasterScale_ = 1.0f;
                ApplyDensityCompensation();

                if (hasPendingPresentation_ && surfaceActive_) {
                    WebContentPayload payload = std::move(pendingPayload_);
                    pendingPayload_ = {};
                    const float initR = pendingInitialRasterScale_;
                    const UINT texDim = pendingMaxTexDim_;
                    const bool applyOpen = hasPendingOpenRaster_;
                    const float openZoom = pendingDisplayZoom_;
                    const UINT openTexDim = pendingOpenTexDim_;
                    hasPendingPresentation_ = false;
                    hasPendingOpenRaster_ = false;

                    HRESULT hrPres = Present(payload, initR, texDim);
                    if (SUCCEEDED(hrPres)) {
                        if (applyOpen) {
                            ApplyOpenRasterScale(openZoom, openTexDim);
                        }
                    } else {
                        if (hwnd_ && IsWindow(hwnd_)) {
                            PostMessageW(hwnd_, kInitFailedMessage, 0, 0);
                        }
                    }
                }
                return S_OK;
            }).Get());
}

HRESULT WebContentHost::BeginInitAsync(HWND hwnd, IDCompositionDesktopDevice* dcompDevice) {
    if (!hwnd || !dcompDevice) return E_INVALIDARG;

    hwnd_ = hwnd;
    dcompDevice_ = dcompDevice;
    KillRetentionTimer();
    KillDensitySettleTimer();
    KillViewportSettleTimer();
    surfaceActive_ = true;
    densityMasked_ = false;

    if (!containerVisual_ || !webviewVisual_ || !scaleTransform_) {
        HRESULT hrTree = CreateVisualTree(dcompDevice);
        if (FAILED(hrTree)) {
            initializing_ = false;
            failed_ = true;
            return hrTree;
        }
    }

    if (IsReady()) return S_OK;
    if (initializing_) return S_OK;

    initializing_ = true;
    failed_ = false;
    ready_ = false;
    const uint32_t expectedEpoch = ++initEpoch_;

    if (environment_) {
        HRESULT hrCtrl = StartCreateControllerAsync(expectedEpoch);
        if (FAILED(hrCtrl)) {
            initializing_ = false;
            failed_ = true;
        }
        return hrCtrl;
    }

    const std::wstring userDataFolder = GetUserDataFolder();
    SystemInfo::EnsureDirectoryRecursive(userDataFolder);

    environment_.Reset();
    auto options = CreateLeanEnvironmentOptions();
    auto alive = aliveToken_;
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        userDataFolder.c_str(),
        options.Get(),
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this, alive, expectedEpoch](HRESULT hrEnv, ICoreWebView2Environment* env) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire) ||
                    expectedEpoch != initEpoch_ || !hwnd_ || !IsWindow(hwnd_)) {
                    return S_OK;
                }
                if (FAILED(hrEnv) || !env) {
                    ResetAllState();
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    NotifyInitFailedIfPending();
                    return S_OK;
                }
                environment_ = env;
                HRESULT hrCtrl = StartCreateControllerAsync(expectedEpoch);
                if (FAILED(hrCtrl)) {
                    ResetAllState();
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    NotifyInitFailedIfPending();
                }
                return S_OK;
            }).Get());

    if (FAILED(hr)) {
        initializing_ = false;
        failed_ = true;
        return hr;
    }
    return S_OK;
}

HRESULT WebContentHost::PresentOrQueue(HWND hwnd, IDCompositionDesktopDevice* dcompDevice,
                                       WebContentPayload payload, float initialRasterScale,
                                       UINT maxTextureDim) {
    if (!hwnd || !dcompDevice) return E_INVALIDARG;

    NotifySurfaceActive();
    if (IsReady()) {
        hasPendingPresentation_ = false;
        hasPendingOpenRaster_ = false;
        pendingPayload_ = {};
        return Present(payload, initialRasterScale, maxTextureDim);
    }

    pendingPayload_ = std::move(payload);
    pendingInitialRasterScale_ = initialRasterScale;
    pendingMaxTexDim_ = maxTextureDim;
    hasPendingPresentation_ = true;
    hasPendingOpenRaster_ = false;

    HRESULT hr = BeginInitAsync(hwnd, dcompDevice);
    if (FAILED(hr)) {
        hasPendingPresentation_ = false;
        pendingPayload_ = {};
        return hr;
    }
    // In case BeginInitAsync completed synchronously on a fast path
    if (IsReady() && hasPendingPresentation_) {
        WebContentPayload readyPayload = std::move(pendingPayload_);
        pendingPayload_ = {};
        hasPendingPresentation_ = false;
        hasPendingOpenRaster_ = false;
        return Present(readyPayload, initialRasterScale, maxTextureDim);
    }
    return S_OK;
}

HRESULT WebContentHost::SetRasterScaleInternal(float rasterScale, bool allowDecrease,
                                               bool maskFlash) {
    if (!controller3_) return E_NOINTERFACE;
    if (contentW_ == 0 || contentH_ == 0) return E_FAIL;
    if (!scaleTransform_) return E_FAIL;

    const float rMax = ComputeMaxRasterScale(static_cast<float>(contentW_),
                                             static_cast<float>(contentH_), maxTextureDim_);
    float r = (std::clamp)(rasterScale, 0.25f, rMax);

    if (!allowDecrease && r < rasterScale_) {
        r = rasterScale_;
    }

    const float prev = rasterScale_ > 0.0f ? rasterScale_ : 1.0f;
    const float rel = std::abs(r - prev) / prev;
    if (rel < kRasterEpsilon && std::abs(r - prev) < kRasterEpsilon) {
        ApplyDensityCompensation();
        return S_OK;
    }

    // WebView2 re-rasters asynchronously: invScale and visual size can desync for
    // a frame. Hide the surface, apply R + compensation atomically from our side,
    // then unhide after a short settle.
    if (maskFlash && surfaceActive_) {
        densityMasked_ = true;
        SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
        if (hwnd_) PostMessageW(hwnd_, kProxyStateMessage, 1, 0); // Show proxy
    }

    // 1) Update logical R + invScale/offset first (parent size stays W×H once visual matches).
    rasterScale_ = r;
    ApplyDensityCompensation();

    // 2) Ask WebView for new density (visual may grow/shrink async).
    HRESULT hr = controller3_->put_RasterizationScale(static_cast<double>(r));
    if (FAILED(hr)) {
        rasterScale_ = prev;
        ApplyDensityCompensation();
        if (densityMasked_) {
            densityMasked_ = false;
            SetVisualOpacitySafe(containerVisual_.Get(), surfaceOpacity_);
        }
        return hr;
    }

    // Re-apply compensation after put (guards against any side effects).
    ApplyDensityCompensation();

    if (maskFlash && densityMasked_) {
        ScheduleDensityUnhide();
    }
    return S_OK;
}

HRESULT WebContentHost::ApplyLayout() {
    if (!hwnd_ || !controller_ || !webview_) return E_FAIL;
    RECT bounds{0, 0, static_cast<LONG>(contentW_), static_cast<LONG>(contentH_)};
    if (bounds.right < 1) bounds.right = 1;
    if (bounds.bottom < 1) bounds.bottom = 1;

    RECT current{};
    if (SUCCEEDED(controller_->get_Bounds(&current)) &&
        current.left == bounds.left && current.top == bounds.top &&
        current.right == bounds.right && current.bottom == bounds.bottom) {
        return S_OK;
    }
    return controller_->put_Bounds(bounds);
}

void WebContentHost::HideSurface() {
    surfaceOpacity_ = 0.0f;
    pendingReveal_ = false;
    SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
    ApplyDensityCompensation();
}

void WebContentHost::ScheduleRevealFallbackTimer() {
    if (!hwnd_) return;
    KillRevealFallbackTimer();
    SetTimer(hwnd_, kRevealFallbackTimerId, kRevealFallbackMs, nullptr);
}

void WebContentHost::KillRevealFallbackTimer() {
    if (hwnd_) {
        KillTimer(hwnd_, kRevealFallbackTimerId);
    }
}

void WebContentHost::OnRevealFallbackTimer() {
    KillRevealFallbackTimer();
    if (!surfaceActive_) return;
    domReady_ = true;
    paintedReady_ = true;
    previewVerified_ = true;
    contentReady_ = true;
    TryRevealSurface();
}

void WebContentHost::AdvancePaintHandshake() {
    if (!surfaceActive_ || !domReady_ || !paintedReady_) return;
    if (hasVisualProxy_ && !previewVerified_) {
        // When a D2D/bitmap proxy covers the viewport, wait for CapturePreview so Viz
        // is guaranteed to have committed pixel frame 0 before hiding the proxy.
        RequestMinimapCapture();
        return;
    }
    KillRevealFallbackTimer();
    contentReady_ = true;
    TryRevealSurface();
}

void WebContentHost::TryRevealSurface() {
    // Need both: open-R applied (pendingReveal_) and document painted (contentReady_).
    if (!surfaceActive_ || !contentReady_ || !pendingReveal_) return;
    if (densityMasked_) return;
    // Overscan: wait until CSS committed view has presented, else first frame is
    // identity-at-origin inside a window-sized surface (top-left flash).
    if (reprojectionActive_ && !cssPresented_) return;

    KillRevealFallbackTimer();
    pendingReveal_ = false;
    surfaceOpacity_ = 1.0f;
    if (controller_) {
        controller_->put_IsVisible(TRUE);
    }
    SetVisualOpacitySafe(containerVisual_.Get(), 1.0f);
    ApplyDensityCompensation();
    if (hwnd_) {
        PostMessageW(hwnd_, kCommitMessage, 0, 0);
        PostMessageW(hwnd_, kProxyStateMessage, 0, 0); // Hide proxy
    }
    // Capture after content is shown (if not already captured during proxy handshake).
    if (!previewVerified_ && !minimapCapturePending_) {
        RequestMinimapCapture();
    }
}

void WebContentHost::RequestMinimapCapture() {
    if (!webview_ || !surfaceActive_ || (!contentReady_ && !(domReady_ && paintedReady_))) return;
    if (minimapCapturePending_) return;

    Microsoft::WRL::ComPtr<IStream> stream;
    // CreateStreamOnHGlobal grows as CapturePreview writes PNG bytes.
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) return;

    minimapCapturePending_ = true;
    const uint32_t serial = ++minimapPreviewSerial_;
    minimapPreviewStream_.Reset();

    // CapturePreview uses the live document (filter/foreignObject intact).
    // Works with composition host; independent of DComp opacity.
    auto alive = aliveToken_;
    HRESULT hr = webview_->CapturePreview(
        COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG,
        stream.Get(),
        Callback<ICoreWebView2CapturePreviewCompletedHandler>(
            [this, alive, serial, stream](HRESULT errorCode) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                minimapCapturePending_ = false;
                if (!surfaceActive_) return S_OK;
                if (serial != minimapPreviewSerial_) return S_OK;

                previewVerified_ = true;
                if (domReady_ && paintedReady_ && !contentReady_) {
                    contentReady_ = true;
                    TryRevealSurface();
                }

                if (FAILED(errorCode)) return S_OK;

                // Rewind for WIC decoder.
                LARGE_INTEGER zero{};
                stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                minimapPreviewStream_ = stream;
                if (hwnd_) {
                    PostMessageW(hwnd_, kPreviewReadyMessage, 0,
                                 static_cast<LPARAM>(serial));
                }
                return S_OK;
            }).Get());

    if (FAILED(hr)) {
        minimapCapturePending_ = false;
        previewVerified_ = true;
        if (domReady_ && paintedReady_ && !contentReady_) {
            contentReady_ = true;
            TryRevealSurface();
        }
    }
}

Microsoft::WRL::ComPtr<IStream> WebContentHost::TakeMinimapPreviewStream() {
    Microsoft::WRL::ComPtr<IStream> out = minimapPreviewStream_;
    minimapPreviewStream_.Reset();
    return out;
}

HRESULT WebContentHost::Present(const WebContentPayload& payload, float initialRasterScale,
                                UINT maxTextureDim) {
    if (!IsReady() || !webview_ || !controller_) return E_FAIL;

    NotifySurfaceActive();
    KillDensitySettleTimer();
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    ResetOverscanState();
    densityMasked_ = false;
    contentReady_ = false;
    domReady_ = false;
    paintedReady_ = false;
    previewVerified_ = false;
    minimapCapturePending_ = false;
    minimapPreviewStream_.Reset();
    ++minimapPreviewSerial_; // invalidate in-flight captures
    HideSurface();

    UINT w = static_cast<UINT>(std::lround(
        payload.intrinsicW > 0.0f ? payload.intrinsicW : 512.0f));
    UINT h = static_cast<UINT>(std::lround(
        payload.intrinsicH > 0.0f ? payload.intrinsicH : 512.0f));

    constexpr UINT kMaxContent = 16384;
    if (w > kMaxContent) w = kMaxContent;
    if (h > kMaxContent) h = kMaxContent;

    contentW_ = w;
    contentH_ = h;
    maxTextureDim_ = (maxTextureDim >= 256) ? maxTextureDim : 256;

    const float rMax = ComputeMaxRasterScale(static_cast<float>(w), static_cast<float>(h),
                                             maxTextureDim_);
    float r = (initialRasterScale > 0.0f) ? initialRasterScale : 1.0f;
    RECT client{};
    if (hwnd_ && GetClientRect(hwnd_, &client) && client.right > 0 && client.bottom > 0) {
        const float cap = ComputeViewportRasterCap(
            static_cast<float>(w), static_cast<float>(h),
            static_cast<float>(client.right), static_cast<float>(client.bottom));
        r = (std::min)(r, cap);
    }
    rasterScale_ = (std::clamp)(r, 0.25f, rMax);
    if (controller3_) {
        controller3_->put_RasterizationScale(static_cast<double>(rasterScale_));
    }
    ApplyDensityCompensation();

    controller_->put_IsVisible(TRUE);

    if (compositionController_ && webviewVisual_) {
        compositionController_->put_RootVisualTarget(webviewVisual_.Get());
    }

    HRESULT hrLayout = ApplyLayout();
    if (FAILED(hrLayout)) return hrLayout;

    switch (payload.kind) {
    case WebContentKind::ComplexSvg: {
        if (payload.utf8Document.empty()) return E_INVALIDARG;
        std::string htmlUtf8 = BuildComplexSvgHtmlUtf8(payload.utf8Document);
        // Invalidate prior navigations (including blank clear from leave).
        pendingNavSerial_ = ++navSerial_;
        contentReady_ = false;
        if (htmlUtf8.size() <= kMaxNavigateToStringUtf8Bytes || !hasWebResToken_) {
            pendingHtmlUtf8_.clear();
            pendingHtmlUtf8_.shrink_to_fit();
            const std::wstring html = Utf8ToWide(htmlUtf8);
            return webview_->NavigateToString(html.c_str());
        }
        pendingHtmlUtf8_ = std::move(htmlUtf8);
        wchar_t url[96];
        swprintf_s(url, L"%ls?s=%u", kVirtualSvgUrlPrefix, pendingNavSerial_);
        return webview_->Navigate(url);
    }
    case WebContentKind::Pdf:
    case WebContentKind::Markdown:
    case WebContentKind::Epub:
        return E_NOTIMPL;
    default:
        return E_INVALIDARG;
    }
}

HRESULT WebContentHost::ApplyOpenRasterScale(float displayZoom, UINT maxTextureDim) {
    if (!IsReady()) {
        if (initializing_ && hasPendingPresentation_) {
            pendingDisplayZoom_ = displayZoom;
            pendingOpenTexDim_ = maxTextureDim;
            hasPendingOpenRaster_ = true;
            return S_OK;
        }
        return E_FAIL;
    }
    if (maxTextureDim >= 256) maxTextureDim_ = maxTextureDim;

    float openR = ComputeOpenRasterScale(
        displayZoom, static_cast<float>(contentW_), static_cast<float>(contentH_),
        maxTextureDim_);
    RECT client{};
    if (hwnd_ && GetClientRect(hwnd_, &client) && client.right > 0 && client.bottom > 0) {
        const float cap = ComputeViewportRasterCap(
            static_cast<float>(contentW_), static_cast<float>(contentH_),
            static_cast<float>(client.right), static_cast<float>(client.bottom));
        openR = (std::min)(openR, cap);
    }
    HRESULT hr = SetRasterScaleInternal(openR, /*allowDecrease=*/true, /*maskFlash=*/false);

    KillDensitySettleTimer();
    densityMasked_ = false;
    HideSurface();
    pendingReveal_ = true;
    TryRevealSurface();
    return hr;
}

HRESULT WebContentHost::SyncRasterScaleToDisplay(float displayZoom, UINT maxTextureDim) {
    if (!controller3_ || contentW_ == 0 || contentH_ == 0) return E_FAIL;
    if (maxTextureDim >= 256) maxTextureDim_ = maxTextureDim;

    const float z = (std::max)(displayZoom, 0.05f);
    const float rMax = GetMaxRasterScale();
    const float cur = rasterScale_ > 0.0f ? rasterScale_ : 1.0f;
    float target = ComputeTrackedRasterScale(z, static_cast<float>(contentW_),
                                             static_cast<float>(contentH_), maxTextureDim_);

    // Soft: need more pixels.
    if (z > cur * kSoftThreshold) {
        target = (std::min)(rMax, (std::max)(target, z * kTrackHeadroom));
    }
    // Oversampled after zoom-out: lower R to avoid harsh over-sharp downscale.
    else if (cur > z * kMaxOversample) {
        target = ComputeTrackedRasterScale(z, static_cast<float>(contentW_),
                                           static_cast<float>(contentH_), maxTextureDim_);
    } else {
        return S_OK;
    }

    target = (std::min)(target, rMax);

    const float rel = std::abs(target - cur) / cur;
    if (rel < kRasterRelEpsilon) {
        return S_OK;
    }

    return SetRasterScaleInternal(target, /*allowDecrease=*/true, /*maskFlash=*/true);
}

HRESULT WebContentHost::PrepareForRemount() {
    if (!IsReady()) return E_FAIL;
    NotifySurfaceActive();
    controller_->put_IsVisible(TRUE);
    if (compositionController_ && webviewVisual_) {
        compositionController_->put_RootVisualTarget(webviewVisual_.Get());
    }
    ApplyLayout();
    // Never force-show previous document. Visibility is gated by TryRevealSurface.
    if (!contentReady_ || pendingReveal_ || densityMasked_ || surfaceOpacity_ <= 0.0f) {
        SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
    } else {
        SetVisualOpacitySafe(containerVisual_.Get(), surfaceOpacity_);
    }
    ApplyDensityCompensation();
    return S_OK;
}

void WebContentHost::SetSurfaceOpacity(float opacity) {
    surfaceOpacity_ = opacity;
    if (densityMasked_) {
        // Keep hidden until density settle completes.
        SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
        ApplyDensityCompensation();
        return;
    }
    if (containerVisual_) {
        SetVisualOpacitySafe(containerVisual_.Get(), opacity);
        ApplyDensityCompensation();
    }
}

void WebContentHost::ScheduleDensityUnhide() {
    if (!hwnd_) return;
    KillDensitySettleTimer();
    SetTimer(hwnd_, kDensitySettleTimerId, kDensitySettleMs, nullptr);
}

void WebContentHost::KillDensitySettleTimer() {
    if (hwnd_) {
        KillTimer(hwnd_, kDensitySettleTimerId);
    }
}

void WebContentHost::OnDensitySettleTimer() {
    KillDensitySettleTimer();
    densityMasked_ = false;
    if (containerVisual_ && surfaceActive_) {
        SetVisualOpacitySafe(containerVisual_.Get(), surfaceOpacity_);
        ApplyDensityCompensation();
        if (hwnd_) PostMessageW(hwnd_, kProxyStateMessage, 0, 0); // Hide proxy
    }
}

IDCompositionVisual2* WebContentHost::GetVisual() const {
    return containerVisual_.Get();
}

bool WebContentHost::IsReady() const {
    return ready_.load() && controller_ != nullptr && webview_ != nullptr &&
           containerVisual_ != nullptr && webviewVisual_ != nullptr &&
           scaleTransform_ != nullptr && !failed_.load();
}

bool WebContentHost::IsFailed() const {
    return failed_.load();
}

void WebContentHost::NotifySurfaceActive() {
    surfaceActive_ = true;
    KillRetentionTimer();
}

void WebContentHost::NotifySurfaceInactive(HWND hwnd, size_t webFriendlyFileCount) {
    surfaceActive_ = false;
    hasPendingPresentation_ = false;
    hasPendingOpenRaster_ = false;
    pendingPayload_ = {};
    KillDensitySettleTimer();
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    densityMasked_ = false;
    contentReady_ = false;
    domReady_ = false;
    paintedReady_ = false;
    previewVerified_ = false;
    hasVisualProxy_ = false;
    pendingReveal_ = false;
    minimapCapturePending_ = false;
    minimapPreviewStream_.Reset();
    ++minimapPreviewSerial_;
    // Invalidate any in-flight NavigationCompleted so blank/clear cannot reveal.
    ++navSerial_;
    pendingNavSerial_ = 0;
    HideSurface();

    // Drop residual SVG from the shared WebView so remount never paints it.
    pendingHtmlUtf8_.clear();
    pendingHtmlUtf8_.shrink_to_fit();
    if (webview_) {
        webview_->NavigateToString(BuildBlankHtml().c_str());
    }

    if (!hwnd) return;
    const DWORD ttl = (webFriendlyFileCount >= 2) ? kWarmTtlMs : kColdTtlMs;
    KillRetentionTimer();
    hwnd_ = hwnd;
    SetTimer(hwnd, kRetentionTimerId, ttl, nullptr);
}

void WebContentHost::OnRetentionTimer() {
    KillRetentionTimer();
    // surfaceActive_ or EnsureReady/CreateController in progress — never tear down.
    if (surfaceActive_ || initializing_) return;
    ReleaseRuntime();
}

void WebContentHost::KillRetentionTimer() {
    if (hwnd_) {
        KillTimer(hwnd_, kRetentionTimerId);
    }
}

void WebContentHost::ResetControllerState() {
    if (webview_ && hasWebResToken_) {
        webview_->remove_WebResourceRequested(webResToken_);
        hasWebResToken_ = false;
    }
    if (webview_ && hasWebMessageToken_) {
        webview_->remove_WebMessageReceived(webMessageToken_);
        hasWebMessageToken_ = false;
    }
    if (webview_ && hasNavCompletedToken_) {
        webview_->remove_NavigationCompleted(navCompletedToken_);
        hasNavCompletedToken_ = false;
    }
    if (controller_) {
        controller_->put_IsVisible(FALSE);
        controller_->Close();
    }
    webview_.Reset();
    controller3_.Reset();
    controller_.Reset();
    compositionController_.Reset();
    contentReady_ = false;
    domReady_ = false;
    paintedReady_ = false;
    previewVerified_ = false;
    pendingReveal_ = false;
    pendingNavSerial_ = 0;
}

void WebContentHost::ResetAllState() {
    ++initEpoch_;
    KillDensitySettleTimer();
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    ResetControllerState();
    environment_.Reset();
    hasPendingPresentation_ = false;
    hasPendingOpenRaster_ = false;
    pendingPayload_ = {};
    hasVisualProxy_ = false;

    if (containerVisual_) {
        containerVisual_->RemoveAllVisuals();
    }
    webviewVisual_.Reset();
    scaleTransform_.Reset();
    containerVisual_.Reset();

    contentW_ = 0;
    contentH_ = 0;
    rasterScale_ = 1.0f;
    ready_ = false;
    surfaceActive_ = false;
    densityMasked_ = false;
    surfaceOpacity_ = 1.0f;
    contentReady_ = false;
    pendingReveal_ = false;
    pendingNavSerial_ = 0;
    minimapCapturePending_ = false;
    minimapPreviewStream_.Reset();
    pendingHtmlUtf8_.clear();
    pendingHtmlUtf8_.shrink_to_fit();
    ResetOverscanState();
}

void WebContentHost::ReleaseRuntime() {
    ++initEpoch_;
    KillRetentionTimer();
    KillDensitySettleTimer();
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    ResetControllerState();
    hasPendingPresentation_ = false;
    hasPendingOpenRaster_ = false;
    pendingPayload_ = {};
    hasVisualProxy_ = false;
    if (containerVisual_) {
        containerVisual_->RemoveAllVisuals();
    }
    webviewVisual_.Reset();
    scaleTransform_.Reset();
    containerVisual_.Reset();
    contentW_ = 0;
    contentH_ = 0;
    rasterScale_ = 1.0f;
    ready_ = false;
    failed_ = false;
    surfaceActive_ = false;
    densityMasked_ = false;
    surfaceOpacity_ = 1.0f;
    contentReady_ = false;
    pendingReveal_ = false;
    pendingNavSerial_ = 0;
    minimapCapturePending_ = false;
    minimapPreviewStream_.Reset();
    pendingHtmlUtf8_.clear();
    pendingHtmlUtf8_.shrink_to_fit();
    initializing_ = false;
    ResetOverscanState();
}

void WebContentHost::Shutdown() {
    if (aliveToken_) {
        aliveToken_->store(false, std::memory_order_release);
    }
    ++initEpoch_;
    KillRetentionTimer();
    KillDensitySettleTimer();
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    ResetAllState();
    failed_ = false;
    initializing_ = false;
    hwnd_ = nullptr;
    dcompDevice_ = nullptr;
}

void WebContentHost::ResetOverscanState() {
    reprojectionActive_ = false;
    overscanViewportW_ = 0.0f;
    overscanViewportH_ = 0.0f;
    overscanPixelW_ = 0.0f;
    overscanPixelH_ = 0.0f;
    lastCssScale_ = 1.0f;
    lastCssPanX_ = 0.0f;
    lastCssPanY_ = 0.0f;
    hasCommittedViewport_ = false;
    cssPresented_ = false;
}

void WebContentHost::InjectCommittedViewport() {
    if (!webview_ || !hasCommittedViewport_) return;
    const float z = lastCssScale_ > 1.0e-6f ? lastCssScale_ : 1.0f;
    const float tileW = overscanPixelW_ > 0.0f ? overscanPixelW_ : (kOverscanFactor * overscanViewportW_);
    const float tileH = overscanPixelH_ > 0.0f ? overscanPixelH_ : (kOverscanFactor * overscanViewportH_);
    if (tileW <= 0.0f || tileH <= 0.0f) return;

    const float vbW = tileW / z;
    const float vbH = tileH / z;
    const float cx = static_cast<float>(contentW_) * 0.5f - lastCssPanX_ / z;
    const float cy = static_cast<float>(contentH_) * 0.5f - lastCssPanY_ / z;
    const float vbX = cx - vbW * 0.5f;
    const float vbY = cy - vbH * 0.5f;

    wchar_t script[320];
    swprintf_s(script, L"if(window.updateViewport) window.updateViewport(%f,%f,%f,%f);",
               vbX, vbY, vbW, vbH);
    webview_->ExecuteScript(script, nullptr);
    // viewBox re-raster is slower than 2 rAFs; reveal only after this settle.
    ScheduleViewportSettle();
}

void WebContentHost::ScheduleViewportSettle() {
    if (!hwnd_) return;
    KillViewportSettleTimer();
    SetTimer(hwnd_, kViewportSettleTimerId, kViewportSettleMs, nullptr);
}

void WebContentHost::KillViewportSettleTimer() {
    if (hwnd_) {
        KillTimer(hwnd_, kViewportSettleTimerId);
    }
}

void WebContentHost::OnViewportSettleTimer() {
    KillViewportSettleTimer();
    if (hwnd_) {
        PostMessageW(hwnd_, kReprojectionReadyMessage, 0, 0);
    }
}

void WebContentHost::NotifyReprojectionPresented() {
    cssPresented_ = true;
    TryRevealSurface();
}

void WebContentHost::HideForViewportRebase() {
    if (surfaceOpacity_ > 0.0f) {
        HideSurface();
        pendingReveal_ = true;
        cssPresented_ = false;
    }
    if (controller_) {
        controller_->put_IsVisible(FALSE);
    }
}

HRESULT WebContentHost::SetViewportReprojection(float scaleFactor, float panX, float panY, float viewportW, float viewportH) {
    if (!webview_) return E_FAIL;
    if (viewportW <= 0.0f || viewportH <= 0.0f) return E_INVALIDARG;

    const bool firstArm = !reprojectionActive_;
    const bool viewportChanged =
        firstArm ||
        std::abs(viewportW - overscanViewportW_) > 5.0f ||
        std::abs(viewportH - overscanViewportH_) > 5.0f;

    reprojectionActive_ = true;
    overscanViewportW_ = viewportW;
    overscanViewportH_ = viewportH;
    lastCssScale_ = scaleFactor;
    lastCssPanX_ = panX;
    lastCssPanY_ = panY;
    hasCommittedViewport_ = true;

    float tileW = viewportW * kOverscanFactor;
    float tileH = viewportH * kOverscanFactor;
    const float cap = static_cast<float>((std::max)(256u, maxTextureDim_));
    const float peak = (std::max)(tileW, tileH);
    if (peak > cap) {
        const float s = cap / peak;
        tileW *= s;
        tileH *= s;
    }
    const bool tileChanged =
        firstArm ||
        std::abs(tileW - overscanPixelW_) > 1.0f ||
        std::abs(tileH - overscanPixelH_) > 1.0f;
    overscanPixelW_ = tileW;
    overscanPixelH_ = tileH;

    // viewBox re-raster shows a stale tile if left visible; cover with proxy.
    if (surfaceOpacity_ > 0.0f) {
        HideSurface();
        pendingReveal_ = true;
        cssPresented_ = false;
    }

    if (viewportChanged || tileChanged) {
        RECT bounds = {
            0, 0,
            static_cast<LONG>(std::lround(tileW)),
            static_cast<LONG>(std::lround(tileH))
        };
        RECT current{};
        const bool sameBounds = controller_ &&
            SUCCEEDED(controller_->get_Bounds(&current)) &&
            current.left == bounds.left && current.top == bounds.top &&
            current.right == bounds.right && current.bottom == bounds.bottom;
        if (controller_ && !sameBounds) {
            controller_->put_Bounds(bounds);
        }
    }

    if (controller3_ && std::abs(rasterScale_ - 1.0f) > kRasterEpsilon) {
        rasterScale_ = 1.0f;
        controller3_->put_RasterizationScale(1.0);
    } else {
        rasterScale_ = 1.0f;
    }

    if (viewportChanged || tileChanged) {
        ApplyDensityCompensation();
    }
    InjectCommittedViewport();
    return S_OK;
}


} // namespace QuickView
