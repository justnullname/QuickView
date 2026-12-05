#include "pch.h"
#include "GeekGlass.h"
#include "EditState.h"
#include <cmath>

extern AppConfig g_config;

namespace QuickView::UI::GeekGlass {

void GeekGlassEngine::InitializeResources(ID2D1RenderTarget* pRT) {
    if (!pRT) return;
    
    ComPtr<ID2D1DeviceContext> pContext;
    if (FAILED(pRT->QueryInterface(IID_PPV_ARGS(&pContext)))) return;

    ComPtr<ID2D1Device> pDevice;
    pContext->GetDevice(&pDevice);
    if (pDevice && m_device.Get() == pDevice.Get() &&
        m_blurEffect && m_cropEffect && m_transformEffect &&
        m_scaleDownEffect && m_scaleUpEffect && m_colorMatrixEffect && m_shadowEffect) {
        return;
    }

    if (m_device && m_device.Get() != pDevice.Get()) {
        ReleaseResources();
    }
    m_device = pDevice;

    pContext->CreateEffect(CLSID_D2D1GaussianBlur, &m_blurEffect);
    pContext->CreateEffect(CLSID_D2D1Crop, &m_cropEffect);
    pContext->CreateEffect(CLSID_D2D12DAffineTransform, &m_transformEffect);
    pContext->CreateEffect(CLSID_D2D1Scale, &m_scaleDownEffect);
    pContext->CreateEffect(CLSID_D2D1Scale, &m_scaleUpEffect);
    pContext->CreateEffect(CLSID_D2D1ColorMatrix, &m_colorMatrixEffect);
    pContext->CreateEffect(CLSID_D2D1Shadow, &m_shadowEffect);

    if (m_blurEffect) {
        m_blurEffect->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
    }
    if (m_shadowEffect) {
        m_shadowEffect->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 12.0f);
        m_shadowEffect->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::ColorF(0, 0, 0, 0.45f));
    }
}

void GeekGlassEngine::ReleaseResources() {
    m_device.Reset();
    m_blurEffect.Reset();
    m_cropEffect.Reset();
    m_transformEffect.Reset();
    m_scaleDownEffect.Reset();
    m_scaleUpEffect.Reset();
    m_colorMatrixEffect.Reset();
    m_shadowEffect.Reset();
    m_shadowMask.Reset();
    m_diagonalBrush.Reset();
    m_borderBrush.Reset();
    m_bevelBrush.Reset();
    m_baseTintBrush.Reset();
    m_grainBrush.Reset();
    m_noiseBitmap.Reset();
    m_shadowClipGeometry.Reset();
    m_shadowLayer.Reset();
    m_currentBounds = {};
}

