#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core {

inline constexpr uint32_t kConfigSchemaVersion  = 1u;
inline constexpr size_t   kMaxOrderedCommands   = 128u;
inline constexpr size_t   kToolbarModeCount     = 8u;
inline constexpr uint8_t  kMaxContextTopActions = 4u;
inline constexpr std::string_view kSeparatorCommandId = "core.toolbar.separator";
inline constexpr std::string_view kContextSeparatorId = "core.context.separator";

inline constexpr bool IsSeparatorCommandId(std::string_view id) noexcept {
    return id == kSeparatorCommandId || id == kContextSeparatorId;
}

// Domain bitmask for zero-allocation ConfigEpoch change notifications.
enum ConfigDomain : uint32_t {
    kDomNone      = 0u,
    kDomGeneral   = 1u << 0,
    kDomTheme     = 1u << 1,
    kDomGlass     = 1u << 2,
    kDomView      = 1u << 3,
    kDomInfoPanel = 1u << 4,
    kDomMinimap   = 1u << 5,
    kDomGallery   = 1u << 6,
    kDomControls  = 1u << 7,
    kDomImage     = 1u << 8,
    kDomPlugins   = 1u << 9,
    kDomLocal     = 1u << 10,
    kDomAll       = (1u << 11) - 1u,
    kDomUiTokens  = kDomTheme | kDomGlass,
    kDomToolbar   = kDomControls | kDomView
};
inline constexpr size_t kConfigDomainCount = 11u;

struct WindowGeometry {
    int32_t x = 100;
    int32_t y = 100;
    int32_t width = 1280;
    int32_t height = 800;
    bool    maximized = false;
    bool    fullscreen = false;

    bool operator==(const WindowGeometry&) const noexcept = default;
};

// String-keyed ordered command list for customizable Toolbar and ContextMenu layouts.
struct OrderedCommandList {
    std::vector<std::string> order{};  // Canonical "core.*" / "ext.<plugin_id>.*" / separator
    std::vector<std::string> hidden{}; // Canonical IDs hidden by user (no 64-item ceiling)

    bool   IsHidden(std::string_view cmd_id) const noexcept;
    size_t VisibleCount() const noexcept;
    void   NormalizePartition() noexcept; // Deduplicates (exempting separator), partitions visible before hidden
    bool   operator==(const OrderedCommandList&) const noexcept = default;
};

struct ToolbarLayoutConfig {
    std::array<OrderedCommandList, kToolbarModeCount> modes{};
    bool operator==(const ToolbarLayoutConfig&) const noexcept = default;
};

struct ContextMenuLayoutConfig {
    OrderedCommandList items{};
    uint8_t            top_count = kMaxContextTopActions;
    bool operator==(const ContextMenuLayoutConfig&) const noexcept = default;
};

struct MouseGestureRule {
    uint8_t     mod1 = 0;
    uint8_t     mod2 = 0;
    uint8_t     trigger = 0;
    std::string action_id{}; // Canonical "core.*" or "ext.<plugin_id>.*"
    bool operator==(const MouseGestureRule&) const noexcept = default;
};

struct HotkeyRule {
    std::string action_id{}; // Canonical "core.*" or "ext.<plugin_id>.*"
    uint16_t    vk = 0;
    uint8_t     modifiers = 0; // bit0=Ctrl, bit1=Shift, bit2=Alt, bit3=Win
    bool operator==(const HotkeyRule&) const noexcept = default;
};

struct PluginParamEntry {
    std::string key{};
    bool        is_string = false;
    float       num_val = 0.0f;
    std::string str_val{};
    bool operator==(const PluginParamEntry&) const noexcept = default;
};

struct PluginConfigEntry {
    std::string                   plugin_id{};
    bool                          enabled = true;
    std::string                   active_preset{};
    std::vector<PluginParamEntry> params{};
    bool operator==(const PluginConfigEntry&) const noexcept = default;
};

