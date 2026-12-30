#include "viewer_sr_bridge.h"
#include "qv_pal/platform.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::app {
namespace {

constexpr uint32_t kCmdCompareExit = 2403u;

bool IsUpscalerDesc(const qv::core::PluginDescriptor& p) noexcept {
    return !p.incompatible_abi &&
           (p.interfaces_mask & (1u << QVX_IFACE_IMAGE_PROCESSOR)) != 0u &&
           p.processor_kind == "upscaler";
}

struct GpuInvokeCtx {
    const QVX_Processor_VTable* vt = nullptr;
    QVX_ProcContext             proc_ctx = nullptr;
    QVX_ProcExecuteParams       params{};
    int32_t                     last_hr = QVX_E_FAIL;
};

bool GpuInvokeThunk(void* raw, void*, void* in_tex, void* out_tex) noexcept {
    auto* c = static_cast<GpuInvokeCtx*>(raw);
    if (!c || !c->vt || !c->vt->process_gpu) return false;
    c->last_hr = c->vt->process_gpu(c->proc_ctx, static_cast<ID3D11Texture2D*>(in_tex),
                                    static_cast<ID3D11Texture2D*>(out_tex), &c->params);
    return c->last_hr == QVX_OK;
}

bool TryExtractJsonString(std::string_view json, std::string_view key, std::string& out) {
    const size_t kpos = json.find(key);
    if (kpos == std::string_view::npos) return false;
    size_t pos = json.find(':', kpos + key.size());
    if (pos == std::string_view::npos) return false;
    pos = json.find('"', pos + 1u);
    if (pos == std::string_view::npos) return false;
    const size_t end = json.find('"', pos + 1u);
    if (end == std::string_view::npos || end <= pos + 1u) return false;
    out.assign(json.substr(pos + 1u, end - pos - 1u));
    return true;
}

bool TryExtractJsonBool(std::string_view json, std::string_view key, bool& out) noexcept {
    const size_t kpos = json.find(key);
    if (kpos == std::string_view::npos) return false;
    size_t pos = json.find(':', kpos + key.size());
    if (pos == std::string_view::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (json.substr(pos, 4u) == "true") { out = true; return true; }
    if (json.substr(pos, 5u) == "false") { out = false; return true; }
    return false;
}

} // namespace

bool IsSrInputAllowed(const SrSafetyCheckInput& in) noexcept {
    if (in.img_w == 0u || in.img_h == 0u || in.is_webview_svg) return false;
    if (in.img_w > ViewerSrBridge::kMaxSrDim || in.img_h > ViewerSrBridge::kMaxSrDim) return false;
    if (static_cast<uint64_t>(in.img_w) * in.img_h > ViewerSrBridge::kMaxSrPixels) return false;
    return in.anim_frame_count <= ViewerSrBridge::kMaxSrAnimFrames;
}

SrPluginSchedulingParams ReadSrPluginSchedulingParams(const qv::core::AppConfig& cfg,
                                                      std::string_view plugin_id) noexcept {
    SrPluginSchedulingParams p{};
    if (plugin_id.empty()) return p;
    float v = 0.0f;
    if (cfg.GetPluginParamNumber(plugin_id, "auto_trigger", v)) p.auto_trigger = (v >= 0.5f);
    if (cfg.GetPluginParamNumber(plugin_id, "auto_max_width", v)) p.auto_max_width = std::clamp(static_cast<int32_t>(std::lround(v)), 0, 8192);
    if (cfg.GetPluginParamNumber(plugin_id, "auto_max_height", v)) p.auto_max_height = std::clamp(static_cast<int32_t>(std::lround(v)), 0, 8192);
    if (cfg.GetPluginParamNumber(plugin_id, "debounce_ms", v)) p.debounce_ms = std::clamp(static_cast<int32_t>(std::lround(v)), 0, 5000);
    if (cfg.GetPluginParamNumber(plugin_id, "open_in_compare", v)) p.open_in_compare = (v >= 0.5f);
    return p;
}

float ComputeSrViewportStretchRatio(float view_scale, bool) noexcept {
    return (view_scale > 1.01f) ? view_scale : 2.0f;
}

bool CanFastSwitchCachedSr(const SrCacheMatchQuery& q) noexcept {
    if (!q.has_cached_tex || q.cached_path.empty() || q.cached_plugin_id.empty()) return false;
    if (q.cached_path != q.cur_path || q.cached_plugin_id != q.cur_plugin_id || q.cached_preset_id != q.cur_preset_id) return false;
    return q.cached_scale_factor + 0.01f >= std::max(1.0f, q.required_scale);
}

SrRunOutcome ExecuteSrPolicy(SrBackendInvokeFn invoke_fn, void* ctx, const bool* cancel_flag) noexcept {
    SrRunOutcome out{};
    if (!invoke_fn || (cancel_flag && *cancel_flag)) {
        out.cancelled = (cancel_flag && *cancel_flag);
        return out;
    }
    const int32_t hr = invoke_fn(ctx, cancel_flag, out.out_w, out.out_h, out.out_tex);
    out.error_code = hr;
    if (hr == QVX_E_ABORT || (cancel_flag && *cancel_flag)) { out.cancelled = true; return out; }
    // Neural SR never downgrades to spatial scaling algorithms (FSR lives in Image -> Scaling).
    out.succeeded = (hr == QVX_OK && out.out_tex != qv::rhi::kInvalidTexture);
    return out;
}

ViewerSrBridge::ViewerSrBridge() : shared_(std::make_shared<SrSharedState>()) {}

ViewerSrBridge::~ViewerSrBridge() {
    CancelActiveJob();
    if (shared_) {
        shared_->alive.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(shared_->mtx);
        shared_->window = nullptr;
    }
}

void ViewerSrBridge::CancelActiveJob() noexcept {
    if (shared_) {
        shared_->cancel.store(true, std::memory_order_release);
        shared_->gen.fetch_add(1u, std::memory_order_acq_rel);
    }
}

void ViewerSrBridge::ReleaseUpscaledTex(qv::rhi::IRhiDevice* rhi) noexcept {
    if (rhi && upscaled_tex_ != qv::rhi::kInvalidTexture) rhi->ReleaseTexture(upscaled_tex_);
    upscaled_tex_ = qv::rhi::kInvalidTexture;
    cached_path_utf8_.clear();
    cached_plugin_id_.clear();
    cached_preset_id_.clear();
    cached_scale_factor_ = 0.0f;
    sr_displayed_on_canvas_ = false;
    sr_badge_utf8_.clear();
}

void ViewerSrBridge::RefreshRegistration(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    auto* host = session.services_.plugin_host.get();
    if (!host) { upscaler_plugin_id_.clear(); return; }
    const auto& cfg = session.services_.config_store.Config();
    upscaler_plugin_id_.clear();
    if (!cfg.active_upscaler_plugin_id.empty()) {
        if (const auto* d = host->FindPluginByInterface(QVX_IFACE_IMAGE_PROCESSOR, cfg.active_upscaler_plugin_id,
                                                        &session.services_.config_store); d && IsUpscalerDesc(*d)) {
            upscaler_plugin_id_ = d->id;
        }
    }
    if (upscaler_plugin_id_.empty()) {
        for (const auto& p : host->Plugins()) {
            if (!IsUpscalerDesc(p)) continue;
            if (const auto* pc = cfg.FindPluginConfig(p.id); pc && !pc->enabled) continue;
            upscaler_plugin_id_ = p.id;
            break;
        }
    }
    if (session.cmd_bus_ && !compare_cmd_registered_) {
        bind_ctx_ = {this, &session, &ui_bridge};
        qv::core::CommandDesc ce{}; ce.id = kCmdCompareExit; ce.key = "core.compare.exit";
        ce.group = qv::core::CommandGroup::View; ce.required_mask = qv::core::WHEN_IS_COMPARE_MODE; ce.user_ctx = &bind_ctx_;
        ce.invoke = [](void* c, const qv::core::CommandContext&) { auto* bp = static_cast<BindPair*>(c); return bp && bp->sr && bp->s && bp->ui && bp->sr->ExitCompareIfActive(*bp->s, *bp->ui); };
        if (session.cmd_bus_->RegisterCommand(ce) != qv::core::kInvalidCommandId) compare_cmd_registered_ = true;
    }
}

void ViewerSrBridge::OnPluginConfigChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    RefreshRegistration(session, ui_bridge);
    if (upscaled_tex_ == qv::rhi::kInvalidTexture) return;
    const auto& cfg = session.services_.config_store.Config();
    const auto* pc = cfg.FindPluginConfig(cached_plugin_id_);
    const bool disabled = (pc && !pc->enabled) ||
                          (session.services_.plugin_host && !session.services_.plugin_host->FindPlugin(cached_plugin_id_));
    const std::string_view cur_preset = pc ? std::string_view(pc->active_preset) : std::string_view{};
    if (disabled || cur_preset != cached_preset_id_) {
        compare_active_ = false;
        if (session.services_.rhi) session.services_.rhi->SetCanvasComposeOverride(qv::rhi::kInvalidTexture, -1.0f, -1);
        ReleaseUpscaledTex(session.services_.rhi.get());
        ui_bridge.Root().Overlay().SetCompareDivider(false, 0.5f);
        session.RenderCanvasGpu(false);
    }
}

