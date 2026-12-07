#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace qv::core {

using CommandId = uint32_t;
inline constexpr CommandId kInvalidCommandId = 0;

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

using CommandInvokeFn = bool (*)(void* user_ctx, const CommandContext& ctx);
using CommandBadgeFn  = CommandBadge (*)(void* user_ctx, uint32_t active_when_mask);

// Registration input descriptor. CommandBus copies and owns all string storage internally
// so plugin rescans never leave dangling std::string_view references.
struct CommandDesc {
    CommandId        id = kInvalidCommandId;
    std::string_view key{};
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
    // Copies strings into internal stable storage; returned CommandDesc views remain valid until unregister.
    virtual CommandId RegisterCommand(const CommandDesc& desc) = 0;
    virtual bool UnregisterByPrefix(std::string_view key_prefix) = 0;
    virtual bool Dispatch(CommandId id, const CommandContext& ctx) = 0;
    virtual bool DispatchByKey(std::string_view key, const CommandContext& ctx) = 0;
    virtual bool IsEnabled(CommandId id, uint32_t active_when_mask) const noexcept = 0;
    virtual CommandBadge QueryBadge(CommandId id, uint32_t active_when_mask) const noexcept = 0;
    virtual const CommandDesc* FindById(CommandId id) const noexcept = 0;
    virtual const CommandDesc* FindByKey(std::string_view key) const noexcept = 0;
    virtual std::span<const CommandDesc> AllCommands() const noexcept = 0;
};

std::unique_ptr<CommandBus> CreateCommandBus();

} // namespace qv::core
