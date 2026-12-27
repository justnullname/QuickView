#include "qv_core/hotkey_table.h"
#include <array>
#include <cstdio>
#include <cstring>

namespace qv::core {

namespace {

constexpr std::array<DefaultHotkeyEntry, 26> kDefaultHotkeys = {{
    // General / System
    {"core.sys.help",                kVkF1,       kHkModNone},
    {"core.sys.settings",            kVkOemComma, kHkModCtrl},
    {"core.view.always_on_top",      'T',         kHkModCtrl},
    {"core.view.overlay_transparent",'O',         kHkModCtrl | kHkModShift},
    {"core.view.debug_hud",          kVkF12,      kHkModNone},
    {"core.sys.exit",                kVkEscape,   kHkModNone},
    // Navigation
    {"core.nav.prev",                kVkLeft,     kHkModNone},
    {"core.nav.next",                kVkRight,    kHkModNone},
    {"core.nav.first",               kVkHome,     kHkModNone},
    {"core.nav.last",                kVkEnd,      kHkModNone},
    // View & Panels
    {"core.view.zoom_100",           'Z',         kHkModNone},
    {"core.view.fit",                'F',         kHkModNone},
    {"core.view.fullscreen",         kVkF11,      kHkModNone},
    {"core.view.gallery",            'T',         kHkModNone},
    {"core.view.filmstrip",          'T',         kHkModShift},
    {"core.view.info_lite",          kVkTab,      kHkModNone},
    {"core.view.info_full",          'I',         kHkModNone},
    {"core.view.minimap",            'M',         kHkModNone},
    // Transform
    {"core.transform.rotate_right",  'R',         kHkModNone},
    {"core.transform.rotate_left",   'R',         kHkModShift},
    {"core.transform.flip_h",        'H',         kHkModNone},
    {"core.transform.flip_v",        'V',         kHkModNone},
    // File
    {"core.file.open",               'O',         kHkModCtrl},
    {"core.file.copy_path",          'C',         kHkModCtrl | kHkModAlt},
    {"core.file.show_in_explorer",   kVkReturn,   kHkModCtrl},
    {"core.file.delete",             kVkDelete,   kHkModNone},
}};

void AppendStr(char buf[48], size_t& pos, std::string_view s) noexcept {
    if (pos >= 47u || s.empty()) return;
    const size_t n = (s.size() < 47u - pos) ? s.size() : (47u - pos);
    std::memcpy(buf + pos, s.data(), n);
    pos += n;
}

std::string_view VkName(uint16_t vk, char tmp[16]) noexcept {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        tmp[0] = static_cast<char>(vk);
        return std::string_view(tmp, 1u);
    }
    if (vk >= kVkF1 && vk <= kVkF12) {
        const int n = std::snprintf(tmp, 16, "F%u", static_cast<unsigned>(vk - kVkF1 + 1u));
        return (n > 0) ? std::string_view(tmp, static_cast<size_t>(n)) : std::string_view{};
    }
    if (vk >= 0x60u && vk <= 0x69u) {
        const int n = std::snprintf(tmp, 16, "Num%u", static_cast<unsigned>(vk - 0x60u));
        return (n > 0) ? std::string_view(tmp, static_cast<size_t>(n)) : std::string_view{};
    }
    switch (vk) {
        case kVkBack:      return "Back";
        case kVkTab:       return "Tab";
        case kVkReturn:    return "Enter";
        case kVkEscape:    return "Esc";
        case kVkSpace:     return "Space";
        case kVkPageUp:    return "PgUp";
        case kVkPageDown:  return "PgDn";
        case kVkEnd:       return "End";
        case kVkHome:      return "Home";
        case kVkLeft:      return "Left";
        case kVkUp:        return "Up";
        case kVkRight:     return "Right";
        case kVkDown:      return "Down";
        case kVkInsert:    return "Ins";
        case kVkDelete:    return "Del";
        case 0x6Au:        return "Num*";
        case 0x6Bu:        return "Num+";
        case 0x6Du:        return "Num-";
        case 0x6Eu:        return "Num.";
        case 0x6Fu:        return "Num/";
        case kVkOem1:      return ";";
        case kVkOemPlus:   return "=";
        case kVkOemComma:  return ",";
        case kVkOemMinus:  return "-";
        case kVkOemPeriod: return ".";
        case kVkOem2:      return "/";
        case kVkOem3:      return "`";
        case kVkOem4:      return "[";
        case kVkOem5:      return "\\";
        case kVkOem6:      return "]";
        case kVkOem7:      return "'";
        default: {
            const int n = std::snprintf(tmp, 16, "VK_%02X", static_cast<unsigned>(vk));
            return (n > 0) ? std::string_view(tmp, static_cast<size_t>(n)) : std::string_view{};
        }
    }
}

bool HasOtherNonZeroRule(const std::vector<HotkeyRule>& rules,
                         std::string_view action_id, size_t skip_idx) noexcept {
    for (size_t i = 0; i < rules.size(); ++i) {
        if (i != skip_idx && rules[i].action_id == action_id && rules[i].vk != 0u) return true;
    }
    return false;
}

size_t StripConflicts(std::vector<HotkeyRule>& rules, std::string_view owner,
                      uint16_t vk, uint8_t mods, bool& changed) noexcept {
    size_t first_idx = rules.size();
    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].action_id == owner) continue;
        if (rules[i].vk == vk && static_cast<uint8_t>(rules[i].modifiers & kHkModMask) == mods) {
            rules[i].vk = 0u;
            rules[i].modifiers = 0u;
            changed = true;
            if (first_idx == rules.size()) first_idx = i;
        }
    }
    return first_idx;
}

