#include "settings_schema_internal.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/mouse_gesture_table.h"

namespace qv::ui {

namespace {

using namespace settings_internal;

// ---- Option Tables (Sections 3-6) ----
constexpr SettingOptionDesc kClickZoneOpts[] = {
    {StringId::Settings_Option_ClickZoneEdge, "", ""},
    {StringId::Settings_Option_ClickZoneHalf, "", ""},
};
constexpr SettingOptionDesc kGestureModeOpts[] = {
    {StringId::Settings_Option_Gesture4Way, "", ""},
    {StringId::Settings_Option_Gesture8Way, "", ""},
};
constexpr SettingOptionDesc kGestureTrigOpts[] = {
    {StringId::Settings_Option_GestureOnRelease, "", ""},
    {StringId::Settings_Option_GestureOnCrossing, "", ""},
};
constexpr SettingOptionDesc kZoomInOpts[] = {
    {StringId::Settings_Option_Auto, "", ""},
    {StringId::Count, "Linear", ""},
    {StringId::Count, "Nearest", ""},
    {StringId::Count, "Bicubic", ""},
    {StringId::Count, "FSR 1.0", ""},
};
constexpr SettingOptionDesc kZoomOutOpts[] = {
    {StringId::Settings_Option_Auto, "", ""},
    {StringId::Count, "Linear", ""},
    {StringId::Count, "Nearest", ""},
    {StringId::Count, "Bicubic", ""},
};
constexpr SettingOptionDesc kCmsFallbackOpts[] = {
    {StringId::Settings_Option_CmssRGB, "", ""},
    {StringId::Settings_Option_CmsP3, "", ""},
    {StringId::Settings_Option_CmsAdobeRGB, "", ""},
    {StringId::Settings_Option_CmsUnmanaged, "", ""},
};
constexpr SettingOptionDesc kCmsIntentOpts[] = {
    {StringId::Settings_Option_CmsIntentPerceptual, "", ""},
    {StringId::Settings_Option_CmsIntentRelative, "", ""},
};
constexpr SettingOptionDesc kAdvColorOpts[] = {
    {StringId::Settings_Option_Sdr, "", ""},
    {StringId::Settings_Option_Auto, "", ""},
    {StringId::Settings_Option_Hdr, "", ""},
};
constexpr SettingOptionDesc kToneMapOpts[] = {
    {StringId::Settings_Option_HdrSpline, "", ""},
    {StringId::Settings_Option_HdrColorimetric, "", ""},
    {StringId::Settings_Option_HdrLegacyReinhard, "", ""},
};
constexpr SettingOptionDesc kGamutOpts[] = {
    {StringId::Settings_Option_Off, "", ""},
    {StringId::Settings_Option_SoftProofing, "", ""},
    {StringId::Settings_Option_All, "", ""},
};
constexpr SettingOptionDesc kUpdateChanOpts[] = {
    {StringId::Settings_Option_UpdateStable, "", ""},
    {StringId::Settings_Option_UpdatePreRelease, "", ""},
};
constexpr SettingOptionDesc kGestureCmdOpts[] = {
    {StringId::Settings_Option_Unbound, "", ""},
    {StringId::Gesture_Action_NavPrev, "", "core.nav.prev"},
    {StringId::Gesture_Action_NavNext, "", "core.nav.next"},
    {StringId::Gesture_Action_NavFirst, "", "core.nav.first"},
    {StringId::Gesture_Action_NavLast, "", "core.nav.last"},
    {StringId::Context_Fullscreen, "", "core.view.fullscreen"},
    {StringId::Context_ActualSize, "", "core.view.zoom_100"},
    {StringId::Context_FitWindow, "", "core.view.fit"},
    {StringId::Context_RotateCW, "", "core.transform.rotate_right"},
    {StringId::Context_RotateCCW, "", "core.transform.rotate_left"},
    {StringId::Context_FlipH, "", "core.transform.flip_h"},
    {StringId::Context_FlipV, "", "core.transform.flip_v"},
    {StringId::Context_HUDGallery, "", "core.view.gallery"},
    {StringId::Context_Filmstrip, "", "core.view.filmstrip"},
    {StringId::Context_LiteInfoPanel, "", "core.view.info_lite"},
    {StringId::Context_FullInfoPanel, "", "core.view.info_full"},
    {StringId::Context_Minimap, "", "core.view.minimap"},
    {StringId::Context_AlwaysOnTop, "", "core.view.always_on_top"},
    {StringId::Context_Open, "", "core.file.open"},
    {StringId::Context_CopyPath, "", "core.file.copy_path"},
    {StringId::Context_Delete, "", "core.file.delete"},
    {StringId::Context_Settings, "", "core.sys.settings"},
    {StringId::Gesture_Action_Help, "", "core.sys.help"},
};

// ---- Visibility & Helper Predicates (Sections 3-6) ----
bool VisHdrOn(const AppConfig& c, uint32_t) noexcept { return c.hdr_enabled; }
bool VisHasPlugins(const AppConfig&, uint32_t n) noexcept { return n > 0u; }
bool VisNoPlugins(const AppConfig&, uint32_t n) noexcept { return n == 0u; }
bool VisNotMsix(const AppConfig& c, uint32_t) noexcept { return !c.msix_packaged; }
bool VisNotMsixUpdateOn(const AppConfig& c, uint32_t) noexcept { return !c.msix_packaged && c.check_updates; }

#define QV_HK(lid, en, action_id_str) \
    SettingControlDesc{SettingsSection::Controls, kDomControls, SettingControlKind::HotkeyBind, \
        lid, "hotkeys." action_id_str, en, \
        nullptr, 0u, 0.f, 1.f, 1.f, 0u, action_id_str, SettingsActionId::None, StringId::Count, false, false, \
        nullptr, \
        [](const AppConfig& c) noexcept { \
            return qv::core::IsActionHotkeysModified(c.hotkey_rules, action_id_str); \
        }, \
        [](AppConfig& c) noexcept { \
            (void)qv::core::ResetActionHotkeysToDefault(c.hotkey_rules, action_id_str); \
        }}

// ---- Schema Part B (Sections 3-6; zero hollow switches) ----
const SettingControlDesc kSchemaPartB[] = {
    // 3: Controls & Shortcuts (4 sub-tabs: Mouse Gestures | Radial Wheel | Shortcuts | Behavior)
    QV_HDR(SettingsSection::Controls, StringId::Settings_ControlSub_Mouse, "Mouse Gestures"),
    SettingControlDesc{SettingsSection::Controls, kDomControls, SettingControlKind::MouseGestureList,
        StringId::Settings_ControlSub_Mouse, "controls.mouse_gestures", "Mouse Gesture Rules"},
    QV_HDR(SettingsSection::Controls, StringId::Settings_Group_GestureWheel, "Radial Gesture Wheel"),
    QV_SEG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_GestureWheelMode, "controls.gesture_wheel_mode", "Gesture Wheel Sectors", kGestureModeOpts, gesture_wheel_mode, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_GestureTriggerMode, "controls.gesture_wheel_trigger_mode", "Gesture Trigger Mode", kGestureTrigOpts, gesture_wheel_trigger_mode, nullptr, StringId::Count),
    SettingControlDesc{SettingsSection::Controls, kDomControls, SettingControlKind::GestureWheelEditor,
        StringId::Settings_Group_GestureWheel, "controls.gesture_wheel_editor", "Gesture Wheel Actions"},
    QV_ACT(SettingsSection::Controls, kDomControls, StringId::Settings_Gesture_Reset, "controls.gesture_wheel_reset", "Reset Wheel Defaults", SettingsActionId::ResetGestureWheel, StringId::Settings_Action_Restore, false, nullptr),
    QV_HDR(SettingsSection::Controls, StringId::Settings_Tab_Shortcuts, "Keyboard Shortcuts"),
    QV_ACT(SettingsSection::Controls, kDomControls, StringId::Settings_Hotkey_Restore, "hotkeys.reset", "Restore Default Hotkeys", SettingsActionId::ResetHotkeys, StringId::Settings_Action_Restore, false, nullptr),
    QV_HK(StringId::Gesture_Action_Help,        "Help",                 "core.sys.help"),
    QV_HK(StringId::Context_Settings,           "Settings",             "core.sys.settings"),
    QV_HK(StringId::Context_AlwaysOnTop,        "Always on Top",        "core.view.always_on_top"),
    QV_HK(StringId::Context_TransparentOverlay, "Transparent Overlay",  "core.view.overlay_transparent"),
    QV_HK(StringId::Context_DebugHud,           "Debug HUD",            "core.view.debug_hud"),
    QV_HK(StringId::Context_Exit,               "Exit",                 "core.sys.exit"),
    QV_HK(StringId::Gesture_Action_NavPrev,     "Previous Image",       "core.nav.prev"),
    QV_HK(StringId::Gesture_Action_NavNext,     "Next Image",           "core.nav.next"),
    QV_HK(StringId::Gesture_Action_NavFirst,    "First Image",          "core.nav.first"),
    QV_HK(StringId::Gesture_Action_NavLast,     "Last Image",           "core.nav.last"),
    QV_HK(StringId::Context_ActualSize,         "Actual Size 100%",     "core.view.zoom_100"),
    QV_HK(StringId::Context_FitWindow,          "Fit Window",           "core.view.fit"),
    QV_HK(StringId::Context_Fullscreen,         "Fullscreen",           "core.view.fullscreen"),
    QV_HK(StringId::Context_HUDGallery,         "Gallery",              "core.view.gallery"),
    QV_HK(StringId::Context_Filmstrip,          "Filmstrip",            "core.view.filmstrip"),
    QV_HK(StringId::Context_LiteInfoPanel,      "Lite Info Panel",      "core.view.info_lite"),
    QV_HK(StringId::Context_FullInfoPanel,      "Full Info Panel",      "core.view.info_full"),
    QV_HK(StringId::Context_Minimap,            "Minimap",              "core.view.minimap"),
    QV_HK(StringId::Context_RotateCW,           "Rotate CW",            "core.transform.rotate_right"),
    QV_HK(StringId::Context_RotateCCW,          "Rotate CCW",           "core.transform.rotate_left"),
    QV_HK(StringId::Context_FlipH,              "Flip Horizontal",      "core.transform.flip_h"),
    QV_HK(StringId::Context_FlipV,              "Flip Vertical",        "core.transform.flip_v"),
    QV_HK(StringId::Context_Open,               "Open File",            "core.file.open"),
    QV_HK(StringId::Context_CopyPath,           "Copy Path",            "core.file.copy_path"),
    QV_HK(StringId::Context_ShowInExplorer,     "Show in Explorer",     "core.file.show_in_explorer"),
    QV_HK(StringId::Context_Delete,             "Delete File",          "core.file.delete"),
    QV_HDR(SettingsSection::Controls, StringId::Settings_ControlSub_Behavior, "Behavior"),
    SettingControlDesc{SettingsSection::Controls, kDomControls, SettingControlKind::Toggle,
        StringId::Settings_Label_WheelZoomMode, "controls.wheel_zoom_mode", "Wheel Zoom Mode",
        nullptr, 0u, 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, nullptr,
        [](const AppConfig& c) noexcept { return c.wheel_zoom_mode != DefaultSettingsConfig().wheel_zoom_mode; },
        [](AppConfig& c) noexcept {
            c.wheel_zoom_mode = DefaultSettingsConfig().wheel_zoom_mode;
            qv::core::SyncWheelZoomModeRule(c.mouse_gestures, c.wheel_zoom_mode);
        },
        [](const AppConfig& c) noexcept { return c.wheel_zoom_mode; },
        [](AppConfig& c, bool v) noexcept {
            c.wheel_zoom_mode = v;
            qv::core::SyncWheelZoomModeRule(c.mouse_gestures, v);
        },
        nullptr, nullptr, nullptr, nullptr, StringId::Count},
    QV_SLD(SettingsSection::Controls, kDomControls, StringId::Settings_Label_ZoomStep, "controls.zoom_step", "Zoom Step", 1.01f, 4.0f, 0.05f, 2u, "x", zoom_step, nullptr, StringId::Count),
    QV_SLD(SettingsSection::Controls, kDomControls, StringId::Settings_Label_RightDragZoomSpeed, "controls.right_drag_zoom_speed", "Right Drag Zoom Speed", 0.1f, 3.0f, 0.1f, 1u, "x", right_drag_zoom_speed, nullptr, StringId::Count),
    QV_SLD(SettingsSection::Controls, kDomControls, StringId::Settings_Label_PanStepNormal, "controls.pan_step_normal", "Pan Step Normal", 1.f, 600.f, 5.f, 0u, "px", pan_step_normal, nullptr, StringId::Settings_Tooltip_PanStepNormal),
    QV_TOG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_InvertWheel, "controls.invert_wheel", "Invert Wheel", invert_wheel, nullptr, StringId::Count),
    QV_TOG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_InvertButtons, "controls.invert_xbutton", "Invert Side Buttons", invert_xbutton, nullptr, StringId::Count),
    QV_HDR(SettingsSection::Controls, StringId::Settings_Header_Edge, "Click & Navigation"),
    QV_TOG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_EdgeNavClick, "controls.edge_nav_click", "Edge Nav Click", edge_nav_click, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_ClickNavZone, "controls.click_nav_zone", "Click Nav Zone", kClickZoneOpts, click_nav_zone, nullptr, StringId::Count),
    QV_ISLD(SettingsSection::Controls, kDomControls, StringId::Settings_Label_SplitNavDblClick, "controls.split_nav_dblclick_delay_ms", "Double-Click Delay", 100.f, 500.f, 10.f, "ms", split_nav_dblclick_delay_ms, nullptr, StringId::Settings_Tooltip_DoubleClick),
    QV_TOG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_EscExitFullscreen, "controls.esc_exit_in_fullscreen", "Esc Exits Fullscreen", esc_exit_in_fullscreen, nullptr, StringId::Count),

    // 4: Image & Color
    QV_HDR(SettingsSection::Image, StringId::Settings_Header_Render, "Zoom Filter"),
    QV_DROP(SettingsSection::Image, kDomControls | kDomView, StringId::Settings_Label_ZoomModeIn, "controls.zoom_mode_in", "Zoom Mode In", kZoomInOpts, zoom_mode_in, nullptr, StringId::Settings_Tooltip_ZoomModeIn),
    QV_DROP(SettingsSection::Image, kDomControls | kDomView, StringId::Settings_Label_ZoomModeOut, "controls.zoom_mode_out", "Zoom Mode Out", kZoomOutOpts, zoom_mode_out, nullptr, StringId::Count),
    QV_HDR(SettingsSection::Image, StringId::Settings_Header_Hdr, "Color Management & HDR"),
    QV_TOG(SettingsSection::Image, kDomImage, StringId::Settings_Label_CMS, "image.cms_enabled", "Color Management CMS", cms_enabled, nullptr, StringId::Settings_Tooltip_CMS),
    QV_DROP(SettingsSection::Image, kDomImage, StringId::Settings_Label_CmsFallback, "image.cms_default_fallback", "CMS Fallback Profile", kCmsFallbackOpts, cms_default_fallback, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Image, kDomImage, StringId::Settings_Label_CmsIntent, "image.cms_rendering_intent", "Rendering Intent", kCmsIntentOpts, cms_rendering_intent, nullptr, StringId::Settings_Tooltip_CmsIntent),
    QV_TOG(SettingsSection::Image, kDomImage, StringId::Settings_Label_HdrEnabled, "image.hdr_enabled", "HDR Enabled", hdr_enabled, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Image, kDomImage, StringId::Settings_Label_AdvancedColor, "image.advanced_color_mode", "Advanced Color Mode", kAdvColorOpts, advanced_color_mode, nullptr, StringId::Settings_Tooltip_AdvancedColor),
    QV_SEG(SettingsSection::Image, kDomImage, StringId::Settings_Label_HdrToneMapping, "image.hdr_tone_mapping_mode", "HDR Tone Mapping", kToneMapOpts, hdr_tone_mapping_mode, nullptr, StringId::Settings_Tooltip_HdrToneMapping),
    QV_SLD(SettingsSection::Image, kDomImage, StringId::Settings_Label_Exposure, "image.exposure", "Exposure", 0.18f, 10.0f, 0.1f, 2u, "x", exposure, nullptr, StringId::Settings_Tooltip_Exposure),
    QV_SLD(SettingsSection::Image, kDomImage, StringId::Settings_Label_HdrPeakNitsOverride, "image.hdr_peak_nits_override", "HDR Peak Nits Override", 0.f, 10000.f, 50.f, 0u, "nit", hdr_peak_nits_override, nullptr, StringId::Settings_Tooltip_HdrPeakNitsOverride),
    QV_SLD(SettingsSection::Image, kDomImage, StringId::Settings_Label_HdrSplineKnee, "image.hdr_spline_knee", "HDR Spline Knee", 0.f, 1.0f, 0.05f, 2u, "", hdr_spline_knee, VisHdrOn, StringId::Settings_Tooltip_HdrSplineKnee),
    QV_SLD(SettingsSection::Image, kDomImage, StringId::Settings_Label_HdrDesatThreshold, "image.hdr_desat_threshold", "HDR Desat Threshold", 0.f, 1.0f, 0.05f, 2u, "", hdr_desat_threshold, VisHdrOn, StringId::Settings_Tooltip_HdrDesatThreshold),
    QV_SLD(SettingsSection::Image, kDomImage, StringId::Settings_Label_HdrMaxDesat, "image.hdr_max_desat", "HDR Max Desaturation", 0.f, 1.0f, 0.05f, 2u, "", hdr_max_desat, VisHdrOn, StringId::Settings_Tooltip_HdrMaxDesat),
    QV_SEG(SettingsSection::Image, kDomImage, StringId::Settings_Label_GamutWarning, "image.gamut_warning_mode", "Gamut Warning", kGamutOpts, gamut_warning_mode, nullptr, StringId::Settings_Tooltip_GamutWarning),
    QV_HDR(SettingsSection::Image, StringId::Settings_Header_Ocr, "Text Recognition (OCR)"),
    QV_TOG(SettingsSection::Image, kDomImage, StringId::Settings_Label_DocumentSilentTextSelect, "image.document_silent_text_select", "Silent Document Text Select", document_silent_text_select, nullptr, StringId::Settings_Tooltip_DocumentSilentTextSelect),
    QV_TOG(SettingsSection::Image, kDomImage, StringId::Settings_Label_OcrAutoLiveText, "image.ocr_auto_live_text", "Auto Live Text", ocr_auto_live_text, nullptr, StringId::Settings_Tooltip_OcrAutoLiveText),

    // 5: Plugins & AI (Zero Cognitive Bloat)
    SettingControlDesc{SettingsSection::Plugins, qv::core::kDomPlugins, SettingControlKind::PluginList,
        StringId::Settings_Sec_Plugins, "plugins.list", "Installed Plugins",
        nullptr, 0u, 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, nullptr},
    SettingControlDesc{SettingsSection::Plugins, kDomGeneral, SettingControlKind::InfoCard,
        StringId::Settings_Label_PluginsEmptyTitle, "plugins.status", "No plugins installed",
        nullptr, 0u, 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Settings_Label_PluginsEmptyDesc, false, false, VisNoPlugins},
    QV_TOG(SettingsSection::Plugins, kDomGeneral, StringId::Settings_Label_AutoUpdatePlugins, "general.auto_update_plugins", "Auto-Update Plugins", auto_update_plugins, VisHasPlugins, StringId::Count),

    // 6: System & About
    QV_HDR(SettingsSection::System, StringId::Settings_Header_ConfigPortable, "Configuration Portability"),
    QV_ACT(SettingsSection::System, kDomGeneral, StringId::Settings_Action_ExportJson, "config.export", "Export Portable JSON", SettingsActionId::ExportConfig, StringId::Settings_Action_ExportJson, false, nullptr),
    QV_ACT(SettingsSection::System, kDomGeneral, StringId::Settings_Action_ImportJson, "config.import", "Import Portable JSON", SettingsActionId::ImportConfig, StringId::Settings_Action_ImportJson, false, nullptr),
    QV_ACT(SettingsSection::System, kDomGeneral, StringId::Settings_Label_Reset, "config.reset_all", "Reset All Settings", SettingsActionId::ResetAll, StringId::Settings_Action_Restore, true, nullptr),
    QV_HDR(SettingsSection::System, StringId::Settings_Header_System, "Updates"),
    QV_TOG(SettingsSection::System, kDomGeneral, StringId::Settings_Label_CheckUpdates, "general.check_updates", "Check Updates", check_updates, VisNotMsix, StringId::Count),
    QV_SEG(SettingsSection::System, kDomGeneral, StringId::Settings_Label_UpdateChannel, "general.update_channel", "Update Channel", kUpdateChanOpts, update_channel, VisNotMsixUpdateOn, StringId::Settings_Tooltip_PreRelease),
    QV_HDR(SettingsSection::System, StringId::Settings_Tab_About, "About"),
    SettingControlDesc{SettingsSection::System, kDomGeneral, SettingControlKind::InfoCard,
        StringId::Settings_Label_Version, "about.version", "QuickView v7.0 x64",
        nullptr, 0u, 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Settings_Text_License, false, false, nullptr},
    QV_ACT(SettingsSection::System, kDomGeneral, StringId::Settings_Link_Hotkeys, "about.docs", "Online Documentation", SettingsActionId::OpenDocs, StringId::Settings_Link_Hotkeys, false, nullptr),
    QV_ACT(SettingsSection::System, kDomGeneral, StringId::Settings_Link_GitHub, "about.github", "GitHub Repository", SettingsActionId::OpenGithub, StringId::Settings_Link_GitHub, false, nullptr),
};

} // namespace

