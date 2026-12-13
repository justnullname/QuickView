#pragma once
#include "qv_codecs/archive_vfs.h"
#include "qv_codecs/decoder.h"
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <vector>

namespace qv::codecs::internal {

inline constexpr uint64_t kThumbBudgetBytes = 256ull * 1024ull * 1024ull;
inline constexpr uint32_t kThumbMaxEdge = 32768u;
inline constexpr uint64_t kStandardFrameBudgetBytes = 512ull * 1024ull * 1024ull;
inline constexpr uint64_t kGiantFrameBudgetBytes = 4ull * 1024ull * 1024ull * 1024ull;
inline constexpr uint64_t kAnimCanvasBudgetBytes = 256ull * 1024ull * 1024ull;
inline constexpr uint64_t kGainMapBudgetBytes = 64ull * 1024ull * 1024ull;
inline constexpr uint64_t kMaxInMemorySourceBytes = 512ull * 1024ull * 1024ull;
inline constexpr uint32_t kMaxJxlAxis = 262144u;
inline constexpr size_t   kMaxIccBytes = 4u * 1024u * 1024u;

inline uint64_t Fnv1a64(std::span<const uint8_t> data) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : data) {
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
}

// Audit 02 #1: Unified thumbnail pixel budget fuse (256 MiB / 64MP@4Bpp / 32MP@8Bpp / 32768px edge).
inline bool ExceedsThumbnailBudget(uint32_t w, uint32_t h, uint32_t bytes_per_pixel) noexcept {
    if (w == 0u || h == 0u || bytes_per_pixel == 0u) return true;
    if (w > kThumbMaxEdge || h > kThumbMaxEdge) return true;
    const uint64_t stride = static_cast<uint64_t>(w) * static_cast<uint64_t>(bytes_per_pixel);
    if (stride > std::numeric_limits<uint32_t>::max()) return true;
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    const uint64_t total = pixels * static_cast<uint64_t>(bytes_per_pixel);
    return total > kThumbBudgetBytes;
}

// Unified pre-allocation frame budget policy across all built-in decoders.
inline bool ExceedsFrameBudget(uint32_t w, uint32_t h, uint32_t bpp, const DecodeRequest& req) noexcept {
    if (w == 0u || h == 0u || bpp == 0u) return true;
    if (req.is_thumbnail) {
        return ExceedsThumbnailBudget(w, h, bpp);
    }
    const uint64_t stride = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpp);
    if (stride > std::numeric_limits<uint32_t>::max()) return true;
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    const uint64_t max_bytes = req.allow_giant_master ? kGiantFrameBudgetBytes : kStandardFrameBudgetBytes;
    if (pixels > std::numeric_limits<uint64_t>::max() / static_cast<uint64_t>(bpp)) return true;
    if (pixels * static_cast<uint64_t>(bpp) > max_bytes) return true;
    if (req.allow_giant_master && req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) {
        return true;
    }
    return false;
}

// Unified region-decode source axis and destination buffer budget check (BGRA8 output).
inline bool ExceedsRegionBudget(uint32_t src_w, uint32_t src_h,
                                uint32_t dst_w, uint32_t dst_h,
                                uint32_t max_src_axis) noexcept {
    if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) return true;
    if (max_src_axis > 0u && (src_w > max_src_axis || src_h > max_src_axis)) return true;
    const uint64_t dst_stride = static_cast<uint64_t>(dst_w) * 4ull;
    if (dst_stride > std::numeric_limits<uint32_t>::max()) return true;
    const uint64_t dst_pixels = static_cast<uint64_t>(dst_w) * static_cast<uint64_t>(dst_h);
    return (dst_pixels > kStandardFrameBudgetBytes / 4ull);
}

// Overflow-safe GainMap pixel buffer budget check (64-bit stride check + 64 MiB cap).
inline bool ExceedsGainMapBudget(uint32_t w, uint32_t h, uint8_t channels) noexcept {
    if (w == 0u || h == 0u || channels == 0u) return true;
    const uint64_t ch = static_cast<uint64_t>(channels);
    const uint64_t stride = static_cast<uint64_t>(w) * ch;
    if (stride > std::numeric_limits<uint32_t>::max()) return true;
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (pixels > std::numeric_limits<uint64_t>::max() / ch) return true;
    return (pixels * ch) > kGainMapBudgetBytes;
}

