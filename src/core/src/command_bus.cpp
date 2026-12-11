#include "qv_core/command_bus.h"
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qv::core {

namespace {

struct TransparentFnv1aHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : sv) { h ^= c; h *= 1099511628211ULL; }
        return static_cast<size_t>(h);
    }
};

struct TransparentEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
};

struct OwnedCommandStrings {
    std::string canonical_key, legacy_alias, title_i18n_key, icon_id;
};

struct SlotEntry {
    std::unique_ptr<OwnedCommandStrings> owned;
    CommandDesc                          desc{};
    CommandId                            legacy_id = kInvalidCommandId;
    uint16_t                             gen = 0u;
    bool                                 alive = false;
};

constexpr CommandId EncodeDenseId(uint16_t gen, size_t slot_idx) noexcept {
    return (static_cast<CommandId>(gen) << 16) | static_cast<CommandId>(slot_idx + 1u);
}

constexpr bool IsLegacySparseId(CommandId id) noexcept {
    return id != kInvalidCommandId && ((id >> 16) == 0u);
}

std::unique_ptr<OwnedCommandStrings> BuildOwnedStrings(const CommandDesc& desc) {
    auto owned = std::make_unique<OwnedCommandStrings>();
    if (desc.key.starts_with(kExtCommandPrefix)) {
        owned->canonical_key.assign(desc.key);
    } else if (desc.key.starts_with(kCoreCommandPrefix)) {
        owned->canonical_key.assign(desc.key);
        if (desc.key.size() > kCoreCommandPrefix.size()) {
            owned->legacy_alias.assign(desc.key.substr(kCoreCommandPrefix.size()));
        }
    } else {
        owned->canonical_key.reserve(kCoreCommandPrefix.size() + desc.key.size());
        owned->canonical_key.append(kCoreCommandPrefix);
        owned->canonical_key.append(desc.key);
        owned->legacy_alias.assign(desc.key);
    }
    owned->title_i18n_key.assign(desc.title_i18n_key);
    owned->icon_id.assign(desc.icon_id);
    return owned;
}

class CommandBusImpl final : public CommandBus {
public:
    CommandId RegisterCommand(const CommandDesc& desc) override {
        if (desc.key.empty()) return kInvalidCommandId;

        auto owned = BuildOwnedStrings(desc);
        const CommandId legacy_id = IsLegacySparseId(desc.id) ? desc.id : kInvalidCommandId;

        if (const auto it = key_to_slot_.find(std::string_view(owned->canonical_key)); it != key_to_slot_.end()) {
            const CommandId existing_id = it->second;
            auto& slot = slots_[static_cast<size_t>((existing_id & 0xFFFFu) - 1u)];
            // Erase old aliases BEFORE overwriting slot.owned to prevent dangling string_view keys.
            EraseAliasesLocked(slot);
            if (legacy_id != kInvalidCommandId && slot.legacy_id != legacy_id) {
                if (slot.legacy_id != kInvalidCommandId) EraseLegacyMapping(slot.legacy_id);
                slot.legacy_id = legacy_id;
                UpsertLegacyMapping(legacy_id, existing_id);
            }
            AssignSlotDesc(slot, existing_id, desc, std::move(owned));
            InsertAliasesLocked(slot, existing_id);
            RebuildLiveViews();
            ++revision_;
            return existing_id;
        }

        size_t slot_idx = 0u;
        if (!free_slots_.empty()) {
            slot_idx = static_cast<size_t>(free_slots_.back());
            free_slots_.pop_back();
        } else {
            if (slots_.size() >= 0xFFFFu) return kInvalidCommandId;
            slot_idx = slots_.size();
            slots_.emplace_back();
        }

        auto& slot = slots_[slot_idx];
        if (++slot.gen == 0u) slot.gen = 1u;
        const CommandId dense_id = EncodeDenseId(slot.gen, slot_idx);
        AssignSlotDesc(slot, dense_id, desc, std::move(owned));
        slot.legacy_id = legacy_id;
        slot.alive = true;

        InsertAliasesLocked(slot, dense_id);
        if (legacy_id != kInvalidCommandId) UpsertLegacyMapping(legacy_id, dense_id);
        RebuildLiveViews();
        ++revision_;
        return dense_id;
    }

    bool UnregisterByPrefix(std::string_view key_prefix) override {
        if (key_prefix.empty()) return false;
        bool removed_any = false;
        for (size_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            if (!slot.alive || !slot.owned) continue;
            const bool match = slot.owned->canonical_key.starts_with(key_prefix) ||
                               (!slot.owned->legacy_alias.empty() && slot.owned->legacy_alias.starts_with(key_prefix));
            if (!match) continue;
            EraseAliasesLocked(slot);
            if (slot.legacy_id != kInvalidCommandId) EraseLegacyMapping(slot.legacy_id);
            slot.alive = false;
            slot.legacy_id = kInvalidCommandId;
            slot.desc = CommandDesc{};
            slot.owned.reset();
            free_slots_.push_back(static_cast<CommandId>(i));
            removed_any = true;
        }
        if (removed_any) { RebuildLiveViews(); ++revision_; }
        return removed_any;
    }

    CommandId ResolveId(std::string_view key) const noexcept override {
        if (key.empty()) return kInvalidCommandId;
        const auto it = key_to_slot_.find(key);
        return (it != key_to_slot_.end()) ? it->second : kInvalidCommandId;
    }

