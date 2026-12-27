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
    const size_t avail = 47u - pos;
    const size_t n = (s.size() < avail) ? s.size() : avail;
    std::memcpy(buf + pos, s.data(), n);
    pos += n;
}

std::string_view VkName(uint16_t vk, char tmp[16]) noexcept {
    if (vk >= 'A' && vk <= 'Z') {
        tmp[0] = static_cast<char>(vk);
        return std::string_view(tmp, 1u);
    }
    if (vk >= '0' && vk <= '9') {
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

} // namespace

std::span<const DefaultHotkeyEntry> DefaultHotkeyTable() noexcept {
    return kDefaultHotkeys;
}

const DefaultHotkeyEntry* FindDefaultHotkey(std::string_view action_id) noexcept {
    for (const auto& entry : kDefaultHotkeys) {
        if (entry.action_id == action_id) return &entry;
    }
    return nullptr;
}

void PopulateDefaultHotkeyRules(std::vector<HotkeyRule>& out) {
    out.clear();
    out.reserve(kDefaultHotkeys.size());
    for (const auto& e : kDefaultHotkeys) {
        HotkeyRule r{};
        r.action_id.assign(e.action_id);
        r.vk = e.vk;
        r.modifiers = static_cast<uint8_t>(e.modifiers & kHkModMask);
        out.push_back(std::move(r));
    }
}

void EnsureHotkeyRulesPopulated(std::vector<HotkeyRule>& rules) {
    if (rules.empty()) {
        PopulateDefaultHotkeyRules(rules);
    }
}

std::string_view ResolveHotkeyAction(std::span<const HotkeyRule> rules,
                                     uint16_t vk,
                                     uint8_t mods) noexcept {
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
    for (const auto& r : rules) {
        if (r.action_id == action_id) return &r;
    }
    return nullptr;
}

HotkeyBindOutcome SetHotkeyBinding(std::vector<HotkeyRule>& rules,
                                   std::string_view action_id,
                                   uint16_t vk,
                                   uint8_t mods) {
    HotkeyBindOutcome out{};
    if (action_id.empty()) return out;
    const uint8_t m = (vk == 0u) ? 0u : static_cast<uint8_t>(mods & kHkModMask);

    // Ensure target slot exists BEFORE capturing any string_view into rules.
    size_t target_idx = rules.size();
    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].action_id == action_id) {
            target_idx = i;
            break;
        }
    }
    if (target_idx == rules.size()) {
        HotkeyRule nr{};
        nr.action_id.assign(action_id);
        nr.vk = 0u;
        nr.modifiers = 0u;
        rules.push_back(std::move(nr));
        out.changed = true;
    }

    // Clear any conflicting owner of (vk, m) when binding a non-zero key.
    if (vk != 0u) {
        for (size_t i = 0; i < rules.size(); ++i) {
            if (i == target_idx) continue;
            if (rules[i].vk == vk && static_cast<uint8_t>(rules[i].modifiers & kHkModMask) == m) {
                rules[i].vk = 0u;
                rules[i].modifiers = 0u;
                out.changed = true;
                if (!out.cleared_conflict) {
                    out.cleared_conflict = true;
                    out.conflicted_action = rules[i].action_id;
                }
            }
        }
    }

    auto& dst = rules[target_idx];
    const uint8_t dst_m = static_cast<uint8_t>(dst.modifiers & kHkModMask);
    if (dst.vk != vk || dst_m != m) {
        dst.vk = vk;
        dst.modifiers = m;
        out.changed = true;
    }
    return out;
}

bool IsModifierOnlyVk(uint16_t vk) noexcept {
    switch (vk) {
        case kVkShift:
        case kVkControl:
        case kVkMenu:
        case kVkLWin:
        case kVkRWin:
        case kVkLShift:
        case kVkRShift:
        case kVkLControl:
        case kVkRControl:
        case kVkLMenu:
        case kVkRMenu:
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