struct AppConfig {
    // Declarative scalar & string fields expanded from single-source schema.
#define QV_CFG_BOOL(field, group, key, def_val, scope, domain)             bool field = (def_val);
#define QV_CFG_INT(field, group, key, def_val, min_v, max_v, scope, domain)  int32_t field = (def_val);
#define QV_CFG_UINT(field, group, key, def_val, min_v, max_v, scope, domain) uint32_t field = (def_val);
#define QV_CFG_FLOAT(field, group, key, def_val, min_v, max_v, scope, domain) float field = (def_val);
#define QV_CFG_STR(field, group, key, def_val, scope, domain)              std::string field = (def_val);
#include "qv_core/config_fields.def"
#undef QV_CFG_BOOL
#undef QV_CFG_INT
#undef QV_CFG_UINT
#undef QV_CFG_FLOAT
#undef QV_CFG_STR

    // Runtime-only transition field kept for existing viewer_ui_bridge.cpp callers (not serialized).
    float glass_blur_radius = 18.0f;

    // Structured sub-configurations.
    WindowGeometry                window_geometry{};
    bool                          geometry_dirty = false;
    std::vector<std::string>      active_override_exts{}; // Local snapshot: latency-sensitive override exts
    ToolbarLayoutConfig           toolbar_layouts{};
    ContextMenuLayoutConfig       context_menu_layout{};
    std::vector<MouseGestureRule> mouse_gestures{};
    std::vector<HotkeyRule>       hotkey_rules{};
    std::array<std::string, 4>    gesture_wheel_actions4{};
    std::array<std::string, 8>    gesture_wheel_actions8{};
    std::vector<PluginConfigEntry> plugin_configs{};

    PluginConfigEntry&       FindOrAddPluginConfig(std::string_view plugin_id);
    const PluginConfigEntry* FindPluginConfig(std::string_view plugin_id) const noexcept;
    bool                     GetPluginParamNumber(std::string_view plugin_id, std::string_view key, float& out_val) const noexcept;
    void                     SetPluginParamNumber(std::string_view plugin_id, std::string_view key, float val);
    bool                     GetPluginParamString(std::string_view plugin_id, std::string_view key, std::string& out_val) const;
    void                     SetPluginParamString(std::string_view plugin_id, std::string_view key, std::string_view val);
};

class ConfigStore {
public:
    ConfigStore() noexcept;

    void ResetToDefaults() noexcept;

    // Enforces range clamps, MSIX/Portable invariants, and structured layout invariants.
    void EnforceInvariants() noexcept;

    // JSON persistence (yyjson, schema_version = 1). Dual-reads legacy ints & canonical strings.
    bool        LoadFromJsonBytes(std::span<const uint8_t> raw_bytes) noexcept;
    std::string SerializeToJsonUtf8() const;

    // Contract #1: When geometry_dirty == false, reads back disk local.window_geometry
    // so non-geometry saves never clobber another window/closing window's geometry.
    std::string SerializeMergedWithDiskJson(std::span<const uint8_t> disk_json_bytes) const;

    // Contract #2: Portable export/import strictly isolates Local fields & enforces MSIX/Portable invariants.
    std::string ExportPortableJsonUtf8() const;
    bool        ImportPortableJson(std::span<const uint8_t> imported_json_bytes) noexcept;

    // Contract #3: Benchmark mode strictly forbids writing config back to disk.
    void SetBenchMode(bool enabled) noexcept { bench_mode_ = enabled; }
    bool IsBenchMode() const noexcept { return bench_mode_; }
    bool CanSaveToDisk() const noexcept { return !bench_mode_; }

    // Monotonic epoch change notifications (zero std::function overhead).
    uint64_t Epoch() const noexcept { return epoch_; }
    uint32_t DomainEpoch(ConfigDomain domain) const noexcept;
    void     CommitMutation(uint32_t domain_mask) noexcept;

    template <typename Fn>
    void Mutate(uint32_t domain_mask, Fn&& fn) noexcept {
        fn(config_);
        CommitMutation(domain_mask);
    }

    static const std::array<std::string_view, 4>& DefaultGestureWheelActions4() noexcept;
    static const std::array<std::string_view, 8>& DefaultGestureWheelActions8() noexcept;

    AppConfig&       Config() noexcept { return config_; }
    const AppConfig& Config() const noexcept { return config_; }

private:
    static void ClampScalarFields(AppConfig& cfg) noexcept;
    static void ApplyDefaultsForStructuredFields(AppConfig& cfg) noexcept;

    AppConfig                                config_{};
    bool                                     bench_mode_ = false;
    uint64_t                                 epoch_ = 1u;
    std::array<uint32_t, kConfigDomainCount> domain_epochs_{};
};

} // namespace qv::core
