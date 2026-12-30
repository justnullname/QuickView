#include "qv_pal/platform.h"
#include "pal_internal.h"
#include "qv_core/theme_system.h"
#include <windows.h>
#include <windowsx.h>
#include <algorithm>
#include <mutex>

namespace qv::pal {

namespace {

constexpr wchar_t kPopupClassName[] = L"QuickView7PopupWindow";
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20u;
constexpr DWORD kDwmwaWindowCornerPreference = 33u;
constexpr DWORD kDwmwaSystemBackdropType = 38u;
constexpr int   kDwmcwDoNotRound = 1;
constexpr int   kDwmcwRound = 2;
constexpr int   kDwmsbtNone = 1;
constexpr int   kDwmsbtMainWindow = 2;
constexpr int   kDwmsbtTransientWindow = 3;
constexpr int   kDwmsbtTabbedWindow = 4;

struct AccentPolicy {
    int   accent_state;
    int   accent_flags;
    DWORD gradient_color;
    int   animation_id;
};

struct WindowCompositionAttribData {
    int    attrib;
    void*  pv_data;
    size_t cb_data;
};

void ApplyWin10SwcaBackdrop(HWND hwnd, bool glass_enabled, bool is_dark) noexcept {
    using PFN_SetWindowCompositionAttribute = BOOL(WINAPI*)(HWND, WindowCompositionAttribData*);
    static PFN_SetWindowCompositionAttribute s_fn = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE u32 = ::GetModuleHandleW(L"user32.dll");
        if (u32) {
            s_fn = reinterpret_cast<PFN_SetWindowCompositionAttribute>(
                reinterpret_cast<void*>(::GetProcAddress(u32, "SetWindowCompositionAttribute")));
        }
    });
    if (!s_fn) return;
    // ACCENT_DISABLED = 0, ACCENT_ENABLE_ACRYLICBLURBEHIND = 4, WCA_ACCENT_POLICY = 19
    AccentPolicy policy{};
    if (glass_enabled) {
        policy.accent_state = 4;
        policy.accent_flags = 2;
        const auto pal = qv::core::ResolveThemePalette(
            is_dark ? qv::core::ThemeMode::Dark : qv::core::ThemeMode::Light, {});
        const uint32_t bg = pal.solid_background_base;
        const DWORD r = (bg >> 16u) & 0xFFu;
        const DWORD g = (bg >> 8u) & 0xFFu;
        const DWORD b = bg & 0xFFu;
        policy.gradient_color = 0x99000000u | (b << 16u) | (g << 8u) | r;
    } else {
        policy.accent_state = 0;
    }
    WindowCompositionAttribData data{19, &policy, sizeof(policy)};
    (void)s_fn(hwnd, &data);
}

struct DwmMargins {
    int left;
    int right;
    int top;
    int bottom;
};

HCURSOR ResolveCursor(qv::core::CursorShape shape) noexcept {
    switch (shape) {
        case qv::core::CursorShape::Hand:    return ::LoadCursorW(nullptr, IDC_HAND);
        case qv::core::CursorShape::SizeAll: return ::LoadCursorW(nullptr, IDC_SIZEALL);
        case qv::core::CursorShape::SizeNS:  return ::LoadCursorW(nullptr, IDC_SIZENS);
        case qv::core::CursorShape::Default:
        default:                             return ::LoadCursorW(nullptr, IDC_ARROW);
    }
}

