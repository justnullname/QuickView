#include "pch.h"
#include "Toolbar.h"
#include <algorithm>
#include <cmath>
#include "AppStrings.h"
#include "EditState.h"
#include "PaneContext.h"
#include "AppContext.h"
#include "GeekIconRenderer.h"
#include "FileNavigator.h"
#include "GalleryOverlay.h"
#include "SettingsOverlay.h"
#include "HelpOverlay.h"
#include "ThemePalette.h"

using QuickView::UI::GeekIconRenderer;

extern AppConfig g_config;
extern FileNavigator& g_navigator;

namespace Icons = GeekIcons;

Toolbar::Toolbar() {
  // Define Buttons — each uses a pointer to vector icon data
  m_buttons = {
      {ToolbarButtonID::Prev, Icons::ChevronLeft, {}, true},
      {ToolbarButtonID::Next, Icons::Chevron, {}, true},
      {ToolbarButtonID::RotateL, Icons::Transform, {}, true},
      {ToolbarButtonID::RotateR, Icons::Transform, {}, true},
      {ToolbarButtonID::FlipH, Icons::Flip, {}, true},

      {ToolbarButtonID::LockSize, Icons::Lock, {}, true, false},
      {ToolbarButtonID::BookMode, Icons::Book, {}, false, false},
      {ToolbarButtonID::Gallery, Icons::Gallery, {}, true},

      {ToolbarButtonID::Exif, Icons::Info, {}, true, false},
      {ToolbarButtonID::Ocr, Icons::Ocr, {}, true, false},
      {ToolbarButtonID::RawToggle, Icons::Raw, {}, false, false},
      {ToolbarButtonID::FixExtension, Icons::Warning, {}, false, false, false},
      {ToolbarButtonID::GamutWarning, Icons::Warning, {}, false, false},

      {ToolbarButtonID::CompareToggle, Icons::CompareToggle, {}, true, false},
      {ToolbarButtonID::IndexerRelated, Icons::SimilarImages, {}, true, false},

      // Compare mode buttons (hidden in normal mode)
      {ToolbarButtonID::CompareOpen, Icons::Open, {}, true, false},
      {ToolbarButtonID::CompareSwap, Icons::Swap, {}, true, false},
      {ToolbarButtonID::CompareLayout, Icons::Layout, {}, true, false},
      {ToolbarButtonID::CompareInfo, Icons::Info, {}, true, false},
      {ToolbarButtonID::CompareRawToggle, Icons::Raw, {}, false, false},
      {ToolbarButtonID::CompareDelete, Icons::Delete, {}, true, false},
      {ToolbarButtonID::CompareZoomIn, Icons::ZoomIn, {}, true, false},
      {ToolbarButtonID::CompareZoomOut, Icons::ZoomOut, {}, true, false},
      {ToolbarButtonID::CompareSyncZoom, Icons::Link, {}, true, true},
      {ToolbarButtonID::CompareSyncPan, Icons::Pan, {}, true, true},
      {ToolbarButtonID::CompareSave, Icons::Save, {}, true, false},
      // Animation mode buttons (hidden in normal mode; AnimPlayPause also used in Compare mode)
      {ToolbarButtonID::AnimPrevFrame, Icons::SkipBack, {}, true, false},
      {ToolbarButtonID::AnimPlayPause, Icons::Play, {}, true, false},
      {ToolbarButtonID::AnimNextFrame, Icons::SkipFwd, {}, true, false},
      {ToolbarButtonID::AnimDirtyRect, Icons::Diagnostic, {}, true, false},
      {ToolbarButtonID::CompareExit, Icons::ExitToolbar, {}, true, false},
      // Overlay mode buttons (hidden in normal mode)
      {ToolbarButtonID::OverlayAlphaUp,     Icons::ComboUp,    {}, true, false},
      {ToolbarButtonID::OverlayAlphaDown,   Icons::ComboDown,  {}, true, false},
      {ToolbarButtonID::OverlayPassthrough, Icons::Passthrough,{}, true, false},
      {ToolbarButtonID::OverlayExit,        Icons::ExitToolbar,  {}, true, false},
      // Slideshow mode buttons
      {ToolbarButtonID::SlideshowImmersiveToggle, Icons::Eye, {}, true, false},
      {ToolbarButtonID::SlideshowExit,            Icons::ExitToolbar, {}, true, false},
      // Crop mode buttons
      {ToolbarButtonID::CropCopy,   Icons::Copy,        {}, true, false},
      {ToolbarButtonID::CropSave,   Icons::Save,        {}, true, false},
      {ToolbarButtonID::CropApply,  Icons::Check,       {}, true, false},
      {ToolbarButtonID::CropCancel, Icons::ExitToolbar, {}, true, false},
      // OCR mode buttons
      {ToolbarButtonID::OcrCopy,      Icons::Copy,        {}, true, false},
      {ToolbarButtonID::OcrSelectAll, Icons::SelectAll,   {}, true, false},
      {ToolbarButtonID::OcrExit,      Icons::ExitToolbar, {}, true, false},
      // Pin at the very end
      {ToolbarButtonID::Pin, Icons::Pin, {}, true, false},
  };
}

Toolbar::~Toolbar() {}

bool Toolbar::IsButtonVisibleInMode(
    ToolbarButtonID id,
    bool cropMode,
    bool overlayMode,
    bool slideshowMode,
    bool compareMode,
    bool animMode,
    bool comicOrBookMode,
    bool bookModeAvailable,
    bool isButtonEnabled,
    bool isButtonWarning,
    bool compareHasAnim,
    bool isDirty,
    bool hasIndexerRelated) {
  return IsToolbarButtonVisibleInMode(
      id, cropMode, overlayMode, slideshowMode, compareMode, animMode,
      comicOrBookMode, bookModeAvailable, isButtonEnabled, isButtonWarning,
      compareHasAnim, isDirty, g_config.ShowDirtyRectButton, false, hasIndexerRelated);
}

bool Toolbar::GetPageSeekTarget(uint32_t& outPage) const {
  if (m_pageTotal <= 1 || !m_animProgressHover) return false;
  const float clamped = std::clamp(m_animSeekHoverProgress, 0.0f, 1.0f);
  uint32_t page = static_cast<uint32_t>(std::roundf(clamped * static_cast<float>(m_pageTotal - 1)));
  if (page >= m_pageTotal) page = m_pageTotal - 1;
  outPage = page;
  return true;
}

void Toolbar::SetBookModeState(bool available, bool active, uint32_t currentPage, uint32_t totalPages) {
  m_bookModeAvailable = available;
  m_bookModeActive = available && active;
  m_pageCurrent = currentPage;
  m_pageTotal = totalPages > 0 ? totalPages : 1;
  if (!m_animMode && !m_isDraggingProgress) {
    m_animProgress = (m_pageTotal > 1)
        ? static_cast<float>((std::min<uint32_t>)(m_pageCurrent, m_pageTotal - 1)) / static_cast<float>(m_pageTotal - 1)
        : 0.0f;
  }
  for (auto& btn : m_buttons) {
    if (btn.id == ToolbarButtonID::BookMode) {
      btn.isEnabled = available;
      btn.isToggled = m_bookModeActive;
    }
  }
}

void Toolbar::SetUIScale(float scale) {
  if (scale < 0.75f)
    scale = 0.75f;
  if (scale > 4.0f)
    scale = 4.0f;
  if (fabsf(m_uiScale - scale) < 0.001f)
    return;
  m_uiScale = scale;
  m_textFormatUI.Reset();
}

void Toolbar::CreateResources(ID2D1RenderTarget *pRT) {
  if (!m_brushBg) {
    pRT->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f),
                               &m_brushBg); // Master placeholder
    pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
                               &m_brushIcon);
    pRT->CreateSolidColorBrush(QuickView::UI::Theme::GetThemePalette().accentText,
                               &m_brushIconActive); // Active accent color
    pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.3f),
                               &m_brushIconDisabled);
    pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.3f, 0.3f, 1.0f),
                               &m_brushWarning); // Red for warning
    pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.1f),
                               &m_brushHover); // Hover highlight
    pRT->CreateSolidColorBrush(D2D1::ColorF(0.2f, 0.85f, 0.4f, 1.0f),
                               &m_brushGreen); // Green for Apply/Confirm
    pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.3f, 0.3f, 1.0f),
                               &m_brushRed);   // Red for Cancel/Close
    pRT->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
                               &m_brushWork);  // Reusable working brush

    // Font
    DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown **>(m_dwriteFactory.GetAddressOf()));
  }

  if (!m_dwriteFactory)
    return;
  if (m_textFormatUI &&
      fabsf(m_uiFontScale - m_uiScale) < 0.001f)
    return;

  m_textFormatUI.Reset();
  m_dwriteFactory->CreateTextFormat(
      L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
      DWRITE_FONT_STRETCH_NORMAL, 11.5f * m_uiScale, AppStrings::g.CurrentLocale,
      &m_textFormatUI);
  if (m_textFormatUI) {
    m_textFormatUI->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    m_textFormatUI->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    m_uiFontScale = m_uiScale;
  }
}

void Toolbar::Init(ID2D1RenderTarget *pRT) { CreateResources(pRT); }

