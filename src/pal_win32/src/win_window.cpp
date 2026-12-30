#include "qv_pal/platform.h"
#include "pal_internal.h"
#include "win_window_input.h"
#include <windows.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <mutex>

// Undefine legacy Win32/windowsx.h macros that collide with pure C++23 method/enum identifiers.
#undef IsMinimized
#undef IsMaximized
#undef PostAppMessage
#undef MOD_ALT
#undef MOD_CONTROL
#undef MOD_SHIFT
#undef MOD_WIN

namespace qv::pal {

namespace {

constexpr wchar_t kWindowClassName[] = L"QuickView7_BorderlessWnd";
// Frame 0 boots without WS_THICKFRAME so Windows never paints an 8px bright sizing border
// before DWM dark frame + DwmExtendFrameIntoClientArea are applied in ApplyPostFrame0Hydration.
constexpr DWORD   kBootPopupStyle =
    WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
constexpr DWORD   kBorderlessStyle =
    WS_POPUP | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
constexpr int     kResizeBorderDip = 8;

class Win32Window final : public IWindow {
public:
    Win32Window(const WindowCreateDesc& desc, const WindowCallbacks& cb) : cb_(cb) {
        EnsureClassRegistered();

        const std::u16string wtitle = Utf8ToUtf16(desc.title_utf8);
        const DWORD ex_style = desc.always_on_top ? WS_EX_TOPMOST : 0u; // NO WS_EX_NOREDIRECTIONBITMAP!
        topmost_ = desc.always_on_top;

        // Created strictly hidden (no WS_VISIBLE) and without WS_THICKFRAME until post-Frame-0 hydration.
        HWND h = ::CreateWindowExW(
            ex_style,
            kWindowClassName,
            reinterpret_cast<const wchar_t*>(wtitle.c_str()),
            kBootPopupStyle,
            desc.x, desc.y,
            std::max<int32_t>(64, desc.width),
            std::max<int32_t>(64, desc.height),
            nullptr, nullptr,
            ::GetModuleHandleW(nullptr),
            this);
        hwnd_.store(h, std::memory_order_release);
        if (h) {
            dpi_ = detail::QueryWindowDpiDynamic(h);
            start_maximized_ = desc.start_maximized;
            if (desc.start_fullscreen) {
                SetFullscreen(true);
            }
        }
    }

    ~Win32Window() override {
        if (HWND h = hwnd_.exchange(nullptr, std::memory_order_acq_rel); h && ::IsWindow(h)) {
            ::SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            ::DestroyWindow(h);
        }
    }

    void* NativeHandle() const noexcept override { return Hwnd(); }

    void ShowAndPresentInitial(bool activate) noexcept override {
        HWND h = Hwnd(); if (!h || visible_) return;
        visible_ = true;
        pending_activate_ = activate;
        if (start_maximized_ && !fullscreen_) {
            ::ShowWindow(h, SW_SHOWMAXIMIZED);
        } else {
            // Unveil immediately without synchronous cross-process foreground-activation stall;
            // keyboard focus is acquired right after Frame 0 in ApplyPostFrame0Hydration.
            ::SetWindowPos(h, nullptr, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_SHOWWINDOW | SWP_NOACTIVATE);
        }
        ::UpdateWindow(h); // Synchronous WM_PAINT -> immediate Frame 0 BitBlt!
    }

    bool IsVisible() const noexcept override {
        HWND h = Hwnd(); return h && ::IsWindowVisible(h) != FALSE;
    }

    void Invalidate() noexcept override {
        if (HWND h = Hwnd()) ::InvalidateRect(h, nullptr, FALSE);
    }

    void SetTitle(std::string_view title_utf8) override {
        HWND h = Hwnd(); if (!h) return;
        const std::u16string w = Utf8ToUtf16(title_utf8);
        ::SetWindowTextW(h, reinterpret_cast<const wchar_t*>(w.c_str()));
    }

