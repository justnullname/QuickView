#include "viewer_plugin_bridge.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/view_state.h"
#include "qv_pal/platform.h"
#include "qv_ui/icon_library.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <cmath>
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
    tb_layout.ClearPluginItems();
    auto& rules = config_store.Config().hotkey_rules;
    bool rules_dirty = false;

    for (const auto& p : host.Plugins()) {
        if (p.incompatible_abi) continue;
        if (const auto* pc = config_store.Config().FindPluginConfig(p.id); pc && !pc->enabled) {
            continue;
        }
        std::vector<const qv::core::ContributedToolbarItem*> sorted_tb;
        sorted_tb.reserve(p.toolbar_items.size());
        for (const auto& ti : p.toolbar_items) sorted_tb.push_back(&ti);
        std::sort(sorted_tb.begin(), sorted_tb.end(),
                  [](const auto* a, const auto* b) { return a->order < b->order; });
        for (const auto* ti : sorted_tb) {
            const qv::core::ContributedCommand* cmd = nullptr;
            for (const auto& c : p.commands) {
                if (c.id == ti->command_id) { cmd = &c; break; }
            }
            if (!cmd) continue;
            qv::ui::ToolbarItemConfig item{};
            item.command_key = cmd->id;
            item.icon_id = cmd->icon_id;
            item.tooltip = cmd->title_utf8;
            item.visible = true;
            item.required = ti->required;
            item.priority = 35u;
            const auto mode = (ti->mode == 1u) ? qv::ui::ToolbarMode::Animated
                            : (ti->mode == 2u) ? qv::ui::ToolbarMode::Ocr
                            : (ti->mode == 3u) ? qv::ui::ToolbarMode::Compare
                                               : qv::ui::ToolbarMode::Standard;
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
    (void)session.services_.format_registry.SyncAndPersistOverrides(*host, session.services_.config_store);
    if (session.navigator_) {
        const auto ex_img = session.services_.format_registry.ExtraImageExtensions();
        const auto ex_doc = session.services_.format_registry.ExtraDocumentExtensions();
        session.navigator_->SetDynamicExtensions(ex_img, ex_doc);
    }
    if (session.titan_bridge_) {
        session.titan_bridge_->SetPluginContext(host, &session.services_.config_store);
    }
    if (session.cmd_bus_) {
        (void)host->BindContributesToCommandBus(*session.cmd_bus_);
    }
    (void)ApplyPluginContributesToUi(*host, ui_bridge.Root().Toolbar().LayoutConfig(),
                                     session.services_.config_store);
    ui_bridge.Root().Toolbar().LayoutConfig().ApplyConfigLayout(
        session.services_.config_store.Config().toolbar_layouts);
    ui_bridge.Root().Settings().SetPluginHost(host);

    osd_cb_ctx_ = {this, session.window_.get(), &session, &ui_bridge};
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
    cbs.on_host_action = [](void* ctx, std::string_view pid,
                            std::string_view action, std::string_view json) -> int32_t {
        auto* c = static_cast<OsdCbCtx*>(ctx);
        if (!c || !c->self || !c->session || !c->ui_bridge) return QVX_E_FAIL;
        if (action == "image_processor.run") {
            return c->self->sr_bridge_.TriggerUpscaleForPlugin(
                       *c->session, *c->ui_bridge, pid, false, json)
                       ? QVX_OK
                       : QVX_S_FALSE;
        }
        return QVX_E_NOTIMPL;
    };
    host->SetCallbacks(cbs);
    ocr_bridge_.RegisterCommands(session, ui_bridge);
    sr_bridge_.RefreshRegistration(session, ui_bridge);
    bound_ = true;
    if (session.services_.config_store.Config().document_silent_text_select &&
        book_mode_.HasTextExtract() && !sr_bridge_.IsCompareActive()) {
        (void)ocr_bridge_.TriggerSilentNativeText(session, ui_bridge);
    }
}

void ViewerPluginBridge::OnPluginConfigChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    auto* host = session.services_.plugin_host.get();
    if (!host) return;
    const bool overrides_changed =
        session.services_.format_registry.SyncAndPersistOverrides(*host, session.services_.config_store);
    if (session.navigator_) {
        const auto ex_img = session.services_.format_registry.ExtraImageExtensions();
        const auto ex_doc = session.services_.format_registry.ExtraDocumentExtensions();
        session.navigator_->SetDynamicExtensions(ex_img, ex_doc);
    }
    if (session.cmd_bus_) {
        (void)host->BindContributesToCommandBus(*session.cmd_bus_);
    }
    (void)ApplyPluginContributesToUi(*host, ui_bridge.Root().Toolbar().LayoutConfig(),
                                     session.services_.config_store);
    ui_bridge.Root().Toolbar().LayoutConfig().ApplyConfigLayout(
        session.services_.config_store.Config().toolbar_layouts);
    sr_bridge_.OnPluginConfigChanged(session, ui_bridge);
    ocr_bridge_.OnPluginConfigChanged();
    if (book_mode_.IsActive()) {
        book_mode_.InvalidateForPluginParamChange(session, {});
    } else if (overrides_changed && session.navigator_) {
        if (const auto* cur = session.navigator_->CurrentItem()) {
            uint64_t h = 14695981039346656037ull;
            for (unsigned char ch : cur->full_path_utf8) {
                h ^= (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch + 32) : ch;
                h *= 1099511628211ull;
            }
            if (session.frame_cache_) (void)session.frame_cache_->Remove(h);
            session.SubmitActiveDecode(session.navigator_->CurrentIndex(), cur->full_path_utf8,
                                       session.services_.rhi && session.window_ &&
                                       session.services_.rhi->IsTakeoverCommitted(session.window_->NativeHandle()));
        }
    }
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
    std::string dpath, arch_name;
    std::shared_ptr<const std::vector<uint8_t>> arch_bytes;
    bool dok = false;
    {
        std::lock_guard<std::mutex> lk(session.completed_mtx_);
        if (session.latest_decode_ &&
            session.latest_decode_->generation == session.active_decode_gen_.load(std::memory_order_acquire)) {
            pmeta = session.latest_decode_->plugin_meta;
            dpath = session.latest_decode_->path_utf8;
            dok = session.latest_decode_->ok;
            arch_bytes = session.latest_decode_->archive_entry_bytes;
            arch_name = session.latest_decode_->archive_entry_name;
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
        if (arch_bytes) book_mode_.SetArchiveMemoryDoc(std::move(arch_bytes), arch_name);
    } else {
        book_mode_.Clear(&session);
    }
    if (session.ui_bridge_) {
        OnImageChanged(session, *session.ui_bridge_);
        const auto vt = qv::core::ComputeVisualTransform(session.view_.transform);
        last_ocr_path_ = dpath;
        last_ocr_rot_ = vt.total_rot_steps;
        last_ocr_flip_ = vt.phys_flip_h;
        last_sr_zoom_ = session.view_.scale;
        if (session.services_.config_store.Config().document_silent_text_select &&
            book_mode_.HasTextExtract() && !sr_bridge_.IsCompareActive()) {
            (void)ocr_bridge_.TriggerSilentNativeText(session, *session.ui_bridge_);
        }
    }
}

bool ViewerPluginBridge::HandleAppMessage(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                          uint32_t msg, uint64_t wp, int64_t lp) noexcept {
    if (msg == kMsgPluginOsd) { HandlePendingOsdMessage(ui_bridge); return true; }
    if (msg == ViewerBookMode::kMsgBookRoiReady) { (void)book_mode_.OnBookRoiReadyMessage(session, wp); return true; }
    if (msg == ViewerSrBridge::kMsgSrProgress) { sr_bridge_.HandleProgressMessage(ui_bridge); return true; }
    if (msg == ViewerSrBridge::kMsgSrDone) { sr_bridge_.HandleDoneMessage(session, ui_bridge, wp, lp != 0); return true; }
    if (msg == ViewerOcrBridge::kMsgOcrReady) { ocr_bridge_.HandleReadyMessage(session, ui_bridge, wp); return true; }
    return false;
}

bool ViewerPluginBridge::HandleTimer(ViewerSession& session, ViewerUiBridge& ui_bridge, uint32_t timer_id) noexcept {
    if (timer_id == ViewerSession::kTimerSvgRoi) return book_mode_.RunVectorRoiTimer(session);
    if (timer_id == ViewerSrBridge::kTimerSrDebounce) { sr_bridge_.HandleDebounceTimer(session, ui_bridge); return true; }
    if (timer_id == ViewerOcrBridge::kTimerOcrScanDelay || timer_id == ViewerOcrBridge::kTimerOcrIdleUnload) {
        ocr_bridge_.HandleTimer(session, ui_bridge, timer_id);
        return true;
    }
    return false;
}

void ViewerPluginBridge::SyncOverlayTransform(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    const auto vt = qv::core::ComputeVisualTransform(session.view_.transform);
    qv::ui::CanvasTransformSnapshot tf{};
    tf.viewport_w_px = static_cast<float>(session.client_w_);
    tf.viewport_h_px = static_cast<float>(session.client_h_);
    tf.image_w = static_cast<float>(session.img_logical_w_);
    tf.image_h = static_cast<float>(session.img_logical_h_);
    tf.zoom_scale = session.view_.scale;
    tf.pan_x_px = session.view_.pan_x;
    tf.pan_y_px = session.view_.pan_y;
    tf.rot_cw_steps = vt.total_rot_steps;
    tf.flip_h = vt.phys_flip_h;
    ui_bridge.Root().Overlay().SetCanvasTransform(tf);
    const auto* cur = session.navigator_ ? session.navigator_->CurrentItem() : nullptr;
    const std::string_view p = cur ? std::string_view(cur->full_path_utf8) : std::string_view{};
    if (p != last_ocr_path_ || tf.rot_cw_steps != last_ocr_rot_ || tf.flip_h != last_ocr_flip_) {
        const bool path_changed = (p != last_ocr_path_);
        last_ocr_path_.assign(p);
        last_ocr_rot_ = tf.rot_cw_steps;
        last_ocr_flip_ = tf.flip_h;
        last_sr_zoom_ = tf.zoom_scale;
        if (path_changed) sr_bridge_.OnImageChanged(session, ui_bridge);
        ocr_bridge_.OnImageChangedOrTransformed(session, ui_bridge);
    } else if (std::fabs(tf.zoom_scale - last_sr_zoom_) > 0.005f) {
        last_sr_zoom_ = tf.zoom_scale;
        sr_bridge_.OnZoomChanged(session, ui_bridge);
    }
}

void ViewerPluginBridge::OnImageChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    sr_bridge_.OnImageChanged(session, ui_bridge);
    ocr_bridge_.OnImageChangedOrTransformed(session, ui_bridge);
}