void Toolbar::UpdateLayout(float winW, float winH) {
  // Skip layout if window has no valid size yet
  if (winW <= 0 || winH <= 0)
    return;

  const float buttonSize = BUTTON_SIZE * m_uiScale;
  const float gap = GAP * m_uiScale;
  const float padX = PADDING_X * m_uiScale;
  const float padY = PADDING_Y * m_uiScale;
  const float bottomMargin = BOTTOM_MARGIN * m_uiScale;

  auto isCompareButton = [](ToolbarButtonID id) {
    switch (id) {
    case ToolbarButtonID::CompareOpen:
    case ToolbarButtonID::CompareSwap:
    case ToolbarButtonID::CompareLayout:
    case ToolbarButtonID::CompareInfo:
    case ToolbarButtonID::CompareDelete:
    case ToolbarButtonID::CompareZoomIn:
    case ToolbarButtonID::CompareZoomOut:
    case ToolbarButtonID::CompareSyncZoom:
    case ToolbarButtonID::CompareSyncPan:
    case ToolbarButtonID::CompareRawToggle:
    case ToolbarButtonID::CompareSave:
    case ToolbarButtonID::CompareExit:
      return true;
    default:
      return false;
    }
  };
  auto isAlwaysVisible = [](ToolbarButtonID id) {
    return id == ToolbarButtonID::Pin;
  };

  auto isCropButton = [](ToolbarButtonID id) {
    return id == ToolbarButtonID::RotateL ||
           id == ToolbarButtonID::RotateR ||
           id == ToolbarButtonID::FlipH ||
           id == ToolbarButtonID::CropCopy ||
           id == ToolbarButtonID::CropSave ||
           id == ToolbarButtonID::CropApply ||
           id == ToolbarButtonID::CropCancel;
  };
  auto isOcrButton = [](ToolbarButtonID id) {
    return id == ToolbarButtonID::OcrCopy ||
           id == ToolbarButtonID::OcrSelectAll ||
           id == ToolbarButtonID::OcrExit ||
           id == ToolbarButtonID::Pin;
  };

  [[maybe_unused]] auto isNormalButton = [&](ToolbarButtonID id) {
    return !isCompareButton(id) && id != ToolbarButtonID::AnimPlayPause && id != ToolbarButtonID::AnimPrevFrame && id != ToolbarButtonID::AnimNextFrame && id != ToolbarButtonID::AnimDirtyRect && !isAlwaysVisible(id);
  };

  // --- Responsive Hide Priority Tables (per mode) ---
  // Each table lists groups of buttons to hide in order of decreasing priority.
  // The LAST group in each table is the "core" group — if it can't fit, hide the entire toolbar.
  static constexpr ResponsiveHideGroup kCropHideOrder[] = {
      {ToolbarButtonID::FlipH},
      {ToolbarButtonID::RotateL, ToolbarButtonID::RotateR},
      {ToolbarButtonID::CropCopy},
      {ToolbarButtonID::CropSave},
      {ToolbarButtonID::CropApply, ToolbarButtonID::CropCancel},
  };
  static constexpr ResponsiveHideGroup kNormalHideOrder[] = {
      {ToolbarButtonID::Pin},
      {ToolbarButtonID::FlipH},
      {ToolbarButtonID::LockSize},
      {ToolbarButtonID::BookMode},
      {ToolbarButtonID::Gallery},
      {ToolbarButtonID::IndexerRelated},
      {ToolbarButtonID::CompareToggle},
      {ToolbarButtonID::Ocr},
      {ToolbarButtonID::Exif},
      {ToolbarButtonID::RotateL, ToolbarButtonID::RotateR},
      {ToolbarButtonID::Prev, ToolbarButtonID::Next},  // Core — hide => hide toolbar
  };
  static constexpr ResponsiveHideGroup kCompareHideOrder[] = {
      {ToolbarButtonID::Pin},
      {ToolbarButtonID::CompareOpen},
      {ToolbarButtonID::CompareSwap},
      {ToolbarButtonID::CompareDelete},
      {ToolbarButtonID::CompareRawToggle},
      {ToolbarButtonID::AnimPlayPause},
      {ToolbarButtonID::CompareZoomIn, ToolbarButtonID::CompareZoomOut},  // Zoom capsule group
      {ToolbarButtonID::CompareInfo},
      {ToolbarButtonID::CompareSyncPan},
      {ToolbarButtonID::CompareSyncZoom},
      {ToolbarButtonID::CompareLayout},
      {ToolbarButtonID::CompareSave},
      {ToolbarButtonID::CompareExit},  // Core
  };
  static constexpr ResponsiveHideGroup kAnimHideOrder[] = {
      {ToolbarButtonID::Pin},
      {ToolbarButtonID::LockSize},
      {ToolbarButtonID::Exif},
      {ToolbarButtonID::AnimDirtyRect},
      {ToolbarButtonID::Prev, ToolbarButtonID::Next},
      // AnimSpeed capsule hides when AnimNextFrame is hidden (they are visually adjacent)
      {ToolbarButtonID::AnimPrevFrame, ToolbarButtonID::AnimNextFrame},
      {ToolbarButtonID::AnimPlayPause},  // Core
  };
  static constexpr ResponsiveHideGroup kComicHideOrder[] = {
      {ToolbarButtonID::Pin},
      {ToolbarButtonID::BookMode},
      {ToolbarButtonID::RotateL, ToolbarButtonID::RotateR},
      {ToolbarButtonID::Gallery},
      {ToolbarButtonID::CompareToggle},
      {ToolbarButtonID::Ocr},
      {ToolbarButtonID::Exif},
      {ToolbarButtonID::Prev, ToolbarButtonID::Next},  // Core
  };
  // Overlay mode: minimal buttons, less likely to overflow but still covered
  static constexpr ResponsiveHideGroup kOverlayHideOrder[] = {
      {ToolbarButtonID::Pin},
      {ToolbarButtonID::LockSize},
      {ToolbarButtonID::CompareZoomIn, ToolbarButtonID::CompareZoomOut},
      {ToolbarButtonID::OverlayPassthrough},
      {ToolbarButtonID::OverlayAlphaUp, ToolbarButtonID::OverlayAlphaDown},
      {ToolbarButtonID::OverlayExit},  // Core
  };

  static constexpr ResponsiveHideGroup kSlideshowHideOrder[] = {
      {ToolbarButtonID::Pin},
      {ToolbarButtonID::Exif},
      {ToolbarButtonID::Gallery},
      {ToolbarButtonID::SlideshowImmersiveToggle},
      {ToolbarButtonID::AnimPrevFrame, ToolbarButtonID::AnimNextFrame},
      {ToolbarButtonID::AnimPlayPause},
      {ToolbarButtonID::SlideshowExit},  // Core
  };

  static constexpr ResponsiveHideGroup kOcrHideOrder[] = {
      {ToolbarButtonID::Pin},
      {ToolbarButtonID::OcrSelectAll},
      {ToolbarButtonID::OcrCopy, ToolbarButtonID::OcrExit},  // Core
  };

  // Select the appropriate hide table for the current mode
  const bool comicOrBookActive = m_comicMode || m_bookModeActive;
  const ResponsiveHideGroup* hideOrder = kNormalHideOrder;
  int hideOrderCount = (int)std::size(kNormalHideOrder);
  if (m_cropMode) {
      hideOrder = kCropHideOrder;
      hideOrderCount = (int)std::size(kCropHideOrder);
  } else if (m_ocrMode) {
      hideOrder = kOcrHideOrder;
      hideOrderCount = (int)std::size(kOcrHideOrder);
  } else if (m_overlayMode) {
      hideOrder = kOverlayHideOrder;
      hideOrderCount = (int)std::size(kOverlayHideOrder);
  } else if (m_slideshowMode) {
      hideOrder = kSlideshowHideOrder;
      hideOrderCount = (int)std::size(kSlideshowHideOrder);
  } else if (comicOrBookActive) {
      hideOrder = kComicHideOrder;
      hideOrderCount = (int)std::size(kComicHideOrder);
  } else if (m_compareMode) {
      hideOrder = kCompareHideOrder;
      hideOrderCount = (int)std::size(kCompareHideOrder);
  } else if (m_animMode) {
      hideOrder = kAnimHideOrder;
      hideOrderCount = (int)std::size(kAnimHideOrder);
  }

  // Helper: check if a button ID is in the responsive hidden set
  auto isResponsiveHidden = [this](ToolbarButtonID id) -> bool {
      auto idx = static_cast<unsigned>(id);
      return idx < 64 && (m_responsiveHiddenSet & (1ULL << idx)) != 0;
  };

  auto isVisibleButton = [&](const ToolbarButton &btn) {
    if (m_cropMode) {
      return isCropButton(btn.id);
    }
    // Responsive hide check (applied on top of mode-based visibility)
    if (isResponsiveHidden(btn.id)) return false;
    if (m_ocrMode) {
      return isOcrButton(btn.id);
    }

    if (btn.id == ToolbarButtonID::Gallery && (winH < 450.0f || winW < 600.0f)) {
      return false;
    }
    if (btn.id == ToolbarButtonID::PageSeek) {
      return false;
    }
    if (m_slideshowMode) {
      return IsButtonVisibleInMode(btn.id, false, false, true, false, false, false, m_bookModeAvailable, btn.isEnabled, btn.isWarning, m_compareHasAnim, false);
    }
    if (m_overlayMode) {
      return IsButtonVisibleInMode(btn.id, false, true, false, false, false, false, m_bookModeAvailable, btn.isEnabled, btn.isWarning, m_compareHasAnim, false);
    }
    if (m_compareMode && !comicOrBookActive) {
      auto& primaryPane = GetPaneContext(PaneSlot::Primary);
      auto& leftPane = GetPaneContext(PaneSlot::Left);
      bool hasCrop = primaryPane.editState.HasCrop || leftPane.editState.HasCrop || g_cropState.IsActive;
      bool hasSr = (primaryPane.metadata.HasSr && primaryPane.metadata.SrScale > 1.0f) ||
                   (primaryPane.resource.promotedSrBitmap != nullptr) ||
                   (primaryPane.resource.currentSrLevel > 1.001f) ||
                   (leftPane.metadata.HasSr && leftPane.metadata.SrScale > 1.0f);
      bool isDirty = hasCrop || hasSr || primaryPane.editState.IsDirty || leftPane.editState.IsDirty;
      return IsButtonVisibleInMode(btn.id, false, false, false, true, false, false, m_bookModeAvailable, btn.isEnabled, btn.isWarning, m_compareHasAnim, isDirty);
    }
    if (m_animMode && !comicOrBookActive) {
      return IsButtonVisibleInMode(btn.id, false, false, false, m_compareMode, true, false, m_bookModeAvailable, btn.isEnabled, btn.isWarning, m_compareHasAnim, false);
    }
    const bool isDirty = GetPaneContext(PaneSlot::Primary).editState.IsDirty;
    return IsButtonVisibleInMode(btn.id, false, false, false, m_compareMode, false, comicOrBookActive, m_bookModeAvailable, btn.isEnabled, btn.isWarning, m_compareHasAnim, isDirty, m_indexerRelatedCount > 0);
  };

  // Helper: calculate total toolbar width for the current visible button set
  auto calcTotalWidth = [&]() -> float {
    int count = 0;
    bool hasZoom = false;
    bool hasSpeed = (m_animMode || m_slideshowMode) && !m_overlayMode;
    for (const auto &btn : m_buttons) {
      if (isVisibleButton(btn)) count++;
      if ((m_compareMode || m_overlayMode) && (btn.id == ToolbarButtonID::CompareZoomIn || btn.id == ToolbarButtonID::CompareZoomOut)) {
        if (isVisibleButton(btn)) hasZoom = true;
      }
    }
    // If AnimNextFrame is hidden (responsive), the speed capsule should also vanish
    if (hasSpeed && isResponsiveHidden(ToolbarButtonID::AnimNextFrame)) hasSpeed = false;

    float w = padX * 2 + (count * buttonSize);
    if (count > 1) w += (count - 1) * gap;
    if ((m_compareMode || m_overlayMode) && hasZoom) {
      const float zoomGap = 2.0f * m_uiScale;
      w += (56.0f * m_uiScale) + (zoomGap * 2.0f) - gap;
    }
    if ((m_animMode || m_slideshowMode) && hasSpeed) {
      const float speedGap = 2.0f * m_uiScale;
      w += (56.0f * m_uiScale) + (speedGap * 2.0f) - gap;
    }
    return w;
  };

  // --- Responsive Hide Loop ---
  m_responsiveHiddenSet = 0;
  m_windowTooNarrow = false;
  float totalW = calcTotalWidth();

  if (totalW > winW) {
    // Progressively hide groups until it fits or we exhaust all groups
    for (int g = 0; g < hideOrderCount; ++g) {
      // Mark all buttons in this group as responsively hidden
      for (int k = 0; k < 4 && hideOrder[g].ids[k] != ToolbarButtonID::None; ++k) {
        auto idx = static_cast<unsigned>(hideOrder[g].ids[k]);
        if (idx < 64) m_responsiveHiddenSet |= (1ULL << idx);
      }
      totalW = calcTotalWidth();
      if (totalW <= winW) break;  // Fits now

      // If we just hid the last (core) group and it still doesn't fit → hide entire toolbar
      if (g == hideOrderCount - 1) {
        m_windowTooNarrow = true;
      }
    }
  }

  m_minRequiredWidth = totalW + (PADDING_X * 2 * m_uiScale);

  float startX = (winW - totalW) / 2.0f;
  const float effectiveBottom = winH - (std::max)(0.0f, m_safeBottomInset);
  float startY = (std::max)(4.0f * m_uiScale, effectiveBottom - bottomMargin - buttonSize - padY * 2);

  m_bgRect =
      D2D1::RoundedRect(D2D1::RectF(startX, startY, startX + totalW,
                                    startY + buttonSize + padY * 2),
                        20.0f * m_uiScale, 20.0f * m_uiScale // Capsule radius
      );

  // Layout Buttons
  float cx = startX + padX;
  float cy = startY + padY;
  const float stepW = 56.0f * m_uiScale;
  const float stepH = buttonSize * 0.78f;
  const float stepY = cy + (buttonSize - stepH) * 0.5f;
  const float zoomGap = 2.0f * m_uiScale;
  m_compareStepRect = D2D1::RectF(0, 0, 0, 0);
  m_compareStepUpRect = D2D1::RectF(0, 0, 0, 0);
  m_compareStepDownRect = D2D1::RectF(0, 0, 0, 0);
  m_animSpeedRect = D2D1::RectF(0, 0, 0, 0);
  m_animSpeedUpRect = D2D1::RectF(0, 0, 0, 0);
  m_animSpeedDownRect = D2D1::RectF(0, 0, 0, 0);
  m_animProgressRect = D2D1::RectF(0, 0, 0, 0);
  bool stepInserted = false;
  bool speedInserted = false;
  
  const bool hasPageScrubber = HasPageScrubber();
  if (m_animMode || hasPageScrubber) {
      // Expand upwards to capture pointer tip and frame/page text, contract downwards to avoid buttons (+2.0f)
      m_animProgressRect = D2D1::RectF(m_bgRect.rect.left + 20.0f * m_uiScale, m_bgRect.rect.top - 28.0f * m_uiScale, m_bgRect.rect.right - 20.0f * m_uiScale, m_bgRect.rect.top + 2.0f * m_uiScale);
  }
  if (hasPageScrubber && !m_isDraggingProgress) {
      m_animProgress = (m_pageTotal > 1)
          ? static_cast<float>(std::min<uint32_t>(m_pageCurrent, m_pageTotal - 1)) / static_cast<float>(m_pageTotal - 1)
          : 0.0f;
  }

  for (auto &btn : m_buttons) {
    bool visible = isVisibleButton(btn);
    // Sync Pin State
    if (btn.id == ToolbarButtonID::Pin) {
      btn.isToggled = m_isPinned;
      btn.iconGlyph = m_isPinned ? Icons::Unpin : Icons::Pin;
    }
    if (btn.id == ToolbarButtonID::LockSize) {
        btn.isToggled = g_runtime.LockWindowSize;
        btn.iconGlyph = g_runtime.LockWindowSize ? Icons::Lock : Icons::Unlock;
    }

    if (btn.id == ToolbarButtonID::CompareToggle) {
      btn.iconGlyph = Icons::CompareToggle;
    }

    if (visible) {
      btn.rect = D2D1::RectF(cx, cy, cx + buttonSize, cy + buttonSize);
      cx += buttonSize + gap;

      if ((m_compareMode || m_overlayMode) && btn.id == ToolbarButtonID::CompareZoomIn && !stepInserted) {
        cx -= gap; // Backtrack to remove standard gap
        cx += zoomGap; // Padding before capsule
        m_compareStepRect = D2D1::RectF(cx, stepY, cx + stepW, stepY + stepH);
        const float stepBtnW = 14.0f * m_uiScale;
        m_compareStepUpRect = D2D1::RectF(m_compareStepRect.right - stepBtnW,
                                          m_compareStepRect.top,
                                          m_compareStepRect.right,
                                          m_compareStepRect.top +
                                              (stepH * 0.5f));
        m_compareStepDownRect = D2D1::RectF(
            m_compareStepRect.right - stepBtnW,
            m_compareStepRect.top + (stepH * 0.5f),
            m_compareStepRect.right, m_compareStepRect.bottom);
        cx += stepW + zoomGap; // Capsule width + padding after
        stepInserted = true;
      }
      
      if ((m_animMode || m_slideshowMode) && btn.id == ToolbarButtonID::AnimNextFrame &&
          !speedInserted) {
        cx -= gap; // Backtrack standard gap
        const float speedGap = 2.0f * m_uiScale;
        cx += speedGap;
        m_animSpeedRect = D2D1::RectF(cx, stepY, cx + stepW, stepY + stepH);
        const float sBtnW = 14.0f * m_uiScale;
        m_animSpeedUpRect = D2D1::RectF(m_animSpeedRect.right - sBtnW,
                                        m_animSpeedRect.top,
                                        m_animSpeedRect.right,
                                        m_animSpeedRect.top + (stepH * 0.5f));
        m_animSpeedDownRect = D2D1::RectF(
            m_animSpeedRect.right - sBtnW,
            m_animSpeedRect.top + (stepH * 0.5f),
            m_animSpeedRect.right, m_animSpeedRect.bottom);
        cx += stepW + speedGap;
        speedInserted = true;
      }
    } else {
      btn.rect = D2D1::RectF(0, 0, 0, 0); // Hide
    }
  }
}

