#pragma once
#include "qv_codecs/decoder.h"
#include <atomic>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace qv::codecs::internal {

inline constexpr uint32_t kMaxTiffEdge = 262144u;

inline bool IsTiffCancelled(const bool* flag) noexcept {
    return flag && std::atomic_ref<bool>(*const_cast<bool*>(flag)).load(std::memory_order_acquire);
}

struct TiffIfd {
    uint32_t width = 0;
    uint32_t height = 0;
    uint16_t bps = 8;
    uint16_t compression = 1;
    uint16_t photometric = 2;
    uint16_t orientation = 1;
    uint16_t spp = 1;
    uint32_t rows_per_strip = 0;
    uint16_t planar_config = 1;
    uint16_t predictor = 1;
    uint16_t sample_format = 1;
    uint32_t tile_w = 0;
    uint32_t tile_h = 0;
    std::vector<uint64_t> offsets;
    std::vector<uint64_t> byte_counts;
    std::vector<uint16_t> color_map;
    std::span<const uint8_t> icc_profile;
};

bool TiffDecompressLzw(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept;
bool TiffDecompressPackBits(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept;
void TiffApplyHorizontalPredictor(uint8_t* row, uint32_t width, uint32_t spp, uint16_t bps, bool little_endian) noexcept;
void TiffConvertRowToBgra(uint16_t photometric, uint16_t spp, uint16_t bps, bool le,
                          const uint16_t* color_map, size_t color_map_size,
                          const uint8_t* src, uint8_t* dst, uint32_t width) noexcept;

std::expected<qv::core::PixelFrame, DecodeError> DecodeTiffBox(
    std::span<const uint8_t> data, bool le, const TiffIfd& ifd,
    uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
    uint32_t dst_w, uint32_t dst_h, const bool* cancel_flag, bool is_thumb);

} // namespace qv::codecs::internal
