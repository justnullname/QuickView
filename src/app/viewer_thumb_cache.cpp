#include "viewer_gallery_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <algorithm>
#include <cstdio>

namespace qv::app {

size_t ViewerGalleryBridge::EstimateDimensionsGpuBytes(uint32_t width, uint32_t height,
                                                       qv::core::PixelFormat fmt) noexcept {
    if (width == 0u || height == 0u) return 0u;
    const uint64_t w = width;
    const uint64_t h = height;
    const uint64_t px = w * h;
    const uint64_t half_w = (w + 1ull) / 2ull;
    const uint64_t half_h = (h + 1ull) / 2ull;
    uint64_t bytes = 0u;
    switch (fmt) {
        case qv::core::PixelFormat::GRAY8:
            bytes = px;
            break;
        case qv::core::PixelFormat::NV12:
        case qv::core::PixelFormat::YUV420P8:
            bytes = px + (half_w * half_h * 2ull);
            break;
        case qv::core::PixelFormat::P010:
            bytes = (px * 2ull) + (half_w * half_h * 4ull);
            break;
        case qv::core::PixelFormat::YUV444P8:
            bytes = px * 3ull;
            break;
        case qv::core::PixelFormat::YUV444P10:
            bytes = px * 6ull;
            break;
        case qv::core::PixelFormat::RGBA16U:
        case qv::core::PixelFormat::RGBA16F:
            bytes = px * 8ull;
            break;
        case qv::core::PixelFormat::RGBA32F:
            bytes = px * 16ull;
            break;
        case qv::core::PixelFormat::BGRA8:
        case qv::core::PixelFormat::BGRX8:
        case qv::core::PixelFormat::RGBA8:
        case qv::core::PixelFormat::Unknown:
        default:
            bytes = px * 4ull;
            break;
    }
    return static_cast<size_t>(bytes);
}

size_t ViewerGalleryBridge::EstimatePixelFrameGpuBytes(const qv::core::PixelFrame& frame) noexcept {
    if (!frame.IsValid()) return 0u;
    if (frame.format == qv::core::PixelFormat::NV12 || frame.format == qv::core::PixelFormat::P010) {
        const auto& py = frame.planes[0];
        const auto& puv = frame.planes[1];
        if (py.width > 0u && py.height > 0u && puv.width > 0u && puv.height > 0u) {
            const uint64_t y_bpc = (frame.format == qv::core::PixelFormat::P010) ? 2ull : 1ull;
            const uint64_t uv_bpp = (frame.format == qv::core::PixelFormat::P010) ? 4ull : 2ull;
            return static_cast<size_t>(
                static_cast<uint64_t>(py.width) * py.height * y_bpc +
                static_cast<uint64_t>(puv.width) * puv.height * uv_bpp);
        }
    } else if (frame.format == qv::core::PixelFormat::YUV420P8 ||
               frame.format == qv::core::PixelFormat::YUV444P8 ||
               frame.format == qv::core::PixelFormat::YUV444P10) {
        if (frame.planes[0].width > 0u && frame.planes[0].height > 0u &&
            frame.planes[1].width > 0u && frame.planes[1].height > 0u &&
            frame.planes[2].width > 0u && frame.planes[2].height > 0u) {
            const uint64_t bpc = (frame.format == qv::core::PixelFormat::YUV444P10) ? 2ull : 1ull;
            uint64_t total = 0u;
            for (int p = 0; p < 3; ++p) {
                total += static_cast<uint64_t>(frame.planes[p].width) * frame.planes[p].height * bpc;
            }
            return static_cast<size_t>(total);
        }
    }
    const uint32_t w = frame.planes[0].width ? frame.planes[0].width : frame.width;
    const uint32_t h = frame.planes[0].height ? frame.planes[0].height : frame.height;
    return EstimateDimensionsGpuBytes(w, h, frame.format);
}

void ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(qv::core::PixelFrame& frame,
                                                          uint32_t max_edge) noexcept {
    if (!frame.IsValid() || max_edge == 0u) return;
    const uint32_t orig_w = frame.source_width ? frame.source_width : frame.width;
    const uint32_t orig_h = frame.source_height ? frame.source_height : frame.height;
    frame.source_width = orig_w;
    frame.source_height = orig_h;

    if (frame.width <= max_edge && frame.height <= max_edge) return;

    // Safely skip non-BGRA8/BGRX8 or invalid-stride frames without OOB reads.
    if (frame.format != qv::core::PixelFormat::BGRA8 &&
        frame.format != qv::core::PixelFormat::BGRX8) {
        return;
    }
    const uint64_t min_stride = static_cast<uint64_t>(frame.width) * 4ull;
    if (!frame.planes[0].ptr || static_cast<uint64_t>(frame.planes[0].stride) < min_stride) {
        return;
    }

    uint32_t dst_w = frame.width;
    uint32_t dst_h = frame.height;
    if (frame.width >= frame.height) {
        dst_w = max_edge;
        dst_h = std::max<uint32_t>(
            1u, static_cast<uint32_t>((static_cast<uint64_t>(frame.height) * max_edge) / frame.width));
    } else {
        dst_h = max_edge;
        dst_w = std::max<uint32_t>(
            1u, static_cast<uint32_t>((static_cast<uint64_t>(frame.width) * max_edge) / frame.height));
    }

    qv::core::PixelFrame dst = qv::core::AllocateBgra8Frame(dst_w, dst_h);
    if (!dst.IsValid()) return;

    qv::codecs::simd::ResizeBilinearBgra(
        frame.planes[0].ptr, frame.width, frame.height, frame.planes[0].stride,
        dst.planes[0].ptr, dst_w, dst_h, dst.planes[0].stride);
    dst.format = frame.format;
    dst.source_width = orig_w;
    dst.source_height = orig_h;
    dst.exif_orientation = frame.exif_orientation;
    dst.is_partial_preview = true;
    dst.color = frame.color;
    dst.color.icc_bytes = nullptr;
    dst.color.icc_size = 0u;
    dst.color.icc_hash64 = 0u;
    frame = std::move(dst);
}

void ViewerGalleryBridge::EvictAllThumbnails(qv::rhi::IRhiDevice* rhi) noexcept {
    thumb_epoch_.fetch_add(1u, std::memory_order_acq_rel);
    if (rhi) {
        for (auto& e : thumb_cache_) {
            if (e.tex != qv::rhi::kInvalidTexture) {
                rhi->ReleaseTexture(e.tex);
                e.tex = qv::rhi::kInvalidTexture;
            }
        }
    }
    thumb_cache_.clear();
    thumb_cache_bytes_ = 0u;
    std::lock_guard<std::mutex> lk(thumb_mtx_);
    pending_uploads_.clear();
}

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
    const uint64_t cur_epoch = thumb_epoch_.load(std::memory_order_acquire);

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
            uint64_t                           epoch;
            bool                               in_flight_released = false;
        };
        auto* jctx = new ThumbJobCtx{
            this, alive_, platform, codecs, item->full_path_utf8, item->ext_lower, desired_tier_px, cur_epoch, false};

        qv::core::JobDesc job{};
        job.lane = qv::core::JobLane::ThumbnailAndIo;
        job.priority = 0;
        job.requires_disk_io = true;
        job.ctx = jctx;
        job.cleanup_fn = [](void* raw) {
            auto* c = static_cast<ThumbJobCtx*>(raw);
            if (!c->in_flight_released && c->alive && c->alive->load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(c->self->thumb_mtx_);
                auto& infl = c->self->in_flight_;
                infl.erase(std::remove_if(infl.begin(), infl.end(), [&](const InFlightKey& k) {
                    return k.path_utf8 == c->path_utf8 && k.tier_px == c->tier_px;
                }), infl.end());
            }
            delete c;
        };
        job.run_fn = [](void* raw, const bool* cancel_flag) {
            auto* c = static_cast<ThumbJobCtx*>(raw);
            qv::core::PixelFrame frame;
            bool ok = false;
            const bool cancelled = (cancel_flag && *cancel_flag);
            if (!cancelled && c->alive->load(std::memory_order_acquire) &&
                c->epoch == c->self->thumb_epoch_.load(std::memory_order_acquire) &&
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
                        DownscaleThumbnailFrameIfNeeded(frame, c->tier_px);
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
                c->in_flight_released = true;
                if (ok && c->epoch == c->self->thumb_epoch_.load(std::memory_order_acquire)) {
                    c->self->pending_uploads_.push_back(PendingThumbUpload{
                        std::move(c->path_utf8), c->tier_px, std::move(frame)});
                }
            }
        };
        (void)scheduler->Submit(job);
    }
}

