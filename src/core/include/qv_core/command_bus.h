#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace qv::core {

// Dense 1-based generational slot handle: (gen << 16) | (slot_idx + 1). 0 is invalid.
// Legacy sparse IDs (high 16 bits == 0, e.g. 1002..2113) bridge via legacy_id_to_slot_.
using CommandId = uint32_t;
inline constexpr CommandId kInvalidCommandId = 0u;

inline constexpr std::string_view kCoreCommandPrefix = "core.";
inline constexpr std::string_view kExtCommandPrefix  = "ext.";

// Context predicate bitmask evaluated each state tick (no string parsing on hot path).
enum WhenMask : uint32_t {
    WHEN_NONE            = 0,
    WHEN_HAS_IMAGE       = 1u << 0,
    WHEN_IS_ANIMATED     = 1u << 1,
    WHEN_IS_MULTIPAGE    = 1u << 2,
    WHEN_IS_BOOK_MODE    = 1u << 3,
    WHEN_IS_COMPARE_MODE = 1u << 4,
    WHEN_IS_CROP_MODE    = 1u << 5,
    WHEN_IS_OCR_MODE     = 1u << 6,
    WHEN_IS_OVERLAY_MODE = 1u << 7,
    WHEN_IS_GALLERY_OPEN = 1u << 8,
    WHEN_IS_DIRTY        = 1u << 9,
    WHEN_IS_READONLY     = 1u << 10,
    WHEN_HAS_RAW_OR_PAIR = 1u << 11,
    WHEN_HAS_UNDO        = 1u << 12,
    WHEN_IS_HDR_ACTIVE   = 1u << 13,
    WHEN_EXT_MISMATCH    = 1u << 14,
};

enum class CommandGroup : uint8_t {
    File, View, Transform, Navigate, Playback, Compare, Tools, Plugin, System
};

struct CommandContext {
    uint64_t         window_id = 0;
    uint32_t         active_when_mask = WHEN_NONE;
    std::string_view active_file_utf8{};
    std::string_view param_json_utf8{};
};

struct CommandBadge {
    uint32_t count = 0;      // 0 = hidden, >99 displays "99+"
    bool     highlight = false;
    bool     checked = false;
};

struct CommandDesc;

using CommandInvokeFn = bool (*)(void* user_ctx, const CommandContext& ctx);
using CommandBadgeFn  = CommandBadge (*)(void* user_ctx, uint32_t active_when_mask);
using CommandVisitFn  = void (*)(void* user_ctx, const CommandDesc& desc);

// Registration input descriptor. CommandBus normalizes unprefixed built-in keys
// to "core.<key>" and owns heap-stable strings internally.
struct CommandDesc {
    CommandId        id = kInvalidCommandId; // Optional legacy sparse ID (bridged) or 0 for auto-slot
    std::string_view key{};                  // Canonical "core.*" / "ext.<plugin_id>.*" or unprefixed
    std::string_view title_i18n_key{};
    std::string_view icon_id{};
    CommandGroup     group = CommandGroup::System;
    uint32_t         required_mask = WHEN_NONE;
    uint32_t         forbidden_mask = WHEN_NONE;
    CommandInvokeFn  invoke = nullptr;
    CommandBadgeFn   query_badge = nullptr;
    void*            user_ctx = nullptr;
};

class CommandBus {
public:
    virtual ~CommandBus() = default;

    // Registers or updates a command in-place. Returns the dense generational CommandId.
    // If desc.id != 0 (legacy sparse ID), binds legacy_id_to_slot_[desc.id] = dense_id.
    // If desc.key lacks "core."/"ext.", canonicalizes to "core.<key>" and indexes both aliases.
    virtual CommandId RegisterCommand(const CommandDesc& desc) = 0;

    // Tombstones matching slots and pushes them to free_slots_ (zero shifting of live slots).
    virtual bool UnregisterByPrefix(std::string_view key_prefix) = 0;

    // O(1) canonical or legacy-alias string key -> dense slot CommandId (0 if missing).
    virtual CommandId ResolveId(std::string_view key) const noexcept = 0;

    // O(1) hot-path dispatch/query via dense slot index (with legacy_id_to_slot_ fallback).
    virtual bool Dispatch(CommandId id, const CommandContext& ctx) = 0;
    virtual bool DispatchByKey(std::string_view key, const CommandContext& ctx) = 0;
    virtual bool IsEnabled(CommandId id, uint32_t active_when_mask) const noexcept = 0;
    virtual CommandBadge QueryBadge(CommandId id, uint32_t active_when_mask) const noexcept = 0;

    virtual const CommandDesc* FindById(CommandId id) const noexcept = 0;
    virtual const CommandDesc* FindByKey(std::string_view key) const noexcept = 0;

    // Contiguous live snapshot (rebuilt only on register/unregister) + zero-alloc visitor.
    virtual std::span<const CommandDesc> AllCommands() const noexcept = 0;
    virtual void ForEachCommand(CommandVisitFn fn, void* user_ctx) const noexcept = 0;

    // Monotonic revision bumped on every register/unregister for UI slot cache invalidation.
    virtual uint64_t Revision() const noexcept = 0;
};

std::unique_ptr<CommandBus> CreateCommandBus();

} // namespace qv::core