float ViewerSrBridge::EstimateRequiredScale(ViewerSession& session, std::string_view plugin_id,
                                            std::string_view preset_id) const noexcept {
    const float stretch = ComputeSrViewportStretchRatio(session.view_.scale, true);
    auto* host = session.services_.plugin_host.get();
    if (host && session.img_logical_w_ > 0u && session.img_logical_h_ > 0u && host->IsPluginLoaded(plugin_id)) {
        if (const QVX_PluginHeader* hdr = host->GetLoadedHeader(plugin_id); hdr && hdr->get_interface) {
            const auto* vt = static_cast<const QVX_Processor_VTable*>(
                hdr->get_interface(QVX_IFACE_IMAGE_PROCESSOR, QVX_PROCESSOR_INTERFACE_VERSION));
            if (vt && vt->query_output_size) {
                uint32_t ow = 0u, oh = 0u;
                const std::string pz(preset_id);
                vt->query_output_size(pz.empty() ? nullptr : pz.c_str(),
                                      session.img_logical_w_, session.img_logical_h_, stretch, &ow, &oh);
                if (ow > 0u) return static_cast<float>(ow) / static_cast<float>(session.img_logical_w_);
            }
        }
    }
    return (stretch <= 2.2f) ? 2.0f : ((stretch <= 3.2f) ? 3.0f : 4.0f);
}

