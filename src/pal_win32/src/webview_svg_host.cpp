#include "qv_pal/webview_svg_host.h"
#include "fallback/fallback_internal.h"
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
#include <vector>

namespace qv::pal {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::ClassicCom;

constexpr UINT_PTR kAnimCaptureTimerId = 1u;
constexpr UINT     kAnimCaptureIntervalMs = 33u; // ~30 fps single-in-flight pump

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

HWND CreateOffscreenWebViewHostWindow(HWND owner_hwnd, uint32_t w, uint32_t h,
                                      WNDPROC wnd_proc, void* user_ptr) noexcept {
    static std::once_flag s_reg_once;
    static constexpr const wchar_t* kClassName = L"QuickView7_WebViewHostWnd";
    std::call_once(s_reg_once, [wnd_proc]() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kClassName;
        ::RegisterClassExW(&wc);
    });
    // Positioned off-screen with WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED (alpha=1)
    // so Chromium Viz runs at full frame rate (IsVisible=TRUE) without ever occluding the canvas.
    HWND hw = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kClassName, L"",
        WS_POPUP | WS_DISABLED,
        -32000, -32000,
        static_cast<int>(std::max(16u, w)), static_cast<int>(std::max(16u, h)),
        owner_hwnd, nullptr, ::GetModuleHandleW(nullptr), user_ptr);
    if (hw) {
        ::SetWindowLongPtrW(hw, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(user_ptr));
        ::SetLayeredWindowAttributes(hw, 0, 1, LWA_ALPHA);
        ::ShowWindow(hw, SW_SHOWNOACTIVATE);
    }
    return hw;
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