const wchar_t *GetTooltipText(const ToolbarButton &btn) {
  switch (btn.id) {
  case ToolbarButtonID::SlideshowImmersiveToggle:
    return AppStrings::g.Toolbar_Tooltip_SlideshowImmersiveToggle;
  case ToolbarButtonID::SlideshowExit:
    return AppStrings::g.Toolbar_Tooltip_SlideshowExit;
  case ToolbarButtonID::Prev:
    return AppStrings::g.Toolbar_Tooltip_Prev;
  case ToolbarButtonID::Next:
    return AppStrings::g.Toolbar_Tooltip_Next;
  case ToolbarButtonID::RotateL:
    return AppStrings::g.Toolbar_Tooltip_RotateL;
  case ToolbarButtonID::RotateR:
    return AppStrings::g.Toolbar_Tooltip_RotateR;
  case ToolbarButtonID::FlipH:
    return AppStrings::g.Toolbar_Tooltip_FlipH;
  case ToolbarButtonID::LockSize:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_Unlock
                         : AppStrings::g.Toolbar_Tooltip_Lock;
  case ToolbarButtonID::BookMode:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_BookModeOn
                         : AppStrings::g.Toolbar_Tooltip_BookModeOff;
  case ToolbarButtonID::Gallery:
    return AppStrings::g.Toolbar_Tooltip_Gallery;
  case ToolbarButtonID::Exif:
    return AppStrings::g.Toolbar_Tooltip_Info;
  case ToolbarButtonID::Ocr:
    return AppStrings::g.Toolbar_Tooltip_Ocr;
  case ToolbarButtonID::OcrCopy:
    return AppStrings::g.Toolbar_Tooltip_OcrCopy;
  case ToolbarButtonID::OcrSelectAll:
    return AppStrings::g.Toolbar_Tooltip_OcrSelectAll;
  case ToolbarButtonID::OcrExit:
    return AppStrings::g.Toolbar_Tooltip_CropCancel;
  case ToolbarButtonID::RawToggle:
    // [RAW+JPEG Pairing] On a paired item the button switches the displayed
    // file rather than the decode quality
    if (btn.isPaired)
      return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_RawPairBack
                           : AppStrings::g.Toolbar_Tooltip_RawPairView;
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_RawFull
                         : AppStrings::g.Toolbar_Tooltip_RawPreview;
  case ToolbarButtonID::CompareRawToggle:
    if (!btn.isEnabled) return nullptr;
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_RawFull
                         : AppStrings::g.Toolbar_Tooltip_RawPreview;
  case ToolbarButtonID::FixExtension:
    return AppStrings::g.Toolbar_Tooltip_FixExtension;
  case ToolbarButtonID::GamutWarning:
    return AppStrings::g.Toolbar_Tooltip_GamutWarning;
  case ToolbarButtonID::Pin:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_Unpin
                         : AppStrings::g.Toolbar_Tooltip_Pin;
  case ToolbarButtonID::CompareToggle:
    if (g_navigator.GetArchive() != nullptr || g_navigator.IsBookModeActive()) {
      return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_SinglePage : AppStrings::g.Toolbar_Tooltip_DualPage;
    }
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_NormalMode : AppStrings::g.Toolbar_Tooltip_CompareMode;
  case ToolbarButtonID::IndexerRelated:
    return (AppStrings::g.Context_IndexerRelated && AppStrings::g.Context_IndexerRelated[0])
        ? AppStrings::g.Context_IndexerRelated
        : L"Similar / Related Images";
  case ToolbarButtonID::CompareOpen:
    return AppStrings::g.Toolbar_Tooltip_CompareOpen;
  case ToolbarButtonID::CompareSwap:
    return AppStrings::g.Toolbar_Tooltip_CompareSwap;
  case ToolbarButtonID::CompareLayout:
    return AppStrings::g.Toolbar_Tooltip_CompareLayout;
  case ToolbarButtonID::CompareInfo:
    return AppStrings::g.Toolbar_Tooltip_CompareInfo;
  case ToolbarButtonID::CompareDelete:
    return AppStrings::g.Toolbar_Tooltip_CompareDelete;
  case ToolbarButtonID::CompareZoomIn:
    return AppStrings::g.Toolbar_Tooltip_CompareZoomIn;
  case ToolbarButtonID::CompareZoomOut:
    return AppStrings::g.Toolbar_Tooltip_CompareZoomOut;
  case ToolbarButtonID::CompareSyncZoom:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_CompareSyncZoomOn : AppStrings::g.Toolbar_Tooltip_CompareSyncZoomOff;
  case ToolbarButtonID::CompareSyncPan:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_CompareSyncPanOn : AppStrings::g.Toolbar_Tooltip_CompareSyncPanOff;
  case ToolbarButtonID::CompareSave:
    return AppStrings::g.Toolbar_Tooltip_CompareSave;
  case ToolbarButtonID::CompareExit:
    return AppStrings::g.Toolbar_Tooltip_CompareExit;
  case ToolbarButtonID::AnimPlayPause:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_AnimPause : AppStrings::g.Toolbar_Tooltip_AnimPlay;
  case ToolbarButtonID::AnimPrevFrame:
    return AppStrings::g.Toolbar_Tooltip_AnimPrev;
  case ToolbarButtonID::AnimNextFrame:
    return AppStrings::g.Toolbar_Tooltip_AnimNext;
  case ToolbarButtonID::AnimDirtyRect:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_AnimDirtyOn : AppStrings::g.Toolbar_Tooltip_AnimDirtyOff;
  case ToolbarButtonID::OverlayAlphaUp:
    return AppStrings::g.Toolbar_Tooltip_OverlayAlphaUp;
  case ToolbarButtonID::OverlayAlphaDown:
    return AppStrings::g.Toolbar_Tooltip_OverlayAlphaDown;
  case ToolbarButtonID::OverlayPassthrough:
    return btn.isToggled ? AppStrings::g.Toolbar_Tooltip_OverlayPassthroughOff : AppStrings::g.Toolbar_Tooltip_OverlayPassthroughOn;
  case ToolbarButtonID::OverlayExit:
    return AppStrings::g.Toolbar_Tooltip_OverlayExit;
  case ToolbarButtonID::CropCopy:
    return AppStrings::g.Toolbar_Tooltip_CropCopy;
  case ToolbarButtonID::CropSave:
    return AppStrings::g.Toolbar_Tooltip_CropSave;
  case ToolbarButtonID::CropApply:
    return AppStrings::g.Toolbar_Tooltip_CropApply;
  case ToolbarButtonID::CropCancel:
    return AppStrings::g.Toolbar_Tooltip_CropCancel;
  default:
    return nullptr;
  }
}

