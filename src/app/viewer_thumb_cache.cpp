#include "viewer_gallery_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include "qv_codecs/color_math.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace qv::app {

bool ProbeGalleryHeaderDimensionsFromSource(qv::core::IByteSource& src, qv::codecs::CodecRegistry& codecs,
                                            std::string_view ext_lower, uint32_t& out_w, uint32_t& out_h,
                                            const bool* cancel_flag) noexcept;
float ComputeThumbnailShannonEntropyBits(const qv::core::PixelFrame& frame) noexcept;

namespace {

inline uint8_t FloatToSrgbU8(float v) noexcept {
    return static_cast<uint8_t>(qv::codecs::LinearToSrgb(v) * 255.0f + 0.5f);
}
inline uint8_t FloatAlphaToU8(float a) noexcept {
    return static_cast<uint8_t>(std::clamp(qv::codecs::SanitizeFiniteFloat(a, 1.0f), 0.0f, 1.0f) * 255.0f + 0.5f);
}
void ReadNonBgra8Pixel(const uint8_t* row, uint32_t x, qv::core::PixelFormat fmt, uint8_t out[4]) noexcept {
    using PF = qv::core::PixelFormat;
    if (fmt == PF::RGBA8) {
        const uint8_t* p = row + static_cast<size_t>(x) * 4u;
        out[0] = p[2]; out[1] = p[1]; out[2] = p[0]; out[3] = p[3];
    } else if (fmt == PF::RGBA16U) {
        uint16_t p[4]{}; std::memcpy(p, row + static_cast<size_t>(x) * 8u, sizeof(p));
        out[0] = static_cast<uint8_t>(p[2] >> 8u); out[1] = static_cast<uint8_t>(p[1] >> 8u);
        out[2] = static_cast<uint8_t>(p[0] >> 8u); out[3] = static_cast<uint8_t>(p[3] >> 8u);
    } else if (fmt == PF::RGBA16F) {
        uint16_t h[4]{}; std::memcpy(h, row + static_cast<size_t>(x) * 8u, sizeof(h));
        out[0] = FloatToSrgbU8(qv::codecs::HalfToFloat(h[2])); out[1] = FloatToSrgbU8(qv::codecs::HalfToFloat(h[1]));
        out[2] = FloatToSrgbU8(qv::codecs::HalfToFloat(h[0])); out[3] = FloatAlphaToU8(qv::codecs::HalfToFloat(h[3]));
    } else {
        float p[4]{}; std::memcpy(p, row + static_cast<size_t>(x) * 16u, sizeof(p));
        out[0] = FloatToSrgbU8(p[2]); out[1] = FloatToSrgbU8(p[1]);
        out[2] = FloatToSrgbU8(p[0]); out[3] = FloatAlphaToU8(p[3]);
    }
}

} // namespace

