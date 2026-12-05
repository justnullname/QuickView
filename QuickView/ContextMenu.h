#pragma once
// ============================================================
// ContextMenu.h - Right-click Context Menu Definitions
// ============================================================

#include <windows.h>
#include <string>
#include "ContextMenuConfig.h"
#include "GeekIconLibrary.h"

// ============================================================
// Command IDs (WM_COMMAND wParam)
// ============================================================
enum ContextMenuCommand : UINT {
    // [Open & Edit] Group
    IDM_OPEN = 1001,
    IDM_OPENWITH_DEFAULT,
    IDM_EDIT,  // Open with default editor
    IDM_SHOW_IN_EXPLORER,
    IDM_OPEN_FOLDER,
    IDM_COPY_PIXELS,
    IDM_COPY_IMAGE = IDM_COPY_PIXELS,
    IDM_COPY_FILE,
    IDM_COPY_PATH,
    IDM_SAVE_AS,
    IDM_PRINT,

    // [View Control] Group
    IDM_FULLSCREEN,
    IDM_SLIDESHOW,
    IDM_ZOOM_100,
    IDM_ZOOM_FIT, // Lite
    IDM_ZOOM_FIT_WINDOW,
    IDM_ZOOM_FILL,
    IDM_ZOOM_IN,
    IDM_ZOOM_OUT,
    IDM_LOCK_WINDOW_SIZE,
    IDM_SHOW_INFO_PANEL, // Full
    IDM_LITE_INFO,       // Lite Info Panel (direct show)
    IDM_FULL_INFO,       // Full Info Panel (direct show)
    IDM_ALWAYS_ON_TOP,
    IDM_RENDER_RAW, // Sync with toolbar
    IDM_PIXEL_ART_MODE,
    IDM_COLOR_SPACE,
    IDM_HUD_GALLERY,
    IDM_WALLPAPER_FILL,
    IDM_WALLPAPER_FIT,

    IDM_WALLPAPER_TILE,
    IDM_TOGGLE_SPAN, // [New] Video Wall Mode
    IDM_COMPARE_MODE, // Toggle Compare Mode
    IDM_OVERLAY_MODE, // Toggle Overlay (Tracing) Mode

    // [Gallery] Group
    IDM_GALLERY_OPEN_COMPARE,
    IDM_GALLERY_OPEN_NEW_WINDOW,
    IDM_GALLERY_SHOW_IN_EXPLORER,
    IDM_GALLERY_COPY_PATH,
    IDM_GALLERY_SELECT_ALL,
    IDM_GALLERY_CLEAR_SELECTION,
    IDM_GALLERY_SELECT_DUP_COPIES,
    IDM_GALLERY_EXPAND_ALL_GROUPS,
    IDM_GALLERY_COLLAPSE_ALL_GROUPS,
    IDM_GALLERY_DELETE,


    // [Transform & AI] Group
    IDM_ENTER_CROP_MODE,
    IDM_SUPER_RESOLUTION,
    IDM_AI_ACTION,
    IDM_OCR_TEXT,
    IDM_INDEXER_RELATED,
    IDM_INDEXER_ALL_GROUPS,
    IDM_ROTATE_CW,
    IDM_ROTATE_CCW,
    IDM_FLIP_H,
    IDM_FLIP_V,

    // [File Operations] Group
    IDM_RENAME,
    IDM_FIX_EXTENSION,
    IDM_DELETE,
    IDM_UNDO = 1099,

    // [App Settings] Group
    IDM_SETTINGS,
    IDM_EXIT,

    // [Sorting & Navigation] Options
    IDM_SORT_AUTO,
    IDM_SORT_NAME,
    IDM_SORT_MODIFIED,
    IDM_SORT_DATE_TAKEN,
    IDM_SORT_SIZE,
    IDM_SORT_TYPE,
    IDM_SORT_ASCENDING,
    IDM_SORT_DESCENDING,

    IDM_NAV_LOOP,
    IDM_NAV_STOP,
    IDM_NAV_THROUGH,
    IDM_NAV_CROSS_SIBLING,

    // [CMS] Color Space Options
    IDM_CMS_UNMANAGED,
    IDM_CMS_AUTO,
    IDM_CMS_SRGB,
    IDM_CMS_P3,
    IDM_CMS_ADOBERGB,
    IDM_CMS_GRAY,
    IDM_CMS_PROPHOTO,

    // [Soft Proofing] Options (Base ID, can dynamically grow)
    IDM_SOFT_PROOF_TOGGLE = 60000,
    IDM_SOFT_PROOF_BASE = 60100, // Range 60100 - 60199 for system profiles
    IDM_SOFT_PROOF_CUSTOM = 60200,
};

/// <summary>
/// Show context menu at specified screen position
/// </summary>
/// <param name="hwnd">Parent window handle</param>
/// <param name="pt">Screen coordinates for menu position</param>
/// <param name="hasImage">Whether an image is currently loaded</param>
/// <param name="needsExtensionFix">Whether extension fix is available</param>
/// <param name="isWindowLocked">Whether window size is locked</param>
/// <param name="showInfoPanel">Whether info panel is shown</param>
/// <param name="alwaysOnTop">Whether window is always on top</param>
/// <param name="renderRaw">Whether Render RAW mode is active</param>
/// <param name="isRawFile">Whether current file is RAW format</param>
/// <param name="isCompareMode">Whether compare mode is active</param>
/// <param name="isAnimated">Whether current image is animated</param>
void ShowContextMenu(HWND hwnd, POINT pt, bool hasImage, bool needsExtensionFix, bool isWindowLocked, bool showInfoPanel, bool infoPanelExpanded, bool alwaysOnTop, bool renderRaw, bool isRawFile, bool isFullscreen, bool isCrossMonitor, bool isCompareMode, bool isAnimated, bool isPixelArtMode, int cmsMode, bool enableSoftProofing, const std::wstring& softProofProfilePath, bool isBookMode = false);

struct ContextMenuItemDisplay {
    GeekIcons::IconGlyph icon = nullptr;
    const wchar_t* label = nullptr;
    bool isSubmenu = false;
    bool isDanger = false;
};

ContextMenuItemDisplay GetContextMenuItemDisplay(QuickView::ContextMenuItemId id) noexcept;

void ShowGalleryContextMenu(HWND hwnd, POINT pt, size_t multiSelectCount = 0, bool hasGroups = false);
