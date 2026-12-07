#include "qv_core/command_bus.h"
#include <memory>
#include <string>
#include <vector>

namespace qv::core {

namespace {

// Owns heap-stable strings so CommandDesc views never dangle across vector reallocations
// or plugin manifest rescans.
struct OwnedCommandStrings {
    std::string key;
    std::string title_i18n_key;
    std::string icon_id;
};

class CommandBusImpl final : public CommandBus {
public:
    CommandId RegisterCommand(const CommandDesc& desc) override {
        if (desc.key.empty()) {
            return kInvalidCommandId;
        }

        // Replace existing entry with same key in-place if present.
        for (size_t i = 0; i < views_.size(); ++i) {
            if (views_[i].key == desc.key) {
                auto owned = std::make_unique<OwnedCommandStrings>();
                owned->key.assign(desc.key);
                owned->title_i18n_key.assign(desc.title_i18n_key);
                owned->icon_id.assign(desc.icon_id);

                CommandDesc updated = desc;
                updated.id = views_[i].id;
                updated.key = owned->key;
                updated.title_i18n_key = owned->title_i18n_key;
                updated.icon_id = owned->icon_id;

                storage_[i] = std::move(owned);
                views_[i] = updated;
                return updated.id;
            }
        }

        const CommandId assigned_id = (desc.id != kInvalidCommandId) ? desc.id : next_id_++;
        if (assigned_id >= next_id_) {
            next_id_ = assigned_id + 1;
        }

        auto owned = std::make_unique<OwnedCommandStrings>();
        owned->key.assign(desc.key);
        owned->title_i18n_key.assign(desc.title_i18n_key);
        owned->icon_id.assign(desc.icon_id);

        CommandDesc stored = desc;
        stored.id = assigned_id;
        stored.key = owned->key;
        stored.title_i18n_key = owned->title_i18n_key;
        stored.icon_id = owned->icon_id;

        storage_.push_back(std::move(owned));
        views_.push_back(stored);
        return assigned_id;
    }

    bool UnregisterByPrefix(std::string_view key_prefix) override {
        if (key_prefix.empty()) return false;
        bool removed_any = false;
        size_t write_idx = 0;
        for (size_t i = 0; i < views_.size(); ++i) {
            if (views_[i].key.starts_with(key_prefix)) {
                removed_any = true;
                continue;
            }
            if (write_idx != i) {
                storage_[write_idx] = std::move(storage_[i]);
                views_[write_idx] = views_[i];
            }
            ++write_idx;
        }
        storage_.resize(write_idx);
        views_.resize(write_idx);
        return removed_any;
    }

    bool Dispatch(CommandId id, const CommandContext& ctx) override {
        const CommandDesc* cmd = FindById(id);
        if (!cmd || !cmd->invoke) return false;
        if (!EvaluateMask(*cmd, ctx.active_when_mask)) return false;
        return cmd->invoke(cmd->user_ctx, ctx);
    }

    bool DispatchByKey(std::string_view key, const CommandContext& ctx) override {
        const CommandDesc* cmd = FindByKey(key);
        if (!cmd || !cmd->invoke) return false;
        if (!EvaluateMask(*cmd, ctx.active_when_mask)) return false;
        return cmd->invoke(cmd->user_ctx, ctx);
    }

    bool IsEnabled(CommandId id, uint32_t active_when_mask) const noexcept override {
        const CommandDesc* cmd = FindById(id);
        if (!cmd) return false;
        return EvaluateMask(*cmd, active_when_mask);
    }

    CommandBadge QueryBadge(CommandId id, uint32_t active_when_mask) const noexcept override {
        const CommandDesc* cmd = FindById(id);
        if (!cmd || !cmd->query_badge) return {};
        return cmd->query_badge(cmd->user_ctx, active_when_mask);
    }

    const CommandDesc* FindById(CommandId id) const noexcept override {
        for (const auto& cmd : views_) {
            if (cmd.id == id) return &cmd;
        }
        return nullptr;
    }

    const CommandDesc* FindByKey(std::string_view key) const noexcept override {
        for (const auto& cmd : views_) {
            if (cmd.key == key) return &cmd;
        }
        return nullptr;
    }

    std::span<const CommandDesc> AllCommands() const noexcept override {
        return views_;
    }

private:
    static bool EvaluateMask(const CommandDesc& cmd, uint32_t active_mask) noexcept {
        if ((active_mask & cmd.required_mask) != cmd.required_mask) {
            return false;
        }
        if ((active_mask & cmd.forbidden_mask) != 0) {
            return false;
        }
        return true;
    }

    std::vector<std::unique_ptr<OwnedCommandStrings>> storage_;
    std::vector<CommandDesc>                          views_;
    CommandId                                         next_id_ = 1;
};

} // namespace

std::unique_ptr<CommandBus> CreateCommandBus() {
    return std::make_unique<CommandBusImpl>();
}

} // namespace qv::core
