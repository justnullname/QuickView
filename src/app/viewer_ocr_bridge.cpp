#include "viewer_ocr_bridge.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/ocr_service.h"
#include "viewer_gallery_bridge.h"
#include "viewer_plugin_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <cstring>

namespace qv::app {

namespace {

constexpr uint32_t kCmdOcr = 2402u;
constexpr uint32_t kCmdOcrCopy = 2410u;
constexpr uint32_t kCmdOcrSelectAll = 2411u;
constexpr uint32_t kCmdOcrFallback = 2412u;
constexpr uint32_t kCmdOcrExit = 2413u;

bool IsLikelyOcrPlugin(const qv::core::PluginDescriptor& p) noexcept {
    if (p.incompatible_abi || (p.interfaces_mask & (1u << QVX_IFACE_ANALYZER)) == 0u) return false;
    return true;
}

} // namespace

bool ExecuteThreeTierOcr(const ThreeTierOcrHooks& hooks, const bool* cancel_flag, qv::core::OcrDocument& out_doc) {
    out_doc.Clear();
    if (cancel_flag && *cancel_flag) return false;
    // Priority 1: Native document text layer (e.g. decoder_mupdf.qvx extract_page_text).
    if (hooks.try_native_text && hooks.try_native_text(hooks.ctx, out_doc) && !out_doc.Empty()) {
        return true;
    }
    if (cancel_flag && *cancel_flag) { out_doc.Clear(); return false; }
    // Priority 2: Installed analyzer plugin (e.g. ocr_ppocr_ncnn.qvx).
    if (hooks.try_analyzer_plugin) {
        const int32_t hr = hooks.try_analyzer_plugin(hooks.ctx, cancel_flag, out_doc);
        if (hr == QVX_E_ABORT || (cancel_flag && *cancel_flag)) { out_doc.Clear(); return false; }
        if (hr == QVX_OK && !out_doc.Empty()) return true;
        out_doc.Clear();
    }
    if (cancel_flag && *cancel_flag) { out_doc.Clear(); return false; }
    // Priority 3: Built-in WinRT OCR fallback (MTA thread only).
    if (hooks.try_winrt_fallback && hooks.try_winrt_fallback(hooks.ctx, cancel_flag, out_doc) && !out_doc.Empty()) {
        return true;
    }
    out_doc.Clear();
    return false;
}

ViewerOcrBridge::ViewerOcrBridge() : shared_(std::make_shared<OcrSharedState>()) {}

ViewerOcrBridge::~ViewerOcrBridge() {
    Detach();
}

void ViewerOcrBridge::CancelActiveOcr() noexcept {
    if (shared_) {
        shared_->cancel.store(true, std::memory_order_release);
        shared_->gen.fetch_add(1u, std::memory_order_acq_rel);
    }
}

void ViewerOcrBridge::DestroyCachedAnalyzerContext() noexcept {
    if (shared_) shared_->DestroyAnalyzerSafe();
}

void ViewerOcrBridge::CopySelectionOrAll(ViewerUiBridge& ui_bridge) noexcept {
    auto& ov = ui_bridge.Root().Overlay();
    if (ov.OcrDoc().Empty()) return;
    const auto sel = ov.OcrSel().active ? ov.OcrSel() : qv::core::SelectAll(ov.OcrDoc());
    const std::string text = qv::core::SmartJoinSelectedText(ov.OcrDoc(), sel);
    if (!text.empty() && ViewerGalleryBridge::CopyUtf8ToClipboard(text)) {
        ui_bridge.ShowTransientOsd(
            qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_Copied),
            qv::pal::SteadyClockMs(), 1400u);
    }
}