bool ViewerPluginBridge::HandleKeyInput(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                        const qv::core::InputEvent& ev, uint64_t) noexcept {
    if (ev.type != qv::core::InputEventType::KeyDown) return false;
    if (ev.vk_code == 0x1Bu && sr_bridge_.ExitCompareIfActive(session, ui_bridge)) return true;
    return ocr_bridge_.HandleKeyDown(session, ui_bridge, ev.vk_code, ev.mods);
}

bool ViewerPluginBridge::HandlePointerInput(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                            const qv::core::InputEvent& ev, uint64_t now_ms) noexcept {
    if (!session.window_ || ui_bridge.Root().Gallery().IsFullGrid()) return false;
    SyncOverlayTransform(session, ui_bridge);
    auto& ov = ui_bridge.Root().Overlay();
    const float raw_dpi = session.window_->DpiScale();
    const float px = ev.x_dip * raw_dpi;
    const float py = ev.y_dip * raw_dpi;
    const bool shift = (ev.mods & qv::core::MOD_SHIFT) != 0u;
    if ((ev.type == qv::core::InputEventType::MouseDown || ev.type == qv::core::InputEventType::MouseDblClick) &&
        ev.button == qv::core::MouseButton::Left) {
        const bool near = (std::fabs(px - last_click_x_) <= 6.0f && std::fabs(py - last_click_y_) <= 6.0f);
        if (ev.type == qv::core::InputEventType::MouseDblClick) click_streak_ = 2u;
        else if (near && (now_ms - last_click_ms_) <= 450u) click_streak_ = static_cast<uint8_t>(std::min<int>(3, click_streak_ + 1));
        else click_streak_ = 1u;
        last_click_ms_ = now_ms; last_click_x_ = px; last_click_y_ = py;
        const auto r = ov.OnPointerDown(px, py, shift, now_ms, click_streak_);
        if (r.needs_redraw) session.RenderCanvasGpu(false);
        if (!r.clicked_url_utf8.empty()) return ocr_bridge_.HandleOverlayPointerOutcome(session, ui_bridge, true, r.clicked_url_utf8, false, nullptr);
        return r.consumed;
    }
    if (ev.type == qv::core::InputEventType::MouseMove) {
        if (ov.HasActiveInteraction() || !ov.OcrDoc().Empty() || ov.IsCompareDividerActive()) {
            const auto r = ov.OnPointerMove(px, py, now_ms);
            session.window_->SetCursorShape(r.cursor);
            if (r.compare_ratio_changed) sr_bridge_.OnCompareRatioChanged(session, r.compare_ratio);
            else if (r.needs_redraw) session.RenderCanvasGpu(false);
            return r.consumed;
        }
        session.window_->SetCursorShape(qv::core::CursorShape::Default);
        return false;
    }
    if (ev.type == qv::core::InputEventType::MouseUp && ev.button == qv::core::MouseButton::Left && ov.HasActiveInteraction()) {
        const auto r = ov.OnPointerUp(px, py, now_ms);
        if (r.roi_completed) (void)ocr_bridge_.HandleOverlayPointerOutcome(session, ui_bridge, false, {}, true, r.roi_norm);
        else if (r.needs_redraw) session.RenderCanvasGpu(false);
        return r.consumed;
    }
    return false;
}

void ViewerPluginBridge::OnLanguageChanged(const qv::core::IPluginHost* host,
                                           std::string_view lang_bcp47) noexcept {
    if (host) {
        const_cast<qv::core::IPluginHost*>(host)->SetLanguage(lang_bcp47);
    }
}

void ViewerPluginBridge::DetachCallbacks(qv::core::IPluginHost* host) noexcept {
    book_mode_.DetachWindow();
    sr_bridge_.Detach(nullptr);
    ocr_bridge_.Detach();
    if (bound_ && host) {
        qv::core::PluginHostCallbacks clear_mine{};
        clear_mine.ctx = &osd_cb_ctx_;
        host->SetCallbacks(clear_mine);
        bound_ = false;
    }
    osd_cb_ctx_.session = nullptr;
    osd_cb_ctx_.ui_bridge = nullptr;
}

} // namespace qv::app
