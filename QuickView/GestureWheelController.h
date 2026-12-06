#pragma once
#include "pch.h"
#include "AppContext.h"
#include "EditState.h"
#include <cmath>
#include <span>

/*
 * QuickView - GestureWheelController
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

// ============================================================================
// GestureWheelController - Radial 4/8-Direction Mouse Gesture Wheel
// ============================================================================
// Zero-allocation POD controller + pure inline geometry math:
//   - Inner cancel deadzone (28 DIP): returning cursor inside cancels safely.
//   - 4-way (90 deg sectors) and 8-way (45 deg sectors), clockwise from Up.
//   - Supports both Release-to-Trigger and Crossing-to-Trigger modes.
//   - Visual center clamps to viewport bounds while sector resolution always
//     uses relative pointer displacement from originPt to avoid edge inversion.
// ============================================================================

namespace QuickView {

namespace GestureWheelMath {

inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kTwoPi = kPi * 2.0f;
inline constexpr float kInnerDeadzoneDip = 28.0f;
inline constexpr float kOuterRadius4Dip = 114.0f;
inline constexpr float kOuterRadius8Dip = 138.0f;
inline constexpr float kCrossingMarginDip = 6.0f;
inline constexpr float kViewportEdgeMarginDip = 14.0f;

inline int NormalizeSectorCount(int sectorCount) noexcept {
    return (sectorCount == 8) ? 8 : 4;
}

inline float GetOuterRadiusDip(int sectorCount) noexcept {
    return (NormalizeSectorCount(sectorCount) == 8) ? kOuterRadius8Dip : kOuterRadius4Dip;
}

inline D2D1_POINT_2F ClampVisualCenter(
    POINT originPt,
    float winW,
    float winH,
    float outerRadiusPx,
    float marginPx) noexcept
{
    const float pad = (std::max)(0.0f, outerRadiusPx + marginPx);
    float cx = static_cast<float>(originPt.x);
    float cy = static_cast<float>(originPt.y);

    if (winW <= pad * 2.0f) {
        cx = winW * 0.5f;
    } else {
        cx = std::clamp(cx, pad, winW - pad);
    }

    if (winH <= pad * 2.0f) {
        cy = winH * 0.5f;
    } else {
        cy = std::clamp(cy, pad, winH - pad);
    }

    return D2D1::Point2F(cx, cy);
}

// Resolves cursor offset (dx, dy) into [0..sectorCount-1] clockwise from Up (-90 deg),
// or returns -1 when inside the central cancel deadzone.
inline int ResolveSector(float dx, float dy, int sectorCount, float innerRadiusPx) noexcept {
    const float rSq = dx * dx + dy * dy;
    const float inner = (std::max)(0.0f, innerRadiusPx);
    if (rSq <= inner * inner) {
        return -1;
    }

    const int n = NormalizeSectorCount(sectorCount);
    const float sectorAngle = kTwoPi / static_cast<float>(n);
    const float halfSector = sectorAngle * 0.5f;

    // atan2(dy, dx): Up is -pi/2, Right is 0, Down is +pi/2, Left is +/-pi.
    const float angle = std::atan2(dy, dx);
    float shifted = angle + kPi * 0.5f + halfSector;
    while (shifted < 0.0f) shifted += kTwoPi;
    while (shifted >= kTwoPi) shifted -= kTwoPi;

    const int idx = static_cast<int>(shifted / sectorAngle) % n;
    return (idx >= 0 && idx < n) ? idx : 0;
}

inline bool HasCrossedTriggerRing(float dx, float dy, float triggerRadiusPx) noexcept {
    const float tr = (std::max)(1.0f, triggerRadiusPx);
    return (dx * dx + dy * dy) >= (tr * tr);
}

} // namespace GestureWheelMath

enum class GestureWheelUpdateResult : uint8_t {
    Unchanged = 0,
    HighlightChanged = 1,
    TriggeredAndClosed = 2
};

enum class GestureWheelActivationMode : uint8_t {
    MouseDrag = 0,
    HotkeyHold = 1,
    HotkeySticky = 2
};

class GestureWheelController {
public:
    GestureWheelController() noexcept = default;

    void Begin(
        POINT originPt,
        POINT currentPt,
        float winW,
        float winH,
        float dpiScale,
        uint32_t triggerBtn,
        int sectorCount,
        bool crossingMode,
        std::span<const MouseActionTarget> actions) noexcept;

    void BeginFromHotkey(
        POINT originPt,
        float winW,
        float winH,
        float dpiScale,
        uint32_t hotkeyVk,
        int sectorCount,
        bool crossingMode,
        std::span<const MouseActionTarget> actions) noexcept;

    void PromoteToSticky() noexcept;

    GestureWheelUpdateResult UpdateCursor(
        POINT currentPt,
        MouseActionTarget& outTriggeredAction) noexcept;

    bool CommitOnRelease(MouseActionTarget& outAction) noexcept;
    void Cancel() noexcept;

    bool IsActive() const noexcept { return m_active; }
    GestureWheelActivationMode GetActivationMode() const noexcept { return m_activationMode; }
    bool IsMouseDrag() const noexcept { return m_activationMode == GestureWheelActivationMode::MouseDrag; }
    bool IsHotkeyHold() const noexcept { return m_activationMode == GestureWheelActivationMode::HotkeyHold; }
    bool IsHotkeySticky() const noexcept { return m_activationMode == GestureWheelActivationMode::HotkeySticky; }
    uint32_t GetTriggerButton() const noexcept { return m_triggerBtn; }
    uint32_t GetTriggerHotkeyVk() const noexcept { return m_triggerHotkeyVk; }
    POINT GetOriginPt() const noexcept { return m_originPt; }
    int GetSectorCount() const noexcept { return m_sectorCount; }
    int GetActiveSector() const noexcept { return m_activeSector; }
    bool IsCrossingMode() const noexcept { return m_crossingMode; }
    D2D1_POINT_2F GetVisualCenter() const noexcept { return m_visualCenter; }
    float GetInnerRadiusPx() const noexcept { return m_innerRadiusPx; }
    float GetOuterRadiusPx() const noexcept { return m_outerRadiusPx; }
    float GetTriggerRadiusPx() const noexcept { return m_triggerRadiusPx; }

    void SyncToOverlay(GestureWheelOverlayState& outState) const noexcept;

private:
    void InitCommon(
        POINT originPt,
        POINT currentPt,
        float winW,
        float winH,
        float dpiScale,
        int sectorCount,
        bool crossingMode,
        std::span<const MouseActionTarget> actions) noexcept;

    bool m_active = false;
    bool m_crossingMode = false;
    GestureWheelActivationMode m_activationMode = GestureWheelActivationMode::MouseDrag;
    uint32_t m_triggerBtn = 0;
    uint32_t m_triggerHotkeyVk = 0;
    int m_sectorCount = 4;
    int m_activeSector = -1;
    float m_dpiScale = 1.0f;
    POINT m_originPt{ 0, 0 };
    D2D1_POINT_2F m_visualCenter{ 0.0f, 0.0f };
    D2D1_POINT_2F m_lastOffset{ 0.0f, 0.0f };
    float m_innerRadiusPx = GestureWheelMath::kInnerDeadzoneDip;
    float m_outerRadiusPx = GestureWheelMath::kOuterRadius4Dip;
    float m_triggerRadiusPx = GestureWheelMath::kOuterRadius4Dip + GestureWheelMath::kCrossingMarginDip;
    std::array<MouseActionTarget, 8> m_slotActions{};
};

} // namespace QuickView