void Toolbar::Render(ID2D1RenderTarget *pRT) {
  if (m_opacity <= 0.0f)
    return;

  if (m_windowTooNarrow)
    return;

  extern GalleryOverlay g_gallery;
  extern SettingsOverlay g_settingsOverlay;
  extern HelpOverlay g_helpOverlay;
  bool isFullGridGallery = g_gallery.IsVisible() && g_gallery.GetMode() == GalleryMode::FullGrid;
  if (g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || isFullGridGallery) return;

  CreateResources(pRT);

  const auto& tp = QuickView::UI::Theme::GetThemePalette();
  bool isLight = tp.isLight;
  m_brushBg->SetColor(isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f));
  m_brushIcon->SetColor(isLight ? D2D1::ColorF(D2D1::ColorF::Black) : D2D1::ColorF(D2D1::ColorF::White));
  m_brushIconActive->SetColor(tp.accentText);
  m_brushIconDisabled->SetColor(isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.3f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.3f));
  m_brushWarning->SetColor(D2D1::ColorF(1.0f, 0.3f, 0.3f, 1.0f));
  m_brushHover->SetColor(isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.1f));

  ComPtr<ID2D1Layer> layer;
  if (SUCCEEDED(pRT->CreateLayer(&layer))) {
    D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters();
    params.contentBounds = m_bgRect.rect;
    
    // [Fix] Expand layer bounds to accommodate shadow diffusion
    // Gaussian shadow standard deviation is 12.0f * uiScale, 3-sigma is 36.0f. 
    // We add a 60px margin to be safe.
    float shadowMargin = 60.0f * m_uiScale;
    params.contentBounds.left -= shadowMargin;
    params.contentBounds.top -= shadowMargin;
    params.contentBounds.right += shadowMargin;
    params.contentBounds.bottom += shadowMargin;

    const bool hasPageScrubber = HasPageScrubber();
    if (m_animMode || hasPageScrubber) {
      params.contentBounds.top -= 10.0f * m_uiScale; // Extra room for progress bar
    }
    params.opacity = m_opacity;

    pRT->PushLayer(params, layer.Get());

    ComPtr<ID2D1DeviceContext> dc;
    if (SUCCEEDED(pRT->QueryInterface(IID_PPV_ARGS(&dc))) && m_bgCmdList) {
        m_geekGlass.InitializeResources(dc.Get());
        
        QuickView::UI::GeekGlass::GeekGlassConfig config;
        config.theme = IsLightThemeActive() ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
        config.panelBounds = m_bgRect.rect;
        config.cornerRadius = m_bgRect.radiusX;
        config.enableGeekGlass = g_config.EnableGeekGlass;
        config.tintProfile = g_config.GlassTintProfile;
        config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
        config.tintAlpha = g_config.GlassTintAlpha;
        config.specularOpacity = g_config.GlassSpecularOpacity;
        config.blurStandardDeviation = g_config.GlassBlurSigma * m_uiScale;
        config.opacity = g_config.GlassPanelsOpacity / 100.0f;
        if (g_config.EnableGeekGlass) {
            config.opacity = g_config.GlassPanelsOpacity / 100.0f;
        } 
        config.strokeWeight = g_config.GetVectorStrokeWeight();
        config.shadowOpacity = g_config.GlassShadowOpacity;
        config.pBackgroundCommandList = m_bgCmdList;
        config.backgroundTransform = m_bgTransform;
        
        m_geekGlass.DrawGeekGlassPanel(dc.Get(), config);

        // [Material Boost] Consistency
        if (g_config.EnableGeekGlass) {
            float masterOpacity = g_config.GlassPanelsOpacity / 100.0f;
            
            // Theme-aware Material Filler
            bool isLight = IsLightThemeActive();
            D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
            m_brushBg->SetColor(fillerColor);
            m_brushBg->SetOpacity(masterOpacity); 

            // [Fix] Match corner radius exactly to prevent straight-edge leaking
            pRT->FillRoundedRectangle(D2D1::RoundedRect(m_bgRect.rect, config.cornerRadius, config.cornerRadius), m_brushBg.Get());
            
            // Restore High-end Reflexes
            m_geekGlass.DrawGeekGlassToppings(dc.Get(), config);
        }
    } else {
        m_brushBg->SetOpacity(g_config.GlassPanelsOpacity / 100.0f);
        pRT->FillRoundedRectangle(m_bgRect, m_brushBg.Get());
    }
    
    // [v10.5] Animation / Multi-page Progress Bar - dynamic placement and thickness
    if ((m_animMode || hasPageScrubber) && m_animProgress >= 0.0f) {
      float barLeft = m_bgRect.rect.left + 20.0f * m_uiScale;
      float barRight = m_bgRect.rect.right - 20.0f * m_uiScale;
      float barY = m_bgRect.rect.top - 1.0f * m_uiScale; // Draw outside the background rectangle
      if (m_animProgressHover) barY -= 1.0f * m_uiScale; // Shift up slightly when hovered
      float barW = barRight - barLeft;
      float displayProgress = m_isDraggingProgress ? m_animSeekHoverProgress : m_animProgress;
      float fillW = barW * displayProgress;
      float lineThickness = m_animProgressHover ? 4.0f * m_uiScale : 2.0f * m_uiScale;
      float halfH = lineThickness * 0.5f;
      float cornerRadius = halfH;
      
      D2D1_RECT_F trackRect = D2D1::RectF(barLeft, barY - halfH, barRight, barY + halfH);
      
      // Track (subtle)
      m_brushWork->SetColor(D2D1::ColorF(0.3f, 0.3f, 0.4f, 0.3f));
      pRT->FillRoundedRectangle(D2D1::RoundedRect(trackRect, cornerRadius, cornerRadius), m_brushWork.Get());
      
      // Fill (theme accent when playing or in page mode, caution orange when animation paused)
      const bool barAccentActive = hasPageScrubber || m_animPlaying;
      if (fillW > 0.5f) {
        D2D1_COLOR_F accentColor = barAccentActive
          ? D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.88f)
          : D2D1::ColorF(1.0f, 0.72f, 0.18f, 0.85f); // Caution orange when paused
        m_brushWork->SetColor(accentColor);
        
        D2D1_RECT_F fillRect = D2D1::RectF(barLeft, barY - halfH, barLeft + fillW, barY + halfH);
        pRT->FillRoundedRectangle(D2D1::RoundedRect(fillRect, cornerRadius, cornerRadius), m_brushWork.Get());
        
        // Playhead dot
        float dotRadius = m_animProgressHover ? 4.0f * m_uiScale : 3.0f * m_uiScale;
        D2D1_ELLIPSE dot = D2D1::Ellipse(D2D1::Point2F(barLeft + fillW, barY), dotRadius, dotRadius);
        D2D1_COLOR_F dotColor = barAccentActive
          ? (m_animProgressHover ? tp.accentText : D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.95f))
          : D2D1::ColorF(1.0f, 0.72f, 0.18f, 0.95f);
        dotColor.a = 0.95f;
        m_brushWork->SetColor(dotColor);
        pRT->FillEllipse(dot, m_brushWork.Get());
      }
      
      // Frame/Page Index Text (Show on hover)
      const uint32_t scrubTotal = m_animMode ? m_totalFrames : m_pageTotal;
      const uint32_t scrubCur = m_animMode ? m_currentFrame : m_pageCurrent;
      if (scrubTotal > 1 && m_animProgressHover) {
        uint32_t displayFrame = scrubCur;
        
        // Show the frame/page at the mouse cursor position when paused or in page mode
        if (!m_animPlaying || hasPageScrubber) {
             const float clampedProgress = std::clamp(m_animSeekHoverProgress, 0.0f, 1.0f);
             displayFrame = static_cast<uint32_t>(std::roundf(clampedProgress * static_cast<float>(scrubTotal - 1)));
             if (displayFrame >= scrubTotal) displayFrame = scrubTotal - 1;
        }

        wchar_t frameTxt[64];
        swprintf_s(frameTxt, L"%u / %u", displayFrame + 1, scrubTotal);
        
        // Draw text centered above the progress bar with a transparent background
        if (m_textFormatUI && m_dwriteFactory) {
            ComPtr<IDWriteTextLayout> textLayout;
            if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(frameTxt, (UINT32)wcslen(frameTxt), m_textFormatUI.Get(), 500.0f, 50.0f, &textLayout))) {
                DWRITE_TEXT_METRICS metrics;
                textLayout->GetMetrics(&metrics);
                
                float pillW = metrics.width + 16.0f * m_uiScale;
                float pillH = 20.0f * m_uiScale;
                float pillX = barLeft + (barW - pillW) * 0.5f;
                float pillY = barY - pillH - 6.0f * m_uiScale;
                
                D2D1_RECT_F pillRect = D2D1::RectF(pillX, pillY, pillX + pillW, pillY + pillH);
                
                // Draw background pill (use solid tooltip opacity matching standard toolbar tooltips)
                D2D1_COLOR_F tipBgBase = isLight 
                    ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f)
                    : D2D1::ColorF(0.15f, 0.15f, 0.15f, 0.95f);
                m_brushWork->SetColor(tipBgBase);
                pRT->FillRoundedRectangle(D2D1::RoundedRect(pillRect, 4.0f * m_uiScale, 4.0f * m_uiScale), m_brushWork.Get());
                
                // Text color follows global theme text/icon brush for crisp contrast on dark and light themes
                ID2D1Brush* textBrush = m_brushIcon.Get();
                if (m_animMode && !m_animPlaying) {
                  m_brushWork->SetColor(D2D1::ColorF(1.0f, 0.72f, 0.18f, 0.96f));
                  textBrush = m_brushWork.Get();
                }
                pRT->DrawText(frameTxt, (UINT32)wcslen(frameTxt), m_textFormatUI.Get(), pillRect, textBrush);
            }
        }
      }
    }

    for (const auto &btn : m_buttons) {
      if (btn.rect.right == 0)
        continue;

      if (btn.isHovered) {
        D2D1_ROUNDED_RECT hoverRect =
            D2D1::RoundedRect(btn.rect, 6.0f * m_uiScale, 6.0f * m_uiScale);
        pRT->FillRoundedRectangle(hoverRect, m_brushHover.Get());
      }

      ID2D1SolidColorBrush *pBrush = m_brushIcon.Get();
      if (btn.isToggled)
        pBrush = m_brushIconActive.Get();
      if (btn.isWarning && btn.id != ToolbarButtonID::CompareRawToggle)
        pBrush = m_brushWarning.Get();
      if (btn.id == ToolbarButtonID::CompareRawToggle && !btn.isEnabled)
        pBrush = m_brushIconDisabled.Get();
      if (btn.id == ToolbarButtonID::LockSize && btn.isToggled)
        pBrush = m_brushIconActive.Get();
      if (btn.id == ToolbarButtonID::Pin && btn.isToggled)
        pBrush = m_brushIconActive.Get();
      // [v10.5] Animation button states
      if (btn.id == ToolbarButtonID::AnimPlayPause && m_animPlaying)
        pBrush = m_brushIconActive.Get();
      if (btn.id == ToolbarButtonID::AnimDirtyRect && m_animDirtyRect)
        pBrush = m_brushIconActive.Get();
      if (btn.id == ToolbarButtonID::CropSave)
        pBrush = m_brushIconActive.Get();
      if (btn.id == ToolbarButtonID::CropApply && m_brushGreen)
        pBrush = m_brushGreen.Get();
      if ((btn.id == ToolbarButtonID::CropCancel || btn.id == ToolbarButtonID::OcrExit) && m_brushRed)
        pBrush = m_brushRed.Get();

      // Scale down the vector icon to match original font sizes
      float targetSize = (btn.id == ToolbarButtonID::CompareExit) ? 14.0f * m_uiScale : 16.0f * m_uiScale;
      float padX = ((btn.rect.right - btn.rect.left) - targetSize) * 0.5f;
      float padY = ((btn.rect.bottom - btn.rect.top) - targetSize) * 0.5f;
      D2D1_RECT_F iconRect = D2D1::RectF(
          btn.rect.left + padX, btn.rect.top + padY,
          btn.rect.right - padX, btn.rect.bottom - padY);

      // RotateL: mirror the shared Transform icon horizontally
      if (btn.id == ToolbarButtonID::RotateL) {
        D2D1::Matrix3x2F originalTransform;
        pRT->GetTransform(&originalTransform);
        float cx = (btn.rect.left + btn.rect.right) * 0.5f;
        float cy = (btn.rect.top + btn.rect.bottom) * 0.5f;
        pRT->SetTransform(
            D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, D2D1::Point2F(cx, cy)) *
            originalTransform);
        GeekIconRenderer::DrawVectorIcon(pRT, *btn.iconGlyph, iconRect, pBrush);
        pRT->SetTransform(originalTransform);
        continue;
      }

      GeekIconRenderer::DrawVectorIcon(pRT, *btn.iconGlyph, iconRect, pBrush);

      if (btn.badgeCount > 0 && m_textFormatUI) {
        wchar_t badgeBuf[16]{};
        if (btn.badgeCount > 99) {
          wcscpy_s(badgeBuf, L"99+");
        } else {
          swprintf_s(badgeBuf, L"%u", btn.badgeCount);
        }
        const D2D1_RECT_F badgeRect = D2D1::RectF(
            btn.rect.left,
            btn.rect.top - 1.0f * m_uiScale,
            btn.rect.right - 2.0f * m_uiScale,
            btn.rect.top + 11.0f * m_uiScale);
        m_textFormatUI->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        m_brushWork->SetColor(D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, 1.0f));
        pRT->DrawText(badgeBuf, static_cast<UINT32>(wcslen(badgeBuf)), m_textFormatUI.Get(), badgeRect, m_brushWork.Get());
        m_textFormatUI->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
      }
    }

    if ((m_compareMode || m_overlayMode) && m_compareStepRect.right > m_compareStepRect.left) {
      D2D1_ROUNDED_RECT stepRect = D2D1::RoundedRect(
          m_compareStepRect, 6.0f * m_uiScale, 6.0f * m_uiScale);
      pRT->FillRoundedRectangle(stepRect, m_brushHover.Get());

      if (m_compareStepUpHover) {
        D2D1_ROUNDED_RECT upRect = D2D1::RoundedRect(
            m_compareStepUpRect, 4.0f * m_uiScale, 4.0f * m_uiScale);
        pRT->FillRoundedRectangle(upRect, m_brushIconActive.Get());
      } else if (m_compareStepDownHover) {
        D2D1_ROUNDED_RECT downRect = D2D1::RoundedRect(
            m_compareStepDownRect, 4.0f * m_uiScale, 4.0f * m_uiScale);
        pRT->FillRoundedRectangle(downRect, m_brushIconActive.Get());
      }

      const float stepBtnW = 14.0f * m_uiScale;
      D2D1_RECT_F divider = D2D1::RectF(
          m_compareStepRect.right - stepBtnW, m_compareStepRect.top + 2.0f * m_uiScale,
          m_compareStepRect.right - stepBtnW + 1.0f, m_compareStepRect.bottom - 2.0f * m_uiScale);
      pRT->FillRectangle(divider, m_brushIconDisabled.Get());

      wchar_t buf[16]{};
      swprintf_s(buf, L"%.1f%%", m_compareZoomStepPercent);
      D2D1_RECT_F textRect = D2D1::RectF(
          m_compareStepRect.left + 2.0f * m_uiScale, m_compareStepRect.top,
          m_compareStepRect.right - stepBtnW, m_compareStepRect.bottom);
      IDWriteTextFormat *stepFormat = m_textFormatUI.Get();
      
      // Use standard DrawText which handles standard fonts correctly
      pRT->DrawText(buf, (UINT32)wcslen(buf), stepFormat, textRect, m_brushIcon.Get());

      ComPtr<ID2D1Factory> factory;
      pRT->GetFactory(&factory);
      if (factory) {
        auto drawChevron = [&](const D2D1_RECT_F &rect, bool up) {
          const float cx = (rect.left + rect.right) * 0.5f;
          const float cy = (rect.top + rect.bottom) * 0.5f;
          const float size = 3.5f * m_uiScale;
          ComPtr<ID2D1PathGeometry> path;
          factory->CreatePathGeometry(&path);
          ComPtr<ID2D1GeometrySink> sink;
          path->Open(&sink);
          if (up) {
            sink->BeginFigure(D2D1::Point2F(cx - size, cy + size), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx, cy - size));
            sink->AddLine(D2D1::Point2F(cx + size, cy + size));
          } else {
            sink->BeginFigure(D2D1::Point2F(cx - size, cy - size), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx, cy + size));
            sink->AddLine(D2D1::Point2F(cx + size, cy - size));
          }
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          sink->Close();
          pRT->DrawGeometry(path.Get(), m_brushIcon.Get(), 1.5f * m_uiScale);
        };
        drawChevron(m_compareStepUpRect, true);
        drawChevron(m_compareStepDownRect, false);
      }
    }
    
    // [v10.5] Animation speed capsule
    if ((m_animMode || m_slideshowMode) && m_animSpeedRect.right > m_animSpeedRect.left) {
      D2D1_ROUNDED_RECT speedRect = D2D1::RoundedRect(
          m_animSpeedRect, 6.0f * m_uiScale, 6.0f * m_uiScale);
      pRT->FillRoundedRectangle(speedRect, m_brushHover.Get());

      if (m_animSpeedUpHover) {
        D2D1_ROUNDED_RECT upRect = D2D1::RoundedRect(
            m_animSpeedUpRect, 4.0f * m_uiScale, 4.0f * m_uiScale);
        pRT->FillRoundedRectangle(upRect, m_brushIconActive.Get());
      } else if (m_animSpeedDownHover) {
        D2D1_ROUNDED_RECT downRect = D2D1::RoundedRect(
            m_animSpeedDownRect, 4.0f * m_uiScale, 4.0f * m_uiScale);
        pRT->FillRoundedRectangle(downRect, m_brushIconActive.Get());
      }

      const float sBtnW = 14.0f * m_uiScale;
      D2D1_RECT_F divider = D2D1::RectF(
          m_animSpeedRect.right - sBtnW, m_animSpeedRect.top + 2.0f * m_uiScale,
          m_animSpeedRect.right - sBtnW + 1.0f, m_animSpeedRect.bottom - 2.0f * m_uiScale);
      pRT->FillRectangle(divider, m_brushIconDisabled.Get());

      wchar_t buf[16]{};
      swprintf_s(buf, L"%.2gx", m_animSpeedMult);
      D2D1_RECT_F textRect = D2D1::RectF(
          m_animSpeedRect.left + 2.0f * m_uiScale, m_animSpeedRect.top,
          m_animSpeedRect.right - sBtnW, m_animSpeedRect.bottom);
      IDWriteTextFormat *sFmt = m_textFormatUI.Get();
      pRT->DrawText(buf, (UINT32)wcslen(buf), sFmt, textRect, m_brushIcon.Get());

      ComPtr<ID2D1Factory> factory;
      pRT->GetFactory(&factory);
      if (factory) {
        auto drawChevron = [&](const D2D1_RECT_F &rect, bool up) {
          const float cx = (rect.left + rect.right) * 0.5f;
          const float cy = (rect.top + rect.bottom) * 0.5f;
          const float size = 3.5f * m_uiScale;
          ComPtr<ID2D1PathGeometry> path;
          factory->CreatePathGeometry(&path);
          ComPtr<ID2D1GeometrySink> sink;
          path->Open(&sink);
          if (up) {
            sink->BeginFigure(D2D1::Point2F(cx - size, cy + size), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx, cy - size));
            sink->AddLine(D2D1::Point2F(cx + size, cy + size));
          } else {
            sink->BeginFigure(D2D1::Point2F(cx - size, cy - size), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx, cy + size));
            sink->AddLine(D2D1::Point2F(cx + size, cy - size));
          }
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          sink->Close();
          pRT->DrawGeometry(path.Get(), m_brushIcon.Get(), 1.5f * m_uiScale);
        };
        drawChevron(m_animSpeedUpRect, true);
        drawChevron(m_animSpeedDownRect, false);
      }
    }
    pRT->PopLayer();
  }

  const wchar_t *activeTip = nullptr;
  D2D1_RECT_F activeRect = {0, 0, 0, 0};

  for (const auto &btn : m_buttons) {
    if (btn.isHovered) {
      activeTip = GetTooltipText(btn);
      activeRect = btn.rect;
      break;
    }
  }

  if (!activeTip && (m_animMode || m_slideshowMode) && m_animSpeedHover) {
    activeTip = AppStrings::g.Toolbar_Tooltip_AnimSpeed;
    activeRect = m_animSpeedRect;
  }

  if (activeTip && activeTip[0] != 0) {
    static ComPtr<IDWriteTextFormat> tooltipFormat;
    static float tooltipScale = 0.0f;
    if (tooltipFormat && fabsf(tooltipScale - m_uiScale) >= 0.001f) {
      tooltipFormat.Reset();
    }
    if (!tooltipFormat && m_dwriteFactory) {
      m_dwriteFactory->CreateTextFormat(
          L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
          12.0f * m_uiScale, AppStrings::g.CurrentLocale, &tooltipFormat);
      if (tooltipFormat) {
        tooltipFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tooltipFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        tooltipScale = m_uiScale;
      }
    }

    if (tooltipFormat) {
      size_t tipLen = wcslen(activeTip);
      ComPtr<IDWriteTextLayout> textLayout;
      float tipWidth = tipLen * 10.0f * m_uiScale + 16.0f * m_uiScale;
      if (m_dwriteFactory) {
        m_dwriteFactory->CreateTextLayout(activeTip, (UINT32)tipLen,
                                          tooltipFormat.Get(), 500.0f * m_uiScale,
                                          40.0f * m_uiScale, &textLayout);
        if (textLayout) {
          DWRITE_TEXT_METRICS metrics;
          textLayout->GetMetrics(&metrics);
          tipWidth = metrics.width + 16.0f * m_uiScale;
        }
      }
      float tipHeight = 22.0f * m_uiScale;
      float tipX = (activeRect.left + activeRect.right) / 2 - tipWidth / 2;
      float tipY = m_bgRect.rect.top - tipHeight - 8.0f * m_uiScale;
      if (tipX < 5.0f * m_uiScale)
        tipX = 5.0f * m_uiScale;
      D2D1_RECT_F tipRect =
          D2D1::RectF(tipX, tipY, tipX + tipWidth, tipY + tipHeight);
      ComPtr<ID2D1SolidColorBrush> tipBg;
      D2D1_COLOR_F tipBgBase =
          isLight ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f)
                  : D2D1::ColorF(0.15f, 0.15f, 0.15f, 0.95f);
      pRT->CreateSolidColorBrush(tipBgBase, &tipBg);
      pRT->FillRoundedRectangle(
          D2D1::RoundedRect(tipRect, 4.0f * m_uiScale, 4.0f * m_uiScale),
          tipBg.Get());
      pRT->DrawText(activeTip, (UINT32)tipLen, tooltipFormat.Get(), tipRect,
                    m_brushIcon.Get());
    }
  }
}

