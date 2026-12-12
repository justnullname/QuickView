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

void CloseCompositionController(ICoreWebView2CompositionController* comp) noexcept {
    if (!comp) return;
    (void)comp->put_RootVisualTarget(nullptr);
    ComPtr<ICoreWebView2Controller> ctrl;
    if (SUCCEEDED(comp->QueryInterface(IID_PPV_ARGS(&ctrl))) && ctrl) {
        (void)ctrl->Close();
    }
}

struct Ole32Api {
    HRESULT(WINAPI* CoInitializeEx)(LPVOID, DWORD) = nullptr;
    void(WINAPI* CoUninitialize)() = nullptr;
    LPVOID(WINAPI* CoTaskMemAlloc)(SIZE_T) = nullptr;
    void(WINAPI* CoTaskMemFree)(LPVOID) = nullptr;
};

const Ole32Api& GetOle32Api() noexcept {
    static Ole32Api s_api{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (HMODULE ole = detail::LoadSysDll(L"ole32.dll")) {
            auto load = [ole]<class T>(T& dst, const char* name) {
                dst = reinterpret_cast<T>(reinterpret_cast<void*>(::GetProcAddress(ole, name)));
            };
            load(s_api.CoInitializeEx, "CoInitializeEx");
            load(s_api.CoUninitialize, "CoUninitialize");
            load(s_api.CoTaskMemAlloc, "CoTaskMemAlloc");
            load(s_api.CoTaskMemFree, "CoTaskMemFree");
        }
    });
    return s_api;
}

LPWSTR AllocCoStringDynamic(const wchar_t* s) noexcept {
    const auto& ole = GetOle32Api();
    if (!s || !ole.CoTaskMemAlloc) return nullptr;
    const size_t bytes = (::wcslen(s) + 1u) * sizeof(wchar_t);
    auto* buf = static_cast<wchar_t*>(ole.CoTaskMemAlloc(bytes));
    if (buf) std::memcpy(buf, s, bytes);
    return buf;
}

