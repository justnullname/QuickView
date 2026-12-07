#pragma once
#include <cstdint>
#include <span>

namespace qv::core {

inline constexpr uint32_t kTileSizePx = 512;
inline constexpr uint8_t  kMaxLodLevel = 8; // 1:1 (LOD 0) .. 1:256 (LOD 8)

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

class MipPyramid {
public:
    virtual ~MipPyramid() = default;
    virtual void Reset(uint32_t full_w, uint32_t full_h, uint64_t generation_id) = 0;
    virtual uint8_t SelectBestLod(float current_scale, uint8_t base_min_lod) const noexcept = 0;
    virtual uint32_t PlanVisibleRequests(const ViewportRectNorm& vp,
                                         std::span<TileRequest> out_requests) = 0;
    virtual void MarkTileDecoding(TileKey key, uint64_t gen_id) noexcept = 0;
    virtual void MarkTileCancelSafe(TileKey key, uint64_t gen_id) noexcept = 0;
    virtual void MarkTileCpuReady(TileKey key, uint64_t gen_id, void* cpu_slot) noexcept = 0;
    virtual void MarkTileGpuResident(TileKey key, uint64_t gen_id, TileAtlasSlot slot) noexcept = 0;
    virtual TileAtlasSlot ResolveWithFallback(TileKey key, uint8_t* out_resolved_lod) const noexcept = 0;
};

} // namespace qv::core
