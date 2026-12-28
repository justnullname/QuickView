#pragma once
#include "viewer_book_mode.h"
#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_core/plugin_host.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/toolbar_view.h"
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace qv::app {

struct AppServices;
class ViewerSession;
class ViewerUiBridge;

// Pure testable helper: appends contributed toolbar items and non-conflicting keybindings.
struct ContributesApplyStats {
    size_t toolbar_added = 0u;
    size_t keybindings_added = 0u;
    size_t keybindings_skipped_conflict = 0u;
};

ContributesApplyStats ApplyPluginContributesToUi(const qv::core::IPluginHost& host,
                                                 qv::ui::ToolbarLayoutConfig& tb_layout,
                                                 qv::core::ConfigStore& config_store);

// Post-Frame-0 bridge owning plugin discovery, contributes binding, SVG icons, and OSD forwarding.
class ViewerPluginBridge {
public:
    static constexpr uint32_t kMsgPluginOsd = 9u; // WM_APP + 9 (avoids colliding with kMsgMetadataReady = 8u)

    void HydratePostFrame0(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void RescanPlugins(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void OpenPluginsDirectory(ViewerSession& session) noexcept;
    void BindToSession(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void RegisterContributedIcons(qv::rhi::ISdfUiBatcher& batcher,
                                  const qv::core::IPluginHost* host) noexcept;
    void HandlePendingOsdMessage(ViewerUiBridge& ui_bridge) noexcept;
    void SyncBookModeFromDecodeReady(ViewerSession& session,
                                     void (*orig_app_msg)(void*, uint32_t, uint64_t, int64_t),
                                     void* orig_ctx, uint32_t msg, uint64_t wp, int64_t lp) noexcept;
    void OnLanguageChanged(const qv::core::IPluginHost* host, std::string_view lang_bcp47) noexcept;
    void DetachCallbacks(qv::core::IPluginHost* host) noexcept;
    ViewerBookMode& BookMode() noexcept { return book_mode_; }
    const ViewerBookMode& BookMode() const noexcept { return book_mode_; }

private:
    struct PendingOsd {
        std::string text{};
        uint32_t    duration_ms = 2200u;
        float       progress_01 = -1.0f;
        bool        critical = false;
    };

    struct OsdCbCtx {
        ViewerPluginBridge* self = nullptr;
        void*               win = nullptr;
    };

    bool                    bound_ = false;
    bool                    icons_registered_ = false;
    OsdCbCtx                osd_cb_ctx_{};
    std::mutex              osd_mtx_;
    std::vector<PendingOsd> pending_osds_;
    ViewerBookMode          book_mode_{};
};

} // namespace qv::app
