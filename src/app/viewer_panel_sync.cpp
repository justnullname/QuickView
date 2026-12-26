#include "viewer_panel_sync.h"
#include "viewer_config_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <algorithm>

namespace qv::app {

qv::ui::Language ViewerUiBridge::ActiveLanguage() const noexcept {
    return config_bridge_ ? config_bridge_->Tokens().resolved_language : qv::ui::Language::EnUs;
}

const qv::core::AppConfig* ViewerUiBridge::ActiveConfig() const noexcept {
    return providers_.services ? &providers_.services->config_store.Config() : nullptr;
}

const qv::ui::UiTokens* ViewerUiBridge::ActiveTokens() const noexcept {
    return config_bridge_ ? &config_bridge_->Tokens() : nullptr;
}

void ViewerUiBridge::FlushPanelWritebacks(const qv::ui::UiPointerOutcome* outcome) noexcept {
    if (panel_sync_ && providers_.services) {
        panel_sync_->FlushWritebacks(providers_.services->config_store, ui_root_, outcome);
    }
}

void ViewerPanelSync::SyncFromConfigStore(qv::core::ConfigStore& store,
                                          qv::ui::UiRoot& root,
                                          qv::ui::Language resolved_lang,
                                          bool& io_toolbar_pinned,
                                          bool env_toolbar_pin,
                                          bool env_all_open,
                                          qv::core::InputArbiter* arbiter,
                                          uint32_t sys_dblclick_ms) noexcept {
    const auto& cfg = store.Config();
    const uint32_t tb_ep = store.DomainEpoch(qv::core::kDomToolbar);
    const uint32_t in_ep = store.DomainEpoch(qv::core::kDomInfoPanel);
    const uint32_t mm_ep = store.DomainEpoch(qv::core::kDomMinimap);
    const uint32_t ga_ep = store.DomainEpoch(qv::core::kDomGallery);
    const uint32_t tk_ep = store.DomainEpoch(qv::core::kDomUiTokens);
    const uint32_t ct_ep = store.DomainEpoch(qv::core::kDomControls);

    if (!initialized_ || tb_ep != last_toolbar_epoch_) {
        last_toolbar_epoch_ = tb_ep;
        root.Toolbar().LayoutConfig().ApplyConfigLayout(cfg.toolbar_layouts);
        root.Osd().SetEnabled(cfg.show_osd);
        io_toolbar_pinned = env_toolbar_pin || env_all_open || cfg.lock_bottom_toolbar;
        if (io_toolbar_pinned) {
            root.Toolbar().ForceShowNow();
        }
    }

    if (!initialized_ || in_ep != last_info_epoch_) {
        last_info_epoch_ = in_ep;
        root.Info().ApplyConfig(cfg, !initialized_ && !env_all_open);
    }

    if (!initialized_ || mm_ep != last_minimap_epoch_) {
        last_minimap_epoch_ = mm_ep;
        root.Minimap().ApplyConfig(cfg);
    }

    if (!initialized_ || ga_ep != last_gallery_epoch_) {
        last_gallery_epoch_ = ga_ep;
        if (!env_all_open) {
            root.Gallery().ApplyConfig(cfg, !initialized_);
        }
    }

    if (!initialized_ || tk_ep != last_tokens_epoch_) {
        last_tokens_epoch_ = tk_ep;
        root.Info().SetLanguage(resolved_lang);
    }

    if (arbiter && (!controls_synced_ || ct_ep != last_controls_epoch_)) {
        controls_synced_ = true;
        last_controls_epoch_ = ct_ep;
        qv::core::InputArbiterConfig acfg{};
        acfg.double_click_delay_ms = static_cast<uint32_t>(
            std::clamp(cfg.split_nav_dblclick_delay_ms, 100, 500));
        acfg.sys_dblclick_ms = (sys_dblclick_ms > 0u) ? sys_dblclick_ms : 500u;
        acfg.gesture_sector_count = (cfg.gesture_wheel_mode == 1) ? 8u : 4u;
        acfg.gesture_cancel_radius_dip = 28.0f;
        acfg.gesture_wheel_radius_dip = (cfg.gesture_wheel_mode == 1) ? 138.0f : 114.0f;
        acfg.enable_gesture_wheel = true;
        for (const auto& rule : cfg.mouse_gestures) {
            if (rule.mod1 == 0 && rule.mod2 == 0 &&
                (rule.action_id == "core.view.zoom" || rule.action_id == "view.zoom")) {
                acfg.enable_gesture_wheel = false;
            }
        }
        arbiter->SetConfig(acfg);
        root.Gallery().SetDoubleClickWindowMs(acfg.sys_dblclick_ms);
    }

    initialized_ = true;
}

void ViewerPanelSync::FlushWritebacks(qv::core::ConfigStore& store,
                                      qv::ui::UiRoot& root,
                                      const qv::ui::UiPointerOutcome* outcome) noexcept {
    if (outcome && outcome->info_dock_changed) {
        store.Mutate(qv::core::kDomInfoPanel, [&](qv::core::AppConfig& cfg) {
            cfg.info_panel_align_x = static_cast<int32_t>(outcome->info_align_x);
            cfg.info_panel_align_y = static_cast<int32_t>(outcome->info_align_y);
            cfg.info_panel_x = outcome->info_offset_x_dp;
            cfg.info_panel_y = outcome->info_offset_y_dp;
        });
        last_info_epoch_ = store.DomainEpoch(qv::core::kDomInfoPanel);
    }

    if (outcome && (outcome->minimap_dock_changed || outcome->minimap_closed)) {
        store.Mutate(qv::core::kDomMinimap, [&](qv::core::AppConfig& cfg) {
            cfg.navigator_align_x = static_cast<int32_t>(root.Minimap().AlignX());
            cfg.navigator_align_y = static_cast<int32_t>(root.Minimap().AlignY());
            cfg.navigator_offset_x = root.Minimap().OffsetXDp();
            cfg.navigator_offset_y = root.Minimap().OffsetYDp();
        });
        last_minimap_epoch_ = store.DomainEpoch(qv::core::kDomMinimap);
    }

    qv::ui::GalleryPendingWriteback wb{};
    if (root.Gallery().ConsumePendingConfigWriteback(wb)) {
        store.Mutate(qv::core::kDomGallery, [&](qv::core::AppConfig& cfg) {
            if (wb.thumb_size_dirty) cfg.gallery_thumbnail_size = wb.thumb_size_px;
            if (wb.view_style_dirty) cfg.gallery_view_style = wb.view_style;
            if (wb.pin_dirty) cfg.show_filmstrip = wb.always_show_filmstrip;
            if (wb.filmstrip_height_dirty) cfg.gallery_filmstrip_height = wb.filmstrip_height_dp;
        });
        last_gallery_epoch_ = store.DomainEpoch(qv::core::kDomGallery);
    }
}

void ViewerPanelSync::WriteToolbarPinned(qv::core::ConfigStore& store, bool pinned) noexcept {
    store.Mutate(qv::core::kDomToolbar, [&](qv::core::AppConfig& cfg) {
        cfg.lock_bottom_toolbar = pinned;
    });
    last_toolbar_epoch_ = store.DomainEpoch(qv::core::kDomToolbar);
}

} // namespace qv::app