void ViewerOcrBridge::RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    if (cmd_registered_ || !session.cmd_bus_) return;
    bind_ctx_ = {this, &session, &ui_bridge};
    auto& bus = *session.cmd_bus_;
    qv::core::CommandDesc d{};
    d.id = kCmdOcr;
    d.key = "core.tools.ocr";
    d.group = qv::core::CommandGroup::Tools;
    d.required_mask = qv::core::WHEN_HAS_IMAGE;
    d.forbidden_mask = qv::core::WHEN_IS_CROP_MODE;
    d.user_ctx = &bind_ctx_;
    d.invoke = [](void* c, const qv::core::CommandContext&) {
        auto* b = static_cast<OcrBind*>(c);
        if (!b || !b->ocr || !b->s || !b->ui) return false;
        auto& ov = b->ui->Root().Overlay();
        if (ov.IsOcrExplicitMode() && !ov.IsOcrScanning()) {
            b->ocr->OnImageChangedOrTransformed(*b->s, *b->ui);
            b->s->RenderCanvasGpu(false);
            return true;
        }
        return b->ocr->TriggerOcr(*b->s, *b->ui, nullptr, true, false);
    };
    d.query_badge = [](void* c, uint32_t) {
        auto* b = static_cast<OcrBind*>(c);
        const bool on = b && b->ui && (b->ui->Root().Overlay().IsOcrExplicitMode() || b->ui->Root().Overlay().OcrSel().active);
        return qv::core::CommandBadge{0u, false, on};
    };
    if (bus.RegisterCommand(d) != qv::core::kInvalidCommandId) {
        cmd_registered_ = true;
        auto& rules = session.services_.config_store.Config().hotkey_rules;
        if (!qv::core::FindHotkeyRuleByAction(rules, "core.tools.ocr")) {
            bool conflict = false;
            for (const auto& r : rules) {
                if (r.vk == 'O' && (r.modifiers & qv::core::kHkModMask) == qv::core::kHkModAlt) { conflict = true; break; }
            }
            if (!conflict) {
                rules.push_back(qv::core::HotkeyRule{"core.tools.ocr", 'O', qv::core::kHkModAlt});
            }
        }
        auto reg_ocr = [&](uint32_t id, std::string_view key, qv::core::CommandInvokeFn fn) {
            qv::core::CommandDesc cd{};
            cd.id = id; cd.key = key; cd.group = qv::core::CommandGroup::Tools;
            cd.required_mask = qv::core::WHEN_IS_OCR_MODE; cd.user_ctx = &bind_ctx_; cd.invoke = fn;
            (void)bus.RegisterCommand(cd);
        };
        reg_ocr(kCmdOcrCopy, "core.ocr.copy", [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<OcrBind*>(c);
            if (!b || !b->ocr || !b->ui) return false;
            b->ocr->CopySelectionOrAll(*b->ui);
            return true;
        });
        reg_ocr(kCmdOcrSelectAll, "core.ocr.select_all", [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<OcrBind*>(c);
            if (!b || !b->s || !b->ui) return false;
            auto& ov = b->ui->Root().Overlay();
            if (ov.OcrDoc().Empty()) return false;
            ov.OcrSel() = qv::core::SelectAll(ov.OcrDoc());
            b->s->RenderCanvasGpu(false);
            return true;
        });
        reg_ocr(kCmdOcrFallback, "core.ocr.fallback", [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<OcrBind*>(c);
            return b && b->ocr && b->s && b->ui && b->ocr->TriggerOcr(*b->s, *b->ui, nullptr, true, true);
        });
        reg_ocr(kCmdOcrExit, "core.ocr.exit", [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<OcrBind*>(c);
            if (!b || !b->ocr || !b->s || !b->ui) return false;
            b->ocr->OnImageChangedOrTransformed(*b->s, *b->ui);
            b->s->RenderCanvasGpu(false);
            return true;
        });
    }
}

