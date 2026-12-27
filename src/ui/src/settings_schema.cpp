#include "settings_schema_internal.h"
#include "qv_core/str_util.h"
#include <array>

namespace qv::ui {

namespace {

using namespace settings_internal;

// ---- Shared Option & Swatch Tables (Sections 0-2) ----
constexpr SettingOptionDesc kLangOpts[] = {
    {StringId::Settings_Option_Auto, "", "auto"},
    {StringId::Count, "English", "en-us"},
    {StringId::Count, "简体中文", "zh-cn"},
    {StringId::Count, "繁體中文", "zh-tw"},
    {StringId::Count, "日本語", "ja-jp"},
    {StringId::Count, "Русский", "ru-ru"},
    {StringId::Count, "Deutsch", "de-de"},
    {StringId::Count, "Español", "es-es"},
    {StringId::Count, "Français", "fr-fr"},
};
constexpr SettingOptionDesc kUiScaleOpts[] = {
    {StringId::Settings_Option_Auto, "", ""},
    {StringId::Count, "75%", ""},  {StringId::Count, "90%", ""},  {StringId::Count, "100%", ""},
    {StringId::Count, "110%", ""}, {StringId::Count, "125%", ""}, {StringId::Count, "150%", ""},
    {StringId::Count, "175%", ""}, {StringId::Count, "200%", ""}, {StringId::Count, "225%", ""},
    {StringId::Count, "250%", ""}, {StringId::Count, "300%", ""},
};
constexpr SettingOptionDesc kSortOpts[] = {
    {StringId::Settings_Option_SortName, "", ""},
    {StringId::Settings_Option_SortModified, "", ""},
    {StringId::Settings_Option_SortDateTaken, "", ""},
    {StringId::Settings_Option_SortSize, "", ""},
    {StringId::Settings_Option_SortType, "", ""},
};
constexpr SettingOptionDesc kSortDirOpts[] = {
    {StringId::Context_SortAscending, "", ""},
    {StringId::Context_SortDescending, "", ""},
};
constexpr SettingOptionDesc kExpandTriggerOpts[] = {
    {StringId::Settings_Option_Hover, "", ""},
    {StringId::Settings_Option_Click, "", ""},
};
constexpr SettingOptionDesc kThemeOpts[] = {
    {StringId::Settings_Option_ThemeAuto, "", ""},
    {StringId::Settings_Option_ThemeDark, "", ""},
    {StringId::Settings_Option_ThemeLight, "", ""},
};
constexpr SettingOptionDesc kAccentModeOpts[] = {
    {StringId::Settings_Option_AccentSystem, "", ""},
    {StringId::Settings_Option_AccentCustom, "", ""},
};
constexpr SettingOptionDesc kBorderAccentOpts[] = {
    {StringId::Settings_Option_BorderFollowSystem, "", ""},
    {StringId::Settings_Option_BorderAccent, "", ""},
    {StringId::Settings_Option_Off, "", ""},
};
constexpr SettingOptionDesc kBackdropOpts[] = {
    {StringId::Count, "Acrylic", ""},
    {StringId::Count, "Mica", ""},
    {StringId::Count, "Mica Alt", ""},
};
constexpr SettingOptionDesc kGlassPresetOpts[] = {
    {StringId::Context_GlassCrystal, "", ""},
    {StringId::Context_GlassFrosted, "", ""},
    {StringId::Settings_Option_Custom, "", ""},
};
constexpr SettingOptionDesc kGlassTintModeOpts[] = {
    {StringId::Settings_Option_TintAuto, "", ""},
    {StringId::Settings_Option_TintCustom, "", ""},
};
constexpr SettingOptionDesc kCanvasBgOpts[] = {
    {StringId::Settings_Option_Black, "", ""},
    {StringId::Settings_Option_White, "", ""},
    {StringId::Settings_Option_Custom, "", ""},
    {StringId::Settings_Option_Grid, "", ""},
    {StringId::Count, "Mica", ""},
};
constexpr SettingOptionDesc kExifModeOpts[] = {
    {StringId::Settings_Option_Off, "", ""},
    {StringId::Settings_Option_Lite, "", ""},
    {StringId::Settings_Option_Full, "", ""},
};
constexpr SettingOptionDesc kInfoDefaultOpts[] = {
    {StringId::Settings_Option_Lite, "", ""},
    {StringId::Settings_Option_Full, "", ""},
};
constexpr SettingOptionDesc kInfoScaleOpts[] = {
    {StringId::Settings_Option_Auto, "", ""},
    {StringId::Count, "75%", ""}, {StringId::Count, "90%", ""},
    {StringId::Count, "100%", ""}, {StringId::Count, "125%", ""}, {StringId::Count, "150%", ""},
};
constexpr SettingOptionDesc kMinimapOpts[] = {
    {StringId::Settings_Option_Auto, "", ""},
    {StringId::Settings_Option_On, "", ""},
    {StringId::Settings_Option_Off, "", ""},
};
constexpr SettingOptionDesc kGalleryTriggerOpts[] = {
    {StringId::Settings_Option_GalleryTriggerAuto, "", ""},
    {StringId::Settings_Option_GalleryTriggerDelay, "", ""},
    {StringId::Settings_Option_GalleryTriggerClick, "", ""},
    {StringId::Settings_Option_GalleryTriggerDisable, "", ""},
};
constexpr SettingOptionDesc kGalleryStyleOpts[] = {
    {StringId::Settings_Option_GalleryGrid, "", ""},
    {StringId::Settings_Option_GalleryDetail, "", ""},
};

constexpr AccentSwatch kAccentSwatches[] = {
    {0.00f, 0.47f, 0.84f, 0xFF0078D7u},
    {0.06f, 0.72f, 0.51f, 0xFF10B881u},
    {0.96f, 0.50f, 0.09f, 0xFFF57F17u},
    {0.55f, 0.36f, 0.96f, 0xFF8C5CF5u},
    {0.90f, 0.25f, 0.36f, 0xFFE6405Cu},
    {0.08f, 0.72f, 0.65f, 0xFF14B8A6u},
};

constexpr AccentSwatch kGlassTintSwatches[] = {
    {0.11f, 0.13f, 0.18f, 0xFF1C212Eu}, // Slate
    {0.08f, 0.18f, 0.32f, 0xFF142E52u}, // Midnight Blue
    {0.10f, 0.22f, 0.19f, 0xFF1A3830u}, // Deep Teal
    {0.24f, 0.12f, 0.24f, 0xFF3D1F3Du}, // Plum
    {0.32f, 0.20f, 0.12f, 0xFF52331Fu}, // Warm Bronze
    {0.94f, 0.96f, 0.99f, 0xFFF0F5FCu}, // Ice White
};

constexpr AccentSwatch kCanvasBgSwatches[] = {
    {0.08f, 0.08f, 0.08f, 0xFF141414u}, // Obsidian
    {0.15f, 0.16f, 0.19f, 0xFF262930u}, // Neutral Dark
    {0.25f, 0.25f, 0.25f, 0xFF404040u}, // Dark Gray
    {0.50f, 0.50f, 0.50f, 0xFF808080u}, // Mid Gray
    {0.85f, 0.87f, 0.90f, 0xFFD9DEE6u}, // Light Slate
    {0.96f, 0.96f, 0.96f, 0xFFF5F5F5u}, // Off White
};

constexpr SettingsSectionDesc kSections[] = {
    {SettingsSection::General,    StringId::Settings_Sec_General,    "file.folder",   "General & Files"},
    {SettingsSection::Appearance, StringId::Settings_Sec_Appearance, "ui.theme",      "Appearance & Glass"},
    {SettingsSection::Overlays,   StringId::Settings_Sec_Overlays,   "view.gallery",  "Overlays & Gallery"},
    {SettingsSection::Controls,   StringId::Settings_Sec_Controls,   "ui.nav_order",  "Controls & Shortcuts"},
    {SettingsSection::Image,      StringId::Settings_Sec_Image,      "info.profile",  "Image & Color"},
    {SettingsSection::Plugins,    StringId::Settings_Sec_Plugins,    "ui.star",       "Plugins & AI"},
    {SettingsSection::System,     StringId::Settings_Sec_System,     "ui.settings",   "System & About"},
};

// ---- Visibility Predicates (Sections 0-2) ----
bool VisAccentCustom(const AppConfig& c, uint32_t) noexcept { return c.accent_mode == 1; }
bool VisGlassOn(const AppConfig& c, uint32_t) noexcept { return c.glass_enabled; }
bool VisGlassCustom(const AppConfig& c, uint32_t) noexcept { return c.glass_enabled && c.glass_preset == 2; }
bool VisGlassCustomTint(const AppConfig& c, uint32_t) noexcept { return c.glass_enabled && c.glass_tint_mode == 1; }
bool VisCanvasCustomBg(const AppConfig& c, uint32_t) noexcept { return c.bg_mode == 2u; }
bool VisGalleryTriggerAuto(const AppConfig& c, uint32_t) noexcept { return c.gallery_trigger_mode == 0; }

// ---- Schema Part A (Sections 0-2; zero hollow switches) ----
const SettingControlDesc kSchemaPartA[] = {
    // 0: General & Files
    QV_HDR(SettingsSection::General, StringId::Settings_Group_Foundation, "Language & Scaling"),
    SettingControlDesc{SettingsSection::General, kDomGeneral | kDomTheme, SettingControlKind::CycleDropdown,
        StringId::Settings_Label_Language, "general.language", "Language",
        kLangOpts, static_cast<uint8_t>(std::size(kLangOpts)),
        0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, nullptr,
        [](const AppConfig& c) noexcept { return c.language_bcp47 != DefaultSettingsConfig().language_bcp47; },
        [](AppConfig& c) noexcept { c.language_bcp47 = DefaultSettingsConfig().language_bcp47; },
        nullptr, nullptr,
        [](const AppConfig& c) noexcept {
            for (size_t i = 0; i < std::size(kLangOpts); ++i)
                if (qv::core::EqualsIgnoreCaseAscii(c.language_bcp47, kLangOpts[i].value_key)) return static_cast<int32_t>(i);
            return 0;
        },
        [](AppConfig& c, int32_t v) noexcept {
            const int32_t i = std::clamp<int32_t>(v, 0, static_cast<int32_t>(std::size(kLangOpts) - 1u));
            c.language_bcp47.assign(kLangOpts[static_cast<size_t>(i)].value_key);
        }},
    QV_DROP(SettingsSection::General, kDomGeneral | kDomTheme, StringId::Settings_Label_UIScale, "general.ui_scale_preset", "UI Scale", kUiScaleOpts, ui_scale_preset, nullptr, StringId::Count),
    QV_TOG(SettingsSection::General, kDomGeneral, StringId::Settings_Label_SingleInstance, "general.single_instance", "Single Instance", single_instance, nullptr, StringId::Count),
    QV_HDR(SettingsSection::General, StringId::Settings_Group_Habits, "Navigation & Sorting"),
    QV_TOG(SettingsSection::General, kDomGeneral, StringId::Settings_Label_NavLoopMode, "general.nav_loop", "Loop Navigation", nav_loop, nullptr, StringId::Count),
    QV_DROP(SettingsSection::General, kDomGeneral | kDomGallery, StringId::Settings_Label_SortOrder, "general.sort_order", "Sort Order", kSortOpts, sort_mode, nullptr, StringId::Count),
    SettingControlDesc{SettingsSection::General, kDomGeneral | kDomGallery, SettingControlKind::Segmented,
        StringId::Settings_Label_SortDirection, "general.sort_ascending", "Sort Direction",
        kSortDirOpts, 2u, 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, nullptr,
        [](const AppConfig& c) noexcept { return !c.sort_ascending; },
        [](AppConfig& c) noexcept { c.sort_ascending = true; },
        nullptr, nullptr,
        [](const AppConfig& c) noexcept { return c.sort_ascending ? 0 : 1; },
        [](AppConfig& c, int32_t v) noexcept { c.sort_ascending = (v == 0); }},

    // 1: Appearance & Glass
    QV_HDR(SettingsSection::Appearance, StringId::Settings_Tab_Theme, "Theme & Accent"),
    QV_SEG(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_ThemeMode, "theme.mode", "Theme Mode", kThemeOpts, theme_mode, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_AccentColor, "theme.accent_mode", "Accent Color", kAccentModeOpts, accent_mode, nullptr, StringId::Count),
    SettingControlDesc{SettingsSection::Appearance, kDomTheme, SettingControlKind::AccentSwatches,
        StringId::Settings_Option_AccentCustom, "theme.custom_accent", "Accent Swatches",
        nullptr, 0u, 0.f, 1.f, 0.01f, 2u, "", SettingsActionId::None, StringId::Count, false, false, VisAccentCustom},
    QV_SLD(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_Red, "theme.custom_accent_r", "Accent Red", 0.f, 1.f, 0.02f, 2u, "", theme_custom_accent_r, VisAccentCustom, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_Green, "theme.custom_accent_g", "Accent Green", 0.f, 1.f, 0.02f, 2u, "", theme_custom_accent_g, VisAccentCustom, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_Blue, "theme.custom_accent_b", "Accent Blue", 0.f, 1.f, 0.02f, 2u, "", theme_custom_accent_b, VisAccentCustom, StringId::Count),
    QV_SEG(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_WindowBorderAccent, "theme.window_border_accent_mode", "Active Window Border", kBorderAccentOpts, window_border_accent_mode, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_RoundedCorners, "theme.rounded_corners", "Rounded Corners", rounded_corners, nullptr, StringId::Settings_Tooltip_RoundedCorners),
    QV_SEG(SettingsSection::Appearance, kDomTheme, StringId::Settings_Label_ContextMenuBackdrop, "theme.menu_backdrop_style", "Menu Backdrop", kBackdropOpts, menu_backdrop_style, nullptr, StringId::Settings_Tooltip_BackdropEffectsTip),
    QV_HDR(SettingsSection::Appearance, StringId::Settings_Header_GeekGlass, "Liquid Glass"),
    QV_TOG(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_EnableGeekGlass, "glass.enabled", "Enable Glass", glass_enabled, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_GlassPreset, "glass.preset", "Glass Preset", kGlassPresetOpts, glass_preset, VisGlassOn, StringId::Count),
    QV_SEG(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_TintProfile, "glass.tint_mode", "Glass Tint Mode", kGlassTintModeOpts, glass_tint_mode, VisGlassOn, StringId::Count),
    SettingControlDesc{SettingsSection::Appearance, kDomGlass, SettingControlKind::GlassTintSwatches,
        StringId::Settings_Label_GlassCustomColor, "glass.custom_tint", "Glass Tint Swatches",
        nullptr, 0u, 0.f, 1.f, 0.01f, 2u, "", SettingsActionId::None, StringId::Count, false, false, VisGlassCustomTint},
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_Red, "glass.custom_tint_r", "Glass Tint Red", 0.f, 1.f, 0.02f, 2u, "", glass_custom_tint_r, VisGlassCustomTint, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_Green, "glass.custom_tint_g", "Glass Tint Green", 0.f, 1.f, 0.02f, 2u, "", glass_custom_tint_g, VisGlassCustomTint, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_Blue, "glass.custom_tint_b", "Glass Tint Blue", 0.f, 1.f, 0.02f, 2u, "", glass_custom_tint_b, VisGlassCustomTint, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_GlassRefraction, "glass.refraction", "Refraction", 0.f, 1.5f, 0.05f, 2u, "", glass_refraction, VisGlassCustom, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_GlassDispersion, "glass.dispersion", "Dispersion", 0.f, 1.0f, 0.05f, 2u, "", glass_dispersion, VisGlassCustom, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_GlassFrost, "glass.frost", "Frost Blur", 0.f, 2.0f, 0.05f, 2u, "", glass_frost, VisGlassCustom, StringId::Count),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_TintDensity, "glass.tint_density", "Tint Density", 0.2f, 1.8f, 0.05f, 2u, "", glass_tint_density, VisGlassCustom, StringId::Settings_Tooltip_TintDensity),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_SpecularOpacity, "glass.specular", "Specular", 0.f, 2.0f, 0.05f, 2u, "", glass_specular, VisGlassCustom, StringId::Settings_Tooltip_SpecularOpacity),
    QV_SLD(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_ShadowIntensity, "glass.shadow", "Shadow", 0.f, 2.0f, 0.05f, 2u, "", glass_shadow, VisGlassCustom, StringId::Settings_Tooltip_ShadowIntensity),
    QV_TOG(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_GlassUIAnimations, "glass.animations", "Glass Animations", glass_animations, VisGlassOn, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_UIBorders, "glass.show_borders", "Show UI Borders", glass_show_borders, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomGlass, StringId::Settings_Label_AmbientDimmer, "glass.ambient_dimmer", "Ambient Dimmer", glass_ambient_dimmer, nullptr, StringId::Settings_Tooltip_AmbientDimmer),
    QV_HDR(SettingsSection::Appearance, StringId::Settings_Header_Window, "Canvas & Window"),
    QV_DROP(SettingsSection::Appearance, kDomView, StringId::Settings_Label_CanvasColor, "view.bg_mode", "Canvas Background", kCanvasBgOpts, bg_mode, nullptr, StringId::Count),
    SettingControlDesc{SettingsSection::Appearance, kDomView, SettingControlKind::CanvasBgSwatches,
        StringId::Settings_Option_Custom, "view.bg_color_rgba8", "Custom Canvas Color",
        nullptr, 0u, 0.f, 1.f, 0.01f, 0u, "", SettingsActionId::None, StringId::Count, false, false, VisCanvasCustomBg},
    QV_TOG(SettingsSection::Appearance, kDomView, StringId::Settings_Label_AlwaysOnTop, "view.always_on_top", "Always on Top", always_on_top, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomView, StringId::Settings_Label_AutoFitWindow, "view.auto_fit_window", "Auto-Fit Window", auto_fit_window, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomView, StringId::Settings_Label_RememberLastWindowSizeAndPosition, "view.remember_window_geometry", "Remember Window Geometry", remember_window_geometry, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomView, StringId::Settings_Label_ShowOSD, "view.show_osd", "Show OSD", show_osd, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomView, StringId::Settings_Label_ShowToolbar, "view.show_toolbar", "Show Toolbar", show_toolbar, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomView, StringId::Settings_Label_LockToolbar, "view.lock_bottom_toolbar", "Lock Bottom Toolbar", lock_bottom_toolbar, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Appearance, kDomView, StringId::Settings_Label_AutoHideWindowControls, "view.auto_hide_window_controls", "Auto-Hide Window Controls", auto_hide_window_controls, nullptr, StringId::Count),

    // 2: Overlays & Gallery
    QV_HDR(SettingsSection::Overlays, StringId::Settings_Header_Panel, "InfoPanel"),
    QV_SEG(SettingsSection::Overlays, kDomInfoPanel, StringId::Settings_Label_ExifMode, "info_panel.startup_mode", "Info Panel Mode", kExifModeOpts, exif_panel_mode, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Overlays, kDomInfoPanel, StringId::Settings_Label_ToolbarInfoDefault, "info_panel.toolbar_default", "Toolbar Info Default", kInfoDefaultOpts, toolbar_info_default, nullptr, StringId::Count),
    QV_DROP(SettingsSection::Overlays, kDomInfoPanel, StringId::Settings_Label_InfoPanelScale, "info_panel.scale", "Info Panel Scale", kInfoScaleOpts, info_panel_scale, nullptr, StringId::Count),
    QV_HDR(SettingsSection::Overlays, StringId::Context_Minimap, "Minimap"),
    QV_SEG(SettingsSection::Overlays, kDomMinimap, StringId::Settings_Label_ShowNavigator, "minimap.mode", "Show Minimap", kMinimapOpts, show_navigator, nullptr, StringId::Settings_Tooltip_ShowNavigator),
    QV_HDR(SettingsSection::Overlays, StringId::Settings_Header_GalleryTrigger, "Gallery & Filmstrip"),
    QV_TOG(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_AlwaysShowFilmstrip, "gallery.always_show_filmstrip", "Always Show Filmstrip", show_filmstrip, nullptr, StringId::Settings_Tooltip_AlwaysShowFilmstrip),
    QV_DROP(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryTriggerMode, "gallery.trigger_mode", "Gallery Trigger Mode", kGalleryTriggerOpts, gallery_trigger_mode, nullptr, StringId::Settings_Tooltip_GalleryTrigger),
    QV_SLD(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryTriggerAreaHeight, "gallery.trigger_area_height", "Trigger Area Height", 5.f, 100.f, 5.f, 0u, "dp", gallery_trigger_area_h, VisGalleryTriggerAuto, StringId::Count),
    SettingControlDesc{SettingsSection::Overlays, kDomGallery, SettingControlKind::Segmented,
        StringId::Settings_Label_GalleryExpandOnClickOnly, "gallery.expand_on_click_only", "Expand On Click Only",
        kExpandTriggerOpts, 2u, 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, nullptr,
        [](const AppConfig& c) noexcept { return c.gallery_expand_on_click != DefaultSettingsConfig().gallery_expand_on_click; },
        [](AppConfig& c) noexcept { c.gallery_expand_on_click = DefaultSettingsConfig().gallery_expand_on_click; },
        nullptr, nullptr,
        [](const AppConfig& c) noexcept { return c.gallery_expand_on_click ? 1 : 0; },
        [](AppConfig& c, int32_t v) noexcept { c.gallery_expand_on_click = (v == 1); },
        nullptr, nullptr, StringId::Settings_Tooltip_GalleryExpandOnClickOnly},
    QV_TOG(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_KeepGalleryVisibleOnThumbnailClick, "gallery.keep_visible_on_thumb_click", "Keep Visible On Click", gallery_keep_on_thumb_click, nullptr, StringId::Settings_Tooltip_KeepGalleryVisibleOnThumbnailClick),
    QV_SLD(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryDwellTime, "gallery.dwell_time", "Gallery Dwell Time", 0.05f, 2.0f, 0.05f, 2u, "s", gallery_dwell_time, nullptr, StringId::Count),
    QV_SLD(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryExitDelay, "gallery.exit_delay", "Gallery Exit Delay", 0.10f, 3.0f, 0.05f, 2u, "s", gallery_exit_delay, nullptr, StringId::Count),
    QV_SLD(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryFilmstripHeight, "gallery.filmstrip_height", "Filmstrip Height", 80.f, 300.f, 10.f, 0u, "dp", gallery_filmstrip_height, nullptr, StringId::Count),
    QV_SLD(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryMinSize, "gallery.min_size", "Gallery Minimum Size", 200.f, 4096.f, 50.f, 0u, "dp", gallery_min_size, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryViewStyle, "gallery.view_style", "Gallery View Style", kGalleryStyleOpts, gallery_view_style, nullptr, StringId::Count),
    QV_SLD(SettingsSection::Overlays, kDomGallery, StringId::Settings_Label_GalleryBackdropOpacity, "gallery.backdrop_opacity", "Backdrop Opacity", 0.f, 100.f, 5.f, 0u, "%", gallery_backdrop_opacity, nullptr, StringId::Count),
};

