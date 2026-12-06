#pragma once
#include "FileNavigator.h"
#include "GeekGlass.h"
#include "GeekIconRenderer.h"
#include "ThumbnailManager.h"
#include "pch.h"
#include <atomic>
#include <mutex>


enum class GalleryMode { Hidden, Filmstrip, FullGrid };

struct GalleryCustomItem {
  std::wstring filePath;
  std::wstring badgeText;
  size_t imageId = 0;
  uint32_t groupId = 0;
  std::wstring subtitleText;
};

class GalleryOverlay {
public:
  GalleryOverlay();
  ~GalleryOverlay();

  void Initialize(ThumbnailManager *pThumbMgr, FileNavigator *pNav);

  // Render the gallery overlay
  void
  Render(ID2D1DeviceContext *pDC, const D2D1_SIZE_F &size,
         ID2D1CommandList *pBgCmdList = nullptr,
         const D2D1_MATRIX_3X2_F &bgTransform = D2D1::Matrix3x2F::Identity());

  // Device Resource Lifecycle Management
  void CreateDeviceResources(ID2D1RenderTarget* pDC);
  void DiscardDeviceResources();

  // Interaction
  bool OnKeyDown(UINT key); // Returns true if handled
  bool OnMouseWheel(int delta);
  bool OnLButtonDown(int x, int y);
  bool OnMouseMove(int x, int y);
  bool OnLButtonUp(int x, int y, int &outSelectedIndex);
  bool OnLButtonDblClk(int x, int y, int &outSelectedIndex);

  // State Control
  void Open(int currentIndex, GalleryMode targetMode = GalleryMode::Filmstrip, bool freezeDismissal = false);
  void OpenCustomItems(std::vector<GalleryCustomItem> items, std::wstring headerTitle, GalleryMode targetMode = GalleryMode::FullGrid);
  void Close(bool keepSelection = false); // Default: reset selection
  bool IsCustomItemsMode() const { return m_customMode; }
  const GalleryCustomItem* GetCustomItem(int index) const {
    if (!m_customMode || index < 0 || index >= (int)m_customItems.size()) return nullptr;
    return &m_customItems[index];
  }
  const std::wstring& GetItemPath(int index) const { return GetItemFilePath(index); }
  size_t GetMultiSelectedCount() const;
  bool IsItemMultiSelected(int index) const;
  std::vector<int> GetMultiSelectedIndices() const;
  void SelectAllItems();
  void ClearMultiSelection();
  void SelectDuplicateCopies();
  bool HasGroupedCustomItems() const;
  void CollapseAllGroups();
  void ExpandAllGroups();
  void RemoveCustomIndices(const std::vector<int>& indices);

  // FullGrid expand slider: 2-column min-thumb client width, and [min, max] window range.
  static float TwoColumnMinClientWidth(float uiScale);
  static void GetMinSizeSliderRange(HWND hwnd, float uiScale, float& outMin, float& outMax);
  static float ClampMinSize(float value, HWND hwnd, float uiScale);

  bool IsVisible() const {
    return m_mode != GalleryMode::Hidden || m_transitionProgress > 0.001f;
  }
  GalleryMode GetMode() const { return m_mode; }
  void SetMode(GalleryMode mode);

  void SetMouseInGallery(bool inGallery);
  bool IsHoveringHotspot() const { return m_hoveringHotspot; }
  void SetHoveringHotspot(bool hovering) {
    if (m_suppressHoverUntilMouseLeave && hovering) return;
    m_hoveringHotspot = hovering;
    if (!hovering)
      m_hoverDelayTimer = 0.0f;
  }

  void SuppressHoverUntilMouseLeave() {
    m_suppressHoverUntilMouseLeave = true;
    m_hoveringHotspot = false;
    m_hoverDelayTimer = 0.0f;
  }
  bool IsHoverSuppressed() const { return m_suppressHoverUntilMouseLeave; }
  void ClearHoverSuppression() { m_suppressHoverUntilMouseLeave = false; }

