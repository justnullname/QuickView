#include "settings_schema_internal.h"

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
bool VisGesture4(const AppConfig& c, uint32_t) noexcept { return c.gesture_wheel_mode == 0; }
bool VisGesture8(const AppConfig& c, uint32_t) noexcept { return c.gesture_wheel_mode == 1; }
bool VisHdrOn(const AppConfig& c, uint32_t) noexcept { return c.hdr_enabled; }
bool VisHasPlugins(const AppConfig&, uint32_t n) noexcept { return n > 0u; }
bool VisNoPlugins(const AppConfig&, uint32_t n) noexcept { return n == 0u; }
bool VisNotMsix(const AppConfig& c, uint32_t) noexcept { return !c.msix_packaged; }
bool VisNotMsixUpdateOn(const AppConfig& c, uint32_t) noexcept { return !c.msix_packaged && c.check_updates; }

int32_t FindGestureCmdIdx(std::string_view key) noexcept {
    for (size_t i = 0; i < std::size(kGestureCmdOpts); ++i) {
        if (kGestureCmdOpts[i].value_key == key) return static_cast<int32_t>(i);
    }
    return 0;
}
std::string_view GestureCmdKey(int32_t idx) noexcept {
    const int32_t clamped = std::clamp<int32_t>(idx, 0, static_cast<int32_t>(std::size(kGestureCmdOpts) - 1u));
    return kGestureCmdOpts[static_cast<size_t>(clamped)].value_key;
}

#define QV_G4(lid, en, idx) \
    SettingControlDesc{SettingsSection::Controls, kDomControls, SettingControlKind::CycleDropdown, lid, \
        "controls.gesture_wheel_actions4", en, kGestureCmdOpts, static_cast<uint8_t>(std::size(kGestureCmdOpts)), \
        0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, VisGesture4, \
        [](const AppConfig& c) noexcept { return c.gesture_wheel_actions4[idx] != DefaultSettingsConfig().gesture_wheel_actions4[idx]; }, \
        [](AppConfig& c) noexcept { c.gesture_wheel_actions4[idx] = DefaultSettingsConfig().gesture_wheel_actions4[idx]; }, \
        nullptr, nullptr, \
        [](const AppConfig& c) noexcept { return FindGestureCmdIdx(c.gesture_wheel_actions4[idx]); }, \
        [](AppConfig& c, int32_t v) noexcept { c.gesture_wheel_actions4[idx].assign(GestureCmdKey(v)); }}

#define QV_G8(lid, en, idx) \
    SettingControlDesc{SettingsSection::Controls, kDomControls, SettingControlKind::CycleDropdown, lid, \
        "controls.gesture_wheel_actions8", en, kGestureCmdOpts, static_cast<uint8_t>(std::size(kGestureCmdOpts)), \
        0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, VisGesture8, \
        [](const AppConfig& c) noexcept { return c.gesture_wheel_actions8[idx] != DefaultSettingsConfig().gesture_wheel_actions8[idx]; }, \
        [](AppConfig& c) noexcept { c.gesture_wheel_actions8[idx] = DefaultSettingsConfig().gesture_wheel_actions8[idx]; }, \
        nullptr, nullptr, \
        [](const AppConfig& c) noexcept { return FindGestureCmdIdx(c.gesture_wheel_actions8[idx]); }, \
        [](AppConfig& c, int32_t v) noexcept { c.gesture_wheel_actions8[idx].assign(GestureCmdKey(v)); }}

// ---- Schema Part B (Sections 3-6; zero hollow switches) ----
const SettingControlDesc kSchemaPartB[] = {
    // 3: Controls & Shortcuts
    QV_HDR(SettingsSection::Controls, StringId::Settings_Header_Mouse, "Zoom & Pan"),
    QV_TOG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_WheelZoomMode, "controls.wheel_zoom_mode", "Wheel Zoom Mode", wheel_zoom_mode, nullptr, StringId::Count),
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
    QV_HDR(SettingsSection::Controls, StringId::Settings_Group_GestureWheel, "Radial Gesture Wheel"),
    QV_SEG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_GestureWheelMode, "controls.gesture_wheel_mode", "Gesture Wheel Sectors", kGestureModeOpts, gesture_wheel_mode, nullptr, StringId::Count),
    QV_SEG(SettingsSection::Controls, kDomControls, StringId::Settings_Label_GestureTriggerMode, "controls.gesture_wheel_trigger_mode", "Gesture Trigger Mode", kGestureTrigOpts, gesture_wheel_trigger_mode, nullptr, StringId::Count),
    QV_G4(StringId::Settings_Label_GestureDir_U, "Gesture Up", 0),
    QV_G4(StringId::Settings_Label_GestureDir_R, "Gesture Right", 1),
    QV_G4(StringId::Settings_Label_GestureDir_D, "Gesture Down", 2),
    QV_G4(StringId::Settings_Label_GestureDir_L, "Gesture Left", 3),
    QV_G8(StringId::Settings_Label_GestureDir_U, "Gesture Up", 0),
    QV_G8(StringId::Settings_Label_GestureDir_UR, "Gesture Up-Right", 1),
    QV_G8(StringId::Settings_Label_GestureDir_R, "Gesture Right", 2),
    QV_G8(StringId::Settings_Label_GestureDir_DR, "Gesture Down-Right", 3),
    QV_G8(StringId::Settings_Label_GestureDir_D, "Gesture Down", 4),
    QV_G8(StringId::Settings_Label_GestureDir_DL, "Gesture Down-Left", 5),
    QV_G8(StringId::Settings_Label_GestureDir_L, "Gesture Left", 6),
    QV_G8(StringId::Settings_Label_GestureDir_UL, "Gesture Up-Left", 7),
    QV_ACT(SettingsSection::Controls, kDomControls, StringId::Settings_Gesture_Reset, "controls.gesture_wheel_reset", "Reset Wheel Defaults", SettingsActionId::ResetGestureWheel, StringId::Settings_Action_Restore, false, nullptr),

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

    // 5: Plugins & AI (Zero Cognitive Bloat)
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

namespace settings_internal {
std::span<const SettingControlDesc> GetSettingsSchemaPartB() noexcept { return kSchemaPartB; }
} // namespace settings_internal

} // namespace qv::ui