bool ViewerSrBridge::TriggerUpscale(ViewerSession& session, ViewerUiBridge& ui_bridge, bool is_auto) noexcept {
    return TriggerUpscaleForPlugin(session, ui_bridge, upscaler_plugin_id_, is_auto, {});
}

bool ViewerSrBridge::TriggerUpscaleForPlugin(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                             std::string_view plugin_id, bool is_auto,
                                             std::string_view params_json_utf8) noexcept {
    if (plugin_id.empty() || !session.services_.rhi || !session.services_.scheduler ||
        !session.services_.plugin_host || session.primary_tex_ == qv::rhi::kInvalidTexture) return false;
    if (is_auto && compare_active_) return false;
    const auto* desc = session.services_.plugin_host->FindPlugin(plugin_id);
    if (!desc || desc->incompatible_abi || (desc->interfaces_mask & (1u << QVX_IFACE_IMAGE_PROCESSOR)) == 0u) return false;
    const auto& cfg = session.services_.config_store.Config();
    const auto* pc = cfg.FindPluginConfig(plugin_id);
    if (pc && !pc->enabled) return false;

    const SrSafetyCheckInput guard{
        session.img_logical_w_, session.img_logical_h_,
        session.media_bridge_ && session.media_bridge_->IsWebViewSvgActive(),
        (session.media_bridge_ && session.media_bridge_->IsAnimationActive()) ? session.media_bridge_->AnimFrameCount() : 1u};
    if (!IsSrInputAllowed(guard)) {
        if (!is_auto) {
            ui_bridge.ShowTransientOsd(qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_SrSkippedLimit),
                                       qv::pal::SteadyClockMs(), 1800u);
        }
        return false;
    }

    const SrPluginSchedulingParams sp = ReadSrPluginSchedulingParams(cfg, plugin_id);
    std::string chosen_preset = pc ? pc->active_preset : std::string{};
    bool open_compare = sp.open_in_compare && !is_auto;
    if (!params_json_utf8.empty()) {
        std::string jpreset;
        if (TryExtractJsonString(params_json_utf8, "\"preset\"", jpreset)) chosen_preset = std::move(jpreset);
        bool jcmp = open_compare;
        if (!is_auto && TryExtractJsonBool(params_json_utf8, "\"open_compare\"", jcmp)) open_compare = jcmp;
    }

    const auto* cur = session.navigator_ ? session.navigator_->CurrentItem() : nullptr;
    const std::string cur_path = cur ? cur->full_path_utf8 : std::string{};
    const float stretch_ratio = ComputeSrViewportStretchRatio(session.view_.scale, is_auto);

    CancelActiveJob();
    const uint64_t my_gen = shared_->gen.load(std::memory_order_acquire);
    shared_->cancel.store(false, std::memory_order_release);
    shared_->progress_01.store(0.0f, std::memory_order_release);
    const std::string_view proc_lbl = qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_SrProcessing);
    { std::lock_guard<std::mutex> lk(shared_->mtx); shared_->window = session.window_.get(); shared_->progress_text.assign(proc_lbl); }
    ui_bridge.SetPersistentOsd(proc_lbl, 0.0f);

    struct SrJobCtx {
        std::shared_ptr<SrSharedState> st;
        qv::rhi::IRhiDevice*           rhi = nullptr;
        qv::core::IPluginHost*         host = nullptr;
        std::string                    pid{}, preset_id{}, path_utf8{}, model_name{};
        qv::rhi::RhiTextureHandle      in_tex = qv::rhi::kInvalidTexture;
        uint32_t                       in_w = 0u, in_h = 0u;
        uint64_t                       gen = 0u;
        bool                           open_compare = false;
        float                          stretch_ratio = 2.0f, scale = 2.0f;
    };

    auto* jctx = new (std::nothrow) SrJobCtx{
        shared_, session.services_.rhi.get(), session.services_.plugin_host.get(),
        std::string(plugin_id), std::move(chosen_preset), cur_path, {}, session.primary_tex_,
        session.img_logical_w_, session.img_logical_h_, my_gen, open_compare, stretch_ratio, 2.0f};
    if (!jctx) return false;

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::ComputeAndPlugin;
    job.generation_id = my_gen;
    job.priority = 10;
    job.ctx = jctx;
    job.cleanup_fn = [](void* raw) { delete static_cast<SrJobCtx*>(raw); };
    job.run_fn = [](void* raw, const bool* job_cancel) {
        auto* d = static_cast<SrJobCtx*>(raw);
        if (!d) return;
        const uint64_t t0_ms = qv::pal::SteadyClockMs();
        auto backend = [](void* bctx, const bool*, uint32_t& out_w, uint32_t& out_h,
                          qv::rhi::RhiTextureHandle& out_tex) -> int32_t {
            auto* jd = static_cast<SrJobCtx*>(bctx);
            if (!jd->host->EnsurePluginLoaded(jd->pid)) return QVX_E_MISSING_ASSET;
            const QVX_PluginHeader* hdr = jd->host->GetLoadedHeader(jd->pid);
            if (!hdr || !hdr->get_interface) return QVX_E_FAIL;
            const auto* vt = static_cast<const QVX_Processor_VTable*>(
                hdr->get_interface(QVX_IFACE_IMAGE_PROCESSOR, QVX_PROCESSOR_INTERFACE_VERSION));
            if (!vt || !vt->create_context || !vt->destroy_context || !vt->process_gpu) return QVX_E_FAIL;

            std::vector<qv::core::PluginPresetReflect> presets;
            (void)jd->host->QueryPluginPresets(jd->pid, presets, nullptr);
            const qv::core::PluginPresetReflect* chosen = nullptr;
            if (!jd->preset_id.empty()) {
                for (const auto& pr : presets) if (pr.preset_id == jd->preset_id) { chosen = &pr; break; }
            }
            if (!chosen) for (const auto& pr : presets) if (pr.is_installed) { chosen = &pr; break; }
            if (!chosen && !presets.empty()) chosen = &presets.front();
            const char* preset_id = nullptr;
            if (chosen) {
                if (!chosen->is_installed) return QVX_E_MISSING_ASSET;
                preset_id = chosen->preset_id.c_str();
                jd->model_name = chosen->display_name_utf8;
                if (chosen->scale_factor >= 1.0f) jd->scale = chosen->scale_factor;
            }
            out_w = static_cast<uint32_t>(std::lround(static_cast<float>(jd->in_w) * jd->scale));
            out_h = static_cast<uint32_t>(std::lround(static_cast<float>(jd->in_h) * jd->scale));
            if (vt->query_output_size) {
                vt->query_output_size(preset_id, jd->in_w, jd->in_h, jd->stretch_ratio, &out_w, &out_h);
            }
            if (out_w == 0u || out_h == 0u) return QVX_E_INVALIDARG;
            if (jd->in_w > 0u) jd->scale = static_cast<float>(out_w) / static_cast<float>(jd->in_w);

            auto* dev = static_cast<ID3D11Device*>(jd->rhi->NativeD3D11Device());
            if (!dev) return QVX_E_DEVICE_REMOVED;
            QVX_ProcContext pctx = vt->create_context(dev, preset_id);
            if (!pctx) return QVX_E_MISSING_ASSET;

            GpuInvokeCtx gctx{};
            gctx.vt = vt; gctx.proc_ctx = pctx;
            gctx.params.struct_size = sizeof(QVX_ProcExecuteParams);
            gctx.params.in_width = jd->in_w; gctx.params.in_height = jd->in_h;
            gctx.params.out_width = out_w; gctx.params.out_height = out_h;
            gctx.params.cancel.user_data = &jd->st->cancel;
            gctx.params.cancel.check_cancel = [](void* u) -> bool {
                return u && static_cast<std::atomic<bool>*>(u)->load(std::memory_order_acquire);
            };
            gctx.params.progress_user_data = jd;
            gctx.params.on_progress = [](float p01, void* u) {
                auto* dd = static_cast<SrJobCtx*>(u);
                if (!dd || !dd->st->alive.load(std::memory_order_acquire) ||
                    dd->st->gen.load(std::memory_order_acquire) != dd->gen) return;
                dd->st->progress_01.store(p01, std::memory_order_release);
                std::lock_guard<std::mutex> lk(dd->st->mtx);
                if (dd->st->window) static_cast<qv::pal::IWindow*>(dd->st->window)->PostWindowAppMsg(kMsgSrProgress, dd->gen, 0);
            };

            out_tex = jd->rhi->RunGpuImageProcessor(jd->in_tex, out_w, out_h,
                                                    (vt->caps & QVX_PROC_CAP_HDR_FP16) != 0u, &GpuInvokeThunk, &gctx);
            vt->destroy_context(pctx);
            return (out_tex != qv::rhi::kInvalidTexture) ? QVX_OK : gctx.last_hr;
        };

        const bool is_cancelled = (job_cancel && *job_cancel) || d->st->cancel.load(std::memory_order_acquire);
        SrRunOutcome outcome = ExecuteSrPolicy(backend, d, is_cancelled ? &is_cancelled : nullptr);
        outcome.scale_factor = d->scale; outcome.model_name = d->model_name;
        outcome.path_utf8 = d->path_utf8; outcome.plugin_id = d->pid; outcome.preset_id = d->preset_id;
        outcome.elapsed_ms = static_cast<double>(qv::pal::SteadyClockMs() - t0_ms);
        if (d->st->gen.load(std::memory_order_acquire) != d->gen || !d->st->alive.load(std::memory_order_acquire)) {
            if (outcome.out_tex != qv::rhi::kInvalidTexture) d->rhi->ReleaseTexture(outcome.out_tex);
            return;
        }
        std::lock_guard<std::mutex> lk(d->st->mtx);
        d->st->result = outcome;
        if (d->st->window) static_cast<qv::pal::IWindow*>(d->st->window)->PostWindowAppMsg(kMsgSrDone, d->gen, d->open_compare ? 1 : 0);
    };
    return session.services_.scheduler->Submit(job);
}

