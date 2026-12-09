#include "qv_core/mip_pyramid.h"
#include "qv_core/memory_governor.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <mutex>
#include <vector>

namespace qv::core {

namespace {

constexpr uint64_t kDenseTileThreshold = 4000000ull;
constexpr uint32_t kDefaultMaxResidentTiles = 512u;

uint32_t PackTileKey(TileKey k) noexcept {
    return (static_cast<uint32_t>(k.level) << 28) |
           (static_cast<uint32_t>(k.y) << 14) |
           static_cast<uint32_t>(k.x);
}

struct TileEntry {
    TileKey       key{};
    TileState     state = TileState::Empty;
    TileAtlasSlot atlas_slot{};
    void*         cpu_slot = nullptr;
    size_t        cpu_bytes = 0;
    size_t        gpu_bytes = 0;
    uint64_t      generation_id = 0;
    uint64_t      last_used_tick = 0;
    bool          in_lru = false;
};

struct LayerStorage {
    uint32_t               cols = 0;
    uint32_t               rows = 0;
    bool                   dense = true;
    std::vector<TileEntry> dense_entries;
    std::vector<TileEntry> sparse_entries;

    void Init(uint32_t c, uint32_t r) {
        cols = c;
        rows = r;
        dense_entries.clear();
        sparse_entries.clear();
        const uint64_t total = static_cast<uint64_t>(c) * r;
        dense = (total < kDenseTileThreshold);
        if (dense) dense_entries.resize(static_cast<size_t>(total));
    }

    TileEntry* Find(uint32_t x, uint32_t y) noexcept {
        if (x >= cols || y >= rows) return nullptr;
        if (dense) return &dense_entries[static_cast<size_t>(y) * cols + x];
        for (auto& e : sparse_entries) if (e.key.x == x && e.key.y == y) return &e;
        return nullptr;
    }

    const TileEntry* Find(uint32_t x, uint32_t y) const noexcept {
        if (x >= cols || y >= rows) return nullptr;
        if (dense) return &dense_entries[static_cast<size_t>(y) * cols + x];
        for (const auto& e : sparse_entries) if (e.key.x == x && e.key.y == y) return &e;
        return nullptr;
    }

    TileEntry* Touch(uint32_t x, uint32_t y, uint8_t lod) {
        if (x >= cols || y >= rows) return nullptr;
        if (dense) {
            TileEntry& e = dense_entries[static_cast<size_t>(y) * cols + x];
            if (e.state == TileState::Empty && !e.in_lru) e.key = TileKey{x, y, lod};
            return &e;
        }
        if (auto* existing = Find(x, y)) return existing;
        TileEntry fresh{};
        fresh.key = TileKey{x, y, lod};
        sparse_entries.push_back(fresh);
        return &sparse_entries.back();
    }
};

class MipPyramidImpl final : public MipPyramid {
public:
    MipPyramidImpl(MemoryBudgetGovernor* governor, uint32_t max_resident_tiles)
        : governor_(governor),
          max_resident_tiles_(max_resident_tiles > 0 ? max_resident_tiles : kDefaultMaxResidentTiles) {
        if (governor_) {
            governor_->RegisterEvictor(BudgetDomain::CpuTilePool, &MipPyramidImpl::EvictCpuThunk, this);
            governor_->RegisterEvictor(BudgetDomain::GpuVramPool, &MipPyramidImpl::EvictGpuThunk, this);
        }
    }

    ~MipPyramidImpl() override {
        if (governor_) {
            governor_->RegisterEvictor(BudgetDomain::CpuTilePool, nullptr, nullptr);
            governor_->RegisterEvictor(BudgetDomain::GpuVramPool, nullptr, nullptr);
        }
        Reset(0, 0, 0);
    }

