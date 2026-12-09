#pragma once
#include <algorithm>
#include <cstdint>

namespace qv::core {

inline constexpr uint64_t kTitanMiB = 1024ull * 1024ull;
// Elastic giant-image budget must leave at least 2.5 GiB physical RAM free for OS & taskbar.
inline constexpr uint64_t kTitanSystemReserveBytes = 2560ull * kTitanMiB;
// Real-time survival circuit-breaker: abort decode immediately if avail phys drops below 1.5 GiB.
inline constexpr uint64_t kTitanSurvivalFloorBytes = 1536ull * kTitanMiB;
// Minimum pagefile headroom required alongside physical RAM check.
inline constexpr uint64_t kTitanPagefileHeadroomBytes = 512ull * kTitanMiB;
// Pixel count threshold above which 1:1 JPEG tiles route to single-pass Master decode.
inline constexpr uint64_t kTitanGiantJpegMasterPixels = 100'000'000ull;

// Matches ViewerTitanBridge::TitanTier numeric values (1=Tier1, 2=Tier2, 3=Tier3).
inline constexpr float TitanTriggerScaleMultiplier(uint8_t tier) noexcept {
    if (tier == 1u || tier == 2u) return 0.80f;
    if (tier == 3u) return 0.90f;
    return 1.05f;
}

inline constexpr bool ShouldTriggerTitanTiles(float view_scale, float base_ratio, uint8_t tier) noexcept {
    if (base_ratio <= 0.0f) return false;
    return view_scale > (base_ratio * TitanTriggerScaleMultiplier(tier));
}

inline constexpr bool ShouldUseJpegMasterForLod(uint64_t logical_pixels, uint8_t lod, bool is_progressive) noexcept {
    return is_progressive || (logical_pixels > kTitanGiantJpegMasterPixels && lod == 0u);
}

// Dynamic concurrency limit for Tier 2 (TurboJPEG) coarse-LOD tiles based on (pixels * 6 + 50 MiB).
inline constexpr uint32_t ComputeTier2JpegConcurrency(uint32_t lod_w,
                                                      uint32_t lod_h,
                                                      uint64_t avail_phys_bytes,
                                                      uint32_t hw_threads) noexcept {
    const uint64_t lod_px = static_cast<uint64_t>(lod_w) * static_cast<uint64_t>(lod_h);
    const uint64_t per_job_bytes = lod_px * 6ull + 50ull * kTitanMiB;
    const uint32_t hw_cap = std::clamp<uint32_t>(hw_threads ? hw_threads : 4u, 1u, 8u);
    if (avail_phys_bytes <= kTitanSystemReserveBytes || per_job_bytes == 0u) return 1u;
    const uint64_t elastic_budget = avail_phys_bytes - kTitanSystemReserveBytes;
    const uint64_t by_mem = elastic_budget / per_job_bytes;
    uint32_t limit = static_cast<uint32_t>(std::clamp<uint64_t>(by_mem, 1ull, static_cast<uint64_t>(hw_cap)));
    // Prevent excessive parallel Huffman re-scans on very large coarse LODs (> 25MP).
    if (lod_px > 25'000'000ull && limit > 4u) limit = 4u;
    return limit;
}

inline constexpr bool IsSystemMemorySurvivalOk(uint64_t avail_phys_bytes) noexcept {
    return avail_phys_bytes >= kTitanSurvivalFloorBytes;
}

inline constexpr bool CheckTitanMasterMemoryBudget(uint64_t estimated_peak_bytes,
                                                   uint64_t avail_phys_bytes,
                                                   uint64_t avail_pagefile_bytes) noexcept {
    if (estimated_peak_bytes == 0u) return false;
    if (!IsSystemMemorySurvivalOk(avail_phys_bytes)) return false;
    if (avail_phys_bytes < estimated_peak_bytes + kTitanSystemReserveBytes) return false;
    if (avail_pagefile_bytes < estimated_peak_bytes + kTitanPagefileHeadroomBytes) return false;
    return true;
}

} // namespace qv::core
