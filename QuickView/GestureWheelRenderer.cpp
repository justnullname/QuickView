#include "pch.h"
#include "GestureWheelRenderer.h"
#include "GestureWheelController.h"
#include "GeekIconRenderer.h"
#include "AppStrings.h"
#include <cmath>

extern AppConfig g_config;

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

namespace {

inline D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float alpha) noexcept {
    c.a = alpha;
    return c;
}

void EnsureGeometryCache(
    ID2D1DeviceContext* dc,
    GestureWheelRenderCache& cache,
    int sectorCount,
    float innerR,
    float outerR,
    float uiScale) noexcept
{
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;

    const bool factoryMismatch = (cache.cachedFactory != factory.Get());
    const bool dimsMismatch =
        (cache.cachedSectorCount != sectorCount) ||
        (std::fabs(cache.cachedInnerR - innerR) > 0.25f) ||
        (std::fabs(cache.cachedOuterR - outerR) > 0.25f) ||
        (std::fabs(cache.cachedRimScale - uiScale) > 0.02f);

    if (factoryMismatch) {
        cache.dashedStroke.Reset();
        D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND,
            10.0f,
            D2D1_DASH_STYLE_DASH,
            0.0f);
        static constexpr float kDashes[] = { 3.0f, 3.0f };
        props.dashStyle = D2D1_DASH_STYLE_CUSTOM;
        factory->CreateStrokeStyle(&props, kDashes, 2, &cache.dashedStroke);
    }

    if (!factoryMismatch && !dimsMismatch) {
        return;
    }

    cache.cachedFactory = factory.Get();
    cache.cachedSectorCount = sectorCount;
    cache.cachedInnerR = innerR;
    cache.cachedOuterR = outerR;
    cache.cachedRimScale = uiScale;
    for (auto& g : cache.sectorGeos) {
        g.Reset();
    }
    for (auto& g : cache.rimArcGeos) {
        g.Reset();
    }

    const float sectorAngle = GestureWheelMath::kTwoPi / static_cast<float>(sectorCount);
    const float halfSector = sectorAngle * 0.5f;
    const float rRim = (std::max)(innerR + 1.0f, outerR - 1.0f * uiScale);
    for (int i = 0; i < sectorCount; ++i) {
        const float centerAngle = -GestureWheelMath::kPi * 0.5f + static_cast<float>(i) * sectorAngle;
        BuildRingSectorGeometry(
            factory.Get(),
            innerR,
            outerR,
            centerAngle - halfSector,
            centerAngle + halfSector,
            cache.sectorGeos[static_cast<size_t>(i)]);

        const float a0 = centerAngle - halfSector + 0.02f;
        const float a1 = centerAngle + halfSector - 0.02f;
        ComPtr<ID2D1PathGeometry> arcGeo;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(factory->CreatePathGeometry(&arcGeo)) && SUCCEEDED(arcGeo->Open(&sink))) {
            sink->BeginFigure(
                D2D1::Point2F(rRim * std::cos(a0), rRim * std::sin(a0)),
                D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(rRim * std::cos(a1), rRim * std::sin(a1)),
                D2D1::SizeF(rRim, rRim),
                0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE,
                D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close())) {
                cache.rimArcGeos[static_cast<size_t>(i)] = std::move(arcGeo);
            }
        }
    }
}

bool EnsureBrushCache(
    ID2D1DeviceContext* dc,
    GestureWheelRenderCache& cache,
    const Theme::ThemePalette& pal) noexcept
{
    if (!dc) return false;
    if (cache.cachedBrushDc != dc || !cache.workBrush || !cache.accentBrush || !cache.textBrush || !cache.dimTextBrush) {
        cache.cachedBrushDc = dc;
        cache.workBrush.Reset();
        cache.accentBrush.Reset();
        cache.textBrush.Reset();
        cache.dimTextBrush.Reset();
        if (FAILED(dc->CreateSolidColorBrush(pal.text, &cache.workBrush)) ||
            FAILED(dc->CreateSolidColorBrush(pal.accentFill, &cache.accentBrush)) ||
            FAILED(dc->CreateSolidColorBrush(pal.text, &cache.textBrush)) ||
            FAILED(dc->CreateSolidColorBrush(pal.textDim, &cache.dimTextBrush)))
        {
            return false;
        }
    } else {
        cache.accentBrush->SetColor(pal.accentFill);
        cache.textBrush->SetColor(pal.text);
        cache.dimTextBrush->SetColor(pal.textDim);
    }
    return true;
}