void GeekGlassEngine::CreateOrUpdateBrushes(ID2D1RenderTarget* pRT, const GeekGlassConfig& config) {
    float width = config.panelBounds.right - config.panelBounds.left;
    float height = config.panelBounds.bottom - config.panelBounds.top;
    
    bool themeChanged = (config.theme != m_currentTheme) ||
                        (config.tintProfile != m_currentTintProfile) ||
                        (config.enableGeekGlass != m_currentEnableGeekGlass);
    bool materialChanged =
        (std::abs(config.tintAlpha - m_currentTintAlpha) > 0.001f) ||
        (std::abs(config.specularOpacity - m_currentSpecularOpacity) >
         0.001f) ||
        (std::abs(config.shadowOpacity - m_currentShadowOpacity) > 0.001f);

    bool sizeChanged = (std::abs(width - (m_currentBounds.right - m_currentBounds.left)) > 0.001f) ||
                       (std::abs(height - (m_currentBounds.bottom - m_currentBounds.top)) > 0.001f);

    if (config.tintProfile == 1 && (
        config.customTintColor.r != m_currentCustomTintColor.r || 
        config.customTintColor.g != m_currentCustomTintColor.g || 
        config.customTintColor.b != m_currentCustomTintColor.b)) {
        themeChanged = true;
    }

    bool needsRebuild = !m_diagonalBrush || !m_borderBrush || !m_bevelBrush || !m_baseTintBrush ||
                        themeChanged || materialChanged || sizeChanged ||
                        (std::abs(config.cornerRadius - m_currentCornerRadius) > 0.001f);

    if (!needsRebuild) {
      // Just update points if moving
      m_diagonalBrush->SetStartPoint(
          D2D1::Point2F(config.panelBounds.left, config.panelBounds.top));
      m_diagonalBrush->SetEndPoint(
          D2D1::Point2F(config.panelBounds.right, config.panelBounds.bottom));
      m_borderBrush->SetStartPoint(
          D2D1::Point2F(config.panelBounds.left, config.panelBounds.top));
      m_borderBrush->SetEndPoint(
          D2D1::Point2F(config.panelBounds.right, config.panelBounds.bottom));
      m_bevelBrush->SetStartPoint(
          D2D1::Point2F(config.panelBounds.left, config.panelBounds.top));
      m_bevelBrush->SetEndPoint(
          D2D1::Point2F(config.panelBounds.right, config.panelBounds.bottom));

      // Keep brush opacities synchronized when config.opacity changes without a full rebuild
      float masterOpacity = config.opacity;
      float tintAlpha = masterOpacity * config.tintAlpha;
      float bevelOpacity = 0.5f + (masterOpacity * 0.5f);
      float specularAlpha = config.specularOpacity * (0.4f + masterOpacity * 0.6f);
      if (m_baseTintBrush) m_baseTintBrush->SetOpacity(tintAlpha);
      if (m_bevelBrush) m_bevelBrush->SetOpacity(bevelOpacity);
      if (m_diagonalBrush) m_diagonalBrush->SetOpacity(specularAlpha);
      if (!m_grainBrush) {
          pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &m_grainBrush);
      }

      m_currentBounds = config.panelBounds;
      return; 
    }

    m_currentTheme = config.theme;
    m_currentTintProfile = config.tintProfile;
    m_currentEnableGeekGlass = config.enableGeekGlass;
    m_currentCustomTintColor = config.customTintColor;
    m_currentTintAlpha = config.tintAlpha;
    m_currentSpecularOpacity = config.specularOpacity;
    m_currentShadowOpacity = config.shadowOpacity;
    m_currentCornerRadius = config.cornerRadius;
    m_currentBounds = config.panelBounds;

    ComPtr<ID2D1GradientStopCollection> pStops;
    bool isLight = (config.theme == ThemeMode::Light);
    
    // 1. Base Tint Brush
    if (config.tintProfile == 1 && config.enableGeekGlass) { // Custom
        D2D1_COLOR_F tint = config.customTintColor;
        pRT->CreateSolidColorBrush(tint, &m_baseTintBrush);
    } else { // Auto
        if (isLight) {
            pRT->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.95f, 0.97f), &m_baseTintBrush);
        } else {
            pRT->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.08f, 0.10f), &m_baseTintBrush);
        }
    }

    // 2. [Physical Bevel] Dual-tone Inner Edge (Inner Glow + Edge Depth)
    D2D1_GRADIENT_STOP bevelStops[2];
    float bevelLightAlpha = isLight ? 0.05f : 0.06f; // Reduced from 0.12f to soften inner white rim on dark
    float bevelDarkAlpha = isLight ? 0.12f : 0.03f;

    bevelStops[0] = { 0.00f, D2D1::ColorF(isLight ? 0.0f : 1.0f, isLight ? 0.0f : 1.0f, isLight ? 0.0f : 1.0f, bevelLightAlpha) };
    bevelStops[1] = { 1.00f, D2D1::ColorF(isLight ? 1.0f : 0.0f, isLight ? 1.0f : 0.0f, isLight ? 1.0f : 0.0f, bevelDarkAlpha) };

    pStops.Reset();
    pRT->CreateGradientStopCollection(bevelStops, 2, &pStops);
    pRT->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties(
            D2D1::Point2F(config.panelBounds.left, config.panelBounds.top),
            D2D1::Point2F(config.panelBounds.right, config.panelBounds.bottom)),
        pStops.Get(), &m_bevelBrush);

    // 3. Specular Jewel Model: 5-stop Focused Refraction
    float peakAlpha = 0.40f;
    D2D1_GRADIENT_STOP stops[3];
    stops[0] = {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)};
    stops[1] = {0.25f, D2D1::ColorF(1.0f, 1.0f, 1.0f, peakAlpha)};
    stops[2] = {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)};

    pStops.Reset();
    pRT->CreateGradientStopCollection(stops, 3, &pStops);
    float margin = (config.panelBounds.right - config.panelBounds.left) * 0.2f;

    pRT->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties(
            D2D1::Point2F(config.panelBounds.left - margin,
                          config.panelBounds.top - margin),
            D2D1::Point2F(config.panelBounds.right + margin,
                          config.panelBounds.bottom + margin)),
        pStops.Get(), &m_diagonalBrush);

    // [Structure Retention Weights]
    float masterOpacity = config.opacity;
    float tintAlpha = masterOpacity * config.tintAlpha;
    float bevelOpacity = 0.5f + (masterOpacity * 0.5f);
    float specularAlpha = config.specularOpacity * (0.4f + masterOpacity * 0.6f);

    if (m_baseTintBrush) m_baseTintBrush->SetOpacity(tintAlpha);
    if (m_bevelBrush) m_bevelBrush->SetOpacity(bevelOpacity);
    if (m_diagonalBrush) m_diagonalBrush->SetOpacity(specularAlpha);
    if (!m_grainBrush) {
        pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &m_grainBrush);
    }

    // 4. [Geek Scheme] Gradient Border Brush (135-degree logic in glass mode; uniform crisp border in solid mode)
    D2D1_GRADIENT_STOP borderStops[3];
    float glowR = isLight ? 0.12f : 0.78f;
    float glowG = isLight ? 0.16f : 0.84f;
    float glowB = isLight ? 0.24f : 0.96f;

    float startAlpha = config.enableGeekGlass ? (isLight ? 0.34f : 0.32f) : (isLight ? 0.32f : 0.28f);
    float midAlpha   = config.enableGeekGlass ? (isLight ? 0.24f : 0.22f) : (isLight ? 0.32f : 0.28f);
    float endAlpha   = config.enableGeekGlass ? (isLight ? 0.16f : 0.14f) : (isLight ? 0.32f : 0.28f);

    borderStops[0] = {0.00f, D2D1::ColorF(glowR, glowG, glowB, startAlpha)}; // Top-Left: Light-catcher
    borderStops[1] = {0.50f, D2D1::ColorF(glowR, glowG, glowB, midAlpha)};   // Middle: Transition
    borderStops[2] = {1.00f, D2D1::ColorF(glowR, glowG, glowB, endAlpha)};   // Bottom-Right: Backlight fade
    
    pStops.Reset();
    pRT->CreateGradientStopCollection(borderStops, 3, &pStops);
    pRT->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties(
            D2D1::Point2F(config.panelBounds.left, config.panelBounds.top),
            D2D1::Point2F(config.panelBounds.right, config.panelBounds.bottom)),
        pStops.Get(), &m_borderBrush);

    // 5. [GPU Performance Boost] Pre-record Shadow Mask (Off-screen)
    // Recorded only if shadow is enabled to save GPU cycles on static panels.
    ComPtr<ID2D1DeviceContext> pContext;
    pRT->QueryInterface(IID_PPV_ARGS(&pContext));
    if (pContext) {
      if (config.shadowOpacity > 0.005f) {
        ComPtr<ID2D1Device> pDevice;
      pContext->GetDevice(&pDevice);
      if (pDevice) {
        ComPtr<ID2D1DeviceContext> tempDC;
        pDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &tempDC);
        if (tempDC) {
          float dpiX, dpiY;
          pContext->GetDpi(&dpiX, &dpiY);
          tempDC->SetDpi(dpiX, dpiY);

          m_shadowMask.Reset();
          tempDC->CreateCommandList(&m_shadowMask);
          tempDC->SetTarget(m_shadowMask.Get());

          tempDC->BeginDraw();
          tempDC->Clear(D2D1::ColorF(0, 0, 0, 0));
          ComPtr<ID2D1SolidColorBrush> maskBrush;
          tempDC->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1.0f),
                                        &maskBrush);

          // Record in local space (0, 0, width, height) for maximum performance
          // and stability
          D2D1_ROUNDED_RECT localRect =
              D2D1::RoundedRect(D2D1::RectF(0, 0, width, height),
                                config.cornerRadius, config.cornerRadius);
          tempDC->FillRoundedRectangle(localRect, maskBrush.Get());
          tempDC->EndDraw();
          m_shadowMask->Close();

          // [Geek Upgrade] Hollow Shadow Clip Construction
          // We create a geometry representing the "Exterior" of the panel
          // This ensures the shadow doesn't bleed into the semi-transparent panel interior.
          ComPtr<ID2D1Factory> factory;
          pRT->GetFactory(&factory);
          if (factory) {
            ComPtr<ID2D1RoundedRectangleGeometry> roundedGeom;
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(0, 0, width, height), config.cornerRadius, config.cornerRadius);
            factory->CreateRoundedRectangleGeometry(&rr, &roundedGeom);
            
            ComPtr<ID2D1RectangleGeometry> outerRect;
            float m = 120.0f; // Safe margin for diffusion
            factory->CreateRectangleGeometry(D2D1::RectF(-m, -m, width + m, height + m), &outerRect);
            
            m_shadowClipGeometry.Reset();
            if (outerRect && roundedGeom) {
                ID2D1Geometry* geometries[] = { outerRect.Get(), roundedGeom.Get() };
                // Use ALTERNATE fill mode: Huge Rect XOR Rounded Rect = Hollow Rect
                ComPtr<ID2D1GeometryGroup> group;
                if (SUCCEEDED(factory->CreateGeometryGroup(D2D1_FILL_MODE_ALTERNATE, geometries, 2, &group))) {
                    m_shadowClipGeometry = group;
                }
            }
          }
        }
      }
      } else {
        m_shadowMask.Reset();
        m_shadowClipGeometry.Reset();
      }
    }
}

