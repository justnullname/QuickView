#include "qv_ui/toolbar_view.h"
#include <algorithm>

namespace qv::ui {

std::string_view ResolveToolbarTooltip(Language lang,
                                       std::string_view command_key,
                                       bool pinned,
                                       bool anim_playing,
                                       std::string_view fallback) noexcept {
    if (command_key == "nav.prev")               return GetString(lang, StringId::Toolbar_Tooltip_Prev);
    if (command_key == "nav.next")               return GetString(lang, StringId::Toolbar_Tooltip_Next);
    if (command_key == "transform.rotate_left")  return GetString(lang, StringId::Toolbar_Tooltip_RotateL);
    if (command_key == "transform.rotate_right") return GetString(lang, StringId::Toolbar_Tooltip_RotateR);
    if (command_key == "transform.flip_h")       return GetString(lang, StringId::Toolbar_Tooltip_FlipH);
    if (command_key == "view.zoom_100")          return GetString(lang, StringId::Context_ActualSize);
    if (command_key == "view.fit")               return GetString(lang, StringId::Context_FitWindow);
    if (command_key == "view.gallery")           return GetString(lang, StringId::Toolbar_Tooltip_Gallery);
    if (command_key == "view.info")              return GetString(lang, StringId::Toolbar_Tooltip_Info);
    if (command_key == "view.minimap")           return GetString(lang, StringId::Settings_Label_ShowNavigator);
    if (command_key == "toolbar.pin") {
        return GetString(lang, pinned ? StringId::Toolbar_Tooltip_Unpin : StringId::Toolbar_Tooltip_Pin);
    }
    if (command_key == "anim.toggle_play") {
        return GetString(lang, anim_playing ? StringId::Toolbar_Tooltip_AnimPause : StringId::Toolbar_Tooltip_AnimPlay);
    }
    if (command_key == "anim.step_prev")         return GetString(lang, StringId::Toolbar_Tooltip_AnimPrev);
    if (command_key == "anim.step_next")         return GetString(lang, StringId::Toolbar_Tooltip_AnimNext);
    if (command_key == "anim.speed_toggle")      return GetString(lang, StringId::Toolbar_Tooltip_AnimSpeed);
    return fallback;
}

ToolbarLayoutConfig::ToolbarLayoutConfig() {
    InitDefaults();
}

void ToolbarLayoutConfig::InitDefaults() {
    standard_defaults_ = {
        {"nav.prev",               "nav.prev",               "", "", true, true,  100, false},
        {"nav.next",               "nav.next",               "", "", true, true,  100, false},
        {"transform.rotate_left",  "transform.rotate_left",  "", "", true, false, 80,  false},
        {"transform.rotate_right", "transform.rotate_right", "", "", true, false, 80,  false},
        {"transform.flip_h",       "transform.flip_h",       "", "", true, false, 70,  false},
        {"view.zoom_100",          "view.zoom_100",          "", "", true, false, 85,  false},
        {"view.fit",               "view.fit",               "", "", true, false, 85,  false},
        {"view.gallery",           "view.gallery",           "", "", true, false, 45,  false},
        {"view.info",              "view.info",              "", "", true, false, 55,  false},
        {"view.minimap",           "view.minimap",           "", "", true, false, 40,  false},
        {"toolbar.pin",            "view.pin",               "", "", true, true,  95,  false},
    };

    animated_defaults_ = {
        {"nav.prev",         "nav.prev",        "",     "", true, false, 60,  false},
        {"anim.step_prev",   "anim.step_prev",  "",     "", true, false, 80,  false},
        {"anim.toggle_play", "anim.pause",      "",     "", true, true,  100, false},
        {"anim.step_next",   "anim.step_next",  "",     "", true, false, 80,  false},
        {"anim.speed_toggle","anim.speed",      "1.0x", "", true, false, 75,  false},
        {"nav.next",         "nav.next",        "",     "", true, false, 60,  false},
        {"toolbar.pin",      "view.pin",        "",     "", true, true,  95,  false},
    };

    standard_items_ = standard_defaults_;
    animated_items_ = animated_defaults_;
}

void ToolbarLayoutConfig::ApplyOrderedListToMode(const std::vector<ToolbarItemConfig>& defaults,
                                                 const qv::core::OrderedItemList& list,
                                                 std::vector<ToolbarItemConfig>& out_items) {
    if (list.count == 0u) {
        out_items = defaults;
        return;
    }

    std::vector<ToolbarItemConfig> rebuilt;
    rebuilt.reserve(defaults.size() + 4u);
    std::vector<uint8_t> placed(defaults.size(), 0u);
    const uint8_t n = std::min<uint8_t>(list.count, qv::core::kMaxOrderedItems);

    for (uint8_t i = 0u; i < n; ++i) {
        const uint8_t id = list.order[i];
        if (id == kToolbarSeparatorItemId) {
            if (!rebuilt.empty() && !rebuilt.back().is_separator) {
                ToolbarItemConfig sep{};
                sep.command_key = "toolbar.separator";
                sep.visible = true;
                sep.required = false;
                sep.priority = 30;
                sep.is_separator = true;
                rebuilt.push_back(std::move(sep));
            }
            continue;
        }
        if (id >= defaults.size() || placed[id] != 0u) continue;
        placed[id] = 1u;
        ToolbarItemConfig item = defaults[id];
        if (list.IsHidden(id) && !item.required) {
            item.visible = false;
        }
        rebuilt.push_back(std::move(item));
    }

    // Ensure all required items remain present even if omitted from a custom list.
    for (size_t id = 0u; id < defaults.size(); ++id) {
        if (placed[id] == 0u && defaults[id].required) {
            rebuilt.push_back(defaults[id]);
        }
    }

    // Trim trailing separator if any.
    while (!rebuilt.empty() && rebuilt.back().is_separator) {
        rebuilt.pop_back();
    }
    if (!rebuilt.empty()) {
        out_items = std::move(rebuilt);
    } else {
        out_items = defaults;
    }
}

void ToolbarLayoutConfig::ApplyConfigLayout(const qv::core::ToolbarLayoutConfig& cfg_layouts) {
    ApplyOrderedListToMode(standard_defaults_, cfg_layouts.modes[0], standard_items_);
    ApplyOrderedListToMode(animated_defaults_, cfg_layouts.modes[1], animated_items_);
    for (const auto& p : plugin_standard_items_) {
        standard_items_.push_back(p);
    }
    for (const auto& p : plugin_animated_items_) {
        animated_items_.push_back(p);
    }
}

const std::vector<ToolbarItemConfig>& ToolbarLayoutConfig::Items(ToolbarMode mode) const noexcept {
    return (mode == ToolbarMode::Animated) ? animated_items_ : standard_items_;
}

std::vector<ToolbarItemConfig>& ToolbarLayoutConfig::MutableItems(ToolbarMode mode) noexcept {
    return (mode == ToolbarMode::Animated) ? animated_items_ : standard_items_;
}

bool ToolbarLayoutConfig::SetItemVisible(ToolbarMode mode, std::string_view command_key, bool visible) noexcept {
    auto& items = MutableItems(mode);
    for (auto& it : items) {
        if (it.command_key == command_key) {
            if (!visible && it.required) {
                return false; // Required buttons cannot be hidden
            }
            it.visible = visible;
            return true;
        }
    }
    return false;
}

bool ToolbarLayoutConfig::MoveItem(ToolbarMode mode, size_t from_index, size_t to_index) noexcept {
    auto& items = MutableItems(mode);
    if (from_index >= items.size() || to_index >= items.size()) return false;
    if (from_index == to_index) return true;
    ToolbarItemConfig moved = std::move(items[from_index]);
    items.erase(items.begin() + static_cast<ptrdiff_t>(from_index));
    items.insert(items.begin() + static_cast<ptrdiff_t>(to_index), std::move(moved));
    return true;
}

bool ToolbarLayoutConfig::AppendItem(ToolbarMode mode, ToolbarItemConfig item) {
    if (item.command_key.empty()) return false;
    auto& items = MutableItems(mode);
    for (const auto& existing : items) {
        if (existing.command_key == item.command_key) return false;
    }
    auto& plugins = (mode == ToolbarMode::Animated) ? plugin_animated_items_ : plugin_standard_items_;
    plugins.push_back(item);
    items.push_back(std::move(item));
    return true;
}

} // namespace qv::ui