void ViewerSrBridge::HandleProgressMessage(ViewerUiBridge& ui_bridge) noexcept {
    if (!shared_) return;
    std::string txt; float prog = -1.0f;
    { std::lock_guard<std::mutex> lk(shared_->mtx); txt = shared_->progress_text; prog = shared_->progress_01.load(std::memory_order_acquire); }
    if (prog >= 0.01f && prog <= 1.0f) {
        char pbuf[160]{};
        std::snprintf(pbuf, sizeof(pbuf), "%s %d%%", txt.c_str(), static_cast<int>(std::lround(prog * 100.0f)));
        ui_bridge.SetPersistentOsd(pbuf, prog);
        return;
    }
    ui_bridge.SetPersistentOsd(txt, prog);
}

void ViewerSrBridge::HandleDoneMessage(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                       uint64_t gen, bool open_compare) noexcept {
    ui_bridge.ClearPersistentOsd();
    if (!shared_ || gen != shared_->gen.load(std::memory_order_acquire)) return;
    SrRunOutcome res{};
    { std::lock_guard<std::mutex> lk(shared_->mtx); res = shared_->result; shared_->result = {}; }
    if (res.cancelled) {
        if (res.out_tex != qv::rhi::kInvalidTexture && session.services_.rhi) session.services_.rhi->ReleaseTexture(res.out_tex);
        return;
    }
    if (!res.succeeded) {
        if (res.out_tex != qv::rhi::kInvalidTexture && session.services_.rhi) session.services_.rhi->ReleaseTexture(res.out_tex);
        const auto sid = (res.error_code == QVX_E_MISSING_ASSET) ? qv::ui::StringId::OSD_SrMissingModel : qv::ui::StringId::OSD_SrFailed;
        ui_bridge.ShowTransientOsd(qv::ui::GetString(ui_bridge.ActiveLanguage(), sid), qv::pal::SteadyClockMs(), 3000u, -1.0f, true);
        return;
    }
    ReleaseUpscaledTex(session.services_.rhi.get());
    upscaled_tex_ = res.out_tex;
    cached_path_utf8_ = std::move(res.path_utf8);
    cached_plugin_id_ = std::move(res.plugin_id);
    cached_preset_id_ = std::move(res.preset_id);
    cached_scale_factor_ = res.scale_factor;
    sr_displayed_on_canvas_ = true;
    char badge[16]{};
    std::snprintf(badge, sizeof(badge), "\xE2\x98\x85%gx", static_cast<double>(res.scale_factor));
    sr_badge_utf8_ = badge;
    compare_active_ = open_compare;
    split_ratio_ = 0.5f;
    session.services_.rhi->SetCanvasComposeOverride(upscaled_tex_, open_compare ? split_ratio_ : 0.0f, -1);
    ui_bridge.Root().Overlay().SetCompareDivider(open_compare, 0.5f);
    if (!res.model_name.empty()) {
        char okbuf[160]{};
        std::snprintf(okbuf, sizeof(okbuf), "%s \xC2\xB7 %.0f ms", res.model_name.c_str(), res.elapsed_ms);
        ui_bridge.ShowTransientOsd(okbuf, qv::pal::SteadyClockMs(), 2000u);
    }
    session.RenderCanvasGpu(false);
}