bool Toolbar::OnMouseMove(float x, float y) {
  if (m_windowTooNarrow) return false;
  bool changed = false;
  bool stepHover = false, stepUpHover = false, stepDownHover = false;
  for (auto &btn : m_buttons) {
    bool wasHovered = btn.isHovered;
    btn.isHovered = (btn.rect.right > 0 && x >= btn.rect.left && x < btn.rect.right && y >= btn.rect.top && y < btn.rect.bottom);
    if (btn.isHovered != wasHovered) changed = true;
  }
  if ((m_compareMode || m_overlayMode) && m_compareStepRect.right > m_compareStepRect.left) {
    if (x >= m_compareStepRect.left && x < m_compareStepRect.right && y >= m_compareStepRect.top && y < m_compareStepRect.bottom) {
      stepHover = true;
      if (x >= m_compareStepUpRect.left && x < m_compareStepUpRect.right && y >= m_compareStepUpRect.top && y < m_compareStepUpRect.bottom) stepUpHover = true;
      else if (x >= m_compareStepDownRect.left && x < m_compareStepDownRect.right && y >= m_compareStepDownRect.top && y < m_compareStepDownRect.bottom) stepDownHover = true;
    }
  }
  if (!(m_compareMode || m_overlayMode)) { stepHover = stepUpHover = stepDownHover = false; }
  if (stepHover != m_compareStepHover || stepUpHover != m_compareStepUpHover || stepDownHover != m_compareStepDownHover) {
    changed = true;
    m_compareStepHover = stepHover; m_compareStepUpHover = stepUpHover; m_compareStepDownHover = stepDownHover;
  }
  // [v10.5] Animation speed capsule hover
  bool sHover = false, sUpHover = false, sDownHover = false;
  if ((m_animMode || m_slideshowMode) && m_animSpeedRect.right > m_animSpeedRect.left) {
    if (x >= m_animSpeedRect.left && x < m_animSpeedRect.right && y >= m_animSpeedRect.top && y < m_animSpeedRect.bottom) {
      sHover = true;
      if (x >= m_animSpeedUpRect.left && x < m_animSpeedUpRect.right && y >= m_animSpeedUpRect.top && y < m_animSpeedUpRect.bottom) sUpHover = true;
      else if (x >= m_animSpeedDownRect.left && x < m_animSpeedDownRect.right && y >= m_animSpeedDownRect.top && y < m_animSpeedDownRect.bottom) sDownHover = true;
    }
  }
  if (!(m_animMode || m_slideshowMode)) { sHover = sUpHover = sDownHover = false; }
  if (sHover != m_animSpeedHover || sUpHover != m_animSpeedUpHover || sDownHover != m_animSpeedDownHover) {
    changed = true;
    m_animSpeedHover = sHover; m_animSpeedUpHover = sUpHover; m_animSpeedDownHover = sDownHover;
  }
  
  bool progHover = false;
  float newSeekHover = m_animSeekHoverProgress;
  const bool hasPageScrubber = HasPageScrubber();
  if ((m_animMode || hasPageScrubber) && m_animProgressRect.right > m_animProgressRect.left) {
      if ((x >= m_animProgressRect.left && x <= m_animProgressRect.right && y >= m_animProgressRect.top && y <= m_animProgressRect.bottom) || m_isDraggingProgress) {
          progHover = true; // Still show hover highlight while dragging
          newSeekHover = (x - m_animProgressRect.left) / (m_animProgressRect.right - m_animProgressRect.left);
          newSeekHover = (std::max)(0.0f, (std::min)(1.0f, newSeekHover));
      }
  }
  
  if (progHover != m_animProgressHover || (progHover && (!m_animPlaying || hasPageScrubber) && fabsf(newSeekHover - m_animSeekHoverProgress) > 0.0001f)) {
      changed = true;
  }
  
  m_animProgressHover = progHover;
  m_animSeekHoverProgress = newSeekHover;
  
  return changed;
}