bool DecodeUtf8(std::string_view s, size_t& io_pos, uint32_t& out_cp) noexcept {
    if (io_pos >= s.size()) return false;
    const uint8_t b0 = static_cast<uint8_t>(s[io_pos]);
    if (b0 < 0x80u) { out_cp = b0; ++io_pos; return true; }
    if ((b0 & 0xE0u) == 0xC0u && io_pos + 1u < s.size()) {
        out_cp = ((b0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(s[io_pos + 1u]) & 0x3Fu);
        io_pos += 2u; return true;
    }
    if ((b0 & 0xF0u) == 0xE0u && io_pos + 2u < s.size()) {
        out_cp = ((b0 & 0x0Fu) << 12u) | ((static_cast<uint8_t>(s[io_pos + 1u]) & 0x3Fu) << 6u) |
                 (static_cast<uint8_t>(s[io_pos + 2u]) & 0x3Fu);
        io_pos += 3u; return true;
    }
    if ((b0 & 0xF8u) == 0xF0u && io_pos + 3u < s.size()) {
        out_cp = ((b0 & 0x07u) << 18u) | ((static_cast<uint8_t>(s[io_pos + 1u]) & 0x3Fu) << 12u) |
                 ((static_cast<uint8_t>(s[io_pos + 2u]) & 0x3Fu) << 6u) |
                 (static_cast<uint8_t>(s[io_pos + 3u]) & 0x3Fu);
        io_pos += 4u; return true;
    }
    ++io_pos; out_cp = 0xFFFDu; return true;
}

bool ContainsFoldedUtf8(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (hay.empty()) return false;
    for (size_t start = 0; start < hay.size();) {
        size_t hpos = start, npos = 0;
        bool matched = true;
        while (npos < needle.size()) {
            uint32_t hc = 0, nc = 0;
            if (!DecodeUtf8(hay, hpos, hc)) { matched = false; break; }
            (void)DecodeUtf8(needle, npos, nc);
            if (FoldSettingsCodepoint(hc) != FoldSettingsCodepoint(nc)) { matched = false; break; }
        }
        if (matched) return true;
        uint32_t skip = 0;
        (void)DecodeUtf8(hay, start, skip);
    }
    return false;
}

bool TokenMatchesControl(const SettingControlDesc& d, Language lang, std::string_view tok) noexcept {
    if (d.label_id != StringId::Count && ContainsFoldedUtf8(GetString(lang, d.label_id), tok)) return true;
    for (uint8_t i = 0; i < d.option_count && d.options; ++i) {
        if (ContainsFoldedUtf8(ResolveOptionLabel(lang, d.options[i]), tok)) return true;
    }
    const auto& sec = GetSettingsSectionDesc(d.section);
    if (ContainsFoldedUtf8(GetString(lang, sec.title_id), tok)) return true;
    if (ContainsFoldedUtf8(sec.english_title, tok)) return true;
    if (ContainsFoldedUtf8(d.english_label, tok)) return true;
    if (ContainsFoldedUtf8(d.json_key, tok)) return true;
    return false;
}

} // namespace