    bool Dispatch(CommandId id, const CommandContext& ctx) override {
        const CommandDesc* cmd = FindById(id);
        return cmd && cmd->invoke && EvaluateMask(*cmd, ctx.active_when_mask) && cmd->invoke(cmd->user_ctx, ctx);
    }

    bool DispatchByKey(std::string_view key, const CommandContext& ctx) override {
        const CommandId id = ResolveId(key);
        return (id != kInvalidCommandId) && Dispatch(id, ctx);
    }

    bool IsEnabled(CommandId id, uint32_t active_when_mask) const noexcept override {
        const CommandDesc* cmd = FindById(id);
        return cmd && EvaluateMask(*cmd, active_when_mask);
    }

    CommandBadge QueryBadge(CommandId id, uint32_t active_when_mask) const noexcept override {
        const CommandDesc* cmd = FindById(id);
        return (cmd && cmd->query_badge) ? cmd->query_badge(cmd->user_ctx, active_when_mask) : CommandBadge{};
    }

    const CommandDesc* FindById(CommandId id) const noexcept override {
        const SlotEntry* slot = FindSlot(id);
        return slot ? &slot->desc : nullptr;
    }
    const CommandDesc* FindByKey(std::string_view key) const noexcept override { return FindById(ResolveId(key)); }
    std::span<const CommandDesc> AllCommands() const noexcept override { return live_views_; }
    void ForEachCommand(CommandVisitFn fn, void* user_ctx) const noexcept override {
        if (!fn) return;
        for (const auto& cmd : live_views_) fn(user_ctx, cmd);
    }
    uint64_t Revision() const noexcept override { return revision_; }

private:
    static void AssignSlotDesc(SlotEntry& slot, CommandId dense_id,
                               const CommandDesc& src, std::unique_ptr<OwnedCommandStrings> owned) noexcept {
        CommandDesc d = src;
        d.id = dense_id;
        d.key = owned->canonical_key;
        d.title_i18n_key = owned->title_i18n_key;
        d.icon_id = owned->icon_id;
        slot.owned = std::move(owned);
        slot.desc = d;
    }

    const SlotEntry* FindSlot(CommandId id) const noexcept {
        if (id == kInvalidCommandId) return nullptr;
        CommandId dense_id = id;
        if (IsLegacySparseId(id)) {
            dense_id = kInvalidCommandId;
            for (const auto& kv : legacy_id_to_slot_) {
                if (kv.first == id) { dense_id = kv.second; break; }
            }
            if (dense_id == kInvalidCommandId) return nullptr;
        }
        const uint16_t gen = static_cast<uint16_t>(dense_id >> 16);
        const uint32_t idx1 = dense_id & 0xFFFFu;
        if (idx1 == 0u || idx1 > slots_.size()) return nullptr;
        const auto& slot = slots_[idx1 - 1u];
        return (slot.alive && slot.gen == gen) ? &slot : nullptr;
    }

    void InsertAliasesLocked(const SlotEntry& slot, CommandId dense_id) {
        key_to_slot_[std::string_view(slot.owned->canonical_key)] = dense_id;
        if (!slot.owned->legacy_alias.empty()) key_to_slot_[std::string_view(slot.owned->legacy_alias)] = dense_id;
    }

    void EraseAliasesLocked(const SlotEntry& slot) noexcept {
        if (!slot.owned) return;
        key_to_slot_.erase(std::string_view(slot.owned->canonical_key));
        if (!slot.owned->legacy_alias.empty()) key_to_slot_.erase(std::string_view(slot.owned->legacy_alias));
    }

    void UpsertLegacyMapping(CommandId legacy_id, CommandId dense_id) {
        for (auto& kv : legacy_id_to_slot_) {
            if (kv.first == legacy_id) { kv.second = dense_id; return; }
        }
        legacy_id_to_slot_.emplace_back(legacy_id, dense_id);
    }

    void EraseLegacyMapping(CommandId legacy_id) noexcept {
        for (size_t i = 0; i < legacy_id_to_slot_.size(); ++i) {
            if (legacy_id_to_slot_[i].first == legacy_id) {
                legacy_id_to_slot_[i] = legacy_id_to_slot_.back();
                legacy_id_to_slot_.pop_back();
                return;
            }
        }
    }

    void RebuildLiveViews() {
        live_views_.clear();
        live_views_.reserve(slots_.size() - free_slots_.size());
        for (const auto& slot : slots_) if (slot.alive) live_views_.push_back(slot.desc);
    }

    static bool EvaluateMask(const CommandDesc& cmd, uint32_t active_mask) noexcept {
        return ((active_mask & cmd.required_mask) == cmd.required_mask) &&
               ((active_mask & cmd.forbidden_mask) == 0u);
    }

    std::vector<SlotEntry> slots_;
    std::vector<CommandId> free_slots_;
    std::unordered_map<std::string_view, CommandId, TransparentFnv1aHash, TransparentEq> key_to_slot_;
    std::vector<std::pair<CommandId, CommandId>> legacy_id_to_slot_;
    std::vector<CommandDesc> live_views_;
    uint64_t revision_ = 1u;
};

} // namespace

std::unique_ptr<CommandBus> CreateCommandBus() { return std::make_unique<CommandBusImpl>(); }

} // namespace qv::core
