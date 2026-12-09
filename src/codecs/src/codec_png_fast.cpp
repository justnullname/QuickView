#include "codec_internal.h"
#include "qv_codecs/color_math.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace qv::codecs::internal {

namespace {

constexpr uint32_t kMaxFastPngEdge = 65536u;
constexpr uint64_t kMaxFastPngPixels = 256ull * 1024ull * 1024ull;
constexpr uint64_t kMaxGiantPngPixels = 1024ull * 1024ull * 1024ull;
constexpr uint32_t kPipelineMinHeight = 256u;
constexpr uint64_t kPipelineMinRawBytes = 16ull * 1024ull * 1024ull;
constexpr uint32_t kPipelineBatchRows = 256u;

inline bool IsPngCancelled(const bool* flag) noexcept {
    return flag && std::atomic_ref<const bool>(*flag).load(std::memory_order_acquire);
}

inline bool IsPngMemoryOk(const DecodeRequest& req) noexcept {
    return !req.memory_guard_fn || req.memory_guard_fn(req.memory_guard_ctx);
}

uint32_t ReadU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

bool IsValidZlibHeader2(uint8_t cmf, uint8_t flg) noexcept {
    const uint8_t cm = cmf & 0x0Fu;
    const uint8_t cinfo = (cmf >> 4) & 0x0Fu;
    const bool fdict = (flg & 0x20u) != 0u;
    const uint32_t check = (static_cast<uint32_t>(cmf) << 8) | static_cast<uint32_t>(flg);
    return (cm == 8u) && (cinfo <= 7u) && !fdict && ((check % 31u) == 0u);
}

struct IdatSlice {
    const uint8_t* ptr = nullptr;
    size_t         len = 0;
};

struct PngHeaderInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t  bit_depth = 0;
    uint8_t  color_type = 0;
    uint8_t  interlace = 0;
    bool     has_trns = false;
    bool     has_actl = false;
    bool     is_hdr_cicp = false;
};

bool ParsePngStructure(std::span<const uint8_t> data, PngHeaderInfo& out_hdr,
                       std::vector<IdatSlice>& out_idats) {
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (data.size() < 33u || std::memcmp(data.data(), kSig, 8) != 0) return false;
    if (std::memcmp(data.data() + 12, "IHDR", 4) != 0) return false;

    out_hdr.width = ReadU32BE(data.data() + 16);
    out_hdr.height = ReadU32BE(data.data() + 20);
    out_hdr.bit_depth = data[24];
    out_hdr.color_type = data[25];
    out_hdr.interlace = data[28];

    size_t pos = 8u;
    while (pos + 12u <= data.size()) {
        const uint32_t len = ReadU32BE(data.data() + pos);
        const uint8_t* type = data.data() + pos + 4u;
        const size_t payload_off = pos + 8u;
        if (len > data.size() - payload_off || payload_off + len + 4u > data.size()) break;

        if (std::memcmp(type, "IDAT", 4) == 0) {
            if (len > 0u) {
                out_idats.push_back(IdatSlice{data.data() + payload_off, len});
            }
        } else if (std::memcmp(type, "tRNS", 4) == 0) {
            out_hdr.has_trns = true;
        } else if (std::memcmp(type, "acTL", 4) == 0) {
            out_hdr.has_actl = true;
        } else if (std::memcmp(type, "cICP", 4) == 0 && len == 4u) {
            const uint8_t transfer = data[payload_off + 1u];
            const uint8_t matrix = data[payload_off + 2u];
            if (matrix == 0u && (transfer == 16u || transfer == 18u)) {
                out_hdr.is_hdr_cicp = true;
            }
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos = payload_off + len + 4u;
    }
    return !out_idats.empty();
}

void ConvertRowToBgra8(const uint8_t* src, uint8_t* dst, uint32_t w,
                       uint8_t bit_depth, uint8_t color_type) noexcept {
    if (bit_depth == 8u) {
        if (color_type == 2u) {
            simd::ConvertRgb24ToBgraRow(src, dst, w);
        } else if (color_type == 6u) {
            simd::SwizzleRgbaToBgraRow(src, dst, w);
        } else if (color_type == 0u) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t g = src[x];
                dst[x * 4u + 0u] = g;
                dst[x * 4u + 1u] = g;
                dst[x * 4u + 2u] = g;
                dst[x * 4u + 3u] = 255u;
            }
        } else if (color_type == 4u) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t g = src[x * 2u + 0u];
                const uint8_t a = src[x * 2u + 1u];
                dst[x * 4u + 0u] = g;
                dst[x * 4u + 1u] = g;
                dst[x * 4u + 2u] = g;
                dst[x * 4u + 3u] = a;
            }
        }
    } else { // bit_depth == 16
        if (color_type == 2u) {
            simd::ConvertRgb16ToBgraRow(src, dst, w, false);
        } else if (color_type == 6u) {
            simd::ConvertRgba16ToBgraRow(src, dst, w, false);
        } else if (color_type == 0u) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t g = src[x * 2u];
                dst[x * 4u + 0u] = g;
                dst[x * 4u + 1u] = g;
                dst[x * 4u + 2u] = g;
                dst[x * 4u + 3u] = 255u;
            }
        } else if (color_type == 4u) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t g = src[x * 4u];
                const uint8_t a = src[x * 4u + 2u];
                dst[x * 4u + 0u] = g;
                dst[x * 4u + 1u] = g;
                dst[x * 4u + 2u] = g;
                dst[x * 4u + 3u] = a;
            }
        }
    }
}