bool ViewerOcrBridge::TriggerOcr(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                 const float* roi_norm, bool explicit_mode,
                                 bool force_visual_ocr, bool native_only) noexcept {
    if (!session.services_.scheduler || !session.services_.rhi || !session.services_.platform) return false;
    const auto* item = session.navigator_ ? session.navigator_->CurrentItem() : nullptr;
    if (!item || session.img_logical_w_ == 0u || session.img_logical_h_ == 0u) return false;

    if (native_only) {
        explicit_mode = false;
        force_visual_ocr = false;
    }

    // Snapshot native document info if Book Mode is active on a document plugin with text extraction.
    std::string doc_plugin_id, doc_path, doc_entry_name;
    std::shared_ptr<const std::vector<uint8_t>> doc_mem_bytes;
    uint32_t doc_page = 0u;
    bool try_doc_native = false;
    uint64_t doc_fsz = item->size_bytes, doc_mtime = item->mtime_100ns;
    if (!force_visual_ocr && ui_bridge.PluginBridge() && ui_bridge.PluginBridge()->BookMode().IsActive() &&
        (ui_bridge.PluginBridge()->BookMode().PathUtf8() == item->full_path_utf8)) {
        const auto& bm = ui_bridge.PluginBridge()->BookMode();
        if (!native_only || bm.HasTextExtract()) {
            doc_plugin_id = bm.PluginId();
            doc_path = item->full_path_utf8;
            doc_page = bm.PageIndex();
            doc_mem_bytes = bm.ArchiveMemoryDoc();
            doc_entry_name = bm.ArchiveEntryName();
            try_doc_native = !doc_plugin_id.empty();
        }
    }
    if (native_only && !try_doc_native) return false;

    CancelActiveOcr();
    const uint64_t my_gen = shared_->gen.load(std::memory_order_acquire);
    shared_->cancel.store(false, std::memory_order_release);
    active_path_utf8_ = item->full_path_utf8;
    {
        std::lock_guard<std::mutex> lk(shared_->mtx);
        shared_->window = session.window_.get();
        shared_->pending_ok = false;
        shared_->pending_explicit = explicit_mode;
    }

    if (!native_only) {
        const uint64_t now_ms = qv::pal::SteadyClockMs();
        ui_bridge.Root().Overlay().SetOcrScanning(true, now_ms);
        if (session.window_) {
            session.window_->SetTimerMs(kTimerOcrScanDelay, qv::ui::CanvasOverlayView::kScanShowDelayMs + 8u);
            session.window_->SetTimerMs(kTimerOcrIdleUnload, kAnalyzerIdleTeardownMs);
        }
    }

    const bool has_roi = (roi_norm != nullptr);
    float roi_copy[4]{};
    if (has_roi) std::memcpy(roi_copy, roi_norm, sizeof(roi_copy));

    std::string pref_ocr_pid = session.services_.config_store.Config().active_ocr_plugin_id;
    std::string lang_hint = session.services_.config_store.Config().language_bcp47;
    if (lang_hint == "auto") lang_hint.clear();

    auto* host = session.services_.plugin_host.get();
    auto* rhi = session.services_.rhi.get();
    auto* plat = session.services_.platform.get();
    const auto* cfg_store = &session.services_.config_store;
    const auto prim_tex = session.primary_tex_;
    std::string found_ocr_pid, chosen_ocr_preset;
    if (!native_only && host) {
        if (const auto* pd = host->FindPluginByInterface(QVX_IFACE_ANALYZER, pref_ocr_pid, cfg_store)) {
            if (IsLikelyOcrPlugin(*pd)) {
                found_ocr_pid = pd->id;
                if (const auto* pc = cfg_store->Config().FindPluginConfig(found_ocr_pid)) {
                    chosen_ocr_preset = pc->active_preset;
                }
            }
        }
    }

    struct OcrJobCtx {
        std::shared_ptr<OcrSharedState>             st;
        qv::core::IPluginHost*                      host = nullptr;
        qv::rhi::IRhiDevice*                        rhi = nullptr;
        qv::pal::IPlatform*                         plat = nullptr;
        qv::rhi::RhiTextureHandle                   prim_tex = qv::rhi::kInvalidTexture;
        bool                                        try_doc_native = false;
        bool                                        native_only = false;
        std::string                                 doc_pid{}, doc_path{}, doc_entry_name{}, ocr_pid{}, ocr_preset{}, lang{};
        std::shared_ptr<const std::vector<uint8_t>> doc_mem_bytes;
        uint32_t                                    doc_page = 0u;
        uint64_t                                    doc_fsz = 0u, doc_mtime = 0u;
        bool                                        has_roi = false;
        float                                       roi[4] = {};
        uint64_t                                    my_gen = 0u;
        bool                                        explicit_mode = true;
        qv::core::PixelFrame                        bgra_cache{};
        bool                                        bgra_ready = false;

        bool EnsureBgra() {
            if (bgra_ready) return bgra_cache.IsValid();
            bgra_ready = true;
            return rhi && prim_tex != qv::rhi::kInvalidTexture &&
                   rhi->ReadbackTextureToBgra8(prim_tex, 3840u, bgra_cache);
        }
    };

    auto* jctx = new (std::nothrow) OcrJobCtx{
        shared_, host, rhi, plat, prim_tex, try_doc_native, native_only,
        doc_plugin_id, doc_path, doc_entry_name, found_ocr_pid, chosen_ocr_preset, lang_hint,
        std::move(doc_mem_bytes), doc_page, doc_fsz, doc_mtime,
        has_roi, {roi_copy[0], roi_copy[1], roi_copy[2], roi_copy[3]},
        my_gen, explicit_mode, {}, false};
    if (!jctx) return false;

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::ComputeAndPlugin;
    job.generation_id = my_gen;
    job.priority = native_only ? 2 : 5;
    job.ctx = jctx;
    job.cleanup_fn = [](void* raw) { delete static_cast<OcrJobCtx*>(raw); };
    job.run_fn = [](void* raw, const bool* job_cancel) {
        auto* wctx = static_cast<OcrJobCtx*>(raw);
        if (!wctx) return;

        ThreeTierOcrHooks hooks{};
        hooks.ctx = wctx;
        hooks.try_native_text = [](void* ctx, qv::core::OcrDocument& out) -> bool {
            auto* w = static_cast<OcrJobCtx*>(ctx);
            if (!w->try_doc_native || !w->host) return false;
            QVX_CancelToken ct{};
            ct.user_data = &w->st->cancel;
            ct.check_cancel = [](void* u) -> bool {
                return u && static_cast<std::atomic<bool>*>(u)->load(std::memory_order_acquire);
            };
            if (w->doc_mem_bytes && !w->doc_mem_bytes->empty()) {
                if (!w->host->EnsurePluginLoaded(w->doc_pid)) return false;
                const QVX_PluginHeader* hdr = w->host->GetLoadedHeader(w->doc_pid);
                if (!hdr || !hdr->get_interface) return false;
                const auto* vt = static_cast<const QVX_Decoder_VTable*>(
                    hdr->get_interface(QVX_IFACE_DECODER, QVX_DECODER_INTERFACE_VERSION));
                if (!vt || vt->struct_size < QVX_DECODER_VTABLE_V3_2_SIZE ||
                    !vt->open_document || !vt->extract_page_text || !vt->free_page_text) return false;
                QVX_DecoderDoc doc = nullptr;
                const std::string vname(w->doc_entry_name.empty() ? std::string_view("doc.pdf") : w->doc_entry_name);
                if (vt->open_document(vname.c_str(), w->doc_mem_bytes->data(), w->doc_mem_bytes->size(), &doc) != QVX_OK || !doc) {
                    return false;
                }
                QVX_TextResult tr{};
                const int32_t hr = vt->extract_page_text(doc, w->doc_page, &ct, &tr);
                const bool ok = (hr == QVX_OK) && qv::core::AdoptQvxTextResult(tr, "native", out);
                vt->free_page_text(doc, &tr);
                if (vt->close_document) vt->close_document(doc);
                return ok && !out.Empty();
            }
            auto lease = w->host->AcquireDecoderLease(w->doc_pid, w->doc_path, w->doc_fsz, w->doc_mtime);
            if (!lease || !lease->vtable || lease->vtable->struct_size < QVX_DECODER_VTABLE_V3_2_SIZE ||
                !lease->vtable->extract_page_text || !lease->vtable->free_page_text) {
                return false;
            }
            std::lock_guard<std::mutex> dlk(lease->doc_mtx);
            QVX_TextResult tr{};
            const int32_t hr = lease->vtable->extract_page_text(lease->doc, w->doc_page, &ct, &tr);
            const bool ok = (hr == QVX_OK) && qv::core::AdoptQvxTextResult(tr, "native", out);
            lease->vtable->free_page_text(lease->doc, &tr);
            return ok && !out.Empty();
        };
        if (!wctx->native_only) {
            hooks.try_analyzer_plugin = [](void* ctx, const bool* cflag, qv::core::OcrDocument& out) -> int32_t {
            (void)cflag;
            auto* w = static_cast<OcrJobCtx*>(ctx);
            if (w->ocr_pid.empty() || !w->host || !w->EnsureBgra()) return QVX_E_MISSING_ASSET;
            if (!w->host->EnsurePluginLoaded(w->ocr_pid)) return QVX_E_MISSING_ASSET;
            const QVX_PluginHeader* hdr = w->host->GetLoadedHeader(w->ocr_pid);
            if (!hdr || !hdr->get_interface) return QVX_E_FAIL;
            const auto* vt = static_cast<const QVX_Analyzer_VTable*>(
                hdr->get_interface(QVX_IFACE_ANALYZER, QVX_ANALYZER_INTERFACE_VERSION));
            if (!vt || !vt->create_context || !vt->destroy_context || !vt->analyze || !vt->free_result) {
                return QVX_E_FAIL;
            }
            std::lock_guard<std::mutex> lk(w->st->analyzer_mtx);
            if (!w->st->alive.load(std::memory_order_acquire)) return QVX_E_ABORT;
            const std::string want_preset = w->ocr_preset;
            if (w->st->cached_analyzer_pid != w->ocr_pid || w->st->cached_analyzer_preset != want_preset || !w->st->cached_analyzer_ctx) {
                if (w->st->cached_analyzer_vt && w->st->cached_analyzer_ctx &&
                    w->st->cached_analyzer_vt->destroy_context) {
                    w->st->cached_analyzer_vt->destroy_context(w->st->cached_analyzer_ctx);
                }
                const char* preset = !want_preset.empty() ? want_preset.c_str()
                                     : ((vt->get_preset_count && vt->get_preset_info && vt->get_preset_count() > 0u &&
                                         vt->get_preset_info(0u)) ? vt->get_preset_info(0u)->preset_id : nullptr);
                w->st->cached_analyzer_ctx = vt->create_context(preset);
                w->st->cached_analyzer_vt = vt;
                w->st->cached_analyzer_pid = w->ocr_pid;
                w->st->cached_analyzer_preset = want_preset;
            }
            if (!w->st->cached_analyzer_ctx) return QVX_E_OUTOFMEMORY;

            QVX_AnalyzerInput in{};
            in.struct_size = sizeof(QVX_AnalyzerInput);
            in.pixels = w->bgra_cache.planes[0].ptr;
            in.width = w->bgra_cache.width;
            in.height = w->bgra_cache.height;
            in.stride = w->bgra_cache.planes[0].stride;
            in.format = QVX_PIXFMT_BGRA8888;
            in.has_roi = w->has_roi;
            std::memcpy(in.roi_norm, w->roi, sizeof(in.roi_norm));
            in.language_hint = w->lang.empty() ? nullptr : w->lang.c_str();
            in.cancel.user_data = &w->st->cancel;
            in.cancel.check_cancel = [](void* u) -> bool {
                return u && static_cast<std::atomic<bool>*>(u)->load(std::memory_order_acquire);
            };

            QVX_AnalyzerResult res{};
            const int32_t hr = vt->analyze(w->st->cached_analyzer_ctx, &in, &res);
            const bool ok = (hr == QVX_OK) && qv::core::AdoptQvxTextResult(res, w->ocr_pid, out);
            vt->free_result(w->st->cached_analyzer_ctx, &res);
            return ok ? QVX_OK : (hr == QVX_OK ? QVX_E_FAIL : hr);
        };
        hooks.try_winrt_fallback = [](void* ctx, const bool* cflag, qv::core::OcrDocument& out) -> bool {
            auto* w = static_cast<OcrJobCtx*>(ctx);
            if (!w->plat || !w->EnsureBgra()) return false;
            if (!w->has_roi) {
                return w->plat->FallbackRasterizer().RecognizeOcrFallback(w->bgra_cache, w->lang, cflag, out);
            }
            const uint32_t fw = w->bgra_cache.width, fh = w->bgra_cache.height;
            const uint32_t rx0 = std::min(fw - 1u, static_cast<uint32_t>(std::floor(std::clamp(w->roi[0], 0.0f, 1.0f) * static_cast<float>(fw))));
            const uint32_t ry0 = std::min(fh - 1u, static_cast<uint32_t>(std::floor(std::clamp(w->roi[1], 0.0f, 1.0f) * static_cast<float>(fh))));
            const uint32_t rx1 = std::clamp(static_cast<uint32_t>(std::ceil(std::clamp(w->roi[2], 0.0f, 1.0f) * static_cast<float>(fw))), rx0 + 1u, fw);
            const uint32_t ry1 = std::clamp(static_cast<uint32_t>(std::ceil(std::clamp(w->roi[3], 0.0f, 1.0f) * static_cast<float>(fh))), ry0 + 1u, fh);
            const uint32_t cw = rx1 - rx0, ch = ry1 - ry0;
            auto crop = qv::core::AllocateBgra8Frame(cw, ch);
            if (!crop.IsValid()) return false;
            for (uint32_t y = 0u; y < ch; ++y) {
                std::memcpy(crop.planes[0].ptr + static_cast<size_t>(y) * crop.planes[0].stride,
                            w->bgra_cache.planes[0].ptr + static_cast<size_t>(ry0 + y) * w->bgra_cache.planes[0].stride + static_cast<size_t>(rx0) * 4u,
                            static_cast<size_t>(cw) * 4u);
            }
            if (!w->plat->FallbackRasterizer().RecognizeOcrFallback(crop, w->lang, cflag, out)) return false;
            const float ox = static_cast<float>(rx0) / static_cast<float>(fw);
            const float oy = static_cast<float>(ry0) / static_cast<float>(fh);
            const float sx = static_cast<float>(cw) / static_cast<float>(fw);
            const float sy = static_cast<float>(ch) / static_cast<float>(fh);
            auto map_q = [&](qv::core::OcrQuad& q) noexcept {
                for (int i = 0; i < 4; ++i) { q.x[i] = ox + q.x[i] * sx; q.y[i] = oy + q.y[i] * sy; }
                q.RecomputeBounds();
            };
            for (auto& l : out.lines) map_q(l.quad);
            for (auto& t : out.tokens) map_q(t.quad);
            return true;
        };
        }

        qv::core::OcrDocument doc;
        const bool csnap = (job_cancel && *job_cancel) || wctx->st->cancel.load(std::memory_order_acquire);
        const bool ok = ExecuteThreeTierOcr(hooks, csnap ? &csnap : nullptr, doc);
        // NOTE: OcrDocument stays in unrotated [0,1] source-image space; CanvasOverlayView applies ForwardD4 once.
        if (!wctx->st->alive.load(std::memory_order_acquire) ||
            wctx->st->gen.load(std::memory_order_acquire) != wctx->my_gen) {
            return;
        }
        std::lock_guard<std::mutex> lk(wctx->st->mtx);
        wctx->st->pending_doc = std::move(doc);
        wctx->st->pending_ok = ok;
        wctx->st->pending_explicit = wctx->explicit_mode;
        if (wctx->st->window) {
            static_cast<qv::pal::IWindow*>(wctx->st->window)->PostWindowAppMsg(kMsgOcrReady, wctx->my_gen, 0);
        }
    };
    return session.services_.scheduler->Submit(job);
}