std::span<const SettingsSectionDesc> GetSettingsSections() noexcept { return kSections; }
std::span<const AccentSwatch>        GetAccentSwatches() noexcept { return kAccentSwatches; }
std::span<const AccentSwatch>        GetGlassTintSwatches() noexcept { return kGlassTintSwatches; }
std::span<const AccentSwatch>        GetCanvasBgSwatches() noexcept { return kCanvasBgSwatches; }

std::span<const SettingControlDesc> GetSettingsSchema() noexcept {
    static constexpr size_t kMaxMerged = 160u;
    static std::array<SettingControlDesc, kMaxMerged> kMerged{};
    static const size_t kMergedCount = []() noexcept {
        size_t n = 0u;
        for (const auto& d : kSchemaPartA) {
            if (n < kMaxMerged) kMerged[n++] = d;
        }
        for (const auto& d : GetSettingsSchemaPartB()) {
            if (n < kMaxMerged) kMerged[n++] = d;
        }
        return n;
    }();
    return std::span<const SettingControlDesc>(kMerged.data(), kMergedCount);
}

const SettingsSectionDesc& GetSettingsSectionDesc(SettingsSection sec) noexcept {
    const size_t idx = std::min<size_t>(static_cast<size_t>(sec), std::size(kSections) - 1u);
    return kSections[idx];
}