void EnsureTextCache(
    IDWriteFactory* dwriteFactory,
    GestureWheelRenderCache& cache,
    float uiScale) noexcept
{
    if (!dwriteFactory) return;
    const float s = (uiScale > 0.5f) ? uiScale : 1.0f;
    if (cache.cachedDWriteFactory == dwriteFactory &&
        std::fabs(cache.cachedFontScale - s) <= 0.02f &&
        cache.labelFormat && cache.centerFormat)
    {
        return;
    }

    cache.cachedDWriteFactory = dwriteFactory;
    cache.cachedFontScale = s;
    cache.labelFormat.Reset();
    cache.centerFormat.Reset();
    cache.ellipsisSign.Reset();

    const float labelSize = 10.5f * s;
    if (SUCCEEDED(dwriteFactory->CreateTextFormat(
        L"Segoe UI",
        nullptr,
        DWRITE_FONT_WEIGHT_MEDIUM,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        labelSize,
        L"",
        &cache.labelFormat)))
    {
        cache.labelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        cache.labelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        cache.labelFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(cache.labelFormat.Get(), &cache.ellipsisSign))) {
            DWRITE_TRIMMING trimming{};
            trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            cache.labelFormat->SetTrimming(&trimming, cache.ellipsisSign.Get());
        }
    }

    const float centerSize = 11.5f * s;
    if (SUCCEEDED(dwriteFactory->CreateTextFormat(
        L"Segoe UI",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        centerSize,
        L"",
        &cache.centerFormat)))
    {
        cache.centerFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        cache.centerFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        cache.centerFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
}

} // namespace

