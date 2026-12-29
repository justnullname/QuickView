#include "viewer_book_mode.h"
#include "viewer_plugin_decoder.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::app {

namespace {

uint64_t HashPath64Book(std::string_view p) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : p) {
        h ^= (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
        h *= 1099511628211ull;
    }
    return h;
}

std::string_view ExtOfPathBook(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    return p.substr(dot);
}

} // namespace

uint32_t ComputeReflowMappedPage(uint32_t old_page_index,
                                 uint32_t old_page_count,
                                 uint32_t new_page_count) noexcept {
    if (new_page_count <= 1u || old_page_count <= 1u) return 0u;
    const double ratio = std::clamp(
        static_cast<double>(old_page_index) / static_cast<double>(old_page_count - 1u),
        0.0, 1.0);
    const auto mapped = static_cast<uint32_t>(std::llround(ratio * static_cast<double>(new_page_count - 1u)));
    return std::min(new_page_count - 1u, mapped);
}

ViewerBookMode::ViewerBookMode()
    : roi_shared_(std::make_shared<RoiSharedState>()) {}

ViewerBookMode::~ViewerBookMode() {
    if (roi_shared_) {
        roi_shared_->alive.store(false, std::memory_order_release);
        roi_shared_->gen.fetch_add(1u, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lk(roi_shared_->mtx);
        roi_shared_->window = nullptr;
        roi_shared_->pending.reset();
    }
}

void ViewerBookMode::DetachWindow() noexcept {
    if (roi_shared_) {
        roi_shared_->gen.fetch_add(1u, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lk(roi_shared_->mtx);
        roi_shared_->window = nullptr;
        roi_shared_->pending.reset();
    }
}

void ViewerBookMode::OnDocumentActivated(std::string_view path_utf8,
                                         std::string_view plugin_id,
                                         uint8_t role,
                                         uint32_t caps,
                                         uint32_t page_index,
                                         uint32_t page_count,
                                         uint32_t logical_w,
                                         uint32_t logical_h) noexcept {
    const bool is_doc = (role == QVX_DECODER_ROLE_DOCUMENT) && (page_count > 1u || (caps & QVX_DECODER_CAP_VECTOR_ROI) != 0u);
    if (!is_doc || path_utf8.empty() || plugin_id.empty()) {
        Clear(nullptr);
        return;
    }
    const bool same_doc = (active_ && path_utf8_ == path_utf8 && plugin_id_ == plugin_id);
    active_ = true;
    path_utf8_.assign(path_utf8);
    plugin_id_.assign(plugin_id);
    caps_ = caps;
    page_count_ = std::max(1u, page_count);
    page_index_ = std::min(page_index, page_count_ - 1u);
    doc_w_ = logical_w;
    doc_h_ = logical_h;
    if (!same_doc) {
        archive_mem_doc_.reset();
        archive_entry_name_.clear();
        if (roi_shared_) {
            roi_shared_->gen.fetch_add(1u, std::memory_order_acq_rel);
            std::lock_guard<std::mutex> lk(roi_shared_->mtx);
            roi_shared_->pending.reset();
        }
    }
}

void ViewerBookMode::SetArchiveMemoryDoc(std::shared_ptr<const std::vector<uint8_t>> bytes,
                                         std::string_view entry_name) noexcept {
    if (bytes && bytes->size() <= kMaxArchiveMemDocBytes && !bytes->empty()) {
        archive_mem_doc_ = std::move(bytes);
        archive_entry_name_.assign(entry_name.empty() ? std::string_view("archive_doc.pdf") : entry_name);
    } else {
        archive_mem_doc_.reset();
        archive_entry_name_.clear();
    }
}

void ViewerBookMode::ReleaseRoiOverlay(ViewerSession* session) noexcept {
    if (roi_shared_) {
        roi_shared_->gen.fetch_add(1u, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lk(roi_shared_->mtx);
        roi_shared_->pending.reset();
    }
    if (session) session->InvalidateSvgRoi();
}

void ViewerBookMode::Clear(ViewerSession* session) noexcept {
    active_ = false;
    path_utf8_.clear();
    plugin_id_.clear();
    caps_ = 0u;
    page_index_ = 0u;
    page_count_ = 0u;
    doc_w_ = 0u;
    doc_h_ = 0u;
    archive_mem_doc_.reset();
    archive_entry_name_.clear();
    ReleaseRoiOverlay(session);
}

void ViewerBookMode::SubmitActivePageDecode(ViewerSession& session,
                                            bool preserve_ratio,
                                            uint32_t old_page_index,
                                            uint32_t old_page_count) noexcept {
    if (!active_ || !session.services_.scheduler) return;
    ReleaseRoiOverlay(&session);

    const uint64_t gen = session.services_.scheduler->BumpGeneration(qv::core::JobLane::InteractiveDecode);
    session.active_decode_gen_.store(gen, std::memory_order_release);

    struct PageCtx {
        ViewerSession*                              session = nullptr;
        uint64_t                                    gen = 0u;
        std::string                                 path;
        uint32_t                                    page_index = 0u;
        bool                                        preserve_ratio = false;
        uint32_t                                    old_page_index = 0u;
        uint32_t                                    old_page_count = 0u;
        std::shared_ptr<const std::vector<uint8_t>> mem_doc;
        std::string                                 entry_name;
    };
    auto* ctx = new PageCtx{&session, gen, path_utf8_, page_index_,
                            preserve_ratio, old_page_index, old_page_count,
                            archive_mem_doc_, archive_entry_name_};
    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::InteractiveDecode;
    job.generation_id = gen;
    job.priority = 1000;
    job.requires_disk_io = (ctx->mem_doc == nullptr);
    job.is_heavy_format = true;
    job.ctx = ctx;
    job.cleanup_fn = [](void* p) { delete static_cast<PageCtx*>(p); };
    job.run_fn = [](void* p, const bool* cancel_flag) {
        auto* c = static_cast<PageCtx*>(p);
        if (cancel_flag && *cancel_flag) return;
        auto res = std::make_unique<ViewerSession::AsyncDecodeResult>();
        res->generation = c->gen;
        res->path_utf8 = c->path;
        res->nav_index = c->session->navigator_ ? c->session->navigator_->CurrentIndex() : 0;

        qv::codecs::DecodeRequest req{};
        req.page_index = c->page_index;
        req.allow_yuv_output = false;
        req.cancel_flag = cancel_flag;

        if (c->mem_doc && !c->mem_doc->empty()) {
            const std::string_view ext = ExtOfPathBook(c->entry_name);
            auto try_mem_decode = [&](uint32_t pg) -> bool {
                req.page_index = pg;
                res->frame.Release();
                res->plugin_meta = PluginDecodeMeta{};
                if (TryDecodeWithPlugin(c->session->services_.plugin_host.get(),
                                        &c->session->services_.config_store,
                                        c->entry_name, c->mem_doc->data(), c->mem_doc->size(),
                                        ext, req, QVX_DECODER_PRIORITY_OVERRIDE,
                                        res->frame, res->plugin_meta)) {
                    return true;
                }
                return TryDecodeWithPlugin(c->session->services_.plugin_host.get(),
                                           &c->session->services_.config_store,
                                           c->entry_name, c->mem_doc->data(), c->mem_doc->size(),
                                           ext, req, QVX_DECODER_PRIORITY_FALLBACK,
                                           res->frame, res->plugin_meta);
            };
            if (try_mem_decode(c->page_index)) {
                if (c->preserve_ratio && res->plugin_meta.page_count > 0u) {
                    const uint32_t mapped = ComputeReflowMappedPage(
                        c->old_page_index, c->old_page_count, res->plugin_meta.page_count);
                    if (mapped != req.page_index && !(cancel_flag && *cancel_flag)) {
                        (void)try_mem_decode(mapped);
                    }
                }
                if (res->plugin_meta.ok && !res->plugin_meta.loader_name.empty()) {
                    res->loader_name = res->plugin_meta.loader_name;
                }
                res->ok = res->frame.IsValid();
            }
        } else {
            const std::string_view ext = ExtOfPathBook(c->path);
            bool ratio_applied = false;
            if (c->preserve_ratio && c->session->services_.plugin_host) {
                if (const auto* ovr = c->session->services_.plugin_host->FindDecoderForExtension(
                        ext, QVX_DECODER_PRIORITY_OVERRIDE, &c->session->services_.config_store)) {
                    uint64_t fsz = 0u, mtime = 0u;
                    (void)QueryFileStampForLease(c->path, fsz, mtime);
                    auto lease = c->session->services_.plugin_host->AcquireDecoderLease(ovr->id, c->path, fsz, mtime);
                    if (lease && lease->vtable && lease->vtable->get_page_info) {
                        std::lock_guard<std::mutex> dlk(lease->doc_mtx);
                        QVX_DecoderPageInfo pi{};
                        pi.struct_size = sizeof(pi);
                        if (lease->vtable->get_page_info(lease->doc, 0u, &pi) == QVX_OK && pi.page_count > 0u) {
                            req.page_index = ComputeReflowMappedPage(c->old_page_index, c->old_page_count, pi.page_count);
                            ratio_applied = true;
                        }
                    }
                }
            }
            auto src = c->session->services_.platform
                           ? c->session->services_.platform->OpenByteSource(c->path, true)
                           : nullptr;
            if (src && c->session->services_.codecs && c->session->services_.platform) {
                auto dec = ViewerMediaBridge::DecodeWithPalFallback(
                    *c->session->services_.codecs, *c->session->services_.platform, *src, ext, req,
                    c->session->services_.plugin_host.get(), &c->session->services_.config_store,
                    c->path, &res->plugin_meta);
                if (dec.has_value()) {
                    if (c->preserve_ratio && !ratio_applied && res->plugin_meta.page_count > 0u) {
                        const uint32_t mapped = ComputeReflowMappedPage(
                            c->old_page_index, c->old_page_count, res->plugin_meta.page_count);
                        if (mapped != req.page_index && !(cancel_flag && *cancel_flag)) {
                            req.page_index = mapped;
                            auto dec2 = ViewerMediaBridge::DecodeWithPalFallback(
                                *c->session->services_.codecs, *c->session->services_.platform, *src, ext, req,
                                c->session->services_.plugin_host.get(), &c->session->services_.config_store,
                                c->path, &res->plugin_meta);
                            if (dec2.has_value()) dec = std::move(dec2);
                        }
                    }
                    res->frame = std::move(*dec);
                    if (res->plugin_meta.ok && !res->plugin_meta.loader_name.empty()) {
                        res->loader_name = res->plugin_meta.loader_name;
                    }
                    res->ok = true;
                }
            }
        }
        if (cancel_flag && *cancel_flag) return;
        if (c->session->TryStoreDecodeResult(std::move(res)) && c->session->window_) {
            c->session->window_->PostWindowAppMsg(ViewerSession::kMsgDecodeReady, 0, 0);
        }
    };
    (void)session.services_.scheduler->Submit(job);
}

bool ViewerBookMode::TryStepPage(ViewerSession& session, ViewerUiBridge&, int32_t delta) noexcept {
    if (!IsMultiPage() || delta == 0) return false;
    const int64_t next = static_cast<int64_t>(page_index_) + (delta > 0 ? 1 : -1);
    if (next < 0 || next >= static_cast<int64_t>(page_count_)) return false;
    return TryJumpToPage(session, *session.ui_bridge_, static_cast<uint32_t>(next));
}

bool ViewerBookMode::TryJumpToPage(ViewerSession& session, ViewerUiBridge& ui_bridge, uint32_t target_page) noexcept {
    if (!IsMultiPage()) return false;
    const uint32_t clamped = std::min(target_page, page_count_ - 1u);
    if (clamped == page_index_) return true;
    page_index_ = clamped;
    char pbuf[32]{};
    std::snprintf(pbuf, sizeof(pbuf), "P%u / %u",
                  static_cast<unsigned>(page_index_ + 1u), static_cast<unsigned>(page_count_));
    ui_bridge.ShowTransientOsd(pbuf, qv::pal::SteadyClockMs(), 900u);
    SubmitActivePageDecode(session);
    return true;
}

void ViewerBookMode::ApplyToInfoPanelData(std::string_view active_path_utf8,
                                          qv::ui::InfoPanelData& out_data) const noexcept {
    if (active_ && page_count_ > 1u && active_path_utf8 == path_utf8_) {
        out_data.page_index = page_index_ + 1u;
        out_data.page_total = page_count_;
    }
}

void ViewerBookMode::ScheduleVectorRoiIfNeeded(ViewerSession& session) noexcept {
    if (!HasVectorRoi() || !session.window_) return;
    if (session.view_.scale <= kRoiZoomThreshold) {
        ReleaseRoiOverlay(&session);
        return;
    }
    session.window_->SetTimerMs(ViewerSession::kTimerSvgRoi, kVectorRoiDebounceMs);
}

bool ViewerBookMode::RunVectorRoiTimer(ViewerSession& session) noexcept {
    if (!HasVectorRoi()) return false;
    if (session.window_) session.window_->KillTimerId(ViewerSession::kTimerSvgRoi);

    const bool is_builtin_pdf = (plugin_id_ == "builtin.winrt_pdf");
    const auto vt = qv::core::ComputeVisualTransform(session.view_.transform);
    if (session.view_.scale <= kRoiZoomThreshold || vt.total_rot_steps != 0u || vt.phys_flip_h ||
        session.client_w_ == 0u || session.client_h_ == 0u || !session.services_.scheduler ||
        (is_builtin_pdf ? !session.services_.platform : !session.services_.plugin_host)) {
        ReleaseRoiOverlay(&session);
        session.RenderCanvasGpu(false);
        return true;
    }

    const float iw = static_cast<float>(std::max(1u, doc_w_ ? doc_w_ : session.img_logical_w_));
    const float ih = static_cast<float>(std::max(1u, doc_h_ ? doc_h_ : session.img_logical_h_));
    const float sw = iw * session.view_.scale;
    const float sh = ih * session.view_.scale;
    const float img_l = (static_cast<float>(session.client_w_) - sw) * 0.5f + session.view_.pan_x;
    const float img_t = (static_cast<float>(session.client_h_) - sh) * 0.5f + session.view_.pan_y;

    const float vis_l = std::max(0.0f, img_l);
    const float vis_t = std::max(0.0f, img_t);
    const float vis_r = std::min(static_cast<float>(session.client_w_), img_l + sw);
    const float vis_b = std::min(static_cast<float>(session.client_h_), img_t + sh);
    if (vis_r - vis_l < 16.0f || vis_b - vis_t < 16.0f) return true;

    const float nl = std::clamp((vis_l - img_l) / sw, 0.0f, 0.9995f);
    const float nt = std::clamp((vis_t - img_t) / sh, 0.0f, 0.9995f);
    const float nr = std::clamp((vis_r - img_l) / sw, nl + 0.0005f, 1.0f);
    const float nb = std::clamp((vis_b - img_t) / sh, nt + 0.0005f, 1.0f);

    const uint32_t vis_w = static_cast<uint32_t>(std::max(16L, std::lround(vis_r - vis_l)));
    const uint32_t vis_h = static_cast<uint32_t>(std::max(16L, std::lround(vis_b - vis_t)));
    uint32_t dst_w = vis_w, dst_h = vis_h;
    const uint32_t max_tex = session.services_.rhi ? std::min(session.services_.rhi->MaxTextureExtent(), kMaxRoiAxisPx) : kMaxRoiAxisPx;
    if (dst_w > max_tex || dst_h > max_tex) {
        const float s = std::min(static_cast<float>(max_tex) / static_cast<float>(dst_w),
                                 static_cast<float>(max_tex) / static_cast<float>(dst_h));
        dst_w = std::max(16u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_w) * s)));
        dst_h = std::max(16u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_h) * s)));
    }
    const float pan_x = (vis_l + vis_r) * 0.5f - static_cast<float>(session.client_w_) * 0.5f;
    const float pan_y = (vis_t + vis_b) * 0.5f - static_cast<float>(session.client_h_) * 0.5f;
    if (!roi_shared_) return true;
    const uint64_t gen = roi_shared_->gen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    {
        std::lock_guard<std::mutex> lk(roi_shared_->mtx);
        roi_shared_->window = session.window_.get();
    }

    struct RoiJobCtx {
        std::shared_ptr<RoiSharedState>             shared;
        qv::core::IPluginHost*                      plugin_host = nullptr;
        qv::pal::IPlatform*                         platform = nullptr;
        uint64_t                                    gen = 0u;
        std::string                                 plugin_id;
        std::string                                 path;
        uint32_t                                    page_index = 0u;
        float                                       rect[4]{};
        uint32_t                                    dst_w = 0u, dst_h = 0u;
        uint32_t                                    vis_w = 0u, vis_h = 0u;
        float                                       pan_x = 0.0f, pan_y = 0.0f;
        std::shared_ptr<const std::vector<uint8_t>> mem_doc;
        std::string                                 entry_name;
    };
    auto* ctx = new RoiJobCtx{roi_shared_, session.services_.plugin_host.get(), session.services_.platform.get(), gen, plugin_id_, path_utf8_, page_index_, {nl, nt, nr, nb}, dst_w, dst_h, vis_w, vis_h, pan_x, pan_y, archive_mem_doc_, archive_entry_name_};

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::ComputeAndPlugin;
    job.generation_id = 0u;
    job.priority = 200;
    job.requires_disk_io = (ctx->mem_doc == nullptr);
    job.ctx = ctx;
    job.cleanup_fn = [](void* p) { delete static_cast<RoiJobCtx*>(p); };
    job.run_fn = [](void* p, const bool* cancel_flag) {
        auto* c = static_cast<RoiJobCtx*>(p);
        if (!c || !c->shared || !c->shared->alive.load(std::memory_order_acquire) ||
            (cancel_flag && *cancel_flag) || c->shared->gen.load(std::memory_order_acquire) != c->gen) return;
        qv::core::PixelFrame frame;
        bool ok = false;
        if (c->mem_doc && !c->mem_doc->empty()) {
            ok = TryDecodePluginRegionFromMemory(c->plugin_host, c->plugin_id, c->entry_name,
                                                 c->mem_doc->data(), c->mem_doc->size(),
                                                 c->page_index, c->rect, c->dst_w, c->dst_h, cancel_flag, frame);
        } else if (c->plugin_id == "builtin.winrt_pdf") {
            if (c->platform) {
                auto src = c->platform->OpenByteSource(c->path, true);
                if (src) {
                    ok = c->platform->FallbackRasterizer().RasterizePdfPageRoiFallback(
                        *src, c->page_index, c->rect, c->dst_w, c->dst_h, frame);
                }
            }
        } else {
            ok = TryDecodePluginRegion(c->plugin_host, c->plugin_id, c->path,
                                       c->page_index, c->rect, c->dst_w, c->dst_h, cancel_flag, frame);
        }
        if (!ok) {
            return;
        }
        if (!c->shared->alive.load(std::memory_order_acquire) ||
            (cancel_flag && *cancel_flag) || c->shared->gen.load(std::memory_order_acquire) != c->gen) return;
        auto res = std::make_unique<RoiResult>();
        res->gen = c->gen; res->page_index = c->page_index; res->path_utf8 = c->path;
        res->frame = std::move(frame); res->pan_x = c->pan_x; res->pan_y = c->pan_y;
        res->dst_w = c->vis_w; res->dst_h = c->vis_h;
        std::lock_guard<std::mutex> lk(c->shared->mtx);
        if (!c->shared->alive.load(std::memory_order_acquire) ||
            c->shared->gen.load(std::memory_order_acquire) != c->gen) return;
        c->shared->pending = std::move(res);
        if (c->shared->window) {
            static_cast<qv::pal::IWindow*>(c->shared->window)->PostWindowAppMsg(kMsgBookRoiReady, c->gen, 0);
        }
    };
    (void)session.services_.scheduler->Submit(job);
    return true;
}