  void AdjustSelectionAfterRemoval(int removedIndex) {
    if (m_selectedIndex == removedIndex) {
      if (m_pNav && m_selectedIndex >= (int)m_pNav->Count()) {
        m_selectedIndex = (int)m_pNav->Count() - 1;
      }
    } else if (m_selectedIndex > removedIndex) {
      m_selectedIndex--;
    }
    if (m_hoverIndex == removedIndex) {
      m_hoverIndex = -1;
    } else if (m_hoverIndex > removedIndex) {
      m_hoverIndex--;
    }
    if (m_multiAnchor == removedIndex) {
      m_multiAnchor = -1;
    } else if (m_multiAnchor > removedIndex) {
      m_multiAnchor--;
    }
  }

  float GetOpacity() const { return m_transitionProgress; }
  float GetHoverProgress() const {
    return m_hoverDelayTimer > 0.0f
               ? (std::min)(1.0f, m_hoverDelayTimer / 0.18f)
               : 0.0f;
  }
  float GetRippleProgress() const { return m_hotspotRippleProgress; }

  // Force-finish any in-progress fade transition (skip remaining animation frames)
  void ForceFinishTransition() {
    m_transitionProgress = m_targetProgress;
    m_gridProgress = m_targetGridProgress;
  }

  // Pin (persistent filmstrip) mode
  void TogglePin() { m_isPinned = !m_isPinned; }
  void SetPinned(bool pinned) { m_isPinned = pinned; }
  bool IsPinned() const { return m_isPinned; }
  bool IsMouseLButtonDown() const { return m_isLButtonDown; }

  // Hover queries for cursor feedback
  bool IsPinHovered() const { return m_pinHover; }
  bool IsBottomHintHovered() const { return m_bottomHintHover; }
  bool IsArrowLeftHovered() const { return m_arrowLeftHover; }
  bool IsArrowRightHovered() const { return m_arrowRightHover; }

  // Returns selected index when closed via Enter/Click
  int GetSelectedIndex() const { return m_selectedIndex; }

  // Calculate thumbnail index from client coordinates
  int HitTestClient(int x, int y);

  // Animation tick (fade in/out, inertia, hover logic)
  void Update(float deltaTime, HWND hwnd);

  struct ViewportInsets {
    float top = 0.0f;
    float bottom = 0.0f;
  };

  // Get current visual height of the gallery
  float GetVisualHeight(float winH) const;

  // Vertical viewport insets reserved when the filmstrip is pinned (supports future top/bottom dock).
  ViewportInsets GetPinnedViewportInsets(float winH) const {
    if (!m_isPinned || !IsVisible()) return {};
    return { GetVisualHeight(winH), 0.0f };
  }

  // Check if mouse is within the gallery active area
  bool HitTestArea(int x, int y, float winW, float winH) const;

private:
  ThumbnailManager *m_pThumbMgr = nullptr;
  FileNavigator *m_pNav = nullptr;

  GalleryMode m_mode = GalleryMode::Hidden;
  D2D1_SIZE_F m_lastSize = {0.0f, 0.0f};

  // Spring/Lerp animation variables
  float m_transitionProgress = 0.0f; // 0.0 (Hidden) -> 1.0 (Filmstrip)
  float m_targetProgress = 0.0f;
  float m_gridProgress = 0.0f; // 0.0 (Filmstrip) -> 1.0 (FullGrid)
  float m_targetGridProgress = 0.0f;

  // Scroll state
  float m_scrollTop = 0.0f;
  float m_maxScroll = 0.0f;

  float m_scrollLeft = 0.0f;
  float m_maxScrollLeft = 0.0f;
  float m_targetScrollLeft = -1.0f;

  // Physical Inertia
  float m_velocityX = 0.0f;
  float m_friction = 0.85f; // Friction damping factor

  // User scroll cooldown: suppresses auto-centering while user is browsing the
  // filmstrip
  DWORD m_lastUserScrollTime = 0;
  bool m_recenterPending = false;

