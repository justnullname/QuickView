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
// Minimum %TEMP% volume free space reserve required for Sparse Temp-MMF giant frames.
inline constexpr uint64_t kTitanMmfDiskSafetyReserveBytes = 512ull * kTitanMiB;
// Upper cap for estimated decoder transient workspace when output pixels are file-backed MMF.
inline constexpr uint64_t kTitanMmfDecoderWorkCapBytes = 1600ull * kTitanMiB;
// Pixel count threshold above which 1:1 JPEG tiles route to single-pass Master decode.
inline constexpr uint64_t kTitanGiantJpegMasterPixels = 100'000'000ull;

enum class TitanMemoryProfile : uint8_t {
    LowRam = 0,      // 8 GB hosts or tight AvailPhys (< 2.2 GiB): 1-2 threads + stripe MMF flush, prioritize opening
    BalancedRam = 1, // 16 GB hosts: <=8 threads + stripe MMF flush to keep Peak WS low
    HighRam = 2      // 32/64 GB hosts with abundant free RAM: full threads (<=16) + pure RAM / zero disk flush
};

// Scales real-time OS survival floor to host RAM so 8 GB machines remain usable while 32/64 GB keep wide margins.
inline constexpr uint64_t ComputeTitanSurvivalFloorBytes(uint64_t total_ram_bytes) noexcept {
    constexpr uint64_t kGiB = 1024ull * kTitanMiB;
    if (total_ram_bytes > 0u && total_ram_bytes <= 10ull * kGiB) return 384ull * kTitanMiB;
    if (total_ram_bytes > 0u && total_ram_bytes <= 20ull * kGiB) return 768ull * kTitanMiB;
    return kTitanSurvivalFloorBytes; // 1536 MiB on >20 GiB hosts or unknown
}

inline constexpr bool IsSystemMemorySurvivalOkForHost(uint64_t total_ram_bytes,
                                                      uint64_t avail_phys_bytes,
                                                      uint64_t avail_pagefile_bytes) noexcept {
    const uint64_t floor_bytes = ComputeTitanSurvivalFloorBytes(total_ram_bytes);
    return avail_phys_bytes >= floor_bytes && avail_pagefile_bytes >= 384ull * kTitanMiB;
}

inline constexpr TitanMemoryProfile SelectTitanMemoryProfile(uint64_t full_bytes,
                                                             uint64_t total_ram_bytes,
                                                             uint64_t avail_phys_bytes) noexcept {
    constexpr uint64_t kGiB = 1024ull * kTitanMiB;
    if ((total_ram_bytes >= 24ull * kGiB && avail_phys_bytes >= full_bytes + 3ull * kGiB) ||
        (avail_phys_bytes >= full_bytes + 5ull * kGiB)) {
        return TitanMemoryProfile::HighRam;
    }
    if ((total_ram_bytes > 0u && total_ram_bytes <= 10ull * kGiB) ||
        avail_phys_bytes < 2200ull * kTitanMiB) {
        return TitanMemoryProfile::LowRam;
    }
    return TitanMemoryProfile::BalancedRam;
}

inline constexpr uint8_t SelectTitanJxlThreads(TitanMemoryProfile profile,
                                               uint64_t avail_phys_bytes,
                                               uint32_t hw_threads) noexcept {
    const uint32_t hw = hw_threads ? hw_threads : 4u;
    if (profile == TitanMemoryProfile::HighRam) {
        return static_cast<uint8_t>(std::clamp<uint32_t>(hw, 2u, 16u));
    }
    if (profile == TitanMemoryProfile::LowRam) {
        if (avail_phys_bytes < 1536ull * kTitanMiB) return 1u;
        return static_cast<uint8_t>(std::min<uint32_t>(hw, 2u));
    }
    return static_cast<uint8_t>(std::clamp<uint32_t>(hw, 2u, 8u));
}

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