    void Reset(uint32_t full_w, uint32_t full_h, uint64_t generation_id) override {
        std::vector<void*> to_release_cpu;
        size_t rel_cpu_bytes = 0, rel_gpu_bytes = 0;
        TileCpuReleaseFn rel_fn = nullptr;
        void* rel_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (uint8_t lod = 0; lod <= kMaxLodLevel; ++lod) {
                auto drain = [&](std::vector<TileEntry>& vec) {
                    for (auto& e : vec) {
                        if (e.cpu_slot) to_release_cpu.push_back(e.cpu_slot);
                        rel_cpu_bytes += e.cpu_bytes;
                        rel_gpu_bytes += e.gpu_bytes;
                        e = {};
                    }
                };
                drain(layers_[lod].dense_entries);
                drain(layers_[lod].sparse_entries);
            }
            rel_fn = cpu_release_fn_;
            rel_ctx = cpu_release_ctx_;
            full_w_ = full_w;
            full_h_ = full_h;
            generation_id_ = generation_id;
            active_lod_ = 0;
            resident_count_ = 0;
            lru_keys_.clear();
            evicted_gpu_.clear();
            cpu_ready_queue_.clear();

            for (uint8_t lod = 0; lod <= kMaxLodLevel; ++lod) {
                const uint32_t sc = 1u << lod;
                const uint32_t lw = full_w > 0 ? (full_w + sc - 1u) / sc : 0u;
                const uint32_t lh = full_h > 0 ? (full_h + sc - 1u) / sc : 0u;
                layers_[lod].Init(lw ? (lw + kTileSizePx - 1u) / kTileSizePx : 0u,
                                  lh ? (lh + kTileSizePx - 1u) / kTileSizePx : 0u);
            }
        }
        ReleaseOutsideLock(to_release_cpu, rel_fn, rel_ctx, rel_cpu_bytes, rel_gpu_bytes);
    }

    void SetBasePreviewRatio(float r) noexcept override { std::lock_guard<std::mutex> l(mutex_); base_preview_ratio_ = r > 0.0f ? r : 0.0f; }
    void SetCpuTileReleaseCallback(TileCpuReleaseFn fn, void* ctx) noexcept override { std::lock_guard<std::mutex> l(mutex_); cpu_release_fn_ = fn; cpu_release_ctx_ = ctx; }
    uint8_t SelectBestLod(float s, uint8_t b) const noexcept override { std::lock_guard<std::mutex> l(mutex_); return SelectBestLodLocked(s, b); }

    uint32_t PlanVisibleRequests(const ViewportRectNorm& vp, std::span<TileRequest> out_requests) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (full_w_ == 0 || full_h_ == 0 || out_requests.empty()) return 0;

        const float scale = std::max(vp.scale_x, vp.scale_y);
        if (base_preview_ratio_ > 0.0f && scale <= base_preview_ratio_ * 1.0001f) return 0;

        uint8_t max_lod = kMaxLodLevel;
        if (base_preview_ratio_ > 0.0f) {
            const int c = static_cast<int>(std::floor(std::log2(1.0f / base_preview_ratio_)));
            max_lod = static_cast<uint8_t>(std::clamp(c, 0, static_cast<int>(kMaxLodLevel)));
        }

        const uint8_t lod = SelectBestLodLocked(scale, max_lod);
        active_lod_ = lod;
        LayerStorage& layer = layers_[lod];
        if (layer.cols == 0 || layer.rows == 0) return 0;

        const float span_px = static_cast<float>(kTileSizePx << lod);
        const float vx0 = std::clamp(vp.left, 0.0f, 1.0f) * static_cast<float>(full_w_);
        const float vy0 = std::clamp(vp.top, 0.0f, 1.0f) * static_cast<float>(full_h_);
        const float vx1 = std::clamp(vp.right, 0.0f, 1.0f) * static_cast<float>(full_w_);
        const float vy1 = std::clamp(vp.bottom, 0.0f, 1.0f) * static_cast<float>(full_h_);
        if (vx1 <= vx0 || vy1 <= vy0) return 0;