  // Dragging
  enum class DragMode { None, Horizontal, Vertical };
  DragMode m_dragMode = DragMode::None;
  bool m_isLButtonDown = false;
  float m_dragStartX = 0.0f;
  float m_dragStartY = 0.0f;
  float m_dragStartScrollLeft = 0.0f;
  float m_dragStartScrollTop = 0.0f;
  float m_dragYOffset = 0.0f; // Pull down offset

  POINT m_lastMousePos = {};
  DWORD m_lastMouseMoveTime = 0;

  // Host Window reference for repaints
  HWND m_hwnd = nullptr;

  // Auto Dismissal Timer
  float m_dismissalTimer = 0.0f;
  bool m_mouseInGallery = false;

  // Trigger Hotspot Delay timer
  float m_hoverDelayTimer = 0.0f;
  bool m_hoveringHotspot = false;
  float m_expandHoverTimer = 0.0f;

  // Grid zoom state (LOD / Smooth transition)
  bool m_isZooming = false;
  float m_zoomDebounceTimer = 0.0f;

  // Layout
  int m_cols = 6;
  int m_targetCols = 6;
  float m_preferredCellWidth = 140.0f;
  int m_appliedThumbTier = 320;

  float m_cellHeight = 0.0f;

  int m_selectedIndex = -1;
  int m_lastSyncedNavIndex = -2;
  bool m_needsEnsureVisible = false;
  int m_hoverIndex = -1;

  // Constants
  static constexpr float GAP = 12.0f;
  static constexpr float PADDING = 24.0f;
  static constexpr float FILM_LEFT_MARGIN = 40.0f;
  static constexpr float FILM_CELL_SIZE = 140.0f;
  static constexpr float BOTTOM_BAR_HEIGHT = 32.0f;

  float GetFilmCellSize() const;

  // Navigation arrows at ends of Filmstrip
  bool m_arrowLeftHover = false;
  bool m_arrowRightHover = false;
  float m_arrowLeftAlpha = 0.0f;
  float m_arrowRightAlpha = 0.0f;

  // Pin (persistent) mode
  bool m_isPinned = false;
  bool m_freezeDismissalUntilEnter = false;
  bool m_pinHover = false;

  // Hotspot ripple animation
  float m_hotspotRippleProgress = 0.0f;

  // Bottom visual handle indicator
  bool m_bottomHintHover = false;
  float m_bottomHintAlpha = 0.0f;
  bool m_suppressHoverUntilMouseLeave = false;

  bool m_gridCloseHover = false;
  bool m_gridSliderHover = false;
  bool m_gridSliderDragging = false;
  bool m_gridAutoHover = false;
  bool m_gridViewBtnHover = false;
  bool m_detailViewBtnHover = false;

  std::vector<uint8_t> m_multiSelected;
  int m_multiAnchor = -1;

  // Session persistence across temporary image inspection
  std::vector<std::wstring> m_savedMultiSelectPaths;
  std::vector<std::wstring> m_savedCollapsedGroupKeys;
  float m_savedCustomScrollTop = 0.0f;
  std::wstring m_savedCustomTitle;

  // Group collapsing & visible index projection
  std::vector<uint32_t> m_collapsedGroups;
  std::vector<int> m_visibleIndices;
  struct VisibleGridPos {
    int col = 0;
    int row = 0;
  };
  mutable std::vector<VisibleGridPos> m_visibleGridPos;
  mutable int m_visibleTotalRows = 0;
  mutable int m_cachedLayoutCols = 0;
  mutable bool m_layoutDirty = true;
  void EnsureVisibleGridLayout(int gridCols) const;
  void RebuildVisibleIndices();
  size_t GetVisibleItemCount() const;
  int VisibleToRealIndex(int visIdx) const;
  int RealToVisibleIndex(int realIdx) const;
  bool IsGroupCollapsed(uint32_t groupId) const;
  uint32_t GetGroupTotalCount(uint32_t groupId) const;
  bool IsGroupHead(int realIdx) const;
  void ToggleGroupCollapse(uint32_t groupId);
  int GetDetailColumnCount(float availWidth, float scale) const;