// File-backed Sparse Temp-MMF Master budget: when %TEMP% has >= full_bytes + 512 MiB free,
// the giant pixel frame is file-backed instead of anonymous RAM, so physical RAM preflight only
// needs to cover transient decoder workspace (capped at 1600 MiB) + 1.5 GiB survival floor.
inline constexpr bool CheckTitanMasterMmfBudget(uint64_t full_bytes,
                                                uint64_t avail_phys_bytes,
                                                uint64_t avail_pagefile_bytes,
                                                uint64_t temp_dir_free_bytes) noexcept {
    if (full_bytes == 0u) return false;
    if (!IsSystemMemorySurvivalOk(avail_phys_bytes)) return false;
    const bool mmf_disk_ok =
        (temp_dir_free_bytes >= full_bytes) &&
        ((temp_dir_free_bytes - full_bytes) >= kTitanMmfDiskSafetyReserveBytes);
    if (mmf_disk_ok) {
        const uint64_t decoder_work = std::min<uint64_t>(full_bytes, kTitanMmfDecoderWorkCapBytes);
        return avail_phys_bytes >= (decoder_work + kTitanSurvivalFloorBytes);
    }
    return CheckTitanMasterMemoryBudget(full_bytes, avail_phys_bytes, avail_pagefile_bytes);
}

// Hardware-adaptive Master budget across 8 GB / 16 GB / 32-64 GB hosts:
// - HighRam (32/64 GB): fast pure-RAM path if pagefile headroom holds.
// - BalancedRam (16 GB) & LowRam (8 GB): stripe-flushed Sparse Temp-MMF keeps output WS ~20 MiB,
//   so preflight verifies host survival floor + %TEMP% disk space + commit headroom for decoder workspace.
inline constexpr bool CheckTitanMasterAdaptiveBudget(uint64_t full_bytes,
                                                     uint64_t total_ram_bytes,
                                                     uint64_t avail_phys_bytes,
                                                     uint64_t avail_pagefile_bytes,
                                                     uint64_t temp_dir_free_bytes) noexcept {
    if (full_bytes == 0u) return false;
    if (!IsSystemMemorySurvivalOkForHost(total_ram_bytes, avail_phys_bytes, avail_pagefile_bytes)) {
        return false;
    }
    const TitanMemoryProfile profile = SelectTitanMemoryProfile(full_bytes, total_ram_bytes, avail_phys_bytes);
    if (profile == TitanMemoryProfile::HighRam) {
        return avail_pagefile_bytes >= (full_bytes + kTitanPagefileHeadroomBytes);
    }
    const bool mmf_disk_ok =
        (temp_dir_free_bytes >= full_bytes) &&
        ((temp_dir_free_bytes - full_bytes) >= kTitanMmfDiskSafetyReserveBytes);
    if (mmf_disk_ok) {
        const uint64_t decoder_work =
            (profile == TitanMemoryProfile::LowRam)
                ? std::min<uint64_t>(full_bytes, 1152ull * kTitanMiB)
                : std::min<uint64_t>(full_bytes, kTitanMmfDecoderWorkCapBytes);
        return avail_pagefile_bytes >= (decoder_work + kTitanPagefileHeadroomBytes);
    }
    const uint64_t floor_bytes = ComputeTitanSurvivalFloorBytes(total_ram_bytes);
    return (avail_phys_bytes >= full_bytes + floor_bytes) &&
           (avail_pagefile_bytes >= full_bytes + kTitanPagefileHeadroomBytes);
}

// Hardware-adaptive preflight for giant-image preview decodes (e.g. 1:8 DC JXL vs 6+ GiB lossless Modular JXL).
inline constexpr bool CheckTitanPreviewAdaptiveBudget(uint64_t est_peak_bytes,
                                                      uint64_t total_ram_bytes,
                                                      uint64_t avail_phys_bytes,
                                                      uint64_t avail_pagefile_bytes) noexcept {
    if (est_peak_bytes == 0u) return false;
    if (!IsSystemMemorySurvivalOkForHost(total_ram_bytes, avail_phys_bytes, avail_pagefile_bytes)) {
        return false;
    }
    const uint64_t floor_bytes = ComputeTitanSurvivalFloorBytes(total_ram_bytes);
    if (avail_pagefile_bytes < est_peak_bytes + kTitanPagefileHeadroomBytes) return false;
    // Allow lightweight previews (< 512 MiB, e.g. JXL 1:8 DC) on 8 GB hosts whenever host survival holds;
    // block multi-GB unstreamable payloads (e.g. 1.75 GB lossless Modular JXL) that would thrash the OS.
    if (est_peak_bytes <= 512ull * kTitanMiB) {
        return avail_phys_bytes >= floor_bytes;
    }
    return avail_phys_bytes >= (est_peak_bytes + floor_bytes);
}

} // namespace qv::core