void ViewerOcrBridge::HandleReadyMessage(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t gen) noexcept {
    if (session.window_) session.window_->KillTimerId(kTimerOcrScanDelay);
    if (!shared_ || gen != shared_->gen.load(std::memory_order_acquire)) return;
    qv::core::OcrDocument doc;
    bool ok = false, explicit_mode = true;
    {
        std::lock_guard<std::mutex> lk(shared_->mtx);
        doc = std::move(shared_->pending_doc);
        ok = shared_->pending_ok;
        explicit_mode = shared_->pending_explicit;
    }
    ui_bridge.Root().Overlay().SetOcrScanning(false, qv::pal::SteadyClockMs());
    if (ok && !doc.Empty()) {
        ui_bridge.Root().Overlay().SetOcrDocument(std::move(doc), explicit_mode);
        if (explicit_mode) {
            ui_bridge.ShowTransientOsd(
                qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_OcrReady),
                qv::pal::SteadyClockMs(), 1400u);
        }
    } else if (explicit_mode) {
        ui_bridge.ShowTransientOsd(
            qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_OcrNoText),
            qv::pal::SteadyClockMs(), 1600u);
    }
    session.RenderCanvasGpu(false);
}

void ViewerOcrBridge::HandleTimer(ViewerSession& session, ViewerUiBridge& ui_bridge, uint32_t timer_id) noexcept {
    if (timer_id == kTimerOcrScanDelay) {
        if (session.window_) session.window_->KillTimerId(kTimerOcrScanDelay);
        if (ui_bridge.Root().Overlay().IsOcrScanning()) session.RenderCanvasGpu(false);
    } else if (timer_id == kTimerOcrIdleUnload) {
        if (session.window_) session.window_->KillTimerId(kTimerOcrIdleUnload);
        DestroyCachedAnalyzerContext();
    }
}