const GeekIcons::VectorIcon* GetMouseActionVectorIcon(
    MouseActionTarget act,
    float& outRotationDeg,
    bool& outFlipX) noexcept
{
    outRotationDeg = 0.0f;
    outFlipX = false;

    switch (act) {
        case MouseActionTarget::None:
            return nullptr;
        case MouseActionTarget::NavNext:
        case MouseActionTarget::NavNextFolder:
            return &GeekIcons::SkipFwdVector;
        case MouseActionTarget::NavPrev:
        case MouseActionTarget::NavPrevFolder:
            return &GeekIcons::SkipBackVector;
        case MouseActionTarget::NavFirst:
            outRotationDeg = 180.0f;
            return &GeekIcons::ChevronVector;
        case MouseActionTarget::NavLast:
            return &GeekIcons::ChevronVector;
        case MouseActionTarget::ZoomIn:
        case MouseActionTarget::ZoomInFine:
            return &GeekIcons::ZoomInVector;
        case MouseActionTarget::ZoomOut:
        case MouseActionTarget::ZoomOutFine:
            return &GeekIcons::ZoomOutVector;
        case MouseActionTarget::Zoom100:
        case MouseActionTarget::ZoomFit:
        case MouseActionTarget::ZoomFitWindow:
        case MouseActionTarget::ZoomFill:
        case MouseActionTarget::SmartZoom:
            return &GeekIcons::RestoreVector;
        case MouseActionTarget::RotateCW:
            return &GeekIcons::TransformVector;
        case MouseActionTarget::RotateCCW:
            outFlipX = true;
            return &GeekIcons::TransformVector;
        case MouseActionTarget::FlipH:
            return &GeekIcons::FlipVector;
        case MouseActionTarget::FlipV:
            outRotationDeg = 90.0f;
            return &GeekIcons::FlipVector;
        case MouseActionTarget::ToggleFullscreen:
            return &GeekIcons::MaximizeVector;
        case MouseActionTarget::ToggleGallery:
        case MouseActionTarget::ToggleFilmstrip:
            return &GeekIcons::GalleryVector;
        case MouseActionTarget::ToggleInfoPanel:
        case MouseActionTarget::ToggleExifPanel:
            return &GeekIcons::InfoVector;
        case MouseActionTarget::ToggleMinimap:
            return &GeekIcons::NavigationVector;
        case MouseActionTarget::ToggleSpan:
            return &GeekIcons::LayoutVector;
        case MouseActionTarget::ToggleSlideshow:
        case MouseActionTarget::ToggleAnimation:
            return &GeekIcons::PlayVector;
        case MouseActionTarget::NextFrameOrPage:
            return &GeekIcons::SkipFwdVector;
        case MouseActionTarget::PrevFrameOrPage:
            return &GeekIcons::SkipBackVector;
        case MouseActionTarget::ToggleBookMode:
            return &GeekIcons::BookVector;
        case MouseActionTarget::ToggleCompare:
        case MouseActionTarget::ComparePair:
            return &GeekIcons::CompareToggleVector;
        case MouseActionTarget::OpenFile:
            return &GeekIcons::OpenVector;
        case MouseActionTarget::EditFile:
            return &GeekIcons::EditVector;
        case MouseActionTarget::CopyPixels:
        case MouseActionTarget::CopyFileItem:
            return &GeekIcons::CopyVector;
        case MouseActionTarget::CopyFilePath:
            return &GeekIcons::LinkVector;
        case MouseActionTarget::ShowInExplorer:
            return &GeekIcons::ExplorerVector;
        case MouseActionTarget::EnterCropMode:
            return &GeekIcons::CropVector;
        case MouseActionTarget::DeleteFile:
            return &GeekIcons::DeleteVector;
        case MouseActionTarget::RenameFile:
            return &GeekIcons::RenameVector;
        case MouseActionTarget::SaveAs:
            return &GeekIcons::SaveVector;
        case MouseActionTarget::Undo:
            return &GeekIcons::BackVector;
        case MouseActionTarget::AlwaysOnTop:
            return &GeekIcons::PinVector;
        case MouseActionTarget::RenderRaw:
            return &GeekIcons::RawVector;
        case MouseActionTarget::ToggleOverlay:
            return &GeekIcons::PassthroughVector;
        case MouseActionTarget::OcrText:
            return &GeekIcons::OcrVector;
        case MouseActionTarget::AiAction:
        case MouseActionTarget::SuperResolution:
            return &GeekIcons::AiActionVector;
        case MouseActionTarget::IndexerRelated:
            return &GeekIcons::SimilarImagesVector;
        case MouseActionTarget::ToggleSettings:
            return &GeekIcons::SettingsVector;
        case MouseActionTarget::ContextMenu:
            return &GeekIcons::ListVector;
        case MouseActionTarget::ViewPan:
            return &GeekIcons::PanVector;
        case MouseActionTarget::ToggleWheelSwapMode:
        case MouseActionTarget::ToggleWheelPanMode:
            return &GeekIcons::SwapVector;
        case MouseActionTarget::ExitApp:
            return &GeekIcons::CloseVector;
        default:
            return &GeekIcons::ControlVector;
    }
}

