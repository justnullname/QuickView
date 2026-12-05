#include "pch.h"
#include "ContextMenu.h"
#include "GeekContextMenu.h"
#include "AppStrings.h"
#include "EditState.h"
#include "UndoManager.h"
#include "Plugin/PluginHost.h"

extern AppConfig g_config;
extern RuntimeConfig g_runtime;

using namespace QuickView::UI::Menu;
using MI = GeekMenuItem;
using AB = ActionButton;

namespace {

enum class CmdEnableKind : uint8_t {
    Always,
    HasImage,
    HasImageNotBook,
    HasImageSr,
    HasImageNotCompare,
    CondUndo,
    CondFixExt,
};

struct SingleCmdSpec {
    UINT cmdId = 0; // 0 for submenus
    HotkeyAction hk = HotkeyAction::None;
    CmdEnableKind enable = CmdEnableKind::Always;
};

// Indexed directly by static_cast<size_t>(ContextMenuItemId). Single source of truth
// shared by both top quick-action row and main vertical body rows.
constexpr SingleCmdSpec kSingleCmdSpecs[] = {
    {}, // 0: unused
    { IDM_OPEN,             HotkeyAction::OpenFile,        CmdEnableKind::Always },
    { IDM_RENAME,           HotkeyAction::RenameFile,      CmdEnableKind::HasImageNotBook },
    { IDM_EDIT,             HotkeyAction::EditFile,        CmdEnableKind::HasImage },
    { IDM_DELETE,           HotkeyAction::DeleteFile,      CmdEnableKind::HasImageNotBook },
    { IDM_OPENWITH_DEFAULT, HotkeyAction::None,            CmdEnableKind::HasImage },
    { IDM_COPY_PIXELS,      HotkeyAction::CopyPixels,      CmdEnableKind::HasImage },
    { IDM_COPY_FILE,        HotkeyAction::CopyFileItem,    CmdEnableKind::HasImage },
    { IDM_COPY_PATH,        HotkeyAction::CopyPath,        CmdEnableKind::HasImage },
    { IDM_ENTER_CROP_MODE,  HotkeyAction::EnterCropMode,   CmdEnableKind::HasImage },
    { IDM_SUPER_RESOLUTION, HotkeyAction::SuperResolution, CmdEnableKind::HasImageSr },
    { IDM_AI_ACTION,        HotkeyAction::AiAction,        CmdEnableKind::HasImage },
    { IDM_OCR_TEXT,         HotkeyAction::OcrText,         CmdEnableKind::HasImageNotCompare },
    {}, // 13: IndexerRelated (submenu)
    { IDM_SAVE_AS,          HotkeyAction::SaveAs,          CmdEnableKind::Always },
    { IDM_SHOW_IN_EXPLORER, HotkeyAction::ShowInExplorer,  CmdEnableKind::Always },
    { IDM_OPEN_FOLDER,      HotkeyAction::None,            CmdEnableKind::Always },
    { IDM_PRINT,            HotkeyAction::Print,           CmdEnableKind::Always },
    { IDM_UNDO,             HotkeyAction::Undo,            CmdEnableKind::CondUndo },
    {}, // 19: Transform (submenu)
    {}, // 20: View (submenu)
    {}, // 21: ColorSpace (submenu)
    {}, // 22: SoftProof (submenu)
    {}, // 23: Wallpaper (submenu)
    { IDM_FIX_EXTENSION,    HotkeyAction::None,            CmdEnableKind::CondFixExt },
    {}, // 25: SortBy (submenu)
    {}, // 26: NavOrder (submenu)
    { IDM_SETTINGS,         HotkeyAction::ToggleSettings,  CmdEnableKind::Always },
    { IDM_EXIT,             HotkeyAction::Exit,            CmdEnableKind::Always },
};

static_assert(std::size(kSingleCmdSpecs) == static_cast<size_t>(QuickView::ContextMenuItemId::Count));

} // namespace