bool ViewerOcrBridge::HandleKeyDown(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                    uint32_t vk_code, uint8_t mods) noexcept {
    auto& ov = ui_bridge.Root().Overlay();
    const bool ctrl = (mods & qv::core::MOD_CTRL) != 0u;
    if (vk_code == 0x1Bu /* VK_ESCAPE */) {
        if (ov.HandleEscapeTwoStage()) {
            session.RenderCanvasGpu(false);
            return true;
        }
        return false;
    }
    if (!ov.OcrDoc().Empty() && ctrl && (vk_code == 'A' || vk_code == 'a') &&
        (ov.IsOcrExplicitMode() || ov.OcrSel().active)) {
        ov.OcrSel() = qv::core::SelectAll(ov.OcrDoc());
        session.RenderCanvasGpu(false);
        return true;
    }
    if (ov.OcrSel().active && ctrl && (vk_code == 'C' || vk_code == 'c')) {
        const std::string text = qv::core::SmartJoinSelectedText(ov.OcrDoc(), ov.OcrSel());
        if (!text.empty() && ViewerGalleryBridge::CopyUtf8ToClipboard(text)) {
            ui_bridge.ShowTransientOsd(
                qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_Copied),
                qv::pal::SteadyClockMs(), 1400u);
        }
        return true;
    }
    return false;
}