void ConvertRow16ToRgba16U(const uint8_t* src, uint8_t* dst, uint32_t w, uint8_t color_type) noexcept {
    auto* out16 = reinterpret_cast<uint16_t*>(dst);
    auto read_be16 = [](const uint8_t* p) noexcept -> uint16_t {
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
    };
    if (color_type == 2u) {
        simd::ConvertRgb16BeToRgba16URow(src, out16, w);
    } else if (color_type == 6u) {
        simd::ConvertRgba16BeToRgba16URow(src, out16, w);
    } else if (color_type == 0u) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint16_t g = read_be16(src + static_cast<size_t>(x) * 2u);
            out16[x * 4u + 0u] = g;
            out16[x * 4u + 1u] = g;
            out16[x * 4u + 2u] = g;
            out16[x * 4u + 3u] = 65535u;
        }
    } else if (color_type == 4u) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint16_t g = read_be16(src + static_cast<size_t>(x) * 4u);
            const uint16_t a = read_be16(src + static_cast<size_t>(x) * 4u + 2u);
            out16[x * 4u + 0u] = g;
            out16[x * 4u + 1u] = g;
            out16[x * 4u + 2u] = g;
            out16[x * 4u + 3u] = a;
        }
    }
}

struct ZlibFeedCursor {
    std::span<const IdatSlice> idats;
    size_t idx = 0;
    size_t off = 0;

    bool SkipTwoBytesAndValidate() noexcept {
        uint8_t hdr[2]{};
        size_t got = 0;
        while (got < 2u && idx < idats.size()) {
            const size_t avail = idats[idx].len - off;
            const size_t take = std::min(avail, 2u - got);
            std::memcpy(hdr + got, idats[idx].ptr + off, take);
            got += take;
            off += take;
            if (off == idats[idx].len) {
                ++idx;
                off = 0;
            }
        }
        return (got == 2u) && IsValidZlibHeader2(hdr[0], hdr[1]);
    }

    bool Refill(z_stream& zs) noexcept {
        while (idx < idats.size() && off >= idats[idx].len) {
            ++idx;
            off = 0;
        }
        if (idx >= idats.size()) return false;
        const size_t rem = idats[idx].len - off;
        const size_t chunk = std::min<size_t>(rem, 0x40000000u);
        zs.next_in = const_cast<Bytef*>(idats[idx].ptr + off);
        zs.avail_in = static_cast<uInt>(chunk);
        off += chunk;
        return true;
    }
};

} // namespace