// ============================================================
// Display Metadata (zero string duplication; reuses AppStrings & GeekIcons)
// ============================================================
ContextMenuItemDisplay GetContextMenuItemDisplay(QuickView::ContextMenuItemId id) noexcept {
    using ID = QuickView::ContextMenuItemId;
    switch (id) {
    case ID::Open:            return { GeekIcons::Open,            AppStrings::g.Context_Open,             false, false };
    case ID::Rename:          return { GeekIcons::Rename,          AppStrings::g.Context_Rename,           false, false };
    case ID::Edit:            return { GeekIcons::Edit,            AppStrings::g.Context_Edit,             false, false };
    case ID::Delete:          return { GeekIcons::Delete,          AppStrings::g.Context_Delete,           false, true  };
    case ID::OpenWith:        return { GeekIcons::OpenWith,        AppStrings::g.Context_OpenWith,         false, false };
    case ID::CopyPixels:      return { GeekIcons::Image,           AppStrings::g.Context_CopyPixels,       false, false };
    case ID::CopyFile:        return { GeekIcons::Copy,            AppStrings::g.Context_CopyFile,         false, false };
    case ID::CopyPath:        return { GeekIcons::Link,            AppStrings::g.Context_CopyPath,         false, false };
    case ID::Crop:            return { GeekIcons::Crop,            AppStrings::g.Context_Crop,             false, false };
    case ID::SuperResolution: return { GeekIcons::SuperResolution, AppStrings::g.Context_SuperResolution,  false, false };
    case ID::AiAction:        return { GeekIcons::AiAction,        AppStrings::g.Context_AiAction,         false, false };
    case ID::OcrText:         return { GeekIcons::Ocr,             AppStrings::g.Context_OcrText,          false, false };
    case ID::IndexerRelated:  return { GeekIcons::SimilarImages,   AppStrings::g.Context_IndexerRelated,   true,  false };
    case ID::SaveAs:          return { GeekIcons::Save,            AppStrings::g.Dialog_ButtonSaveAs,      false, false };
    case ID::ShowInExplorer:  return { GeekIcons::Explorer,        AppStrings::g.Context_ShowInExplorer,   false, false };
    case ID::OpenFolder:      return { GeekIcons::Folder,          AppStrings::g.Context_OpenFolder,       false, false };
    case ID::Print:           return { GeekIcons::Print,           AppStrings::g.Context_Print,            false, false };
    case ID::Undo:            return { &GeekIcons::BackVector,     AppStrings::g.Context_UndoDelete,       false, false };
    case ID::Transform:       return { GeekIcons::Transform,       AppStrings::g.Context_Transform,        true,  false };
    case ID::View:            return { GeekIcons::Eye,             AppStrings::g.Context_View,             true,  false };
    case ID::ColorSpace:      return { GeekIcons::Color,           AppStrings::g.Context_ColorSpace,       true,  false };
    case ID::SoftProof:       return { GeekIcons::SoftProof,       AppStrings::g.Context_SoftProofProfile, true,  false };
    case ID::Wallpaper:       return { GeekIcons::Wallpaper,       AppStrings::g.Context_SetAsWallpaper,   true,  false };
    case ID::FixExtension:    return { GeekIcons::FixExt,          AppStrings::g.Context_FixExtension,     false, false };
    case ID::SortBy:          return { GeekIcons::Sort,            AppStrings::g.Context_SortBy,           true,  false };
    case ID::NavOrder:        return { GeekIcons::Navigation,      AppStrings::g.Context_NavOrder,         true,  false };
    case ID::Settings:        return { GeekIcons::Settings,        AppStrings::g.Context_Settings,         false, false };
    case ID::Exit:            return { GeekIcons::Exit,            AppStrings::g.Context_Exit,             false, false };
    default:                  return {};
    }
}

