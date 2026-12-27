#pragma once
#include "qv_core/config_store.h"
#include "qv_ui/i18n_strings.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace qv::ui {

enum class SettingsSection : uint8_t {
    General    = 0,
    Appearance = 1,
    Overlays   = 2,
    Controls   = 3,
    Image      = 4,
    Plugins    = 5,
    System     = 6,
    Count      = 7
};

enum class SettingControlKind : uint8_t {
    Header            = 0,
    Toggle            = 1,
    Segmented         = 2,
    CycleDropdown     = 3,
    Slider            = 4,
    ActionButton      = 5,
    AccentSwatches    = 6,
    InfoCard          = 7,
    GlassTintSwatches = 8,
    CanvasBgSwatches  = 9,
    GestureWheelEditor = 10,
    HotkeyBind         = 11,
    MouseGestureList   = 12,
    PluginList         = 13
};

enum class SettingsActionId : uint8_t {
    None              = 0,
    ResetGestureWheel = 1,
    ExportConfig      = 2,
    ImportConfig      = 3,
    ResetAll          = 4,
    OpenDocs          = 5,
    OpenGithub        = 6,
    ResetHotkeys      = 7,
    OpenPluginsDir    = 8,
    RescanPlugins     = 9
};

struct SettingsSectionDesc {
    SettingsSection  id = SettingsSection::General;
    StringId         title_id = StringId::Settings_Sec_General;
    std::string_view icon_id{};
    std::string_view english_title{};
};

struct SettingOptionDesc {
    StringId         label_id = StringId::Count; // Count -> use literal_utf8
    std::string_view literal_utf8{};
    std::string_view value_key{};                // Optional canonical string value (e.g. BCP-47 or command key)
};

// Static declarative setting row descriptor (ZERO std::function, ZERO heap allocation).
struct SettingControlDesc {
    SettingsSection    section = SettingsSection::General;
    uint32_t           domain_mask = qv::core::kDomGeneral;
    SettingControlKind kind = SettingControlKind::Header;
    StringId           label_id = StringId::Count;
    std::string_view   json_key{};
    std::string_view   english_label{};

    const SettingOptionDesc* options = nullptr;
    uint8_t                  option_count = 0u;

    float            min_val = 0.0f;
    float            max_val = 1.0f;
    float            step_val = 0.05f;
    uint8_t          decimals = 2u;
    std::string_view unit_suffix{};

    SettingsActionId action_id = SettingsActionId::None;
    StringId         action_label_id = StringId::Count;
    bool             danger = false;
    bool             is_int_slider = false;

    bool (*visible_if)(const qv::core::AppConfig& cfg, uint32_t installed_plugins) noexcept = nullptr;
    bool (*is_modified)(const qv::core::AppConfig& cfg) noexcept = nullptr;
    void (*reset_default)(qv::core::AppConfig& cfg) noexcept = nullptr;

    bool (*get_bool)(const qv::core::AppConfig& cfg) noexcept = nullptr;
    void (*set_bool)(qv::core::AppConfig& cfg, bool v) noexcept = nullptr;
    int32_t (*get_int)(const qv::core::AppConfig& cfg) noexcept = nullptr;
    void (*set_int)(qv::core::AppConfig& cfg, int32_t v) noexcept = nullptr;
    float (*get_float)(const qv::core::AppConfig& cfg) noexcept = nullptr;
    void (*set_float)(qv::core::AppConfig& cfg, float v) noexcept = nullptr;

    StringId tooltip_id = StringId::Count;
};

struct AccentSwatch {
    float    r = 0.0f;
    float    g = 0.47f;
    float    b = 0.84f;
    uint32_t argb8 = 0xFF0078D7u;
};

std::span<const SettingsSectionDesc> GetSettingsSections() noexcept;
std::span<const SettingControlDesc>  GetSettingsSchema() noexcept;
std::span<const AccentSwatch>        GetAccentSwatches() noexcept;
std::span<const AccentSwatch>        GetGlassTintSwatches() noexcept;
std::span<const AccentSwatch>        GetCanvasBgSwatches() noexcept;
std::span<const SettingOptionDesc>   GetGestureCommandOptions() noexcept;
std::string_view ResolveGestureActionLabel(Language lang, std::string_view action_key) noexcept;
std::string_view ResolveGestureActionIcon(std::string_view action_key) noexcept;
std::string_view ResolveGestureDirectionShortLabel(int32_t sector, uint32_t sector_count) noexcept;

const SettingsSectionDesc& GetSettingsSectionDesc(SettingsSection sec) noexcept;
std::string_view ResolveOptionLabel(Language lang, const SettingOptionDesc& opt) noexcept;

// Pure C++23 default AppConfig snapshot matching ConfigStore defaults.
const qv::core::AppConfig& DefaultSettingsConfig() noexcept;

// Pure C++23 UTF-8 case-folding (ASCII + Latin-1 + Cyrillic; zero <locale>/<regex>).
uint32_t FoldSettingsCodepoint(uint32_t cp) noexcept;

// 8-language 4-channel live search matcher:
//   (1) active language control label + option labels
//   (2) active language section title
//   (3) canonical English label
//   (4) canonical JSON config key (e.g. "glass.refraction")
bool MatchesSettingsSearch(const SettingControlDesc& desc,
                           Language active_lang,
                           std::string_view query_utf8) noexcept;

// Returns true when row should be visible under the current config & installed plugin count.
bool IsSettingVisible(const SettingControlDesc& desc,
                      const qv::core::AppConfig& cfg,
                      uint32_t installed_plugins) noexcept;

} // namespace qv::ui
