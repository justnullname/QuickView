#include "viewer_titan_bridge.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::app {

namespace {

constexpr uint64_t kMiB = 1024ull * 1024ull;

uint8_t ComputeBaseMinLod(uint32_t logical_w, uint32_t base_w) noexcept {
    if (base_w == 0 || logical_w <= base_w) return 0u;
    const float ratio = static_cast<float>(logical_w) / static_cast<float>(base_w);
    uint8_t lod = 0u;
    float p = 1.0f;
    while (lod < qv::core::kMaxLodLevel && p * 1.5f < ratio) {
        p *= 2.0f;
        ++lod;
    }
    return lod;
}

qv::core::ViewportRectNorm ComputeNormalizedViewport(
    const qv::core::ViewState& view,
    uint32_t logical_w, uint32_t logical_h,
    uint32_t client_w, uint32_t client_h) noexcept {
    qv::core::ViewportRectNorm vp{};
    if (logical_w == 0 || logical_h == 0 || client_w == 0 || client_h == 0) return vp;

    const float s = std::max(0.0001f, view.scale);
    const float scaled_w = static_cast<float>(logical_w) * s;
    const float scaled_h = static_cast<float>(logical_h) * s;
    const float img_left = (static_cast<float>(client_w) - scaled_w) * 0.5f + view.pan_x;
    const float img_top = (static_cast<float>(client_h) - scaled_h) * 0.5f + view.pan_y;

    vp.left = std::clamp((0.0f - img_left) / scaled_w, 0.0f, 1.0f);
    vp.top = std::clamp((0.0f - img_top) / scaled_h, 0.0f, 1.0f);
    vp.right = std::clamp((static_cast<float>(client_w) - img_left) / scaled_w, 0.0f, 1.0f);
    vp.bottom = std::clamp((static_cast<float>(client_h) - img_top) / scaled_h, 0.0f, 1.0f);
    vp.scale_x = s;
    vp.scale_y = s;
    return vp;
}

qv::core::PixelFrame SliceSubTile(const qv::core::PixelFrame& src,
                                  uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto tile = qv::core::AllocateBgra8Frame(qv::core::kTileSizePx, qv::core::kTileSizePx);
    if (!tile.IsValid()) return {};
    std::memset(tile.planes[0].ptr, 0, static_cast<size_t>(tile.planes[0].stride) * qv::core::kTileSizePx);

    const uint32_t copy_w = std::min({sw, qv::core::kTileSizePx, (sx < src.width) ? (src.width - sx) : 0u});
    const uint32_t copy_h = std::min({sh, qv::core::kTileSizePx, (sy < src.height) ? (src.height - sy) : 0u});
    for (uint32_t y = 0; y < copy_h; ++y) {
        const uint8_t* sp = src.planes[0].ptr + static_cast<size_t>(sy + y) * src.planes[0].stride +
                            static_cast<size_t>(sx) * 4u;
        uint8_t* dp = tile.planes[0].ptr + static_cast<size_t>(y) * tile.planes[0].stride;
        std::memcpy(dp, sp, static_cast<size_t>(copy_w) * 4u);
    }
    tile.color = src.color;
    return tile;
}

std::string_view ExtOf(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    return p.substr(dot);
}

qv::codecs::FormatKind InferFormatFromExt(std::string_view ext) noexcept {
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".jpg") || qv::core::EqualsIgnoreCaseAscii(ext, ".jpeg") ||
        qv::core::EqualsIgnoreCaseAscii(ext, ".jpe") || qv::core::EqualsIgnoreCaseAscii(ext, ".jfif")) {
        return qv::codecs::FormatKind::Jpeg;
    }
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".tif") || qv::core::EqualsIgnoreCaseAscii(ext, ".tiff")) {
        return qv::codecs::FormatKind::Tiff;
    }
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".webp")) return qv::codecs::FormatKind::WebP;
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".svg") || qv::core::EqualsIgnoreCaseAscii(ext, ".svgz")) {
        return qv::codecs::FormatKind::Svg;
    }
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".jxl")) return qv::codecs::FormatKind::Jxl;
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".png") || qv::core::EqualsIgnoreCaseAscii(ext, ".apng")) {
        return qv::codecs::FormatKind::Png;
    }
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".avif") || qv::core::EqualsIgnoreCaseAscii(ext, ".avifs")) {
        return qv::codecs::FormatKind::Avif;
    }
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".psd") || qv::core::EqualsIgnoreCaseAscii(ext, ".psb")) {
        return qv::codecs::FormatKind::Psd;
    }
    return qv::codecs::FormatKind::Unknown;
}

} // namespace