class Win32PopupWindow final : public IPopupWindow {
public:
    Win32PopupWindow(HWND owner_hwnd, const PopupCallbacks& cb)
        : cb_(cb) {
        EnsureClassRegistered();
        hwnd_ = ::CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP,
            kPopupClassName,
            L"",
            WS_POPUP,
            0, 0, 1, 1,
            owner_hwnd,
            nullptr,
            ::GetModuleHandleW(nullptr),
            this);
        if (hwnd_) {
            const auto& dwm = detail::GetDwmApi();
            if (dwm.ExtendFrame) {
                const DwmMargins sheet{-1, -1, -1, -1};
                (void)dwm.ExtendFrame(hwnd_, &sheet);
            }
        }
    }

    ~Win32PopupWindow() override {
        if (hwnd_) {
            ::SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            ::DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void* NativeHandle() const noexcept override { return hwnd_; }

    void PrepareBoundsPx(int32_t screen_x, int32_t screen_y, int32_t w, int32_t h) noexcept override {
        if (!hwnd_) return;
        const int32_t cw = std::max<int32_t>(1, w);
        const int32_t ch = std::max<int32_t>(1, h);
        last_w_ = cw;
        last_h_ = ch;
        ::SetWindowPos(hwnd_, HWND_TOPMOST, screen_x, screen_y, cw, ch,
                       SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW);
    }

    void ShowAtPx(int32_t screen_x, int32_t screen_y, int32_t w, int32_t h) noexcept override {
        if (!hwnd_) return;
        const bool was_visible = visible_;
        const int32_t cw = std::max<int32_t>(1, w);
        const int32_t ch = std::max<int32_t>(1, h);
        const bool size_changed = (cw != last_w_ || ch != last_h_);
        last_w_ = cw;
        last_h_ = ch;
        UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOZORDER;
        if (!size_changed && IsVisible()) {
            flags |= SWP_NOSIZE;
        }
        ::SetWindowPos(hwnd_, HWND_TOPMOST, screen_x, screen_y, cw, ch, flags);
        visible_ = true;
        if (!was_visible) {
            ::SendMessageW(hwnd_, WM_NCACTIVATE, TRUE, 0);
            ApplyBackdropNow(last_style_, last_glass_, last_dark_, last_rounded_);
        }
    }

    void Hide() noexcept override {
        if (!hwnd_ || !visible_) return;
        tracking_leave_ = false;
        ::ShowWindow(hwnd_, SW_HIDE);
        visible_ = false;
    }

    bool IsVisible() const noexcept override {
        return hwnd_ && visible_ && ::IsWindowVisible(hwnd_) != FALSE;
    }

    void ConfigureBackdrop(int32_t backdrop_style, bool glass_enabled,
                           bool is_dark, bool rounded_corners) noexcept override {
        if (!hwnd_) return;
        const int32_t style = std::clamp(backdrop_style, 0, 2);
        if (backdrop_initialized_ &&
            last_style_ == style &&
            last_glass_ == glass_enabled &&
            last_dark_ == is_dark &&
            last_rounded_ == rounded_corners) {
            return;
        }
        backdrop_initialized_ = true;
        last_style_ = style;
        last_glass_ = glass_enabled;
        last_dark_ = is_dark;
        last_rounded_ = rounded_corners;
        if (visible_) {
            ApplyBackdropNow(style, glass_enabled, is_dark, rounded_corners);
        }
    }

    void ApplyBackdropNow(int32_t style, bool glass_enabled,
                          bool is_dark, bool rounded_corners) noexcept {
        if (!hwnd_) return;
        const auto& dwm = detail::GetDwmApi();
        const BOOL dark = is_dark ? TRUE : FALSE;
        if (dwm.SetAttr) {
            (void)dwm.SetAttr(hwnd_, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
        }

        const auto os = detail::QueryRealOsVersion();
        if (os.build >= 22000u) {
            if (dwm.ExtendFrame) {
                const DwmMargins sheet{-1, -1, -1, -1};
                (void)dwm.ExtendFrame(hwnd_, &sheet);
            }
            if (dwm.SetAttr) {
                const int corner = rounded_corners ? kDwmcwRound : kDwmcwDoNotRound;
                (void)dwm.SetAttr(hwnd_, kDwmwaWindowCornerPreference, &corner, sizeof(corner));
                int sbt = kDwmsbtNone;
                if (glass_enabled) {
                    if (style == 1) sbt = kDwmsbtMainWindow;
                    else if (style == 2) sbt = kDwmsbtTabbedWindow;
                    else sbt = kDwmsbtTransientWindow;
                }
                (void)dwm.SetAttr(hwnd_, kDwmwaSystemBackdropType, &sbt, sizeof(sbt));
            }
        } else {
            ApplyWin10SwcaBackdrop(hwnd_, glass_enabled, is_dark);
        }
    }

    void GetScreenRectPx(int32_t out_rect[4]) const noexcept override {
        if (!out_rect) return;
        RECT rc{};
        if (hwnd_ && ::GetWindowRect(hwnd_, &rc)) {
            out_rect[0] = rc.left;
            out_rect[1] = rc.top;
            out_rect[2] = rc.right - rc.left;
            out_rect[3] = rc.bottom - rc.top;
        } else {
            out_rect[0] = out_rect[1] = out_rect[2] = out_rect[3] = 0;
        }
    }

    void GetClientSizePx(uint32_t& out_w, uint32_t& out_h) const noexcept override {
        RECT rc{};
        if (hwnd_ && ::GetClientRect(hwnd_, &rc)) {
            out_w = static_cast<uint32_t>(std::max<LONG>(0, rc.right - rc.left));
            out_h = static_cast<uint32_t>(std::max<LONG>(0, rc.bottom - rc.top));
        } else {
            out_w = out_h = 0u;
        }
    }

    float DpiScale() const noexcept override {
        const uint32_t dpi = hwnd_ ? detail::QueryWindowDpiDynamic(hwnd_) : 96u;
        return static_cast<float>(dpi) / 96.0f;
    }

    void SetCursorShape(qv::core::CursorShape shape) noexcept override {
        cursor_shape_ = shape;
        if (hwnd_ && visible_) {
            ::SetCursor(ResolveCursor(shape));
        }
    }

private:
    static void EnsureClassRegistered() noexcept {
        static std::once_flag s_once;
        std::call_once(s_once, []() {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = &Win32PopupWindow::WndProc;
            wc.hInstance = ::GetModuleHandleW(nullptr);
            wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kPopupClassName;
            ::RegisterClassExW(&wc);
        });
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        Win32PopupWindow* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<Win32PopupWindow*>(cs ? cs->lpCreateParams : nullptr);
            if (self) {
                ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            }
        } else {
            self = reinterpret_cast<Win32PopupWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->HandleMsg(hwnd, msg, wp, lp) : ::DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT HandleMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_NCACTIVATE:
                // Keep Win11 DWM Acrylic/Mica backdrop active (prevents inactive flat gray fallback).
                return ::DefWindowProcW(hwnd, msg, TRUE, lp);
            case WM_ERASEBKGND:
                return 1;
            case WM_SETCURSOR:
                if (LOWORD(lp) == HTCLIENT) {
                    ::SetCursor(ResolveCursor(cursor_shape_));
                    return TRUE;
                }
                break;
            case WM_PAINT:
                if (cb_.on_paint) {
                    cb_.on_paint(cb_.user_ctx, hwnd);
                    ::ValidateRect(hwnd, nullptr);
                    return 0;
                }
                {
                    PAINTSTRUCT ps{};
                    ::BeginPaint(hwnd, &ps);
                    ::EndPaint(hwnd, &ps);
                }
                return 0;
            case WM_MOUSEMOVE:
                if (!tracking_leave_) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    if (::TrackMouseEvent(&tme)) tracking_leave_ = true;
                }
                if (cb_.on_mouse_move) {
                    cb_.on_mouse_move(cb_.user_ctx,
                                      static_cast<float>(GET_X_LPARAM(lp)),
                                      static_cast<float>(GET_Y_LPARAM(lp)));
                }
                return 0;
            case WM_MOUSELEAVE:
                tracking_leave_ = false;
                if (cb_.on_mouse_leave) {
                    cb_.on_mouse_leave(cb_.user_ctx);
                }
                return 0;
            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
                if (cb_.on_mouse_button) {
                    cb_.on_mouse_button(cb_.user_ctx, qv::core::MouseButton::Left,
                                        msg == WM_LBUTTONDOWN,
                                        static_cast<float>(GET_X_LPARAM(lp)),
                                        static_cast<float>(GET_Y_LPARAM(lp)));
                }
                return 0;
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP:
                if (cb_.on_mouse_button) {
                    cb_.on_mouse_button(cb_.user_ctx, qv::core::MouseButton::Right,
                                        msg == WM_RBUTTONDOWN,
                                        static_cast<float>(GET_X_LPARAM(lp)),
                                        static_cast<float>(GET_Y_LPARAM(lp)));
                }
                return 0;
            case WM_MOUSEWHEEL:
                if (cb_.on_mouse_wheel) {
                    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                    ::ScreenToClient(hwnd, &pt);
                    const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / static_cast<float>(WHEEL_DELTA);
                    cb_.on_mouse_wheel(cb_.user_ctx, delta, static_cast<float>(pt.x), static_cast<float>(pt.y));
                }
                return 0;
            default:
                break;
        }
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    }

    PopupCallbacks         cb_{};
    HWND                   hwnd_ = nullptr;
    int32_t                last_w_ = 0;
    int32_t                last_h_ = 0;
    bool                   visible_ = false;
    bool                   tracking_leave_ = false;
    bool                   backdrop_initialized_ = false;
    int32_t                last_style_ = 0;
    bool                   last_glass_ = true;
    bool                   last_dark_ = true;
    bool                   last_rounded_ = true;
    qv::core::CursorShape  cursor_shape_ = qv::core::CursorShape::Default;
};

} // namespace