bool ViewerOcrBridge::HandleOverlayPointerOutcome(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                                  bool clicked_url, std::string_view url_utf8,
                                                  bool roi_completed, const float roi_norm[4]) noexcept {
    if (clicked_url && !url_utf8.empty()) {
        if (qv::core::IsSafeHttpUrl(url_utf8)) {
            (void)qv::pal::OpenExternalUrlUtf8(url_utf8);
        } else if (ViewerGalleryBridge::CopyUtf8ToClipboard(url_utf8)) {
            ui_bridge.ShowTransientOsd(
                qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_OcrUnsafeUrlCopied),
                qv::pal::SteadyClockMs(), 2000u);
        }
        return true;
    }
    if (roi_completed && roi_norm) {
        return TriggerOcr(session, ui_bridge, roi_norm, true);
    }
    return false;
}

void ViewerOcrBridge::OnImageChangedOrTransformed(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    CancelActiveOcr();
    if (session.window_) session.window_->KillTimerId(kTimerOcrScanDelay);
    ui_bridge.Root().Overlay().ClearOcr();
}

void ViewerOcrBridge::Detach() noexcept {
    CancelActiveOcr();
    if (shared_) {
        shared_->alive.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(shared_->mtx);
        shared_->window = nullptr;
    }
    DestroyCachedAnalyzerContext();
}

} // namespace qv::app