void ParsePngColorChunks(std::span<const uint8_t> data, qv::core::PixelFrame& frame) {
    if (data.size() < 33u) return;
    size_t pos = 8u;
    bool has_cicp = false;
    bool has_iccp = false;

    while (pos + 12u <= data.size()) {
        const uint32_t len = ReadU32BE(data.data() + pos);
        const uint8_t* type = data.data() + pos + 4u;
        const size_t payload_off = pos + 8u;
        if (len > data.size() - payload_off || payload_off + len + 4u > data.size()) break;

        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0) break;

        if (std::memcmp(type, "cICP", 4) == 0 && len == 4u) {
            const uint8_t primaries = data[payload_off + 0];
            const uint8_t transfer = data[payload_off + 1];
            const uint8_t matrix = data[payload_off + 2];
            if (matrix == 0u) {
                has_cicp = true;
                if (primaries == 1u) frame.color.primaries = qv::core::ColorPrimaries::SRGB;
                else if (primaries == 9u) frame.color.primaries = qv::core::ColorPrimaries::Rec2020;
                else if (primaries == 12u) frame.color.primaries = qv::core::ColorPrimaries::DisplayP3;

                if (transfer == 1u) frame.color.transfer = qv::core::TransferFn::Rec709;
                else if (transfer == 8u) frame.color.transfer = qv::core::TransferFn::Linear;
                else if (transfer == 13u) frame.color.transfer = qv::core::TransferFn::SRGB;
                else if (transfer == 16u) frame.color.transfer = qv::core::TransferFn::PQ;
                else if (transfer == 18u) frame.color.transfer = qv::core::TransferFn::HLG;
            }
        } else if (std::memcmp(type, "iCCP", 4) == 0 && len > 2u && !has_iccp) {
            const uint8_t* p = data.data() + payload_off;
            size_t nul = 0;
            while (nul < len && p[nul] != 0u) ++nul;
            if (nul + 2u < len && p[nul + 1] == 0u) {
                const uint8_t* comp = p + nul + 2u;
                const size_t comp_len = len - (nul + 2u);
                z_stream zs{};
                if (inflateInit(&zs) == Z_OK) {
                    zs.next_in = const_cast<Bytef*>(comp);
                    zs.avail_in = static_cast<uInt>(comp_len);
                    std::vector<uint8_t> out;
                    uint8_t tmp[4096];
                    int zrc = Z_OK;
                    while (zrc == Z_OK && out.size() < kMaxIccBytes) {
                        zs.next_out = tmp;
                        zs.avail_out = sizeof(tmp);
                        zrc = inflate(&zs, Z_NO_FLUSH);
                        const size_t produced = sizeof(tmp) - zs.avail_out;
                        if (out.size() + produced > kMaxIccBytes) {
                            out.clear();
                            break;
                        }
                        out.insert(out.end(), tmp, tmp + produced);
                    }
                    inflateEnd(&zs);
                    if (zrc == Z_STREAM_END && AttachValidatedIcc(out, frame)) {
                        has_iccp = true;
                        if (!has_cicp) {
                            // ICC-embedded 'cicp' tag (e.g. PQ/HLG Rec.2020 PNG exports).
                            (void)TryParseIccCicp(out.data(), out.size(),
                                                  &frame.color.primaries, &frame.color.transfer);
                        }
                    }
                }
            }
        } else if (std::memcmp(type, "cLLi", 4) == 0 && len == 8u) {
            // Content light level in 0.0001 cd/m2 units.
            frame.color.max_cll_nits = static_cast<float>(ReadU32BE(data.data() + payload_off)) / 10000.0f;
            frame.color.max_fall_nits = static_cast<float>(ReadU32BE(data.data() + payload_off + 4u)) / 10000.0f;
        } else if (std::memcmp(type, "mDCv", 4) == 0 && len == 24u) {
            // Mastering display max luminance (0.0001 cd/m2) as peak hint when cLLi is absent.
            if (frame.color.max_cll_nits <= 0.0f) {
                const float mdl = static_cast<float>(ReadU32BE(data.data() + payload_off + 16u)) / 10000.0f;
                if (mdl > 0.0f) frame.color.max_cll_nits = mdl;
            }
        } else if (std::memcmp(type, "sRGB", 4) == 0 && len == 1u && !has_cicp && !has_iccp) {
            frame.color.primaries = qv::core::ColorPrimaries::SRGB;
            frame.color.transfer = qv::core::TransferFn::SRGB;
        }
        pos = payload_off + len + 4u;
    }
}