bool Toolbar::OnClick(float x, float y, ToolbarButtonID &outId) {
  if (m_windowTooNarrow || !IsVisible()) return false;

  const bool hasPageScrubber = HasPageScrubber();

  // Progress bar click
  if (m_animMode && m_animProgressHover) {
    outId = ToolbarButtonID::AnimSeek;
    return true;
  }
  if (hasPageScrubber && m_animProgressHover) {
    outId = ToolbarButtonID::PageSeek;
    return true;
  }

  if (HitTest(x, y)) {
    if ((m_compareMode || m_overlayMode) && m_compareStepRect.right > m_compareStepRect.left) {
      if (x >= m_compareStepUpRect.left && x < m_compareStepUpRect.right && y >= m_compareStepUpRect.top && y < m_compareStepUpRect.bottom) {
        m_compareZoomStepPercent = (std::min)(5.0f, m_compareZoomStepPercent + 0.1f);
        outId = ToolbarButtonID::None; return true;
      }
      if (x >= m_compareStepDownRect.left && x < m_compareStepDownRect.right && y >= m_compareStepDownRect.top && y < m_compareStepDownRect.bottom) {
        m_compareZoomStepPercent = (std::max)(0.1f, m_compareZoomStepPercent - 0.1f);
        outId = ToolbarButtonID::None; return true;
      }
    }
    // [v10.5] Animation speed capsule clicks
    if ((m_animMode || m_slideshowMode) && m_animSpeedRect.right > m_animSpeedRect.left) {
      if (x >= m_animSpeedUpRect.left && x < m_animSpeedUpRect.right && y >= m_animSpeedUpRect.top && y < m_animSpeedUpRect.bottom) {
        m_animSpeedMult = (std::min)(4.0f, m_animSpeedMult + 0.25f);
        outId = ToolbarButtonID::AnimSpeedUp; return true;
      }
      if (x >= m_animSpeedDownRect.left && x < m_animSpeedDownRect.right && y >= m_animSpeedDownRect.top && y < m_animSpeedDownRect.bottom) {
        m_animSpeedMult = (std::max)(0.25f, m_animSpeedMult - 0.25f);
        outId = ToolbarButtonID::AnimSpeedDown; return true;
      }
    }
    // Progress bar click
    if (m_animMode && m_animProgressHover) {
      outId = ToolbarButtonID::AnimSeek;
      return true;
    }
    if (hasPageScrubber && m_animProgressHover) {
      outId = ToolbarButtonID::PageSeek;
      return true;
    }
    for (auto &btn : m_buttons) {
      if (btn.rect.right > 0 && x >= btn.rect.left && x < btn.rect.right && y >= btn.rect.top && y < btn.rect.bottom) {
        outId = btn.id; return true;
      }
    }
    return true;
  }
  return false;
}