void PruneExtraTombstones(std::vector<HotkeyRule>& rules, std::string_view action_id) {
    bool has_nonzero = false, kept = false;
    for (const auto& r : rules) {
        if (r.action_id == action_id && r.vk != 0u) { has_nonzero = true; break; }
    }
    for (size_t i = 0; i < rules.size();) {
        if (rules[i].action_id == action_id && rules[i].vk == 0u) {
            if (has_nonzero || kept) {
                rules.erase(rules.begin() + static_cast<ptrdiff_t>(i));
                continue;
            }
            kept = true;
        }
        ++i;
    }
}

} // namespace

std::span<const DefaultHotkeyEntry> DefaultHotkeyTable() noexcept { return kDefaultHotkeys; }

const DefaultHotkeyEntry* FindDefaultHotkey(std::string_view action_id) noexcept {
    for (const auto& e : kDefaultHotkeys) {
        if (e.action_id == action_id) return &e;
    }
    return nullptr;
}

void PopulateDefaultHotkeyRules(std::vector<HotkeyRule>& out) {
    out.clear();
    out.reserve(kDefaultHotkeys.size());
    for (const auto& e : kDefaultHotkeys) {
        out.push_back(HotkeyRule{std::string(e.action_id), e.vk, static_cast<uint8_t>(e.modifiers & kHkModMask)});
    }
}

void EnsureHotkeyRulesPopulated(std::vector<HotkeyRule>& rules) {
    if (rules.empty()) PopulateDefaultHotkeyRules(rules);
}

std::string_view ResolveHotkeyAction(std::span<const HotkeyRule> rules,
                                     uint16_t vk, uint8_t mods) noexcept {
    if (vk == 0u) return {};
    const uint8_t m = static_cast<uint8_t>(mods & kHkModMask);
    for (const auto& r : rules) {
        if (r.vk == vk && static_cast<uint8_t>(r.modifiers & kHkModMask) == m && !r.action_id.empty()) {
            return r.action_id;
        }
    }
    return {};
}

