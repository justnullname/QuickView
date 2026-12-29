#include "win_window_input.h"
#include <windowsx.h>

#undef MOD_ALT
#undef MOD_CONTROL
#undef MOD_SHIFT
#undef MOD_WIN

namespace qv::pal::detail {

uint8_t QueryModKeys() noexcept {
    uint8_t mods = qv::core::MOD_NONE;
    if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= qv::core::MOD_CTRL;
    if ((::GetKeyState(VK_SHIFT) & 0x8000) != 0) mods |= qv::core::MOD_SHIFT;
    if ((::GetKeyState(VK_MENU) & 0x8000) != 0) mods |= qv::core::MOD_ALT;
    if ((::GetKeyState(VK_LWIN) & 0x8000) != 0 || (::GetKeyState(VK_RWIN) & 0x8000) != 0) {
        mods |= qv::core::MOD_WIN;
    }
    return mods;
}

void EmitSimpleInputEvent(const WindowCallbacks& cb,
                          qv::core::InputEventType type,
                          bool window_active) noexcept {
    if (!cb.on_input) return;
    qv::core::InputEvent ev{};
    ev.type = type;
    ev.timestamp_ms = SteadyClockMs();
    ev.mods = QueryModKeys();
    ev.window_was_active = window_active;
    cb.on_input(cb.user_ctx, ev);
}

void ArmTrackMouseLeave(HWND hwnd, bool& io_tracking) noexcept {
    if (io_tracking || !hwnd) return;
    TRACKMOUSEEVENT tme{};
    tme.cbSize = sizeof(tme);
    tme.dwFlags = TME_LEAVE;
    tme.hwndTrack = hwnd;
    if (::TrackMouseEvent(&tme) != FALSE) {
        io_tracking = true;
    }
}

bool IsCursorOccludedByOtherWindow(HWND hwnd, LPARAM client_lp) noexcept {
    if (!hwnd) return false;
    POINT pt{GET_X_LPARAM(client_lp), GET_Y_LPARAM(client_lp)};
    if (::ClientToScreen(hwnd, &pt) == FALSE) return false;
    HWND top = ::WindowFromPoint(pt);
    if (top == hwnd) return false;
    return (top == nullptr) || (::GetAncestor(top, GA_ROOT) != hwnd);
}

void HandleWin32MouseMove(HWND hwnd,
                          LPARAM lp,
                          float dpi_scale,
                          bool window_active,
                          bool& io_tracking,
                          const WindowCallbacks& cb) noexcept {
    if (!window_active && IsCursorOccludedByOtherWindow(hwnd, lp)) {
        io_tracking = false;
        EmitSimpleInputEvent(cb, qv::core::InputEventType::MouseLeave, window_active);
        return;
    }

    ArmTrackMouseLeave(hwnd, io_tracking);
    if (!cb.on_input) return;

    const float scale = (dpi_scale > 0.0f) ? dpi_scale : 1.0f;
    qv::core::InputEvent ev{};
    ev.type = qv::core::InputEventType::MouseMove;
    ev.timestamp_ms = SteadyClockMs();
    ev.button = qv::core::MouseButton::None;
    ev.mods = QueryModKeys();
    ev.x_dip = static_cast<float>(GET_X_LPARAM(lp)) / scale;
    ev.y_dip = static_cast<float>(GET_Y_LPARAM(lp)) / scale;
    ev.window_was_active = window_active;
    cb.on_input(cb.user_ctx, ev);
}

void HandleWin32MouseLeave(bool& io_tracking,
                           bool window_active,
                           const WindowCallbacks& cb) noexcept {
    io_tracking = false;
    EmitSimpleInputEvent(cb, qv::core::InputEventType::MouseLeave, window_active);
}

void ApplyWin32CursorShape(qv::core::CursorShape shape) noexcept {
    LPCWSTR res = IDC_ARROW;
    if (shape == qv::core::CursorShape::Hand) {
        res = IDC_HAND;
    } else if (shape == qv::core::CursorShape::SizeAll) {
        res = IDC_SIZEALL;
    } else if (shape == qv::core::CursorShape::SizeNS) {
        res = IDC_SIZENS;
    } else if (shape == qv::core::CursorShape::IBeam) {
        res = IDC_IBEAM;
    } else if (shape == qv::core::CursorShape::SizeWE) {
        res = IDC_SIZEWE;
    } else if (shape == qv::core::CursorShape::Crosshair) {
        res = IDC_CROSS;
    }
    ::SetCursor(::LoadCursorW(nullptr, res));
}

} // namespace qv::pal::detail
