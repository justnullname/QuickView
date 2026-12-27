#include "qv_core/config_store.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/mouse_gesture_table.h"
#include <algorithm>
#include <cmath>

namespace qv::core {

namespace {

bool ContainsKey(const std::vector<std::string>& vec, std::string_view key) noexcept {
    for (const auto& s : vec) {
        if (s == key) return true;
    }
    return false;
}

} // namespace

PluginConfigEntry& AppConfig::FindOrAddPluginConfig(std::string_view plugin_id) {
    for (auto& pc : plugin_configs) {
        if (pc.plugin_id == plugin_id) return pc;
    }
    plugin_configs.push_back(PluginConfigEntry{std::string(plugin_id), true, {}});
    return plugin_configs.back();
}

const PluginConfigEntry* AppConfig::FindPluginConfig(std::string_view plugin_id) const noexcept {
    for (const auto& pc : plugin_configs) {
        if (pc.plugin_id == plugin_id) return &pc;
    }
    return nullptr;
}

bool AppConfig::GetPluginParamNumber(std::string_view plugin_id, std::string_view key, float& out_val) const noexcept {
    const auto* pc = FindPluginConfig(plugin_id);
    if (!pc) return false;
    for (const auto& pr : pc->params) {
        if (pr.key == key && !pr.is_string) { out_val = pr.num_val; return true; }
    }
    return false;
}

void AppConfig::SetPluginParamNumber(std::string_view plugin_id, std::string_view key, float val) {
    auto& pc = FindOrAddPluginConfig(plugin_id);
    for (auto& pr : pc.params) {
        if (pr.key == key) { pr.is_string = false; pr.num_val = val; pr.str_val.clear(); return; }
    }
    pc.params.push_back(PluginParamEntry{std::string(key), false, val, {}});
}

bool AppConfig::GetPluginParamString(std::string_view plugin_id, std::string_view key, std::string& out_val) const {
    const auto* pc = FindPluginConfig(plugin_id);
    if (!pc) return false;
    for (const auto& pr : pc->params) {
        if (pr.key == key && pr.is_string) { out_val = pr.str_val; return true; }
    }
    return false;
}

void AppConfig::SetPluginParamString(std::string_view plugin_id, std::string_view key, std::string_view val) {
    auto& pc = FindOrAddPluginConfig(plugin_id);
    for (auto& pr : pc.params) {
        if (pr.key == key) { pr.is_string = true; pr.num_val = 0.0f; pr.str_val.assign(val); return; }
    }
    pc.params.push_back(PluginParamEntry{std::string(key), true, 0.0f, std::string(val)});
}

bool OrderedCommandList::IsHidden(std::string_view cmd_id) const noexcept {
    if (cmd_id.empty() || IsSeparatorCommandId(cmd_id)) return false;
    return ContainsKey(hidden, cmd_id);
}

size_t OrderedCommandList::VisibleCount() const noexcept {
    size_t n = 0u;
    const size_t c = (std::min)(order.size(), kMaxOrderedCommands);
    for (size_t i = 0u; i < c; ++i) {
        if (!order[i].empty() && !IsHidden(order[i])) {
            ++n;
        }
    }
    return n;
}

void OrderedCommandList::NormalizePartition() noexcept {
    // 1) Deduplicate hidden list and strip empty / separator entries.
    std::vector<std::string> clean_hidden;
    clean_hidden.reserve((std::min)(hidden.size(), kMaxOrderedCommands));
    for (auto& h : hidden) {
        if (clean_hidden.size() >= kMaxOrderedCommands) break;
        if (h.empty() || IsSeparatorCommandId(h) || ContainsKey(clean_hidden, h)) continue;
        clean_hidden.push_back(std::move(h));
    }
    hidden = std::move(clean_hidden);

    // 2) Partition order into visible before hidden.
    //    Deduplicate non-separator IDs; exempt toolbar/context separators from deduplication
    //    while collapsing leading, consecutive, and trailing separators.
    std::vector<std::string> visible;
    std::vector<std::string> hidden_part;
    visible.reserve((std::min)(order.size(), kMaxOrderedCommands));
    hidden_part.reserve((std::min)(hidden.size(), kMaxOrderedCommands));

    for (auto& id : order) {
        if (visible.size() + hidden_part.size() >= kMaxOrderedCommands) break;
        if (id.empty()) continue;
        if (IsSeparatorCommandId(id)) {
            if (!visible.empty() && !IsSeparatorCommandId(visible.back())) {
                visible.push_back(std::move(id));
            }
            continue;
        }
        if (ContainsKey(visible, id) || ContainsKey(hidden_part, id)) continue;
        if (IsHidden(id)) {
            hidden_part.push_back(std::move(id));
        } else {
            visible.push_back(std::move(id));
        }
    }

    while (!visible.empty() && IsSeparatorCommandId(visible.back())) {
        visible.pop_back();
    }

    order.clear();
    order.reserve(visible.size() + hidden_part.size());
    for (auto& v : visible) order.push_back(std::move(v));
    for (auto& h : hidden_part) order.push_back(std::move(h));
}

ConfigStore::ConfigStore() noexcept {
    domain_epochs_.fill(1u);
    ApplyDefaultsForStructuredFields(config_);
    EnforceInvariants();
}

const std::array<std::string_view, 4>& ConfigStore::DefaultGestureWheelActions4() noexcept {
    static constexpr std::array<std::string_view, 4> kDefaults4 = {
        "core.view.fullscreen", // Up
        "core.nav.next",        // Right
        "core.view.gallery",    // Down
        "core.nav.prev"         // Left
    };
    return kDefaults4;
}

const std::array<std::string_view, 8>& ConfigStore::DefaultGestureWheelActions8() noexcept {
    static constexpr std::array<std::string_view, 8> kDefaults8 = {
        "core.view.fullscreen",           // Up
        "core.transform.rotate_right",    // Up-Right
        "core.nav.next",                  // Right
        "core.view.zoom_100",             // Down-Right
        "core.view.gallery",              // Down
        "core.view.fit",                  // Down-Left
        "core.nav.prev",                  // Left
        "core.transform.rotate_left"      // Up-Left
    };
    return kDefaults8;
}

void ConfigStore::ApplyDefaultsForStructuredFields(AppConfig& cfg) noexcept {
    cfg.window_geometry = WindowGeometry{};
    cfg.geometry_dirty = false;
    cfg.toolbar_layouts = ToolbarLayoutConfig{};
    cfg.context_menu_layout = ContextMenuLayoutConfig{};
    PopulateMouseGesturePreset(MouseGesturePreset::Default, cfg.mouse_gestures);
    PopulateDefaultHotkeyRules(cfg.hotkey_rules);
    const auto& d4 = DefaultGestureWheelActions4();
    const auto& d8 = DefaultGestureWheelActions8();
    for (size_t i = 0; i < 4u; ++i) cfg.gesture_wheel_actions4[i].assign(d4[i]);
    for (size_t i = 0; i < 8u; ++i) cfg.gesture_wheel_actions8[i].assign(d8[i]);
}

void ConfigStore::ResetToDefaults() noexcept {
    config_ = AppConfig{};
    ApplyDefaultsForStructuredFields(config_);
    CommitMutation(kDomAll);
}

void ConfigStore::ClampScalarFields(AppConfig& cfg) noexcept {
#define QV_CFG_BOOL(field, group, key, def_val, scope, domain)
#define QV_CFG_STR(field, group, key, def_val, scope, domain)
#define QV_CFG_INT(field, group, key, def_val, min_v, max_v, scope, domain) \
    cfg.field = std::clamp<int32_t>(cfg.field, (min_v), (max_v));
#define QV_CFG_UINT(field, group, key, def_val, min_v, max_v, scope, domain) \
    cfg.field = std::clamp<uint32_t>(cfg.field, (min_v), (max_v));
#define QV_CFG_FLOAT(field, group, key, def_val, min_v, max_v, scope, domain) \
    if (!std::isfinite(cfg.field)) {                                          \
        cfg.field = (def_val);                                                \
    } else {                                                                  \
        cfg.field = std::clamp<float>(cfg.field, (min_v), (max_v));           \
    }
#include "qv_core/config_fields.def"
#undef QV_CFG_BOOL
#undef QV_CFG_INT
#undef QV_CFG_UINT
#undef QV_CFG_FLOAT
#undef QV_CFG_STR
}

void ConfigStore::EnforceInvariants() noexcept {
    ClampScalarFields(config_);

    // Gallery backdrop opacity: (0, 10) collapses to 0 (follow global).
    if (config_.gallery_backdrop_opacity > 0.0f && config_.gallery_backdrop_opacity < 10.0f) {
        config_.gallery_backdrop_opacity = 0.0f;
    }
    // Gallery thumbnail size: 0 = Auto, otherwise 80..300.
    if (config_.gallery_thumbnail_size > 0 && config_.gallery_thumbnail_size < 80) {
        config_.gallery_thumbnail_size = 80;
    }
    // Empty language falls back to "auto".
    if (config_.language_bcp47.empty()) {
        config_.language_bcp47 = "auto";
    }

    // Window geometry positive & upper bounds.
    if (config_.window_geometry.width < 100) config_.window_geometry.width = 1280;
    if (config_.window_geometry.height < 100) config_.window_geometry.height = 800;
    if (config_.window_geometry.width > 16384) config_.window_geometry.width = 16384;
    if (config_.window_geometry.height > 16384) config_.window_geometry.height = 16384;

    // Structured layout invariants.
    EnsureMouseGesturesPopulated(config_.mouse_gestures);
    EnsureHotkeyRulesPopulated(config_.hotkey_rules);
    for (auto& m : config_.toolbar_layouts.modes) {
        m.NormalizePartition();
    }
    config_.context_menu_layout.items.NormalizePartition();
    if (config_.context_menu_layout.top_count > kMaxContextTopActions) {
        config_.context_menu_layout.top_count = kMaxContextTopActions;
    }

    // Contract #2: MSIX & Portable install-form invariants.
    if (config_.msix_packaged) {
        config_.portable_mode = false;
        config_.check_updates = false;
    }
    if (config_.portable_mode) {
        config_.file_assoc_auto_repair = false;
    }
}

uint32_t ConfigStore::DomainEpoch(ConfigDomain domain) const noexcept {
    const uint32_t mask = static_cast<uint32_t>(domain);
    if (mask == 0u) return 0u;
    uint32_t sum_ep = 0u;
    for (size_t i = 0; i < kConfigDomainCount; ++i) {
        if ((mask & (1u << i)) != 0u) {
            sum_ep += domain_epochs_[i];
        }
    }
    return sum_ep;
}

void ConfigStore::CommitMutation(uint32_t domain_mask) noexcept {
    EnforceInvariants();
    if (domain_mask == kDomNone) return;
    ++epoch_;
    for (size_t i = 0; i < kConfigDomainCount; ++i) {
        if ((domain_mask & (1u << i)) != 0u) {
            ++domain_epochs_[i];
        }
    }
}

} // namespace qv::core
