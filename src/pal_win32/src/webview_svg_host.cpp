#include "qv_pal/webview_svg_host.h"
#include "qv_pal/platform.h"
#include "pal_internal.h"
#include "qv_core/str_util.h"
#include <windows.h>
#include <objbase.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/implements.h>
#include "WebView2.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace qv::pal {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::ClassicCom;

void EnsureStaComInitialized() noexcept {
    using PFN_CoInitializeEx = HRESULT(WINAPI*)(LPVOID, DWORD);
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (HMODULE ole = detail::LoadSysDll(L"ole32.dll")) {
            auto fn = reinterpret_cast<PFN_CoInitializeEx>(
                reinterpret_cast<void*>(::GetProcAddress(ole, "CoInitializeEx")));
            if (fn) (void)fn(nullptr, COINIT_APARTMENTTHREADED);
        }
    });
}

LPWSTR AllocCoStringDynamic(const wchar_t* s) noexcept {
    using PFN_CoTaskMemAlloc = LPVOID(WINAPI*)(SIZE_T);
    static PFN_CoTaskMemAlloc s_alloc = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (HMODULE ole = detail::LoadSysDll(L"ole32.dll")) {
            s_alloc = reinterpret_cast<PFN_CoTaskMemAlloc>(
                reinterpret_cast<void*>(::GetProcAddress(ole, "CoTaskMemAlloc")));
        }
    });
    if (!s || !s_alloc) return nullptr;
    const size_t bytes = (::wcslen(s) + 1u) * sizeof(wchar_t);
    auto* buf = static_cast<wchar_t*>(s_alloc(bytes));
    if (buf) std::memcpy(buf, s, bytes);
    return buf;
}

void FreeCoMemDynamic(void* p) noexcept {
    if (!p) return;
    using PFN_CoTaskMemFree = void(WINAPI*)(LPVOID);
    static PFN_CoTaskMemFree s_free = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (HMODULE ole = detail::LoadSysDll(L"ole32.dll")) {
            s_free = reinterpret_cast<PFN_CoTaskMemFree>(
                reinterpret_cast<void*>(::GetProcAddress(ole, "CoTaskMemFree")));
        }
    });
    if (s_free) s_free(p);
}