size_t ViewerGalleryBridge::EstimateDimensionsGpuBytes(uint32_t width, uint32_t height,
                                                       qv::core::PixelFormat fmt) noexcept {
    if (width == 0u || height == 0u) return 0u;
    const uint64_t px = static_cast<uint64_t>(width) * height;
    const uint64_t half_px = ((static_cast<uint64_t>(width) + 1ull) / 2ull) *
                             ((static_cast<uint64_t>(height) + 1ull) / 2ull);
    using PF = qv::core::PixelFormat;
    switch (fmt) {
        case PF::GRAY8:     return static_cast<size_t>(px);
        case PF::NV12:
        case PF::YUV420P8:  return static_cast<size_t>(px + half_px * 2ull);
        case PF::P010:      return static_cast<size_t>(px * 2ull + half_px * 4ull);
        case PF::YUV444P8:  return static_cast<size_t>(px * 3ull);
        case PF::YUV444P10: return static_cast<size_t>(px * 6ull);
        case PF::RGBA16U:
        case PF::RGBA16F:   return static_cast<size_t>(px * 8ull);
        case PF::RGBA32F:   return static_cast<size_t>(px * 16ull);
        default:            return static_cast<size_t>(px * 4ull);
    }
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

    // Safely validate per-format minimum row stride and skip unsupported formats without OOB reads.
    using PF = qv::core::PixelFormat;
    const bool is_bgra = (frame.format == PF::BGRA8 || frame.format == PF::BGRX8);
    uint64_t bpp = 0u;
    if (is_bgra || frame.format == PF::RGBA8) bpp = 4ull;
    else if (frame.format == PF::RGBA16U || frame.format == PF::RGBA16F) bpp = 8ull;
    else if (frame.format == PF::RGBA32F) bpp = 16ull;
    else return;
    if (!frame.planes[0].ptr ||
        static_cast<uint64_t>(frame.planes[0].stride) < static_cast<uint64_t>(frame.width) * bpp) {
        return;
    }

    uint32_t dst_w = max_edge;
    uint32_t dst_h = max_edge;
    if (frame.width >= frame.height) {
        dst_h = std::max<uint32_t>(1u, static_cast<uint32_t>((static_cast<uint64_t>(frame.height) * max_edge) / frame.width));
    } else {
        dst_w = std::max<uint32_t>(1u, static_cast<uint32_t>((static_cast<uint64_t>(frame.width) * max_edge) / frame.height));
    }

    qv::core::PixelFrame dst = qv::core::AllocateBgra8Frame(dst_w, dst_h);
    if (!dst.IsValid()) return;

    if (is_bgra) {
        qv::codecs::simd::ResizeBilinearBgra(
            frame.planes[0].ptr, frame.width, frame.height, frame.planes[0].stride,
            dst.planes[0].ptr, dst_w, dst_h, dst.planes[0].stride);
        dst.format = frame.format;
    } else {
        struct XTap { uint32_t i0, i1, w0, w1; };
        std::vector<XTap> xtaps(dst_w);
        const double sx = static_cast<double>(frame.width) / static_cast<double>(dst_w);
        const double sy = static_cast<double>(frame.height) / static_cast<double>(dst_h);
        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            const double fx = std::clamp((static_cast<double>(dx) + 0.5) * sx - 0.5, 0.0, static_cast<double>(frame.width - 1u));
            const uint32_t i0 = static_cast<uint32_t>(fx), w1 = static_cast<uint32_t>((fx - static_cast<double>(i0)) * 256.0 + 0.5);
            xtaps[dx] = XTap{i0, std::min(i0 + 1u, frame.width - 1u), 256u - w1, w1};
        }
        for (uint32_t dy = 0; dy < dst_h; ++dy) {
            const double fy = std::clamp((static_cast<double>(dy) + 0.5) * sy - 0.5, 0.0, static_cast<double>(frame.height - 1u));
            const uint32_t y0 = static_cast<uint32_t>(fy), y1 = std::min(y0 + 1u, frame.height - 1u);
            const uint32_t wy1 = static_cast<uint32_t>((fy - static_cast<double>(y0)) * 256.0 + 0.5), wy0 = 256u - wy1;
            const uint8_t* r0 = frame.planes[0].ptr + static_cast<size_t>(y0) * frame.planes[0].stride;
            const uint8_t* r1 = frame.planes[0].ptr + static_cast<size_t>(y1) * frame.planes[0].stride;
            uint8_t* out = dst.planes[0].ptr + static_cast<size_t>(dy) * dst.planes[0].stride;
            for (uint32_t dx = 0; dx < dst_w; ++dx) {
                const auto& cx = xtaps[dx];
                uint8_t p00[4], p01[4], p10[4], p11[4];
                ReadNonBgra8Pixel(r0, cx.i0, frame.format, p00); ReadNonBgra8Pixel(r0, cx.i1, frame.format, p01);
                ReadNonBgra8Pixel(r1, cx.i0, frame.format, p10); ReadNonBgra8Pixel(r1, cx.i1, frame.format, p11);
                for (int c = 0; c < 4; ++c) {
                    const uint32_t top = p00[c] * cx.w0 + p01[c] * cx.w1, bot = p10[c] * cx.w0 + p11[c] * cx.w1;
                    out[dx * 4u + static_cast<uint32_t>(c)] = static_cast<uint8_t>((top * wy0 + bot * wy1 + 32768u) >> 16);
                }
            }
        }
        dst.format = PF::BGRA8;
    }
    dst.source_width = orig_w; dst.source_height = orig_h;
    dst.exif_orientation = frame.exif_orientation; dst.is_partial_preview = true;
    dst.color = frame.color;
    if (!is_bgra) {
        dst.color.nominal_bits = 8u; dst.color.is_premultiplied = false;
        if (frame.format == PF::RGBA16F || frame.format == PF::RGBA32F) dst.color.transfer = qv::core::TransferFn::SRGB;
    }
    dst.color.icc_bytes = nullptr; dst.color.icc_size = 0u; dst.color.icc_hash64 = 0u;
    frame = std::move(dst);
}