// ============================================================
// ShowContextMenu - Build and show D2D rendered menu
// ============================================================
void ShowContextMenu(HWND hwnd, POINT pt, bool hasImage, bool needsExtensionFix,
                     bool isWindowLocked, bool showInfoPanel, bool infoPanelExpanded,
                     bool alwaysOnTop, bool renderRaw, bool isRawFile, bool isFullscreen,
                     bool isCrossMonitor, bool isCompareMode, [[maybe_unused]] bool isAnimated, bool isPixelArtMode,
                     int cmsMode, bool enableSoftProofing, const std::wstring& softProofProfilePath,
                     bool isBookMode) {

    LinearWideStringPool menuStrings;
    menuStrings.Reserve(512);
    auto cacheStr = [&](std::wstring_view s) -> const wchar_t* {
        return menuStrings.Store(s);
    };

    auto getHK = [&](HotkeyAction action) -> const wchar_t* {
        if (action == HotkeyAction::None) return nullptr;
        std::wstring s = FormatMenuShortcut(g_config.HotkeyRules, action);
        if (s.empty()) return nullptr;
        return menuStrings.Store(s);
    };

    const bool isSrAvailable = (QuickView::PluginHost::Instance().GetSrPluginInstallState() != QuickView::PluginInstallState::NotInstalled) &&
                               QuickView::PluginHost::Instance().IsSrPluginEnabled();
    extern UndoManager g_undoManager;

    auto resolveUndoLabel = [&]() -> const wchar_t* {
        const UndoType lastType = g_undoManager.GetLastActionType();
        if (lastType == UndoType::Rename) return AppStrings::g.Context_UndoRename;
        if (lastType == UndoType::Transform) return AppStrings::g.Context_UndoTransform;
        return AppStrings::g.Context_UndoDelete;
    };

    // Evaluates visibility & enabled state for any single-command entry.
    // Returns false if a conditional entry (Undo / FixExtension) should be omitted.
    auto evalCmdState = [&](CmdEnableKind kind, bool& outEnabled) -> bool {
        outEnabled = true;
        switch (kind) {
        case CmdEnableKind::Always:             return true;
        case CmdEnableKind::HasImage:           outEnabled = hasImage; return true;
        case CmdEnableKind::HasImageNotBook:    outEnabled = hasImage && !isBookMode; return true;
        case CmdEnableKind::HasImageSr:         outEnabled = hasImage && isSrAvailable; return true;
        case CmdEnableKind::HasImageNotCompare: outEnabled = hasImage && !isCompareMode; return true;
        case CmdEnableKind::CondUndo:           return g_undoManager.CanUndo();
        case CmdEnableKind::CondFixExt:         return hasImage && needsExtensionFix;
        default:                                return false;
        }
    };

    const auto& menuCfg = g_config.ContextMenuLayout;
    const uint8_t visItems = menuCfg.items.VisibleCount();
    const uint8_t topCount = (menuCfg.topCount <= visItems) ? menuCfg.topCount : visItems;

    // ========================================================
    // Top Action Row (0..4 promoted single-command items; collapses when empty)
    // ========================================================
    std::vector<AB> actions;
    actions.reserve(topCount);
    for (uint8_t i = 0; i < topCount; ++i) {
        const uint8_t rawId = menuCfg.items.order[i];
        if (rawId >= std::size(kSingleCmdSpecs)) continue;
        const auto& spec = kSingleCmdSpecs[rawId];
        if (spec.cmdId == 0) continue;

        bool enabled = true;
        if (!evalCmdState(spec.enable, enabled)) continue;

        const auto id = static_cast<QuickView::ContextMenuItemId>(rawId);
        const auto disp = GetContextMenuItemDisplay(id);
        const wchar_t* label = (id == QuickView::ContextMenuItemId::Undo) ? resolveUndoLabel() : disp.label;
        actions.push_back({ spec.cmdId, label, disp.icon, enabled, disp.isDanger });
    }

    // ========================================================
    // Body Menu Items (table-driven single commands + 8 submenus)
    // ========================================================
    const bool isDefaultOrder = menuCfg.IsDefault();
    std::vector<MI> items;
    items.reserve(static_cast<size_t>(visItems - topCount) + 4);

    auto getSepBucket = [&](QuickView::ContextMenuItemId id) -> uint8_t {
        using ID = QuickView::ContextMenuItemId;
        if (!isDefaultOrder) {
            return (id == ID::Settings || id == ID::Exit) ? 1 : 0;
        }
        switch (id) {
        case ID::Transform:
        case ID::View:
        case ID::ColorSpace:
        case ID::SoftProof:
        case ID::Wallpaper:
            return 1;
        case ID::FixExtension:
            return 2;
        case ID::SortBy:
        case ID::NavOrder:
            return 3;
        case ID::Settings:
        case ID::Exit:
            return 4;
        default:
            return 0;
        }
    };

    int lastBucket = -1;
    bool pendingBucketSep = false;
    for (uint8_t i = topCount; i < visItems; ++i) {
        using ID = QuickView::ContextMenuItemId;
        const uint8_t rawId = menuCfg.items.order[i];
        if (rawId >= std::size(kSingleCmdSpecs)) continue;
        const auto id = static_cast<ID>(rawId);
        const int bucket = static_cast<int>(getSepBucket(id));
        if (lastBucket >= 0 && bucket != lastBucket && (isDefaultOrder || (lastBucket == 0 && bucket == 1))) {
            pendingBucketSep = true;
        }

        MI entry{};
        bool hasEntry = false;
        const auto& spec = kSingleCmdSpecs[rawId];
        if (spec.cmdId != 0) {
            bool enabled = true;
            if (evalCmdState(spec.enable, enabled)) {
                const auto disp = GetContextMenuItemDisplay(id);
                const wchar_t* label = (id == ID::Undo) ? resolveUndoLabel() : disp.label;
                const GeekIcons::IconGlyph icon = (id == ID::Undo) ? nullptr : disp.icon;
                entry = MI::Normal(spec.cmdId, label, icon, getHK(spec.hk), disp.isDanger).Enabled(enabled);
                hasEntry = true;
            }
        } else {
            switch (id) {
            case ID::IndexerRelated:
                if (!QuickView::PluginHost::Instance().GetActiveIndexerPluginId().empty()) {
                    entry = MI::Sub(AppStrings::g.Context_IndexerRelated, GeekIcons::SimilarImages, {
                        MI::Normal(IDM_INDEXER_RELATED, AppStrings::g.Context_IndexerRelated, GeekIcons::SimilarImages, getHK(HotkeyAction::IndexerRelated)).Enabled(hasImage && !isCompareMode),
                        MI::Normal(IDM_INDEXER_ALL_GROUPS, AppStrings::g.Settings_Button_IndexerBrowseDupGroups, GeekIcons::Gallery).Enabled(!isCompareMode),
                    });
                    hasEntry = true;
                }
                break;
            case ID::Transform:
                entry = MI::Sub(AppStrings::g.Context_Transform, GeekIcons::Transform, {
                    MI::Normal(IDM_ROTATE_CW, AppStrings::g.Context_RotateCW, nullptr, getHK(HotkeyAction::RotateCW)),
                    MI::Normal(IDM_ROTATE_CCW, AppStrings::g.Context_RotateCCW, nullptr, getHK(HotkeyAction::RotateCCW)),
                    MI::Normal(IDM_FLIP_H, AppStrings::g.Context_FlipH, nullptr, getHK(HotkeyAction::FlipH)),
                    MI::Normal(IDM_FLIP_V, AppStrings::g.Context_FlipV, nullptr, getHK(HotkeyAction::FlipV)),
                }).Enabled(hasImage);
                hasEntry = true;
                break;
            case ID::View: {
                std::vector<MI> viewItems;
                viewItems.reserve(22);
                viewItems.push_back(MI::Check(IDM_COMPARE_MODE, AppStrings::g.Context_CompareMode, isCompareMode, GeekIcons::Compare, getHK(HotkeyAction::ToggleCompare)).Enabled(isCompareMode || hasImage));
                bool isOverlay = (g_runtime.OverlayModeState != OverlayState::Normal);
                viewItems.push_back(MI::Check(IDM_OVERLAY_MODE, AppStrings::g.Context_OverlayMode, isOverlay, GeekIcons::Eye, getHK(HotkeyAction::ToggleOverlay)));
                viewItems.push_back(MI::Sep());
                viewItems.push_back(MI::Normal(IDM_ZOOM_100, AppStrings::g.Context_ActualSize, nullptr, getHK(HotkeyAction::Zoom100)));
                viewItems.push_back(MI::Normal(IDM_ZOOM_FIT, AppStrings::g.Context_FitToScreen, nullptr, getHK(HotkeyAction::ZoomFit)));
                viewItems.push_back(MI::Normal(IDM_ZOOM_FIT_WINDOW, AppStrings::g.Context_FitWindow, nullptr, getHK(HotkeyAction::ZoomFitWindow)));
                viewItems.push_back(MI::Normal(IDM_ZOOM_FILL, AppStrings::g.Context_FillWindow, nullptr, getHK(HotkeyAction::ZoomFill)));
                viewItems.push_back(MI::Normal(IDM_ZOOM_IN, AppStrings::g.Context_ZoomIn, nullptr, getHK(HotkeyAction::ZoomIn)));
                viewItems.push_back(MI::Normal(IDM_ZOOM_OUT, AppStrings::g.Context_ZoomOut, nullptr, getHK(HotkeyAction::ZoomOut)));
                viewItems.push_back(MI::Sep());
                viewItems.push_back(MI::Check(IDM_LOCK_WINDOW_SIZE, AppStrings::g.Context_LockWindow, isWindowLocked));
                viewItems.push_back(MI::Check(IDM_ALWAYS_ON_TOP, AppStrings::g.Context_AlwaysOnTop, alwaysOnTop, nullptr, getHK(HotkeyAction::AlwaysOnTop)));
                viewItems.push_back(MI::Sep());
                viewItems.push_back(MI::Normal(IDM_HUD_GALLERY, AppStrings::g.Context_HUDGallery, nullptr, getHK(HotkeyAction::ToggleGallery)));

                const bool liteFlags = (showInfoPanel && !infoPanelExpanded);
                const bool fullFlags = (showInfoPanel && infoPanelExpanded);
                viewItems.push_back(MI::Check(IDM_LITE_INFO, AppStrings::g.Context_LiteInfoPanel, liteFlags, nullptr, getHK(HotkeyAction::ToggleInfoPanel)));
                viewItems.push_back(MI::Check(IDM_FULL_INFO, AppStrings::g.Context_FullInfoPanel, fullFlags, nullptr, getHK(HotkeyAction::ToggleExifPanel)));
                viewItems.push_back(MI::Sep());
                viewItems.push_back(MI::Check(IDM_RENDER_RAW, AppStrings::g.Context_RenderRAW, renderRaw, nullptr, getHK(HotkeyAction::RenderRaw)).Enabled(isRawFile));
                viewItems.push_back(MI::Check(IDM_PIXEL_ART_MODE, AppStrings::g.Context_PixelArtMode, isPixelArtMode));
                viewItems.push_back(MI::Check(IDM_FULLSCREEN, AppStrings::g.Context_Fullscreen, isFullscreen, nullptr, getHK(HotkeyAction::ToggleFullscreen)));
                viewItems.push_back(MI::Check(IDM_SLIDESHOW, AppStrings::g.Context_SlideshowMode, g_slideshowState.IsActive, nullptr, getHK(HotkeyAction::ToggleSlideshow)));
                viewItems.push_back(MI::Check(IDM_TOGGLE_SPAN, AppStrings::g.Context_SpanDisplays, isCrossMonitor, nullptr, getHK(HotkeyAction::ToggleSpan)));

                entry = MI::Sub(AppStrings::g.Context_View, GeekIcons::Eye, std::move(viewItems));
                hasEntry = true;
                break;
            }
            case ID::ColorSpace: {
                int cms = cmsMode;
                std::vector<MI> cmsItems;
                cmsItems.reserve(7);
                cmsItems.push_back(MI::Check(IDM_CMS_UNMANAGED, AppStrings::g.Settings_Option_CmsUnmanaged, cms == 0));
                cmsItems.push_back(MI::Check(IDM_CMS_AUTO, AppStrings::g.Settings_Option_Auto, cms == 1));
                cmsItems.push_back(MI::Check(IDM_CMS_SRGB, AppStrings::g.Settings_Option_CmssRGB, cms == 2));
                cmsItems.push_back(MI::Check(IDM_CMS_P3, AppStrings::g.Settings_Option_CmsP3, cms == 3));
                cmsItems.push_back(MI::Check(IDM_CMS_ADOBERGB, AppStrings::g.Settings_Option_CmsAdobeRGB, cms == 4));
                cmsItems.push_back(MI::Check(IDM_CMS_GRAY, AppStrings::g.Settings_Option_CmsGray, cms == 5));
                cmsItems.push_back(MI::Check(IDM_CMS_PROPHOTO, AppStrings::g.Settings_Option_CmsProPhoto, cms == 6));

                std::wstring cmsLabel = AppStrings::g.Context_ColorSpace;
                cmsLabel += L": ";
                switch (cms) {
                    case 0: cmsLabel += AppStrings::g.Settings_Option_CmsUnmanaged; break;
                    case 1: cmsLabel += AppStrings::g.Settings_Option_Auto; break;
                    case 2: cmsLabel += AppStrings::g.Settings_Option_CmssRGB; break;
                    case 3: cmsLabel += AppStrings::g.Settings_Option_CmsP3; break;
                    case 4: cmsLabel += AppStrings::g.Settings_Option_CmsAdobeRGB; break;
                    case 5: cmsLabel += AppStrings::g.Settings_Option_CmsGray; break;
                    case 6: cmsLabel += AppStrings::g.Settings_Option_CmsProPhoto; break;
                }
                entry = MI::Sub(cacheStr(cmsLabel), GeekIcons::Color, std::move(cmsItems));
                hasEntry = true;
                break;
            }
            case ID::SoftProof: {
                std::wstring proofLabel = AppStrings::g.Context_SoftProofProfile;
                auto TruncateName = [](std::wstring name, size_t maxLen = 15) {
                    if (name.length() > maxLen) return name.substr(0, maxLen) + L"...";
                    return name;
                };

                if (enableSoftProofing && !softProofProfilePath.empty()) {
                    std::wstring name = softProofProfilePath.substr(softProofProfilePath.find_last_of(L"/\\") + 1);
                    if (!name.empty()) {
                        proofLabel += L" (" + TruncateName(name) + L")";
                    }
                }

                std::vector<MI> proofItems;
                proofItems.push_back(MI::Check(IDM_SOFT_PROOF_TOGGLE, AppStrings::g.Context_SoftProofing, enableSoftProofing));
                proofItems.push_back(MI::Sep());

                extern std::vector<std::wstring>& GetSystemIccProfiles();
                auto& profiles = GetSystemIccProfiles();

                if (!g_config.CustomSoftProofProfile.empty()) {
                    std::wstring name = g_config.CustomSoftProofProfile.substr(
                        g_config.CustomSoftProofProfile.find_last_of(L"/\\") + 1);
                    bool sel = (softProofProfilePath == g_config.CustomSoftProofProfile);
                    proofItems.push_back(MI::Check(IDM_SOFT_PROOF_CUSTOM, cacheStr(L"[*] " + name), sel));
                    proofItems.push_back(MI::Sep());
                }

                for (int pi = 0; pi < (int)profiles.size(); pi++) {
                    std::wstring fn = profiles[pi].substr(profiles[pi].find_last_of(L"/\\") + 1);
                    bool sel = (softProofProfilePath == profiles[pi]);
                    proofItems.push_back(MI::Check(IDM_SOFT_PROOF_BASE + pi, cacheStr(fn), sel));
                }
                entry = MI::Sub(cacheStr(proofLabel), GeekIcons::SoftProof, std::move(proofItems)).Checked(enableSoftProofing);
                hasEntry = true;
                break;
            }
            case ID::Wallpaper:
                entry = MI::Sub(AppStrings::g.Context_SetAsWallpaper, GeekIcons::Wallpaper, {
                    MI::Normal(IDM_WALLPAPER_FILL, AppStrings::g.Context_WallpaperFill),
                    MI::Normal(IDM_WALLPAPER_FIT, AppStrings::g.Context_WallpaperFit),
                    MI::Normal(IDM_WALLPAPER_TILE, AppStrings::g.Context_WallpaperTile),
                }).Enabled(hasImage);
                hasEntry = true;
                break;
            case ID::SortBy:
                entry = MI::Sub(AppStrings::g.Context_SortBy, GeekIcons::Sort, {
                    MI::Check(IDM_SORT_AUTO, AppStrings::g.Settings_Option_SortAuto, g_runtime.SortOrder == 0),
                    MI::Check(IDM_SORT_NAME, AppStrings::g.Settings_Option_SortName, g_runtime.SortOrder == 1),
                    MI::Check(IDM_SORT_MODIFIED, AppStrings::g.Settings_Option_SortModified, g_runtime.SortOrder == 2),
                    MI::Check(IDM_SORT_DATE_TAKEN, AppStrings::g.Settings_Option_SortDateTaken, g_runtime.SortOrder == 3),
                    MI::Check(IDM_SORT_SIZE, AppStrings::g.Settings_Option_SortSize, g_runtime.SortOrder == 4),
                    MI::Check(IDM_SORT_TYPE, AppStrings::g.Settings_Option_SortType, g_runtime.SortOrder == 5),
                    MI::Sep(),
                    MI::Check(IDM_SORT_ASCENDING, AppStrings::g.Context_SortAscending, !g_runtime.SortDescending),
                    MI::Check(IDM_SORT_DESCENDING, AppStrings::g.Context_SortDescending, g_runtime.SortDescending),
                });
                hasEntry = true;
                break;
            case ID::NavOrder:
                entry = MI::Sub(AppStrings::g.Context_NavOrder, GeekIcons::Navigation, {
                    MI::Check(IDM_NAV_LOOP, AppStrings::g.Settings_Option_NavLoop, g_runtime.NavLoop),
                    MI::Check(IDM_NAV_THROUGH, AppStrings::g.Settings_Option_NavThrough, g_runtime.NavTraverse),
                    MI::Check(IDM_NAV_CROSS_SIBLING, AppStrings::GetNavCrossSiblingLabel(), g_runtime.NavCrossSibling),
                });
                hasEntry = true;
                break;
            default:
                break;
            }
        }

        if (hasEntry) {
            if (pendingBucketSep) {
                if (!items.empty() && items.back().type != MenuItemType::Separator) {
                    items.push_back(MI::Sep());
                }
                pendingBucketSep = false;
            }
            items.push_back(std::move(entry));
            lastBucket = bucket;
        }
    }

    // ========================================================
    // Show the Geek Glass menu
    // ========================================================
    GeekContextMenu::ShowMenu(hwnd, pt.x, pt.y, std::move(actions), std::move(items), false, std::move(menuStrings));
}

