#include "codec_internal.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace qv::codecs::internal {

// Pure stack-allocated TIFF LZW decoder (4096-entry dictionary, cycle/loop guarded).
bool TiffDecompressLzw(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept {
    if (!src || !dst || src_len == 0u || dst_len == 0u) return false;

    uint16_t prefix[4096];
    uint8_t character[4096];
    uint8_t stack[4096];

    uint16_t next_code = 258u;
    uint32_t code_size = 9u;
    auto reset_dict = [&]() noexcept {
        for (uint16_t i = 0; i < 256u; ++i) {
            prefix[i] = 65535u;
            character[i] = static_cast<uint8_t>(i);
        }
        next_code = 258u;
        code_size = 9u;
    };
    reset_dict();

    size_t src_idx = 0;
    size_t dst_idx = 0;
    uint64_t bit_buf = 0;
    uint32_t bit_cnt = 0;

    auto read_code = [&]() noexcept -> int32_t {
        while (bit_cnt < code_size) {
            if (src_idx >= src_len) return -1;
            bit_buf = (bit_buf << 8) | src[src_idx++];
            bit_cnt += 8u;
        }
        const uint32_t shift = bit_cnt - code_size;
        const uint32_t mask = (1u << code_size) - 1u;
        const uint32_t code = static_cast<uint32_t>((bit_buf >> shift) & mask);
        bit_cnt = shift;
        return static_cast<int32_t>(code);
    };

    int32_t old_code = -1;
    uint8_t first_char = 0;

    while (dst_idx < dst_len) {
        const int32_t code = read_code();
        if (code < 0 || code == 257) break;

        if (code == 256) {
            reset_dict();
            old_code = -1;
            continue;
        }

        if (old_code == -1) {
            if (code >= 256) return false;
            dst[dst_idx++] = static_cast<uint8_t>(code);
            first_char = static_cast<uint8_t>(code);
            old_code = code;
            continue;
        }

        if (code < static_cast<int32_t>(next_code)) {
            uint32_t stack_idx = 0;
            int32_t curr = code;
            uint32_t iter = 0;
            while (curr >= 258) {
                if (curr >= 4096 || ++iter > 4096u || stack_idx >= 4096u) return false;
                stack[stack_idx++] = character[curr];
                curr = prefix[curr];
            }
            stack[stack_idx++] = static_cast<uint8_t>(curr);
            first_char = static_cast<uint8_t>(curr);

            if (dst_idx + stack_idx > dst_len) return false;
            while (stack_idx > 0u) {
                dst[dst_idx++] = stack[--stack_idx];
            }

            if (next_code < 4096u) {
                prefix[next_code] = static_cast<uint16_t>(old_code);
                character[next_code] = first_char;
                ++next_code;
                if (next_code == 511u && code_size < 12u) code_size = 10u;
                else if (next_code == 1023u && code_size < 12u) code_size = 11u;
                else if (next_code == 2047u && code_size < 12u) code_size = 12u;
            }
            old_code = code;
        } else if (code == static_cast<int32_t>(next_code)) {
            uint32_t stack_idx = 0;
            int32_t curr = old_code;
            uint32_t iter = 0;
            while (curr >= 258) {
                if (curr >= 4096 || ++iter > 4096u || stack_idx >= 4096u) return false;
                stack[stack_idx++] = character[curr];
                curr = prefix[curr];
            }
            stack[stack_idx++] = static_cast<uint8_t>(curr);
            first_char = static_cast<uint8_t>(curr);

            if (dst_idx + stack_idx + 1u > dst_len) return false;
            while (stack_idx > 0u) {
                dst[dst_idx++] = stack[--stack_idx];
            }
            dst[dst_idx++] = first_char;

            if (next_code < 4096u) {
                prefix[next_code] = static_cast<uint16_t>(old_code);
                character[next_code] = first_char;
                ++next_code;
                if (next_code == 511u && code_size < 12u) code_size = 10u;
                else if (next_code == 1023u && code_size < 12u) code_size = 11u;
                else if (next_code == 2047u && code_size < 12u) code_size = 12u;
            }
            old_code = code;
        } else {
            return false;
        }
    }
    return dst_idx > 0u;
}

bool TiffDecompressPackBits(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept {
    size_t si = 0;
    size_t di = 0;
    while (si < src_len && di < dst_len) {
        const int8_t n = static_cast<int8_t>(src[si++]);
        if (n >= 0) {
            const size_t cnt = static_cast<size_t>(n) + 1u;
            if (si + cnt > src_len || di + cnt > dst_len) return false;
            std::memcpy(dst + di, src + si, cnt);
            si += cnt;
            di += cnt;
        } else if (n != -128) {
            const size_t cnt = static_cast<size_t>(-static_cast<int>(n)) + 1u;
            if (si >= src_len || di + cnt > dst_len) return false;
            std::memset(dst + di, src[si++], cnt);
            di += cnt;
        }
    }
    return di == dst_len;
}

void TiffApplyHorizontalPredictor(uint8_t* row, uint32_t width, uint32_t spp, uint16_t bps, bool little_endian) noexcept {
    if (width <= 1u || spp == 0u) return;
    if (bps == 8u) {
        const size_t bytes = static_cast<size_t>(width) * spp;
        for (size_t i = spp; i < bytes; ++i) {
            row[i] = static_cast<uint8_t>(row[i] + row[i - spp]);
        }
    } else if (bps == 16u) {
        auto rd16 = [little_endian](const uint8_t* p) noexcept -> uint16_t {
            return little_endian
                ? static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8))
                : static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
        };
        auto wr16 = [little_endian](uint8_t* p, uint16_t v) noexcept {
            if (little_endian) {
                p[0] = static_cast<uint8_t>(v & 0xFFu);
                p[1] = static_cast<uint8_t>(v >> 8);
            } else {
                p[0] = static_cast<uint8_t>(v >> 8);
                p[1] = static_cast<uint8_t>(v & 0xFFu);
            }
        };
        const size_t total = static_cast<size_t>(width) * spp;
        for (size_t i = spp; i < total; ++i) {
            const uint16_t prev = rd16(row + (i - spp) * 2u);
            const uint16_t cur = rd16(row + i * 2u);
            wr16(row + i * 2u, static_cast<uint16_t>(cur + prev));
        }
    }
}