void ViewerGalleryBridge::RecordFailedThumbLocked(std::string_view path_utf8, uint32_t tier_px) noexcept {
    if (path_utf8.empty()) return;
    for (auto& e : failed_thumbs_) {
        if (e.path_utf8 == path_utf8) {
            if (tier_px == 0u || (e.min_failed_tier_px != 0u && tier_px < e.min_failed_tier_px)) {
                e.min_failed_tier_px = tier_px;
            }
            return;
        }
    }
    if (failed_thumbs_.size() >= kMaxFailedThumbEntries) failed_thumbs_.erase(failed_thumbs_.begin());
    failed_thumbs_.push_back(FailedThumbEntry{std::string(path_utf8), tier_px});
}

void ViewerGalleryBridge::EvictAllThumbnails(qv::rhi::IRhiDevice* rhi) noexcept {
    thumb_epoch_.fetch_add(1u, std::memory_order_acq_rel);
    if (rhi) {
        for (auto& e : thumb_cache_) if (e.tex != qv::rhi::kInvalidTexture) { rhi->ReleaseTexture(e.tex); e.tex = qv::rhi::kInvalidTexture; }
    }
    thumb_cache_.clear();
    thumb_cache_bytes_ = 0u;
    gallery_visible_frame_seq_ = 0u;
    std::lock_guard<std::mutex> lk(thumb_mtx_);
    pending_uploads_.clear();
    failed_thumbs_.clear();
}