std::unique_ptr<IPopupWindow> CreateWin32PopupWindow(void* owner_hwnd, const PopupCallbacks& cb) {
    return std::make_unique<Win32PopupWindow>(static_cast<HWND>(owner_hwnd), cb);
}

bool GetWindowClientScreenRectPx(void* native_hwnd, int32_t out_rect[4]) noexcept {
    if (!native_hwnd || !out_rect) return false;
    HWND hwnd = static_cast<HWND>(native_hwnd);
    RECT rc{};
    if (!::GetClientRect(hwnd, &rc)) return false;
    POINT tl{rc.left, rc.top};
    POINT br{rc.right, rc.bottom};
    if (!::ClientToScreen(hwnd, &tl) || !::ClientToScreen(hwnd, &br)) return false;
    out_rect[0] = tl.x;
    out_rect[1] = tl.y;
    out_rect[2] = br.x - tl.x;
    out_rect[3] = br.y - tl.y;
    return true;
}

bool QueryMonitorWorkAreaAtPointPx(int32_t screen_x, int32_t screen_y,
                                   int32_t out_rect[4], float* out_dpi_scale) noexcept {
    if (!out_rect) return false;
    POINT pt{screen_x, screen_y};
    HMONITOR mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!::GetMonitorInfoW(mon, &mi)) return false;
    out_rect[0] = mi.rcWork.left;
    out_rect[1] = mi.rcWork.top;
    out_rect[2] = mi.rcWork.right - mi.rcWork.left;
    out_rect[3] = mi.rcWork.bottom - mi.rcWork.top;
    if (out_dpi_scale) {
        using PFN_GetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static PFN_GetDpiForMonitor s_fn = nullptr;
        static std::once_flag s_once;
        std::call_once(s_once, []() {
            HMODULE shc = detail::LoadSysDll(L"shcore.dll");
            if (shc) {
                s_fn = reinterpret_cast<PFN_GetDpiForMonitor>(
                    reinterpret_cast<void*>(::GetProcAddress(shc, "GetDpiForMonitor")));
            }
        });
        UINT dx = 96u, dy = 96u;
        if (s_fn && SUCCEEDED(s_fn(mon, 0, &dx, &dy)) && dx > 0u) {
            *out_dpi_scale = static_cast<float>(dx) / 96.0f;
        } else {
            *out_dpi_scale = 1.0f;
        }
    }
    return true;
}

} // namespace qv::pal
