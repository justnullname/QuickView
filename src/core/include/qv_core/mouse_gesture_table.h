#pragma once
#include "qv_core/config_store.h"
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace qv::core {

// Modifier enum mirroring legacy v6 MouseModifier numeric values for JSON compatibility.
enum class MouseMod : uint8_t {
    None       = 0,
    Ctrl       = 1,
    Shift      = 2,
    Alt        = 3,
    HoldLeft   = 4,
    HoldRight  = 5,
    HoldMiddle = 6,
    HoldX1     = 7,
    HoldX2     = 8,
    Count      = 9
};

namespace MouseModMask {
inline constexpr uint8_t kNone       = 0u;
inline constexpr uint8_t kCtrl       = 1u << 0;
inline constexpr uint8_t kShift      = 1u << 1;
inline constexpr uint8_t kAlt        = 1u << 2;
inline constexpr uint8_t kHoldLeft   = 1u << 3;
inline constexpr uint8_t kHoldRight  = 1u << 4;
inline constexpr uint8_t kHoldMiddle = 1u << 5;
inline constexpr uint8_t kHoldX1     = 1u << 6;
inline constexpr uint8_t kHoldX2     = 1u << 7;
} // namespace MouseModMask

// Trigger enum mirroring legacy v6 MouseTrigger numeric values for JSON compatibility.
enum class MouseTrig : uint8_t {
    LeftDrag        = 0,
    MiddleDrag      = 1,
    RightDrag       = 2,
    LeftDblClick    = 3,
    MiddleClick     = 4,
    RightClick      = 5,
    X1Click         = 6,
    X2Click         = 7,
    VerticalWheel   = 8,
    HorizontalWheel = 9,
    RightHoldWheel  = 10, // Legacy alias -> normalized to HoldRight + VerticalWheel
    LeftClick       = 11,
    X1Drag          = 12,
    X2Drag          = 13,
    LeftRightChord  = 14,
    Count           = 15
};

enum class MouseGesturePreset : uint8_t {
    Default        = 0,
    StandardViewer = 1,
    MinimalBrowser = 2
};

inline constexpr size_t kMaxMouseGestureRules = 128u;

// Pure modifier bit conversion helpers.
uint8_t MouseModToMask(uint8_t mod) noexcept;
uint8_t GetMouseRuleModMask(const MouseGestureRule& rule) noexcept;

// Normalizes legacy RightHoldWheel trigger into HoldRight + VerticalWheel.
void NormalizeMouseGestureRule(MouseGestureRule& rule) noexcept;
void NormalizeMouseGestureRules(std::vector<MouseGestureRule>& rules) noexcept;

// Replaces out with one of the 3 classic presets using strictly wired v7 action IDs.
void PopulateMouseGesturePreset(MouseGesturePreset preset, std::vector<MouseGestureRule>& out);

// Populates Default preset when empty and normalizes any legacy RightHoldWheel entries.
void EnsureMouseGesturesPopulated(std::vector<MouseGestureRule>& rules);

// Returns 0=Default, 1=StandardViewer, 2=MinimalBrowser, or 3=Custom.
int32_t DetectMouseGesturePreset(std::span<const MouseGestureRule> rules) noexcept;

// Trigger classification helpers.
bool IsMouseDragTrigger(uint8_t trigger) noexcept;
bool IsMouseWheelTrigger(uint8_t trigger) noexcept;

// Compatibility guards preventing physical self-conflicts and mismatched action kinds.
bool IsMouseModCompatibleWithTrigger(uint8_t mod, uint8_t trigger) noexcept;
bool IsMouseActionCompatibleWithTrigger(std::string_view action_id, uint8_t trigger) noexcept;

// Canonical wired action lists per trigger category (empty string "" represents None/Unbound).
std::span<const std::string_view> DragMouseActionIds() noexcept;
std::span<const std::string_view> WheelMouseActionIds() noexcept;
std::span<const std::string_view> ClickMouseActionIds() noexcept;

// Zero-allocation linear lookup over rules (~14 entries) with exact mod bitmask match.
std::string_view ResolveMouseGesture(std::span<const MouseGestureRule> rules,
                                     uint8_t held_mod_mask,
                                     uint8_t trigger) noexcept;

// Finds first unused compatible (mod1, 0, trigger) rule slot and appends it with action_id="".
bool AddUnusedMouseGestureRule(std::vector<MouseGestureRule>& rules);

// Synchronizes unmodified VerticalWheel rule when user toggles wheel_zoom_mode.
void SyncWheelZoomModeRule(std::vector<MouseGestureRule>& rules, bool wheel_zoom_mode);

} // namespace qv::core