    void SetWindowRectPx(int32_t x, int32_t y, int32_t w, int32_t h, bool activate) noexcept override {
        HWND hwnd = Hwnd(); if (!hwnd) return;
        // Audit 01#7: preserve minimized state if window was minimized before async resize arrived.
        if (::IsIconic(hwnd)) {
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(wp);
            if (::GetWindowPlacement(hwnd, &wp)) {
                wp.rcNormalPosition = RECT{x, y, x + w, y + h};
                ::SetWindowPlacement(hwnd, &wp);
            }
            return;
        }
        const UINT flags = SWP_NOZORDER | SWP_NOCOPYBITS | (activate ? 0u : SWP_NOACTIVATE);
        ::SetWindowPos(hwnd, nullptr, x, y, std::max<int32_t>(64, w), std::max<int32_t>(64, h), flags);
    }

    void GetWindowRectPx(int32_t out_rect[4]) const noexcept override {
        RECT r{};
        if (HWND h = Hwnd(); h && ::GetWindowRect(h, &r)) {
            out_rect[0] = r.left;
            out_rect[1] = r.top;
            out_rect[2] = r.right - r.left;
            out_rect[3] = r.bottom - r.top;
        }
    }

    void GetNormalRestoreRectPx(int32_t out_rect[4]) const noexcept override {
        HWND h = Hwnd(); if (!h) return;
        if (fullscreen_) {
            out_rect[0] = saved_window_rect_.left;
            out_rect[1] = saved_window_rect_.top;
            out_rect[2] = saved_window_rect_.right - saved_window_rect_.left;
            out_rect[3] = saved_window_rect_.bottom - saved_window_rect_.top;
            return;
        }
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (::GetWindowPlacement(h, &wp)) {
            out_rect[0] = wp.rcNormalPosition.left;
            out_rect[1] = wp.rcNormalPosition.top;
            out_rect[2] = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
            out_rect[3] = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
        }
    }

    void GetClientSizePx(uint32_t& out_w, uint32_t& out_h) const noexcept override {
        RECT r{};
        if (HWND h = Hwnd(); h && ::GetClientRect(h, &r)) {
            out_w = static_cast<uint32_t>(std::max<LONG>(0, r.right - r.left));
            out_h = static_cast<uint32_t>(std::max<LONG>(0, r.bottom - r.top));
        } else {
            out_w = 0;
            out_h = 0;
        }
    }

    void GetMonitorWorkAreaPx(int32_t out_rect[4]) const noexcept override {
        HMONITOR mon = ::MonitorFromWindow(Hwnd(), MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(mon, &mi)) {
            out_rect[0] = mi.rcWork.left;
            out_rect[1] = mi.rcWork.top;
            out_rect[2] = mi.rcWork.right - mi.rcWork.left;
            out_rect[3] = mi.rcWork.bottom - mi.rcWork.top;
        }
    }

    float DpiScale() const noexcept override {
        return static_cast<float>(dpi_) / 96.0f;
    }