void ViewerGalleryBridge::EvictOldestThumbIfNeeded(qv::rhi::IRhiDevice* rhi,
                                                   size_t incoming_bytes) noexcept {
    while (!thumb_cache_.empty()) {
        const bool over_count = (thumb_cache_.size() >= kMaxThumbCacheEntries);
        const bool over_bytes = (incoming_bytes > max_thumb_cache_bytes_) ||
                                (thumb_cache_bytes_ > max_thumb_cache_bytes_ - incoming_bytes);
        if (!over_count && !over_bytes) break;

        size_t victim = 0;
        for (size_t i = 1; i < thumb_cache_.size(); ++i) {
            if (thumb_cache_[i].last_use_tick < thumb_cache_[victim].last_use_tick) victim = i;
        }
        const size_t victim_bytes = thumb_cache_[victim].gpu_bytes;
        if (rhi && thumb_cache_[victim].tex != qv::rhi::kInvalidTexture) {
            rhi->ReleaseTexture(thumb_cache_[victim].tex);
        }
        thumb_cache_bytes_ = (thumb_cache_bytes_ >= victim_bytes)
                                 ? (thumb_cache_bytes_ - victim_bytes)
                                 : 0u;
        thumb_cache_.erase(thumb_cache_.begin() + static_cast<ptrdiff_t>(victim));
    }
}

