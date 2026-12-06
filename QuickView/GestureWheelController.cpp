#include "pch.h"
#include "GestureWheelController.h"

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

namespace QuickView {

void GestureWheelController::InitCommon(
    POINT originPt,
    POINT currentPt,
    float winW,
    float winH,
    float dpiScale,
    int sectorCount,
    bool crossingMode,
    std::span<const MouseActionTarget> actions) noexcept
{
    m_dpiScale = (dpiScale > 0.5f) ? dpiScale : 1.0f;
    m_sectorCount = GestureWheelMath::NormalizeSectorCount(sectorCount);
    m_crossingMode = crossingMode;
    m_originPt = originPt;

    m_innerRadiusPx = GestureWheelMath::kInnerDeadzoneDip * m_dpiScale;
    m_outerRadiusPx = GestureWheelMath::GetOuterRadiusDip(m_sectorCount) * m_dpiScale;
    m_triggerRadiusPx = m_outerRadiusPx + GestureWheelMath::kCrossingMarginDip * m_dpiScale;

    const float marginPx = GestureWheelMath::kViewportEdgeMarginDip * m_dpiScale;
    m_visualCenter = GestureWheelMath::ClampVisualCenter(originPt, winW, winH, m_outerRadiusPx, marginPx);

    m_slotActions.fill(MouseActionTarget::None);
    const size_t copyCount = (std::min)(actions.size(), static_cast<size_t>(m_sectorCount));
    for (size_t i = 0; i < copyCount; ++i) {
        const MouseActionTarget act = actions[i];
        m_slotActions[i] = IsGestureWheelSlotActionAllowed(act) ? act : MouseActionTarget::None;
    }

    const float dx = static_cast<float>(currentPt.x - m_originPt.x);
    const float dy = static_cast<float>(currentPt.y - m_originPt.y);
    m_lastOffset = D2D1::Point2F(dx, dy);
    m_activeSector = GestureWheelMath::ResolveSector(dx, dy, m_sectorCount, m_innerRadiusPx);
    m_active = true;
}

void GestureWheelController::Begin(
    POINT originPt,
    POINT currentPt,
    float winW,
    float winH,
    float dpiScale,
    uint32_t triggerBtn,
    int sectorCount,
    bool crossingMode,
    std::span<const MouseActionTarget> actions) noexcept
{
    m_activationMode = GestureWheelActivationMode::MouseDrag;
    m_triggerBtn = triggerBtn;
    m_triggerHotkeyVk = 0;
    InitCommon(originPt, currentPt, winW, winH, dpiScale, sectorCount, crossingMode, actions);
}

void GestureWheelController::BeginFromHotkey(
    POINT originPt,
    float winW,
    float winH,
    float dpiScale,
    uint32_t hotkeyVk,
    int sectorCount,
    bool crossingMode,
    std::span<const MouseActionTarget> actions) noexcept
{
    m_activationMode = GestureWheelActivationMode::HotkeyHold;
    m_triggerBtn = 0;
    m_triggerHotkeyVk = hotkeyVk;
    InitCommon(originPt, originPt, winW, winH, dpiScale, sectorCount, crossingMode, actions);
}

void GestureWheelController::PromoteToSticky() noexcept {
    if (!m_active || m_activationMode != GestureWheelActivationMode::HotkeyHold) {
        return;
    }
    m_activationMode = GestureWheelActivationMode::HotkeySticky;
    m_crossingMode = false;
    // Align offset with visualCenter so visual click selection matches sector geometry at edges.
    const float absX = static_cast<float>(m_originPt.x) + m_lastOffset.x;
    const float absY = static_cast<float>(m_originPt.y) + m_lastOffset.y;
    const float dx = absX - m_visualCenter.x;
    const float dy = absY - m_visualCenter.y;
    m_lastOffset = D2D1::Point2F(dx, dy);
    m_activeSector = GestureWheelMath::ResolveSector(dx, dy, m_sectorCount, m_innerRadiusPx);
}

GestureWheelUpdateResult GestureWheelController::UpdateCursor(
    POINT currentPt,
    MouseActionTarget& outTriggeredAction) noexcept
{
    outTriggeredAction = MouseActionTarget::None;
    if (!m_active) {
        return GestureWheelUpdateResult::Unchanged;
    }

    const float refX = (m_activationMode == GestureWheelActivationMode::HotkeySticky)
        ? m_visualCenter.x
        : static_cast<float>(m_originPt.x);
    const float refY = (m_activationMode == GestureWheelActivationMode::HotkeySticky)
        ? m_visualCenter.y
        : static_cast<float>(m_originPt.y);

    const float dx = static_cast<float>(currentPt.x) - refX;
    const float dy = static_cast<float>(currentPt.y) - refY;
    const bool offsetMoved = (std::fabs(dx - m_lastOffset.x) > 0.25f) || (std::fabs(dy - m_lastOffset.y) > 0.25f);
    const int prevSector = m_activeSector;

    m_lastOffset = D2D1::Point2F(dx, dy);
    m_activeSector = GestureWheelMath::ResolveSector(dx, dy, m_sectorCount, m_innerRadiusPx);

    if (m_crossingMode && m_activeSector >= 0 &&
        GestureWheelMath::HasCrossedTriggerRing(dx, dy, m_triggerRadiusPx))
    {
        const MouseActionTarget slotAction = m_slotActions[static_cast<size_t>(m_activeSector)];
        if (slotAction != MouseActionTarget::None) {
            outTriggeredAction = slotAction;
            Cancel();
            return GestureWheelUpdateResult::TriggeredAndClosed;
        }
    }

    if (prevSector != m_activeSector || offsetMoved) {
        return GestureWheelUpdateResult::HighlightChanged;
    }
    return GestureWheelUpdateResult::Unchanged;
}

bool GestureWheelController::CommitOnRelease(MouseActionTarget& outAction) noexcept {
    outAction = MouseActionTarget::None;
    if (!m_active) {
        return false;
    }

    MouseActionTarget selected = MouseActionTarget::None;
    if (m_activeSector >= 0 && m_activeSector < m_sectorCount) {
        selected = m_slotActions[static_cast<size_t>(m_activeSector)];
    }

    Cancel();

    if (selected == MouseActionTarget::None) {
        return false;
    }
    outAction = selected;
    return true;
}

void GestureWheelController::Cancel() noexcept {
    m_active = false;
    m_activeSector = -1;
    m_activationMode = GestureWheelActivationMode::MouseDrag;
    m_triggerBtn = 0;
    m_triggerHotkeyVk = 0;
    m_lastOffset = D2D1::Point2F(0.0f, 0.0f);
}

void GestureWheelController::SyncToOverlay(GestureWheelOverlayState& outState) const noexcept {
    outState.active = m_active;
    if (!m_active) {
        outState.activeSector = -1;
        return;
    }
    outState.sectorCount = m_sectorCount;
    outState.activeSector = m_activeSector;
    outState.centerClient = m_visualCenter;
    outState.cursorOffset = m_lastOffset;
    outState.innerRadiusPx = m_innerRadiusPx;
    outState.outerRadiusPx = m_outerRadiusPx;
    outState.triggerRadiusPx = m_triggerRadiusPx;
    outState.crossingMode = m_crossingMode;
    outState.slotActions = m_slotActions;
}

} // namespace QuickView
