#include "qv_ui/toolbar_view.h"
#include <algorithm>

namespace qv::ui {

namespace {

std::string_view StripCorePrefix(std::string_view key) noexcept {
    return key.starts_with(qv::core::kCoreCommandPrefix)
               ? key.substr(qv::core::kCoreCommandPrefix.size())
               : key;
}

bool CommandKeysMatch(std::string_view a, std::string_view b) noexcept {
    if (a == b) return true;
    return !a.starts_with(qv::core::kExtCommandPrefix) &&
           !b.starts_with(qv::core::kExtCommandPrefix) &&
           StripCorePrefix(a) == StripCorePrefix(b);
}

bool IsHiddenInList(const qv::core::OrderedCommandList& list, std::string_view key) noexcept {
    if (list.IsHidden(key)) return true;
    for (const auto& h : list.hidden) if (CommandKeysMatch(h, key)) return true;
    return false;
}

} // namespace

std::string_view ResolveToolbarTooltip(Language lang,
                                       std::string_view command_key,
                                       bool pinned,
                                       bool anim_playing,
                                       std::string_view fallback) noexcept {
    const std::string_view k = StripCorePrefix(command_key);
    if (k == "nav.prev")               return GetString(lang, StringId::Toolbar_Tooltip_Prev);
    if (k == "nav.next")               return GetString(lang, StringId::Toolbar_Tooltip_Next);
    if (k == "transform.rotate_left")  return GetString(lang, StringId::Toolbar_Tooltip_RotateL);
    if (k == "transform.rotate_right") return GetString(lang, StringId::Toolbar_Tooltip_RotateR);
    if (k == "transform.flip_h")       return GetString(lang, StringId::Toolbar_Tooltip_FlipH);
    if (k == "view.lock_window")       return GetString(lang, StringId::Toolbar_Tooltip_Lock);
    if (k == "view.book_mode")         return GetString(lang, StringId::Toolbar_Tooltip_BookModeOn);
    if (k == "view.zoom_100")          return GetString(lang, StringId::Context_ActualSize);
    if (k == "view.fit")               return GetString(lang, StringId::Context_FitWindow);
    if (k == "view.gallery")           return GetString(lang, StringId::Toolbar_Tooltip_Gallery);
    if (k == "view.info")              return GetString(lang, StringId::Toolbar_Tooltip_Info);
    if (k == "tools.ocr")              return GetString(lang, StringId::Toolbar_Tooltip_Ocr);
    if (k == "image.raw_toggle")       return GetString(lang, StringId::Toolbar_Tooltip_RawFull);
    if (k == "image.gamut_warning")    return GetString(lang, StringId::Toolbar_Tooltip_GamutWarning);
    if (k == "ocr.copy")               return GetString(lang, StringId::Toolbar_Tooltip_OcrCopy);
    if (k == "ocr.select_all")         return GetString(lang, StringId::Toolbar_Tooltip_OcrSelectAll);
    if (k == "ocr.fallback")           return GetString(lang, StringId::Toolbar_Tooltip_OcrFallback);
    if (k == "ocr.exit")               return GetString(lang, StringId::Toolbar_Tooltip_OcrExit);
    if (k == "compare.exit")           return GetString(lang, StringId::Toolbar_Tooltip_CompareExit);
    if (k == "view.minimap")           return GetString(lang, StringId::Settings_Label_ShowNavigator);
    if (k == "toolbar.pin")            return GetString(lang, pinned ? StringId::Toolbar_Tooltip_Unpin : StringId::Toolbar_Tooltip_Pin);
    if (k == "anim.toggle_play")       return GetString(lang, anim_playing ? StringId::Toolbar_Tooltip_AnimPause : StringId::Toolbar_Tooltip_AnimPlay);
    if (k == "anim.step_prev")         return GetString(lang, StringId::Toolbar_Tooltip_AnimPrev);
    if (k == "anim.step_next")         return GetString(lang, StringId::Toolbar_Tooltip_AnimNext);
    if (k == "anim.speed_toggle")      return GetString(lang, StringId::Toolbar_Tooltip_AnimSpeed);
    return fallback;
}

ToolbarLayoutConfig::ToolbarLayoutConfig() { InitDefaults(); }

void ToolbarLayoutConfig::InitDefaults() {
    auto make_sep = []() -> ToolbarItemConfig {
        return {std::string(kToolbarSeparatorCommandKey), "", "", "", true, false, 30, true};
    };
    standard_defaults_ = {
        {"core.nav.prev",               "nav.prev",               "", "", true, true,  100, false},
        {"core.nav.next",               "nav.next",               "", "", true, true,  100, false},
        make_sep(),
        {"core.transform.rotate_left",  "transform.rotate_left",  "", "", true, false, 80,  false},
        {"core.transform.rotate_right", "transform.rotate_right", "", "", true, false, 80,  false},
        {"core.transform.flip_h",       "transform.flip_h",       "", "", true, false, 70,  false},
        {"core.view.lock_window",       "view.lock_window",       "", "", true, false, 65,  false},
        {"core.view.book_mode",         "view.book_mode",         "", "", true, false, 60,  false},
        make_sep(),
        {"core.view.zoom_100",          "view.zoom_100",          "", "", true, false, 85,  false},
        {"core.view.fit",               "view.fit",               "", "", true, false, 85,  false},
        make_sep(),
        {"core.view.gallery",           "view.gallery",           "", "", true, false, 45,  false},
        {"core.view.info",              "view.info",              "", "", true, false, 55,  false},
        {"core.tools.ocr",              "tool.ocr",               "", "", true, false, 50,  false},
        {"core.image.raw_toggle",       "image.raw_toggle",       "", "", true, false, 62,  false},
        {"core.image.gamut_warning",    "ui.warning",             "", "", true, false, 42,  false},
        make_sep(),
        {"core.view.minimap",           "view.minimap",           "", "", true, false, 40,  false},
        {"core.toolbar.pin",            "view.pin",               "", "", true, true,  95,  false},
    };
    animated_defaults_ = {
        {"core.nav.prev",         "nav.prev",        "",     "", true, false, 60,  false},
        {"core.anim.step_prev",   "anim.step_prev",  "",     "", true, false, 80,  false},
        {"core.anim.toggle_play", "anim.pause",      "",     "", true, true,  100, false},
        {"core.anim.step_next",   "anim.step_next",  "",     "", true, false, 80,  false},
        {"core.anim.speed_toggle","anim.speed",      "1.0x", "", true, false, 75,  false},
        {"core.nav.next",         "nav.next",        "",     "", true, false, 60,  false},
        {"core.toolbar.pin",      "view.pin",        "",     "", true, true,  95,  false},
    };
    ocr_defaults_ = {
        {"core.ocr.copy",       "tool.copy_text",  "", "", true, false, 90,  false},
        {"core.ocr.select_all", "tool.select_all", "", "", true, false, 85,  false},
        {"core.ocr.fallback",   "tool.ocr",        "", "", true, false, 75,  false},
        {"core.ocr.exit",       "ui.exit",         "", "", true, true,  100, false},
        {"core.toolbar.pin",    "view.pin",        "", "", true, true,  95,  false},
    };
    compare_defaults_ = {
        {"core.view.info",      "view.info",       "", "", true, false, 70,  false},
        {"core.compare.exit",   "ui.exit",         "", "", true, true,  100, false},
        {"core.toolbar.pin",    "view.pin",        "", "", true, true,  95,  false},
    };
    standard_items_ = standard_defaults_;
    animated_items_ = animated_defaults_;
    ocr_items_ = ocr_defaults_;
    compare_items_ = compare_defaults_;
    last_cmd_bus_ = nullptr;
    last_cmd_bus_revision_ = 0u;
}

void ToolbarLayoutConfig::ApplyOrderedListToMode(const std::vector<ToolbarItemConfig>& defaults,
                                                 const std::vector<ToolbarItemConfig>& plugin_items,
                                                 const qv::core::OrderedCommandList& list,
                                                 std::vector<ToolbarItemConfig>& out_items) {
    // Merge built-in defaults and plugin items into one key-indexed pool.
    std::vector<ToolbarItemConfig> pool;
    pool.reserve(defaults.size() + plugin_items.size());
    for (const auto& d : defaults) pool.push_back(d);
    for (const auto& p : plugin_items) {
        bool dup = false;
        for (const auto& ex : pool) {
            if (CommandKeysMatch(ex.command_key, p.command_key)) { dup = true; break; }
        }
        if (!dup) pool.push_back(p);
    }

    if (list.order.empty()) {
        for (auto& item : pool) {
            if (IsHiddenInList(list, item.command_key) && !item.required) item.visible = false;
        }
        out_items = std::move(pool);
        return;
    }

    std::vector<ToolbarItemConfig> rebuilt;
    rebuilt.reserve(pool.size() + 4u);
    std::vector<uint8_t> placed(pool.size(), 0u);
    const size_t n = (std::min)(list.order.size(), qv::core::kMaxOrderedCommands);

    for (size_t i = 0u; i < n; ++i) {
        const std::string_view cmd_key = list.order[i];
        if (CommandKeysMatch(cmd_key, kToolbarSeparatorCommandKey)) {
            if (!rebuilt.empty() && !rebuilt.back().is_separator) {
                ToolbarItemConfig sep{};
                sep.command_key = std::string(kToolbarSeparatorCommandKey);
                sep.visible = true;
                sep.priority = 30;
                sep.is_separator = true;
                rebuilt.push_back(std::move(sep));
            }
            continue;
        }
        size_t found_idx = pool.size();
        for (size_t j = 0u; j < pool.size(); ++j) {
            if (CommandKeysMatch(pool[j].command_key, cmd_key)) { found_idx = j; break; }
        }
        if (found_idx >= pool.size() || placed[found_idx] != 0u) continue;
        placed[found_idx] = 1u;
        ToolbarItemConfig item = pool[found_idx];
        if ((IsHiddenInList(list, cmd_key) || IsHiddenInList(list, item.command_key)) && !item.required) {
            item.visible = false;
        }
        rebuilt.push_back(std::move(item));
    }

    // Ensure all required items remain present, and append newly added unplaced plugin items.
    for (size_t j = 0u; j < pool.size(); ++j) {
        if (placed[j] != 0u) continue;
        const bool is_plugin = (j >= defaults.size());
        if (!pool[j].required && !is_plugin) continue;
        ToolbarItemConfig item = pool[j];
        if (is_plugin && IsHiddenInList(list, item.command_key) && !item.required) item.visible = false;
        rebuilt.push_back(std::move(item));
    }

    while (!rebuilt.empty() && rebuilt.back().is_separator) rebuilt.pop_back();
    out_items = !rebuilt.empty() ? std::move(rebuilt) : std::move(pool);
}

void ToolbarLayoutConfig::ApplyConfigLayout(const qv::core::ToolbarLayoutConfig& cfg_layouts) {
    ApplyOrderedListToMode(standard_defaults_, plugin_standard_items_, cfg_layouts.modes[0], standard_items_);
    ApplyOrderedListToMode(animated_defaults_, plugin_animated_items_, cfg_layouts.modes[1], animated_items_);
    ApplyOrderedListToMode(compare_defaults_,  plugin_compare_items_,  cfg_layouts.modes[2], compare_items_);
    ApplyOrderedListToMode(ocr_defaults_,      plugin_ocr_items_,      cfg_layouts.modes[7], ocr_items_);
    last_cmd_bus_ = nullptr;
    last_cmd_bus_revision_ = 0u;
}

const std::vector<ToolbarItemConfig>& ToolbarLayoutConfig::Items(ToolbarMode mode) const noexcept {
    switch (mode) {
        case ToolbarMode::Animated: return animated_items_;
        case ToolbarMode::Ocr:      return ocr_items_;
        case ToolbarMode::Compare:  return compare_items_;
        default:                    return standard_items_;
    }
}

std::vector<ToolbarItemConfig>& ToolbarLayoutConfig::MutableItems(ToolbarMode mode) noexcept {
    switch (mode) {
        case ToolbarMode::Animated: return animated_items_;
        case ToolbarMode::Ocr:      return ocr_items_;
        case ToolbarMode::Compare:  return compare_items_;
        default:                    return standard_items_;
    }
}

bool ToolbarLayoutConfig::SetItemVisible(ToolbarMode mode, std::string_view command_key, bool visible) noexcept {
    for (auto& it : MutableItems(mode)) {
        if (CommandKeysMatch(it.command_key, command_key)) {
            if (!visible && it.required) return false;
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

void ToolbarLayoutConfig::ClearPluginItems() noexcept {
    plugin_standard_items_.clear();
    plugin_animated_items_.clear();
    plugin_ocr_items_.clear();
    plugin_compare_items_.clear();
    standard_items_ = standard_defaults_;
    animated_items_ = animated_defaults_;
    ocr_items_ = ocr_defaults_;
    compare_items_ = compare_defaults_;
    last_cmd_bus_ = nullptr;
    last_cmd_bus_revision_ = 0u;
}

bool ToolbarLayoutConfig::AppendItem(ToolbarMode mode, ToolbarItemConfig item) {
    if (item.command_key.empty()) return false;
    auto& items = MutableItems(mode);
    for (const auto& existing : items) {
        if (CommandKeysMatch(existing.command_key, item.command_key)) return false;
    }
    item.cached_cmd_id = qv::core::kInvalidCommandId;
    auto& plugins = (mode == ToolbarMode::Animated) ? plugin_animated_items_
                  : (mode == ToolbarMode::Ocr)      ? plugin_ocr_items_
                  : (mode == ToolbarMode::Compare)  ? plugin_compare_items_
                                                    : plugin_standard_items_;
    plugins.push_back(item);
    items.push_back(std::move(item));
    last_cmd_bus_ = nullptr;
    last_cmd_bus_revision_ = 0u;
    return true;
}

void ToolbarLayoutConfig::SyncCommandIds(const qv::core::CommandBus* cmd_bus) const noexcept {
    auto clear_ids = [](const std::vector<ToolbarItemConfig>& v) noexcept {
        for (const auto& it : v) it.cached_cmd_id = qv::core::kInvalidCommandId;
    };
    if (!cmd_bus) {
        if (last_cmd_bus_ != nullptr || last_cmd_bus_revision_ != 0u) {
            clear_ids(standard_items_); clear_ids(animated_items_);
            clear_ids(ocr_items_); clear_ids(compare_items_);
            last_cmd_bus_ = nullptr;
            last_cmd_bus_revision_ = 0u;
        }
        return;
    }
    const uint64_t rev = cmd_bus->Revision();
    if (cmd_bus == last_cmd_bus_ && rev == last_cmd_bus_revision_) return;
    auto sync_vec = [&](const std::vector<ToolbarItemConfig>& v) noexcept {
        for (const auto& it : v) {
            it.cached_cmd_id = it.is_separator ? qv::core::kInvalidCommandId : cmd_bus->ResolveId(it.command_key);
        }
    };
    sync_vec(standard_items_); sync_vec(animated_items_);
    sync_vec(ocr_items_); sync_vec(compare_items_);
    last_cmd_bus_ = cmd_bus;
    last_cmd_bus_revision_ = rev;
}

} // namespace qv::ui