void FreeCoMemDynamic(void* p) noexcept {
    if (!p) return;
    if (const auto& ole = GetOle32Api(); ole.CoTaskMemFree) ole.CoTaskMemFree(p);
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

uint64_t ParseU64Ascii(const wchar_t* s, const wchar_t** end_out = nullptr) noexcept {
    uint64_t v = 0;
    while (s && *s >= L'0' && *s <= L'9') {
        v = v * 10ull + static_cast<uint64_t>(*s - L'0');
        ++s;
    }
    if (end_out) *end_out = s;
    return v;
}

void WriteOptionalProbeLine(const wchar_t* msg, uint32_t bw, uint32_t bh, bool is_track_b) noexcept {
    wchar_t probe_path[MAX_PATH]{};
    if (::GetEnvironmentVariableW(L"QV7_WEBVIEW_PROBE_FILE", probe_path, MAX_PATH) == 0 || !msg) return;
    HANDLE hf = ::CreateFileW(probe_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;
    const std::string m_utf8 = Utf16ToUtf8(std::u16string_view(
        reinterpret_cast<const char16_t*>(msg), ::wcslen(msg)));
    char line[320]{};
    const int n = std::snprintf(line, sizeof(line), "%s bounds=%ux%u track=%c\r\n",
                                m_utf8.c_str(), bw, bh, is_track_b ? 'B' : 'A');
    if (n > 0) {
        DWORD wr = 0;
        (void)::WriteFile(hf, line, static_cast<DWORD>(n), &wr, nullptr);
    }
    ::CloseHandle(hf);
}

std::string BuildSvgHostHtml(std::string_view utf8_svg, float cw, float ch, bool stretch_fill) {
    static constexpr std::string_view kHead =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>"
        "html,body,#qv-roi-stage{margin:0;padding:0;width:100vw;height:100vh;overflow:hidden;background:transparent;}"
        "#qv-roi-stage>svg{width:100vw!important;height:100vh!important;max-width:none!important;"
        "max-height:none!important;margin:0!important;display:block!important;}"
        "</style></head><body><div id=\"qv-roi-stage\">";
    char init_js[2048]{};
    const char* default_par = stretch_fill ? "none" : "xMidYMid meet";
    const int n = std::snprintf(
        init_js, sizeof(init_js),
        "</div><script>(function(){var cw=%.9g,ch=%.9g,st=document.getElementById('qv-roi-stage'),"
        "svg=st?st.querySelector('svg'):document.querySelector('svg'),orig=[0,0,cw,ch],origPar='%s';"
        "if(svg){var vb=svg.getAttribute('viewBox');"
        "if(vb){var p=vb.trim().split(/[\\s,]+/).map(Number);if(p.length===4&&p[2]>0&&p[3]>0)orig=p;}"
        "else{svg.setAttribute('viewBox','0 0 '+cw+' '+ch);}"
        "svg.removeAttribute('width');svg.removeAttribute('height');"
        "svg.style.setProperty('width','100vw','important');svg.style.setProperty('height','100vh','important');"
        "svg.style.setProperty('max-width','none','important');svg.style.setProperty('max-height','none','important');"
        "svg.setAttribute('preserveAspectRatio',origPar);}"
        "function postPaint(tag){requestAnimationFrame(function(){requestAnimationFrame(function(){"
        "if(!window.chrome||!window.chrome.webview)return;"
        "if(tag==='SvgPainted'&&svg){var r=svg.getBoundingClientRect(),d=window.devicePixelRatio||1;"
        "window.chrome.webview.postMessage('SvgPainted:'+Math.round(r.width*d)+'x'+Math.round(r.height*d)"
        "+'@'+Math.round(window.innerWidth*d)+'x'+Math.round(window.innerHeight*d));}"
        "else{window.chrome.webview.postMessage(tag);}});});}"
        "window.__qvSetNormRoi=function(seq,l,t,r,b){if(!svg)return;svg.setAttribute('preserveAspectRatio','none');"
        "svg.setAttribute('viewBox',(orig[0]+l*orig[2])+' '+(orig[1]+t*orig[3])+' '+((r-l)*orig[2])+' '+((b-t)*orig[3]));"
        "postPaint('RoiPainted:'+seq);};"
        "window.__qvResetRoi=function(seq){if(!svg)return;svg.setAttribute('preserveAspectRatio',origPar);"
        "svg.setAttribute('viewBox',orig[0]+' '+orig[1]+' '+orig[2]+' '+orig[3]);"
        "postPaint('ResetPainted:'+seq);};"
        "postPaint('SvgPainted');})();</script></body></html>",
        static_cast<double>(std::max(1.0f, cw)), static_cast<double>(std::max(1.0f, ch)), default_par);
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

        is_track_b_ = (doc.heavy_filter_count > 0u);
        const auto init_sz = is_track_b_
                                 ? ComputeWebViewInitialSurfaceSize(
                                       doc.intrinsic_w, doc.intrinsic_h, doc.heavy_filter_count,
                                       viewport_w, viewport_h, max_texture_dim)
                                 : ComputeWebViewTrackABounds(viewport_w, viewport_h, max_texture_dim);
        base_bounds_w_ = init_sz.width;
        base_bounds_h_ = init_sz.height;
        bounds_w_ = base_bounds_w_;
        bounds_h_ = base_bounds_h_;
        in_roi_ = false;
        pending_roi_seq_ = 0u;
        pending_surface_ = WebViewSvgSurfaceInfo{bounds_w_, bounds_h_, 0u, 0u, false, {0.0f, 0.0f, 1.0f, 1.0f}};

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
        (void)dst_w;
        (void)dst_h;
        (void)max_texture_dim;
        if (!active_ || !webview_ || !controller_ || !norm_rect) return false;
        const auto cap = ComputeWebViewSurfaceCap(active_doc_.heavy_filter_count);
        if (!cap.allow_viewbox_roi) return false;

        // Keep WebView2 Bounds fixed across zoom/pan ROI updates so Chromium never clears the surface;
        // only update JS viewBox and wait for matching double-rAF RoiPainted:<seq> before committing DComp transform.
        in_roi_ = true;
        const uint64_t seq = ++roi_seq_;
        pending_roi_seq_ = seq;
        pending_surface_ = WebViewSvgSurfaceInfo{
            bounds_w_, bounds_h_, 0u, 0u, true, {norm_rect[0], norm_rect[1], norm_rect[2], norm_rect[3]}
        };
        char js[224]{};
        std::snprintf(js, sizeof(js),
                      "window.__qvSetNormRoi&&window.__qvSetNormRoi(%llu,%.9g,%.9g,%.9g,%.9g);",
                      static_cast<unsigned long long>(seq),
                      static_cast<double>(norm_rect[0]), static_cast<double>(norm_rect[1]),
                      static_cast<double>(norm_rect[2]), static_cast<double>(norm_rect[3]));
        const std::u16string wjs = Utf8ToUtf16(js);
        webview_->ExecuteScript(reinterpret_cast<const wchar_t*>(wjs.c_str()), nullptr);
        return true;
    }

    bool ResetViewportRoi() override {
        if (!active_ || !webview_ || !controller_ || !in_roi_) return false;
        in_roi_ = false;
        const uint64_t seq = ++roi_seq_;
        pending_roi_seq_ = seq;
        pending_surface_ = WebViewSvgSurfaceInfo{bounds_w_, bounds_h_, 0u, 0u, false, {0.0f, 0.0f, 1.0f, 1.0f}};
        char js[128]{};
        std::snprintf(js, sizeof(js), "window.__qvResetRoi&&window.__qvResetRoi(%llu);",
                      static_cast<unsigned long long>(seq));
        const std::u16string wjs = Utf8ToUtf16(js);
        webview_->ExecuteScript(reinterpret_cast<const wchar_t*>(wjs.c_str()), nullptr);
        return true;
    }

    void OnViewportResized(uint32_t viewport_w, uint32_t viewport_h,
                           uint32_t max_texture_dim) noexcept override {
        if (!active_ || is_track_b_ || !webview_ || !controller_ || viewport_w == 0 || viewport_h == 0) return;
        const auto next = ComputeWebViewTrackABounds(viewport_w, viewport_h, max_texture_dim);
        if (next.width == bounds_w_ && next.height == bounds_h_) return;
        base_bounds_w_ = next.width;
        base_bounds_h_ = next.height;
        bounds_w_ = next.width;
        bounds_h_ = next.height;
        ApplyLockedBounds();
        const uint64_t seq = ++roi_seq_;
        pending_roi_seq_ = seq;
        pending_surface_.bounds_w = bounds_w_;
        pending_surface_.bounds_h = bounds_h_;
        char js[224]{};
        if (in_roi_) {
            std::snprintf(js, sizeof(js),
                          "window.__qvSetNormRoi&&window.__qvSetNormRoi(%llu,%.9g,%.9g,%.9g,%.9g);",
                          static_cast<unsigned long long>(seq),
                          static_cast<double>(pending_surface_.roi_norm[0]),
                          static_cast<double>(pending_surface_.roi_norm[1]),
                          static_cast<double>(pending_surface_.roi_norm[2]),
                          static_cast<double>(pending_surface_.roi_norm[3]));
        } else {
            std::snprintf(js, sizeof(js), "window.__qvResetRoi&&window.__qvResetRoi(%llu);",
                          static_cast<unsigned long long>(seq));
        }
        const std::u16string wjs = Utf8ToUtf16(js);
        webview_->ExecuteScript(reinterpret_cast<const wchar_t*>(wjs.c_str()), nullptr);
    }

    void Deactivate() noexcept override {
        active_ = false;
        ++active_gen_;
        in_roi_ = false;
        pending_roi_seq_ = 0u;
        if (controller_) (void)controller_->put_IsVisible(FALSE);
        if (comp_controller_) (void)comp_controller_->put_RootVisualTarget(nullptr);
        if (webview_) (void)webview_->Navigate(L"about:blank");
        dcomp_visual_.Reset();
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
        ResetControllerState();
        dcomp_visual_.Reset();
        initializing_ = false;
        in_roi_ = false;
        inactive_deadline_ms_ = 0;
        if (com_initialized_) {
            if (::GetCurrentThreadId() == com_init_thread_id_) {
                if (const auto& ole = GetOle32Api(); ole.CoUninitialize) ole.CoUninitialize();
            }
            com_initialized_ = false;
            com_init_thread_id_ = 0;
        }
    }

private:
    void ResetControllerState(bool reset_env = true) noexcept {
        if (comp_controller_) CloseCompositionController(comp_controller_.Get());
        else if (controller_) (void)controller_->Close();
        webview_.Reset();
        controller3_.Reset();
        controller2_.Reset();
        controller_.Reset();
        comp_controller_.Reset();
        if (reset_env) env_.Reset();
    }

    void FailInit() noexcept {
        ResetControllerState();
        initializing_ = false;
        if (active_ && on_failed_) on_failed_(cb_ctx_, active_gen_);
    }

    void ApplyLockedBounds() noexcept {
        if (controller2_) (void)controller2_->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{0, 0, 0, 0});
        if (controller3_) {
            (void)controller3_->put_ShouldDetectMonitorScaleChanges(FALSE);
            (void)controller3_->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS);
            (void)controller3_->put_RasterizationScale(1.0);
        }
        if (controller_) {
            RECT rc{0, 0, static_cast<LONG>(bounds_w_), static_cast<LONG>(bounds_h_)};
            (void)controller_->put_Bounds(rc);
        }
    }

    void AttachVisualAndShow() noexcept {
        if (comp_controller_ && dcomp_visual_) (void)comp_controller_->put_RootVisualTarget(dcomp_visual_.Get());
        ApplyLockedBounds();
        if (controller_) (void)controller_->put_IsVisible(TRUE);
    }

    bool BeginInitAsync() {
        if (initializing_) return true;
        if (!com_initialized_) {
            if (const auto& ole = GetOle32Api(); ole.CoInitializeEx) {
                const HRESULT com_hr = ole.CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                if (com_hr == S_OK || com_hr == S_FALSE) {
                    com_initialized_ = true;
                    com_init_thread_id_ = ::GetCurrentThreadId();
                }
            }
        }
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
                    if (FAILED(res) || !env) { FailInit(); return S_OK; }
                    env_ = env;
                    ComPtr<ICoreWebView2Environment3> env3;
                    if (FAILED(env_.As(&env3)) || !env3) { FailInit(); return S_OK; }
                    const HRESULT cchr = env3->CreateCoreWebView2CompositionController(
                        hwnd_,
                        Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                            [this, alive](HRESULT cr, ICoreWebView2CompositionController* comp) -> HRESULT {
                                if (!alive->load(std::memory_order_acquire)) {
                                    CloseCompositionController(comp);
                                    return S_OK;
                                }
                                if (FAILED(cr) || !comp) {
                                    CloseCompositionController(comp);
                                    FailInit();
                                    return S_OK;
                                }
                                ComPtr<ICoreWebView2Controller> ctrl;
                                ComPtr<ICoreWebView2> wv;
                                if (FAILED(comp->QueryInterface(IID_PPV_ARGS(&ctrl))) || !ctrl ||
                                    FAILED(ctrl->get_CoreWebView2(&wv)) || !wv) {
                                    CloseCompositionController(comp);
                                    FailInit();
                                    return S_OK;
                                }
                                initializing_ = false;
                                ResetControllerState(false);
                                comp_controller_ = comp;
                                controller_ = std::move(ctrl);
                                (void)controller_.As(&controller2_);
                                (void)controller_.As(&controller3_);
                                webview_ = std::move(wv);
                                ConfigureSandboxAndCallbacks();
                                if (active_ && dcomp_visual_) {
                                    AttachVisualAndShow();
                                    NavigateCurrentDoc();
                                } else {
                                    Deactivate();
                                }
                                return S_OK;
                            }).Get());
                    if (FAILED(cchr)) FailInit();
                    return S_OK;
                }).Get());
        if (FAILED(hr)) {
            dcomp_visual_.Reset();
            const bool was_active = active_;
            active_ = false;
            ResetControllerState();
            initializing_ = false;
            if (was_active && on_failed_) on_failed_(cb_ctx_, active_gen_);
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
                    if (!alive->load(std::memory_order_acquire) || !active_ || !args) return S_OK;
                    LPWSTR raw_msg = nullptr;
                    if (FAILED(args->TryGetWebMessageAsString(&raw_msg)) || !raw_msg) return S_OK;

                    WriteOptionalProbeLine(raw_msg, bounds_w_, bounds_h_, is_track_b_);
                    bool accept = false;
                    WebViewSvgSurfaceInfo info = pending_surface_;

                    if (::wcsncmp(raw_msg, L"RoiPainted:", 11) == 0) {
                        const uint64_t seq = ParseU64Ascii(raw_msg + 11);
                        if (seq != 0u && seq == pending_roi_seq_) {
                            info.is_roi = pending_surface_.is_roi;
                            accept = true;
                        }
                    } else if (::wcsncmp(raw_msg, L"ResetPainted:", 13) == 0) {
                        const uint64_t seq = ParseU64Ascii(raw_msg + 13);
                        if (seq != 0u && seq == pending_roi_seq_) {
                            info.is_roi = false;
                            info.roi_norm[0] = 0.0f; info.roi_norm[1] = 0.0f;
                            info.roi_norm[2] = 1.0f; info.roi_norm[3] = 1.0f;
                            accept = true;
                        }
                    } else if (::wcsncmp(raw_msg, L"SvgPainted", 10) == 0) {
                        if (raw_msg[10] == L':') {
                            const wchar_t* p = raw_msg + 11;
                            const uint64_t rw = ParseU64Ascii(p, &p);
                            if (p && *p == L'x') {
                                const uint64_t rh = ParseU64Ascii(p + 1);
                                info.rendered_svg_w = static_cast<uint32_t>(rw);
                                info.rendered_svg_h = static_cast<uint32_t>(rh);
                            }
                        }
                        if (pending_roi_seq_ == 0u) {
                            info.is_roi = false;
                            info.roi_norm[0] = 0.0f; info.roi_norm[1] = 0.0f;
                            info.roi_norm[2] = 1.0f; info.roi_norm[3] = 1.0f;
                            accept = true;
                        }
                    }
                    FreeCoMemDynamic(raw_msg);

                    if (accept && on_ready_) on_ready_(cb_ctx_, active_gen_, info);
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
            active_doc_.utf8_svg, active_doc_.intrinsic_w, active_doc_.intrinsic_h, !is_track_b_);
        const std::u16string whtml = Utf8ToUtf16(html);
        webview_->NavigateToString(reinterpret_cast<const wchar_t*>(whtml.c_str()));
    }

    HWND hwnd_ = nullptr;
    ComPtr<IUnknown> dcomp_visual_;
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
    uint64_t roi_seq_ = 0;
    uint64_t pending_roi_seq_ = 0;
    uint64_t hot_reuse_count_ = 0;
    uint64_t inactive_deadline_ms_ = 0;
    uint32_t base_bounds_w_ = 512;
    uint32_t base_bounds_h_ = 512;
    uint32_t bounds_w_ = 512;
    uint32_t bounds_h_ = 512;
    DWORD com_init_thread_id_ = 0;
    bool com_initialized_ = false;
    bool active_ = false;
    bool initializing_ = false;
    bool is_track_b_ = false;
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