// ============================================================
// Gallery Context Menu (simplified)
// ============================================================
void ShowGalleryContextMenu(HWND hwnd, POINT pt, size_t multiSelectCount, bool hasGroups) {
    LinearWideStringPool menuStrings;
    menuStrings.Reserve(256);
    auto getHK = [&](HotkeyAction action) -> const wchar_t* {
        std::wstring s = FormatMenuShortcut(g_config.HotkeyRules, action);
        if (s.empty()) return nullptr;
        return menuStrings.Store(s);
    };

    const bool isZh = (AppStrings::g.CurrentLocale && wcsncmp(AppStrings::g.CurrentLocale, L"zh", 2) == 0);
    std::vector<MI> items;
    items.push_back(MI::Normal(IDM_GALLERY_OPEN_COMPARE, AppStrings::g.Context_GalleryOpenCompare, GeekIcons::Compare));
    items.push_back(MI::Normal(IDM_GALLERY_OPEN_NEW_WINDOW, AppStrings::g.Context_GalleryOpenNewWindow, GeekIcons::Open));
    items.push_back(MI::Normal(IDM_GALLERY_SHOW_IN_EXPLORER, AppStrings::g.Context_ShowInExplorer, GeekIcons::Explorer, getHK(HotkeyAction::ShowInExplorer)));
    items.push_back(MI::Normal(IDM_GALLERY_COPY_PATH, AppStrings::g.Context_CopyPath, GeekIcons::Link, getHK(HotkeyAction::CopyPath)));
    items.push_back(MI::Sep());
    items.push_back(MI::Normal(IDM_GALLERY_SELECT_ALL, isZh ? L"全选" : L"Select All", GeekIcons::SelectAll));
    if (hasGroups) {
        items.push_back(MI::Normal(IDM_GALLERY_SELECT_DUP_COPIES, isZh ? L"智能勾选重复副本" : L"Select Duplicate Copies", GeekIcons::SimilarImages));
        items.push_back(MI::Normal(IDM_GALLERY_EXPAND_ALL_GROUPS, isZh ? L"全部展开分组" : L"Expand All Groups", GeekIcons::ChevronDown));
        items.push_back(MI::Normal(IDM_GALLERY_COLLAPSE_ALL_GROUPS, isZh ? L"全部折叠分组" : L"Collapse All Groups", GeekIcons::ChevronUp));
    }
    if (multiSelectCount > 0) {
        items.push_back(MI::Normal(IDM_GALLERY_CLEAR_SELECTION, isZh ? L"取消全部选择" : L"Clear Selection", GeekIcons::Close));
    }
    items.push_back(MI::Sep());
    const wchar_t* delLabel = AppStrings::g.Context_Delete;
    if (multiSelectCount > 1) {
        wchar_t delBuf[64]{};
        swprintf_s(delBuf, isZh ? L"删除已选 %zu 项" : L"Delete %zu Selected", multiSelectCount);
        delLabel = menuStrings.Store(delBuf);
    }
    items.push_back(MI::Normal(IDM_GALLERY_DELETE, delLabel, GeekIcons::Delete, getHK(HotkeyAction::DeleteFile)));

    GeekContextMenu::ShowMenu(hwnd, pt.x, pt.y, {}, std::move(items), false, std::move(menuStrings));
}
