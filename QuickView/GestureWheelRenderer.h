#pragma once
#include "pch.h"
#include "EditState.h"
#include "GeekGlass.h"
#include "GeekIconLibrary.h"
#include "ThemePalette.h"
#include <array>
#include <span>

/*
 * QuickView - GestureWheelRenderer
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

namespace QuickView::UI {

struct GestureWheelRenderCache {
    ID2D1Factory* cachedFactory = nullptr;
    int cachedSectorCount = 0;
    float cachedInnerR = 0.0f;
    float cachedOuterR = 0.0f;
    float cachedRimScale = 0.0f;
    std::array<ComPtr<ID2D1PathGeometry>, 8> sectorGeos{};
    std::array<ComPtr<ID2D1PathGeometry>, 8> rimArcGeos{};
    ComPtr<ID2D1StrokeStyle> dashedStroke;

    ID2D1DeviceContext* cachedBrushDc = nullptr;
    ComPtr<ID2D1SolidColorBrush> workBrush;
    ComPtr<ID2D1SolidColorBrush> accentBrush;
    ComPtr<ID2D1SolidColorBrush> textBrush;
    ComPtr<ID2D1SolidColorBrush> dimTextBrush;

    IDWriteFactory* cachedDWriteFactory = nullptr;
    float cachedFontScale = 0.0f;
    ComPtr<IDWriteTextFormat> labelFormat;
    ComPtr<IDWriteTextFormat> centerFormat;
    ComPtr<IDWriteInlineObject> ellipsisSign;

    void Reset() noexcept {
        cachedFactory = nullptr;
        cachedSectorCount = 0;
        cachedInnerR = 0.0f;
        cachedOuterR = 0.0f;
        cachedRimScale = 0.0f;
        for (auto& g : sectorGeos) {
            g.Reset();
        }
        for (auto& g : rimArcGeos) {
            g.Reset();
        }
        dashedStroke.Reset();
        cachedBrushDc = nullptr;
        workBrush.Reset();
        accentBrush.Reset();
        textBrush.Reset();
        dimTextBrush.Reset();
        cachedDWriteFactory = nullptr;
        cachedFontScale = 0.0f;
        labelFormat.Reset();
        centerFormat.Reset();
        ellipsisSign.Reset();
    }
};

struct GestureWheelDrawParams {
    D2D1_POINT_2F center{ 0.0f, 0.0f };
    float innerRadiusPx = 28.0f;
    float outerRadiusPx = 114.0f;
    float triggerRadiusPx = 120.0f;
    int sectorCount = 4;
    int activeSector = -1;
    std::span<const MouseActionTarget> slotActions{};
    float uiScale = 1.0f;
    bool editorMode = false;
    bool crossingMode = false;
    D2D1_POINT_2F cursorOffset{ 0.0f, 0.0f };
    float viewportHeight = 0.0f;
    const wchar_t* centerHintText = nullptr;

    // Optional GeekGlass integration (follows Toolbar opacity & global glass config)
    GeekGlass::GeekGlassEngine* glassEngine = nullptr;
    GeekGlass::GeekGlassEngine* pillGlassEngine = nullptr;
    ID2D1CommandList* bgCommandList = nullptr;
    D2D1_MATRIX_3X2_F bgTransform = D2D1::Matrix3x2F::Identity();
};

// Maps a MouseActionTarget to its corresponding vector icon glyph, rotation angle, and horizontal mirror flag.
const GeekIcons::VectorIcon* GetMouseActionVectorIcon(
    MouseActionTarget act,
    float& outRotationDeg,
    bool& outFlipX) noexcept;

// Builds a closed annular sector geometry centered at (0, 0).
bool BuildRingSectorGeometry(
    ID2D1Factory* factory,
    float innerR,
    float outerR,
    float startAngleRad,
    float endAngleRad,
    ComPtr<ID2D1PathGeometry>& outGeo) noexcept;

// Renders the frosted radial 4/8-direction gesture wheel (shared by runtime overlay and settings editor).
void DrawRadialGestureWheel(
    ID2D1DeviceContext* dc,
    IDWriteFactory* dwriteFactory,
    GestureWheelRenderCache& cache,
    const Theme::ThemePalette& pal,
    const GestureWheelDrawParams& params);

} // namespace QuickView::UI