const HotkeyRule* FindHotkeyRuleByAction(std::span<const HotkeyRule> rules,
                                         std::string_view action_id) noexcept {
    if (action_id.empty()) return nullptr;
    const HotkeyRule* tombstone = nullptr;
    for (const auto& r : rules) {
        if (r.action_id != action_id) continue;
        if (r.vk != 0u) return &r;
        if (!tombstone) tombstone = &r;
    }
    return tombstone;
}

size_t CollectHotkeysForAction(std::span<const HotkeyRule> rules, std::string_view action_id,
                               HotkeyRule out[kMaxHotkeysPerAction]) noexcept {
    if (action_id.empty() || !out) return 0u;
    size_t count = 0u;
    for (const auto& r : rules) {
        if (r.action_id != action_id || r.vk == 0u) continue;
        const uint8_t m = static_cast<uint8_t>(r.modifiers & kHkModMask);
        bool dup = false;
        for (size_t k = 0; k < count; ++k) {
            if (out[k].vk == r.vk && out[k].modifiers == m) { dup = true; break; }
        }
        if (dup) continue;
        out[count++] = HotkeyRule{r.action_id, r.vk, m};
        if (count >= kMaxHotkeysPerAction) break;
    }
    return count;
}

HotkeyBindOutcome SetHotkeyBinding(std::vector<HotkeyRule>& rules, std::string_view action_id,
                                   uint16_t vk, uint8_t mods) {
    HotkeyBindOutcome out{};
    if (action_id.empty()) return out;
    const uint8_t m = (vk == 0u) ? 0u : static_cast<uint8_t>(mods & kHkModMask);

    size_t target_idx = rules.size();
    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].action_id == action_id) { target_idx = i; break; }
    }
    if (target_idx == rules.size()) {
        rules.push_back(HotkeyRule{std::string(action_id), 0u, 0u});
        out.changed = true;
    }

    size_t conflict_idx = (vk != 0u) ? StripConflicts(rules, action_id, vk, m, out.changed) : rules.size();
    if (rules[target_idx].vk != vk || static_cast<uint8_t>(rules[target_idx].modifiers & kHkModMask) != m) {
        rules[target_idx].vk = vk;
        rules[target_idx].modifiers = m;
        out.changed = true;
    }
    for (size_t i = target_idx + 1u; i < rules.size();) {
        if (rules[i].action_id == action_id) {
            rules.erase(rules.begin() + static_cast<ptrdiff_t>(i));
            out.changed = true;
            if (conflict_idx > i && conflict_idx < rules.size()) --conflict_idx;
            continue;
        }
        ++i;
    }
    if (conflict_idx < rules.size()) {
        const std::string cname(rules[conflict_idx].action_id);
        PruneExtraTombstones(rules, cname);
        out.cleared_conflict = true;
        if (const auto* surviving = FindHotkeyRuleByAction(rules, cname)) {
            out.conflicted_action = surviving->action_id;
        }
    }
    return out;
}

HotkeyBindOutcome AddHotkeyBinding(std::vector<HotkeyRule>& rules, std::string_view action_id,
                                   uint16_t vk, uint8_t mods) {
    HotkeyBindOutcome out{};
    if (action_id.empty() || vk == 0u) return out;
    const uint8_t m = static_cast<uint8_t>(mods & kHkModMask);

    size_t nonzero_count = 0u, tombstone_idx = rules.size(), fourth_idx = rules.size();
    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].action_id != action_id) continue;
        if (rules[i].vk == 0u) {
            if (tombstone_idx == rules.size()) tombstone_idx = i;
        } else {
            if (rules[i].vk == vk && static_cast<uint8_t>(rules[i].modifiers & kHkModMask) == m) return out;
            if (++nonzero_count == kMaxHotkeysPerAction) fourth_idx = i;
        }
    }

    if (tombstone_idx < rules.size()) {
        rules[tombstone_idx].vk = vk;
        rules[tombstone_idx].modifiers = m;
    } else if (nonzero_count < kMaxHotkeysPerAction) {
        rules.push_back(HotkeyRule{std::string(action_id), vk, m});
    } else if (fourth_idx < rules.size()) {
        rules[fourth_idx].vk = vk;
        rules[fourth_idx].modifiers = m;
    }
    out.changed = true;

    const size_t conflict_idx = StripConflicts(rules, action_id, vk, m, out.changed);
    if (conflict_idx < rules.size()) {
        const std::string cname(rules[conflict_idx].action_id);
        PruneExtraTombstones(rules, cname);
        out.cleared_conflict = true;
        if (const auto* surviving = FindHotkeyRuleByAction(rules, cname)) {
            out.conflicted_action = surviving->action_id;
        }
    }
    return out;
}