    void SetAlwaysOnTop(bool topmost) noexcept override {
        HWND h = Hwnd(); if (!h) return;
        topmost_ = topmost;
        ::SetWindowPos(h, topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                       0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    bool IsAlwaysOnTop() const noexcept override { return topmost_; }

    void SetFullscreen(bool fullscreen) noexcept override {
        HWND h = Hwnd(); if (!h || fullscreen_ == fullscreen) return;
        if (fullscreen) {
            was_maximized_before_fs_ = (::IsZoomed(h) != FALSE);
            ::GetWindowRect(h, &saved_window_rect_);
            fullscreen_ = true;

            HMONITOR mon = ::MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            ::GetMonitorInfoW(mon, &mi);

            ::SetWindowLongPtrW(h, GWL_STYLE, WS_POPUP | (visible_ ? WS_VISIBLE : 0));
            ::SetWindowPos(h, topmost_ ? HWND_TOPMOST : HWND_TOP,
                           mi.rcMonitor.left, mi.rcMonitor.top,
                           mi.rcMonitor.right - mi.rcMonitor.left,
                           mi.rcMonitor.bottom - mi.rcMonitor.top,
                           SWP_FRAMECHANGED | SWP_NOACTIVATE);
        } else {
            fullscreen_ = false;
            const DWORD base_style = hydrated_ ? kBorderlessStyle : kBootPopupStyle;
            ::SetWindowLongPtrW(h, GWL_STYLE, base_style | (visible_ ? WS_VISIBLE : 0));
            ::SetWindowPos(h, topmost_ ? HWND_TOPMOST : HWND_NOTOPMOST,
                           saved_window_rect_.left, saved_window_rect_.top,
                           saved_window_rect_.right - saved_window_rect_.left,
                           saved_window_rect_.bottom - saved_window_rect_.top,
                           SWP_FRAMECHANGED | SWP_NOACTIVATE);
            if (was_maximized_before_fs_ && visible_) {
                ::ShowWindow(h, SW_SHOWMAXIMIZED);
            }
        }
        SyncChrome();
    }

    bool IsFullscreen() const noexcept override { return fullscreen_; }
    bool IsMinimized() const noexcept override { HWND h = Hwnd(); return h && ::IsIconic(h) != FALSE; }
    bool IsMaximized() const noexcept override { HWND h = Hwnd(); return h && ::IsZoomed(h) != FALSE; }

    void ApplyPostFrame0Hydration(bool enable_drag_drop) noexcept override {
        HWND h = Hwnd(); if (!h || hydrated_) return;
        hydrated_ = true;
        if (pending_activate_) {
            pending_activate_ = false;
            ::SetForegroundWindow(h);
        }
        static HICON s_app_icon = ::LoadIconW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
        if (s_app_icon) {
            ::SendMessageW(h, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(s_app_icon));
            ::SendMessageW(h, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(s_app_icon));
        }
        detail::DetachDefaultIme(h);
        if (backdrop_ == BackdropStyle::Opaque) (void)SetBackdropStyle(BackdropStyle::Opaque);
        if (!fullscreen_) {
            const DWORD cur_vis = visible_ ? WS_VISIBLE : 0u;
            const DWORD cur_zoom = ::IsZoomed(h) ? WS_MAXIMIZE : 0u;
            ::SetWindowLongPtrW(h, GWL_STYLE, kBorderlessStyle | cur_vis | cur_zoom);
            ::SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        window_active_ = (::GetForegroundWindow() == h || ::GetActiveWindow() == h);
        SyncChrome();
        if (enable_drag_drop) detail::EnableShellFileDrop(h);
    }

    bool SetBackdropStyle(BackdropStyle style) noexcept override {
        return detail::ApplyWindowBackdropStyle(
            Hwnd(), style, fullscreen_, blur_behind_active_, backdrop_);
    }

    BackdropStyle GetBackdropStyle() const noexcept override { return backdrop_; }

    void ApplyThemeChrome(bool is_dark, uint32_t border_argb8) noexcept override {
        theme_is_dark_ = is_dark; theme_border_argb8_ = border_argb8; SyncChrome();
    }
    void SetRoundedCorners(bool rounded) noexcept override {
        if (rounded_corners_ != rounded) { rounded_corners_ = rounded; SyncChrome(); }
    }

    void PostWindowAppMsg(uint32_t msg_offset, uint64_t wparam, int64_t lparam) noexcept override {
        if (HWND h = Hwnd()) {
            ::PostMessageW(h, WM_APP + msg_offset,
                           static_cast<WPARAM>(wparam), static_cast<LPARAM>(lparam));
        }
    }

    void SetTimerMs(uint32_t timer_id, uint32_t elapse_ms) noexcept override { if (HWND h = Hwnd()) ::SetTimer(h, static_cast<UINT_PTR>(timer_id), elapse_ms, nullptr); }
    void KillTimerId(uint32_t timer_id) noexcept override { if (HWND h = Hwnd()) ::KillTimer(h, static_cast<UINT_PTR>(timer_id)); }
    void SetCursorShape(qv::core::CursorShape shape) noexcept override { if (active_cursor_ != shape) { active_cursor_ = shape; detail::ApplyWin32CursorShape(shape); } }
    void SetMinTrackSizePx(int32_t min_w, int32_t min_h) noexcept override { min_track_w_ = std::max<int32_t>(0, min_w); min_track_h_ = std::max<int32_t>(0, min_h); }
    void Close() noexcept override { if (HWND h = Hwnd()) ::PostMessageW(h, WM_CLOSE, 0, 0); }

private:
    HWND Hwnd() const noexcept { return hwnd_.load(std::memory_order_acquire); }
    static void EnsureClassRegistered() noexcept {
        static std::once_flag s_once;
        std::call_once(s_once, []() {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = &Win32Window::StaticWndProc;
            wc.hInstance = ::GetModuleHandleW(nullptr);
            wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = nullptr;
            wc.lpszClassName = kWindowClassName;
            wc.hIcon = nullptr; // Deferred to ApplyPostFrame0Hydration to avoid WIC PNG icon decode before Frame 0!
            wc.hIconSm = nullptr;
            ::RegisterClassExW(&wc);
        });
    }

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        Win32Window* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            self = static_cast<Win32Window*>(cs->lpCreateParams);
            if (self) {
                self->hwnd_.store(hwnd, std::memory_order_release);
                ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            }
        } else {
            self = reinterpret_cast<Win32Window*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->HandleMessage(hwnd, msg, wp, lp) : ::DefWindowProcW(hwnd, msg, wp, lp);
    }

    void EmitMouseInput(qv::core::InputEventType type, qv::core::MouseButton btn,
                        LPARAM lp, float wheel_delta = 0.0f) noexcept {
        if (!cb_.on_input) return;
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (type == qv::core::InputEventType::MouseWheel ||
            type == qv::core::InputEventType::MouseHWheel) {
            ::ScreenToClient(Hwnd(), &pt);
        }
        const float scale = DpiScale();
        qv::core::InputEvent ev{};
        ev.type = type;
        ev.timestamp_ms = SteadyClockMs();
        ev.button = btn;
        ev.mods = detail::QueryModKeys();
        ev.x_dip = static_cast<float>(pt.x) / scale;
        ev.y_dip = static_cast<float>(pt.y) / scale;
        ev.wheel_delta = wheel_delta;
        ev.window_was_active = window_active_;
        cb_.on_input(cb_.user_ctx, ev);
    }

    void ReleaseMouseCaptureIfIdle(HWND hwnd, WPARAM wp) noexcept {
        if (!Hwnd() || ::GetCapture() != hwnd ||
            (wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) != 0) {
            return;
        }
        struct ScopedFlag {
            bool& flag;
            bool  prev;
            explicit ScopedFlag(bool& f) noexcept : flag(f), prev(f) { flag = true; }
            ~ScopedFlag() noexcept { flag = prev; }
        } guard(releasing_capture_);
        ::ReleaseCapture();
    }

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        if (msg >= WM_APP && msg < 0xBFFF) {
            if (cb_.on_app_message) {
                cb_.on_app_message(cb_.user_ctx, msg - WM_APP,
                                   static_cast<uint64_t>(wp), static_cast<int64_t>(lp));
            }
            return 0;
        }

        switch (msg) {
            case WM_IME_SETCONTEXT:
                if (!hydrated_) return 0; // Block MSCTFIME UI / TextInputFramework.dll init before Frame 0!
                break;
            case WM_ERASEBKGND:
                return 1;
            case WM_NCPAINT:
                if (!hydrated_) return 0;
                break;
            case WM_GETMINMAXINFO:
                detail::ApplyMinTrackSize(hwnd, min_track_w_, min_track_h_, reinterpret_cast<void*>(lp));
                return 0;
            case WM_NCCALCSIZE:
                if (!::IsIconic(hwnd)) {
                    if (wp && ::IsZoomed(hwnd) && !fullscreen_) {
                        auto* ncp = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
                        detail::ClampMaximizedBounds(hwnd, ncp->rgrc[0]);
                    }
                    return 0;
                }
                break;
            case WM_NCHITTEST: {
                if (fullscreen_ || ::IsZoomed(hwnd)) return HTCLIENT;
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                RECT wr{};
                ::GetWindowRect(hwnd, &wr);
                const int b = static_cast<int>(kResizeBorderDip * DpiScale() + 0.5f);
                const bool left = (pt.x >= wr.left && pt.x < wr.left + b);
                const bool right = (pt.x < wr.right && pt.x >= wr.right - b);
                const bool top = (pt.y >= wr.top && pt.y < wr.top + b);
                const bool bottom = (pt.y < wr.bottom && pt.y >= wr.bottom - b);
                if (top && left) return HTTOPLEFT;
                if (top && right) return HTTOPRIGHT;
                if (bottom && left) return HTBOTTOMLEFT;
                if (bottom && right) return HTBOTTOMRIGHT;
                if (left) return HTLEFT;
                if (right) return HTRIGHT;
                if (top) return HTTOP;
                if (bottom) return HTBOTTOM;
                return HTCLIENT;
            }
            case WM_PAINT:
                if (cb_.on_paint) {
                    cb_.on_paint(cb_.user_ctx, hwnd);
                } else {
                    PAINTSTRUCT ps{};
                    ::BeginPaint(hwnd, &ps);
                    ::EndPaint(hwnd, &ps);
                }
                return 0;
            case WM_SIZE: {
                const bool is_min = (wp == SIZE_MINIMIZED);
                const bool is_max = (wp == SIZE_MAXIMIZED);
                if (is_min) last_minimize_ms_ = SteadyClockMs();
                if (!is_min) SyncChrome();
                if (cb_.on_resize) cb_.on_resize(cb_.user_ctx, hwnd, LOWORD(lp), HIWORD(lp), is_min, is_max);
                return 0;
            }
            case WM_ACTIVATE: {
                const bool active = (LOWORD(wp) != WA_INACTIVE);
                if (active && ::IsIconic(hwnd) && (SteadyClockMs() - last_minimize_ms_ < 500u)) {
                    return 0; // Audit 01#6: 500ms taskbar minimize bounce suppression.
                }
                window_active_ = active;
                SyncChrome();
                if (!active) {
                    mouse_tracking_ = false;
                    detail::EmitSimpleInputEvent(cb_, qv::core::InputEventType::FocusLost, false);
                }
                return 0;
            }
            case WM_CANCELMODE:
            case WM_KILLFOCUS:
                mouse_tracking_ = false;
                detail::EmitSimpleInputEvent(cb_, qv::core::InputEventType::FocusLost, window_active_);
                break;
            case WM_IME_STARTCOMPOSITION: case WM_IME_COMPOSITION: case WM_IME_ENDCOMPOSITION: case WM_CHAR: {
                LRESULT r = 0; if (detail::HandleWindowImeOrCharMessage(hwnd, msg, wp, lp, window_active_, cb_, r)) return r; break;
            }
            case WM_SETCURSOR:
                if (LOWORD(lp) == HTCLIENT) { detail::ApplyWin32CursorShape(active_cursor_); return TRUE; }
                break;
            case WM_MOUSEACTIVATE:
                was_inactive_on_mouse_down_ = !window_active_;
                return MA_ACTIVATE;
            case WM_DPICHANGED: {
                dpi_ = HIWORD(wp);
                if (const auto* rc = reinterpret_cast<const RECT*>(lp)) {
                    const int32_t srect[4] = {rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top};
                    ::SetWindowPos(hwnd, nullptr, srect[0], srect[1], srect[2], srect[3], SWP_NOZORDER | SWP_NOACTIVATE);
                    if (cb_.on_dpi_changed) cb_.on_dpi_changed(cb_.user_ctx, hwnd, dpi_, srect);
                }
                return 0;
            }
            case WM_SYSKEYDOWN:
            case WM_KEYDOWN: {
                if (cb_.on_input) {
                    qv::core::InputEvent ev{};
                    ev.type = qv::core::InputEventType::KeyDown;
                    ev.timestamp_ms = SteadyClockMs();
                    ev.vk_code = static_cast<uint32_t>(wp);
                    ev.mods = detail::QueryModKeys();
                    ev.is_auto_repeat = ((lp & (1ll << 30)) != 0);
                    ev.window_was_active = window_active_;
                    cb_.on_input(cb_.user_ctx, ev);
                }
                if (msg == WM_SYSKEYDOWN && (wp == VK_SPACE || wp == VK_F4)) break;
                return 0;
            }
            case WM_SYSKEYUP:
            case WM_KEYUP: {
                if (cb_.on_input) {
                    qv::core::InputEvent ev{};
                    ev.type = qv::core::InputEventType::KeyUp;
                    ev.timestamp_ms = SteadyClockMs();
                    ev.vk_code = static_cast<uint32_t>(wp);
                    ev.mods = detail::QueryModKeys();
                    ev.window_was_active = window_active_;
                    cb_.on_input(cb_.user_ctx, ev);
                }
                return 0;
            }
            case WM_SYSCHAR:
                if (wp == VK_SPACE) break;
                return 0;
            case WM_LBUTTONDOWN:
                if (::GetCapture() != hwnd) ::SetCapture(hwnd);
                window_active_ = !was_inactive_on_mouse_down_;
                was_inactive_on_mouse_down_ = false;
                EmitMouseInput(qv::core::InputEventType::MouseDown, qv::core::MouseButton::Left, lp);
                window_active_ = true;
                return 0;
            case WM_LBUTTONDBLCLK:
                EmitMouseInput(qv::core::InputEventType::MouseDblClick, qv::core::MouseButton::Left, lp);
                return 0;
            case WM_RBUTTONDOWN:
            case WM_MBUTTONDOWN:
                if (::GetCapture() != hwnd) ::SetCapture(hwnd);
                EmitMouseInput(qv::core::InputEventType::MouseDown,
                               (msg == WM_RBUTTONDOWN) ? qv::core::MouseButton::Right : qv::core::MouseButton::Middle, lp);
                return 0;
            case WM_LBUTTONUP:
            case WM_RBUTTONUP:
            case WM_MBUTTONUP: {
                const auto btn = (msg == WM_LBUTTONUP) ? qv::core::MouseButton::Left :
                                 (msg == WM_RBUTTONUP) ? qv::core::MouseButton::Right :
                                                         qv::core::MouseButton::Middle;
                EmitMouseInput(qv::core::InputEventType::MouseUp, btn, lp);
                ReleaseMouseCaptureIfIdle(hwnd, wp);
                return 0;
            }
            case WM_XBUTTONDOWN:
                EmitMouseInput(qv::core::InputEventType::MouseDown,
                               (HIWORD(wp) == XBUTTON1) ? qv::core::MouseButton::X1 : qv::core::MouseButton::X2, lp);
                return TRUE;
            case WM_XBUTTONUP:
                EmitMouseInput(qv::core::InputEventType::MouseUp,
                               (HIWORD(wp) == XBUTTON1) ? qv::core::MouseButton::X1 : qv::core::MouseButton::X2, lp);
                return TRUE;
            case WM_MOUSEMOVE:
                detail::HandleWin32MouseMove(hwnd, lp, DpiScale(), window_active_, mouse_tracking_, cb_);
                return 0;
            case WM_MOUSELEAVE:
                detail::HandleWin32MouseLeave(mouse_tracking_, window_active_, cb_);
                return 0;
            case WM_MOUSEWHEEL:
                EmitMouseInput(qv::core::InputEventType::MouseWheel, qv::core::MouseButton::None, lp,
                               static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / static_cast<float>(WHEEL_DELTA));
                return 0;
            case WM_MOUSEHWHEEL:
                EmitMouseInput(qv::core::InputEventType::MouseHWheel, qv::core::MouseButton::None, lp,
                               static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / static_cast<float>(WHEEL_DELTA));
                return 0;
            case WM_CAPTURECHANGED:
                if (releasing_capture_ || reinterpret_cast<HWND>(lp) == hwnd) return 0;
                detail::EmitSimpleInputEvent(cb_, qv::core::InputEventType::CaptureLost, window_active_);
                return 0;
            case WM_TIMER:
                if (cb_.on_timer) cb_.on_timer(cb_.user_ctx, static_cast<uint32_t>(wp));
                return 0;
            case WM_DWMCOLORIZATIONCOLORCHANGED:
                if (cb_.on_theme_changed) cb_.on_theme_changed(cb_.user_ctx, hwnd);
                return 0;
            case WM_SETTINGCHANGE:
                if (lp && ::lstrcmpiW(reinterpret_cast<LPCWSTR>(lp), L"ImmersiveColorSet") == 0 && cb_.on_theme_changed) {
                    cb_.on_theme_changed(cb_.user_ctx, hwnd);
                }
                break;
            case WM_DROPFILES: {
                const std::string p = detail::ExtractFirstDroppedFileUtf8(reinterpret_cast<HANDLE>(wp));
                if (!p.empty() && cb_.on_drop_file) cb_.on_drop_file(cb_.user_ctx, p);
                return 0;
            }
            case WM_CLOSE:
                if (cb_.on_close_requested && !cb_.on_close_requested(cb_.user_ctx, hwnd)) return 0;
                ::DestroyWindow(hwnd);
                return 0;
            case WM_DESTROY:
                detail::CleanupWindowIme(hwnd);
                ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); hwnd_.store(nullptr, std::memory_order_release);
                if (cb_.on_destroyed) cb_.on_destroyed(cb_.user_ctx, hwnd);
                return 0;
            default:
                break;
        }
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    }