// Animated decoder canvas budget check (BGRA8, 256 MiB cap).
inline bool ExceedsAnimCanvasBudget(uint32_t w, uint32_t h) noexcept {
    if (w == 0u || h == 0u) return true;
    const uint64_t stride = static_cast<uint64_t>(w) * 4ull;
    if (stride > std::numeric_limits<uint32_t>::max()) return true;
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    return (pixels > kAnimCanvasBudgetBytes / 4ull);
}

// RAR5 dictionary window size ceiling check (128 MiB cap).
inline bool ValidateRarWindowSize(uint64_t win_size) noexcept {
    return win_size <= kMaxRarWinSizeBytes;
}

// Audit 02 #10: Strict ICC validation (min 128 bytes, 'acsp' at offset 36, tag table in bounds).
inline bool ValidateIccProfile(std::span<const uint8_t> icc) noexcept {
    if (icc.size() < 128u || icc.size() > kMaxIccBytes) return false;
    if (icc[36] != 'a' || icc[37] != 'c' || icc[38] != 's' || icc[39] != 'p') return false;
    if (icc.size() >= 132u) {
        const uint32_t ntags =
            (static_cast<uint32_t>(icc[128]) << 24) |
            (static_cast<uint32_t>(icc[129]) << 16) |
            (static_cast<uint32_t>(icc[130]) << 8) |
            static_cast<uint32_t>(icc[131]);
        if (ntags > 1024u) return false;
        const uint64_t table_end = 132ull + static_cast<uint64_t>(ntags) * 12ull;
        if (table_end > icc.size()) return false;
        for (uint32_t i = 0; i < ntags; ++i) {
            const size_t off = 132u + static_cast<size_t>(i) * 12u;
            const uint32_t tag_off =
                (static_cast<uint32_t>(icc[off + 4]) << 24) |
                (static_cast<uint32_t>(icc[off + 5]) << 16) |
                (static_cast<uint32_t>(icc[off + 6]) << 8) |
                static_cast<uint32_t>(icc[off + 7]);
            const uint32_t tag_sz =
                (static_cast<uint32_t>(icc[off + 8]) << 24) |
                (static_cast<uint32_t>(icc[off + 9]) << 16) |
                (static_cast<uint32_t>(icc[off + 10]) << 8) |
                static_cast<uint32_t>(icc[off + 11]);
            if (static_cast<uint64_t>(tag_off) + static_cast<uint64_t>(tag_sz) > icc.size()) {
                return false;
            }
        }
    }
    return true;
}

inline bool AttachValidatedIcc(std::span<const uint8_t> icc, qv::core::PixelFrame& frame) noexcept {
    if (!ValidateIccProfile(icc)) return false;
    auto* buf = qv::core::AllocFrameBytes(icc.size());
    if (!buf) return false;
    for (size_t i = 0; i < icc.size(); ++i) buf[i] = icc[i];
    if (frame.owned_icc_buf && frame.free_fn) {
        frame.free_fn(frame.alloc_ctx, frame.owned_icc_buf);
    }
    frame.owned_icc_buf = buf;
    frame.color.icc_bytes = buf;
    frame.color.icc_size = static_cast<uint32_t>(icc.size());
    frame.color.icc_hash64 = Fnv1a64(std::span<const uint8_t>(buf, icc.size()));
    return true;
}

inline bool LoadSourceBytesBounded(qv::core::IByteSource& src,
                                   uint64_t max_bytes,
                                   std::span<const uint8_t>& out_view,
                                   std::vector<uint8_t>& owned) {
    if (src.IsMapped()) {
        out_view = src.MappedView();
        return !out_view.empty() && out_view.size() <= max_bytes;
    }
    const uint64_t sz = src.Size();
    if (sz == 0u || sz > max_bytes) return false;
    owned.resize(static_cast<size_t>(sz));
    size_t off = 0;
    while (off < owned.size()) {
        const size_t rd = src.ReadAt(off, std::span<uint8_t>(owned.data() + off, owned.size() - off));
        if (rd == 0u) break;
        off += rd;
    }
    owned.resize(off);
    out_view = owned;
    return !out_view.empty();
}

// Fast SIMD PNG decoder (zlib raw inflate + Highway unfilter/convert + 2-thread pipeline).
// Returns DecodeError::Declined when the PNG should fall back to Wuffs.
std::expected<qv::core::PixelFrame, DecodeError> TryDecodePngFastSimd(
    std::span<const uint8_t> data,
    const DecodeRequest& req);

// Parses PNG ancillary color chunks (cICP > iCCP > sRGB) into frame.color.
void ParsePngColorChunks(std::span<const uint8_t> data, qv::core::PixelFrame& frame);

} // namespace qv::codecs::internal
