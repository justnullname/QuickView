#pragma once
#include "qv_pal/platform.h"
#include <windows.h>
#include <cstdint>

namespace qv::pal::detail {

// Queries Win32 Ctrl/Shift/Alt/Win modifier bitmask into qv::core::ModKeyFlags.
uint8_t QueryModKeys() noexcept;

// Emits a simple non-positional input event (MouseLeave, ImeStart, ImeEnd, FocusLost, CaptureLost).
void EmitSimpleInputEvent(const WindowCallbacks& cb,
                          qv::core::InputEventType type,
                          bool window_active) noexcept;

// Arms TrackMouseEvent(TME_LEAVE) once per hover session.
void ArmTrackMouseLeave(HWND hwnd, bool& io_tracking) noexcept;

// Returns true when the client-coordinate cursor is occluded by another top-level window.
bool IsCursorOccludedByOtherWindow(HWND hwnd, LPARAM client_lp) noexcept;

// Handles WM_MOUSEMOVE: checks unfocused foreground occlusion via WindowFromPoint,
// arms TME_LEAVE, and emits MouseMove or MouseLeave.
void HandleWin32MouseMove(HWND hwnd,
                          LPARAM lp,
                          float dpi_scale,
                          bool window_active,
                          bool& io_tracking,
                          const WindowCallbacks& cb) noexcept;

// Handles WM_MOUSELEAVE: clears tracking state and emits InputEventType::MouseLeave.
void HandleWin32MouseLeave(bool& io_tracking,
                           bool window_active,
                           const WindowCallbacks& cb) noexcept;

// Applies logical CursorShape via USER32 LoadCursorW + SetCursor.
void ApplyWin32CursorShape(qv::core::CursorShape shape) noexcept;

} // namespace qv::pal::detail