    void SyncChrome() noexcept {
        if (HWND h = Hwnd(); h && hydrated_)
            detail::ApplyWindowThemeChrome(h, theme_is_dark_, theme_border_argb8_, window_active_, fullscreen_, ::IsZoomed(h) != FALSE, rounded_corners_, &chrome_cache_);
    }

    std::atomic<HWND> hwnd_{nullptr};
    WindowCallbacks cb_{};
    uint32_t        dpi_ = 96u;
    bool            visible_ = false, pending_activate_ = false, hydrated_ = false;
    bool            topmost_ = false, fullscreen_ = false, start_maximized_ = false, was_maximized_before_fs_ = false;
    bool            window_active_ = true, was_inactive_on_mouse_down_ = false, releasing_capture_ = false;
    bool            mouse_tracking_ = false, blur_behind_active_ = false;
    bool            theme_is_dark_ = true, rounded_corners_ = true;
    uint32_t        theme_border_argb8_ = 0u; detail::DwmChromeCache chrome_cache_{};
    BackdropStyle          backdrop_ = BackdropStyle::Opaque;
    qv::core::CursorShape  active_cursor_ = qv::core::CursorShape::Default;
    uint64_t        last_minimize_ms_ = 0;
    RECT            saved_window_rect_{100, 100, 900, 700};
    int32_t         min_track_w_ = 0, min_track_h_ = 0;
};

} // namespace

std::unique_ptr<IWindow> CreateWin32Window(const WindowCreateDesc& desc, const WindowCallbacks& cb) {
    auto wnd = std::make_unique<Win32Window>(desc, cb);
    if (!wnd->NativeHandle()) return nullptr;
    return wnd;
}

} // namespace qv::pal