  struct DetailCardLayout {
    D2D1_RECT_F cardRect{};
    D2D1_RECT_F collapseRect{};
    D2D1_RECT_F checkboxHitRect{};
    D2D1_RECT_F thumbRect{};
    float infoLeft = 0.0f;
    float infoRight = 0.0f;
    bool hasCollapse = false;
  };
  struct GridCardLayout {
    D2D1_RECT_F checkboxHitRect{};
    D2D1_RECT_F collapseVisualRect{};
    D2D1_RECT_F collapseHitRect{};
    D2D1_RECT_F previewBtnRect{};
    D2D1_RECT_F previewHitRect{};
    bool hasCollapse = false;
  };
  DetailCardLayout ComputeDetailCardLayout(const D2D1_RECT_F& cellRect, int realIdx, float scale) const;
  GridCardLayout ComputeGridCardLayout(const D2D1_RECT_F& cellRect, int realIdx, float scale) const;

  int m_lastSingleClickToggledIdx = -1;
  uint8_t m_lastSingleClickPrevState = 0;
  ULONGLONG m_lastSingleClickTickMs = 0;

  struct DetailMetaEntry {
    std::wstring path;
    uint64_t fileSize = 0;
    std::wstring modifiedText;
    std::wstring formatText;
    std::wstring dirText;
    uint32_t width = 0;
    uint32_t height = 0;
    double entropy = 0.0;
    bool basicReady = false;
    bool dimReady = false;
    bool entropyReady = false;
    bool entropyQueued = false;
    bool failed = false;
  };
  struct DetailMetaState {
    std::mutex mutex;
    std::vector<DetailMetaEntry> cache;
    std::atomic<bool> shuttingDown{ false };
  };
  mutable std::shared_ptr<DetailMetaState> m_detailMetaState = std::make_shared<DetailMetaState>();
  DetailMetaEntry GetOrQueueDetailMeta(int index, const std::wstring& path, ImageID imgId, bool wantEntropy) const;
  bool IsDetailViewActive() const;
  void ToggleMultiSelect(int index, bool shiftRange);

  // D2D Resources
  ComPtr<ID2D1SolidColorBrush> m_brushBg;
  ComPtr<ID2D1SolidColorBrush> m_brushSelection;
  ComPtr<ID2D1SolidColorBrush> m_brushText;
  ComPtr<ID2D1SolidColorBrush> m_brushOverlay;
  ComPtr<ID2D1LinearGradientBrush> m_brushPinnedGradient;
  ComPtr<ID2D1GradientStopCollection> m_pinnedGradientStops;
  bool m_pinnedGradientIsLight = false;
  float m_pinnedGradientHeight = 0.0f;

  // Text Rendering
  ComPtr<IDWriteFactory> m_dwriteFactory;
  ComPtr<IDWriteTextFormat> m_textFormat;      // For Grid cells (Title)
  ComPtr<IDWriteTextFormat> m_textFormatStats; // For stats
  ComPtr<IDWriteTextFormat> m_textFormatOSD;   // For global stats
  ComPtr<IDWriteTextFormat> m_textFormatBadge; // For the "+RAW" pairing badge

  // GeekGlass Support
  QuickView::UI::GeekGlass::GeekGlassEngine m_geekGlass;

  bool m_restoreInfoPanel = false;
  bool m_customMode = false;
  std::vector<GalleryCustomItem> m_customItems;
  std::wstring m_customTitle;

  size_t GetItemCount() const;
  ImageID GetItemImageID(int index) const;
  const std::wstring& GetItemFilePath(int index) const;

  void EnsureVisible(int index, const D2D1_SIZE_F &size, bool smooth = true);
  D2D1_RECT_F GetItemRect(int index, float winW) const;
  int HitTest(float x, float y);
  void CommitSelectionState();
};
