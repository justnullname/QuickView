#pragma once
#include "qv_core/config_store.h"
#include "qv_ui/ui_root.h"
#include <cstdint>

namespace qv::app {

// Dedicated collaborator syncing ConfigStore domain epochs <-> 4 UI panels
// (Toolbar/OSD, InfoPanel, Minimap, Gallery/Filmstrip) and persisting interactive writebacks.
class ViewerPanelSync {
public:
    void SyncFromConfigStore(qv::core::ConfigStore& store,
                             qv::ui::UiRoot& root,
                             qv::ui::Language resolved_lang,
                             bool& io_toolbar_pinned,
                             bool env_toolbar_pin,
                             bool env_all_open) noexcept;

    void FlushWritebacks(qv::core::ConfigStore& store,
                         qv::ui::UiRoot& root,
                         const qv::ui::UiPointerOutcome* outcome) noexcept;

    void WriteToolbarPinned(qv::core::ConfigStore& store, bool pinned) noexcept;

private:
    bool     initialized_ = false;
    uint32_t last_toolbar_epoch_ = 0u;
    uint32_t last_info_epoch_ = 0u;
    uint32_t last_minimap_epoch_ = 0u;
    uint32_t last_gallery_epoch_ = 0u;
    uint32_t last_tokens_epoch_ = 0u;
};

} // namespace qv::app