bool ViewerBookMode::OnBookRoiReadyMessage(ViewerSession& session, uint64_t gen) noexcept {
    if (!roi_shared_) return false;
    std::unique_ptr<RoiResult> res;
    {
        std::lock_guard<std::mutex> lk(roi_shared_->mtx);
        if (!roi_shared_->pending || roi_shared_->pending->gen != gen ||
            gen != roi_shared_->gen.load(std::memory_order_acquire)) {
            return false;
        }
        res = std::move(roi_shared_->pending);
    }
    if (!active_ || res->path_utf8 != path_utf8_ || res->page_index != page_index_ ||
        session.view_.scale <= kRoiZoomThreshold || !session.services_.rhi || !session.services_.rhi->IsGpuReady()) {
        return false;
    }
    session.InvalidateSvgRoi();
    session.svg_roi_tex_ = session.services_.rhi->UploadPixelFrame(res->frame, false);
    if (session.svg_roi_tex_ == qv::rhi::kInvalidTexture) return false;
    session.svg_roi_pan_x_ = res->pan_x;
    session.svg_roi_pan_y_ = res->pan_y;
    session.svg_roi_w_ = res->dst_w;
    session.svg_roi_h_ = res->dst_h;
    session.svg_roi_valid_ = true;
    session.RenderCanvasGpu(false);
    return true;
}

void ViewerBookMode::InvalidateForPluginParamChange(ViewerSession& session, std::string_view plugin_id) noexcept {
    if (session.services_.plugin_host) {
        session.services_.plugin_host->InvalidateDecoderCache(plugin_id);
    }
    if (active_ && (plugin_id.empty() || plugin_id == plugin_id_)) {
        if (session.frame_cache_ && !path_utf8_.empty()) {
            (void)session.frame_cache_->Remove(HashPath64Book(path_utf8_));
        }
        SubmitActivePageDecode(session, /*preserve_ratio=*/true, page_index_, page_count_);
    }
}

} // namespace qv::app