std::span<const SettingOptionDesc> GetGestureCommandOptions() noexcept { return kGestureCmdOpts; }

std::string_view ResolveGestureActionLabel(Language lang, std::string_view action_key) noexcept {
    if (action_key.empty()) return {};
    std::string_view norm = action_key;
    if (!norm.starts_with("core.")) {
        for (const auto& opt : kGestureCmdOpts) {
            if (opt.value_key.size() == norm.size() + 5u && opt.value_key.starts_with("core.") &&
                opt.value_key.substr(5u) == norm) {
                return ResolveOptionLabel(lang, opt);
            }
        }
    }
    for (const auto& opt : kGestureCmdOpts) {
        if (opt.value_key == norm) return ResolveOptionLabel(lang, opt);
    }
    if (norm == "core.view.smart_zoom" || norm == "view.smart_zoom") return GetString(lang, StringId::Context_FitWindow);
    if (norm == "core.view.info" || norm == "view.info") return GetString(lang, StringId::Context_FullInfoPanel);
    return {};
}

std::string_view ResolveGestureActionIcon(std::string_view action_key) noexcept {
    const std::string_view k = action_key.starts_with("core.") ? action_key.substr(5u) : action_key;
    if (k == "nav.prev") return "nav.prev";
    if (k == "nav.next") return "nav.next";
    if (k == "nav.first") return "anim.step_prev";
    if (k == "nav.last") return "anim.step_next";
    if (k == "view.zoom_100") return "view.zoom_100";
    if (k == "view.fit" || k == "view.smart_zoom") return "view.fit";
    if (k == "transform.rotate_right") return "transform.rotate_right";
    if (k == "transform.rotate_left") return "transform.rotate_left";
    if (k == "transform.flip_h") return "transform.flip_h";
    if (k == "transform.flip_v") return "transform.flip_v";
    if (k == "view.gallery" || k == "view.filmstrip") return "view.gallery";
    if (k == "view.info" || k == "view.info_full" || k == "view.info_lite" || k == "sys.help") return "view.info";
    if (k == "view.minimap") return "view.minimap";
    if (k == "view.fullscreen") return "view.fullscreen";
    if (k == "view.always_on_top") return "view.pin";
    if (k == "file.open") return "file.open";
    if (k == "file.copy_path") return "file.copy";
    if (k == "file.delete") return "file.delete";
    if (k == "sys.settings") return "ui.settings";
    return {};
}

std::string_view ResolveGestureDirectionShortLabel(int32_t sector, uint32_t sector_count) noexcept {
    if (sector < 0) return {};
    static constexpr std::string_view kDir4[4] = {"\xE2\x86\x91", "\xE2\x86\x92", "\xE2\x86\x93", "\xE2\x86\x90"};
    static constexpr std::string_view kDir8[8] = {
        "\xE2\x86\x91", "\xE2\x86\x97", "\xE2\x86\x92", "\xE2\x86\x98",
        "\xE2\x86\x93", "\xE2\x86\x99", "\xE2\x86\x90", "\xE2\x86\x96"
    };
    if (sector_count == 8u && sector < 8) return kDir8[static_cast<size_t>(sector)];
    if (sector < 4) return kDir4[static_cast<size_t>(sector)];
    return {};
}

namespace settings_internal {
std::span<const SettingControlDesc> GetSettingsSchemaPartB() noexcept { return kSchemaPartB; }
} // namespace settings_internal

} // namespace qv::ui
