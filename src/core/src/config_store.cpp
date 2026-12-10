#include "qv_core/config_store.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::core {

uint8_t OrderedItemList::VisibleCount() const noexcept {
    uint8_t n = 0;
    const uint8_t c = (std::min)(count, kMaxOrderedItems);
    for (uint8_t i = 0; i < c; ++i) {
        if (!IsHidden(order[i])) {
            ++n;
        }
    }
    return n;
}

void OrderedItemList::NormalizePartition() noexcept {
    const uint8_t c = (std::min)(count, kMaxOrderedItems);
    count = c;
    uint8_t tmp[kMaxOrderedItems]{};
    uint8_t out = 0;
    for (uint8_t i = 0; i < c; ++i) {
        if (!IsHidden(order[i])) {
            tmp[out++] = order[i];
        }
    }
    for (uint8_t i = 0; i < c; ++i) {
        if (IsHidden(order[i])) {
            tmp[out++] = order[i];
        }
    }
    if (c > 0) {
        std::memcpy(order, tmp, c);
    }
}

bool OrderedItemList::operator==(const OrderedItemList& o) const noexcept {
    if (count != o.count || hidden_mask != o.hidden_mask) return false;
    const uint8_t c = (std::min)(count, kMaxOrderedItems);
    for (uint8_t i = 0; i < c; ++i) {
        if (order[i] != o.order[i]) return false;
    }
    return true;
}

ConfigStore::ConfigStore() noexcept {
    domain_epochs_.fill(1u);
    ApplyDefaultsForStructuredFields(config_);
    EnforceInvariants();
}

void ConfigStore::ApplyDefaultsForStructuredFields(AppConfig& cfg) noexcept {
    cfg.window_geometry = WindowGeometry{};
    cfg.geometry_dirty = false;
    cfg.toolbar_layouts = ToolbarLayoutConfig{};
    cfg.context_menu_layout = ContextMenuLayoutConfig{};
    cfg.mouse_gestures.clear();
    cfg.hotkey_rules.clear();
    cfg.gesture_wheel_actions4 = {0, 0, 0, 0};
    cfg.gesture_wheel_actions8 = {0, 0, 0, 0};
}

void ConfigStore::ResetToDefaults() noexcept {
    config_ = AppConfig{};
    ApplyDefaultsForStructuredFields(config_);
    CommitMutation(kDomAll);
}

void ConfigStore::ClampScalarFields(AppConfig& cfg) noexcept {
#define QV_CFG_BOOL(field, group, key, def_val, scope, domain)
#define QV_CFG_STR(field, group, key, def_val, scope, domain)
#define QV_CFG_INT(field, group, key, def_val, min_v, max_v, scope, domain) \
    cfg.field = std::clamp<int32_t>(cfg.field, (min_v), (max_v));
#define QV_CFG_UINT(field, group, key, def_val, min_v, max_v, scope, domain) \
    cfg.field = std::clamp<uint32_t>(cfg.field, (min_v), (max_v));
#define QV_CFG_FLOAT(field, group, key, def_val, min_v, max_v, scope, domain) \
    if (!std::isfinite(cfg.field)) {                                          \
        cfg.field = (def_val);                                                \
    } else {                                                                  \
        cfg.field = std::clamp<float>(cfg.field, (min_v), (max_v));           \
    }
#include "qv_core/config_fields.def"
#undef QV_CFG_BOOL
#undef QV_CFG_INT
#undef QV_CFG_UINT
#undef QV_CFG_FLOAT
#undef QV_CFG_STR
}

void ConfigStore::EnforceInvariants() noexcept {
    ClampScalarFields(config_);

    // Gallery backdrop opacity: (0, 10) collapses to 0 (follow global).
    if (config_.gallery_backdrop_opacity > 0.0f && config_.gallery_backdrop_opacity < 10.0f) {
        config_.gallery_backdrop_opacity = 0.0f;
    }
    // Gallery thumbnail size: 0 = Auto, otherwise 80..300.
    if (config_.gallery_thumbnail_size > 0 && config_.gallery_thumbnail_size < 80) {
        config_.gallery_thumbnail_size = 80;
    }
    // Empty language falls back to "auto".
    if (config_.language_bcp47.empty()) {
        config_.language_bcp47 = "auto";
    }

    // Window geometry positive & upper bounds.
    if (config_.window_geometry.width < 100) config_.window_geometry.width = 1280;
    if (config_.window_geometry.height < 100) config_.window_geometry.height = 800;
    if (config_.window_geometry.width > 16384) config_.window_geometry.width = 16384;
    if (config_.window_geometry.height > 16384) config_.window_geometry.height = 16384;

    // Structured layout invariants.
    for (auto& m : config_.toolbar_layouts.modes) {
        m.NormalizePartition();
    }
    config_.context_menu_layout.items.NormalizePartition();
    if (config_.context_menu_layout.top_count > kMaxContextTopActions) {
        config_.context_menu_layout.top_count = kMaxContextTopActions;
    }

    // Contract #2: MSIX & Portable install-form invariants.
    if (config_.msix_packaged) {
        config_.portable_mode = false;
        config_.check_updates = false;
    }
    if (config_.portable_mode) {
        config_.file_assoc_auto_repair = false;
    }
}

uint32_t ConfigStore::DomainEpoch(ConfigDomain domain) const noexcept {
    const uint32_t mask = static_cast<uint32_t>(domain);
    if (mask == 0u) return 0u;
    uint32_t max_ep = 0u;
    for (size_t i = 0; i < kConfigDomainCount; ++i) {
        if ((mask & (1u << i)) != 0u) {
            if (domain_epochs_[i] > max_ep) {
                max_ep = domain_epochs_[i];
            }
        }
    }
    return max_ep;
}

void ConfigStore::CommitMutation(uint32_t domain_mask) noexcept {
    EnforceInvariants();
    if (domain_mask == kDomNone) return;
    ++epoch_;
    for (size_t i = 0; i < kConfigDomainCount; ++i) {
        if ((domain_mask & (1u << i)) != 0u) {
            ++domain_epochs_[i];
        }
    }
}

} // namespace qv::core