std::expected<qv::core::PixelFrame, DecodeError> TryDecodePngFastSimd(
    std::span<const uint8_t> data,
    const DecodeRequest& req) {
    if (IsPngCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);

    PngHeaderInfo hdr{};
    std::vector<IdatSlice> idats;
    if (!ParsePngStructure(data, hdr, idats)) return std::unexpected(DecodeError::Declined);

    // Only accelerate static, non-interlaced 8/16-bit Gray/RGB/GA/RGBA without tRNS key.
    if (hdr.interlace != 0u || hdr.has_trns || hdr.has_actl) {
        return std::unexpected(DecodeError::Declined);
    }
    if (hdr.bit_depth != 8u && hdr.bit_depth != 16u) {
        return std::unexpected(DecodeError::Declined);
    }
    uint32_t channels = 0u;
    if (hdr.color_type == 0u) channels = 1u;
    else if (hdr.color_type == 2u) channels = 3u;
    else if (hdr.color_type == 4u) channels = 2u;
    else if (hdr.color_type == 6u) channels = 4u;
    else return std::unexpected(DecodeError::Declined);

    if (hdr.width == 0u || hdr.height == 0u || hdr.width > kMaxFastPngEdge || hdr.height > kMaxFastPngEdge) {
        return std::unexpected(DecodeError::Declined);
    }
    const uint64_t pixels = static_cast<uint64_t>(hdr.width) * static_cast<uint64_t>(hdr.height);
    const uint64_t max_px = req.allow_giant_master ? kMaxGiantPngPixels : kMaxFastPngPixels;
    if (pixels > max_px) return std::unexpected(DecodeError::Declined);
    if (!IsPngMemoryOk(req)) return std::unexpected(DecodeError::BudgetExceeded);

    // Preserve 16-bit precision for HDR (PQ/HLG cICP) when prefer_hdr_fp16 is requested.
    const bool keep_16bit = (hdr.bit_depth == 16u) && hdr.is_hdr_cicp && req.prefer_hdr_fp16;
    const uint32_t out_bpp = keep_16bit ? 8u : 4u;
    if (req.is_thumbnail && ExceedsThumbnailBudget(hdr.width, hdr.height, out_bpp)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }

    ZlibFeedCursor cursor{idats, 0, 0};
    if (!cursor.SkipTwoBytesAndValidate()) {
        return std::unexpected(DecodeError::Declined);
    }

    const uint32_t bpp = channels * (hdr.bit_depth == 16u ? 2u : 1u);
    const size_t row_bytes = static_cast<size_t>(hdr.width) * bpp;
    const size_t scanline_bytes = row_bytes + 1u;

    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK) return std::unexpected(DecodeError::Declined);
    struct ZGuard {
        z_stream* s;
        ~ZGuard() { inflateEnd(s); }
    } zguard{&zs};

    const uint32_t dst_stride = hdr.width * out_bpp;
    const size_t out_bytes = static_cast<size_t>(dst_stride) * static_cast<size_t>(hdr.height);
    uint8_t* out_mem = qv::core::AllocFrameBytes(out_bytes);
    if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);

    auto convert_row = [&](const uint8_t* unfiltered, uint32_t y) noexcept {
        uint8_t* dst = out_mem + static_cast<size_t>(y) * dst_stride;
        if (keep_16bit) {
            ConvertRow16ToRgba16U(unfiltered, dst, hdr.width, hdr.color_type);
        } else {
            ConvertRowToBgra8(unfiltered, dst, hdr.width, hdr.bit_depth, hdr.color_type);
        }
    };

    const uint64_t total_raw_bytes = static_cast<uint64_t>(scanline_bytes) * hdr.height;
    const bool use_pipeline = (hdr.height >= kPipelineMinHeight) && (total_raw_bytes >= kPipelineMinRawBytes);

    bool ok = true;
    bool cancelled = false;
    bool budget_tripped = false;

    if (!use_pipeline) {
        std::vector<uint8_t> prev_row(row_bytes, 0u);
        std::vector<uint8_t> curr_scan(scanline_bytes, 0u);
        for (uint32_t y = 0; y < hdr.height; ++y) {
            if ((y & 63u) == 0u) {
                if (IsPngCancelled(req.cancel_flag)) {
                    cancelled = true;
                    ok = false;
                    break;
                }
                if ((y & 255u) == 0u && !IsPngMemoryOk(req)) {
                    budget_tripped = true;
                    ok = false;
                    break;
                }
            }
            size_t filled = 0;
            while (filled < scanline_bytes) {
                if (zs.avail_in == 0u && !cursor.Refill(zs)) {
                    ok = false;
                    break;
                }
                zs.next_out = curr_scan.data() + filled;
                zs.avail_out = static_cast<uInt>(scanline_bytes - filled);
                const int rc = inflate(&zs, Z_NO_FLUSH);
                filled = scanline_bytes - zs.avail_out;
                if (rc == Z_STREAM_END) {
                    if (filled < scanline_bytes) ok = false;
                    break;
                }
                if (rc != Z_OK && rc != Z_BUF_ERROR) {
                    ok = false;
                    break;
                }
            }
            if (!ok || curr_scan[0] > 4u) {
                ok = false;
                break;
            }
            uint8_t* row_px = curr_scan.data() + 1u;
            simd::PngUnfilterRow(curr_scan[0], row_px, (y > 0u) ? prev_row.data() : nullptr, row_bytes, bpp);
            convert_row(row_px, y);
            std::memcpy(prev_row.data(), row_px, row_bytes);
        }
    } else {
        // Two-slot batch producer-consumer pipeline: main thread inflates, worker unfilters+converts.
        struct BatchSlot {
            std::vector<uint8_t> raw;
            uint32_t start_y = 0;
            uint32_t row_count = 0;
            bool     ready = false;
        };
        BatchSlot slots[2];
        slots[0].raw.resize(static_cast<size_t>(kPipelineBatchRows) * scanline_bytes);
        slots[1].raw.resize(static_cast<size_t>(kPipelineBatchRows) * scanline_bytes);

        std::mutex mtx;
        std::condition_variable cv_prod;
        std::condition_variable cv_cons;
        bool producer_done = false;
        std::atomic<bool> abort_flag{false};

        std::thread consumer([&]() {
            std::vector<uint8_t> prev_row(row_bytes, 0u);
            uint32_t idx = 0;
            for (;;) {
                uint32_t sy = 0;
                uint32_t rc = 0;
                {
                    std::unique_lock<std::mutex> lk(mtx);
                    cv_cons.wait(lk, [&]() {
                        return slots[idx].ready || producer_done || abort_flag.load(std::memory_order_relaxed);
                    });
                    if (abort_flag.load(std::memory_order_relaxed)) break;
                    if (!slots[idx].ready) {
                        if (producer_done) break;
                        continue;
                    }
                    sy = slots[idx].start_y;
                    rc = slots[idx].row_count;
                }

                uint8_t* base = slots[idx].raw.data();
                const uint8_t* prev_ptr = (sy > 0u) ? prev_row.data() : nullptr;
                for (uint32_t r = 0; r < rc; ++r) {
                    uint8_t* scan = base + static_cast<size_t>(r) * scanline_bytes;
                    if (scan[0] > 4u) {
                        abort_flag.store(true, std::memory_order_relaxed);
                        break;
                    }
                    uint8_t* row_px = scan + 1u;
                    simd::PngUnfilterRow(scan[0], row_px, prev_ptr, row_bytes, bpp);
                    convert_row(row_px, sy + r);
                    prev_ptr = row_px;
                }
                if (rc > 0u && !abort_flag.load(std::memory_order_relaxed)) {
                    std::memcpy(prev_row.data(), prev_ptr, row_bytes);
                }

                {
                    std::lock_guard<std::mutex> lk(mtx);
                    slots[idx].ready = false;
                }
                cv_prod.notify_one();
                idx ^= 1u;
            }
        });

        uint32_t slot_idx = 0;
        uint32_t y = 0;
        uint32_t batch_seq = 0;
        while (y < hdr.height && ok && !abort_flag.load(std::memory_order_relaxed)) {
            if (IsPngCancelled(req.cancel_flag)) {
                cancelled = true;
                ok = false;
                break;
            }
            if ((batch_seq & 3u) == 0u && !IsPngMemoryOk(req)) {
                budget_tripped = true;
                ok = false;
                break;
            }
            ++batch_seq;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv_prod.wait(lk, [&]() {
                    return !slots[slot_idx].ready || abort_flag.load(std::memory_order_relaxed);
                });
            }
            if (abort_flag.load(std::memory_order_relaxed)) {
                ok = false;
                break;
            }

            const uint32_t batch_rows = std::min(kPipelineBatchRows, hdr.height - y);
            const size_t need_bytes = static_cast<size_t>(batch_rows) * scanline_bytes;
            size_t filled = 0;
            while (filled < need_bytes) {
                if (zs.avail_in == 0u && !cursor.Refill(zs)) {
                    ok = false;
                    break;
                }
                zs.next_out = slots[slot_idx].raw.data() + filled;
                zs.avail_out = static_cast<uInt>(need_bytes - filled);
                const int rc = inflate(&zs, Z_NO_FLUSH);
                filled = need_bytes - zs.avail_out;
                if (rc == Z_STREAM_END) {
                    if (filled < need_bytes) ok = false;
                    break;
                }
                if (rc != Z_OK && rc != Z_BUF_ERROR) {
                    ok = false;
                    break;
                }
            }
            if (!ok) break;

            {
                std::lock_guard<std::mutex> lk(mtx);
                slots[slot_idx].start_y = y;
                slots[slot_idx].row_count = batch_rows;
                slots[slot_idx].ready = true;
            }
            cv_cons.notify_one();
            y += batch_rows;
            slot_idx ^= 1u;
        }

        if (!ok) {
            abort_flag.store(true, std::memory_order_relaxed);
        }
        {
            std::lock_guard<std::mutex> lk(mtx);
            producer_done = true;
        }
        cv_cons.notify_one();
        cv_prod.notify_one();
        consumer.join();
        if (abort_flag.load(std::memory_order_relaxed)) ok = false;
    }

    if (!ok) {
        qv::core::FreeFrameBytes(nullptr, out_mem);
        if (cancelled) return std::unexpected(DecodeError::Cancelled);
        if (budget_tripped) return std::unexpected(DecodeError::BudgetExceeded);
        return std::unexpected(DecodeError::Declined);
    }

    qv::core::PixelFrame frame{};
    frame.width = hdr.width;
    frame.height = hdr.height;
    frame.source_width = hdr.width;
    frame.source_height = hdr.height;
    frame.format = keep_16bit ? qv::core::PixelFormat::RGBA16U : qv::core::PixelFormat::BGRA8;
    frame.planes[0].ptr = out_mem;
    frame.planes[0].width = hdr.width;
    frame.planes[0].height = hdr.height;
    frame.planes[0].stride = dst_stride;
    frame.free_fn = &qv::core::FreeFrameBytes;
    frame.total_cpu_bytes = out_bytes;
    frame.color.nominal_bits = keep_16bit ? 16u : 8u;
    frame.color.has_alpha = (hdr.color_type == 4u || hdr.color_type == 6u);
    frame.color.is_premultiplied = false;
    ParsePngColorChunks(data, frame);
    return frame;
}

} // namespace qv::codecs::internal
