#include "qv_core/mouse_gesture_table.h"
#include <array>

namespace qv::core {

namespace {

struct PresetEntry {
    uint8_t          mod1;
    uint8_t          mod2;
    uint8_t          trigger;
    std::string_view action_id;
};

constexpr std::array<PresetEntry, 13> kPresetDefault = {{
    {0, 0, static_cast<uint8_t>(MouseTrig::LeftDrag),        "core.mouse.window_drag"},
    {0, 0, static_cast<uint8_t>(MouseTrig::MiddleDrag),      "core.mouse.pan"},
    {0, 0, static_cast<uint8_t>(MouseTrig::RightDrag),       "core.mouse.gesture_wheel"},
    {0, 0, static_cast<uint8_t>(MouseTrig::LeftDblClick),    "core.view.smart_zoom"},
    {0, 0, static_cast<uint8_t>(MouseTrig::MiddleClick),     "core.sys.exit"},
    {0, 0, static_cast<uint8_t>(MouseTrig::RightClick),      "core.mouse.context_menu"},
    {0, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.zoom"},
    {0, 0, static_cast<uint8_t>(MouseTrig::HorizontalWheel), "core.mouse.navigate"},
    {0, 0, static_cast<uint8_t>(MouseTrig::X1Click),         "core.nav.prev"},
    {0, 0, static_cast<uint8_t>(MouseTrig::X2Click),         "core.nav.next"},
    {1, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.zoom_lock_window"},
    {2, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.navigate"},
    {3, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.adjust_zoom_speed"},
}};

constexpr std::array<PresetEntry, 12> kPresetStandard = {{
    {0, 0, static_cast<uint8_t>(MouseTrig::LeftDrag),        "core.mouse.pan"},
    {0, 0, static_cast<uint8_t>(MouseTrig::MiddleDrag),      "core.mouse.window_drag"},
    {0, 0, static_cast<uint8_t>(MouseTrig::RightDrag),       "core.mouse.zoom"},
    {0, 0, static_cast<uint8_t>(MouseTrig::LeftDblClick),    "core.view.fullscreen"},
    {0, 0, static_cast<uint8_t>(MouseTrig::MiddleClick),     "core.view.fit"},
    {0, 0, static_cast<uint8_t>(MouseTrig::RightClick),      "core.mouse.context_menu"},
    {0, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.navigate"},
    {0, 0, static_cast<uint8_t>(MouseTrig::HorizontalWheel), "core.mouse.navigate"},
    {0, 0, static_cast<uint8_t>(MouseTrig::X1Click),         "core.nav.prev"},
    {0, 0, static_cast<uint8_t>(MouseTrig::X2Click),         "core.nav.next"},
    {1, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.zoom"},
    {2, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.zoom"},
}};

constexpr std::array<PresetEntry, 11> kPresetBrowser = {{
    {0, 0, static_cast<uint8_t>(MouseTrig::LeftDrag),        "core.mouse.pan"},
    {0, 0, static_cast<uint8_t>(MouseTrig::MiddleDrag),      "core.mouse.window_drag"},
    {0, 0, static_cast<uint8_t>(MouseTrig::RightDrag),       "core.mouse.zoom"},
    {0, 0, static_cast<uint8_t>(MouseTrig::LeftDblClick),    "core.view.smart_zoom"},
    {0, 0, static_cast<uint8_t>(MouseTrig::MiddleClick),     "core.sys.exit"},
    {0, 0, static_cast<uint8_t>(MouseTrig::RightClick),      "core.mouse.context_menu"},
    {0, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.navigate"},
    {0, 0, static_cast<uint8_t>(MouseTrig::HorizontalWheel), "core.mouse.navigate"},
    {0, 0, static_cast<uint8_t>(MouseTrig::X1Click),         "core.nav.prev"},
    {0, 0, static_cast<uint8_t>(MouseTrig::X2Click),         "core.nav.next"},
    {1, 0, static_cast<uint8_t>(MouseTrig::VerticalWheel),   "core.mouse.zoom"},
}};

constexpr std::array<std::string_view, 6> kDragActions = {{
    "",
    "core.mouse.window_drag",
    "core.mouse.smart_drag",
    "core.mouse.pan",
    "core.mouse.zoom",
    "core.mouse.gesture_wheel",
}};

constexpr std::array<std::string_view, 5> kWheelActions = {{
    "",
    "core.mouse.zoom",
    "core.mouse.navigate",
    "core.mouse.zoom_lock_window",
    "core.mouse.adjust_zoom_speed",
}};

constexpr std::array<std::string_view, 26> kClickActions = {{
    "",
    "core.mouse.context_menu",
    "core.view.smart_zoom",
    "core.sys.exit",
    "core.nav.prev",
    "core.nav.next",
    "core.nav.first",
    "core.nav.last",
    "core.view.zoom_100",
    "core.view.fit",
    "core.view.fullscreen",
    "core.transform.rotate_right",
    "core.transform.rotate_left",
    "core.transform.flip_h",
    "core.transform.flip_v",
    "core.view.gallery",
    "core.view.filmstrip",
    "core.view.info_lite",
    "core.view.info_full",
    "core.view.minimap",
    "core.view.always_on_top",
    "core.file.open",
    "core.file.copy_path",
    "core.file.delete",
    "core.sys.settings",
    "core.sys.help",
}};

std::span<const PresetEntry> EntriesForPreset(MouseGesturePreset preset) noexcept {
    switch (preset) {
        case MouseGesturePreset::StandardViewer: return kPresetStandard;
        case MouseGesturePreset::MinimalBrowser: return kPresetBrowser;
        case MouseGesturePreset::Default:
        default:                                 return kPresetDefault;
    }
}

void CanonicalizeKey(const MouseGestureRule& rule, uint8_t& out_mask, uint8_t& out_trig) noexcept {
    out_mask = GetMouseRuleModMask(rule);
    out_trig = rule.trigger;
    if (out_trig == static_cast<uint8_t>(MouseTrig::RightHoldWheel)) {
        out_mask = static_cast<uint8_t>(out_mask | MouseModMask::kHoldRight);
        out_trig = static_cast<uint8_t>(MouseTrig::VerticalWheel);
    }
}

bool ContainsAction(std::span<const std::string_view> list, std::string_view action_id) noexcept {
    for (const auto item : list) {
        if (item == action_id) return true;
    }
    return false;
}

bool MatchesPreset(std::span<const MouseGestureRule> rules, MouseGesturePreset preset) noexcept {
    const auto entries = EntriesForPreset(preset);
    if (rules.size() != entries.size()) return false;
    for (const auto& e : entries) {
        const uint8_t e_mask = static_cast<uint8_t>(MouseModToMask(e.mod1) | MouseModToMask(e.mod2));
        bool found = false;
        for (const auto& r : rules) {
            uint8_t r_mask = 0u, r_trig = 0u;
            CanonicalizeKey(r, r_mask, r_trig);
            if (r_mask == e_mask && r_trig == e.trigger && r.action_id == e.action_id) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}

} // namespace

uint8_t MouseModToMask(uint8_t mod) noexcept {
    switch (static_cast<MouseMod>(mod)) {
        case MouseMod::Ctrl:       return MouseModMask::kCtrl;
        case MouseMod::Shift:      return MouseModMask::kShift;
        case MouseMod::Alt:        return MouseModMask::kAlt;
        case MouseMod::HoldLeft:   return MouseModMask::kHoldLeft;
        case MouseMod::HoldRight:  return MouseModMask::kHoldRight;
        case MouseMod::HoldMiddle: return MouseModMask::kHoldMiddle;
        case MouseMod::HoldX1:     return MouseModMask::kHoldX1;
        case MouseMod::HoldX2:     return MouseModMask::kHoldX2;
        default:                   return MouseModMask::kNone;
    }
}

uint8_t GetMouseRuleModMask(const MouseGestureRule& rule) noexcept {
    return static_cast<uint8_t>(MouseModToMask(rule.mod1) | MouseModToMask(rule.mod2));
}

void NormalizeMouseGestureRule(MouseGestureRule& rule) noexcept {
    if (rule.trigger == static_cast<uint8_t>(MouseTrig::RightHoldWheel)) {
        rule.trigger = static_cast<uint8_t>(MouseTrig::VerticalWheel);
        constexpr uint8_t kHoldR = static_cast<uint8_t>(MouseMod::HoldRight);
        if (rule.mod1 != kHoldR && rule.mod2 != kHoldR) {
            if (rule.mod1 == 0u) rule.mod1 = kHoldR;
            else if (rule.mod2 == 0u) rule.mod2 = kHoldR;
        }
    }
    if (rule.mod1 >= static_cast<uint8_t>(MouseMod::Count)) rule.mod1 = 0u;
    if (rule.mod2 >= static_cast<uint8_t>(MouseMod::Count)) rule.mod2 = 0u;
    if (rule.mod1 == 0u && rule.mod2 != 0u) {
        rule.mod1 = rule.mod2;
        rule.mod2 = 0u;
    }
    if (rule.mod1 == rule.mod2) rule.mod2 = 0u;
}

void NormalizeMouseGestureRules(std::vector<MouseGestureRule>& rules) noexcept {
    for (auto& r : rules) NormalizeMouseGestureRule(r);
}

void PopulateMouseGesturePreset(MouseGesturePreset preset, std::vector<MouseGestureRule>& out) {
    const auto entries = EntriesForPreset(preset);
    out.clear();
    out.reserve(entries.size());
    for (const auto& e : entries) {
        MouseGestureRule r{};
        r.mod1 = e.mod1;
        r.mod2 = e.mod2;
        r.trigger = e.trigger;
        r.action_id.assign(e.action_id);
        out.push_back(std::move(r));
    }
}

void EnsureMouseGesturesPopulated(std::vector<MouseGestureRule>& rules) {
    if (rules.empty()) {
        PopulateMouseGesturePreset(MouseGesturePreset::Default, rules);
        return;
    }
    NormalizeMouseGestureRules(rules);
}

int32_t DetectMouseGesturePreset(std::span<const MouseGestureRule> rules) noexcept {
    if (MatchesPreset(rules, MouseGesturePreset::Default)) return 0;
    if (MatchesPreset(rules, MouseGesturePreset::StandardViewer)) return 1;
    if (MatchesPreset(rules, MouseGesturePreset::MinimalBrowser)) return 2;
    return 3; // Custom
}

bool IsMouseDragTrigger(uint8_t trigger) noexcept {
    switch (static_cast<MouseTrig>(trigger)) {
        case MouseTrig::LeftDrag:
        case MouseTrig::MiddleDrag:
        case MouseTrig::RightDrag:
        case MouseTrig::X1Drag:
        case MouseTrig::X2Drag:
            return true;
        default:
            return false;
    }
}

bool IsMouseWheelTrigger(uint8_t trigger) noexcept {
    switch (static_cast<MouseTrig>(trigger)) {
        case MouseTrig::VerticalWheel:
        case MouseTrig::HorizontalWheel:
        case MouseTrig::RightHoldWheel:
            return true;
        default:
            return false;
    }
}

bool IsMouseModCompatibleWithTrigger(uint8_t mod, uint8_t trigger) noexcept {
    const auto m = static_cast<MouseMod>(mod);
    const auto t = static_cast<MouseTrig>(trigger);
    if (m == MouseMod::None || m == MouseMod::Ctrl || m == MouseMod::Shift || m == MouseMod::Alt) {
        return true;
    }
    if (m == MouseMod::HoldLeft) {
        return t != MouseTrig::LeftDrag && t != MouseTrig::LeftClick &&
               t != MouseTrig::LeftDblClick && t != MouseTrig::LeftRightChord;
    }
    if (m == MouseMod::HoldRight) {
        return t != MouseTrig::RightDrag && t != MouseTrig::RightClick &&
               t != MouseTrig::LeftRightChord && t != MouseTrig::RightHoldWheel;
    }
    if (m == MouseMod::HoldMiddle) {
        return t != MouseTrig::MiddleDrag && t != MouseTrig::MiddleClick;
    }
    if (m == MouseMod::HoldX1) {
        return t != MouseTrig::X1Drag && t != MouseTrig::X1Click;
    }
    if (m == MouseMod::HoldX2) {
        return t != MouseTrig::X2Drag && t != MouseTrig::X2Click;
    }
    return false;
}

bool IsMouseActionCompatibleWithTrigger(std::string_view action_id, uint8_t trigger) noexcept {
    if (action_id.empty()) return true;
    if (IsMouseDragTrigger(trigger)) return ContainsAction(kDragActions, action_id);
    if (IsMouseWheelTrigger(trigger)) return ContainsAction(kWheelActions, action_id);
    return action_id.starts_with("ext.") || ContainsAction(kClickActions, action_id);
}

std::span<const std::string_view> DragMouseActionIds() noexcept { return kDragActions; }
std::span<const std::string_view> WheelMouseActionIds() noexcept { return kWheelActions; }
std::span<const std::string_view> ClickMouseActionIds() noexcept { return kClickActions; }

std::string_view ResolveMouseGesture(std::span<const MouseGestureRule> rules,
                                     uint8_t held_mod_mask,
                                     uint8_t trigger) noexcept {
    uint8_t q_mask = held_mod_mask;
    uint8_t q_trig = trigger;
    if (q_trig == static_cast<uint8_t>(MouseTrig::RightHoldWheel)) {
        q_mask = static_cast<uint8_t>(q_mask | MouseModMask::kHoldRight);
        q_trig = static_cast<uint8_t>(MouseTrig::VerticalWheel);
    }
    for (const auto& r : rules) {
        if (r.action_id.empty()) continue;
        uint8_t r_mask = 0u, r_trig = 0u;
        CanonicalizeKey(r, r_mask, r_trig);
        if (r_mask == q_mask && r_trig == q_trig) {
            return r.action_id;
        }
    }
    return {};
}

bool AddUnusedMouseGestureRule(std::vector<MouseGestureRule>& rules) {
    if (rules.size() >= kMaxMouseGestureRules) return false;
    static constexpr uint8_t kTriggers[] = {
        static_cast<uint8_t>(MouseTrig::VerticalWheel),
        static_cast<uint8_t>(MouseTrig::HorizontalWheel),
        static_cast<uint8_t>(MouseTrig::LeftDrag),
        static_cast<uint8_t>(MouseTrig::MiddleDrag),
        static_cast<uint8_t>(MouseTrig::RightDrag),
        static_cast<uint8_t>(MouseTrig::LeftDblClick),
        static_cast<uint8_t>(MouseTrig::MiddleClick),
        static_cast<uint8_t>(MouseTrig::RightClick),
        static_cast<uint8_t>(MouseTrig::X1Click),
        static_cast<uint8_t>(MouseTrig::X2Click),
        static_cast<uint8_t>(MouseTrig::LeftClick),
        static_cast<uint8_t>(MouseTrig::X1Drag),
        static_cast<uint8_t>(MouseTrig::X2Drag),
        static_cast<uint8_t>(MouseTrig::LeftRightChord),
    };
    for (uint8_t m1 = 0u; m1 < static_cast<uint8_t>(MouseMod::Count); ++m1) {
        const uint8_t m_mask = MouseModToMask(m1);
        for (const uint8_t trig : kTriggers) {
            if (!IsMouseModCompatibleWithTrigger(m1, trig)) continue;
            bool used = false;
            for (const auto& r : rules) {
                uint8_t r_mask = 0u, r_trig = 0u;
                CanonicalizeKey(r, r_mask, r_trig);
                if (r_mask == m_mask && r_trig == trig) {
                    used = true;
                    break;
                }
            }
            if (!used) {
                MouseGestureRule nr{};
                nr.mod1 = m1;
                nr.mod2 = 0u;
                nr.trigger = trig;
                nr.action_id.clear();
                rules.push_back(std::move(nr));
                return true;
            }
        }
    }
    return false;
}

void SyncWheelZoomModeRule(std::vector<MouseGestureRule>& rules, bool wheel_zoom_mode) {
    const std::string_view desired = wheel_zoom_mode ? "core.mouse.zoom" : "core.mouse.navigate";
    const uint8_t vwheel = static_cast<uint8_t>(MouseTrig::VerticalWheel);
    for (auto& r : rules) {
        uint8_t r_mask = 0u, r_trig = 0u;
        CanonicalizeKey(r, r_mask, r_trig);
        if (r_mask == 0u && r_trig == vwheel) {
            r.action_id.assign(desired);
            return;
        }
    }
    if (rules.size() < kMaxMouseGestureRules) {
        MouseGestureRule nr{};
        nr.trigger = vwheel;
        nr.action_id.assign(desired);
        rules.push_back(std::move(nr));
    }
}

} // namespace qv::core
