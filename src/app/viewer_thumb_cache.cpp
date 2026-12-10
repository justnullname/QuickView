#include "viewer_gallery_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <cstdio>

namespace qv::app {

qv::ui::GalleryThumbInfo ViewerGalleryBridge::LookupThumb(size_t item_index,
                                                          uint32_t desired_tier_px) noexcept {
    if (!bound_session_ || !bound_session_->navigator_) return {};
    const auto* item = bound_session_->navigator_->ItemAt(item_index);
    if (!item || item->is_cloud_placeholder) return {};

    qv::ui::GalleryThumbInfo best{};
    for (auto& e : thumb_cache_) {
        if (e.path_utf8 == item->full_path_utf8 && e.tex != qv::rhi::kInvalidTexture) {
            e.last_use_tick = ++thumb_lru_tick_;
            best.tex_handle = e.tex;
            best.tex_w = e.w;
            best.tex_h = e.h;
            if (e.tier_px >= desired_tier_px) return best;
        }
    }
    return best;
}

void ViewerGalleryBridge::RequestVisibleThumbs(size_t first_idx, size_t last_idx, size_t center_idx,
                                               uint32_t desired_tier_px) noexcept {
    if (!bound_session_ || !bound_session_->navigator_ || !bound_session_->services_.scheduler ||
        !bound_session_->services_.platform || !bound_session_->services_.codecs) return;
    const size_t n = bound_session_->navigator_->Count();
    if (n == 0u) return;

    const size_t lo = (first_idx > 2u) ? (first_idx - 2u) : 0u;
    const size_t hi = std::min(n - 1u, last_idx + 2u);

    std::vector<size_t> order;
    order.reserve(hi - lo + 1u);
    for (size_t i = lo; i <= hi; ++i) order.push_back(i);
    std::sort(order.begin(), order.end(), [center_idx](size_t a, size_t b) {
        const size_t da = (a > center_idx) ? (a - center_idx) : (center_idx - a);
        const size_t db = (b > center_idx) ? (b - center_idx) : (center_idx - b);
        return da < db;
    });

    auto* platform = bound_session_->services_.platform.get();
    auto* codecs = bound_session_->services_.codecs.get();
    auto* scheduler = bound_session_->services_.scheduler.get();

    for (size_t idx : order) {
        const auto* item = bound_session_->navigator_->ItemAt(idx);
        if (!item) continue;
        // Hard Red Line: strictly skip OneDrive / iCloud offline placeholders to prevent silent hydration
        if (item->is_cloud_placeholder || platform->IsCloudPlaceholder(item->full_path_utf8)) continue;

        bool cached = false;
        for (const auto& e : thumb_cache_) {
            if (e.path_utf8 == item->full_path_utf8 && e.tier_px >= desired_tier_px) {
                cached = true;
                break;
            }
        }
        if (cached) continue;

        {
            std::lock_guard<std::mutex> lk(thumb_mtx_);
            if (in_flight_.size() >= kMaxInFlightThumbs) break;
            bool busy = false;
            for (const auto& f : in_flight_) {
                if (f.path_utf8 == item->full_path_utf8 && f.tier_px >= desired_tier_px) {
                    busy = true;
                    break;
                }
            }
            if (busy) continue;
            in_flight_.push_back(InFlightKey{item->full_path_utf8, desired_tier_px});
        }

        struct ThumbJobCtx {
            ViewerGalleryBridge*               self;
            std::shared_ptr<std::atomic<bool>> alive;
            qv::pal::IPlatform*                platform;
            qv::codecs::CodecRegistry*         codecs;
            std::string                        path_utf8;
            std::string                        ext_lower;
            uint32_t                           tier_px;
        };
        auto* jctx = new ThumbJobCtx{this, alive_, platform, codecs, item->full_path_utf8, item->ext_lower, desired_tier_px};

        qv::core::JobDesc job{};
        job.lane = qv::core::JobLane::ThumbnailAndIo;
        job.priority = 0;
        job.requires_disk_io = true;
        job.ctx = jctx;
        job.cleanup_fn = [](void* raw) { delete static_cast<ThumbJobCtx*>(raw); };
        job.run_fn = [](void* raw, const bool* cancel_flag) {
            auto* c = static_cast<ThumbJobCtx*>(raw);
            qv::core::PixelFrame frame;
            bool ok = false;
            const bool cancelled = (cancel_flag && *cancel_flag);
            if (!cancelled && c->alive->load(std::memory_order_acquire) &&
                !c->platform->IsCloudPlaceholder(c->path_utf8)) {
                if (auto src = c->platform->OpenByteSource(c->path_utf8, false)) {
                    qv::codecs::DecodeRequest req{};
                    req.target_max_edge = c->tier_px;
                    req.is_thumbnail = true;
                    req.fast_first_frame_preview = true;
                    req.allow_yuv_output = false;
                    req.cancel_flag = cancel_flag;
                    auto r = ViewerMediaBridge::DecodeWithPalFallback(
                        *c->codecs, *c->platform, *src, c->ext_lower, req);
                    if (r.has_value() && r->IsValid()) {
                        frame = std::move(*r);
                        ok = true;
                    }
                }
            }
            if (c->alive->load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(c->self->thumb_mtx_);
                auto& infl = c->self->in_flight_;
                infl.erase(std::remove_if(infl.begin(), infl.end(), [&](const InFlightKey& k) {
                    return k.path_utf8 == c->path_utf8 && k.tier_px == c->tier_px;
                }), infl.end());
                if (ok) {
                    c->self->pending_uploads_.push_back(PendingThumbUpload{
                        std::move(c->path_utf8), c->tier_px, std::move(frame)});
                }
            }
        };
        (void)scheduler->Submit(job);
    }
}

void ViewerGalleryBridge::EvictOldestThumbIfNeeded(qv::rhi::IRhiDevice* rhi) noexcept {
    while (thumb_cache_.size() >= kMaxThumbCacheEntries) {
        size_t victim = 0;
        for (size_t i = 1; i < thumb_cache_.size(); ++i) {
            if (thumb_cache_[i].last_use_tick < thumb_cache_[victim].last_use_tick) victim = i;
        }
        if (rhi && thumb_cache_[victim].tex != qv::rhi::kInvalidTexture) {
            rhi->ReleaseTexture(thumb_cache_[victim].tex);
        }
        thumb_cache_.erase(thumb_cache_.begin() + static_cast<ptrdiff_t>(victim));
    }
}

bool ViewerGalleryBridge::PumpPendingThumbUploads(qv::rhi::IRhiDevice* rhi,
                                                  ViewerUiBridge& ui_bridge) noexcept {
    if (!rhi) return false;
    std::vector<PendingThumbUpload> batch;
    {
        std::lock_guard<std::mutex> lk(thumb_mtx_);
        const size_t take = std::min<size_t>(pending_uploads_.size(), kMaxUploadsPerFrame);
        for (size_t i = 0; i < take; ++i) {
            batch.push_back(std::move(pending_uploads_[i]));
        }
        pending_uploads_.erase(pending_uploads_.begin(), pending_uploads_.begin() + static_cast<ptrdiff_t>(take));
    }
    if (batch.empty()) return false;

    bool uploaded_any = false;
    for (auto& item : batch) {
        if (!item.frame.IsValid()) continue;
        const auto h = rhi->UploadPixelFrame(item.frame, false);
        if (h == qv::rhi::kInvalidTexture) continue;
        uploaded_any = true;

        // Backfill probed dimensions into GalleryItemView for Detail-mode resolution column.
        for (auto& gv : gallery_items_) {
            if (gv.full_path_utf8 == item.path_utf8 && gv.image_width == 0u) {
                gv.image_width = item.frame.width;
                gv.image_height = item.frame.height;
                break;
            }
        }
        bool replaced = false;
        for (auto& e : thumb_cache_) {
            if (e.path_utf8 == item.path_utf8) {
                if (e.tex != qv::rhi::kInvalidTexture) rhi->ReleaseTexture(e.tex);
                e.tex = h;
                e.tier_px = item.tier_px;
                e.w = item.frame.width;
                e.h = item.frame.height;
                e.last_use_tick = ++thumb_lru_tick_;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            EvictOldestThumbIfNeeded(rhi);
            thumb_cache_.push_back(ThumbCacheEntry{
                std::move(item.path_utf8), item.tier_px, h,
                item.frame.width, item.frame.height, ++thumb_lru_tick_});
        }
    }
    (void)ui_bridge;
    return uploaded_any;
}

void ViewerGalleryBridge::UploadHistogramTexture(qv::rhi::IRhiDevice* rhi, bool is_dark) noexcept {
    if (!rhi) return;
    if (hist_gpu_tex_ != qv::rhi::kInvalidTexture) {
        rhi->ReleaseTexture(hist_gpu_tex_);
        hist_gpu_tex_ = qv::rhi::kInvalidTexture;
    }
    info_data_.hist_tex = qv::rhi::kInvalidTexture;
    if (!info_data_.has_histogram) return;

    constexpr uint32_t kHistW = 256u;
    constexpr uint32_t kHistH = 64u;
    std::vector<uint8_t> rgba;
    qv::ui::BuildRgbHistogramRgba8(info_data_.hist_r, info_data_.hist_g, info_data_.hist_b,
                                   info_data_.hist_map_range, is_dark, kHistW, kHistH, rgba);
    qv::core::PixelFrame pf{};
    pf.width = kHistW;
    pf.height = kHistH;
    pf.format = qv::core::PixelFormat::RGBA8;
    pf.color.is_premultiplied = false;
    pf.planes[0].ptr = rgba.data();
    pf.planes[0].width = kHistW;
    pf.planes[0].height = kHistH;
    pf.planes[0].stride = kHistW * 4u;
    hist_gpu_tex_ = rhi->UploadPixelFrame(pf, false);
    info_data_.hist_tex = hist_gpu_tex_;
}

void ViewerUiBridge::WriteTelemetryIfRequested(const qv::rhi::GpuFrameTimings& t) noexcept {
    if (telemetry_out_path_.empty()) return;
    FILE* f = nullptr;
    if (fopen_s(&f, telemetry_out_path_.c_str(), "wb") != 0 || !f) return;
    const auto bstyle = providers_.window ? providers_.window->GetBackdropStyle() : qv::pal::BackdropStyle::Opaque;
    const char* bname = "Opaque";
    if (bstyle == qv::pal::BackdropStyle::Mica) bname = "Mica";
    else if (bstyle == qv::pal::BackdropStyle::MicaAlt) bname = "MicaAlt";
    else if (bstyle == qv::pal::BackdropStyle::Acrylic) bname = "Acrylic";
    std::fprintf(f,
        "{\"valid\":%s,\"adapter\":\"%s\",\"canvas_ms\":%.4f,\"blur_ms\":%.4f,\"ui_ms\":%.4f,"
        "\"blur_reused_snapshot\":%s,\"hud_visible\":%s,\"toolbar_visible\":%s,\"osd_visible\":%s,"
        "\"info_visible\":%s,\"minimap_visible\":%s,\"gallery_visible\":%s,\"backdrop_style\":\"%s\",\"frames\":%u}\n",
        t.valid ? "true" : "false", t.adapter_name,
        static_cast<double>(t.canvas_ms), static_cast<double>(t.blur_ms), static_cast<double>(t.ui_ms),
        t.blur_reused_snapshot ? "true" : "false",
        ui_root_.Hud().IsVisible() ? "true" : "false", ui_root_.Toolbar().IsVisible() ? "true" : "false",
        ui_root_.Osd().IsVisible() ? "true" : "false", ui_root_.Info().IsVisible() ? "true" : "false",
        ui_root_.Minimap().LastVisible() ? "true" : "false", ui_root_.Gallery().IsVisible() ? "true" : "false",
        bname, static_cast<unsigned>(overlay_frame_count_));
    std::fclose(f);
}

} // namespace qv::app