bool RemoveHotkeyBinding(std::vector<HotkeyRule>& rules, std::string_view action_id,
                         uint16_t vk, uint8_t mods) {
    if (action_id.empty() || vk == 0u) return false;
    const uint8_t m = static_cast<uint8_t>(mods & kHkModMask);
    size_t match_idx = rules.size();
    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].action_id == action_id && rules[i].vk == vk &&
            static_cast<uint8_t>(rules[i].modifiers & kHkModMask) == m) {
            match_idx = i;
            break;
        }
    }
    if (match_idx == rules.size()) return false;
    if (HasOtherNonZeroRule(rules, action_id, match_idx)) {
        rules.erase(rules.begin() + static_cast<ptrdiff_t>(match_idx));
    } else {
        rules[match_idx].vk = 0u;
        rules[match_idx].modifiers = 0u;
    }
    return true;
}

bool ResetActionHotkeysToDefault(std::vector<HotkeyRule>& rules, std::string_view action_id) {
    if (action_id.empty() || !IsActionHotkeysModified(rules, action_id)) return false;
    for (size_t i = 0; i < rules.size();) {
        if (rules[i].action_id == action_id) rules.erase(rules.begin() + static_cast<ptrdiff_t>(i));
        else ++i;
    }
    if (const auto* def = FindDefaultHotkey(action_id); def && def->vk != 0u) {
        (void)AddHotkeyBinding(rules, action_id, def->vk, def->modifiers);
    }
    return true;
}

bool IsActionHotkeysModified(std::span<const HotkeyRule> rules, std::string_view action_id) noexcept {
    HotkeyRule cur[kMaxHotkeysPerAction]{};
    const size_t n = CollectHotkeysForAction(rules, action_id, cur);
    const auto* def = FindDefaultHotkey(action_id);
    if (!def || def->vk == 0u) return n > 0u;
    return n != 1u || cur[0].vk != def->vk || cur[0].modifiers != (def->modifiers & kHkModMask);
}

bool IsModifierOnlyVk(uint16_t vk) noexcept {
    switch (vk) {
        case kVkShift: case kVkControl: case kVkMenu:
        case kVkLWin: case kVkRWin:
        case kVkLShift: case kVkRShift:
        case kVkLControl: case kVkRControl:
        case kVkLMenu: case kVkRMenu:
            return true;
        default:
            return false;
    }
}

std::string_view FormatHotkeyLabel(uint16_t vk, uint8_t mods, char buf[48]) noexcept {
    if (!buf || vk == 0u) return {};
    size_t pos = 0u;
    const uint8_t m = static_cast<uint8_t>(mods & kHkModMask);
    if ((m & kHkModCtrl) != 0u)  AppendStr(buf, pos, "Ctrl+");
    if ((m & kHkModShift) != 0u) AppendStr(buf, pos, "Shift+");
    if ((m & kHkModAlt) != 0u)   AppendStr(buf, pos, "Alt+");
    char tmp[16]{};
    AppendStr(buf, pos, VkName(vk, tmp));
    buf[pos] = '\0';
    return std::string_view(buf, pos);
}

} // namespace qv::core
