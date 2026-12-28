#include "viewer_plugin_bridge.h"
#include "qv_core/hotkey_table.h"
#include "qv_pal/platform.h"
#include "qv_ui/icon_library.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <string>
#include <vector>

namespace qv::app {

namespace {

bool IsKeyComboAlreadyBound(const std::vector<qv::core::HotkeyRule>& rules,
                            uint16_t vk, uint8_t mods) noexcept {
    const uint8_t m = static_cast<uint8_t>(mods & qv::core::kHkModMask);
    for (const auto& r : rules) {
        if (r.vk == vk && static_cast<uint8_t>(r.modifiers & qv::core::kHkModMask) == m) {
            return true;
        }
    }
    return false;
}

bool HasRuleForAction(const std::vector<qv::core::HotkeyRule>& rules,
                      std::string_view action_id) noexcept {
    for (const auto& r : rules) {
        if (r.action_id == action_id) return true;
    }
    return false;
}

} // namespace

ContributesApplyStats ApplyPluginContributesToUi(const qv::core::IPluginHost& host,
                                                 qv::ui::ToolbarLayoutConfig& tb_layout,
                                                 qv::core::ConfigStore& config_store) {
    ContributesApplyStats stats{};
    auto& rules = config_store.Config().hotkey_rules;
    bool rules_dirty = false;

    for (const auto& p : host.Plugins()) {
        if (p.incompatible_abi) continue;
        for (const auto& ti : p.toolbar_items) {
            const qv::core::ContributedCommand* cmd = nullptr;
            for (const auto& c : p.commands) {
                if (c.id == ti.command_id) { cmd = &c; break; }
            }
            if (!cmd) continue;
            qv::ui::ToolbarItemConfig item{};
            item.command_key = cmd->id;
            item.icon_id = cmd->icon_id;
            item.tooltip = cmd->title_utf8;
            item.visible = true;
            item.required = ti.required;
            item.priority = 35u;
            const auto mode = (ti.mode == 1u) ? qv::ui::ToolbarMode::Animated : qv::ui::ToolbarMode::Standard;
            if (tb_layout.AppendItem(mode, std::move(item))) ++stats.toolbar_added;
        }

        // Anti-hijack rule: NEVER steal a combo already bound in hotkey_rules.
        for (const auto& kb : p.keybindings) {
            if (kb.vk == 0u || HasRuleForAction(rules, kb.command_id)) continue;
            if (IsKeyComboAlreadyBound(rules, kb.vk, kb.modifiers)) {
                ++stats.keybindings_skipped_conflict;
                continue;
            }
            rules.push_back(qv::core::HotkeyRule{kb.command_id, kb.vk, kb.modifiers});
            rules_dirty = true;
            ++stats.keybindings_added;
        }
    }
    if (rules_dirty) {
        config_store.CommitMutation(qv::core::kDomControls);
    }
    return stats;
}

void ViewerPluginBridge::HydratePostFrame0(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    auto& services = session.services_;
    if (services.bench.mode != BenchMode::None) return;
    if (!services.platform || !services.file_system) return;

    if (!services.plugin_loader) {
        services.plugin_loader = qv::pal::CreateWin32PluginLoader();
    }
    if (!services.plugin_host) {
        services.plugin_host = qv::core::CreatePluginHost(
            services.plugin_loader.get(), services.file_system.get(), &services.config_store);
        std::vector<qv::core::PluginRootDir> roots;
        std::string data_root;
        services.plugin_loader->ResolvePluginRoots(
            services.platform->ExeDirUtf8(),
            services.platform->IsPackagedMsix(),
            services.platform->IsPortableMode(),
            roots, data_root);
        const auto& cfg_lang = services.config_store.Config().language_bcp47;
        const std::string_view lang = (cfg_lang.empty() || cfg_lang == "auto")
                                          ? qv::pal::DetectSystemLocaleBcp47()
                                          : std::string_view(cfg_lang);
        (void)services.plugin_host->ScanManifestsStatic(roots, data_root, lang);
    }
    BindToSession(session, ui_bridge);
}

void ViewerPluginBridge::RescanPlugins(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    auto& services = session.services_;
    if (!services.platform || !services.file_system) return;
    if (!services.plugin_loader) {
        services.plugin_loader = qv::pal::CreateWin32PluginLoader();
    }
    if (!services.plugin_host) {
        services.plugin_host = qv::core::CreatePluginHost(
            services.plugin_loader.get(), services.file_system.get(), &services.config_store);
    }
    std::vector<qv::core::PluginRootDir> roots;
    std::string data_root;
    services.plugin_loader->ResolvePluginRoots(
        services.platform->ExeDirUtf8(),
        services.platform->IsPackagedMsix(),
        services.platform->IsPortableMode(),
        roots, data_root);
    const auto& cfg_lang = services.config_store.Config().language_bcp47;
    const std::string_view lang = (cfg_lang.empty() || cfg_lang == "auto")
                                      ? qv::pal::DetectSystemLocaleBcp47()
                                      : std::string_view(cfg_lang);
    (void)services.plugin_host->ScanManifestsStatic(roots, data_root, lang);
    icons_registered_ = false;
    BindToSession(session, ui_bridge);
}

void ViewerPluginBridge::OpenPluginsDirectory(ViewerSession& session) noexcept {
    auto& services = session.services_;
    if (!services.platform) return;
    if (!services.plugin_loader) {
        services.plugin_loader = qv::pal::CreateWin32PluginLoader();
    }
    std::vector<qv::core::PluginRootDir> roots;
    std::string data_root;
    services.plugin_loader->ResolvePluginRoots(
        services.platform->ExeDirUtf8(),
        services.platform->IsPackagedMsix(),
        services.platform->IsPortableMode(),
        roots, data_root);
    std::string target;
    for (const auto& r : roots) {
        if (!r.path_utf8.empty() && r.writable) { target = r.path_utf8; break; }
    }
    if (target.empty() && !roots.empty()) target = roots.front().path_utf8;
    if (!target.empty()) {
        (void)services.plugin_loader->EnsureDirUtf8(target);
        (void)qv::pal::OpenFolderUtf8(target);
    }
}

void ViewerPluginBridge::BindToSession(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    auto* host = session.services_.plugin_host.get();
    if (!host) return;
    if (session.navigator_) {
        std::vector<std::string> extra_exts;
        host->CollectDynamicDecoderExtensions(QVX_DECODER_ROLE_IMAGE, extra_exts);
        session.navigator_->SetExtraImageExtensions(extra_exts);
    }
    if (session.titan_bridge_) {
        session.titan_bridge_->SetPluginContext(host, &session.services_.config_store);
    }
    if (session.cmd_bus_) {
        (void)host->BindContributesToCommandBus(*session.cmd_bus_);
    }
    (void)ApplyPluginContributesToUi(*host, ui_bridge.Root().Toolbar().LayoutConfig(),
                                     session.services_.config_store);
    ui_bridge.Root().Settings().SetPluginHost(host);

    osd_cb_ctx_ = {this, session.window_.get()};
    qv::core::PluginHostCallbacks cbs{};
    cbs.ctx = &osd_cb_ctx_;
    cbs.on_osd = [](void* ctx, std::string_view text, uint32_t dur_ms, float prog, bool crit) {
        auto* c = static_cast<OsdCbCtx*>(ctx);
        if (!c || !c->self) return;
        {
            std::lock_guard<std::mutex> lk(c->self->osd_mtx_);
            if (c->self->pending_osds_.size() < 8u) {
                c->self->pending_osds_.push_back({std::string(text), dur_ms, prog, crit});
            }
        }
        if (c->win) static_cast<qv::pal::IWindow*>(c->win)->PostWindowAppMsg(kMsgPluginOsd, 0, 0);
    };
    host->SetCallbacks(cbs);
    bound_ = true;
}

void ViewerPluginBridge::RegisterContributedIcons(qv::rhi::ISdfUiBatcher& batcher,
                                                  const qv::core::IPluginHost* host) noexcept {
    if (icons_registered_ || !host) return;
    for (const auto& p : host->Plugins()) {
        if (p.incompatible_abi) continue;
        for (const auto& c : p.commands) {
            if (!c.icon_id.empty() && !c.icon_svg_path.empty()) {
                (void)qv::ui::RegisterDynamicIcon(batcher, c.icon_id, c.icon_svg_path, 24.0f);
            }
        }
    }
    icons_registered_ = true;
}

void ViewerPluginBridge::HandlePendingOsdMessage(ViewerUiBridge& ui_bridge) noexcept {
    std::vector<PendingOsd> batch;
    {
        std::lock_guard<std::mutex> lk(osd_mtx_);
        batch.swap(pending_osds_);
    }
    const uint64_t now = qv::pal::SteadyClockMs();
    for (const auto& o : batch) {
        ui_bridge.ShowTransientOsd(o.text, now, o.duration_ms, o.progress_01, o.critical);
    }
}

void ViewerPluginBridge::SyncBookModeFromDecodeReady(ViewerSession& session,
                                                     void (*orig_app_msg)(void*, uint32_t, uint64_t, int64_t),
                                                     void* orig_ctx, uint32_t msg, uint64_t wp, int64_t lp) noexcept {
    PluginDecodeMeta pmeta{};
    uint32_t dw = 0u, dh = 0u;
    std::string dpath;
    bool dok = false;
    {
        std::lock_guard<std::mutex> lk(session.completed_mtx_);
        if (session.latest_decode_ &&
            session.latest_decode_->generation == session.active_decode_gen_.load(std::memory_order_acquire)) {
            pmeta = session.latest_decode_->plugin_meta;
            dpath = session.latest_decode_->path_utf8;
            dok = session.latest_decode_->ok;
            dw = session.latest_decode_->frame.source_width ? session.latest_decode_->frame.source_width : session.latest_decode_->frame.width;
            dh = session.latest_decode_->frame.source_height ? session.latest_decode_->frame.source_height : session.latest_decode_->frame.height;
        }
    }
    if (session.titan_bridge_) {
        session.titan_bridge_->SetPluginContext(session.services_.plugin_host.get(), &session.services_.config_store);
    }
    if (orig_app_msg) orig_app_msg(orig_ctx, msg, wp, lp);
    if (dok && pmeta.ok) {
        book_mode_.OnDocumentActivated(dpath, pmeta.plugin_id, pmeta.role, pmeta.caps, pmeta.page_index, pmeta.page_count, dw, dh);
    } else {
        book_mode_.Clear(&session);
    }
}

void ViewerPluginBridge::OnLanguageChanged(const qv::core::IPluginHost* host,
                                           std::string_view lang_bcp47) noexcept {
    if (host) {
        const_cast<qv::core::IPluginHost*>(host)->SetLanguage(lang_bcp47);
    }
}

void ViewerPluginBridge::DetachCallbacks(qv::core::IPluginHost* host) noexcept {
    book_mode_.DetachWindow();
    if (bound_ && host) {
        qv::core::PluginHostCallbacks clear_mine{};
        clear_mine.ctx = &osd_cb_ctx_;
        host->SetCallbacks(clear_mine);
        bound_ = false;
    }
}

} // namespace qv::app