bool BuildRingSectorGeometry(
    ID2D1Factory* factory,
    float innerR,
    float outerR,
    float startAngleRad,
    float endAngleRad,
    ComPtr<ID2D1PathGeometry>& outGeo) noexcept
{
    outGeo.Reset();
    if (!factory || outerR <= innerR || innerR < 0.0f) {
        return false;
    }

    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(&geo))) {
        return false;
    }

    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) {
        return false;
    }

    const float cosStart = std::cos(startAngleRad);
    const float sinStart = std::sin(startAngleRad);
    const float cosEnd = std::cos(endAngleRad);
    const float sinEnd = std::sin(endAngleRad);

    const D2D1_POINT_2F outerStart = D2D1::Point2F(outerR * cosStart, outerR * sinStart);
    const D2D1_POINT_2F outerEnd   = D2D1::Point2F(outerR * cosEnd, outerR * sinEnd);
    const D2D1_POINT_2F innerEnd   = D2D1::Point2F(innerR * cosEnd, innerR * sinEnd);
    const D2D1_POINT_2F innerStart = D2D1::Point2F(innerR * cosStart, innerR * sinStart);

    sink->BeginFigure(outerStart, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddArc(D2D1::ArcSegment(
        outerEnd,
        D2D1::SizeF(outerR, outerR),
        0.0f,
        D2D1_SWEEP_DIRECTION_CLOCKWISE,
        D2D1_ARC_SIZE_SMALL));
    sink->AddLine(innerEnd);
    sink->AddArc(D2D1::ArcSegment(
        innerStart,
        D2D1::SizeF(innerR, innerR),
        0.0f,
        D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
        D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);

    if (FAILED(sink->Close())) {
        return false;
    }

    outGeo = std::move(geo);
    return true;
}

void DrawRadialGestureWheel(
    ID2D1DeviceContext* dc,
    IDWriteFactory* dwriteFactory,
    GestureWheelRenderCache& cache,
    const Theme::ThemePalette& pal,
    const GestureWheelDrawParams& params)
{
    if (!dc) return;

    const int n = GestureWheelMath::NormalizeSectorCount(params.sectorCount);
    const float s = (params.uiScale > 0.5f) ? params.uiScale : 1.0f;
    const float innerR = (std::max)(8.0f * s, params.innerRadiusPx);
    const float outerR = (std::max)(innerR + 24.0f * s, params.outerRadiusPx);
    const D2D1_POINT_2F c = params.center;

    EnsureGeometryCache(dc, cache, n, innerR, outerR, s);
    EnsureTextCache(dwriteFactory, cache, s);
    if (!EnsureBrushCache(dc, cache, pal)) {
        return;
    }

    ID2D1SolidColorBrush* workBrush = cache.workBrush.Get();
    ID2D1SolidColorBrush* accentBrush = cache.accentBrush.Get();
    ID2D1SolidColorBrush* textBrush = cache.textBrush.Get();
    ID2D1SolidColorBrush* dimTextBrush = cache.dimTextBrush.Get();

    // Follow Toolbar glass opacity & global GeekGlass configuration
    const float masterOpacity = std::clamp(g_config.GlassPanelsOpacity / 100.0f, 0.0f, 1.0f);
    const float effectiveFallbackOpacity = (std::max)(masterOpacity, params.editorMode ? 0.25f : 0.10f);
    const D2D1_COLOR_F fillerBase = pal.isLight
        ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f)
        : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
    const D2D1_COLOR_F glassFillerColor = WithAlpha(fillerBase, masterOpacity);
    const D2D1_COLOR_F ringBaseColor = WithAlpha(fillerBase, effectiveFallbackOpacity);
    const D2D1_COLOR_F ringBorderColor = pal.isLight
        ? D2D1::ColorF(0.12f, 0.16f, 0.24f, 0.24f)
        : D2D1::ColorF(0.78f, 0.84f, 0.96f, 0.22f);
    const D2D1_COLOR_F dividerColor = pal.isLight
        ? D2D1::ColorF(0.15f, 0.20f, 0.28f, 0.16f)
        : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.14f);
    const D2D1_COLOR_F activeSectorFill = WithAlpha(
        pal.accentFill,
        pal.isLight ? 0.24f : 0.34f);
    const D2D1_COLOR_F centerBgColor = WithAlpha(
        pal.isLight ? D2D1::ColorF(0.92f, 0.94f, 0.97f, 1.0f) : D2D1::ColorF(0.07f, 0.08f, 0.11f, 1.0f),
        std::clamp(effectiveFallbackOpacity + 0.12f, 0.22f, 0.94f));

    auto makeGlassConfig = [&](const D2D1_RECT_F& bounds, float cornerR) {
        GeekGlass::GeekGlassConfig cfg;
        cfg.theme = pal.isLight ? GeekGlass::ThemeMode::Light : GeekGlass::ThemeMode::Dark;
        cfg.panelBounds = bounds;
        cfg.cornerRadius = cornerR;
        cfg.enableGeekGlass = g_config.EnableGeekGlass;
        cfg.tintProfile = g_config.GlassTintProfile;
        cfg.customTintColor = D2D1::ColorF(
            g_config.GlassCustomTintR,
            g_config.GlassCustomTintG,
            g_config.GlassCustomTintB,
            g_config.GlassTintAlpha);
        cfg.tintAlpha = g_config.GlassTintAlpha;
        cfg.specularOpacity = g_config.GlassSpecularOpacity;
        cfg.blurStandardDeviation = g_config.GlassBlurSigma * s;
        cfg.opacity = masterOpacity;
        cfg.strokeWeight = g_config.GetVectorStrokeWeight() * s;
        cfg.shadowOpacity = g_config.GlassShadowOpacity;
        cfg.pBackgroundCommandList = params.bgCommandList;
        cfg.backgroundTransform = params.bgTransform;
        return cfg;
    };

    const D2D1_RECT_F wheelBounds = D2D1::RectF(c.x - outerR, c.y - outerR, c.x + outerR, c.y + outerR);
    const bool useWheelGeekGlass = (params.glassEngine != nullptr && params.bgCommandList != nullptr);
    GeekGlass::GeekGlassConfig wheelGlassCfg = makeGlassConfig(wheelBounds, outerR);

    // 1. Glass backdrop (or fallback soft halo + translucent disc when no background command list is available)
    if (useWheelGeekGlass) {
        params.glassEngine->InitializeResources(dc);
        params.glassEngine->DrawGeekGlassPanel(dc, wheelGlassCfg);
        if (g_config.EnableGeekGlass && masterOpacity > 0.005f) {
            workBrush->SetColor(glassFillerColor);
            dc->FillEllipse(D2D1::Ellipse(c, outerR, outerR), workBrush);
        }
    } else {
        for (int pass = 0; pass < 3; ++pass) {
            const float expand = (3.0f + static_cast<float>(pass) * 3.5f) * s;
            const float passAlpha = (pal.isLight ? 0.09f : 0.22f) / static_cast<float>(pass + 1);
            workBrush->SetColor(WithAlpha(pal.shadow, passAlpha));
            dc->DrawEllipse(
                D2D1::Ellipse(c, outerR + expand * 0.5f, outerR + expand * 0.5f),
                workBrush,
                expand);
        }
        workBrush->SetColor(ringBaseColor);
        dc->FillEllipse(D2D1::Ellipse(c, outerR, outerR), workBrush);
    }

    // 2. Crossing mode subtle outer trigger ring indicator
    if (!params.editorMode && params.crossingMode && params.triggerRadiusPx > outerR) {
        const D2D1_COLOR_F trigColor = (params.activeSector >= 0)
            ? WithAlpha(pal.accentText, 0.42f)
            : WithAlpha(pal.textDim, 0.25f);
        workBrush->SetColor(trigColor);
        dc->DrawEllipse(
            D2D1::Ellipse(c, params.triggerRadiusPx, params.triggerRadiusPx),
            workBrush,
            1.25f * s,
            cache.dashedStroke.Get());
    }

    // 3. Highlight active sector over the frosted wheel disc
    if (params.activeSector >= 0 && params.activeSector < n) {
        const auto& geo = cache.sectorGeos[static_cast<size_t>(params.activeSector)];
        if (geo) {
            D2D1_MATRIX_3X2_F savedTransform{};
            dc->GetTransform(&savedTransform);
            dc->SetTransform(D2D1::Matrix3x2F::Translation(c.x, c.y) * savedTransform);
            workBrush->SetColor(activeSectorFill);
            dc->FillGeometry(geo.Get(), workBrush);
            dc->SetTransform(savedTransform);
        }
    }

    // 4. Radial sector dividers + GeekGlass specular bevel/border (or fallback border)
    const float sectorAngle = GestureWheelMath::kTwoPi / static_cast<float>(n);
    const float halfSector = sectorAngle * 0.5f;
    workBrush->SetColor(dividerColor);
    for (int i = 0; i < n; ++i) {
        const float boundaryAngle = -GestureWheelMath::kPi * 0.5f - halfSector + static_cast<float>(i) * sectorAngle;
        const float cosA = std::cos(boundaryAngle);
        const float sinA = std::sin(boundaryAngle);
        dc->DrawLine(
            D2D1::Point2F(c.x + innerR * cosA, c.y + innerR * sinA),
            D2D1::Point2F(c.x + outerR * cosA, c.y + outerR * sinA),
            workBrush,
            1.0f * s);
    }

    if (useWheelGeekGlass) {
        params.glassEngine->DrawGeekGlassToppings(dc, wheelGlassCfg);
    } else if (g_config.GlassShowBorders) {
        const float strokeW = g_config.GetVectorStrokeWeight() * s;
        if (strokeW > 0.0f) {
            workBrush->SetColor(ringBorderColor);
            dc->DrawEllipse(D2D1::Ellipse(c, outerR, outerR), workBrush, strokeW);
        }
    }

    // 5. Active sector accent arc highlight on outer rim (cached origin geometry translated to center)
    if (params.activeSector >= 0 && params.activeSector < n) {
        const auto& arcGeo = cache.rimArcGeos[static_cast<size_t>(params.activeSector)];
        if (arcGeo) {
            D2D1_MATRIX_3X2_F savedTransform{};
            dc->GetTransform(&savedTransform);
            dc->SetTransform(D2D1::Matrix3x2F::Translation(c.x, c.y) * savedTransform);
            dc->DrawGeometry(arcGeo.Get(), accentBrush, 2.8f * s);
            dc->SetTransform(savedTransform);
        }
    }

    // 6. Central cancel / hub disc
    workBrush->SetColor(centerBgColor);
    dc->FillEllipse(D2D1::Ellipse(c, innerR, innerR), workBrush);
    if (params.activeSector >= 0) {
        dc->DrawEllipse(D2D1::Ellipse(c, innerR, innerR), accentBrush, 1.5f * s);
    } else {
        workBrush->SetColor(ringBorderColor);
        dc->DrawEllipse(D2D1::Ellipse(c, innerR, innerR), workBrush, 1.0f * s);
    }

    if (params.editorMode) {
        if (cache.centerFormat && params.centerHintText && params.centerHintText[0] != L'\0') {
            const D2D1_RECT_F centerRect = D2D1::RectF(
                c.x - innerR + 4.0f * s,
                c.y - innerR + 4.0f * s,
                c.x + innerR - 4.0f * s,
                c.y + innerR - 4.0f * s);
            dc->DrawText(
                params.centerHintText,
                static_cast<UINT32>(wcslen(params.centerHintText)),
                cache.centerFormat.Get(),
                centerRect,
                (params.activeSector >= 0) ? textBrush : dimTextBrush);
        }
    } else {
        // Runtime tether line from center toward pointer displacement (clamped visually)
        const float ox = params.cursorOffset.x;
        const float oy = params.cursorOffset.y;
        const float dist = std::sqrt(ox * ox + oy * oy);
        if (dist > 3.0f * s) {
            const float maxLine = (params.crossingMode ? params.triggerRadiusPx : outerR) * 0.94f;
            const float clampedDist = (std::min)(dist, maxLine);
            const float ux = ox / dist;
            const float uy = oy / dist;
            workBrush->SetColor(WithAlpha((params.activeSector >= 0) ? pal.accentText : pal.textDim, 0.62f));
            dc->DrawLine(
                c,
                D2D1::Point2F(c.x + ux * clampedDist, c.y + uy * clampedDist),
                workBrush,
                1.75f * s);
            dc->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(c.x + ux * clampedDist, c.y + uy * clampedDist), 3.0f * s, 3.0f * s),
                workBrush);
        }

        if (params.activeSector < 0) {
            // Subtle cancel 'X' glyph inside center deadzone
            const float xHalf = 4.5f * s;
            dc->DrawLine(D2D1::Point2F(c.x - xHalf, c.y - xHalf), D2D1::Point2F(c.x + xHalf, c.y + xHalf), dimTextBrush, 1.5f * s);
            dc->DrawLine(D2D1::Point2F(c.x + xHalf, c.y - xHalf), D2D1::Point2F(c.x - xHalf, c.y + xHalf), dimTextBrush, 1.5f * s);
        } else {
            dc->FillEllipse(D2D1::Ellipse(c, 3.5f * s, 3.5f * s), accentBrush);
        }
    }

    // 7. Draw sector icons & labels
    const float midR = (innerR + outerR) * 0.5f;
    const float ringThickness = outerR - innerR;
    const float iconSize = (n == 8)
        ? (std::clamp)(ringThickness * 0.22f, 14.0f * s, 19.0f * s)
        : (std::clamp)(ringThickness * 0.28f, 16.0f * s, 24.0f * s);
    // Constrain 8-way label box strictly inside the sector chord to avoid neighbor overlap
    const float sectorChord = 2.0f * midR * std::sin(halfSector);
    const float labelBoxW = (n == 8)
        ? (std::min)(58.0f * s, sectorChord * 0.86f)
        : (std::min)(96.0f * s, sectorChord * 0.78f);
    const float labelBoxH = 15.0f * s;

    for (int i = 0; i < n; ++i) {
        const MouseActionTarget act = (static_cast<size_t>(i) < params.slotActions.size())
            ? params.slotActions[static_cast<size_t>(i)]
            : MouseActionTarget::None;
        const bool isActive = (i == params.activeSector);

        const float centerAngle = -GestureWheelMath::kPi * 0.5f + static_cast<float>(i) * sectorAngle;
        const float sx = c.x + midR * std::cos(centerAngle);
        const float sy = c.y + midR * std::sin(centerAngle);

        if (act == MouseActionTarget::None) {
            if (cache.labelFormat) {
                const D2D1_RECT_F dashRect = D2D1::RectF(
                    sx - labelBoxW * 0.5f,
                    sy - labelBoxH * 0.5f,
                    sx + labelBoxW * 0.5f,
                    sy + labelBoxH * 0.5f);
                dc->DrawText(L"\u2014", 1, cache.labelFormat.Get(), dashRect, dimTextBrush);
            }
            continue;
        }

        float iconRotDeg = 0.0f;
        bool iconFlipX = false;
        const GeekIcons::VectorIcon* glyph = GetMouseActionVectorIcon(act, iconRotDeg, iconFlipX);
        ID2D1Brush* fgBrush = isActive
            ? static_cast<ID2D1Brush*>(pal.isLight ? accentBrush : textBrush)
            : static_cast<ID2D1Brush*>(textBrush);

        const float iconCenterY = sy - 7.5f * s;
        if (glyph) {
            const D2D1_RECT_F iconRect = D2D1::RectF(
                sx - iconSize * 0.5f,
                iconCenterY - iconSize * 0.5f,
                sx + iconSize * 0.5f,
                iconCenterY + iconSize * 0.5f);
            if (iconFlipX) {
                D2D1_MATRIX_3X2_F orig{};
                dc->GetTransform(&orig);
                dc->SetTransform(D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, D2D1::Point2F(sx, iconCenterY)) * orig);
                GeekIconRenderer::DrawVectorIcon(dc, *glyph, iconRect, fgBrush, iconRotDeg);
                dc->SetTransform(orig);
            } else {
                GeekIconRenderer::DrawVectorIcon(dc, *glyph, iconRect, fgBrush, iconRotDeg);
            }
        }

        if (cache.labelFormat) {
            const std::wstring label = AppStrings::GetMouseActionTargetName(act);
            const D2D1_RECT_F textRect = D2D1::RectF(
                sx - labelBoxW * 0.5f,
                sy + iconSize * 0.36f,
                sx + labelBoxW * 0.5f,
                sy + iconSize * 0.36f + labelBoxH);
            dc->DrawText(
                label.c_str(),
                static_cast<UINT32>(label.length()),
                cache.labelFormat.Get(),
                textRect,
                isActive ? textBrush : dimTextBrush);
        }
    }

    // 8. Runtime active-action full-title pill (never truncated even in 8-way narrow sectors)
    if (!params.editorMode && params.activeSector >= 0 &&
        static_cast<size_t>(params.activeSector) < params.slotActions.size() &&
        cache.centerFormat && dwriteFactory)
    {
        const MouseActionTarget activeAct = params.slotActions[static_cast<size_t>(params.activeSector)];
        if (activeAct != MouseActionTarget::None) {
            const std::wstring fullLabel = AppStrings::GetMouseActionTargetName(activeAct);
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(dwriteFactory->CreateTextLayout(
                fullLabel.c_str(),
                static_cast<UINT32>(fullLabel.length()),
                cache.centerFormat.Get(),
                360.0f * s,
                26.0f * s,
                &layout)))
            {
                DWRITE_TEXT_METRICS metrics{};
                if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                    const float pillW = (std::max)(64.0f * s, std::ceil(metrics.widthIncludingTrailingWhitespace) + 22.0f * s);
                    const float pillH = 26.0f * s;
                    const float ringTopEdge = params.crossingMode ? (c.y - params.triggerRadiusPx) : (c.y - outerR);
                    const float ringBotEdge = params.crossingMode ? (c.y + params.triggerRadiusPx) : (c.y + outerR);
                    const float gap = 10.0f * s;

                    float pillY = ringTopEdge - gap - pillH;
                    if (pillY < 8.0f * s) {
                        const float belowY = ringBotEdge + gap;
                        if (params.viewportHeight <= 0.0f || (belowY + pillH + 8.0f * s) <= params.viewportHeight) {
                            pillY = belowY;
                        } else {
                            pillY = 8.0f * s;
                        }
                    }

                    const D2D1_RECT_F pillRect = D2D1::RectF(
                        c.x - pillW * 0.5f,
                        pillY,
                        c.x + pillW * 0.5f,
                        pillY + pillH);
                    const D2D1_ROUNDED_RECT pillRR = D2D1::RoundedRect(pillRect, pillH * 0.5f, pillH * 0.5f);

                    if (params.pillGlassEngine && params.bgCommandList) {
                        GeekGlass::GeekGlassConfig pillCfg = makeGlassConfig(pillRect, pillH * 0.5f);
                        params.pillGlassEngine->InitializeResources(dc);
                        params.pillGlassEngine->DrawGeekGlassPanel(dc, pillCfg);
                        if (g_config.EnableGeekGlass && masterOpacity > 0.005f) {
                            workBrush->SetColor(glassFillerColor);
                            dc->FillRoundedRectangle(pillRR, workBrush);
                        }
                        params.pillGlassEngine->DrawGeekGlassToppings(dc, pillCfg);
                    } else {
                        workBrush->SetColor(centerBgColor);
                        dc->FillRoundedRectangle(pillRR, workBrush);
                    }
                    dc->DrawRoundedRectangle(pillRR, accentBrush, 1.25f * s);
                    dc->DrawTextLayout(
                        D2D1::Point2F(pillRect.left + (pillW - 360.0f * s) * 0.5f, pillRect.top + (pillH - 26.0f * s) * 0.5f),
                        layout.Get(),
                        textBrush);
                }
            }
        }
    }
}

} // namespace QuickView::UI