ViewerTitanBridge::ViewerTitanBridge(qv::core::MemoryBudgetGovernor* governor)
    : tile_scheduler_(qv::core::CreateTileScheduler(qv::core::CreateMipPyramid(governor, 256u))) {}

ViewerTitanBridge::~ViewerTitanBridge() {
    Clear(nullptr);
}

TitanTier ViewerTitanBridge::ClassifyTier(qv::codecs::FormatKind fmt) noexcept {
    switch (fmt) {
        case qv::codecs::FormatKind::Tiff:
        case qv::codecs::FormatKind::WebP:
        case qv::codecs::FormatKind::Svg:
            return TitanTier::Tier1_Random;
        case qv::codecs::FormatKind::Jpeg:
            return TitanTier::Tier2_FreqCrop;
        case qv::codecs::FormatKind::Png:
        case qv::codecs::FormatKind::Jxl:
        case qv::codecs::FormatKind::Avif:
        case qv::codecs::FormatKind::Psd:
            return TitanTier::Tier3_FullStream;
        default:
            return TitanTier::None;
    }
}

bool ViewerTitanBridge::IsRandomRegionFormat(qv::codecs::FormatKind fmt) noexcept {
    return ClassifyTier(fmt) == TitanTier::Tier1_Random;
}

void ViewerTitanBridge::Clear(qv::rhi::IRhiDevice* rhi) noexcept {
    if (in_flight_cancel_) {
        in_flight_cancel_->store(true, std::memory_order_release);
        in_flight_cancel_.reset();
    }
    ReleaseMasterBuffer();
    {
        std::lock_guard<std::mutex> lk(pending_mtx_);
        pending_tiles_.clear();
        cancelled_keys_.clear();
    }
    if (rhi && tile_scheduler_) {
        EvictRetiredGpuTiles(*rhi);
    }
    active_ = false;
    has_resident_tiles_ = false;
    tier_ = TitanTier::None;
    logical_w_ = 0;
    logical_h_ = 0;
    base_w_ = 0;
    base_h_ = 0;
    tile_view_ = {};
    active_lod_.store(0u, std::memory_order_relaxed);
    decoding_count_.store(0u, std::memory_order_relaxed);
    resident_count_.store(0u, std::memory_order_relaxed);
}

void ViewerTitanBridge::BindImage(std::string_view path_utf8,
                                  qv::codecs::FormatKind format,
                                  uint32_t logical_w,
                                  uint32_t logical_h,
                                  uint32_t base_tex_w,
                                  uint32_t base_tex_h,
                                  qv::rhi::IRhiDevice* rhi) {
    Clear(rhi);
    path_utf8_.assign(path_utf8);
    format_ = (format != qv::codecs::FormatKind::Unknown) ? format : InferFormatFromExt(ExtOf(path_utf8));
    logical_w_ = logical_w;
    logical_h_ = logical_h;
    base_w_ = base_tex_w ? base_tex_w : logical_w;
    base_h_ = base_tex_h ? base_tex_h : logical_h;

    const uint64_t logical_px = static_cast<uint64_t>(logical_w_) * logical_h_;
    const bool downsampled_giant =
        (logical_w_ > base_w_ || logical_h_ > base_h_) && logical_px > 16'000'000ull;
    tier_ = ClassifyTier(format_);
    if (!downsampled_giant || tier_ == TitanTier::None || !tile_scheduler_) {
        return;
    }

    ++generation_;
    base_min_lod_ = ComputeBaseMinLod(logical_w_, base_w_);
    const float base_ratio = static_cast<float>(base_w_) / static_cast<float>(std::max(1u, logical_w_));
    tile_scheduler_->Reset(logical_w_, logical_h_, generation_, base_ratio);
    active_ = true;
}