class MemoryCaptureStream final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IStream> {
public:
    const std::vector<uint8_t>& Bytes() const noexcept { return buf_; }
    HRESULT STDMETHODCALLTYPE Read(void*, ULONG, ULONG* r) override { if (r) *r = 0; return S_FALSE; }
    HRESULT STDMETHODCALLTYPE Write(const void* pv, ULONG cb, ULONG* w) override {
        if (pv && cb > 0) buf_.insert(buf_.end(), static_cast<const uint8_t*>(pv), static_cast<const uint8_t*>(pv) + cb);
        if (w) *w = cb;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER, DWORD, ULARGE_INTEGER* p) override { if (p) p->QuadPart = buf_.size(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* st, DWORD) override {
        if (!st) return E_POINTER;
        *st = {}; st->type = STGTY_STREAM; st->cbSize.QuadPart = buf_.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }
private:
    std::vector<uint8_t> buf_;
};

class SpanByteSource final : public qv::core::IByteSource {
public:
    explicit SpanByteSource(std::span<const uint8_t> s) : span_(s) {}
    uint64_t Size() const noexcept override { return span_.size(); }
    bool IsMapped() const noexcept override { return true; }
    std::span<const uint8_t> MappedView() const noexcept override { return span_; }
    size_t ReadAt(uint64_t off, std::span<uint8_t> dst) noexcept override {
        if (off >= span_.size() || dst.empty()) return 0;
        const size_t n = std::min<size_t>(static_cast<size_t>(span_.size() - off), dst.size());
        std::memcpy(dst.data(), span_.data() + off, n);
        return n;
    }
private:
    std::span<const uint8_t> span_;
};

std::string BuildSvgHostHtml(std::string_view utf8_svg, float cw, float ch) {
    static constexpr std::string_view kHead =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>"
        "html,body{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:transparent;}"
        "body>svg{width:100%!important;height:100%!important;max-width:none!important;"
        "max-height:none!important;margin:0!important;display:block!important;}"
        "</style></head><body>";
    char init_js[1024]{};
    const int n = std::snprintf(
        init_js, sizeof(init_js),
        "<script>(function(){var cw=%.9g,ch=%.9g,svg=document.querySelector('svg'),orig=[0,0,cw,ch];"
        "if(svg){var vb=svg.getAttribute('viewBox');if(vb){var p=vb.trim().split(/[\\s,]+/).map(Number);"
        "if(p.length===4&&p[2]>0&&p[3]>0)orig=p;}else{svg.setAttribute('viewBox','0 0 '+cw+' '+ch);}}"
        "window.__qvSetNormRoi=function(l,t,r,b){if(!svg)return;svg.setAttribute('preserveAspectRatio','none');"
        "svg.setAttribute('viewBox',(orig[0]+l*orig[2])+' '+(orig[1]+t*orig[3])+' '+((r-l)*orig[2])+' '+((b-t)*orig[3]));"
        "requestAnimationFrame(function(){requestAnimationFrame(function(){"
        "if(window.chrome&&window.chrome.webview)window.chrome.webview.postMessage('RoiPainted');});});};"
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
                    const WebViewSvgDocument& doc,
                    uint64_t generation_id,
                    float display_zoom,
                    uint32_t viewport_w,
                    uint32_t viewport_h,
                    uint32_t max_texture_dim,
                    WebViewFrameReadyFn on_frame,
                    WebViewFailedFn on_failed,
                    void* callback_ctx) override {
        if (!native_hwnd || doc.utf8_svg.empty()) return false;
        StopAnimPump();
        hwnd_ = static_cast<HWND>(native_hwnd);
        active_doc_ = doc;
        active_gen_ = generation_id;
        on_frame_ = on_frame;
        on_failed_ = on_failed;
        cb_ctx_ = callback_ctx;
        inactive_deadline_ms_ = 0;
        capture_in_flight_ = false;

        const auto cap = ComputeWebViewSurfaceCap(doc.heavy_filter_count);
        const float cw = std::max(1.0f, doc.intrinsic_w > 0.0f ? doc.intrinsic_w : 512.0f);
        const float ch = std::max(1.0f, doc.intrinsic_h > 0.0f ? doc.intrinsic_h : 512.0f);
        const uint32_t limit = std::min(cap.max_axis_px, std::max(256u, max_texture_dim));
        const float min_scale = std::max(16.0f / cw, 16.0f / ch);
        const float max_scale = std::min(static_cast<float>(limit) / cw, static_cast<float>(limit) / ch);
        const float desired = std::max(display_zoom, 1.0f) * 1.25f;
        const float scale = std::clamp(desired, std::min(min_scale, max_scale), max_scale);
        bounds_w_ = std::clamp(static_cast<uint32_t>(std::lround(cw * scale)), 1u, limit);
        bounds_h_ = std::clamp(static_cast<uint32_t>(std::lround(ch * scale)), 1u, limit);
        pending_roi_meta_ = {};
        in_roi_ = false;
        (void)viewport_w; (void)viewport_h;

        if (webview_ && controller_) {
            ++hot_reuse_count_;
            NavigateCurrentDoc();
            return true;
        }
        return BeginInitAsync();
    }

    bool UpdateViewportRoiNorm(const float norm_rect[4],
                               uint32_t dst_w, uint32_t dst_h,
                               float pan_x, float pan_y,
                               uint32_t max_texture_dim) override {
        if (!webview_ || !controller_ || !norm_rect || dst_w == 0 || dst_h == 0) return false;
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
        pending_roi_meta_ = WebViewFrameMeta{true, pan_x, pan_y, dst_w, dst_h};
        ApplyLockedBounds();
        char js[192]{};
        std::snprintf(js, sizeof(js), "window.__qvSetNormRoi&&window.__qvSetNormRoi(%.9g,%.9g,%.9g,%.9g);",
                      static_cast<double>(norm_rect[0]), static_cast<double>(norm_rect[1]),
                      static_cast<double>(norm_rect[2]), static_cast<double>(norm_rect[3]));
        const std::u16string wjs = Utf8ToUtf16(js);
        webview_->ExecuteScript(reinterpret_cast<const wchar_t*>(wjs.c_str()), nullptr);
        return true;
    }

    void NotifyInactive(bool directory_has_other_web_files, uint64_t now_ms) noexcept override {
        StopAnimPump();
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
        StopAnimPump();
        capture_in_flight_ = false;
        alive_->store(false, std::memory_order_release);
        alive_ = std::make_shared<std::atomic<bool>>(true);
        if (controller_) controller_->Close();
        webview_.Reset();
        controller3_.Reset();
        controller_.Reset();
        env_.Reset();
        if (host_hwnd_) {
            ::SetWindowLongPtrW(host_hwnd_, GWLP_USERDATA, 0);
            ::DestroyWindow(host_hwnd_);
            host_hwnd_ = nullptr;
        }
        initializing_ = false;
        in_roi_ = false;
        inactive_deadline_ms_ = 0;
    }

private:
    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        if (msg == WM_TIMER && wp == kAnimCaptureTimerId) {
            auto* self = reinterpret_cast<Win32WebViewSvgHost*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (self) self->OnAnimTimerTick();
            return 0;
        }
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    }

    void StartAnimPumpIfNeeded() noexcept {
        if (active_doc_.has_animation && host_hwnd_ && !anim_pump_active_) {
            anim_pump_active_ = true;
            ::SetTimer(host_hwnd_, kAnimCaptureTimerId, kAnimCaptureIntervalMs, nullptr);
        }
    }

    void StopAnimPump() noexcept {
        if (anim_pump_active_ && host_hwnd_) {
            ::KillTimer(host_hwnd_, kAnimCaptureTimerId);
        }
        anim_pump_active_ = false;
    }