void ViewerSrBridge::OnCompareRatioChanged(ViewerSession& session, float ratio) noexcept {
    if (!compare_active_ || upscaled_tex_ == qv::rhi::kInvalidTexture || !session.services_.rhi) return;
    split_ratio_ = std::clamp(ratio, 0.05f, 0.95f);
    session.services_.rhi->SetCanvasComposeOverride(upscaled_tex_, split_ratio_, -1);
    session.RenderCanvasGpu(false);
}

bool ViewerSrBridge::ExitCompareIfActive(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    if (!compare_active_) return false;
    compare_active_ = false;
    if (session.services_.rhi) session.services_.rhi->SetCanvasComposeOverride(qv::rhi::kInvalidTexture, -1.0f, -1);
    ReleaseUpscaledTex(session.services_.rhi.get());
    ui_bridge.Root().Overlay().SetCompareDivider(false, 0.5f);
    session.RenderCanvasGpu(false);
    return true;
}

void ViewerSrBridge::OnZoomChanged(ViewerSession& session, ViewerUiBridge&) noexcept {
    if (compare_active_) return;
    if (session.view_.scale <= 1.0f) {
        if (session.window_) session.window_->KillTimerId(kTimerSrDebounce);
        if (upscaled_tex_ != qv::rhi::kInvalidTexture && sr_displayed_on_canvas_) {
            // 0ms switch back to native 1.0x original WITHOUT destroying upscaled_tex_.
            if (session.services_.rhi) session.services_.rhi->SetCanvasComposeOverride(qv::rhi::kInvalidTexture, -1.0f, -1);
            sr_displayed_on_canvas_ = false;
            session.RenderCanvasGpu(false);
        }
        return;
    }
    if (session.view_.scale <= 1.01f || upscaler_plugin_id_.empty()) return;
    const auto& cfg = session.services_.config_store.Config();
    const auto* pc = cfg.FindPluginConfig(upscaler_plugin_id_);
    const std::string_view cur_preset = pc ? std::string_view(pc->active_preset) : std::string_view{};
    const auto* cur = session.navigator_ ? session.navigator_->CurrentItem() : nullptr;
    const std::string_view cur_path = cur ? std::string_view(cur->full_path_utf8) : std::string_view{};
    if (upscaled_tex_ != qv::rhi::kInvalidTexture) {
        const SrCacheMatchQuery q{
            true, cached_path_utf8_, cached_plugin_id_, cached_preset_id_, cached_scale_factor_,
            cur_path, upscaler_plugin_id_, cur_preset,
            EstimateRequiredScale(session, upscaler_plugin_id_, cur_preset)};
        if (CanFastSwitchCachedSr(q)) {
            if (session.window_) session.window_->KillTimerId(kTimerSrDebounce);
            if (!sr_displayed_on_canvas_ && session.services_.rhi) {
                session.services_.rhi->SetCanvasComposeOverride(upscaled_tex_, 0.0f, -1);
                sr_displayed_on_canvas_ = true;
                session.RenderCanvasGpu(false);
            }
            return;
        }
    }
    const SrPluginSchedulingParams sp = ReadSrPluginSchedulingParams(cfg, upscaler_plugin_id_);
    if (!sp.auto_trigger || !session.window_) return;
    const uint32_t max_w = static_cast<uint32_t>(std::max(0, sp.auto_max_width));
    const uint32_t max_h = static_cast<uint32_t>(std::max(0, sp.auto_max_height));
    if ((max_w == 0u || session.img_logical_w_ <= max_w) && (max_h == 0u || session.img_logical_h_ <= max_h)) {
        session.window_->SetTimerMs(kTimerSrDebounce, static_cast<uint32_t>(std::clamp(sp.debounce_ms, 10, 5000)));
    }
}

void ViewerSrBridge::HandleDebounceTimer(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    if (session.window_) session.window_->KillTimerId(kTimerSrDebounce);
    if (!compare_active_ && session.view_.scale > 1.01f) (void)TriggerUpscale(session, ui_bridge, true);
}

void ViewerSrBridge::OnImageChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    CancelActiveJob();
    if (session.window_) session.window_->KillTimerId(kTimerSrDebounce);
    compare_active_ = false;
    if (session.services_.rhi) session.services_.rhi->SetCanvasComposeOverride(qv::rhi::kInvalidTexture, -1.0f, -1);
    ReleaseUpscaledTex(session.services_.rhi.get());
    ui_bridge.Root().Overlay().SetCompareDivider(false, 0.5f);
    ui_bridge.ClearPersistentOsd();
}

void ViewerSrBridge::Detach(qv::rhi::IRhiDevice* rhi) noexcept {
    CancelActiveJob();
    if (shared_) { std::lock_guard<std::mutex> lk(shared_->mtx); shared_->window = nullptr; }
    if (rhi) rhi->SetCanvasComposeOverride(qv::rhi::kInvalidTexture, -1.0f, -1);
    ReleaseUpscaledTex(rhi);
    compare_active_ = false;
}

} // namespace qv::app