        float px0 = vx0, px1 = vx1, py0 = vy0, py1 = vy1;
        const float lx = vp.vel_x * 0.5f * static_cast<float>(full_w_);
        const float ly = vp.vel_y * 0.5f * static_cast<float>(full_h_);
        if (lx >= 0.0f) px1 += lx; else px0 += lx;
        if (ly >= 0.0f) py1 += ly; else py0 += ly;
        const float pad_x = (px1 - px0) * 0.25f, pad_y = (py1 - py0) * 0.25f;

        const int sx = std::clamp(static_cast<int>(std::floor((px0 - pad_x) / span_px)), 0, static_cast<int>(layer.cols));
        const int ex = std::clamp(static_cast<int>(std::ceil((px1 + pad_x) / span_px)), 0, static_cast<int>(layer.cols));
        const int sy = std::clamp(static_cast<int>(std::floor((py0 - pad_y) / span_px)), 0, static_cast<int>(layer.rows));
        const int ey = std::clamp(static_cast<int>(std::ceil((py1 + pad_y) / span_px)), 0, static_cast<int>(layer.rows));

        const int vtx0 = std::clamp(static_cast<int>(std::floor(vx0 / span_px)), 0, static_cast<int>(layer.cols));
        const int vtx1 = std::clamp(static_cast<int>(std::ceil(vx1 / span_px)), 0, static_cast<int>(layer.cols));
        const int vty0 = std::clamp(static_cast<int>(std::floor(vy0 / span_px)), 0, static_cast<int>(layer.rows));
        const int vty1 = std::clamp(static_cast<int>(std::ceil(vy1 / span_px)), 0, static_cast<int>(layer.rows));

        const float ctx = ((vx0 + vx1) * 0.5f) / span_px;
        const float cty = ((vy0 + vy1) * 0.5f) / span_px;
        const int cx = std::clamp(static_cast<int>(ctx), sx, std::max(sx, ex - 1));
        const int cy = std::clamp(static_cast<int>(cty), sy, std::max(sy, ey - 1));
        const int max_r = std::max(std::max(cx - sx, ex - cx), std::max(cy - sy, ey - cy)) + 1;

        ++tick_;
        std::vector<TileRequest> planned;
        planned.reserve(std::min<size_t>(out_requests.size(), 256u));

        auto visit = [&](int tx, int ty) {
            if (tx < sx || tx >= ex || ty < sy || ty >= ey) return;
            TileEntry* e = layer.Touch(static_cast<uint32_t>(tx), static_cast<uint32_t>(ty), lod);
            if (!e) return;
            e->last_used_tick = tick_;
            if (e->state != TileState::Empty) return;

            const float dx = (static_cast<float>(tx) + 0.5f) - ctx;
            const float dy = (static_cast<float>(ty) + 0.5f) - cty;
            const int32_t dist = static_cast<int32_t>((dx * dx + dy * dy) * 16.0f);
            const bool vis = (tx >= vtx0 && tx < vtx1 && ty >= vty0 && ty < vty1);
            planned.push_back(TileRequest{e->key, vis ? (10000000 - dist) : (kPrefetchRingPenalty - dist), generation_id_});
        };

        visit(cx, cy);
        for (int r = 1; r <= max_r; ++r) {
            for (int x = cx - r; x <= cx + r; ++x) visit(x, cy - r);
            for (int x = cx - r; x <= cx + r; ++x) visit(x, cy + r);
            for (int y = cy - r + 1; y <= cy + r - 1; ++y) visit(cx - r, y);
            for (int y = cy - r + 1; y <= cy + r - 1; ++y) visit(cx + r, y);
        }