void TiffConvertCmyk8ToBgra(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t spp) noexcept {
    for (uint32_t x = 0; x < width; ++x) {
        const uint8_t* p = src + static_cast<size_t>(x) * spp;
        const uint32_t c = p[0];
        const uint32_t m = p[1];
        const uint32_t y = p[2];
        const uint32_t k = p[3];
        const uint32_t inv_k = 255u - k;
        const uint8_t r = static_cast<uint8_t>(((255u - c) * inv_k + 127u) / 255u);
        const uint8_t g = static_cast<uint8_t>(((255u - m) * inv_k + 127u) / 255u);
        const uint8_t b = static_cast<uint8_t>(((255u - y) * inv_k + 127u) / 255u);
        dst[x * 4u + 0u] = b;
        dst[x * 4u + 1u] = g;
        dst[x * 4u + 2u] = r;
        dst[x * 4u + 3u] = (spp >= 5u) ? p[4] : 255u;
    }
}

void TiffConvertRowToBgra(uint16_t photometric, uint16_t spp, uint16_t bps, bool le,
                          const uint16_t* color_map, size_t color_map_size,
                          const uint8_t* src, uint8_t* dst, uint32_t width) noexcept {
    const bool is16 = (bps == 16u);
    auto rd8 = [is16, le](const uint8_t* p, size_t ch) noexcept -> uint8_t {
        if (!is16) return p[ch];
        return le ? p[ch * 2u + 1u] : p[ch * 2u];
    };
    if (photometric == 5u && spp >= 4u) {
        if (!is16) {
            TiffConvertCmyk8ToBgra(src, dst, width, spp);
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                const uint8_t* p = src + static_cast<size_t>(x) * spp * 2u;
                const uint32_t c = rd8(p, 0), m = rd8(p, 1), y = rd8(p, 2), k = rd8(p, 3), ik = 255u - k;
                dst[x * 4u + 0u] = static_cast<uint8_t>(((255u - y) * ik + 127u) / 255u);
                dst[x * 4u + 1u] = static_cast<uint8_t>(((255u - m) * ik + 127u) / 255u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(((255u - c) * ik + 127u) / 255u);
                dst[x * 4u + 3u] = (spp >= 5u) ? rd8(p, 4) : 255u;
            }
        }
        return;
    }
    if (photometric == 3u && !is16 && color_map && color_map_size >= 768u) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t idx = src[x];
            dst[x * 4u + 2u] = static_cast<uint8_t>(color_map[idx] >> 8);
            dst[x * 4u + 1u] = static_cast<uint8_t>(color_map[256u + idx] >> 8);
            dst[x * 4u + 0u] = static_cast<uint8_t>(color_map[512u + idx] >> 8);
            dst[x * 4u + 3u] = 255u;
        }
        return;
    }
    const size_t stride_px = static_cast<size_t>(spp) * (is16 ? 2u : 1u);
    if (photometric == 0u || photometric == 1u) {
        const bool inv = (photometric == 0u);
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* p = src + static_cast<size_t>(x) * stride_px;
            uint8_t g = rd8(p, 0);
            if (inv) g = static_cast<uint8_t>(255u - g);
            dst[x * 4u + 0u] = g; dst[x * 4u + 1u] = g; dst[x * 4u + 2u] = g;
            dst[x * 4u + 3u] = (spp >= 2u) ? rd8(p, 1) : 255u;
        }
        return;
    }
    for (uint32_t x = 0; x < width; ++x) {
        const uint8_t* p = src + static_cast<size_t>(x) * stride_px;
        dst[x * 4u + 2u] = rd8(p, 0);
        dst[x * 4u + 1u] = (spp >= 2u) ? rd8(p, 1) : rd8(p, 0);
        dst[x * 4u + 0u] = (spp >= 3u) ? rd8(p, 2) : rd8(p, 0);
        dst[x * 4u + 3u] = (spp >= 4u) ? rd8(p, 3) : 255u;
    }
}

} // namespace qv::codecs::internal