void ViewerTitanBridge::OnViewportSettled(const qv::core::ViewState& view,
                                          uint32_t client_w, uint32_t client_h,
                                          qv::pal::IPlatform& platform,
                                          qv::codecs::CodecRegistry& codecs,
                                          qv::core::JobScheduler& scheduler,
                                          qv::pal::IWindow* notify_window,
                                          uint32_t notify_msg_offset) {
    if (!active_ || !tile_scheduler_ || path_utf8_.empty()) return;
    DrainCancelledKeys();

    const auto vp = ComputeNormalizedViewport(view, logical_w_, logical_h_, client_w, client_h);
    if (vp.right <= vp.left || vp.bottom <= vp.top) return;

    const float base_ratio = static_cast<float>(base_w_) / static_cast<float>(std::max(1u, logical_w_));
    if (view.scale <= base_ratio * 1.05f) return;

    qv::core::TileRequest reqs[32]{};
    const auto step = tile_scheduler_->UpdateViewport(vp, reqs);
    active_lod_.store(step.active_lod, std::memory_order_relaxed);
    if (step.planned_count == 0) return;

    const uint8_t lod = step.active_lod;
    const uint32_t lod_div = 1u << lod;
    const uint32_t lod_w = std::max(1u, (logical_w_ + lod_div - 1u) / lod_div);
    const uint32_t lod_h = std::max(1u, (logical_h_ + lod_div - 1u) / lod_div);

    uint32_t min_tx = 0xFFFFFFFFu, min_ty = 0xFFFFFFFFu, max_tx = 0u, max_ty = 0u;
    std::vector<qv::core::TileKey> batch_keys;
    const uint32_t cap_count = std::min<uint32_t>(step.planned_count, 16u);
    batch_keys.reserve(cap_count);

    // Fix Leak A: every planned key NOT admitted to batch_keys is immediately returned to Empty!
    for (uint32_t i = 0; i < step.planned_count; ++i) {
        const auto k = reqs[i].key;
        if (i >= cap_count || k.level != lod) {
            tile_scheduler_->Pyramid().MarkTileCancelSafe(k, generation_);
            continue;
        }
        const uint32_t n_min_tx = std::min<uint32_t>(min_tx, k.x);
        const uint32_t n_min_ty = std::min<uint32_t>(min_ty, k.y);
        const uint32_t n_max_tx = std::max<uint32_t>(max_tx, k.x);
        const uint32_t n_max_ty = std::max<uint32_t>(max_ty, k.y);
        const uint64_t bw = static_cast<uint64_t>(n_max_tx - n_min_tx + 1u) * qv::core::kTileSizePx;
        const uint64_t bh = static_cast<uint64_t>(n_max_ty - n_min_ty + 1u) * qv::core::kTileSizePx;
        if (!batch_keys.empty() && bw * bh * 4ull > 64ull * kMiB) {
            tile_scheduler_->Pyramid().MarkTileCancelSafe(k, generation_);
            continue;
        }
        batch_keys.push_back(k);
        min_tx = n_min_tx; min_ty = n_min_ty; max_tx = n_max_tx; max_ty = n_max_ty;
    }
    if (batch_keys.empty()) return;

    // Tier 3 fast path: if Master cache is already resident, slice O(1) in <1ms without re-decoding!
    if (master_ready_.load(std::memory_order_acquire)) {
        for (const auto& k : batch_keys) tile_scheduler_->Pyramid().MarkTileDecoding(k, generation_);
        if (SliceBatchFromMaster(batch_keys, lod)) {
            if (notify_window) notify_window->PostWindowAppMsg(notify_msg_offset, 0, 0);
            return;
        }
        for (const auto& k : batch_keys) tile_scheduler_->Pyramid().MarkTileCancelSafe(k, generation_);
        return;
    }

    // Tier 3 Master build: decoupled from zoom/pan cancellation; kick off once on first zoom-in.
    if (tier_ == TitanTier::Tier3_FullStream && !master_failed_.load(std::memory_order_acquire)) {
        for (const auto& k : batch_keys) tile_scheduler_->Pyramid().MarkTileCancelSafe(k, generation_);
        StartMasterBuildAsync(platform, codecs, notify_window, notify_msg_offset);
        if (master_building_.load(std::memory_order_acquire)) {
            return;
        }
        // If budget check declined Master (master_failed_ == true), fall through to cancellable streaming ROI below.
        for (const auto& k : batch_keys) tile_scheduler_->Pyramid().MarkTileDecoding(k, generation_);
    } else {
        for (const auto& k : batch_keys) tile_scheduler_->Pyramid().MarkTileDecoding(k, generation_);
    }

    if (in_flight_cancel_) in_flight_cancel_->store(true, std::memory_order_release);
    auto cancel_tok = std::make_shared<std::atomic<bool>>(false);
    in_flight_cancel_ = cancel_tok;

    const uint32_t crop_x = min_tx * qv::core::kTileSizePx;
    const uint32_t crop_y = min_ty * qv::core::kTileSizePx;
    const uint32_t crop_r = std::min(lod_w, (max_tx + 1u) * qv::core::kTileSizePx);
    const uint32_t crop_b = std::min(lod_h, (max_ty + 1u) * qv::core::kTileSizePx);

    struct TitanJobCtx {
        ViewerTitanBridge*                 self = nullptr;
        qv::pal::IPlatform*                platform = nullptr;
        qv::codecs::CodecRegistry*         codecs = nullptr;
        qv::pal::IWindow*                  notify_win = nullptr;
        uint32_t                           notify_msg = 0;
        std::string                        path;
        uint64_t                           gen = 0;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::vector<qv::core::TileKey>     keys;
        float                              norm_rect[4] = {};
        uint32_t                           min_tx = 0, min_ty = 0;
        uint32_t                           dst_w = 0, dst_h = 0;
        bool                               finalized = false;
    };

    auto* ctx = new TitanJobCtx{};
    ctx->self = this;
    ctx->platform = &platform;
    ctx->codecs = &codecs;
    ctx->notify_win = notify_window;
    ctx->notify_msg = notify_msg_offset;
    ctx->path = path_utf8_;
    ctx->gen = generation_;
    ctx->cancel = cancel_tok;
    ctx->keys = std::move(batch_keys);
    ctx->norm_rect[0] = static_cast<float>(crop_x) / static_cast<float>(lod_w);
    ctx->norm_rect[1] = static_cast<float>(crop_y) / static_cast<float>(lod_h);
    ctx->norm_rect[2] = static_cast<float>(crop_r) / static_cast<float>(lod_w);
    ctx->norm_rect[3] = static_cast<float>(crop_b) / static_cast<float>(lod_h);
    ctx->min_tx = min_tx;
    ctx->min_ty = min_ty;
    ctx->dst_w = std::max(1u, crop_r - crop_x);
    ctx->dst_h = std::max(1u, crop_b - crop_y);

    decoding_count_.store(static_cast<uint32_t>(ctx->keys.size()), std::memory_order_relaxed);
    const uint64_t job_gen = scheduler.BumpGeneration(qv::core::JobLane::PrefetchAndMip);
    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::PrefetchAndMip;
    job.generation_id = job_gen;
    job.priority = 200;
    job.requires_disk_io = true;
    job.ctx = ctx;
    // Fix Leak B: if BumpGeneration drops this queued job before run_fn executes, still release Decoding keys!
    job.cleanup_fn = [](void* p) {
        auto* c = static_cast<TitanJobCtx*>(p);
        if (!c->finalized) {
            std::lock_guard<std::mutex> lk(c->self->pending_mtx_);
            for (const auto& k : c->keys) c->self->cancelled_keys_.push_back(CancelledKeyRec{k, c->gen});
        }
        delete c;
    };
    job.run_fn = [](void* p, const bool* lane_cancel) {
        auto* c = static_cast<TitanJobCtx*>(p);
        auto is_cancelled = [&]() noexcept {
            return (lane_cancel && *lane_cancel) || c->cancel->load(std::memory_order_acquire);
        };
        auto release_on_abort = [&]() {
            c->finalized = true;
            c->self->decoding_count_.store(0u, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lk(c->self->pending_mtx_);
            for (const auto& k : c->keys) c->self->cancelled_keys_.push_back(CancelledKeyRec{k, c->gen});
        };
        if (is_cancelled()) { release_on_abort(); return; }

        auto src = c->platform->OpenByteSource(c->path, true);
        if (!src || is_cancelled()) { release_on_abort(); return; }

        qv::codecs::RegionRequest rreq{};
        std::memcpy(rreq.norm_rect, c->norm_rect, sizeof(rreq.norm_rect));
        rreq.dst_width = c->dst_w;
        rreq.dst_height = c->dst_h;
        rreq.cancel_flag = lane_cancel;

        const auto kind = qv::codecs::DetectFormat(*src, ExtOf(c->path));
        std::unique_ptr<qv::codecs::IDecoder> dec;
        if (kind == qv::codecs::FormatKind::Tiff) dec = qv::codecs::CreateTiffDecoder();
        else if (kind == qv::codecs::FormatKind::WebP) dec = qv::codecs::CreateWebPDecoder();
        else if (kind == qv::codecs::FormatKind::Svg) dec = qv::codecs::CreateSvgDecoder();
        else if (kind == qv::codecs::FormatKind::Jpeg) dec = qv::codecs::CreateJpegDecoder();
        else if (kind == qv::codecs::FormatKind::Jxl) dec = qv::codecs::CreateJxlDecoder();
        if (!dec) { release_on_abort(); return; }

        auto region = dec->DecodeRegion(*src, rreq);
        if (!region.has_value()) {
            // Progressive JPEG declines Tier-2 crop -> promote to Tier-3 Master and notify UI to re-trigger!
            if (region.error() == qv::codecs::DecodeError::Declined && kind == qv::codecs::FormatKind::Jpeg) {
                c->self->tier_ = TitanTier::Tier3_FullStream;
                release_on_abort();
                if (c->notify_win) c->notify_win->PostWindowAppMsg(c->notify_msg, 1u, 0);
                return;
            }
            release_on_abort();
            return;
        }
        if (!region->IsValid() || is_cancelled()) { release_on_abort(); return; }

        std::vector<PendingSlicedTile> sliced;
        sliced.reserve(c->keys.size());
        for (const auto& k : c->keys) {
            if (is_cancelled()) { release_on_abort(); return; }
            const uint32_t sx = (k.x - c->min_tx) * qv::core::kTileSizePx;
            const uint32_t sy = (k.y - c->min_ty) * qv::core::kTileSizePx;
            auto tf = SliceSubTile(*region, sx, sy, qv::core::kTileSizePx, qv::core::kTileSizePx);
            if (tf.IsValid()) sliced.push_back(PendingSlicedTile{k, c->gen, std::move(tf)});
        }
        if (sliced.empty() || is_cancelled()) { release_on_abort(); return; }

        c->finalized = true;
        c->self->decoding_count_.store(0u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(c->self->pending_mtx_);
            for (auto& t : sliced) c->self->pending_tiles_.push_back(std::move(t));
        }
        if (c->notify_win) c->notify_win->PostWindowAppMsg(c->notify_msg, 0, 0);
    };
    (void)scheduler.Submit(job);
}

void ViewerTitanBridge::EvictRetiredGpuTiles(qv::rhi::IRhiDevice& rhi) noexcept {
    qv::core::TileEvictionRecord recs[32]{};
    const uint32_t n = tile_scheduler_->Pyramid().PopEvictedGpuTiles(recs);
    for (uint32_t i = 0; i < n; ++i) {
        if (recs[i].was_gpu_resident && recs[i].atlas_slot.valid) {
            rhi.EvictTileSlot(recs[i].atlas_slot);
            if (resident_count_.load(std::memory_order_relaxed) > 0u) {
                resident_count_.fetch_sub(1u, std::memory_order_relaxed);
            }
        }
    }
}

void ViewerTitanBridge::DrainCancelledKeys() noexcept {
    if (!tile_scheduler_) return;
    std::vector<CancelledKeyRec> recs;
    {
        std::lock_guard<std::mutex> lk(pending_mtx_);
        recs.swap(cancelled_keys_);
    }
    for (const auto& r : recs) {
        tile_scheduler_->Pyramid().MarkTileCancelSafe(r.key, r.gen_id);
    }
}

bool ViewerTitanBridge::PumpUploadsAndRefreshIndirection(qv::rhi::IRhiDevice& rhi, bool* out_has_more) {
    if (out_has_more) *out_has_more = false;
    if (!active_ || !tile_scheduler_) return false;
    DrainCancelledKeys();
    EvictRetiredGpuTiles(rhi);

    std::vector<PendingSlicedTile> batch;
    {
        std::lock_guard<std::mutex> lk(pending_mtx_);
        const size_t take = std::min<size_t>(pending_tiles_.size(), qv::core::kMaxTileUploadsPerFrame);
        batch.reserve(take);
        for (size_t i = 0; i < take; ++i) batch.push_back(std::move(pending_tiles_[i]));
        pending_tiles_.erase(pending_tiles_.begin(), pending_tiles_.begin() + static_cast<ptrdiff_t>(take));
        if (out_has_more) *out_has_more = !pending_tiles_.empty();
    }

    uint32_t uploaded = 0;
    for (const auto& t : batch) {
        if (t.gen_id != generation_ || !t.frame.IsValid()) continue;
        const auto slot = rhi.UploadTileToAtlas(t.frame, t.key);
        if (slot.valid) {
            tile_scheduler_->Pyramid().MarkTileGpuResident(t.key, generation_, slot);
            resident_count_.fetch_add(1u, std::memory_order_relaxed);
            ++uploaded;
        } else {
            tile_scheduler_->Pyramid().MarkTileCancelSafe(t.key, generation_);
        }
    }

    if (uploaded > 0) {
        tile_view_ = rhi.UpdateTileIndirection(logical_w_, logical_h_, base_min_lod_, tile_scheduler_->Pyramid());
        has_resident_tiles_ = (tile_view_.tile_atlas_tex != qv::rhi::kInvalidTexture &&
                               tile_view_.indirection_lut_tex != qv::rhi::kInvalidTexture);
        return true;
    }
    return false;
}

const qv::rhi::TileIndirectionView* ViewerTitanBridge::ActiveTileView() const noexcept {
    return (active_ && has_resident_tiles_) ? &tile_view_ : nullptr;
}

} // namespace qv::app