void GeekGlassEngine::DrawGeekGlassPanel(ID2D1RenderTarget* pRT, const GeekGlassConfig& config) {
    if (!pRT || config.opacity <= 0.005f) return;

    ComPtr<ID2D1DeviceContext> pContext;
    pRT->QueryInterface(IID_PPV_ARGS(&pContext));

    D2D1_ROUNDED_RECT roundedRect = D2D1::RoundedRect(config.panelBounds, config.cornerRadius, config.cornerRadius);

    // 0. Update Brushes and Shadow Mask first to ensure coordinate parity
    CreateOrUpdateBrushes(pRT, config);

    // [Requirement] Traditional Mode Fallback: Zero-Complexity Solid Film
    // Bypass all expensive GPU effects (Blur, Crop, Scale) when disabled, but still respect UI borders.
    if (!config.enableGeekGlass) {
        if (m_baseTintBrush) {
            pRT->FillRoundedRectangle(roundedRect, m_baseTintBrush.Get());
        }
        DrawGeekGlassToppings(pRT, config);
        return; 
    }

    // 1. Hardware Accelerated Drop Shadow (GPU Shadow Mask Branch)
    // Only drawn for Track A (internal compositing). Track B (DWM windows) uses
    // OS-native shadows.
    if (pContext && m_shadowEffect && m_shadowMask &&
        config.track == RenderTrack::TrackA_CommandList &&
        config.opacity > 0.15f && config.shadowOpacity > 0.005f) {
      // [Performance Optimization] Direct GPU Draw
      
      // RESTORE: Essential parameters that were missing in previous edit
      m_shadowEffect->SetInput(0, m_shadowMask.Get());
      
      float shadowMasterAlpha = config.shadowOpacity * config.opacity;
      if (config.theme == ThemeMode::Light) shadowMasterAlpha *= 0.6f;
      m_shadowEffect->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::ColorF(0, 0, 0, shadowMasterAlpha));

      // Offset (2.0, 3.0) for depth
      D2D1_POINT_2F shadowPos = D2D1::Point2F(config.panelBounds.left + 2.0f,
                                              config.panelBounds.top + 3.0f);
      
      // Diffusion Scaling: Adjust blur radius for DPI
      float dpiX, dpiY;
      pContext->GetDpi(&dpiX, &dpiY);
      float s = dpiX / 96.0f;
      m_shadowEffect->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 12.0f * s);

      // Hollow Shadow Clipping: Exclude the panel interior
      if (m_shadowClipGeometry) {
          if (!m_shadowLayer) pContext->CreateLayer(&m_shadowLayer);
          
          D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters();
          params.geometricMask = m_shadowClipGeometry.Get();
          params.maskTransform = D2D1::Matrix3x2F::Translation(config.panelBounds.left, config.panelBounds.top);
          
          pContext->PushLayer(params, m_shadowLayer.Get());
          pContext->DrawImage(m_shadowEffect.Get(), shadowPos, D2D1_INTERPOLATION_MODE_LINEAR);
          pContext->PopLayer();
      } else {
          pContext->DrawImage(m_shadowEffect.Get(), shadowPos, D2D1_INTERPOLATION_MODE_LINEAR);
      }
    }

    if (pContext && config.enableGeekGlass && config.track == RenderTrack::TrackA_CommandList && 
        config.pBackgroundCommandList && m_blurEffect && m_cropEffect) {
        
        float dpiX, dpiY;
        pRT->GetDpi(&dpiX, &dpiY);
        float effectiveSigma = config.blurStandardDeviation * (dpiX / 96.0f);
        float downscale = 0.25f; 
        
        // --- Stability Optimization: Input Padding ---
        // We slightly expand the sampling area to prevent unblurred background 
        // from leaking into the glass panel during rapid scaling/motion.
        m_transformEffect->SetInput(0, config.pBackgroundCommandList);
        m_transformEffect->SetValue(D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, config.backgroundTransform);

        // Phase 2 Optimization: Crop to screen space *first* before blurring to prevent blurring the entire multi-megapixel background image.
        // Add a safety buffer to the crop to handle sub-pixel alignment issues and blur bleed.
        float bleed = effectiveSigma * 3.0f;
        D2D1_VECTOR_4F crop = { config.panelBounds.left - bleed, config.panelBounds.top - bleed, config.panelBounds.right + bleed, config.panelBounds.bottom + bleed };
        m_cropEffect->SetInputEffect(0, m_transformEffect.Get());
        m_cropEffect->SetValue(D2D1_CROP_PROP_RECT, crop);

        m_scaleDownEffect->SetInputEffect(0, m_cropEffect.Get());
        m_scaleDownEffect->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(downscale, downscale));
        // [Optimization] Use NEAREST_NEIGHBOR for downscaling to save bandwidth. 
        // Subsequent Gaussian Blur targets high-frequency noise, making LINEAR interpolation redundant.
        m_scaleDownEffect->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_NEAREST_NEIGHBOR);

        m_blurEffect->SetInputEffect(0, m_scaleDownEffect.Get());
        m_blurEffect->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, effectiveSigma * downscale); // Absolute radius in screen-space

        // [Jewelry-grade Saturation Boost]
        float sat = 1.35f; float r = 0.2126f; float g = 0.7152f; float b = 0.0722f;
        D2D1_MATRIX_5X4_F satM = D2D1::Matrix5x4F(
            r*(1-sat)+sat, r*(1-sat), r*(1-sat), 0, 
            g*(1-sat), g*(1-sat)+sat, g*(1-sat), 0, 
            b*(1-sat), b*(1-sat), b*(1-sat)+sat, 0, 
            0, 0, 0, config.opacity, // [Fix] Respect master opacity slider
            0, 0, 0, 0
        );
        
        m_colorMatrixEffect->SetInputEffect(0, m_blurEffect.Get());
        m_colorMatrixEffect->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, satM);

        m_scaleUpEffect->SetInputEffect(0, m_colorMatrixEffect.Get());
        m_scaleUpEffect->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(1.0f/downscale, 1.0f/downscale));
        m_scaleUpEffect->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_LINEAR);

        // Zero-Allocation Clipping Optimization: Instead of PushLayer, we render the final effect via an ImageBrush
        ComPtr<ID2D1Image> pFinalImage;
        m_scaleUpEffect->GetOutput(&pFinalImage);
        ComPtr<ID2D1ImageBrush> pImageBrush;
        
        D2D1_IMAGE_BRUSH_PROPERTIES imageBrushProps = D2D1::ImageBrushProperties(
            config.panelBounds,
            D2D1_EXTEND_MODE_CLAMP,
            D2D1_EXTEND_MODE_CLAMP,
            D2D1_INTERPOLATION_MODE_LINEAR
        );

        // Compensate for ImageBrush mapping sourceRect top-left to (0,0)
        D2D1_BRUSH_PROPERTIES brushProps = D2D1::BrushProperties(
            1.0f,
            D2D1::Matrix3x2F::Translation(config.panelBounds.left, config.panelBounds.top)
        );

        if (pContext && SUCCEEDED(pContext->CreateImageBrush(pFinalImage.Get(), &imageBrushProps, &brushProps, &pImageBrush))) {
            pRT->FillRoundedRectangle(roundedRect, pImageBrush.Get());
        }

        // [UX Fix] Draw tint overlay on top of blurred background only for successful blur rendering.
        // This avoids double tint overlay fill in flicker fallback mode.
        if (m_baseTintBrush) {
            pRT->FillRoundedRectangle(roundedRect, m_baseTintBrush.Get());
        }

        // Nano-Grain (Micro-Texture)
        if (m_grainBrush) {
            m_grainBrush->SetOpacity(0.012f * config.opacity);
            pRT->FillRoundedRectangle(roundedRect, m_grainBrush.Get());
        }
    } else if (config.track == RenderTrack::TrackB_DWM) {
        // Track B: system DWM backdrop (Mica / Mica Alt / Acrylic) supplies the blur.
        // Only paint a light tint film so the backdrop remains visible. Never use the
        // heavy Track-A flicker fallback here — that occludes Mica entirely.
        if (m_baseTintBrush) {
            pRT->FillRoundedRectangle(roundedRect, m_baseTintBrush.Get());
        }
        if (m_grainBrush) {
            m_grainBrush->SetOpacity(0.012f * config.opacity);
            pRT->FillRoundedRectangle(roundedRect, m_grainBrush.Get());
        }
    } else {
        // [Flicker Fallback] Track A without a background capture — raise tint so the
        // unblurred host content does not flash through the panel.
        if (m_baseTintBrush) {
            float fallbackAlpha = 0.35f + (config.opacity * 0.45f);
            m_baseTintBrush->SetOpacity(fallbackAlpha);
            pRT->FillRoundedRectangle(roundedRect, m_baseTintBrush.Get());
            m_baseTintBrush->SetOpacity(config.opacity * config.tintAlpha); // Restore immediately
        }
    }

    DrawGeekGlassToppings(pRT, config);
}