bool ViewerGalleryBridge::CacheThumbnailFrame(qv::rhi::IRhiDevice* rhi, std::string path_utf8,
                                              uint32_t tier_px,
                                              const qv::core::PixelFrame& frame) noexcept {
    if (!rhi || !frame.IsValid()) return false;

    // Backfill original probed dimensions into GalleryItemView for Detail-mode resolution column.
    const uint32_t src_w = frame.source_width ? frame.source_width : frame.width;
    const uint32_t src_h = frame.source_height ? frame.source_height : frame.height;
    for (auto& gv : gallery_items_) {
        if (gv.full_path_utf8 == path_utf8 && gv.image_width == 0u) {
            gv.image_width = src_w;
            gv.image_height = src_h;
            break;
        }
    }

    const size_t incoming_bytes = EstimatePixelFrameGpuBytes(frame);
    if (incoming_bytes == 0u || incoming_bytes > max_thumb_cache_bytes_) {
        return false;
    }

    // Release any existing cached tier for the same path before checking LRU capacity.
    for (size_t i = 0; i < thumb_cache_.size(); ++i) {
        if (thumb_cache_[i].path_utf8 == path_utf8) {
            const size_t old_bytes = thumb_cache_[i].gpu_bytes;
            if (thumb_cache_[i].tex != qv::rhi::kInvalidTexture) {
                rhi->ReleaseTexture(thumb_cache_[i].tex);
            }
            thumb_cache_bytes_ = (thumb_cache_bytes_ >= old_bytes)
                                     ? (thumb_cache_bytes_ - old_bytes)
                                     : 0u;
            thumb_cache_.erase(thumb_cache_.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    }

    EvictOldestThumbIfNeeded(rhi, incoming_bytes);
    const auto h = rhi->UploadPixelFrame(frame, false);
    if (h == qv::rhi::kInvalidTexture) return false;

    thumb_cache_.push_back(ThumbCacheEntry{
        std::move(path_utf8), tier_px, h,
        frame.width, frame.height, ++thumb_lru_tick_, incoming_bytes});
    thumb_cache_bytes_ += incoming_bytes;
    return true;
}

bool ViewerGalleryBridge::PumpPendingThumbUploads(qv::rhi::IRhiDevice* rhi,
                                                  ViewerUiBridge& ui_bridge) noexcept {
    if (!rhi) return false;
    if (!ui_bridge.Root().Gallery().IsVisible()) {
        if (!thumb_cache_.empty() || HasPendingUploads()) {
            EvictAllThumbnails(rhi);
        }
        return false;
    }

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
        if (CacheThumbnailFrame(rhi, std::move(item.path_utf8), item.tier_px, item.frame)) {
            uploaded_any = true;
        }
    }
    return uploaded_any;
}

bool ViewerSession::TrySwapPrimaryTexture(const qv::core::PixelFrame& frame) noexcept {
    if (!services_.rhi || !frame.IsValid()) return false;

    const size_t need = ViewerGalleryBridge::EstimatePixelFrameGpuBytes(frame);
    qv::rhi::RhiTextureHandle next_tex = services_.rhi->UploadPixelFrame(frame, false);
    if (next_tex == qv::rhi::kInvalidTexture) {
        if (ui_bridge_ && ui_bridge_->GalleryBridge()) {
            ui_bridge_->GalleryBridge()->EvictAllThumbnails(services_.rhi.get());
        }
        next_tex = services_.rhi->UploadPixelFrame(frame, false);
    }

    bool released_primary = false;
    if (next_tex == qv::rhi::kInvalidTexture &&
        primary_tex_ != qv::rhi::kInvalidTexture &&
        services_.governor) {
        const auto stats = services_.governor->GetStats(qv::core::BudgetDomain::GpuVramPool);
        const size_t old_bytes = (primary_tex_vram_bytes_ > 0u)
                                     ? primary_tex_vram_bytes_
                                     : ViewerGalleryBridge::EstimateDimensionsGpuBytes(
                                           img_raw_w_, img_raw_h_, img_pix_fmt_);
        const bool exceeds_cap = (need > stats.hard_cap_bytes) ||
                                 (stats.current_bytes > stats.hard_cap_bytes - need);
        const size_t remaining_after_release = (stats.current_bytes >= old_bytes)
                                                   ? (stats.current_bytes - old_bytes)
                                                   : 0u;
        const bool release_guarantees_headroom = (need <= stats.hard_cap_bytes) &&
                                                 (remaining_after_release <= stats.hard_cap_bytes - need);
        if (exceeds_cap && release_guarantees_headroom) {
            services_.rhi->ReleaseTexture(primary_tex_);
            primary_tex_ = qv::rhi::kInvalidTexture;
            primary_tex_vram_bytes_ = 0u;
            released_primary = true;
            next_tex = services_.rhi->UploadPixelFrame(frame, false);
        }
    }

    if (next_tex != qv::rhi::kInvalidTexture) {
        if (primary_tex_ != qv::rhi::kInvalidTexture) {
            services_.rhi->ReleaseTexture(primary_tex_);
        }
        primary_tex_ = next_tex;
        primary_tex_vram_bytes_ = need;
        return true;
    }

    if (released_primary) {
        img_logical_w_ = 0u;
        img_logical_h_ = 0u;
        img_raw_w_ = 0u;
        img_raw_h_ = 0u;
        if (ui_bridge_) {
            ui_bridge_->ShowTransientOsd(
                "GPU texture upload failed",
                qv::pal::SteadyClockMs(), 2500u, -1.0f, true);
        }
        RenderCanvasGpu(false);
        return false;
    }

    if (ui_bridge_) {
        ui_bridge_->ShowTransientOsd(
            "GPU memory limit reached — keeping previous image",
            qv::pal::SteadyClockMs(), 2500u, -1.0f, true);
    }
    if (primary_tex_ != qv::rhi::kInvalidTexture) {
        RenderCanvasGpu(false);
    }
    return false;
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