        std::stable_sort(planned.begin(), planned.end(),
                         [](const TileRequest& a, const TileRequest& b) { return a.priority_score > b.priority_score; });
        const uint32_t emit = static_cast<uint32_t>(std::min(planned.size(), out_requests.size()));
        for (uint32_t i = 0; i < emit; ++i) {
            out_requests[i] = planned[i];
            if (TileEntry* e = layer.Find(planned[i].key.x, planned[i].key.y)) {
                e->state = TileState::Queued;
                e->generation_id = generation_id_;
                if (!e->in_lru) { e->in_lru = true; lru_keys_.push_back(e->key); }
            }
        }
        return emit;
    }

    void MarkTileDecoding(TileKey key, uint64_t gen_id) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (gen_id != generation_id_ || key.level > kMaxLodLevel) return;
        TileEntry* e = layers_[key.level].Touch(key.x, key.y, static_cast<uint8_t>(key.level));
        if (e && (e->state == TileState::Empty || e->state == TileState::Queued)) {
            e->state = TileState::Decoding;
            e->generation_id = gen_id;
            e->last_used_tick = ++tick_;
            if (!e->in_lru) { e->in_lru = true; lru_keys_.push_back(e->key); }
        }
    }

    void MarkTileCancelSafe(TileKey key, uint64_t gen_id) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (gen_id != generation_id_ || key.level > kMaxLodLevel) return;
        TileEntry* e = layers_[key.level].Find(key.x, key.y);
        // Monotonic invariant: NEVER downgrade CpuReady or GpuResident back to Empty.
        if (e && (e->state == TileState::Queued || e->state == TileState::Decoding)) {
            e->state = TileState::Empty;
        }
    }

    void MarkTileCpuReady(TileKey key, uint64_t gen_id, void* cpu_slot) noexcept override {
        if (governor_) (void)governor_->TryAcquire(BudgetDomain::CpuTilePool, kTileBytesDefault);

        std::vector<void*> to_rel_cpu;
        size_t rel_cpu_b = 0, rel_gpu_b = 0;
        TileCpuReleaseFn rel_fn = nullptr;
        void* rel_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rel_fn = cpu_release_fn_;
            rel_ctx = cpu_release_ctx_;
            TileEntry* e = (gen_id == generation_id_ && key.level <= kMaxLodLevel)
                               ? layers_[key.level].Touch(key.x, key.y, static_cast<uint8_t>(key.level))
                               : nullptr;
            if (!e) {
                if (cpu_slot) to_rel_cpu.push_back(cpu_slot);
                if (governor_) rel_cpu_b += kTileBytesDefault;
            } else {
                if (e->cpu_slot) { to_rel_cpu.push_back(e->cpu_slot); rel_cpu_b += e->cpu_bytes; }
                const bool was_res = (e->state == TileState::CpuReady || e->state == TileState::GpuResident);
                e->state = TileState::CpuReady;
                e->cpu_slot = cpu_slot;
                e->cpu_bytes = kTileBytesDefault;
                e->generation_id = gen_id;
                e->last_used_tick = ++tick_;
                if (!e->in_lru) { e->in_lru = true; lru_keys_.push_back(e->key); }
                if (!was_res) ++resident_count_;
                cpu_ready_queue_.push_back(CpuReadyTile{e->key, gen_id, cpu_slot, kTileBytesDefault});
                EnforceNinetyPercentWatermarkLocked(to_rel_cpu, rel_cpu_b, rel_gpu_b);
            }
        }
        ReleaseOutsideLock(to_rel_cpu, rel_fn, rel_ctx, rel_cpu_b, rel_gpu_b);
    }

    void MarkTileGpuResident(TileKey key, uint64_t gen_id, TileAtlasSlot slot) noexcept override {
        if (governor_) (void)governor_->TryAcquire(BudgetDomain::GpuVramPool, kTileBytesDefault);

        std::vector<void*> to_rel_cpu;
        size_t rel_cpu_b = 0, rel_gpu_b = 0;
        TileCpuReleaseFn rel_fn = nullptr;
        void* rel_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rel_fn = cpu_release_fn_;
            rel_ctx = cpu_release_ctx_;
            TileEntry* e = (gen_id == generation_id_ && key.level <= kMaxLodLevel)
                               ? layers_[key.level].Touch(key.x, key.y, static_cast<uint8_t>(key.level))
                               : nullptr;
            if (!e) {
                if (governor_) rel_gpu_b += kTileBytesDefault;
            } else {
                const bool was_res = (e->state == TileState::CpuReady || e->state == TileState::GpuResident);
                if (e->cpu_slot || e->cpu_bytes > 0) {
                    if (e->cpu_slot) to_rel_cpu.push_back(e->cpu_slot);
                    rel_cpu_b += e->cpu_bytes;
                    e->cpu_slot = nullptr;
                    e->cpu_bytes = 0;
                }
                if (e->gpu_bytes > 0) rel_gpu_b += kTileBytesDefault;
                else e->gpu_bytes = kTileBytesDefault;
                e->state = TileState::GpuResident;
                e->atlas_slot = slot;
                e->generation_id = gen_id;
                e->last_used_tick = ++tick_;
                if (!e->in_lru) { e->in_lru = true; lru_keys_.push_back(e->key); }
                if (!was_res) ++resident_count_;
                EnforceNinetyPercentWatermarkLocked(to_rel_cpu, rel_cpu_b, rel_gpu_b);
            }
        }
        ReleaseOutsideLock(to_rel_cpu, rel_fn, rel_ctx, rel_cpu_b, rel_gpu_b);
    }

    TileAtlasSlot ResolveWithFallback(TileKey key, uint8_t* out_resolved_lod) const noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        TileKey cur = key;
        while (cur.level <= kMaxLodLevel) {
            const TileEntry* e = layers_[cur.level].Find(cur.x, cur.y);
            if (e && e->state == TileState::GpuResident && e->atlas_slot.valid) {
                if (out_resolved_lod) *out_resolved_lod = static_cast<uint8_t>(cur.level);
                return e->atlas_slot;
            }
            if (cur.level == kMaxLodLevel) break;
            cur = cur.Parent();
        }
        if (out_resolved_lod) *out_resolved_lod = 0xFFu;
        return TileAtlasSlot{};
    }

    TileState GetTileState(TileKey key) const noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (key.level > kMaxLodLevel) return TileState::Empty;
        const TileEntry* e = layers_[key.level].Find(key.x, key.y);
        return e ? e->state : TileState::Empty;
    }

    uint32_t ResetQueuedForLod(uint8_t lod) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lod > kMaxLodLevel) return 0;
        uint32_t cleared = 0;
        auto fn = [&](std::vector<TileEntry>& v) {
            for (auto& e : v) if (e.state == TileState::Queued) { e.state = TileState::Empty; ++cleared; }
        };
        fn(layers_[lod].dense_entries);
        fn(layers_[lod].sparse_entries);
        return cleared;
    }

    uint32_t ResetAllPending() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        uint32_t cleared = 0;
        for (uint8_t lod = 0; lod <= kMaxLodLevel; ++lod) {
            auto fn = [&](std::vector<TileEntry>& v) {
                for (auto& e : v) {
                    if (e.state == TileState::Queued || e.state == TileState::Decoding) {
                        e.state = TileState::Empty;
                        ++cleared;
                    }
                }
            };
            fn(layers_[lod].dense_entries);
            fn(layers_[lod].sparse_entries);
        }
        return cleared;
    }

    uint32_t PopEvictedGpuTiles(std::span<TileEvictionRecord> out_records) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint32_t n = static_cast<uint32_t>(std::min(evicted_gpu_.size(), out_records.size()));
        for (uint32_t i = 0; i < n; ++i) out_records[i] = evicted_gpu_[i];
        evicted_gpu_.erase(evicted_gpu_.begin(), evicted_gpu_.begin() + n);
        return n;
    }

    uint32_t PopCpuReadyTiles(std::span<CpuReadyTile> out_tiles) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        uint32_t emitted = 0;
        while (emitted < out_tiles.size() && !cpu_ready_queue_.empty()) {
            const CpuReadyTile t = cpu_ready_queue_.front();
            cpu_ready_queue_.pop_front();
            if (t.generation_id != generation_id_ || t.key.level > kMaxLodLevel) continue;
            const TileEntry* e = layers_[t.key.level].Find(t.key.x, t.key.y);
            if (e && e->state == TileState::CpuReady) out_tiles[emitted++] = t;
        }
        return emitted;
    }

    void RequeueCpuReadyTile(const CpuReadyTile& tile) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tile.generation_id != generation_id_ || tile.key.level > kMaxLodLevel) return;
        const TileEntry* e = layers_[tile.key.level].Find(tile.key.x, tile.key.y);
        if (e && e->state == TileState::CpuReady) cpu_ready_queue_.push_front(tile);
    }

    uint32_t ResidentTileCount() const noexcept override { std::lock_guard<std::mutex> l(mutex_); return resident_count_; }
    uint64_t CurrentGeneration() const noexcept override { std::lock_guard<std::mutex> l(mutex_); return generation_id_; }
    uint32_t MaxResidentTiles() const noexcept override { std::lock_guard<std::mutex> l(mutex_); return max_resident_tiles_; }

    void SetMaxResidentTiles(uint32_t max_tiles) noexcept override {
        std::vector<void*> to_rel_cpu;
        size_t rel_cpu_b = 0, rel_gpu_b = 0;
        TileCpuReleaseFn rel_fn = nullptr;
        void* rel_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            max_resident_tiles_ = max_tiles > 0u ? max_tiles : kDefaultMaxResidentTiles;
            rel_fn = cpu_release_fn_;
            rel_ctx = cpu_release_ctx_;
            EnforceNinetyPercentWatermarkLocked(to_rel_cpu, rel_cpu_b, rel_gpu_b);
        }
        ReleaseOutsideLock(to_rel_cpu, rel_fn, rel_ctx, rel_cpu_b, rel_gpu_b);
    }

    void SnapshotGpuResidentTiles(std::vector<ResidentTileSnapshot>& out_tiles) const override {
        out_tiles.clear();
        std::lock_guard<std::mutex> lock(mutex_);
        out_tiles.reserve(resident_count_);
        for (const TileKey& k : lru_keys_) {
            const TileEntry* e = (k.level <= kMaxLodLevel) ? layers_[k.level].Find(k.x, k.y) : nullptr;
            if (e && e->state == TileState::GpuResident && e->atlas_slot.valid) {
                out_tiles.push_back(ResidentTileSnapshot{k, e->atlas_slot});
            }
        }
    }

    VisibleTileStats QueryVisibleTileStats(const ViewportRectNorm& vp) const noexcept override {
        VisibleTileStats st{};
        std::lock_guard<std::mutex> lock(mutex_);
        if (full_w_ == 0 || full_h_ == 0) return st;
        const float scale = std::max(vp.scale_x, vp.scale_y);
        uint8_t max_lod = kMaxLodLevel;
        if (base_preview_ratio_ > 0.0f) {
            const int c = static_cast<int>(std::floor(std::log2(1.0f / base_preview_ratio_)));
            max_lod = static_cast<uint8_t>(std::clamp(c, 0, static_cast<int>(kMaxLodLevel)));
        }
        const uint8_t lod = SelectBestLodLocked(scale, max_lod);
        st.active_lod = lod;
        const LayerStorage& layer = layers_[lod];
        if (layer.cols == 0 || layer.rows == 0) return st;
        const float span_px = static_cast<float>(kTileSizePx << lod);
        const int x0 = std::clamp(static_cast<int>(std::floor(std::clamp(vp.left, 0.0f, 1.0f) * full_w_ / span_px)), 0, static_cast<int>(layer.cols));
        const int x1 = std::clamp(static_cast<int>(std::ceil(std::clamp(vp.right, 0.0f, 1.0f) * full_w_ / span_px)), 0, static_cast<int>(layer.cols));
        const int y0 = std::clamp(static_cast<int>(std::floor(std::clamp(vp.top, 0.0f, 1.0f) * full_h_ / span_px)), 0, static_cast<int>(layer.rows));
        const int y1 = std::clamp(static_cast<int>(std::ceil(std::clamp(vp.bottom, 0.0f, 1.0f) * full_h_ / span_px)), 0, static_cast<int>(layer.rows));
        for (int ty = y0; ty < y1; ++ty) {
            for (int tx = x0; tx < x1; ++tx) {
                ++st.total_visible;
                const TileEntry* e = layer.Find(static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                if (e && e->state == TileState::GpuResident) ++st.resident_visible;
                else if (!e || e->state == TileState::Empty) ++st.empty_visible;
            }
        }
        return st;
    }

private:
    static size_t EvictCpuThunk(void* ctx, size_t b) noexcept { return static_cast<MipPyramidImpl*>(ctx)->EvictForGovernor(BudgetDomain::CpuTilePool, b); }
    static size_t EvictGpuThunk(void* ctx, size_t b) noexcept { return static_cast<MipPyramidImpl*>(ctx)->EvictForGovernor(BudgetDomain::GpuVramPool, b); }

    void EvictEntryLocked(TileKey k, TileEntry& e, std::vector<void*>& out_cpu, size_t& out_cpu_b, size_t& out_gpu_b) {
        if (e.state == TileState::CpuReady || e.state == TileState::GpuResident) {
            if (resident_count_ > 0) --resident_count_;
        }
        if (e.state == TileState::GpuResident && e.atlas_slot.valid) {
            evicted_gpu_.push_back(TileEvictionRecord{k, e.atlas_slot, true});
        }
        if (e.cpu_slot) out_cpu.push_back(e.cpu_slot);
        out_cpu_b += e.cpu_bytes;
        out_gpu_b += e.gpu_bytes;
        e.state = TileState::Empty;
        e.atlas_slot = {};
        e.cpu_slot = nullptr;
        e.cpu_bytes = 0;
        e.gpu_bytes = 0;
        e.in_lru = false;
    }

    size_t EvictForGovernor(BudgetDomain domain, size_t bytes_needed) noexcept {
        std::vector<void*> cpu_slots;
        TileCpuReleaseFn rel_fn = nullptr;
        void* rel_ctx = nullptr;
        size_t freed_cpu = 0, freed_gpu = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rel_fn = cpu_release_fn_;
            rel_ctx = cpu_release_ctx_;
            SortLruOldestFirstLocked();
            std::vector<TileKey> kept;
            kept.reserve(lru_keys_.size());
            for (const TileKey& k : lru_keys_) {
                TileEntry* e = layers_[k.level].Find(k.x, k.y);
                if (!e || !e->in_lru) continue;
                const size_t freed_target = (domain == BudgetDomain::CpuTilePool) ? freed_cpu : freed_gpu;
                const bool match = (domain == BudgetDomain::CpuTilePool) ? (e->cpu_bytes > 0) : (e->gpu_bytes > 0);
                if (freed_target < bytes_needed && match) {
                    EvictEntryLocked(k, *e, cpu_slots, freed_cpu, freed_gpu);
                } else {
                    kept.push_back(k);
                }
            }
            lru_keys_ = std::move(kept);
        }
        if (rel_fn) for (void* p : cpu_slots) rel_fn(rel_ctx, p);
        if (governor_) {
            if (domain == BudgetDomain::CpuTilePool && freed_gpu > 0) governor_->Release(BudgetDomain::GpuVramPool, freed_gpu);
            if (domain == BudgetDomain::GpuVramPool && freed_cpu > 0) governor_->Release(BudgetDomain::CpuTilePool, freed_cpu);
        }
        return (domain == BudgetDomain::CpuTilePool) ? freed_cpu : freed_gpu;
    }

    uint8_t SelectBestLodLocked(float current_scale, uint8_t base_min_lod) const noexcept {
        constexpr float kEps = 0.01f;
        uint8_t lod = kMaxLodLevel;
        for (uint8_t lv = 0; lv < kMaxLodLevel; ++lv) {
            const float th = 1.0f / static_cast<float>(1u << (lv + 1u));
            if (current_scale > th + ((active_lod_ == lv) ? -kEps : kEps)) {
                lod = lv;
                break;
            }
        }
        return std::min<uint8_t>(std::min<uint8_t>(lod, base_min_lod), kMaxLodLevel);
    }

    void SortLruOldestFirstLocked() {
        std::sort(lru_keys_.begin(), lru_keys_.end(), [&](const TileKey& a, const TileKey& b) {
            const TileEntry* ea = layers_[a.level].Find(a.x, a.y);
            const TileEntry* eb = layers_[b.level].Find(b.x, b.y);
            const uint64_t ta = ea ? ea->last_used_tick : 0ull;
            const uint64_t tb = eb ? eb->last_used_tick : 0ull;
            return (ta != tb) ? (ta < tb) : (PackTileKey(a) < PackTileKey(b));
        });
    }

    void EnforceNinetyPercentWatermarkLocked(std::vector<void*>& out_cpu, size_t& out_cpu_b, size_t& out_gpu_b) {
        if (resident_count_ < max_resident_tiles_) return;
        const uint32_t target = std::max<uint32_t>(1u, static_cast<uint32_t>(max_resident_tiles_ * 9u / 10u));
        SortLruOldestFirstLocked();
        std::vector<TileKey> kept;
        kept.reserve(lru_keys_.size());
        for (const TileKey& k : lru_keys_) {
            TileEntry* e = layers_[k.level].Find(k.x, k.y);
            if (!e || !e->in_lru) continue;
            if (resident_count_ > target) EvictEntryLocked(k, *e, out_cpu, out_cpu_b, out_gpu_b);
            else kept.push_back(k);
        }
        lru_keys_ = std::move(kept);
    }

    void ReleaseOutsideLock(const std::vector<void*>& cpu_slots, TileCpuReleaseFn rel_fn,
                            void* rel_ctx, size_t cpu_b, size_t gpu_b) noexcept {
        if (rel_fn) for (void* p : cpu_slots) rel_fn(rel_ctx, p);
        if (governor_) {
            if (cpu_b > 0) governor_->Release(BudgetDomain::CpuTilePool, cpu_b);
            if (gpu_b > 0) governor_->Release(BudgetDomain::GpuVramPool, gpu_b);
        }
    }

    mutable std::mutex                         mutex_;
    MemoryBudgetGovernor*                      governor_ = nullptr;
    uint32_t                                   max_resident_tiles_ = kDefaultMaxResidentTiles;
    uint32_t                                   full_w_ = 0;
    uint32_t                                   full_h_ = 0;
    uint64_t                                   generation_id_ = 0;
    float                                      base_preview_ratio_ = 0.0f;
    uint8_t                                    active_lod_ = 0;
    uint64_t                                   tick_ = 0;
    uint32_t                                   resident_count_ = 0;
    TileCpuReleaseFn                           cpu_release_fn_ = nullptr;
    void*                                      cpu_release_ctx_ = nullptr;
    std::array<LayerStorage, kMaxLodLevel + 1> layers_{};
    std::vector<TileKey>                       lru_keys_;
    std::vector<TileEvictionRecord>            evicted_gpu_;
    std::deque<CpuReadyTile>                   cpu_ready_queue_;
};

} // namespace

std::unique_ptr<MipPyramid> CreateMipPyramid(MemoryBudgetGovernor* governor, uint32_t max_resident_tiles) {
    return std::make_unique<MipPyramidImpl>(governor, max_resident_tiles);
}

} // namespace qv::core