bool Toolbar::HitTest(float x, float y) {
  if (!IsVisible() || m_windowTooNarrow) return false;
  extern GalleryOverlay g_gallery;
  extern SettingsOverlay g_settingsOverlay;
  extern HelpOverlay g_helpOverlay;
  extern std::wstring& g_imagePath;
  
  bool isFullGridGallery = g_gallery.IsVisible() && g_gallery.GetMode() == GalleryMode::FullGrid;
  bool isWelcomeScreen = g_imagePath.empty() && !g_gallery.IsVisible();
  
  if (g_settingsOverlay.IsVisible() || g_helpOverlay.IsVisible() || isFullGridGallery || isWelcomeScreen) return false;
  
  // 1. Standard background capsule
  if (x >= m_bgRect.rect.left && x <= m_bgRect.rect.right && y >= m_bgRect.rect.top && y <= m_bgRect.rect.bottom) return true;
  
  // 2. Animation / Page progress bar (this area is floating outside the capsule)
  const bool hasPageScrubber = HasPageScrubber();
  if (m_animMode || hasPageScrubber) {
      if (x >= m_animProgressRect.left && x <= m_animProgressRect.right && 
          y >= m_animProgressRect.top && y <= m_animProgressRect.bottom) {
          return true;
      }
  }
  
  return false;
}