std::string_view ResolveOptionLabel(Language lang, const SettingOptionDesc& opt) noexcept {
    return (opt.label_id != StringId::Count) ? GetString(lang, opt.label_id) : opt.literal_utf8;
}

const AppConfig& DefaultSettingsConfig() noexcept {
    static const AppConfig kDef = [] { qv::core::ConfigStore s; return s.Config(); }();
    return kDef;
}

uint32_t FoldSettingsCodepoint(uint32_t cp) noexcept {
    if (cp >= 'A' && cp <= 'Z') return cp + 0x20u;
    if (cp >= 0xC0u && cp <= 0xD6u) return cp + 0x20u;
    if (cp >= 0xD8u && cp <= 0xDEu) return cp + 0x20u;
    if (cp >= 0x0410u && cp <= 0x042Fu) return cp + 0x20u;
    if (cp == 0x0401u) return 0x0451u;
    return cp;
}

bool IsSettingVisible(const SettingControlDesc& desc, const AppConfig& cfg, uint32_t installed_plugins) noexcept {
    return !desc.visible_if || desc.visible_if(cfg, installed_plugins);
}

bool MatchesSettingsSearch(const SettingControlDesc& desc, Language active_lang, std::string_view query_utf8) noexcept {
    const std::string_view trimmed = qv::core::TrimAscii(query_utf8);
    if (trimmed.empty()) return true;
    if (desc.kind == SettingControlKind::Header || desc.kind == SettingControlKind::InfoCard) return false;
    size_t pos = 0;
    while (pos < trimmed.size()) {
        while (pos < trimmed.size() && static_cast<unsigned char>(trimmed[pos]) <= ' ') ++pos;
        if (pos >= trimmed.size()) break;
        size_t end = pos;
        while (end < trimmed.size() && static_cast<unsigned char>(trimmed[end]) > ' ') ++end;
        if (!TokenMatchesControl(desc, active_lang, trimmed.substr(pos, end - pos))) return false;
        pos = end;
    }
    return true;
}

} // namespace qv::ui