class LeanWebViewEnvOptions final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          ICoreWebView2EnvironmentOptions,
                          ICoreWebView2EnvironmentOptions5,
                          ICoreWebView2EnvironmentOptions6> {
public:
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* v) override { if (!v) return E_POINTER; *v = AllocCoStringDynamic(args_); return *v ? S_OK : E_OUTOFMEMORY; }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* v) override { if (!v) return E_POINTER; *v = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* v) override { if (!v) return E_POINTER; *v = AllocCoStringDynamic(L"131.0.2903.40"); return *v ? S_OK : E_OUTOFMEMORY; }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* a) override { if (!a) return E_POINTER; *a = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_EnableTrackingPrevention(BOOL* v) override { if (!v) return E_POINTER; *v = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_EnableTrackingPrevention(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_AreBrowserExtensionsEnabled(BOOL* v) override { if (!v) return E_POINTER; *v = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AreBrowserExtensionsEnabled(BOOL) override { return S_OK; }

private:
    static constexpr const wchar_t* args_ =
        L"--no-first-run --disable-background-networking --disable-component-update "
        L"--disable-domain-reliability --disable-sync --disable-default-apps "
        L"--disable-features=msWebOOUI,msPdfOOUI,Translate,OptimizationHints,MediaRouter";
};

std::string BuildSvgHostHtml(std::string_view utf8_svg, float cw, float ch) {
    static constexpr std::string_view kHead =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>"
        "html,body,#qv-roi-stage{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:transparent;}"
        "#qv-roi-stage>svg{width:100%!important;height:100%!important;max-width:none!important;"
        "max-height:none!important;margin:0!important;display:block!important;}"
        "</style></head><body><div id=\"qv-roi-stage\">";
    char init_js[1600]{};
    const int n = std::snprintf(
        init_js, sizeof(init_js),
        "</div><script>(function(){var cw=%.9g,ch=%.9g,st=document.getElementById('qv-roi-stage'),"
        "svg=st?st.querySelector('svg'):document.querySelector('svg'),orig=[0,0,cw,ch],origPar='';"
        "if(svg){origPar=svg.getAttribute('preserveAspectRatio')||'';var vb=svg.getAttribute('viewBox');"
        "if(vb){var p=vb.trim().split(/[\\s,]+/).map(Number);if(p.length===4&&p[2]>0&&p[3]>0)orig=p;}"
        "else{svg.setAttribute('viewBox','0 0 '+cw+' '+ch);}}"
        "window.__qvSetNormRoi=function(l,t,r,b){if(!svg)return;svg.setAttribute('preserveAspectRatio','none');"
        "svg.setAttribute('viewBox',(orig[0]+l*orig[2])+' '+(orig[1]+t*orig[3])+' '+((r-l)*orig[2])+' '+((b-t)*orig[3]));"
        "requestAnimationFrame(function(){requestAnimationFrame(function(){"
        "if(window.chrome&&window.chrome.webview)window.chrome.webview.postMessage('RoiPainted');});});};"
        "window.__qvResetRoi=function(){if(!svg)return;"
        "if(origPar)svg.setAttribute('preserveAspectRatio',origPar);else svg.removeAttribute('preserveAspectRatio');"
        "svg.setAttribute('viewBox',orig[0]+' '+orig[1]+' '+orig[2]+' '+orig[3]);"
        "requestAnimationFrame(function(){requestAnimationFrame(function(){"
        "if(window.chrome&&window.chrome.webview)window.chrome.webview.postMessage('SvgPainted');});});};"
        "requestAnimationFrame(function(){requestAnimationFrame(function(){"
        "if(window.chrome&&window.chrome.webview)window.chrome.webview.postMessage('SvgPainted');});});})();</script></body></html>",
        static_cast<double>(std::max(1.0f, cw)), static_cast<double>(std::max(1.0f, ch)));
    std::string html;
    html.reserve(kHead.size() + utf8_svg.size() + static_cast<size_t>(std::max(0, n)));
    html.append(kHead);
    html.append(utf8_svg);
    if (n > 0) html.append(init_js, static_cast<size_t>(n));
    return html;
}

class Win32WebViewSvgHost final : public IWebViewSvgHost {
public:
    ~Win32WebViewSvgHost() override { Shutdown(); }

    bool PresentSvg(void* native_hwnd,
                    void* dcomp_visual,
                    const WebViewSvgDocument& doc,
                    uint64_t generation_id,
                    uint32_t viewport_w,
                    uint32_t viewport_h,
                    uint32_t max_texture_dim,
                    WebViewSurfaceReadyFn on_ready,
                    WebViewFailedFn on_failed,
                    void* callback_ctx) override {
        if (!native_hwnd || !dcomp_visual || doc.utf8_svg.empty()) return false;
        hwnd_ = static_cast<HWND>(native_hwnd);
        dcomp_visual_ = static_cast<IUnknown*>(dcomp_visual);
        active_doc_ = doc;
        active_gen_ = generation_id;
        on_ready_ = on_ready;
        on_failed_ = on_failed;
        cb_ctx_ = callback_ctx;
        inactive_deadline_ms_ = 0;
        active_ = true;

        const auto init_sz = ComputeWebViewInitialSurfaceSize(
            doc.intrinsic_w, doc.intrinsic_h, doc.heavy_filter_count,
            viewport_w, viewport_h, max_texture_dim);
        base_bounds_w_ = init_sz.width;
        base_bounds_h_ = init_sz.height;
        bounds_w_ = base_bounds_w_;
        bounds_h_ = base_bounds_h_;
        in_roi_ = false;
        pending_surface_ = WebViewSvgSurfaceInfo{bounds_w_, bounds_h_, false, {0.0f, 0.0f, 1.0f, 1.0f}};

        if (webview_ && controller_ && comp_controller_) {
            ++hot_reuse_count_;
            AttachVisualAndShow();
            NavigateCurrentDoc();
            return true;
        }
        return BeginInitAsync();
    }

    bool UpdateViewportRoiNorm(const float norm_rect[4],
                               uint32_t dst_w, uint32_t dst_h,
                               uint32_t max_texture_dim) override {
        if (!active_ || !webview_ || !controller_ || !norm_rect || dst_w == 0 || dst_h == 0) return false;
        const auto cap = ComputeWebViewSurfaceCap(active_doc_.heavy_filter_count);
        if (!cap.allow_viewbox_roi) return false;

        const uint32_t limit = std::min(cap.max_axis_px, std::max(256u, max_texture_dim));
        uint32_t bw = dst_w, bh = dst_h;
        if (bw > limit || bh > limit) {
            const float s = std::min(static_cast<float>(limit) / static_cast<float>(bw),
                                     static_cast<float>(limit) / static_cast<float>(bh));
            bw = std::max(16u, static_cast<uint32_t>(std::lround(static_cast<float>(bw) * s)));
            bh = std::max(16u, static_cast<uint32_t>(std::lround(static_cast<float>(bh) * s)));
        }
        in_roi_ = true;
        bounds_w_ = bw;
        bounds_h_ = bh;
        pending_surface_ = WebViewSvgSurfaceInfo{
            bw, bh, true, {norm_rect[0], norm_rect[1], norm_rect[2], norm_rect[3]}
        };
        ApplyLockedBounds();
        char js[192]{};
        std::snprintf(js, sizeof(js), "window.__qvSetNormRoi&&window.__qvSetNormRoi(%.9g,%.9g,%.9g,%.9g);",
                      static_cast<double>(norm_rect[0]), static_cast<double>(norm_rect[1]),
                      static_cast<double>(norm_rect[2]), static_cast<double>(norm_rect[3]));
        const std::u16string wjs = Utf8ToUtf16(js);
        webview_->ExecuteScript(reinterpret_cast<const wchar_t*>(wjs.c_str()), nullptr);
        return true;
    }

    bool ResetViewportRoi() override {
        if (!active_ || !webview_ || !controller_ || !in_roi_) return false;
        in_roi_ = false;
        bounds_w_ = base_bounds_w_;
        bounds_h_ = base_bounds_h_;
        pending_surface_ = WebViewSvgSurfaceInfo{bounds_w_, bounds_h_, false, {0.0f, 0.0f, 1.0f, 1.0f}};
        ApplyLockedBounds();
        webview_->ExecuteScript(L"window.__qvResetRoi&&window.__qvResetRoi();", nullptr);
        return true;
    }

    void Deactivate() noexcept override {
        active_ = false;
        ++active_gen_;
        in_roi_ = false;
        if (controller_) (void)controller_->put_IsVisible(FALSE);
        if (comp_controller_) (void)comp_controller_->put_RootVisualTarget(nullptr);
    }

    void NotifyInactive(bool directory_has_other_web_files, uint64_t now_ms) noexcept override {
        Deactivate();
        const uint32_t ttl = directory_has_other_web_files ? kWarmTtlMs : kColdTtlMs;
        inactive_deadline_ms_ = now_ms + ttl;
    }

    void TickRetention(uint64_t now_ms) noexcept override {
        if (inactive_deadline_ms_ != 0 && now_ms >= inactive_deadline_ms_) {
            Shutdown();
        }
    }

    bool IsRuntimeAlive() const noexcept override { return webview_ != nullptr; }
    uint64_t HotReuseCount() const noexcept override { return hot_reuse_count_; }

    void Shutdown() noexcept override {
        active_ = false;
        ++active_gen_;
        alive_->store(false, std::memory_order_release);
        alive_ = std::make_shared<std::atomic<bool>>(true);
        if (comp_controller_) (void)comp_controller_->put_RootVisualTarget(nullptr);
        if (controller_) (void)controller_->Close();
        webview_.Reset();
        controller3_.Reset();
        controller2_.Reset();
        controller_.Reset();
        comp_controller_.Reset();
        env_.Reset();
        dcomp_visual_ = nullptr;
        initializing_ = false;
        in_roi_ = false;
        inactive_deadline_ms_ = 0;
    }

private:
    void ApplyLockedBounds() noexcept {
        if (controller2_) {
            (void)controller2_->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{0, 0, 0, 0});
        }
        if (controller3_) {
            (void)controller3_->put_ShouldDetectMonitorScaleChanges(FALSE);
            (void)controller3_->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE);
            (void)controller3_->put_RasterizationScale(1.0);
        }
        if (controller_) {
            RECT rc{0, 0, static_cast<LONG>(bounds_w_), static_cast<LONG>(bounds_h_)};
            (void)controller_->put_Bounds(rc);
        }
    }

    void AttachVisualAndShow() noexcept {
        if (comp_controller_ && dcomp_visual_) {
            (void)comp_controller_->put_RootVisualTarget(dcomp_visual_);
        }
        ApplyLockedBounds();
        if (controller_) {
            (void)controller_->put_IsVisible(TRUE);
        }
    }

    bool BeginInitAsync() {
        if (initializing_) return true;
        EnsureStaComInitialized();
        initializing_ = true;
        auto opts_impl = Make<LeanWebViewEnvOptions>();
        ComPtr<ICoreWebView2EnvironmentOptions> opts;
        if (opts_impl) opts_impl.As(&opts);

        wchar_t local_app[MAX_PATH]{};
        std::wstring udf = L"QuickView7_WV2";
        if (::GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH) > 0) {
            udf = std::wstring(local_app) + L"\\QuickView7\\WebView2";
        }
        auto alive = alive_;
        HRESULT hr = ::CreateCoreWebView2EnvironmentWithOptions(
            nullptr, udf.c_str(), opts.Get(),
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [this, alive](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                    if (!alive->load(std::memory_order_acquire)) return S_OK;
                    if (FAILED(res) || !env) {
                        initializing_ = false;
                        if (active_ && on_failed_) on_failed_(cb_ctx_, active_gen_);
                        return S_OK;
                    }
                    env_ = env;
                    ComPtr<ICoreWebView2Environment3> env3;
                    if (FAILED(env_.As(&env3)) || !env3) {
                        initializing_ = false;
                        if (active_ && on_failed_) on_failed_(cb_ctx_, active_gen_);
                        return S_OK;
                    }
                    env3->CreateCoreWebView2CompositionController(
                        hwnd_,
                        Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                            [this, alive](HRESULT cr, ICoreWebView2CompositionController* comp) -> HRESULT {
                                if (!alive->load(std::memory_order_acquire)) return S_OK;
                                initializing_ = false;
                                if (FAILED(cr) || !comp) {
                                    if (active_ && on_failed_) on_failed_(cb_ctx_, active_gen_);
                                    return S_OK;
                                }
                                comp_controller_ = comp;
                                comp_controller_.As(&controller_);
                                if (controller_) {
                                    controller_.As(&controller2_);
                                    controller_.As(&controller3_);
                                    controller_->get_CoreWebView2(&webview_);
                                }
                                ConfigureSandboxAndCallbacks();
                                if (active_ && dcomp_visual_) {
                                    AttachVisualAndShow();
                                    NavigateCurrentDoc();
                                } else {
                                    Deactivate();
                                }
                                return S_OK;
                            }).Get());
                    return S_OK;
                }).Get());
        if (FAILED(hr)) {
            initializing_ = false;
            return false;
        }
        return true;
    }

    void ConfigureSandboxAndCallbacks() {
        if (!webview_) return;
        auto alive = alive_;
        webview_->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        EventRegistrationToken tok{};
        webview_->add_WebResourceRequested(
            Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                [this, alive](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                    if (!alive->load(std::memory_order_acquire) || !args || !env_) return S_OK;
                    ComPtr<ICoreWebView2WebResourceRequest> req;
                    if (FAILED(args->get_Request(&req)) || !req) return S_OK;
                    LPWSTR raw_uri = nullptr;
                    if (FAILED(req->get_Uri(&raw_uri)) || !raw_uri) return S_OK;
                    const std::string uri_utf8 = Utf16ToUtf8(std::u16string_view(
                        reinterpret_cast<const char16_t*>(raw_uri), ::wcslen(raw_uri)));
                    FreeCoMemDynamic(raw_uri);

                    if (!IsWebViewUriAllowed(uri_utf8, active_doc_url_)) {
                        ComPtr<ICoreWebView2WebResourceResponse> resp;
                        if (SUCCEEDED(env_->CreateWebResourceResponse(nullptr, 403, L"Blocked", L"", &resp)) && resp) {
                            args->put_Response(resp.Get());
                        }
                    }
                    return S_OK;
                }).Get(), &tok);

        webview_->add_NewWindowRequested(
            Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                    if (args) args->put_Handled(TRUE);
                    return S_OK;
                }).Get(), &tok);

        webview_->add_WebMessageReceived(
            Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [this, alive](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                    if (!alive->load(std::memory_order_acquire) || !active_) return S_OK;
                    bool is_roi = false;
                    if (args) {
                        LPWSTR raw_msg = nullptr;
                        if (SUCCEEDED(args->TryGetWebMessageAsString(&raw_msg)) && raw_msg) {
                            is_roi = (::wcscmp(raw_msg, L"RoiPainted") == 0);
                            FreeCoMemDynamic(raw_msg);
                        }
                    }
                    WebViewSvgSurfaceInfo info = pending_surface_;
                    info.is_roi = is_roi && pending_surface_.is_roi;
                    if (!info.is_roi) {
                        info.roi_norm[0] = 0.0f; info.roi_norm[1] = 0.0f;
                        info.roi_norm[2] = 1.0f; info.roi_norm[3] = 1.0f;
                    }
                    if (on_ready_) on_ready_(cb_ctx_, active_gen_, info);
                    return S_OK;
                }).Get(), &tok);
    }

    void NavigateCurrentDoc() {
        if (!webview_ || !active_) return;
        ApplyLockedBounds();
        ++doc_serial_;
        char url[96]{};
        std::snprintf(url, sizeof(url), "https://quickview.invalid/svg/%llu",
                      static_cast<unsigned long long>(doc_serial_));
        active_doc_url_ = url;
        const std::string html = BuildSvgHostHtml(
            active_doc_.utf8_svg, active_doc_.intrinsic_w, active_doc_.intrinsic_h);
        const std::u16string whtml = Utf8ToUtf16(html);
        webview_->NavigateToString(reinterpret_cast<const wchar_t*>(whtml.c_str()));
    }

    HWND hwnd_ = nullptr;
    IUnknown* dcomp_visual_ = nullptr;
    ComPtr<ICoreWebView2Environment> env_;
    ComPtr<ICoreWebView2CompositionController> comp_controller_;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2Controller2> controller2_;
    ComPtr<ICoreWebView2Controller3> controller3_;
    ComPtr<ICoreWebView2> webview_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    WebViewSvgDocument active_doc_{};
    std::string active_doc_url_;
    uint64_t active_gen_ = 0;
    uint64_t doc_serial_ = 0;
    uint64_t hot_reuse_count_ = 0;
    uint64_t inactive_deadline_ms_ = 0;
    uint32_t base_bounds_w_ = 512;
    uint32_t base_bounds_h_ = 512;
    uint32_t bounds_w_ = 512;
    uint32_t bounds_h_ = 512;
    bool active_ = false;
    bool initializing_ = false;
    bool in_roi_ = false;
    WebViewSvgSurfaceInfo pending_surface_{};

    WebViewSurfaceReadyFn on_ready_ = nullptr;
    WebViewFailedFn on_failed_ = nullptr;
    void* cb_ctx_ = nullptr;
};

} // namespace

std::unique_ptr<IWebViewSvgHost> CreateWin32WebViewSvgHost() {
    return std::make_unique<Win32WebViewSvgHost>();
}

} // namespace qv::pal