bool Toolbar::IsPointInTriggerZone(float x, float y, float winW, float winH, bool expanded) const {
  if (m_windowTooNarrow || winW <= 0.0f || winH <= 0.0f) return false;
  if (m_bgRect.rect.right <= m_bgRect.rect.left) return false;

  const float s = m_uiScale;
  const float padX = (expanded ? 56.0f : 36.0f) * s;
  const float left = (std::max)(0.0f, m_bgRect.rect.left - padX);
  const float right = (std::min)(winW, m_bgRect.rect.right + padX);

  float top = expanded ? (m_bgRect.rect.top - 36.0f * s) : (m_bgRect.rect.top - 8.0f * s);
  const bool hasPageScrubber = HasPageScrubber();
  if (expanded && (m_animMode || hasPageScrubber) && m_animProgressRect.bottom > m_animProgressRect.top) {
    top = (std::min)(top, m_animProgressRect.top - 24.0f * s);
  }
  if (!expanded) {
    top = (std::max)(top, winH * 0.45f);
  }
  top = (std::max)(0.0f, top);

  const float effectiveBottom = (std::max)(m_bgRect.rect.bottom, winH - (std::max)(0.0f, m_safeBottomInset));
  const float bottom = (std::min)(winH, effectiveBottom);

  return x >= left && x <= right && y >= top && y <= bottom;
}

void Toolbar::SetVisible(bool visible, bool immediate) {
  if (m_cropMode) {
    m_targetVisible = true;
    m_opacity = 1.0f;
    m_lastAnimQpc = 0;
    return;
  }
  m_targetVisible = visible;
  if (!g_config.GlassUIAnimations || immediate) {
    m_opacity = visible ? 1.0f : 0.0f;
    m_lastAnimQpc = 0;
    return;
  }
  if (visible) {
    if (m_opacity <= 0.0f) {
      // Seed initial opacity so the first rendered frame is immediately perceptible.
      m_opacity = 0.25f;
    }
    if (m_lastAnimQpc == 0) {
      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      m_lastAnimQpc = now.QuadPart;
    }
  } else {
    if (m_opacity > 0.0f && m_lastAnimQpc == 0) {
      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      m_lastAnimQpc = now.QuadPart;
    }
  }
}

bool Toolbar::UpdateAnimation() {
  const float target = m_targetVisible ? 1.0f : 0.0f;
  const float prevOpacity = m_opacity;
  if (!g_config.GlassUIAnimations) {
    m_opacity = target;
    m_lastAnimQpc = 0;
    return fabsf(m_opacity - prevOpacity) > 0.0001f;
  }
  if (fabsf(m_opacity - target) <= 0.001f) {
    m_opacity = target;
    m_lastAnimQpc = 0;
    return fabsf(m_opacity - prevOpacity) > 0.0001f;
  }

  static int64_t s_qpcFreq = 0;
  if (s_qpcFreq == 0) {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    s_qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 10000000LL;
  }
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  float dt = 0.016f;
  if (m_lastAnimQpc > 0 && now.QuadPart > m_lastAnimQpc) {
    dt = static_cast<float>(now.QuadPart - m_lastAnimQpc) / static_cast<float>(s_qpcFreq);
    dt = (std::max)(0.001f, (std::min)(dt, 0.05f));
  }
  m_lastAnimQpc = now.QuadPart;

  constexpr float kFadeInDurationSec = 0.085f;
  constexpr float kFadeOutDurationSec = 0.110f;
  const float step = dt / (m_targetVisible ? kFadeInDurationSec : kFadeOutDurationSec);

  if (m_targetVisible) {
    m_opacity = (std::min)(1.0f, m_opacity + step);
  } else {
    m_opacity = (std::max)(0.0f, m_opacity - step);
  }

  if (fabsf(m_opacity - target) <= 0.001f) {
    m_opacity = target;
    m_lastAnimQpc = 0;
  }
  return fabsf(m_opacity - prevOpacity) > 0.0001f;
}

void Toolbar::SetLockState(bool locked) {
  for (auto &btn : m_buttons) { if (btn.id == ToolbarButtonID::LockSize) { btn.isToggled = locked; btn.iconGlyph = locked ? Icons::Lock : Icons::Unlock; } }
}

void Toolbar::SetExifState(bool open) {
  for (auto &btn : m_buttons) { if (btn.id == ToolbarButtonID::Exif) { btn.isToggled = open; } }
}

void Toolbar::SetOcrMode(bool enabled) {
  if (enabled == m_ocrMode) return;
  m_ocrMode = enabled;
  if (enabled) {
    m_preOcrPinned = m_isPinned;
    m_isPinned = true;
    m_targetVisible = true;
    m_opacity = 1.0f;
  } else {
    m_isPinned = m_preOcrPinned;
  }
}

void Toolbar::SetRawState(bool isRaw, bool isFullDecode, bool isPaired) {
  for (auto &btn : m_buttons) { if (btn.id == ToolbarButtonID::RawToggle) { btn.isEnabled = isRaw; btn.isPaired = isRaw && isPaired; if (isRaw) { btn.isToggled = isFullDecode; } } }
}

void Toolbar::SetExtensionWarning(bool hasMismatch) {
  for (auto &btn : m_buttons) { if (btn.id == ToolbarButtonID::FixExtension) { btn.isWarning = hasMismatch; } }
}

void Toolbar::SetGamutWarningAvailable(bool available) {
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::GamutWarning) {
      btn.isEnabled = available;
      if (!available) btn.isToggled = false;
    }
  }
}

void Toolbar::SetGamutWarningActive(bool active) {
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::GamutWarning && btn.isEnabled) {
      btn.isToggled = active;
    }
  }
}

void Toolbar::SetCompareMode(bool enabled) {
  m_compareMode = enabled;
  if (!enabled) {
    m_compareHasAnim = false;
  }
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::CompareToggle) btn.isToggled = enabled;
  }
}

void Toolbar::SetCompareAnimState(bool hasAnim, bool playing) {
  m_compareHasAnim = hasAnim;
  if (m_compareMode && !m_slideshowMode) {
    m_animPlaying = playing;
    for (auto &btn : m_buttons) {
      if (btn.id == ToolbarButtonID::AnimPlayPause) {
        btn.iconGlyph = playing ? Icons::Pause : Icons::Play;
        btn.isToggled = playing;
      }
    }
  }
}

void Toolbar::SetCompareSyncStates(bool syncZoom, bool syncPan) {
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::CompareSyncZoom) btn.isToggled = syncZoom;
    if (btn.id == ToolbarButtonID::CompareSyncPan) btn.isToggled = syncPan;
  }
}

void Toolbar::SetCompareInfoState(bool active) {
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::CompareInfo) {
      btn.isToggled = active;
    }
  }
}

void Toolbar::SetCompareRawState(bool anyRaw, bool selectedIsRaw, bool isFullDecode) {
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::CompareRawToggle) {
      // isWarning reused as 'visible in compare' flag
      btn.isWarning = anyRaw;
      btn.isEnabled = selectedIsRaw;
      if (selectedIsRaw) { btn.isToggled = isFullDecode; }
    }
  }
}

void Toolbar::SetOverlayMode(bool enabled) {
  m_overlayMode = enabled;
}

void Toolbar::SetSlideshowMode(bool enabled, bool playing) {
  m_slideshowMode = enabled;
  m_animPlaying = playing;
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::AnimPlayPause) {
      btn.iconGlyph = playing ? Icons::Pause : Icons::Play;
      btn.isToggled = playing;
    }
    if (btn.id == ToolbarButtonID::SlideshowImmersiveToggle) {
      btn.isToggled = (g_config.SlideshowImmersiveMode == 1);
    }
    if (btn.id == ToolbarButtonID::AnimPrevFrame || btn.id == ToolbarButtonID::AnimNextFrame) {
      btn.isEnabled = true;
    }
  }
}

void Toolbar::SetAnimationMode(bool enabled, bool playing, bool dirtyRect, bool supportsDirtyRect) {
  m_animMode = enabled;
  m_animDirtyRect = dirtyRect;
  if (!m_slideshowMode && !m_compareMode) {
    m_animPlaying = playing;
  }
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::AnimPlayPause && !m_slideshowMode && !m_compareMode) {
      btn.iconGlyph = playing ? Icons::Pause : Icons::Play;
      btn.isToggled = playing;
    }
    if (btn.id == ToolbarButtonID::AnimPrevFrame || btn.id == ToolbarButtonID::AnimNextFrame) {
      btn.isEnabled = true;
    }
    if (btn.id == ToolbarButtonID::AnimDirtyRect) {
      btn.isToggled = dirtyRect;
      btn.isEnabled = supportsDirtyRect;
    }
  }
}

void Toolbar::SetCropMode(bool enabled) {
  m_cropMode = enabled;
  if (enabled) {
    m_targetVisible = true;
    m_opacity = 1.0f;
  }
}

void Toolbar::SetIndexerRelatedCount(uint32_t count) {
  m_indexerRelatedCount = count;
  for (auto &btn : m_buttons) {
    if (btn.id == ToolbarButtonID::IndexerRelated) {
      btn.badgeCount = count;
      btn.isToggled = (count > 0);
    }
  }
}

