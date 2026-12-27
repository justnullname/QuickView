#pragma once
#include "qv_core/config_store.h"
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace qv::core {

// Modifier bits matching HotkeyRule::modifiers (Win-independent; masks out bit3=Win on match).
inline constexpr uint8_t kHkModNone  = 0u;
inline constexpr uint8_t kHkModCtrl  = 1u << 0;
inline constexpr uint8_t kHkModShift = 1u << 1;
inline constexpr uint8_t kHkModAlt   = 1u << 2;
inline constexpr uint8_t kHkModMask  = 0x07u;

// Win32-compatible pure virtual-key constants (ZERO <windows.h>).
inline constexpr uint16_t kVkBack      = 0x08u;
inline constexpr uint16_t kVkTab       = 0x09u;
inline constexpr uint16_t kVkReturn    = 0x0Du;
inline constexpr uint16_t kVkShift     = 0x10u;
inline constexpr uint16_t kVkControl   = 0x11u;
inline constexpr uint16_t kVkMenu      = 0x12u;
inline constexpr uint16_t kVkEscape    = 0x1Bu;
inline constexpr uint16_t kVkSpace     = 0x20u;
inline constexpr uint16_t kVkPageUp    = 0x21u;
inline constexpr uint16_t kVkPageDown  = 0x22u;
inline constexpr uint16_t kVkEnd       = 0x23u;
inline constexpr uint16_t kVkHome      = 0x24u;
inline constexpr uint16_t kVkLeft      = 0x25u;
inline constexpr uint16_t kVkUp        = 0x26u;
inline constexpr uint16_t kVkRight     = 0x27u;
inline constexpr uint16_t kVkDown      = 0x28u;
inline constexpr uint16_t kVkInsert    = 0x2Du;
inline constexpr uint16_t kVkDelete    = 0x2Eu;
inline constexpr uint16_t kVkLWin      = 0x5Bu;
inline constexpr uint16_t kVkRWin      = 0x5Cu;
inline constexpr uint16_t kVkApps      = 0x5Du;
inline constexpr uint16_t kVkF1        = 0x70u;
inline constexpr uint16_t kVkF10       = 0x79u;
inline constexpr uint16_t kVkF11       = 0x7Au;
inline constexpr uint16_t kVkF12       = 0x7Bu;
inline constexpr uint16_t kVkLShift    = 0xA0u;
inline constexpr uint16_t kVkRShift    = 0xA1u;
inline constexpr uint16_t kVkLControl  = 0xA2u;
inline constexpr uint16_t kVkRControl  = 0xA3u;
inline constexpr uint16_t kVkLMenu     = 0xA4u;
inline constexpr uint16_t kVkRMenu     = 0xA5u;
inline constexpr uint16_t kVkOem1      = 0xBAu; // ;:
inline constexpr uint16_t kVkOemPlus   = 0xBBu; // =+
inline constexpr uint16_t kVkOemComma  = 0xBCu; // ,<
inline constexpr uint16_t kVkOemMinus  = 0xBDu; // -_
inline constexpr uint16_t kVkOemPeriod = 0xBEu; // .>
inline constexpr uint16_t kVkOem2      = 0xBFu; // /?
inline constexpr uint16_t kVkOem3      = 0xC0u; // `~
inline constexpr uint16_t kVkOem4      = 0xDBu; // [{
inline constexpr uint16_t kVkOem5      = 0xDCu; // \|
inline constexpr uint16_t kVkOem6      = 0xDDu; // ]}
inline constexpr uint16_t kVkOem7      = 0xDEu; // '"

struct DefaultHotkeyEntry {
    std::string_view action_id{};
    uint16_t         vk = 0u;
    uint8_t          modifiers = 0u;
};

struct HotkeyBindOutcome {
    bool             changed = false;
    bool             cleared_conflict = false;
    std::string_view conflicted_action{};
};

// Canonical table of all real, wired v7 built-in commands (zero dead M4/M5 entries).
std::span<const DefaultHotkeyEntry> DefaultHotkeyTable() noexcept;

// Finds a built-in command's default binding (nullptr for unknown / ext.* commands).
const DefaultHotkeyEntry* FindDefaultHotkey(std::string_view action_id) noexcept;

// Replaces out with canonical default hotkey rules.
void PopulateDefaultHotkeyRules(std::vector<HotkeyRule>& out);

// Populates defaults ONLY when rules is empty (preserves intentional vk == 0 unbinds).
void EnsureHotkeyRulesPopulated(std::vector<HotkeyRule>& rules);

// Zero-allocation linear lookup over rules (~26 entries). Works for "core.*" and "ext.*".
std::string_view ResolveHotkeyAction(std::span<const HotkeyRule> rules,
                                     uint16_t vk,
                                     uint8_t mods) noexcept;

// Zero-allocation lookup by canonical action_id (nullptr if absent).
const HotkeyRule* FindHotkeyRuleByAction(std::span<const HotkeyRule> rules,
                                         std::string_view action_id) noexcept;

inline constexpr size_t kMaxHotkeysPerAction = 4u;

// Updates or appends primary binding for action_id. If vk == 0, clears all bindings
// for action_id to a single tombstone (vk=0, mods=0). If vk != 0 and another action
// owns (vk, mods), strips it from that owner and reports cleared_conflict=true.
HotkeyBindOutcome SetHotkeyBinding(std::vector<HotkeyRule>& rules,
                                   std::string_view action_id,
                                   uint16_t vk,
                                   uint8_t mods);

// Zero-allocation collector returning all non-zero bindings for action_id (up to 4).
size_t CollectHotkeysForAction(std::span<const HotkeyRule> rules,
                               std::string_view action_id,
                               HotkeyRule out[kMaxHotkeysPerAction]) noexcept;

// Adds an additional binding for action_id (up to kMaxHotkeysPerAction; replaces 4th if full).
// Ignores vk == 0 and duplicates; strips conflicts from other actions safely.
HotkeyBindOutcome AddHotkeyBinding(std::vector<HotkeyRule>& rules,
                                   std::string_view action_id,
                                   uint16_t vk,
                                   uint8_t mods);

// Removes a specific (vk, mods) binding for action_id. Preserves a single vk=0 tombstone
// if it was the last rule for action_id so EnsureHotkeyRulesPopulated never resurrects defaults.
bool RemoveHotkeyBinding(std::vector<HotkeyRule>& rules,
                         std::string_view action_id,
                         uint16_t vk,
                         uint8_t mods);

// Removes all rules for action_id and restores its canonical default binding (if any).
bool ResetActionHotkeysToDefault(std::vector<HotkeyRule>& rules,
                                 std::string_view action_id);

// Returns true when the non-zero (vk, mods) binding set for action_id differs from default.
bool IsActionHotkeysModified(std::span<const HotkeyRule> rules,
                             std::string_view action_id) noexcept;

// Returns true for modifier-only virtual keys that cannot complete a hotkey capture.
bool IsModifierOnlyVk(uint16_t vk) noexcept;

// Zero-allocation shortcut label formatter (e.g. "Ctrl+Shift+O", "Ctrl+,", "F11", "Del").
// Returns empty view when vk == 0.
std::string_view FormatHotkeyLabel(uint16_t vk, uint8_t mods, char buf[48]) noexcept;

} // namespace qv::core
