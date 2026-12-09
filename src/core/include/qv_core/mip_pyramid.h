#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace qv::core {

class MemoryBudgetGovernor;

inline constexpr uint32_t kTileSizePx = 512;
inline constexpr uint8_t  kMaxLodLevel = 8; // 1:1 (LOD 0) .. 1:256 (LOD 8)
inline constexpr size_t   kTileBytesDefault = static_cast<size_t>(kTileSizePx) * kTileSizePx * 4u; // 1 MiB
inline constexpr int32_t  kPrefetchRingPenalty = -100000000; // -1e8 penalty for off-screen prefetch ring

struct TileKey {
    uint32_t x : 14;
    uint32_t y : 14;
    uint32_t level : 4;

    bool operator==(const TileKey& o) const noexcept {
        return x == o.x && y == o.y && level == o.level;
    }
    TileKey Parent() const noexcept {
        return TileKey{
            static_cast<uint32_t>(x >> 1),
            static_cast<uint32_t>(y >> 1),
            static_cast<uint32_t>(level + 1)
        };
    }
};

enum class TileState : uint8_t {
    Empty = 0,
    Queued,
    Decoding,
    CpuReady,
    GpuResident
};

struct TileAtlasSlot {
    uint16_t atlas_slice = 0;
    uint16_t tile_x = 0;
    uint16_t tile_y = 0;
    bool     valid = false;
};

struct TileRequest {
    TileKey  key{};
    int32_t  priority_score = 0; // Spiral center distance; prefetch ring gets -100,000,000
    uint64_t generation_id = 0;
};

struct ViewportRectNorm {
    float left = 0.0f;
    float top = 0.0f;
    float right = 1.0f;
    float bottom = 1.0f;
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    float vel_x = 0.0f;
    float vel_y = 0.0f;
};

struct TileEvictionRecord {
    TileKey       key{};
    TileAtlasSlot atlas_slot{};
    bool          was_gpu_resident = false;
};

struct CpuReadyTile {
    TileKey  key{};
    uint64_t generation_id = 0;
    void*    cpu_slot = nullptr;
    size_t   cpu_bytes = kTileBytesDefault;
};

struct ResidentTileSnapshot {
    TileKey       key{};
    TileAtlasSlot slot{};
};

struct VisibleTileStats {
    uint32_t total_visible = 0;
    uint32_t resident_visible = 0;
    uint32_t empty_visible = 0;
    uint8_t  active_lod = 0;
};

using TileCpuReleaseFn = void (*)(void* ctx, void* cpu_slot);

class MipPyramid {
public:
    virtual ~MipPyramid() = default;
    virtual void Reset(uint32_t full_w, uint32_t full_h, uint64_t generation_id) = 0;
    virtual void SetBasePreviewRatio(float base_preview_ratio) noexcept = 0;
    virtual void SetCpuTileReleaseCallback(TileCpuReleaseFn fn, void* ctx) noexcept = 0;
    virtual uint8_t SelectBestLod(float current_scale, uint8_t base_min_lod) const noexcept = 0;
    virtual uint32_t PlanVisibleRequests(const ViewportRectNorm& vp,
                                         std::span<TileRequest> out_requests) = 0;
    // Monotonic transition: never downgrades GpuResident/CpuReady back to Empty on cancel.
    virtual void MarkTileDecoding(TileKey key, uint64_t gen_id) noexcept = 0;
    virtual void MarkTileCancelSafe(TileKey key, uint64_t gen_id) noexcept = 0;
    virtual void MarkTileCpuReady(TileKey key, uint64_t gen_id, void* cpu_slot) noexcept = 0;
    virtual void MarkTileGpuResident(TileKey key, uint64_t gen_id, TileAtlasSlot slot) noexcept = 0;
    virtual TileAtlasSlot ResolveWithFallback(TileKey key, uint8_t* out_resolved_lod) const noexcept = 0;
    virtual TileState GetTileState(TileKey key) const noexcept = 0;
    virtual uint32_t ResetQueuedForLod(uint8_t lod) noexcept = 0;
    virtual uint32_t ResetAllPending() noexcept = 0;
    virtual uint32_t PopEvictedGpuTiles(std::span<TileEvictionRecord> out_records) noexcept = 0;
    virtual uint32_t PopCpuReadyTiles(std::span<CpuReadyTile> out_tiles) noexcept = 0;
    virtual void RequeueCpuReadyTile(const CpuReadyTile& tile) noexcept = 0;
    virtual uint32_t ResidentTileCount() const noexcept = 0;
    virtual uint64_t CurrentGeneration() const noexcept = 0;
    virtual void SetMaxResidentTiles(uint32_t max_tiles) noexcept = 0;
    virtual uint32_t MaxResidentTiles() const noexcept = 0;
    virtual void SnapshotGpuResidentTiles(std::vector<ResidentTileSnapshot>& out_tiles) const = 0;
    virtual VisibleTileStats QueryVisibleTileStats(const ViewportRectNorm& vp) const noexcept = 0;
};

std::unique_ptr<MipPyramid> CreateMipPyramid(
    MemoryBudgetGovernor* governor = nullptr,
    uint32_t max_resident_tiles = 0);

} // namespace qv::core
