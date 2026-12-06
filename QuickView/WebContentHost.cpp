/*
 * QuickView - WebContentHost implementation
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * Unified root-viewBox ROI engine with atomic zero-jump DComp proxy transitions.
 * See WebContentHost.h and WebContentKinds.h.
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

// Zero-allocation sink IStream used solely to issue a Chromium Viz CopyOutputRequest GPU fence
// via CapturePreview(JPEG) without allocating memory or keeping encoded bytes.
class NullDiscardStream final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IStream> {
public:
    HRESULT STDMETHODCALLTYPE Read(void*, ULONG, ULONG* pcbRead) override {
        if (pcbRead) *pcbRead = 0;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG cb, ULONG* pcbWritten) override {
        if (pcbWritten) *pcbWritten = cb;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER, DWORD, ULARGE_INTEGER* plibNewPosition) override {
        if (plibNewPosition) plibNewPosition->QuadPart = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER* r, ULARGE_INTEGER* w) override {
        if (r) r->QuadPart = 0;
        if (w) w->QuadPart = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* pstatstg, DWORD) override {
        if (!pstatstg) return E_POINTER;
        *pstatstg = {};
        pstatstg->type = STGTY_STREAM;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }
};

bool IsSafeInlineUri(const wchar_t* uri) noexcept {
    if (!uri) return false;
    return _wcsnicmp(uri, L"about:", 6) == 0 ||
           _wcsnicmp(uri, L"data:", 5) == 0 ||
           _wcsnicmp(uri, L"blob:", 5) == 0;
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
        if (lang_.empty()) {
            *value = nullptr;
            return S_OK;
        }
        *value = AllocCoTaskWideString(lang_.c_str());
        return *value ? S_OK : E_OUTOFMEMORY;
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
    return L"<!DOCTYPE html><html><head><meta charset=\"utf-8\"></head>"
           L"<body style=\"margin:0;padding:0;background:transparent\"></body></html>";
}

std::string WebContentHost::BuildComplexSvgHtmlUtf8(std::string_view utf8Svg,
                                                    float contentW, float contentH) {
    // Direct root <svg> viewBox reprojection:
    // - Root <svg> is NEVER reparented in the DOM (preserves SMIL timelines, CSS @keyframes,
    //   and <foreignObject> layouts cleanly).
    // - CSS layout box stays strictly equal to Bounds (e.g. 4K viewport tile) even at 10000x zoom,
    //   avoiding Blink LayoutUnit overflow and oversized offscreen layer allocations.
    static constexpr std::string_view kHead =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<style>"
        "html,body{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:transparent;}"
        "body>svg{width:100% !important;height:100% !important;max-width:none !important;max-height:none !important;margin:0 !important;display:block !important;}"
        "</style></head><body>";

    char initBuf[128];
    const int initLen = sprintf_s(
        initBuf,
        "<script>(function(){var cw=%.9g,ch=%.9g;",
        static_cast<double>((std::max)(1.0f, contentW)),
        static_cast<double>((std::max)(1.0f, contentH)));

    static constexpr std::string_view kTailBody =
        "var w=window,d=document,r=w.requestAnimationFrame,activeSerial=0;"
        "var svg=null,origVb=null,origPar=null,bx=0,by=0,bw=cw,bh=ch;"
        "function initSvg(){"
        "if(!svg)svg=d.body?d.body.querySelector('svg'):d.querySelector('svg');"
        "if(!svg||origVb!==null)return;"
        "origPar=svg.getAttribute('preserveAspectRatio');"
        "if(svg.hasAttribute('viewBox')){"
        "origVb=svg.getAttribute('viewBox');"
        "var vb=svg.viewBox&&svg.viewBox.baseVal;"
        "if(vb&&vb.width>0&&vb.height>0){bx=vb.x;by=vb.y;bw=vb.width;bh=vb.height;}"
        "}else{"
        "origVb='0 0 '+cw+' '+ch;"
        "if(cw>0&&ch>0)svg.setAttribute('viewBox',origVb);"
        "}"
        "}"
        "initSvg();"
        "function pm(m){if(w.chrome&&w.chrome.webview)w.chrome.webview.postMessage(m);}"
        "function notifyPaint(){pm('SvgPainted');}"
        "if(r){r(function(){r(notifyPaint);});}else{notifyPaint();}"
        "function waitPainted(s,expW,expH,tries){"
        "if(s!==activeSerial)return;"
        "if(tries>0&&expW>0&&expH>0&&(Math.abs(w.innerWidth-expW)>2||Math.abs(w.innerHeight-expH)>2)){"
        "if(r){r(function(){waitPainted(s,expW,expH,tries-1);});return;}"
        "}"
        "if(r){r(function(){if(s===activeSerial)r(function(){if(s===activeSerial)r(function(){if(s===activeSerial)pm('ViewReady:'+s);});});});}"
        "else{pm('ViewReady:'+s);}"
        "}"
        "w.__qvApplyRoi=function(rx,ry,rw,rh,expW,expH,serial){"
        "activeSerial=serial;initSvg();"
        "if(svg&&bw>0&&bh>0&&cw>0&&ch>0){"
        "var vx,vy,vw,vh;"
        "if(origPar&&origPar.trim().toLowerCase()==='none'){"
        "vx=bx+rx*(bw/cw);vy=by+ry*(bh/ch);vw=rw*(bw/cw);vh=rh*(bh/ch);"
        "}else{"
        "var sc=Math.min(cw/bw,ch/bh);"
        "var ox=(cw-bw*sc)*0.5,oy=(ch-bh*sc)*0.5;"
        "vx=bx+(rx-ox)/sc;vy=by+(ry-oy)/sc;vw=rw/sc;vh=rh/sc;"
        "}"
        "svg.setAttribute('preserveAspectRatio','none');"
        "svg.setAttribute('viewBox',vx+' '+vy+' '+vw+' '+vh);"
        "}"
        "waitPainted(serial,expW,expH,12);"
        "};"
        "w.__qvApplyFullDoc=function(expW,expH,serial){"
        "activeSerial=serial;initSvg();"
        "if(svg){"
        "if(origPar===null)svg.removeAttribute('preserveAspectRatio');"
        "else svg.setAttribute('preserveAspectRatio',origPar);"
        "if(origVb)svg.setAttribute('viewBox',origVb);"
        "}"
        "waitPainted(serial,expW,expH,12);"
        "};"
        "})();</script></body></html>";

    std::string html;
    const size_t initSize = (initLen > 0) ? static_cast<size_t>(initLen) : 0u;
    html.reserve(kHead.size() + utf8Svg.size() + initSize + kTailBody.size());
    html.append(kHead);
    html.append(utf8Svg);
    html.append(initBuf, initSize);
    html.append(kTailBody);
    return html;
}

WebContentHost::~WebContentHost() {
    Shutdown();
}

void WebContentHost::SetContainerLayerSize(UINT layerW, UINT layerH) noexcept {
    if (layerW == 0 || layerH == 0) return;
    if (containerLayerW_ == layerW && containerLayerH_ == layerH) return;
    containerLayerW_ = layerW;
    containerLayerH_ = layerH;
    if (containerVisual_ && scaleTransform_ && webviewVisual_) {
        ApplyDensityCompensation();
    }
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
    return S_OK;
}

void WebContentHost::ApplyDensityCompensation() {
    // RasterizationScale is permanently 1.0; Bounds are physical pixels.
    // Maps WebView Bounds into m_imageContainer's active layer space [-lw/2, +lw/2] x [-lh/2, +lh/2]
    // so m_imageContainer's compScale (cw / lw) cancels out with zero rounding error.
    const bool hideSurface = (surfaceOpacity_ <= 0.0f) || transitionMasked_;
    const float cw = (contentW_ > 1.0e-3f) ? contentW_ : 1.0f;
    const float ch = (contentH_ > 1.0e-3f) ? contentH_ : 1.0f;
    const float lw = (containerLayerW_ > 0) ? static_cast<float>(containerLayerW_) : cw;
    const float lh = (containerLayerH_ > 0) ? static_cast<float>(containerLayerH_) : ch;

    if (committed_.isRoi) {
        const double rs = (committed_.renderScale > 1.0e-6) ? committed_.renderScale : 1.0;
        const float scaleX = static_cast<float>(static_cast<double>(lw) / (static_cast<double>(cw) * rs));
        const float scaleY = static_cast<float>(static_cast<double>(lh) / (static_cast<double>(ch) * rs));

        if (scaleTransform_) {
            scaleTransform_->SetCenterX(0.0f);
            scaleTransform_->SetCenterY(0.0f);
            if (hideSurface) {
                scaleTransform_->SetScaleX(0.0f);
                scaleTransform_->SetScaleY(0.0f);
            } else {
                scaleTransform_->SetScaleX(scaleX);
                scaleTransform_->SetScaleY(scaleY);
            }
        }
        if (containerVisual_) {
            containerVisual_->SetOffsetX(committed_.cxOffset * (lw / cw));
            containerVisual_->SetOffsetY(committed_.cyOffset * (lh / ch));
        }
        if (webviewVisual_) {
            const float visW = static_cast<float>((std::max)(1u, committed_.boundsW));
            const float visH = static_cast<float>((std::max)(1u, committed_.boundsH));
            webviewVisual_->SetOffsetX(-0.5f * visW);
            webviewVisual_->SetOffsetY(-0.5f * visH);
        }
        return;
    }

    // Full-Document mode: Bounds = (committed_.boundsW, committed_.boundsH) at R = 1.0.
    const float bw = static_cast<float>((std::max)(1u, committed_.boundsW));
    const float bh = static_cast<float>((std::max)(1u, committed_.boundsH));

    if (scaleTransform_) {
        scaleTransform_->SetCenterX(0.0f);
        scaleTransform_->SetCenterY(0.0f);
        if (hideSurface) {
            scaleTransform_->SetScaleX(0.0f);
            scaleTransform_->SetScaleY(0.0f);
        } else {
            scaleTransform_->SetScaleX(lw / bw);
            scaleTransform_->SetScaleY(lh / bh);
        }
    }
    if (containerVisual_) {
        containerVisual_->SetOffsetX(0.0f);
        containerVisual_->SetOffsetY(0.0f);
    }
    if (webviewVisual_) {
        webviewVisual_->SetOffsetX(-0.5f * bw);
        webviewVisual_->SetOffsetY(-0.5f * bh);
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
    hasPendingOpenLayout_ = false;
    pendingPayload_ = {};
    if (hadPending && surfaceActive_ && hwnd_ && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, kInitFailedMessage, 0, 0);
    }
}

void WebContentHost::OnViewReadyCallback(uint32_t msgSerial) {
    if (!surfaceActive_ || !viewHandshakePending_ || msgSerial != viewSerial_) {
        return;
    }

    if (transitionMasked_ && webview_) {
        // Issue a genuine Chromium Viz CopyOutputRequest GPU fence (zero-allocation JPEG sink).
        // The callback fires strictly AFTER Chromium GPU finishes rasterizing & compositing the
        // new viewBox/Bounds frame into Viz, regardless of whether the SVG takes 15ms or 300ms!
        RequestVizSyncFence(msgSerial);
        return;
    }

    committed_ = inFlight_;
    viewHandshakePending_ = false;
    viewPresented_ = true;
    contentReady_ = true;
    FinalizeViewReadyReveal();
}

void WebContentHost::RequestVizSyncFence(uint32_t expectedViewSerial) {
    if (!webview_ || !surfaceActive_) {
        committed_ = inFlight_;
        viewHandshakePending_ = false;
        viewPresented_ = true;
        contentReady_ = true;
        FinalizeViewReadyReveal();
        return;
    }

    auto nullStream = Make<NullDiscardStream>();
    if (!nullStream) {
        committed_ = inFlight_;
        viewHandshakePending_ = false;
        viewPresented_ = true;
        contentReady_ = true;
        FinalizeViewReadyReveal();
        return;
    }

    auto alive = aliveToken_;
    HRESULT hr = webview_->CapturePreview(
        COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_JPEG,
        nullStream.Get(),
        Callback<ICoreWebView2CapturePreviewCompletedHandler>(
            [this, alive, expectedViewSerial, nullStream](HRESULT /*errorCode*/) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                if (!surfaceActive_ || !viewHandshakePending_ || expectedViewSerial != viewSerial_) {
                    return S_OK;
                }
                committed_ = inFlight_;
                viewHandshakePending_ = false;
                viewPresented_ = true;
                contentReady_ = true;
                FinalizeViewReadyReveal();
                return S_OK;
            }).Get());

    if (FAILED(hr)) {
        committed_ = inFlight_;
        viewHandshakePending_ = false;
        viewPresented_ = true;
        contentReady_ = true;
        FinalizeViewReadyReveal();
    }
}