void GeekGlassEngine::DrawGeekGlassToppings(ID2D1RenderTarget* pRT, const GeekGlassConfig& config) {
    if (!pRT || config.opacity <= 0.005f) return;
    if (!config.enableGeekGlass && (!g_config.GlassShowBorders || config.strokeWeight <= 0.0f)) return;
    CreateOrUpdateBrushes(pRT, config);

    D2D1_ROUNDED_RECT roundedRect = D2D1::RoundedRect(config.panelBounds, config.cornerRadius, config.cornerRadius);
    ComPtr<ID2D1DeviceContext> pContext;
    pRT->QueryInterface(IID_PPV_ARGS(&pContext));
    D2D1_PRIMITIVE_BLEND oldBlend = D2D1_PRIMITIVE_BLEND_SOURCE_OVER;
    if (pContext) oldBlend = pContext->GetPrimitiveBlend();

    // 1. Specular (Primary Surface Gradient, glass mode only)
    if (config.enableGeekGlass && m_diagonalBrush) {
        if (pContext) {
            pContext->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_ADD);
        }
        pRT->FillRoundedRectangle(roundedRect, m_diagonalBrush.Get());
        if (pContext) {
            pContext->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        }
    }

    // 2. [Geek Upgrade] Gradient Border (Standard Alpha Blend, respects Show UI Borders in all modes)
    if (g_config.GlassShowBorders && m_borderBrush && config.strokeWeight > 0.0f) {
        pRT->DrawRoundedRectangle(roundedRect, m_borderBrush.Get(), config.strokeWeight);
    }

    // 3. [Structural Depth] Inner Bevel (Micro-refraction, glass mode only)
    if (config.enableGeekGlass && g_config.GlassShowBorders && m_bevelBrush && config.strokeWeight > 0.0f) {
        
        // Draw slightly inside the main border
        D2D1_ROUNDED_RECT innerRect = roundedRect;
        float inset = 0.5f;
        innerRect.rect.left += inset; innerRect.rect.top += inset;
        innerRect.rect.right -= inset; innerRect.rect.bottom -= inset;
        
        pRT->DrawRoundedRectangle(innerRect, m_bevelBrush.Get(), 0.5f);
    }

    // Final Restore
    if (pContext) pContext->SetPrimitiveBlend(oldBlend);
}

GeekGlassConfig GetGlobalThemeConfig() {
    GeekGlassConfig config;
    config.enableGeekGlass = g_config.EnableGeekGlass;
    config.theme = IsLightThemeActive() ? ThemeMode::Light : ThemeMode::Dark;
    config.blurStandardDeviation = g_config.GlassBlurSigma;
    config.tintAlpha = g_config.GlassTintAlpha;
    config.specularOpacity = g_config.GlassSpecularOpacity;
    config.shadowOpacity = g_config.GlassShadowOpacity;
    config.opacity = g_config.GlassModalsOpacity / 100.0f;
    config.tintProfile = g_config.GlassTintProfile;
    config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB);
    config.cornerRadius = 8.0f;
    config.track = RenderTrack::TrackA_CommandList;
    config.strokeWeight = g_config.GetVectorStrokeWeight();
    return config;
}

} // namespace QuickView::UI::GeekGlass
