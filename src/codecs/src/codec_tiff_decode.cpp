#include "codec_tiff_internal.h"
#include "codec_internal.h"
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

namespace qv::codecs::internal {

namespace {

constexpr uint64_t kMaxOutBytes = 512ull * 1024ull * 1024ull;
constexpr uint64_t kMaxUnitUncompBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kMaxWorkerScratchTotalBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kGiantStripThumbCapBytes = 64ull * 1024ull * 1024ull;
constexpr uint64_t kParallelMinBytes = 1024ull * 1024ull; // 1 MiB threshold for multi-threaded strips/tiles
constexpr size_t   kParallelMinUnits = 8u;

bool DecompressUnit(uint16_t comp, const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept {
    if (comp == 1u) {
        const size_t n = std::min(src_len, dst_len);
        std::memcpy(dst, src, n);
        if (n < dst_len) std::memset(dst + n, 0, dst_len - n);
        return true;
    }
    if (comp == 5u) return TiffDecompressLzw(src, src_len, dst, dst_len);
    if (comp == 32773u) return TiffDecompressPackBits(src, src_len, dst, dst_len);
    if (comp == 8u || comp == 32946u) {
        if (src_len > static_cast<size_t>(std::numeric_limits<uLong>::max()) ||
            dst_len > static_cast<size_t>(std::numeric_limits<uLongf>::max())) {
            return false;
        }
        uLongf out_sz = static_cast<uLongf>(dst_len);
        return uncompress(dst, &out_sz, src, static_cast<uLong>(src_len)) == Z_OK;
    }
    return false;
}

void ConvertRow(const TiffIfd& ifd, bool le, const uint8_t* src, uint8_t* dst, uint32_t width) noexcept {
    TiffConvertRowToBgra(ifd.photometric, ifd.spp, ifd.bps, le,
                         ifd.color_map.empty() ? nullptr : ifd.color_map.data(),
                         ifd.color_map.size(), src, dst, width);
}

uint32_t ComputeWorkerThreads(size_t unit_count, uint64_t total_uncomp_bytes) noexcept {
    if (unit_count < kParallelMinUnits || total_uncomp_bytes < kParallelMinBytes) return 1u;
    const uint32_t hw = std::thread::hardware_concurrency();
    const uint32_t cap = std::clamp<uint32_t>(hw ? hw : 4u, 1u, 8u);
    return std::min<uint32_t>(cap, static_cast<uint32_t>(unit_count));
}

uint32_t ClampWorkersByScratch(uint32_t workers, uint64_t per_worker_scratch_bytes) noexcept {
    if (workers <= 1u || per_worker_scratch_bytes == 0u) return workers;
    const uint64_t max_workers = std::max<uint64_t>(1ull, kMaxWorkerScratchTotalBytes / per_worker_scratch_bytes);
    return static_cast<uint32_t>(std::min<uint64_t>(workers, max_workers));
}

DecodeError ErrorCodeFromInt(int code) noexcept {
    if (code == 1) return DecodeError::Cancelled;
    if (code == 2) return DecodeError::BudgetExceeded;
    return DecodeError::CorruptData;
}

} // namespace

std::expected<qv::core::PixelFrame, DecodeError> DecodeTiffBox(
    std::span<const uint8_t> data, bool le, const TiffIfd& ifd,
    uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
    uint32_t dst_w, uint32_t dst_h, const bool* cancel_flag, bool is_thumb) {
    if (ifd.width == 0u || ifd.height == 0u || src_w == 0u || src_h == 0u) {
        return std::unexpected(DecodeError::CorruptData);
    }
    if (ifd.width > kMaxTiffEdge || ifd.height > kMaxTiffEdge) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    if (dst_w == 0u || dst_h == 0u) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    const uint64_t dst_stride64 = static_cast<uint64_t>(dst_w) * 4ull;
    if (dst_stride64 > kMaxOutBytes / static_cast<uint64_t>(dst_h)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    const uint32_t dst_stride = static_cast<uint32_t>(dst_stride64);
    const uint64_t out_bytes = dst_stride64 * static_cast<uint64_t>(dst_h);
    uint8_t* out_mem = qv::core::AllocFrameBytes(static_cast<size_t>(out_bytes));
    if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);
    std::memset(out_mem, 0, static_cast<size_t>(out_bytes));

    const bool is_tiled = (ifd.tile_w > 0u && ifd.tile_h > 0u);
    const bool exact_1to1 = (src_w == dst_w && src_h == dst_h);
    const size_t src_px_bytes = static_cast<size_t>(ifd.spp) * ((ifd.bps == 16u) ? 2u : 1u);

    auto blit_sub_row = [&](uint32_t gy, uint32_t gx0, const uint8_t* bgra, uint32_t bw) noexcept {
        if (gy < src_y || gy >= src_y + src_h) return;
        const uint32_t dy0 = exact_1to1 ? (gy - src_y) : static_cast<uint32_t>((static_cast<uint64_t>(gy - src_y) * dst_h) / src_h);
        const uint32_t dy1 = exact_1to1 ? (dy0 + 1u) : std::min(dst_h, std::max(dy0 + 1u, static_cast<uint32_t>((static_cast<uint64_t>(gy - src_y + 1u) * dst_h) / src_h)));
        const uint32_t ix0 = std::max(gx0, src_x);
        const uint32_t ix1 = std::min(gx0 + bw, src_x + src_w);
        if (ix0 >= ix1) return;
        if (exact_1to1) {
            std::memcpy(out_mem + static_cast<size_t>(dy0) * dst_stride + static_cast<size_t>(ix0 - src_x) * 4u,
                        bgra + static_cast<size_t>(ix0 - gx0) * 4u, static_cast<size_t>(ix1 - ix0) * 4u);
            return;
        }
        const uint32_t dx0 = static_cast<uint32_t>((static_cast<uint64_t>(ix0 - src_x) * dst_w) / src_w);
        const uint32_t dx1 = std::min(dst_w, static_cast<uint32_t>(((static_cast<uint64_t>(ix1 - src_x) * dst_w) + src_w - 1u) / src_w));
        for (uint32_t dy = dy0; dy < dy1; ++dy) {
            uint8_t* drow = out_mem + static_cast<size_t>(dy) * dst_stride;
            for (uint32_t dx = dx0; dx < dx1; ++dx) {
                const uint32_t gx = src_x + static_cast<uint32_t>((static_cast<uint64_t>(dx) * src_w) / dst_w);
                if (gx >= ix0 && gx < ix1) {
                    std::memcpy(drow + static_cast<size_t>(dx) * 4u, bgra + static_cast<size_t>(gx - gx0) * 4u, 4u);
                }
            }
        }
    };

    if (!is_tiled) {
        const uint32_t rows_per_strip = (ifd.rows_per_strip > 0u) ? ifd.rows_per_strip : ifd.height;
        const size_t strip_row_bytes = static_cast<size_t>(ifd.width) * src_px_bytes;
        const size_t s0 = src_y / rows_per_strip;
        const size_t s1 = std::min(ifd.offsets.size(),
                                   static_cast<size_t>((static_cast<uint64_t>(src_y) + src_h - 1ull) / rows_per_strip) + 1u);
        const size_t strip_count = (s1 > s0) ? (s1 - s0) : 0u;
        const uint64_t total_est_bytes = static_cast<uint64_t>(src_h) * strip_row_bytes;
        const uint64_t strip_cap = (is_thumb && rows_per_strip > 64u && (ifd.compression == 5u || ifd.compression == 32773u))
                                       ? kGiantStripThumbCapBytes : kMaxUnitUncompBytes;
        uint32_t workers = (exact_1to1 && ifd.compression != 1u)
                               ? ComputeWorkerThreads(strip_count, total_est_bytes)
                               : 1u;
        if (workers > 1u) {
            const uint64_t max_strip_rows = std::min<uint64_t>(rows_per_strip, ifd.height);
            const uint64_t est_unit_bytes = std::min<uint64_t>(strip_cap, max_strip_rows * static_cast<uint64_t>(strip_row_bytes));
            const uint64_t per_worker_scratch = est_unit_bytes + static_cast<uint64_t>(ifd.width) * 4ull;
            workers = ClampWorkersByScratch(workers, per_worker_scratch);
        }

        if (workers > 1u) {
            const uint64_t cap = strip_cap;
            std::atomic<size_t> next_s{s0};
            std::atomic<int> err_code{0};

            auto run_strips = [&]() {
                std::vector<uint8_t> local_unit;
                std::vector<uint8_t> local_bgra(static_cast<size_t>(ifd.width) * 4u);
                const size_t chunk = (strip_count >= 256u) ? 16u : 4u;
                for (;;) {
                    if (err_code.load(std::memory_order_acquire) != 0) return;
                    if (IsTiffCancelled(cancel_flag)) {
                        int z = 0; err_code.compare_exchange_strong(z, 1, std::memory_order_acq_rel);
                        return;
                    }
                    const size_t start = next_s.fetch_add(chunk, std::memory_order_relaxed);
                    if (start >= s1) return;
                    const size_t end = std::min(s1, start + chunk);
                    for (size_t s = start; s < end; ++s) {
                        if (err_code.load(std::memory_order_relaxed) != 0) return;
                        if (IsTiffCancelled(cancel_flag)) {
                            int z = 0; err_code.compare_exchange_strong(z, 1, std::memory_order_acq_rel);
                            return;
                        }
                        const uint32_t y0 = static_cast<uint32_t>(s) * rows_per_strip;
                        if (y0 >= ifd.height) continue;
                        const uint32_t rows = std::min(rows_per_strip, ifd.height - y0);
                        const uint64_t need = static_cast<uint64_t>(rows) * strip_row_bytes;
                        const uint64_t off = ifd.offsets[s], cnt = ifd.byte_counts[s];
                        if (off > data.size() || data.size() - off < cnt) {
                            int z = 0; err_code.compare_exchange_strong(z, 3, std::memory_order_acq_rel);
                            return;
                        }
                        if (need > cap) {
                            int z = 0; err_code.compare_exchange_strong(z, 2, std::memory_order_acq_rel);
                            return;
                        }
                        local_unit.resize(static_cast<size_t>(need));
                        if (!DecompressUnit(ifd.compression, data.data() + static_cast<size_t>(off),
                                            static_cast<size_t>(cnt), local_unit.data(), local_unit.size())) {
                            int z = 0; err_code.compare_exchange_strong(z, 3, std::memory_order_acq_rel);
                            return;
                        }
                        for (uint32_t r = 0; r < rows; ++r) {
                            const uint32_t gy = y0 + r;
                            if (gy < src_y || gy >= src_y + src_h) continue;
                            uint8_t* srow = local_unit.data() + static_cast<size_t>(r) * strip_row_bytes;
                            if (ifd.predictor == 2u) TiffApplyHorizontalPredictor(srow, ifd.width, ifd.spp, ifd.bps, le);
                            if (src_x == 0u && src_w == ifd.width) {
                                ConvertRow(ifd, le, srow, out_mem + static_cast<size_t>(gy - src_y) * dst_stride, ifd.width);
                            } else {
                                ConvertRow(ifd, le, srow, local_bgra.data(), ifd.width);
                                blit_sub_row(gy, 0u, local_bgra.data(), ifd.width);
                            }
                        }
                    }
                }
            };

            std::vector<std::thread> pool;
            pool.reserve(workers - 1u);
            for (uint32_t t = 1u; t < workers; ++t) pool.emplace_back(run_strips);
            run_strips();
            for (auto& th : pool) th.join();
            const int ec = err_code.load(std::memory_order_acquire);
            if (ec != 0) {
                qv::core::FreeFrameBytes(nullptr, out_mem);
                return std::unexpected(ErrorCodeFromInt(ec));
            }
        } else {
            std::vector<uint8_t> unit_buf, row_bgra(static_cast<size_t>(ifd.width) * 4u), stream_row_buf;
            for (size_t s = s0; s < s1; ++s) {
                if (IsTiffCancelled(cancel_flag)) { qv::core::FreeFrameBytes(nullptr, out_mem); return std::unexpected(DecodeError::Cancelled); }
                const uint32_t y0 = static_cast<uint32_t>(s) * rows_per_strip;
                if (y0 >= ifd.height) break;
                const uint32_t rows = std::min(rows_per_strip, ifd.height - y0);
                const uint64_t need = static_cast<uint64_t>(rows) * strip_row_bytes;
                const uint64_t off = ifd.offsets[s], cnt = ifd.byte_counts[s];
                if (off > data.size() || data.size() - off < cnt) { qv::core::FreeFrameBytes(nullptr, out_mem); return std::unexpected(DecodeError::CorruptData); }

                if (ifd.compression == 1u && ifd.predictor != 2u) {
                    for (uint32_t r = 0; r < rows; ++r) {
                        const uint32_t gy = y0 + r;
                        if (gy < src_y || gy >= src_y + src_h) continue;
                        if (!exact_1to1 && r > 0u && ((static_cast<uint64_t>(gy - src_y) * dst_h) / src_h ==
                                                      (static_cast<uint64_t>(gy - src_y - 1u) * dst_h) / src_h)) continue;
                        const uint64_t row_off = static_cast<uint64_t>(r) * strip_row_bytes;
                        if (row_off + strip_row_bytes > cnt) break;
                        ConvertRow(ifd, le, data.data() + static_cast<size_t>(off + row_off), row_bgra.data(), ifd.width);
                        blit_sub_row(gy, 0u, row_bgra.data(), ifd.width);
                    }
                    continue;
                }

                if (!is_thumb && (ifd.compression == 8u || ifd.compression == 32946u) && need > kMaxUnitUncompBytes) {
                    z_stream zs{};
                    if (inflateInit(&zs) != Z_OK) { qv::core::FreeFrameBytes(nullptr, out_mem); return std::unexpected(DecodeError::OutOfMemory); }
                    struct ZEnd { z_stream* z; ~ZEnd() { inflateEnd(z); } } zend{&zs};
                    stream_row_buf.resize(strip_row_bytes);
                    uint64_t in_pos = 0;
                    for (uint32_t r = 0; r < rows; ++r) {
                        if (IsTiffCancelled(cancel_flag)) { qv::core::FreeFrameBytes(nullptr, out_mem); return std::unexpected(DecodeError::Cancelled); }
                        size_t filled = 0;
                        while (filled < strip_row_bytes) {
                            if (IsTiffCancelled(cancel_flag)) { qv::core::FreeFrameBytes(nullptr, out_mem); return std::unexpected(DecodeError::Cancelled); }
                            if (zs.avail_in == 0u && in_pos < cnt) {
                                const uint64_t chunk = std::min<uint64_t>(cnt - in_pos, 1024ull * 1024ull);
                                zs.next_in = const_cast<Bytef*>(data.data() + static_cast<size_t>(off + in_pos));
                                zs.avail_in = static_cast<uInt>(chunk);
                                in_pos += chunk;
                            }
                            const uInt prev_avail_in = zs.avail_in;
                            const size_t prev_filled = filled;
                            zs.next_out = stream_row_buf.data() + filled;
                            zs.avail_out = static_cast<uInt>(strip_row_bytes - filled);
                            const int rc = inflate(&zs, Z_NO_FLUSH);
                            filled = strip_row_bytes - zs.avail_out;
                            if (rc == Z_STREAM_END) {
                                if (filled < strip_row_bytes) {
                                    qv::core::FreeFrameBytes(nullptr, out_mem);
                                    return std::unexpected(DecodeError::CorruptData);
                                }
                                break;
                            }
                            if (rc != Z_OK) {
                                qv::core::FreeFrameBytes(nullptr, out_mem);
                                return std::unexpected(DecodeError::CorruptData);
                            }
                            if (zs.avail_in == prev_avail_in && filled == prev_filled) {
                                qv::core::FreeFrameBytes(nullptr, out_mem);
                                return std::unexpected(DecodeError::CorruptData);
                            }
                        }
                        const uint32_t gy = y0 + r;
                        if (gy < src_y || gy >= src_y + src_h) continue;
                        if (!exact_1to1 && r > 0u && ((static_cast<uint64_t>(gy - src_y) * dst_h) / src_h ==
                                                      (static_cast<uint64_t>(gy - src_y - 1u) * dst_h) / src_h)) continue;
                        if (ifd.predictor == 2u) TiffApplyHorizontalPredictor(stream_row_buf.data(), ifd.width, ifd.spp, ifd.bps, le);
                        ConvertRow(ifd, le, stream_row_buf.data(), row_bgra.data(), ifd.width);
                        blit_sub_row(gy, 0u, row_bgra.data(), ifd.width);
                    }
                    continue;
                }

                const uint64_t cap = strip_cap;
                if (need > cap) { qv::core::FreeFrameBytes(nullptr, out_mem); return std::unexpected(DecodeError::BudgetExceeded); }
                unit_buf.resize(static_cast<size_t>(need));
                if (!DecompressUnit(ifd.compression, data.data() + static_cast<size_t>(off), static_cast<size_t>(cnt), unit_buf.data(), unit_buf.size())) {
                    qv::core::FreeFrameBytes(nullptr, out_mem); return std::unexpected(DecodeError::CorruptData);
                }
                for (uint32_t r = 0; r < rows; ++r) {
                    const uint32_t gy = y0 + r;
                    if (gy < src_y || gy >= src_y + src_h) continue;
                    if (!exact_1to1 && r > 0u && ((static_cast<uint64_t>(gy - src_y) * dst_h) / src_h ==
                                                  (static_cast<uint64_t>(gy - src_y - 1u) * dst_h) / src_h)) continue;
                    uint8_t* srow = unit_buf.data() + static_cast<size_t>(r) * strip_row_bytes;
                    if (ifd.predictor == 2u) TiffApplyHorizontalPredictor(srow, ifd.width, ifd.spp, ifd.bps, le);
                    ConvertRow(ifd, le, srow, row_bgra.data(), ifd.width);
                    blit_sub_row(gy, 0u, row_bgra.data(), ifd.width);
                }
            }
        }
    } else {
        if (ifd.tile_w > kMaxTiffEdge || ifd.tile_h > kMaxTiffEdge) {
            qv::core::FreeFrameBytes(nullptr, out_mem);
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        const uint64_t tile_row_bytes64 = static_cast<uint64_t>(ifd.tile_w) * static_cast<uint64_t>(src_px_bytes);
        if (tile_row_bytes64 == 0u || static_cast<uint64_t>(ifd.tile_h) > kMaxUnitUncompBytes / tile_row_bytes64) {
            qv::core::FreeFrameBytes(nullptr, out_mem);
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        const size_t tile_row_bytes = static_cast<size_t>(tile_row_bytes64);
        const uint64_t tile_bytes = tile_row_bytes64 * static_cast<uint64_t>(ifd.tile_h);
        const uint64_t tiles_x = (static_cast<uint64_t>(ifd.width) + static_cast<uint64_t>(ifd.tile_w) - 1ull) /
                                 static_cast<uint64_t>(ifd.tile_w);
        const uint32_t tx0 = src_x / ifd.tile_w;
        const uint32_t tx1 = static_cast<uint32_t>((static_cast<uint64_t>(src_x) + static_cast<uint64_t>(src_w) - 1ull) / ifd.tile_w);
        const uint32_t ty0 = src_y / ifd.tile_h;
        const uint32_t ty1 = static_cast<uint32_t>((static_cast<uint64_t>(src_y) + static_cast<uint64_t>(src_h) - 1ull) / ifd.tile_h);
        const uint32_t nx = tx1 - tx0 + 1u, ny = ty1 - ty0 + 1u;
        const size_t tile_count = static_cast<size_t>(nx) * ny;
        const uint64_t total_tile_bytes = (tile_bytes > 0u && tile_count > std::numeric_limits<uint64_t>::max() / tile_bytes)
                                              ? std::numeric_limits<uint64_t>::max()
                                              : (static_cast<uint64_t>(tile_count) * tile_bytes);
        uint32_t workers = exact_1to1 ? ComputeWorkerThreads(tile_count, total_tile_bytes) : 1u;
        const uint64_t per_worker_scratch = tile_bytes + static_cast<uint64_t>(ifd.tile_w) * 4ull;
        workers = ClampWorkersByScratch(workers, per_worker_scratch);

        std::atomic<size_t> next_ti{0};
        std::atomic<int> err_code{0};
        auto run_tiles = [&]() {
            std::vector<uint8_t> unit_buf(static_cast<size_t>(tile_bytes));
            std::vector<uint8_t> row_bgra(static_cast<size_t>(ifd.tile_w) * 4u);
            for (;;) {
                if (err_code.load(std::memory_order_acquire) != 0) return;
                if (IsTiffCancelled(cancel_flag)) {
                    int z = 0; err_code.compare_exchange_strong(z, 1, std::memory_order_acq_rel);
                    return;
                }
                const size_t idx = next_ti.fetch_add(1u, std::memory_order_relaxed);
                if (idx >= tile_count) return;
                const uint32_t tx_i = tx0 + static_cast<uint32_t>(idx % nx);
                const uint32_t ty_i = ty0 + static_cast<uint32_t>(idx / nx);
                const uint64_t t64 = static_cast<uint64_t>(ty_i) * tiles_x + static_cast<uint64_t>(tx_i);
                if (t64 >= ifd.offsets.size()) continue;
                const size_t t = static_cast<size_t>(t64);
                const uint32_t tx = tx_i * ifd.tile_w, ty = ty_i * ifd.tile_h;
                const uint64_t off = ifd.offsets[t], cnt = ifd.byte_counts[t];
                if (off > data.size() || data.size() - off < cnt) {
                    int z = 0; err_code.compare_exchange_strong(z, 3, std::memory_order_acq_rel);
                    return;
                }
                if (!DecompressUnit(ifd.compression, data.data() + static_cast<size_t>(off),
                                    static_cast<size_t>(cnt), unit_buf.data(), unit_buf.size())) {
                    int z = 0; err_code.compare_exchange_strong(z, 3, std::memory_order_acq_rel);
                    return;
                }
                const uint32_t cw = std::min(ifd.tile_w, ifd.width - tx), ch = std::min(ifd.tile_h, ifd.height - ty);
                for (uint32_t r = 0; r < ch; ++r) {
                    const uint32_t gy = ty + r;
                    if (gy < src_y || gy >= src_y + src_h) continue;
                    if (!exact_1to1 && r > 0u && ((static_cast<uint64_t>(gy - src_y) * dst_h) / src_h ==
                                                  (static_cast<uint64_t>(gy - src_y - 1u) * dst_h) / src_h)) continue;
                    uint8_t* srow = unit_buf.data() + static_cast<size_t>(r) * tile_row_bytes;
                    if (ifd.predictor == 2u) TiffApplyHorizontalPredictor(srow, ifd.tile_w, ifd.spp, ifd.bps, le);
                    ConvertRow(ifd, le, srow, row_bgra.data(), cw);
                    blit_sub_row(gy, tx, row_bgra.data(), cw);
                }
            }
        };

        if (workers > 1u) {
            std::vector<std::thread> pool;
            pool.reserve(workers - 1u);
            for (uint32_t t = 1u; t < workers; ++t) pool.emplace_back(run_tiles);
            run_tiles();
            for (auto& th : pool) th.join();
        } else {
            run_tiles();
        }
        const int ec = err_code.load(std::memory_order_acquire);
        if (ec != 0) {
            qv::core::FreeFrameBytes(nullptr, out_mem);
            return std::unexpected(ErrorCodeFromInt(ec));
        }
    }

    qv::core::PixelFrame frame{};
    frame.width = dst_w; frame.height = dst_h;
    frame.source_width = ifd.width; frame.source_height = ifd.height;
    frame.exif_orientation = (ifd.orientation >= 1u && ifd.orientation <= 8u) ? static_cast<uint8_t>(ifd.orientation) : 1u;
    frame.format = qv::core::PixelFormat::BGRA8;
    frame.planes[0] = {out_mem, dst_w, dst_h, dst_stride};
    frame.free_fn = &qv::core::FreeFrameBytes;
    frame.total_cpu_bytes = static_cast<size_t>(out_bytes);
    frame.color.nominal_bits = 8u;
    frame.color.has_alpha = (ifd.photometric == 2u && ifd.spp >= 4u) ||
                            ((ifd.photometric == 0u || ifd.photometric == 1u) && ifd.spp >= 2u) ||
                            (ifd.photometric == 5u && ifd.spp >= 5u);
    frame.color.is_premultiplied = false;
    if (ifd.photometric != 5u && !ifd.icc_profile.empty()) {
        (void)AttachValidatedIcc(ifd.icc_profile, frame);
    }
    return frame;
}

} // namespace qv::codecs::internal