void WebContentHost::FinalizeViewReadyReveal() {
    if (transitionMasked_ || pendingReveal_ || surfaceOpacity_ <= 0.0f) {
        transitionMasked_ = false;
        pendingReveal_ = true;
        TryRevealSurface();
    } else {
        KillRevealFallbackTimer();
        ApplyDensityCompensation();
        if (dcompDevice_) {
            dcompDevice_->Commit();
        }
        if (hwnd_ && IsWindow(hwnd_)) {
            PostMessageW(hwnd_, kCommitMessage, 0, 0);
        }
    }

    FlushPendingViewSync();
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

                if (hasNavCompletedToken_) {
                    webview_->remove_NavigationCompleted(navCompletedToken_);
                    hasNavCompletedToken_ = false;
                }
                if (hasNavStartingToken_) {
                    webview_->remove_NavigationStarting(navStartingToken_);
                    hasNavStartingToken_ = false;
                }
                if (hasNewWindowToken_) {
                    webview_->remove_NewWindowRequested(newWindowToken_);
                    hasNewWindowToken_ = false;
                }
                if (hasWebMessageToken_) {
                    webview_->remove_WebMessageReceived(webMessageToken_);
                    hasWebMessageToken_ = false;
                }
                if (hasWebResToken_) {
                    webview_->remove_WebResourceRequested(webResToken_);
                    hasWebResToken_ = false;
                }
                if (SUCCEEDED(webview_->add_NewWindowRequested(
                        Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                            [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                                if (args) args->put_Handled(TRUE);
                                return S_OK;
                            }).Get(),
                        &newWindowToken_))) {
                    hasNewWindowToken_ = true;
                }
                if (SUCCEEDED(webview_->add_NavigationStarting(
                        Callback<ICoreWebView2NavigationStartingEventHandler>(
                            [this, alive](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                if (!alive || !alive->load(std::memory_order_acquire) || !args) return S_OK;
                                LPWSTR uri = nullptr;
                                if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
                                    const bool allow =
                                        IsSafeInlineUri(uri) ||
                                        (!pendingNavUrl_.empty() && _wcsicmp(uri, pendingNavUrl_.c_str()) == 0);
                                    CoTaskMemFree(uri);
                                    if (!allow) {
                                        args->put_Cancel(TRUE);
                                    }
                                }
                                return S_OK;
                            }).Get(),
                        &navStartingToken_))) {
                    hasNavStartingToken_ = true;
                }
                if (SUCCEEDED(webview_->AddWebResourceRequestedFilter(
                        L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL))) {
                    if (SUCCEEDED(webview_->add_WebResourceRequested(
                            Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                                [this, alive](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                                    if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                                    if (!args || !environment_) return S_OK;
                                    COREWEBVIEW2_WEB_RESOURCE_CONTEXT resCtx = COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL;
                                    args->get_ResourceContext(&resCtx);
                                    ComPtr<ICoreWebView2WebResourceRequest> req;
                                    if (FAILED(args->get_Request(&req)) || !req) return S_OK;
                                    LPWSTR uri = nullptr;
                                    if (SUCCEEDED(req->get_Uri(&uri)) && uri) {
                                        const bool isExactVirtualDoc =
                                            (resCtx == COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT) &&
                                            !pendingNavUrl_.empty() &&
                                            (_wcsicmp(uri, pendingNavUrl_.c_str()) == 0);
                                        const bool allowed = isExactVirtualDoc || IsSafeInlineUri(uri);
                                        CoTaskMemFree(uri);
                                        if (isExactVirtualDoc) {
                                            ComPtr<IStream> stream;
                                            const BYTE* dataPtr = pendingHtmlUtf8_.empty()
                                                ? nullptr
                                                : reinterpret_cast<const BYTE*>(pendingHtmlUtf8_.data());
                                            stream.Attach(SHCreateMemStream(
                                                dataPtr, static_cast<UINT>(pendingHtmlUtf8_.size())));
                                            if (!stream) {
                                                ComPtr<ICoreWebView2WebResourceResponse> errResp;
                                                if (SUCCEEDED(environment_->CreateWebResourceResponse(
                                                        nullptr, 500, L"Internal Server Error", L"", &errResp)) &&
                                                    errResp) {
                                                    args->put_Response(errResp.Get());
                                                }
                                                return S_OK;
                                            }
                                            ComPtr<ICoreWebView2WebResourceResponse> resp;
                                            if (SUCCEEDED(environment_->CreateWebResourceResponse(
                                                    stream.Get(), 200, L"OK",
                                                    L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store",
                                                    &resp)) && resp) {
                                                if (SUCCEEDED(args->put_Response(resp.Get()))) {
                                                    pendingHtmlUtf8_.clear();
                                                    pendingHtmlUtf8_.shrink_to_fit();
                                                    pendingNavUrl_.clear();
                                                }
                                            }
                                            return S_OK;
                                        }
                                        if (!allowed) {
                                            ComPtr<ICoreWebView2WebResourceResponse> blockedResp;
                                            if (SUCCEEDED(environment_->CreateWebResourceResponse(
                                                    nullptr, 403, L"Blocked", L"", &blockedResp)) &&
                                                blockedResp) {
                                                args->put_Response(blockedResp.Get());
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
                            [this, alive](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                                LPWSTR message = nullptr;
                                if (SUCCEEDED(args->TryGetWebMessageAsString(&message)) && message) {
                                    constexpr size_t kViewReadyPrefixLen = 10; // "ViewReady:"
                                    if (wcsncmp(message, L"ViewReady:", kViewReadyPrefixLen) == 0) {
                                        const uint32_t msgSerial = static_cast<uint32_t>(
                                            wcstoul(message + kViewReadyPrefixLen, nullptr, 10));
                                        OnViewReadyCallback(msgSerial);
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
                            [this, alive](ICoreWebView2*,
                                          ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                                BOOL ok = FALSE;
                                if (args) args->get_IsSuccess(&ok);
                                if (!ok) return S_OK;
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
                ApplyDensityCompensation();

                if (hasPendingPresentation_ && surfaceActive_) {
                    WebContentPayload payload = std::move(pendingPayload_);
                    pendingPayload_ = {};
                    const float initZoom = pendingInitialDisplayZoom_;
                    const UINT texDim = pendingMaxTexDim_;
                    const bool applyOpen = hasPendingOpenLayout_;
                    const float openZoom = pendingDisplayZoom_;
                    const UINT openTexDim = pendingOpenTexDim_;
                    hasPendingPresentation_ = false;
                    hasPendingOpenLayout_ = false;

                    HRESULT hrPres = Present(payload, initZoom, texDim);
                    if (SUCCEEDED(hrPres)) {
                        if (applyOpen) {
                            ApplyOpenLayout(openZoom, openTexDim);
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
    surfaceActive_ = true;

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
                    const bool shouldNotify = hasPendingPresentation_ && surfaceActive_;
                    const HWND notifyHwnd = hwnd_;
                    ResetStateInternal(/*releaseEnvironment=*/true);
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    if (shouldNotify && notifyHwnd && IsWindow(notifyHwnd)) {
                        PostMessageW(notifyHwnd, kInitFailedMessage, 0, 0);
                    }
                    return S_OK;
                }
                environment_ = env;
                HRESULT hrCtrl = StartCreateControllerAsync(expectedEpoch);
                if (FAILED(hrCtrl)) {
                    const bool shouldNotify = hasPendingPresentation_ && surfaceActive_;
                    const HWND notifyHwnd = hwnd_;
                    ResetStateInternal(/*releaseEnvironment=*/true);
                    initializing_ = false;
                    failed_ = true;
                    ready_ = false;
                    if (shouldNotify && notifyHwnd && IsWindow(notifyHwnd)) {
                        PostMessageW(notifyHwnd, kInitFailedMessage, 0, 0);
                    }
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
                                       WebContentPayload payload, float initialDisplayZoom,
                                       UINT maxTextureDim) {
    if (!hwnd || !dcompDevice) return E_INVALIDARG;

    NotifySurfaceActive();
    if (IsReady()) {
        hasPendingPresentation_ = false;
        hasPendingOpenLayout_ = false;
        pendingPayload_ = {};
        return Present(payload, initialDisplayZoom, maxTextureDim);
    }

    pendingPayload_ = std::move(payload);
    pendingInitialDisplayZoom_ = initialDisplayZoom;
    pendingMaxTexDim_ = maxTextureDim;
    hasPendingPresentation_ = true;
    hasPendingOpenLayout_ = false;

    HRESULT hr = BeginInitAsync(hwnd, dcompDevice);
    if (FAILED(hr)) {
        hasPendingPresentation_ = false;
        pendingPayload_ = {};
        return hr;
    }
    if (IsReady() && hasPendingPresentation_) {
        WebContentPayload readyPayload = std::move(pendingPayload_);
        pendingPayload_ = {};
        hasPendingPresentation_ = false;
        hasPendingOpenLayout_ = false;
        return Present(readyPayload, initialDisplayZoom, maxTextureDim);
    }
    return S_OK;
}

HRESULT WebContentHost::ApplyLayoutForBounds(UINT targetW, UINT targetH) {
    if (!hwnd_ || !controller_ || !webview_) return E_FAIL;
    RECT bounds{
        0, 0,
        static_cast<LONG>((std::max)(1u, targetW)),
        static_cast<LONG>((std::max)(1u, targetH))
    };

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
    transitionMasked_ = false;
    SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
    ApplyDensityCompensation();
}

void WebContentHost::ScheduleViewportSettleTimer(DWORD delayMs) {
    if (!hwnd_) return;
    SetTimer(hwnd_, kViewportSettleTimerId, delayMs, nullptr);
}

void WebContentHost::KillViewportSettleTimer() {
    if (hwnd_) {
        KillTimer(hwnd_, kViewportSettleTimerId);
    }
}

void WebContentHost::OnViewportSettleTimer() {
    KillViewportSettleTimer();
    if (!surfaceActive_ || !IsReady() || !latestViewport_.valid) return;

    const ViewportSnapshot snap = latestViewport_;
    if (SUCCEEDED(SyncViewToViewport(
            snap.displayZoom, snap.displayPanX, snap.displayPanY,
            snap.galleryH, snap.viewportW, snap.effViewportH,
            snap.totalRotationDeg, snap.flipX, snap.flipY,
            /*isInteracting=*/false, /*isDragging=*/false, snap.maxTextureDim))) {
        if (dcompDevice_) {
            dcompDevice_->Commit();
        }
    }
}

void WebContentHost::ScheduleRevealFallbackTimer(DWORD delayMs) {
    if (!hwnd_) return;
    KillRevealFallbackTimer();
    SetTimer(hwnd_, kRevealFallbackTimerId, delayMs, nullptr);
}

void WebContentHost::KillRevealFallbackTimer() {
    if (hwnd_) {
        KillTimer(hwnd_, kRevealFallbackTimerId);
    }
}

void WebContentHost::OnRevealFallbackTimer() {
    KillRevealFallbackTimer();
    if (!surfaceActive_) return;
    if (viewHandshakePending_) {
        committed_ = inFlight_;
        viewHandshakePending_ = false;
    }
    transitionMasked_ = false;
    domReady_ = true;
    paintedReady_ = true;
    previewVerified_ = true;
    contentReady_ = true;
    viewPresented_ = true;
    pendingReveal_ = true;
    TryRevealSurface();
    FlushPendingViewSync();
}

void WebContentHost::AdvancePaintHandshake() {
    if (!surfaceActive_ || !domReady_ || !paintedReady_) return;
    if (hasVisualProxy_ && !previewVerified_) {
        if (!minimapCapturePending_) {
            RequestCaptureInternal(/*publishMinimap=*/!hasPublishedMinimap_);
        }
        return;
    }
    KillRevealFallbackTimer();
    contentReady_ = true;
    TryRevealSurface();
}

void WebContentHost::TryRevealSurface() {
    if (!surfaceActive_ || !contentReady_ || !pendingReveal_) return;
    if (viewHandshakePending_) return;

    KillRevealFallbackTimer();
    pendingReveal_ = false;
    transitionMasked_ = false;
    surfaceOpacity_ = 1.0f;
    if (controller_) {
        controller_->put_IsVisible(TRUE);
    }
    SetVisualOpacitySafe(containerVisual_.Get(), 1.0f);
    ApplyDensityCompensation();

    if (hwnd_ && IsWindow(hwnd_)) {
        // Hide proxy synchronously in the exact same DComp commit transaction!
        SendMessageW(hwnd_, kProxyStateMessage, 0, 0);
        if (dcompDevice_) {
            dcompDevice_->Commit();
        }
        PostMessageW(hwnd_, kCommitMessage, 0, 0);
    } else if (dcompDevice_) {
        dcompDevice_->Commit();
    }

    // Acquire high-res Full-Doc minimap & proxy bitmap right after initial reveal.
    if (!hasPublishedMinimap_ && !committed_.isRoi && !minimapCapturePending_) {
        RequestMinimapCapture();
    }

    // If viewport state arrived before initial paint finished (e.g. preserved zoom across
    // image switch or wide banner), schedule one settle pass to engage ROI cleanly.
    if (viewportDirtyWhileLoading_ && latestViewport_.valid) {
        viewportDirtyWhileLoading_ = false;
        ScheduleViewportSettleTimer(kViewportSettleMs);
    }
}

void WebContentHost::RequestMinimapCapture() {
    if (!webview_ || !surfaceActive_ || committed_.isRoi) return;
    if (!contentReady_ && !(domReady_ && paintedReady_)) return;
    if (minimapCapturePending_) return;
    RequestCaptureInternal(/*publishMinimap=*/true);
}

void WebContentHost::RequestCaptureInternal(bool publishMinimap) {
    if (!webview_ || !surfaceActive_) return;

    Microsoft::WRL::ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) {
        if (!viewHandshakePending_) {
            viewPresented_ = true;
            contentReady_ = true;
            TryRevealSurface();
        }
        return;
    }

    minimapCapturePending_ = true;
    const uint32_t serial = ++minimapPreviewSerial_;
    const bool startedInFullDoc = !committed_.isRoi;
    if (publishMinimap) {
        minimapPreviewStream_.Reset();
    }

    auto alive = aliveToken_;
    HRESULT hr = webview_->CapturePreview(
        COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG,
        stream.Get(),
        Callback<ICoreWebView2CapturePreviewCompletedHandler>(
            [this, alive, serial, stream, publishMinimap, startedInFullDoc](HRESULT errorCode) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                if (serial != minimapPreviewSerial_) return S_OK;
                minimapCapturePending_ = false;
                if (!surfaceActive_) return S_OK;

                previewVerified_ = true;
                if (domReady_ && paintedReady_ && !contentReady_) {
                    contentReady_ = true;
                }
                TryRevealSurface();

                if (!publishMinimap || !startedInFullDoc || FAILED(errorCode)) return S_OK;

                LARGE_INTEGER zero{};
                stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                minimapPreviewStream_ = stream;
                hasPublishedMinimap_ = true;
                if (hwnd_ && IsWindow(hwnd_)) {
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
        }
        TryRevealSurface();
    }
}

Microsoft::WRL::ComPtr<IStream> WebContentHost::TakeMinimapPreviewStream() {
    Microsoft::WRL::ComPtr<IStream> out = minimapPreviewStream_;
    minimapPreviewStream_.Reset();
    return out;
}

HRESULT WebContentHost::CaptureLiveTilePng(
    IStream* targetStream,
    void (*onCompleted)(HRESULT hr, void* userData),
    void* userData) {
    if (!webview_ || !targetStream) return E_INVALIDARG;
    auto alive = aliveToken_;
    return webview_->CapturePreview(
        COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG,
        targetStream,
        Callback<ICoreWebView2CapturePreviewCompletedHandler>(
            [alive, onCompleted, userData](HRESULT errorCode) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                if (onCompleted) {
                    onCompleted(errorCode, userData);
                }
                return S_OK;
            }).Get());
}

HRESULT WebContentHost::Present(const WebContentPayload& payload, float initialDisplayZoom,
                                UINT maxTextureDim) {
    if (!IsReady() || !webview_ || !controller_) return E_FAIL;

    NotifySurfaceActive();
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    ResetViewportSyncState();
    contentReady_ = false;
    domReady_ = false;
    paintedReady_ = false;
    previewVerified_ = false;
    minimapCapturePending_ = false;
    hasPublishedMinimap_ = false;
    minimapPreviewStream_.Reset();
    ++minimapPreviewSerial_;
    HideSurface();

    constexpr float kMaxContent = 65536.0f;
    contentW_ = (std::clamp)(payload.intrinsicW > 0.0f ? payload.intrinsicW : 512.0f, 1.0f, kMaxContent);
    contentH_ = (std::clamp)(payload.intrinsicH > 0.0f ? payload.intrinsicH : 512.0f, 1.0f, kMaxContent);
    containerLayerW_ = 0;
    containerLayerH_ = 0;
    maxTextureDim_ = (maxTextureDim >= 256) ? maxTextureDim : 256;

    uint32_t initW = 1, initH = 1;
    ComputeFullDocBounds(contentW_, contentH_, initialDisplayZoom,
                         maxTextureDim_, /*isInitialOpen=*/true, initW, initH);

    committed_ = {};
    committed_.isRoi = false;
    committed_.boundsW = initW;
    committed_.boundsH = initH;
    inFlight_ = committed_;
    ApplyDensityCompensation();

    controller_->put_IsVisible(TRUE);

    if (compositionController_ && webviewVisual_) {
        compositionController_->put_RootVisualTarget(webviewVisual_.Get());
    }

    HRESULT hrLayout = ApplyLayoutForBounds(committed_.boundsW, committed_.boundsH);
    if (FAILED(hrLayout)) return hrLayout;

    switch (payload.kind) {
    case WebContentKind::ComplexSvg: {
        if (payload.utf8Document.empty()) return E_INVALIDARG;
        std::string htmlUtf8 = BuildComplexSvgHtmlUtf8(
            payload.utf8Document, contentW_, contentH_);
        pendingNavSerial_ = ++navSerial_;
        contentReady_ = false;
        if (htmlUtf8.size() <= kMaxNavigateToStringUtf8Bytes || !hasWebResToken_) {
            pendingHtmlUtf8_.clear();
            pendingHtmlUtf8_.shrink_to_fit();
            pendingNavUrl_.clear();
            const std::wstring html = Utf8ToWide(htmlUtf8);
            return webview_->NavigateToString(html.c_str());
        }
        pendingHtmlUtf8_ = std::move(htmlUtf8);
        wchar_t url[96];
        swprintf_s(url, L"%ls?s=%u", kVirtualSvgUrlPrefix, pendingNavSerial_);
        pendingNavUrl_ = url;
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

HRESULT WebContentHost::ApplyOpenLayout(float displayZoom, UINT maxTextureDim) {
    if (!IsReady()) {
        if (initializing_ && hasPendingPresentation_) {
            pendingDisplayZoom_ = displayZoom;
            pendingOpenTexDim_ = maxTextureDim;
            hasPendingOpenLayout_ = true;
            return S_OK;
        }
        return E_FAIL;
    }
    if (maxTextureDim >= 256) maxTextureDim_ = maxTextureDim;

    uint32_t targetW = committed_.boundsW;
    uint32_t targetH = committed_.boundsH;
    ComputeFullDocBounds(contentW_, contentH_, displayZoom,
                         maxTextureDim_, /*isInitialOpen=*/true, targetW, targetH);

    const UINT diffW = (targetW > committed_.boundsW) ? (targetW - committed_.boundsW) : (committed_.boundsW - targetW);
    const UINT diffH = (targetH > committed_.boundsH) ? (targetH - committed_.boundsH) : (committed_.boundsH - targetH);
    const bool meaningfulChange =
        !committed_.isRoi &&
        ((diffW >= kBoundsGrowMinDeltaPx && diffW * 10u >= committed_.boundsW) ||
         (diffH >= kBoundsGrowMinDeltaPx && diffH * 10u >= committed_.boundsH));

    if (meaningfulChange) {
        if (domReady_ && paintedReady_) {
            WebViewRasterState target{};
            target.isRoi = false;
            target.boundsW = targetW;
            target.boundsH = targetH;
            pendingReveal_ = true;
            return DispatchRasterTransition(target);
        }
        committed_.boundsW = targetW;
        committed_.boundsH = targetH;
        inFlight_ = committed_;
        ApplyLayoutForBounds(committed_.boundsW, committed_.boundsH);
        ApplyDensityCompensation();
    }

    HideSurface();
    pendingReveal_ = true;
    TryRevealSurface();
    return S_OK;
}

HRESULT WebContentHost::PrepareForRemount() {
    if (!IsReady()) return E_FAIL;
    NotifySurfaceActive();
    controller_->put_IsVisible(TRUE);
    if (compositionController_ && webviewVisual_) {
        compositionController_->put_RootVisualTarget(webviewVisual_.Get());
    }
    ApplyLayoutForBounds(committed_.boundsW, committed_.boundsH);
    if (!contentReady_ || pendingReveal_ || transitionMasked_ || surfaceOpacity_ <= 0.0f) {
        SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
    } else {
        SetVisualOpacitySafe(containerVisual_.Get(), surfaceOpacity_);
    }
    ApplyDensityCompensation();
    return S_OK;
}

void WebContentHost::SetSurfaceOpacity(float opacity) {
    surfaceOpacity_ = opacity;
    if (containerVisual_) {
        SetVisualOpacitySafe(containerVisual_.Get(), transitionMasked_ ? 0.0f : opacity);
        ApplyDensityCompensation();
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
    hasPendingOpenLayout_ = false;
    pendingPayload_ = {};
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    ResetViewportSyncState();
    contentReady_ = false;
    domReady_ = false;
    paintedReady_ = false;
    previewVerified_ = false;
    hasVisualProxy_ = false;
    pendingReveal_ = false;
    transitionMasked_ = false;
    minimapCapturePending_ = false;
    hasPublishedMinimap_ = false;
    minimapPreviewStream_.Reset();
    ++minimapPreviewSerial_;
    ++navSerial_;
    pendingNavSerial_ = 0;
    HideSurface();

    pendingHtmlUtf8_.clear();
    pendingHtmlUtf8_.shrink_to_fit();
    pendingNavUrl_.clear();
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
    if (webview_ && hasNavStartingToken_) {
        webview_->remove_NavigationStarting(navStartingToken_);
        hasNavStartingToken_ = false;
    }
    if (webview_ && hasNewWindowToken_) {
        webview_->remove_NewWindowRequested(newWindowToken_);
        hasNewWindowToken_ = false;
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
    transitionMasked_ = false;
    pendingNavSerial_ = 0;
}

void WebContentHost::ResetStateInternal(bool releaseEnvironment) {
    ++initEpoch_;
    ++minimapPreviewSerial_;
    ++navSerial_;
    KillRetentionTimer();
    KillViewportSettleTimer();
    KillRevealFallbackTimer();
    ResetControllerState();
    if (releaseEnvironment) {
        environment_.Reset();
    }
    hasPendingPresentation_ = false;
    hasPendingOpenLayout_ = false;
    pendingPayload_ = {};
    hasVisualProxy_ = false;

    if (containerVisual_) {
        containerVisual_->RemoveAllVisuals();
    }
    webviewVisual_.Reset();
    scaleTransform_.Reset();
    containerVisual_.Reset();

    contentW_ = 0.0f;
    contentH_ = 0.0f;
    containerLayerW_ = 0;
    containerLayerH_ = 0;
    ready_ = false;
    surfaceActive_ = false;
    surfaceOpacity_ = 1.0f;
    contentReady_ = false;
    pendingReveal_ = false;
    transitionMasked_ = false;
    pendingNavSerial_ = 0;
    minimapCapturePending_ = false;
    hasPublishedMinimap_ = false;
    minimapPreviewStream_.Reset();
    pendingHtmlUtf8_.clear();
    pendingHtmlUtf8_.shrink_to_fit();
    pendingNavUrl_.clear();
    ResetViewportSyncState();
}

void WebContentHost::ReleaseRuntime() {
    ResetStateInternal(/*releaseEnvironment=*/false);
    failed_ = false;
    initializing_ = false;
}

void WebContentHost::Shutdown() {
    if (aliveToken_) {
        aliveToken_->store(false, std::memory_order_release);
    }
    ResetStateInternal(/*releaseEnvironment=*/true);
    failed_ = false;
    initializing_ = false;
    hwnd_ = nullptr;
    dcompDevice_ = nullptr;
}

void WebContentHost::ResetViewportSyncState() {
    committed_ = {};
    inFlight_ = {};
    latestViewport_ = {};
    viewportDirtyWhileLoading_ = false;
    viewHandshakePending_ = false;
    transitionMasked_ = false;
    pendingViewSync_ = false;
    deferredViewSync_ = {};
    viewPresented_ = false;
    ++viewSerial_;
}

void WebContentHost::FlushPendingViewSync() {
    if (!pendingViewSync_ || !surfaceActive_ || viewHandshakePending_) return;
    const ViewportSnapshot next = deferredViewSync_;
    pendingViewSync_ = false;
    if (SUCCEEDED(SyncViewToViewport(
            next.displayZoom, next.displayPanX, next.displayPanY,
            next.galleryH, next.viewportW, next.effViewportH,
            next.totalRotationDeg, next.flipX, next.flipY,
            /*isInteracting=*/false, next.isDragging, next.maxTextureDim))) {
        if (dcompDevice_) {
            dcompDevice_->Commit();
        }
    }
}

bool WebContentHost::IsPanApproachingRoiEdge(
    float displayZoom, float displayPanX, float displayPanY,
    float galleryH, float viewportW, float effViewportH,
    float totalRotationDeg, float edgeRatio) const noexcept {
    if (!committed_.isRoi || committed_.zoom <= 1.0e-5f || committed_.renderScale <= 1.0e-6) {
        return false;
    }

    const float zoomRatio = displayZoom / committed_.zoom;
    const float dxScreen = displayPanX - committed_.panX * zoomRatio;
    const float dyScreen =
        (displayPanY - galleryH * 0.5f) - (committed_.panY - committed_.galleryH * 0.5f) * zoomRatio;

    const float normRot = std::fmod(std::fmod(totalRotationDeg, 360.0f) + 360.0f, 360.0f);
    constexpr float kDegToRad = 0.01745329251994329577f;
    const float rad = normRot * kDegToRad;
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    const float absC = std::fabs(c);
    const float absS = std::fabs(s);

    const float du = dxScreen * c + dyScreen * s;
    const float dv = -dxScreen * s + dyScreen * c;
    const float svgVpW = viewportW * absC + effViewportH * absS;
    const float svgVpH = viewportW * absS + effViewportH * absC;

    const float halfCoverW =
        0.5f * static_cast<float>(static_cast<double>(committed_.boundsW) / committed_.renderScale) * displayZoom;
    const float halfCoverH =
        0.5f * static_cast<float>(static_cast<double>(committed_.boundsH) / committed_.renderScale) * displayZoom;

    const float marginLeft = halfCoverW + du - 0.5f * svgVpW;
    const float marginRight = halfCoverW - du - 0.5f * svgVpW;
    const float marginTop = halfCoverH + dv - 0.5f * svgVpH;
    const float marginBottom = halfCoverH - dv - 0.5f * svgVpH;

    const float trigW = svgVpW * edgeRatio;
    const float trigH = svgVpH * edgeRatio;
    return marginLeft < trigW || marginRight < trigW ||
           marginTop < trigH || marginBottom < trigH;
}

HRESULT WebContentHost::DispatchRasterTransition(const WebViewRasterState& target) {
    if (!webview_ || !controller_) return E_FAIL;

    const bool boundsChanged =
        target.boundsW != committed_.boundsW ||
        target.boundsH != committed_.boundsH;

    inFlight_ = target;
    viewHandshakePending_ = true;
    viewPresented_ = false;

    // Chromium GPU (Viz) commits new viewBox/Bounds frames on its own independent DComp clock.
    // Atomically cover with the pixel-aligned high-res proxy in m_imageA during the ~2-frame
    // re-raster handshake so the user NEVER sees a 1-frame scale/position jump!
    if (hasVisualProxy_ && surfaceOpacity_ > 0.0f && !pendingReveal_) {
        transitionMasked_ = true;
        pendingReveal_ = true;
        SetVisualOpacitySafe(containerVisual_.Get(), 0.0f);
        ApplyDensityCompensation();
        if (hwnd_ && IsWindow(hwnd_)) {
            SendMessageW(hwnd_, kProxyStateMessage, 1, 0);
        }
        if (dcompDevice_) {
            dcompDevice_->Commit();
        }
    }

    if (boundsChanged) {
        ApplyLayoutForBounds(inFlight_.boundsW, inFlight_.boundsH);
    }

    ScheduleRevealFallbackTimer(kViewSyncFallbackMs);

    uint32_t serial = ++viewSerial_;
    if (serial == 0) serial = ++viewSerial_;

    wchar_t script[384];
    if (inFlight_.isRoi) {
        swprintf_s(script,
                   L"if(window.__qvApplyRoi)window.__qvApplyRoi(%.12g,%.12g,%.12g,%.12g,%u,%u,%u);",
                   inFlight_.vbX,
                   inFlight_.vbY,
                   inFlight_.vbW,
                   inFlight_.vbH,
                   inFlight_.boundsW, inFlight_.boundsH, serial);
    } else {
        swprintf_s(script,
                   L"if(window.__qvApplyFullDoc)window.__qvApplyFullDoc(%u,%u,%u);",
                   inFlight_.boundsW, inFlight_.boundsH, serial);
    }

    auto alive = aliveToken_;
    HRESULT hr = webview_->ExecuteScript(
        script,
        Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
            [this, alive, serial](HRESULT errorCode, LPCWSTR /*result*/) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                if (FAILED(errorCode) && surfaceActive_ && viewHandshakePending_ && serial == viewSerial_) {
                    OnViewReadyCallback(serial);
                }
                return S_OK;
            }).Get());
    if (FAILED(hr) && surfaceActive_ && viewHandshakePending_ && serial == viewSerial_) {
        OnViewReadyCallback(serial);
    }
    return hr;
}

HRESULT WebContentHost::OnViewportChanged(
    float displayZoom, float displayPanX, float displayPanY,
    float galleryH, float viewportW, float effViewportH,
    float totalRotationDeg, float flipX, float flipY,
    bool deferForContinuousZoom, bool isDragging,
    UINT maxTextureDim) {
    (void)deferForContinuousZoom;
    if (maxTextureDim >= 256) maxTextureDim_ = maxTextureDim;

    const bool unchanged =
        latestViewport_.valid &&
        std::fabs(displayZoom - latestViewport_.displayZoom) <= (std::max)(1.0e-4f, latestViewport_.displayZoom * 1.0e-4f) &&
        std::fabs(displayPanX - latestViewport_.displayPanX) <= 0.25f &&
        std::fabs(displayPanY - latestViewport_.displayPanY) <= 0.25f &&
        std::fabs(galleryH - latestViewport_.galleryH) <= 0.5f &&
        std::fabs(viewportW - latestViewport_.viewportW) <= 0.5f &&
        std::fabs(effViewportH - latestViewport_.effViewportH) <= 0.5f &&
        std::fabs(totalRotationDeg - latestViewport_.totalRotationDeg) <= 0.1f &&
        (flipX < 0.0f) == (latestViewport_.flipX < 0.0f) &&
        (flipY < 0.0f) == (latestViewport_.flipY < 0.0f);

    latestViewport_ = {
        true,
        displayZoom, displayPanX, displayPanY,
        galleryH, viewportW, effViewportH,
        totalRotationDeg, flipX, flipY,
        isDragging, maxTextureDim_
    };

    if (!IsReady() || !surfaceActive_ || contentW_ <= 0.0f || contentH_ <= 0.0f) {
        viewportDirtyWhileLoading_ = true;
        return S_OK;
    }
    if (!domReady_ || !paintedReady_) {
        viewportDirtyWhileLoading_ = true;
        return S_OK;
    }

    // Ignore redundant SyncDCompState calls with identical viewport state (e.g. IDT_INTERACTION
    // ending at 150ms or repaint ticks) so they never preempt or reset the 280ms settle timer.
    if (unchanged) {
        return S_OK;
    }

    if (isDragging) {
        ScheduleViewportSettleTimer(kViewportSettleMs);
        if (committed_.isRoi &&
            IsPanApproachingRoiEdge(displayZoom, displayPanX, displayPanY,
                                    galleryH, viewportW, effViewportH,
                                    totalRotationDeg, /*edgeRatio=*/0.04f)) {
            return SyncViewToViewport(
                displayZoom, displayPanX, displayPanY,
                galleryH, viewportW, effViewportH,
                totalRotationDeg, flipX, flipY,
                /*isInteracting=*/false, /*isDragging=*/true, maxTextureDim_);
        }
        return S_OK;
    }

    // Unified 280ms settle debounce: keeps all zooming & panning 100% uninterrupted on DComp
    // at 120fps and performs a single clean, zero-jump ROI sharpen once motion truly rests.
    ScheduleViewportSettleTimer(kViewportSettleMs);
    return S_OK;
}

HRESULT WebContentHost::SyncViewToViewport(
    float displayZoom, float displayPanX, float displayPanY,
    float galleryH, float viewportW, float effViewportH,
    float totalRotationDeg, float flipX, float flipY,
    bool isInteracting, bool isDragging, UINT maxTextureDim) {
    if (!controller_ || contentW_ <= 0.0f || contentH_ <= 0.0f) return E_FAIL;
    if (maxTextureDim >= 256) maxTextureDim_ = maxTextureDim;

    if (!domReady_ || !paintedReady_) {
        return S_OK;
    }

    // Single-Flight Coalescing: never stack overlapping ExecuteScript calls.
    if (viewHandshakePending_) {
        pendingViewSync_ = true;
        deferredViewSync_ = {
            true,
            displayZoom, displayPanX, displayPanY,
            galleryH, viewportW, effViewportH,
            totalRotationDeg, flipX, flipY,
            isDragging, maxTextureDim_
        };
        return S_OK;
    }

    if (isInteracting && !isDragging) {
        ScheduleViewportSettleTimer(kViewportSettleMs);
        return S_OK;
    }

    const SvgRoiProjection proj = ComputeSvgRoiProjection(
        contentW_, contentH_,
        displayZoom, displayPanX, displayPanY, galleryH,
        viewportW, effViewportH,
        totalRotationDeg, flipX, flipY,
        maxTextureDim_, committed_.isRoi);

    if (!proj.useRoi) {
        uint32_t targetW = committed_.boundsW;
        uint32_t targetH = committed_.boundsH;
        ComputeFullDocBounds(contentW_, contentH_, displayZoom,
                             maxTextureDim_, /*isInitialOpen=*/false, targetW, targetH);

        if (committed_.isRoi) {
            WebViewRasterState target{};
            target.isRoi = false;
            target.boundsW = targetW;
            target.boundsH = targetH;
            return DispatchRasterTransition(target);
        }

        if (isDragging) {
            return S_OK;
        }

        const bool needGrow =
            (targetW >= committed_.boundsW + kBoundsGrowMinDeltaPx &&
             static_cast<float>(targetW) >= static_cast<float>(committed_.boundsW) * kBoundsGrowRatio) ||
            (targetH >= committed_.boundsH + kBoundsGrowMinDeltaPx &&
             static_cast<float>(targetH) >= static_cast<float>(committed_.boundsH) * kBoundsGrowRatio);
        const bool needShrink =
            (committed_.boundsW >= targetW + kBoundsShrinkMinDeltaPx &&
             static_cast<float>(committed_.boundsW) >= static_cast<float>(targetW) * kBoundsShrinkRatio) ||
            (committed_.boundsH >= targetH + kBoundsShrinkMinDeltaPx &&
             static_cast<float>(committed_.boundsH) >= static_cast<float>(targetH) * kBoundsShrinkRatio);

        if (needGrow || needShrink) {
            WebViewRasterState target{};
            target.isRoi = false;
            target.boundsW = targetW;
            target.boundsH = targetH;
            return DispatchRasterTransition(target);
        }
        return S_OK;
    }

    if (committed_.isRoi) {
        const bool transformOrBoundsChanged =
            proj.boundsW != committed_.boundsW ||
            proj.boundsH != committed_.boundsH ||
            std::fabs(totalRotationDeg - committed_.rotDeg) > 0.5f ||
            (flipX < 0.0f) != (committed_.flipX < 0.0f) ||
            (flipY < 0.0f) != (committed_.flipY < 0.0f) ||
            std::fabs(viewportW - committed_.viewportW) > 2.0f ||
            std::fabs(effViewportH - committed_.effViewportH) > 2.0f;

        if (!transformOrBoundsChanged && committed_.zoom > 1.0e-5f) {
            const float edgeTrigger = isDragging ? 0.04f : 0.06f;
            const bool edgeReached = IsPanApproachingRoiEdge(
                displayZoom, displayPanX, displayPanY,
                galleryH, viewportW, effViewportH,
                totalRotationDeg, edgeTrigger);

            if (!edgeReached) {
                if (isDragging) {
                    return S_OK;
                }
                // Avoid re-raster flicker on minor zoom/pan adjustments easily absorbed by DComp.
                const double scaleRelDiff =
                    std::fabs(proj.renderScale - committed_.renderScale) /
                    (std::max)(1.0e-6, committed_.renderScale);
                const float zoomRatio = displayZoom / committed_.zoom;
                const float dx = displayPanX - committed_.panX * zoomRatio;
                const float dy =
                    (displayPanY - galleryH * 0.5f) - (committed_.panY - committed_.galleryH * 0.5f) * zoomRatio;
                const float panResetThresh = (std::min)(140.0f, (std::min)(viewportW, effViewportH) * 0.14f);
                const bool panMovedFar = std::fabs(dx) > panResetThresh || std::fabs(dy) > panResetThresh;

                if (scaleRelDiff < 0.12 && !panMovedFar) {
                    return S_OK;
                }
            }
        }
    }

    WebViewRasterState target{};
    target.isRoi = true;
    target.boundsW = proj.boundsW;
    target.boundsH = proj.boundsH;
    target.renderScale = proj.renderScale;
    target.cxOffset = proj.cxOffset;
    target.cyOffset = proj.cyOffset;
    target.vbX = proj.vbX;
    target.vbY = proj.vbY;
    target.vbW = proj.vbW;
    target.vbH = proj.vbH;
    target.tileScreenW = proj.tileScreenW;
    target.tileScreenH = proj.tileScreenH;
    target.capScale = proj.capScale;
    target.zoom = displayZoom;
    target.panX = displayPanX;
    target.panY = displayPanY;
    target.galleryH = galleryH;
    target.viewportW = viewportW;
    target.effViewportH = effViewportH;
    target.rotDeg = totalRotationDeg;
    target.flipX = flipX;
    target.flipY = flipY;

    return DispatchRasterTransition(target);
}

} // namespace QuickView