    void OnAnimTimerTick() noexcept {
        if (!anim_pump_active_ || !active_doc_.has_animation || !webview_ || inactive_deadline_ms_ != 0) {
            StopAnimPump();
            return;
        }
        if (!hwnd_ || !::IsWindow(hwnd_) || ::IsIconic(hwnd_)) {
            return; // Pause capture while main window is minimized
        }
        if (capture_in_flight_) {
            return; // Strict single-in-flight guard
        }
        CaptureFrameToCallback(active_gen_, in_roi_ ? pending_roi_meta_ : WebViewFrameMeta{});
    }
    void ApplyLockedBounds() noexcept {
        if (host_hwnd_) {
            ::SetWindowPos(host_hwnd_, nullptr, -32000, -32000,
                           static_cast<int>(bounds_w_), static_cast<int>(bounds_h_),
                           SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (controller3_) {
            controller3_->put_ShouldDetectMonitorScaleChanges(FALSE);
            controller3_->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE);
            controller3_->put_RasterizationScale(1.0);
        }
        if (controller_) {
            RECT rc{0, 0, static_cast<LONG>(bounds_w_), static_cast<LONG>(bounds_h_)};
            controller_->put_Bounds(rc);
        }
    }

    bool BeginInitAsync() {
        if (initializing_) return true;
        EnsureStaComInitialized();
        if (!host_hwnd_) {
            host_hwnd_ = CreateOffscreenWebViewHostWindow(hwnd_, bounds_w_, bounds_h_, &Win32WebViewSvgHost::HostWndProc, this);
        }
        if (!host_hwnd_) {
            if (on_failed_) on_failed_(cb_ctx_, active_gen_);
            return false;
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
                    if (FAILED(res) || !env) {
                        initializing_ = false;
                        if (on_failed_) on_failed_(cb_ctx_, active_gen_);
                        return S_OK;
                    }
                    env_ = env;
                    env_->CreateCoreWebView2Controller(
                        host_hwnd_,
                        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                            [this, alive](HRESULT cr, ICoreWebView2Controller* ctrl) -> HRESULT {
                                if (!alive->load(std::memory_order_acquire)) return S_OK;
                                initializing_ = false;
                                if (FAILED(cr) || !ctrl) {
                                    if (on_failed_) on_failed_(cb_ctx_, active_gen_);
                                    return S_OK;
                                }
                                controller_ = ctrl;
                                controller_.As(&controller3_);
                                controller_->get_CoreWebView2(&webview_);
                                controller_->put_IsVisible(TRUE);
                                ConfigureSandboxAndCallbacks();
                                NavigateCurrentDoc();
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
                    if (!alive->load(std::memory_order_acquire)) return S_OK;
                    bool is_roi = false;
                    if (args) {
                        LPWSTR raw_msg = nullptr;
                        if (SUCCEEDED(args->TryGetWebMessageAsString(&raw_msg)) && raw_msg) {
                            is_roi = (::wcscmp(raw_msg, L"RoiPainted") == 0);
                            FreeCoMemDynamic(raw_msg);
                        }
                    }
                    CaptureFrameToCallback(active_gen_, is_roi ? pending_roi_meta_ : WebViewFrameMeta{});
                    StartAnimPumpIfNeeded();
                    return S_OK;
                }).Get(), &tok);
    }

    void NavigateCurrentDoc() {
        if (!webview_) return;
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

    void CaptureFrameToCallback(uint64_t expected_gen, WebViewFrameMeta meta) {
        if (!webview_ || capture_in_flight_) return;
        auto stream = Make<MemoryCaptureStream>();
        if (!stream) return;
        capture_in_flight_ = true;
        auto alive = alive_;
        webview_->CapturePreview(
            COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.Get(),
            Callback<ICoreWebView2CapturePreviewCompletedHandler>(
                [this, alive, stream, expected_gen, meta](HRESULT hr) -> HRESULT {
                    if (!alive->load(std::memory_order_acquire)) return S_OK;
                    capture_in_flight_ = false;
                    if (expected_gen != active_gen_) return S_OK;
                    if (FAILED(hr) || stream->Bytes().empty()) {
                        if (on_failed_) on_failed_(cb_ctx_, expected_gen);
                        return S_OK;
                    }
                    SpanByteSource bs(stream->Bytes());
                    qv::core::PixelFrame frame{};
                    if (fallback::RasterizeWic(bs, 0u, frame) && frame.IsValid()) {
                        if (on_frame_) on_frame_(cb_ctx_, expected_gen, std::move(frame), meta);
                    } else if (on_failed_) {
                        on_failed_(cb_ctx_, expected_gen);
                    }
                    return S_OK;
                }).Get());
    }

    HWND hwnd_ = nullptr;
    HWND host_hwnd_ = nullptr;
    ComPtr<ICoreWebView2Environment> env_;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2Controller3> controller3_;
    ComPtr<ICoreWebView2> webview_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    WebViewSvgDocument active_doc_{};
    std::string active_doc_url_;
    uint64_t active_gen_ = 0;
    uint64_t doc_serial_ = 0;
    uint64_t hot_reuse_count_ = 0;
    uint64_t inactive_deadline_ms_ = 0;
    uint32_t bounds_w_ = 512;
    uint32_t bounds_h_ = 512;
    bool initializing_ = false;
    bool in_roi_ = false;
    bool anim_pump_active_ = false;
    bool capture_in_flight_ = false;
    WebViewFrameMeta pending_roi_meta_{};

    WebViewFrameReadyFn on_frame_ = nullptr;
    WebViewFailedFn on_failed_ = nullptr;
    void* cb_ctx_ = nullptr;
};

} // namespace

std::unique_ptr<IWebViewSvgHost> CreateWin32WebViewSvgHost() {
    return std::make_unique<Win32WebViewSvgHost>();
}

} // namespace qv::pal
