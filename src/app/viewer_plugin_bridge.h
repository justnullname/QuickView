#pragma once
#include "viewer_book_mode.h"
#include "viewer_ocr_bridge.h"
#include "viewer_sr_bridge.h"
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
    void OnPluginConfigChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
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
    ViewerSrBridge& SrBridge() noexcept { return sr_bridge_; }
    const ViewerSrBridge& SrBridge() const noexcept { return sr_bridge_; }
    ViewerOcrBridge& OcrBridge() noexcept { return ocr_bridge_; }
    const ViewerOcrBridge& OcrBridge() const noexcept { return ocr_bridge_; }

    bool HandleAppMessage(ViewerSession& session, ViewerUiBridge& ui_bridge, uint32_t msg, uint64_t wp, int64_t lp) noexcept;
    bool HandleTimer(ViewerSession& session, ViewerUiBridge& ui_bridge, uint32_t timer_id) noexcept;
    bool HandleKeyInput(ViewerSession& session, ViewerUiBridge& ui_bridge, const qv::core::InputEvent& ev, uint64_t now_ms) noexcept;
    bool HandlePointerInput(ViewerSession& session, ViewerUiBridge& ui_bridge, const qv::core::InputEvent& ev, uint64_t now_ms) noexcept;
    void SyncOverlayTransform(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void OnImageChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;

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
        ViewerSession*      session = nullptr;
        ViewerUiBridge*     ui_bridge = nullptr;
    };

    bool                    bound_ = false;
    bool                    icons_registered_ = false;
    OsdCbCtx                osd_cb_ctx_{};
    std::mutex              osd_mtx_;
    std::vector<PendingOsd> pending_osds_;
    ViewerBookMode          book_mode_{};
    ViewerSrBridge          sr_bridge_{};
    ViewerOcrBridge         ocr_bridge_{};
    uint64_t                last_click_ms_ = 0u;
    float                   last_click_x_ = 0.0f;
    float                   last_click_y_ = 0.0f;
    uint8_t                 click_streak_ = 0u;
    std::string             last_ocr_path_{};
    uint8_t                 last_ocr_rot_ = 0u;
    bool                    last_ocr_flip_ = false;
    float                   last_sr_zoom_ = 1.0f;
};

} // namespace qv::app
