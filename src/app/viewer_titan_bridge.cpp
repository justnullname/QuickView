#include "viewer_titan_bridge.h"
#include "viewer_plugin_decoder.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::app {

namespace {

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

qv::core::PixelFrame PadTileFrame(const qv::core::PixelFrame& src) {
    if (src.width == qv::core::kTileSizePx && src.height == qv::core::kTileSizePx &&
        src.format == qv::core::PixelFormat::BGRA8) {
        // Already exact 512x512 BGRA8 tile: zero extra copy.
        auto tile = qv::core::AllocateBgra8Frame(qv::core::kTileSizePx, qv::core::kTileSizePx);
        if (!tile.IsValid()) return {};
        for (uint32_t y = 0; y < qv::core::kTileSizePx; ++y) {
            std::memcpy(tile.planes[0].ptr + static_cast<size_t>(y) * tile.planes[0].stride,
                        src.planes[0].ptr + static_cast<size_t>(y) * src.planes[0].stride,
                        static_cast<size_t>(qv::core::kTileSizePx) * 4u);
        }
        tile.color = src.color;
        return tile;
    }
    auto tile = qv::core::AllocateBgra8Frame(qv::core::kTileSizePx, qv::core::kTileSizePx);
    if (!tile.IsValid()) return {};
    std::memset(tile.planes[0].ptr, 0, static_cast<size_t>(tile.planes[0].stride) * qv::core::kTileSizePx);
    const uint32_t copy_w = std::min(src.width, qv::core::kTileSizePx);
    const uint32_t copy_h = std::min(src.height, qv::core::kTileSizePx);
    for (uint32_t y = 0; y < copy_h; ++y) {
        std::memcpy(tile.planes[0].ptr + static_cast<size_t>(y) * tile.planes[0].stride,
                    src.planes[0].ptr + static_cast<size_t>(y) * src.planes[0].stride,
                    static_cast<size_t>(copy_w) * 4u);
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

std::atomic<uint64_t> g_next_titan_owner_id{1u};

} // namespace

ViewerTitanBridge::ViewerTitanBridge(qv::core::MemoryBudgetGovernor* governor)
    : tile_scheduler_(qv::core::CreateTileScheduler(qv::core::CreateMipPyramid(governor, 128u))),
      owner_id_(g_next_titan_owner_id.fetch_add(1u, std::memory_order_relaxed)),
      master_state_(std::make_shared<MasterSharedState>()) {}

ViewerTitanBridge::~ViewerTitanBridge() {
    if (master_state_) master_state_->bridge_alive.store(false, std::memory_order_release);
    Clear(nullptr);
    ReapFinishedMasters(true);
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

float ViewerTitanBridge::TriggerScaleMultiplier(TitanTier tier) noexcept {
    return qv::core::TitanTriggerScaleMultiplier(static_cast<uint8_t>(tier));
}

void ViewerTitanBridge::Clear(qv::rhi::IRhiDevice* rhi) noexcept {
    if (in_flight_cancel_) { in_flight_cancel_->store(true, std::memory_order_release); in_flight_cancel_.reset(); }
    ReleaseMasterBuffer();
    { std::lock_guard<std::mutex> lk(pending_mtx_); pending_tiles_.clear(); cancelled_keys_.clear(); }
    if (rhi) {
        if (tile_scheduler_) {
            EvictRetiredGpuTiles(*rhi);
            std::vector<qv::core::ResidentTileSnapshot> resident;
            tile_scheduler_->Pyramid().SnapshotGpuResidentTiles(resident);
            for (const auto& r : resident) if (r.slot.valid) rhi->EvictTileSlot(r.slot);
            if (active_ || !resident.empty()) tile_scheduler_->Reset(0u, 0u, ++generation_, 1.0f);
        }
        rhi->ReleaseTileIndirection(owner_id_);
    }
    active_ = false; has_resident_tiles_ = false; has_last_vp_ = false; last_vp_ = {};
    tile_plugin_id_.clear(); tier_.store(TitanTier::None, std::memory_order_release);
    logical_w_ = 0; logical_h_ = 0; base_w_ = 0; base_h_ = 0; tile_view_ = {};
    active_lod_.store(0u, std::memory_order_relaxed); decoding_count_.store(0u, std::memory_order_release);
    resident_count_.store(0u, std::memory_order_relaxed); visible_total_.store(0u, std::memory_order_relaxed);
    visible_ready_.store(0u, std::memory_order_relaxed); decode_start_ms_.store(0u, std::memory_order_relaxed);
    decode_elapsed_ms_.store(0u, std::memory_order_relaxed);
}

void ViewerTitanBridge::BindImage(std::string_view path_utf8, qv::codecs::FormatKind format,
                                  uint32_t logical_w, uint32_t logical_h,
                                  uint32_t base_tex_w, uint32_t base_tex_h, qv::rhi::IRhiDevice* rhi) {
    Clear(rhi);
    path_utf8_.assign(path_utf8);
    format_ = (format != qv::codecs::FormatKind::Unknown) ? format : InferFormatFromExt(ExtOf(path_utf8));
    logical_w_ = logical_w; logical_h_ = logical_h;
    base_w_ = base_tex_w ? base_tex_w : logical_w; base_h_ = base_tex_h ? base_tex_h : logical_h;
    const uint64_t logical_px = static_cast<uint64_t>(logical_w_) * logical_h_;
    const bool downsampled_giant = (logical_w_ > base_w_ || logical_h_ > base_h_) && logical_px > 16'000'000ull;
    const bool has_tile_plugin = downsampled_giant && FindTileRegionPluginForPath(plugin_host_, plugin_cfg_, path_utf8, tile_plugin_id_);
    const TitanTier tier = has_tile_plugin ? TitanTier::Tier1_Random : ClassifyTier(format_);
    tier_.store(tier, std::memory_order_release);
    if (!downsampled_giant || tier == TitanTier::None || !tile_scheduler_) return;

    if (rhi) {
        const uint32_t cap = rhi->TileAtlasCapacity();
        if (cap > 0u) tile_scheduler_->Pyramid().SetMaxResidentTiles(cap);
    }

    ++generation_;
    base_min_lod_ = ComputeBaseMinLod(logical_w_, base_w_);
    const float base_ratio = static_cast<float>(base_w_) / static_cast<float>(std::max(1u, logical_w_));
    tile_scheduler_->Reset(logical_w_, logical_h_, generation_, base_ratio * TriggerScaleMultiplier(tier));
    active_ = true;
}

void ViewerTitanBridge::OnViewportSettled(const qv::core::ViewState& view,
                                          uint32_t client_w, uint32_t client_h,
                                          qv::pal::IPlatform& platform,
                                          qv::codecs::CodecRegistry& codecs,
                                          qv::core::JobScheduler& scheduler,
                                          qv::pal::IWindow* notify_window,
                                          uint32_t notify_msg_offset,
                                          bool is_repump) {
    if (!active_ || !tile_scheduler_ || path_utf8_.empty()) return;
    DrainCancelledKeys();

    const auto vp = ComputeNormalizedViewport(view, logical_w_, logical_h_, client_w, client_h);
    if (vp.right <= vp.left || vp.bottom <= vp.top) return;
    last_vp_ = vp;
    has_last_vp_ = true;

    const float base_ratio = static_cast<float>(base_w_) / static_cast<float>(std::max(1u, logical_w_));
    const TitanTier cur_tier = tier_.load(std::memory_order_acquire);
    if (!qv::core::ShouldTriggerTitanTiles(view.scale, base_ratio, static_cast<uint8_t>(cur_tier))) {
        visible_total_.store(0u, std::memory_order_relaxed);
        visible_ready_.store(0u, std::memory_order_relaxed);
        ResetMasterFailureIfIdle();
        return;
    }

    if (is_repump && decoding_count_.load(std::memory_order_acquire) > 0u) {
        return;
    }

    const auto vstats = tile_scheduler_->Pyramid().QueryVisibleTileStats(vp);
    visible_total_.store(vstats.total_visible, std::memory_order_relaxed);
    visible_ready_.store(vstats.resident_visible, std::memory_order_relaxed);
    active_lod_.store(vstats.active_lod, std::memory_order_relaxed);

    qv::core::TileRequest reqs[64]{};
    const auto step = tile_scheduler_->UpdateViewport(vp, reqs);
    active_lod_.store(step.active_lod, std::memory_order_relaxed);
    if (step.planned_count == 0u) return;

    const uint8_t lod = step.active_lod;
    const TitanTier tier_now = tier_.load(std::memory_order_acquire);
    // Tier 3 (e.g. 1:8 DC JXL) already has base_min_lod_ on GPU; never trigger a giant Master
    // decode when active_lod is no sharper than the base preview.
    if (tier_now == TitanTier::Tier3_FullStream && base_min_lod_ > 0u && lod >= base_min_lod_ && !IsMasterReady()) {
        for (uint32_t i = 0; i < step.planned_count; ++i) {
            tile_scheduler_->Pyramid().MarkTileCancelSafe(reqs[i].key, generation_);
        }
        visible_total_.store(0u, std::memory_order_relaxed);
        visible_ready_.store(0u, std::memory_order_relaxed);
        return;
    }
    const uint32_t lod_div = 1u << lod;
    const uint32_t lod_w = std::max(1u, (logical_w_ + lod_div - 1u) / lod_div);
    const uint32_t lod_h = std::max(1u, (logical_h_ + lod_div - 1u) / lod_div);
    const uint64_t logical_px = static_cast<uint64_t>(logical_w_) * logical_h_;

    uint32_t max_batch = IsMasterReady() ? 64u : 32u;
    if (!IsMasterReady() && tier_.load(std::memory_order_acquire) == TitanTier::Tier2_FreqCrop) {
        const auto mem = qv::pal::QueryHardwareMemory();
        max_batch = qv::core::ComputeTier2JpegConcurrency(
            lod_w, lod_h, mem.avail_ram_bytes, std::thread::hardware_concurrency());
    }
    std::vector<qv::core::TileRequest> batch_reqs;
    batch_reqs.reserve(std::min<uint32_t>(step.planned_count, max_batch));
    for (uint32_t i = 0; i < step.planned_count; ++i) {
        if (i >= max_batch || reqs[i].key.level != lod) {
            tile_scheduler_->Pyramid().MarkTileCancelSafe(reqs[i].key, generation_);
            continue;
        }
        batch_reqs.push_back(reqs[i]);
    }
    if (batch_reqs.empty()) return;

    // Fast path: Master cache already resident -> O(1) slice in < 2 ms without re-decoding.
    if (IsMasterReady()) {
        std::vector<qv::core::TileKey> keys;
        keys.reserve(batch_reqs.size());
        for (const auto& r : batch_reqs) {
            tile_scheduler_->Pyramid().MarkTileDecoding(r.key, generation_);
            keys.push_back(r.key);
        }
        if (SliceBatchFromMaster(keys, lod)) {
            if (notify_window) notify_window->PostWindowAppMsg(notify_msg_offset, 0, 0);
            return;
        }
        for (const auto& k : keys) tile_scheduler_->Pyramid().MarkTileCancelSafe(k, generation_);
        return;
    }
    if (IsMasterBuilding()) {
        for (const auto& r : batch_reqs) tile_scheduler_->Pyramid().MarkTileCancelSafe(r.key, generation_);
        return;
    }

    // Master build: Tier 3 full-stream formats (zero fallthrough to per-tile DecodeRegion),
    // or giant (>100MP) JPEG at 1:1 (LOD 0) to avoid N-way Huffman re-scans.
    if (tier_now == TitanTier::Tier3_FullStream) {
        for (const auto& r : batch_reqs) tile_scheduler_->Pyramid().MarkTileCancelSafe(r.key, generation_);
        if (!master_state_ || !master_state_->failed.load(std::memory_order_acquire)) {
            StartMasterBuildAsync(platform, codecs, notify_window, notify_msg_offset);
        }
        return;
    }
    if (tier_now == TitanTier::Tier2_FreqCrop &&
        qv::core::ShouldUseJpegMasterForLod(logical_px, lod, false) &&
        (!master_state_ || !master_state_->failed.load(std::memory_order_acquire))) {
        for (const auto& r : batch_reqs) tile_scheduler_->Pyramid().MarkTileCancelSafe(r.key, generation_);
        StartMasterBuildAsync(platform, codecs, notify_window, notify_msg_offset);
        if (IsMasterBuilding()) return;
    }

    // Tier 1 / Tier 2 (or low-RAM Tier 3 fallback): submit center-out per-tile jobs to multi-core Heavy pool!
    uint64_t lane_gen = 0u;
    if (!is_repump) {
        if (in_flight_cancel_) in_flight_cancel_->store(true, std::memory_order_release);
        lane_gen = scheduler.BumpGeneration(qv::core::JobLane::ComputeAndPlugin);
        decoding_count_.store(0u, std::memory_order_release);
        decode_start_ms_.store(qv::pal::SteadyClockMs(), std::memory_order_relaxed);
        decode_elapsed_ms_.store(0u, std::memory_order_relaxed);
    } else if (decode_start_ms_.load(std::memory_order_relaxed) == 0u) {
        decode_start_ms_.store(qv::pal::SteadyClockMs(), std::memory_order_relaxed);
    }

    auto cancel_tok = (!is_repump || !in_flight_cancel_)
                          ? std::make_shared<std::atomic<bool>>(false)
                          : in_flight_cancel_;
    in_flight_cancel_ = cancel_tok;

    struct SingleTileJobCtx {
        ViewerTitanBridge*                 self = nullptr;
        qv::pal::IPlatform*                platform = nullptr;
        qv::pal::IWindow*                  notify_win = nullptr;
        uint32_t                           notify_msg = 0;
        std::string                        path;
        std::string                        plugin_id;
        qv::core::IPluginHost*             plugin_host = nullptr;
        uint64_t                           gen = 0;
        std::shared_ptr<std::atomic<bool>> cancel;
        qv::core::TileKey                  key{};
        float                              norm_rect[4] = {};
        uint32_t                           dst_w = 0, dst_h = 0;
        bool                               finalized = false;
    };

    for (const auto& r : batch_reqs) {
        const auto k = r.key;
        tile_scheduler_->Pyramid().MarkTileDecoding(k, generation_);

        const uint32_t x0 = k.x * qv::core::kTileSizePx;
        const uint32_t y0 = k.y * qv::core::kTileSizePx;
        const uint32_t x1 = std::min(lod_w, x0 + qv::core::kTileSizePx);
        const uint32_t y1 = std::min(lod_h, y0 + qv::core::kTileSizePx);
        if (x1 <= x0 || y1 <= y0) {
            tile_scheduler_->Pyramid().MarkTileCancelSafe(k, generation_);
            continue;
        }

        auto* ctx = new SingleTileJobCtx{};
        ctx->self = this;
        ctx->platform = &platform;
        ctx->notify_win = notify_window;
        ctx->notify_msg = notify_msg_offset;
        ctx->path = path_utf8_;
        ctx->plugin_id = tile_plugin_id_;
        ctx->plugin_host = plugin_host_;
        ctx->gen = generation_;
        ctx->cancel = cancel_tok;
        ctx->key = k;
        ctx->norm_rect[0] = static_cast<float>(x0) / static_cast<float>(lod_w);
        ctx->norm_rect[1] = static_cast<float>(y0) / static_cast<float>(lod_h);
        ctx->norm_rect[2] = static_cast<float>(x1) / static_cast<float>(lod_w);
        ctx->norm_rect[3] = static_cast<float>(y1) / static_cast<float>(lod_h);
        ctx->dst_w = x1 - x0;
        ctx->dst_h = y1 - y0;

        decoding_count_.fetch_add(1u, std::memory_order_acq_rel);
        qv::core::JobDesc job{};
        job.lane = qv::core::JobLane::ComputeAndPlugin;
        job.generation_id = lane_gen;
        job.priority = r.priority_score;
        job.requires_disk_io = true;
        job.is_titan_format = true;
        job.ctx = ctx;
        job.cleanup_fn = [](void* p) {
            auto* c = static_cast<SingleTileJobCtx*>(p);
            if (!c->finalized) {
                c->self->DecrementDecodingCount();
                std::lock_guard<std::mutex> lk(c->self->pending_mtx_);
                c->self->cancelled_keys_.push_back(CancelledKeyRec{c->key, c->gen});
            }
            delete c;
        };
        job.run_fn = [](void* p, const bool* lane_cancel) {
            auto* c = static_cast<SingleTileJobCtx*>(p);
            auto is_cancelled = [&]() noexcept {
                const bool lane_tripped =
                    lane_cancel &&
                    std::atomic_ref<bool>(*const_cast<bool*>(lane_cancel)).load(std::memory_order_acquire);
                return lane_tripped || c->cancel->load(std::memory_order_acquire);
            };
            auto finish_abort = [&]() {
                c->finalized = true;
                c->self->DecrementDecodingCount();
                std::lock_guard<std::mutex> lk(c->self->pending_mtx_);
                c->self->cancelled_keys_.push_back(CancelledKeyRec{c->key, c->gen});
            };
            if (is_cancelled()) { finish_abort(); return; }
            qv::core::PixelFrame plugin_tile;
            if (!c->plugin_id.empty() && c->plugin_host) {
                if (!TryDecodePluginRegion(c->plugin_host, c->plugin_id, c->path, 0u,
                                           c->norm_rect, c->dst_w, c->dst_h, lane_cancel, plugin_tile) ||
                    !plugin_tile.IsValid() || is_cancelled()) { finish_abort(); return; }
                auto tf = PadTileFrame(plugin_tile);
                if (!tf.IsValid() || is_cancelled()) { finish_abort(); return; }
                c->finalized = true; c->self->DecrementDecodingCount();
                { std::lock_guard<std::mutex> lk(c->self->pending_mtx_); c->self->pending_tiles_.push_back(PendingSlicedTile{c->key, c->gen, std::move(tf)}); }
                if (c->notify_win) c->notify_win->PostWindowAppMsg(c->notify_msg, 0, 0);
                return;
            }
            auto src = c->platform->OpenByteSource(c->path, true);
            if (!src || is_cancelled()) { finish_abort(); return; }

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
            else if (kind == qv::codecs::FormatKind::Jxl) dec = qv::codecs::CreateGuardedJxlDecoder(qv::codecs::CreateJxlDecoder());
            if (!dec) { finish_abort(); return; }

            auto region = dec->DecodeRegion(*src, rreq);
            if (!region.has_value()) {
                if (region.error() == qv::codecs::DecodeError::Declined && kind == qv::codecs::FormatKind::Jpeg) {
                    if (!is_cancelled()) {
                        c->self->tier_.store(TitanTier::Tier3_FullStream, std::memory_order_release);
                        c->cancel->store(true, std::memory_order_release);
                        finish_abort();
                        if (c->notify_win) c->notify_win->PostWindowAppMsg(c->notify_msg, 1u, 0);
                        return;
                    }
                    finish_abort();
                    return;
                }
                finish_abort();
                return;
            }
            if (!region->IsValid() || is_cancelled()) { finish_abort(); return; }

            auto tf = PadTileFrame(*region);
            if (!tf.IsValid() || is_cancelled()) { finish_abort(); return; }

            c->finalized = true;
            c->self->DecrementDecodingCount();
            {
                std::lock_guard<std::mutex> lk(c->self->pending_mtx_);
                c->self->pending_tiles_.push_back(PendingSlicedTile{c->key, c->gen, std::move(tf)});
            }
            if (c->notify_win) c->notify_win->PostWindowAppMsg(c->notify_msg, 0, 0);
        };
        (void)scheduler.Submit(job);
    }
}

void ViewerTitanBridge::DecrementDecodingCount() noexcept {
    uint32_t cur = decoding_count_.load(std::memory_order_acquire);
    while (cur > 0u) {
        if (decoding_count_.compare_exchange_weak(
                cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

void ViewerTitanBridge::EvictRetiredGpuTiles(qv::rhi::IRhiDevice& rhi) noexcept {
    qv::core::TileEvictionRecord recs[64]{};
    for (;;) {
        const uint32_t n = tile_scheduler_->Pyramid().PopEvictedGpuTiles(recs);
        if (n == 0u) break;
        for (uint32_t i = 0; i < n; ++i) {
            if (recs[i].was_gpu_resident && recs[i].atlas_slot.valid) {
                rhi.EvictTileSlot(recs[i].atlas_slot);
                if (resident_count_.load(std::memory_order_relaxed) > 0u) {
                    resident_count_.fetch_sub(1u, std::memory_order_relaxed);
                }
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

bool ViewerTitanBridge::PumpUploadsAndRefreshIndirection(qv::rhi::IRhiDevice& rhi,
                                                         bool* out_has_more,
                                                         bool* out_need_repump) {
    if (out_has_more) *out_has_more = false;
    if (out_need_repump) *out_need_repump = false;
    if (!active_ || !tile_scheduler_) return false;

    const uint32_t cap = rhi.TileAtlasCapacity();
    if (cap > 0u && tile_scheduler_->Pyramid().MaxResidentTiles() != cap) {
        tile_scheduler_->Pyramid().SetMaxResidentTiles(cap);
    }

    DrainCancelledKeys();
    EvictRetiredGpuTiles(rhi);

    std::vector<PendingSlicedTile> batch;
    bool pending_empty = true;
    {
        std::lock_guard<std::mutex> lk(pending_mtx_);
        const size_t take = std::min<size_t>(pending_tiles_.size(), qv::core::kMaxTileUploadsPerFrame);
        batch.reserve(take);
        for (size_t i = 0; i < take; ++i) batch.push_back(std::move(pending_tiles_[i]));
        pending_tiles_.erase(pending_tiles_.begin(), pending_tiles_.begin() + static_cast<ptrdiff_t>(take));
        pending_empty = pending_tiles_.empty();
        if (out_has_more) *out_has_more = !pending_empty;
    }

    uint32_t uploaded = 0;
    for (const auto& t : batch) {
        if (t.gen_id != generation_ || !t.frame.IsValid()) continue;
        // Always flush retired slots before each upload so dynamic LRU eviction keeps slots available.
        EvictRetiredGpuTiles(rhi);
        const auto slot = rhi.UploadTileToAtlas(t.frame, t.key, owner_id_);
        if (slot.valid) {
            tile_scheduler_->Pyramid().MarkTileGpuResident(t.key, generation_, slot);
            resident_count_.fetch_add(1u, std::memory_order_relaxed);
            EvictRetiredGpuTiles(rhi);
            ++uploaded;
        } else {
            tile_scheduler_->Pyramid().MarkTileCancelSafe(t.key, generation_);
        }
    }

    if (has_last_vp_) {
        const auto vstats = tile_scheduler_->Pyramid().QueryVisibleTileStats(last_vp_);
        visible_total_.store(vstats.total_visible, std::memory_order_relaxed);
        visible_ready_.store(vstats.resident_visible, std::memory_order_relaxed);
        active_lod_.store(vstats.active_lod, std::memory_order_relaxed);

        const bool idle = (decoding_count_.load(std::memory_order_acquire) == 0u) && pending_empty;
        const bool tier3_failed = (tier_.load(std::memory_order_acquire) == TitanTier::Tier3_FullStream) && IsMasterFailed();
        if (idle && !IsMasterBuilding() && !tier3_failed) {
            if (vstats.empty_visible > 0u) {
                if (out_need_repump) *out_need_repump = true;
            } else if (vstats.total_visible > 0u && vstats.resident_visible >= vstats.total_visible &&
                       decode_elapsed_ms_.load(std::memory_order_relaxed) == 0u) {
                const uint64_t t0 = decode_start_ms_.load(std::memory_order_relaxed);
                if (t0 > 0u) {
                    decode_elapsed_ms_.store(std::max<uint64_t>(1u, qv::pal::SteadyClockMs() - t0),
                                             std::memory_order_relaxed);
                }
            }
        }
    }

    const bool ui_dirty = ConsumeUiStateDirty();
    if (uploaded > 0u) {
        tile_view_ = rhi.UpdateTileIndirection(logical_w_, logical_h_, base_min_lod_,
                                               tile_scheduler_->Pyramid(), owner_id_);
        has_resident_tiles_ = (tile_view_.tile_atlas_tex != qv::rhi::kInvalidTexture &&
                               tile_view_.indirection_lut_tex != qv::rhi::kInvalidTexture);
        return true;
    }
    return ui_dirty;
}

const qv::rhi::TileIndirectionView* ViewerTitanBridge::ActiveTileView() const noexcept {
    return (active_ && has_resident_tiles_) ? &tile_view_ : nullptr;
}

} // namespace qv::app