qv::ui::GalleryThumbInfo ViewerGalleryBridge::LookupThumb(size_t item_index,
                                                          uint32_t desired_tier_px) noexcept {
    if (!bound_session_ || !bound_session_->navigator_) return {};
    const auto* item = bound_session_->navigator_->ItemAt(item_index);
    if (!item || item->is_cloud_placeholder) return {};

    qv::ui::GalleryThumbInfo best{};
    for (auto& e : thumb_cache_) {
        if (e.path_utf8 == item->full_path_utf8 && e.tex != qv::rhi::kInvalidTexture) {
            e.last_use_tick = ++thumb_lru_tick_; e.last_visible_seq = gallery_visible_frame_seq_;
            best.tex_handle = e.tex; best.tex_w = e.w; best.tex_h = e.h;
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
    if (n == 0u || first_idx >= n) return;
    ++gallery_visible_frame_seq_;
    last_idx = std::min(last_idx, n - 1u);
    if (last_idx < first_idx) last_idx = first_idx;
    const bool allow_prefetch = (last_idx - first_idx + 1u) < kMaxThumbCacheEntries;
    const size_t lo = (allow_prefetch && first_idx > 2u) ? (first_idx - 2u) : first_idx;
    const size_t hi = std::min(n - 1u, allow_prefetch ? (last_idx + 2u) : last_idx);
    std::vector<size_t> order;
    order.reserve(hi - lo + 1u);
    for (size_t i = lo; i <= hi; ++i) order.push_back(i);
    std::sort(order.begin(), order.end(), [first_idx, last_idx, center_idx](size_t a, size_t b) {
        const bool va = (a >= first_idx && a <= last_idx), vb = (b >= first_idx && b <= last_idx);
        if (va != vb) return va;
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
            bool skip = false;
            for (const auto& f : failed_thumbs_) {
                if (f.path_utf8 == item->full_path_utf8 &&
                    (f.min_failed_tier_px == 0u || desired_tier_px >= f.min_failed_tier_px)) {
                    skip = true;
                    break;
                }
            }
            if (skip) continue;
            for (const auto& f : in_flight_) {
                if (f.path_utf8 == item->full_path_utf8 && f.tier_px >= desired_tier_px) {
                    skip = true;
                    break;
                }
            }
            if (skip) continue;
            in_flight_.push_back(InFlightKey{item->full_path_utf8, desired_tier_px});
        }

        struct ThumbJobCtx {
            ViewerGalleryBridge* self; std::shared_ptr<std::atomic<bool>> alive;
            qv::pal::IPlatform* platform; qv::codecs::CodecRegistry* codecs;
            qv::core::IPluginHost* plugin_host; const qv::core::ConfigStore* cfg_store;
            std::string path_utf8; std::string ext_lower; uint32_t tier_px; uint64_t epoch;
            bool in_flight_released = false;
        };
        auto* jctx = new ThumbJobCtx{
            this, alive_, platform, codecs, bound_session_->services_.plugin_host.get(), &bound_session_->services_.config_store,
            item->full_path_utf8, item->ext_lower, desired_tier_px, cur_epoch, false};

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
            uint32_t probed_w = 0u, probed_h = 0u;
            float entropy_bits = 0.0f;
            bool ok = false, record_failure = false;
            const bool cancelled = (cancel_flag && *cancel_flag);
            if (!cancelled && c->alive->load(std::memory_order_acquire) &&
                c->epoch == c->self->thumb_epoch_.load(std::memory_order_acquire) &&
                !c->platform->IsCloudPlaceholder(c->path_utf8)) {
                if (auto src = c->platform->OpenByteSource(c->path_utf8, false)) {
                    (void)ProbeGalleryHeaderDimensionsFromSource(*src, *c->codecs, c->ext_lower, probed_w, probed_h, cancel_flag);
                    qv::codecs::DecodeRequest req{};
                    req.target_max_edge = c->tier_px; req.is_thumbnail = true;
                    req.fast_first_frame_preview = true; req.allow_yuv_output = false; req.cancel_flag = cancel_flag;
                    auto r = ViewerMediaBridge::DecodeWithPalFallback(*c->codecs, *c->platform, *src, c->ext_lower, req, c->plugin_host, c->cfg_store, c->path_utf8);
                    if (r.has_value() && r->IsValid()) {
                        frame = std::move(*r);
                        DownscaleThumbnailFrameIfNeeded(frame, c->tier_px);
                        if (c->self->WantDetailEntropy()) entropy_bits = ComputeThumbnailShannonEntropyBits(frame);
                        ok = true;
                    } else if (!(cancel_flag && *cancel_flag)) record_failure = true;
                } else if (!(cancel_flag && *cancel_flag)) record_failure = true;
            }
            if (c->alive->load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(c->self->thumb_mtx_);
                auto& infl = c->self->in_flight_;
                infl.erase(std::remove_if(infl.begin(), infl.end(), [&](const InFlightKey& k) {
                    return k.path_utf8 == c->path_utf8 && k.tier_px == c->tier_px;
                }), infl.end());
                c->in_flight_released = true;
                const bool same_epoch = (c->epoch == c->self->thumb_epoch_.load(std::memory_order_acquire));
                if (ok && same_epoch && !(cancel_flag && *cancel_flag)) {
                    c->self->pending_uploads_.push_back(PendingThumbUpload{
                        std::move(c->path_utf8), c->tier_px, std::move(frame), probed_w, probed_h, entropy_bits});
                } else if (record_failure && same_epoch && !(cancel_flag && *cancel_flag)) {
                    c->self->RecordFailedThumbLocked(c->path_utf8, 0u);
                }
            }
        };
        (void)scheduler->Submit(job);
    }
}

void ViewerGalleryBridge::EvictOldestThumbIfNeeded(qv::rhi::IRhiDevice* rhi, size_t incoming_bytes) noexcept {
    constexpr size_t kEmergEntries = 1800u, kEmergBytes = 384ull * 1024ull * 1024ull;
    while (!thumb_cache_.empty()) {
        const bool over_count = (thumb_cache_.size() >= kMaxThumbCacheEntries);
        const bool over_bytes = (incoming_bytes > max_thumb_cache_bytes_) || (thumb_cache_bytes_ > max_thumb_cache_bytes_ - incoming_bytes);
        if (!over_count && !over_bytes) break;
        size_t victim = thumb_cache_.size(), any_victim = 0u;
        for (size_t i = 0u; i < thumb_cache_.size(); ++i) {
            if (thumb_cache_[i].last_use_tick < thumb_cache_[any_victim].last_use_tick) any_victim = i;
            if (gallery_visible_frame_seq_ > 0u && thumb_cache_[i].last_visible_seq != gallery_visible_frame_seq_) {
                if (victim == thumb_cache_.size() || thumb_cache_[i].last_use_tick < thumb_cache_[victim].last_use_tick) victim = i;
            }
        }
        if (victim == thumb_cache_.size()) {
            const bool hard_cap = (max_thumb_cache_bytes_ < kMaxThumbCacheBytes) || (thumb_cache_.size() >= kEmergEntries) ||
                                  (incoming_bytes > kEmergBytes) || (thumb_cache_bytes_ > kEmergBytes - incoming_bytes);
            if (!hard_cap && gallery_visible_frame_seq_ > 0u) break;
            victim = any_victim;
        }
        const size_t victim_bytes = thumb_cache_[victim].gpu_bytes;
        if (rhi && thumb_cache_[victim].tex != qv::rhi::kInvalidTexture) rhi->ReleaseTexture(thumb_cache_[victim].tex);
        thumb_cache_bytes_ = (thumb_cache_bytes_ >= victim_bytes) ? (thumb_cache_bytes_ - victim_bytes) : 0u;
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
            if (thumb_cache_[i].tex != qv::rhi::kInvalidTexture) rhi->ReleaseTexture(thumb_cache_[i].tex);
            thumb_cache_bytes_ = (thumb_cache_bytes_ >= old_bytes) ? (thumb_cache_bytes_ - old_bytes) : 0u;
            thumb_cache_.erase(thumb_cache_.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    }

    EvictOldestThumbIfNeeded(rhi, incoming_bytes);
    const auto h = rhi->UploadPixelFrame(frame, false);
    if (h == qv::rhi::kInvalidTexture) return false;

    thumb_cache_.push_back(ThumbCacheEntry{std::move(path_utf8), tier_px, h, frame.width, frame.height,
                                           ++thumb_lru_tick_, gallery_visible_frame_seq_, incoming_bytes});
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
        if (item.probed_w > 0u && item.probed_h > 0u) { item.frame.source_width = item.probed_w; item.frame.source_height = item.probed_h; }
        if (item.entropy_bits > 0.001f) {
            for (auto& gv : gallery_items_) if (gv.full_path_utf8 == item.path_utf8) { gv.entropy_bits = item.entropy_bits; break; }
        }
        if (CacheThumbnailFrame(rhi, item.path_utf8, item.tier_px, item.frame)) {
            uploaded_any = true;
        } else {
            std::lock_guard<std::mutex> lk(thumb_mtx_);
            RecordFailedThumbLocked(item.path_utf8, item.tier_px);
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
                qv::ui::GetString(ui_bridge_->ActiveLanguage(), qv::ui::StringId::OSD_GpuUploadFailed),
                qv::pal::SteadyClockMs(), 2500u, -1.0f, true);
        }
        RenderCanvasGpu(false);
        return false;
    }

    if (ui_bridge_) {
        ui_bridge_->ShowTransientOsd(
            qv::ui::GetString(ui_bridge_->ActiveLanguage(), qv::ui::StringId::OSD_GpuMemoryLimitReached),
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
