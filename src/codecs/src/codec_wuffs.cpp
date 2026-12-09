#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_codecs/preview_extractor.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#endif

#include "wuffs_config.h"
#include "wuffs-v0.4.c"

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace qv::codecs {

namespace {

constexpr uint64_t kPngStreamMaxFileBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kPngStreamMainMaxFileBytes = 8192ull * 1024ull * 1024ull;
constexpr uint32_t kPngStreamMaxEdge = 250000u;
constexpr uint64_t kPngStreamMaxRawBytes = 512ull * 1024ull * 1024ull;
constexpr size_t   kStreamChunkBytes = 256u * 1024u;

uint32_t ReadU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

bool LoadAllBytes(qv::core::IByteSource& src, std::span<const uint8_t>& out_view, std::vector<uint8_t>& owned) {
    if (src.IsMapped()) {
        out_view = src.MappedView();
        return !out_view.empty();
    }
    const uint64_t sz = src.Size();
    if (sz == 0 || sz > 512ull * 1024ull * 1024ull) return false;
    owned.resize(static_cast<size_t>(sz));
    size_t off = 0;
    while (off < owned.size()) {
        const size_t rd = src.ReadAt(off, std::span<uint8_t>(owned.data() + off, owned.size() - off));
        if (rd == 0) break;
        off += rd;
    }
    owned.resize(off);
    out_view = owned;
    return !out_view.empty();
}

inline bool IsCancelled(const bool* flag) noexcept {
    return flag && std::atomic_ref<const bool>(*flag).load(std::memory_order_acquire);
}

template <typename DecoderT>
std::expected<qv::core::PixelFrame, DecodeError> DecodeSingleWithWuffs(
    DecoderT& dec,
    std::span<const uint8_t> data,
    const DecodeRequest& req) {
    const bool* cancel_flag = req.cancel_flag;
    if (IsCancelled(cancel_flag)) return std::unexpected(DecodeError::Cancelled);
    if (req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }

    wuffs_base__io_buffer src_buf = wuffs_base__ptr_u8__reader(
        const_cast<uint8_t*>(data.data()), data.size(), true);
    wuffs_base__image_config img_cfg{};
    wuffs_base__status st = dec.decode_image_config(&img_cfg, &src_buf);
    if (!wuffs_base__status__is_ok(&st)) {
        return std::unexpected(DecodeError::CorruptData);
    }

    const uint32_t w = wuffs_base__pixel_config__width(&img_cfg.pixcfg);
    const uint32_t h = wuffs_base__pixel_config__height(&img_cfg.pixcfg);
    if (w == 0u || h == 0u || w > 65536u || h > 65536u) {
        return std::unexpected(DecodeError::CorruptData);
    }

    const bool is_opaque =
        img_cfg.pixcfg.pixel_format().transparency() == WUFFS_BASE__PIXEL_ALPHA_TRANSPARENCY__OPAQUE;

    // Enforce Straight Alpha BGRA8 output (zero premultiplication).
    wuffs_base__pixel_config__set(
        &img_cfg.pixcfg,
        WUFFS_BASE__PIXEL_FORMAT__BGRA_NONPREMUL,
        WUFFS_BASE__PIXEL_SUBSAMPLING__NONE,
        w, h);

    const uint64_t workbuf_len = dec.workbuf_len().max_incl;
    if (!req.allow_giant_master && workbuf_len > 256ull * 1024ull * 1024ull) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    if (req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    const size_t wb_size = static_cast<size_t>(workbuf_len);
    uint8_t* wb_ptr = (wb_size > 0u) ? qv::core::AllocFrameBytes(wb_size) : nullptr;
    if (wb_size > 0u && !wb_ptr) return std::unexpected(DecodeError::OutOfMemory);
    struct WbGuard { uint8_t* p; ~WbGuard() { qv::core::FreeFrameBytes(nullptr, p); } } wb_guard{wb_ptr};

    const uint32_t stride = w * 4u;
    const size_t pixel_bytes = static_cast<size_t>(stride) * static_cast<size_t>(h);
    auto* mem = qv::core::AllocFrameBytes(pixel_bytes);
    if (!mem) return std::unexpected(DecodeError::OutOfMemory);
    std::memset(mem, 0, pixel_bytes);

    wuffs_base__pixel_buffer pb{};
    st = wuffs_base__pixel_buffer__set_from_slice(
        &pb, &img_cfg.pixcfg, wuffs_base__make_slice_u8(mem, pixel_bytes));
    if (!wuffs_base__status__is_ok(&st)) {
        qv::core::FreeFrameBytes(nullptr, mem);
        return std::unexpected(DecodeError::CorruptData);
    }

    wuffs_base__frame_config fc{};
    st = dec.decode_frame_config(&fc, &src_buf);
    if (!wuffs_base__status__is_ok(&st)) {
        qv::core::FreeFrameBytes(nullptr, mem);
        return std::unexpected(DecodeError::CorruptData);
    }

    // Feed decode_frame in 1 MiB chunks so giant PNGs abort within < 50 ms on atomic cancel.
    constexpr size_t kChunk = 1024u * 1024u;
    const size_t total_len = data.size();
    if (total_len > kChunk && src_buf.meta.ri < total_len) {
        size_t feed_end = std::min(total_len, src_buf.meta.ri + kChunk);
        src_buf.meta.wi = feed_end;
        src_buf.meta.closed = (feed_end >= total_len);
        uint32_t chunk_iter = 0;
        for (;;) {
            if (IsCancelled(cancel_flag)) {
                qv::core::FreeFrameBytes(nullptr, mem);
                return std::unexpected(DecodeError::Cancelled);
            }
            if ((chunk_iter++ & 15u) == 0u && req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) {
                qv::core::FreeFrameBytes(nullptr, mem);
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            st = dec.decode_frame(
                &pb, &src_buf, WUFFS_BASE__PIXEL_BLEND__SRC,
                wuffs_base__make_slice_u8(wb_ptr, wb_size), nullptr);
            if (wuffs_base__status__is_ok(&st)) break;
            if (st.repr == wuffs_base__suspension__short_read && !src_buf.meta.closed) {
                feed_end = std::min(total_len, src_buf.meta.wi + kChunk);
                src_buf.meta.wi = feed_end;
                src_buf.meta.closed = (feed_end >= total_len);
                continue;
            }
            qv::core::FreeFrameBytes(nullptr, mem);
            return std::unexpected(DecodeError::CorruptData);
        }
    } else {
        st = dec.decode_frame(
            &pb, &src_buf, WUFFS_BASE__PIXEL_BLEND__SRC,
            wuffs_base__make_slice_u8(wb_ptr, wb_size), nullptr);
        if (!wuffs_base__status__is_ok(&st)) {
            qv::core::FreeFrameBytes(nullptr, mem);
            return std::unexpected(DecodeError::CorruptData);
        }
    }

    qv::core::PixelFrame frame{};
    frame.width = w;
    frame.height = h;
    frame.source_width = w;
    frame.source_height = h;
    frame.format = qv::core::PixelFormat::BGRA8;
    frame.planes[0].ptr = mem;
    frame.planes[0].width = w;
    frame.planes[0].height = h;
    frame.planes[0].stride = stride;
    frame.free_fn = &qv::core::FreeFrameBytes;
    frame.total_cpu_bytes = pixel_bytes;
    frame.color.nominal_bits = 8;
    frame.color.has_alpha = !is_opaque;
    frame.color.is_premultiplied = false;
    return frame;
}

void ExtractPngPixelBgra(const uint8_t* row, uint32_t x, uint8_t bit_depth, uint8_t color_type,
                         const std::vector<uint8_t>& plte, const std::vector<uint8_t>& trns,
                         uint8_t out_bgra[4]) noexcept {
    const size_t bpc = (bit_depth == 16u) ? 2u : 1u;
    if (color_type == 2u) {
        const size_t b = static_cast<size_t>(x) * 3u * bpc;
        out_bgra[2] = row[b]; out_bgra[1] = row[b + bpc]; out_bgra[0] = row[b + 2u * bpc]; out_bgra[3] = 255u;
    } else if (color_type == 6u) {
        const size_t b = static_cast<size_t>(x) * 4u * bpc;
        out_bgra[2] = row[b]; out_bgra[1] = row[b + bpc]; out_bgra[0] = row[b + 2u * bpc]; out_bgra[3] = row[b + 3u * bpc];
    } else if (color_type == 0u) {
        const uint8_t g = row[static_cast<size_t>(x) * bpc];
        out_bgra[0] = out_bgra[1] = out_bgra[2] = g; out_bgra[3] = 255u;
    } else if (color_type == 4u) {
        const size_t b = static_cast<size_t>(x) * 2u * bpc;
        out_bgra[0] = out_bgra[1] = out_bgra[2] = row[b]; out_bgra[3] = row[b + bpc];
    } else if (color_type == 3u && bit_depth == 8u) {
        const uint8_t idx = row[x];
        if (static_cast<size_t>(idx) * 3u + 2u < plte.size()) {
            out_bgra[2] = plte[idx * 3u]; out_bgra[1] = plte[idx * 3u + 1u]; out_bgra[0] = plte[idx * 3u + 2u];
        } else {
            out_bgra[0] = out_bgra[1] = out_bgra[2] = 0u;
        }
        out_bgra[3] = (idx < trns.size()) ? trns[idx] : 255u;
    } else {
        out_bgra[0] = out_bgra[1] = out_bgra[2] = 0u; out_bgra[3] = 255u;
    }
}

std::expected<qv::core::PixelFrame, DecodeError> DecodePngStreamingImpl(
    qv::core::IByteSource& src,
    uint32_t target_max_edge,
    const bool* cancel_flag,
    bool enforce_thumb_budget);

class WuffsDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "Wuffs"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        const FormatKind kind = DetectFormat(src, ext_utf8);
        if (kind != FormatKind::Png && kind != FormatKind::Gif && kind != FormatKind::Bmp) {
            return false;
        }
        const FastHeaderProbe fast = ProbeImageHeaderFast(src, ext_utf8);
        out_info = ProbeInfo{};
        out_info.format = kind;
        out_info.format_name = FormatKindName(kind);
        out_info.width = fast.width;
        out_info.height = fast.height;
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (IsCancelled(req.cancel_flag)) {
            return std::unexpected(DecodeError::Cancelled);
        }

        const FormatKind kind = DetectFormat(src, "");
        if (kind != FormatKind::Png && kind != FormatKind::Gif && kind != FormatKind::Bmp) {
            return std::unexpected(DecodeError::UnsupportedFormat);
        }

        // Giant or downsampled PNG: stream directly with O(row_width) memory for preview/downsampled requests.
        // Full-resolution Master builds (target_max_edge == 0 && !fast_first_frame_preview) bypass streaming downsample.
        if (kind == FormatKind::Png && !req.is_thumbnail) {
            uint8_t ihdr[33]{};
            if (src.ReadAt(0, ihdr) >= 33u && std::memcmp(ihdr + 12, "IHDR", 4) == 0) {
                const uint32_t pw = ReadU32BE(ihdr + 16);
                const uint32_t ph = ReadU32BE(ihdr + 20);
                const uint64_t px = static_cast<uint64_t>(pw) * ph;
                const bool giant = (pw > 16384u || ph > 16384u || px > 100'000'000ull);
                const bool want_ds = (req.target_max_edge > 0u && (pw > req.target_max_edge || ph > req.target_max_edge)) ||
                                     (giant && req.fast_first_frame_preview);
                if (want_ds) {
                    const uint32_t cap = req.target_max_edge > 0u ? req.target_max_edge : 4096u;
                    auto streamed = DecodePngStreamingImpl(src, cap, req.cancel_flag, false);
                    if (streamed.has_value() || streamed.error() == DecodeError::Cancelled) {
                        return streamed;
                    }
                    if (giant) return streamed;
                }
            }
        }

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned_bytes;
        if (!LoadAllBytes(src, data, owned_bytes)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        if (kind == FormatKind::Png) {
            auto fast = internal::TryDecodePngFastSimd(data, req);
            if (fast.has_value() ||
                fast.error() == DecodeError::Cancelled ||
                fast.error() == DecodeError::BudgetExceeded) {
                return fast;
            }
            auto dec = wuffs_png__decoder::alloc();
            if (!dec) return std::unexpected(DecodeError::OutOfMemory);
            dec->set_quirk(WUFFS_BASE__QUIRK_IGNORE_CHECKSUM, 1);
            auto res = DecodeSingleWithWuffs(*dec, data, req);
            if (res.has_value()) {
                internal::ParsePngColorChunks(data, *res);
            }
            return res;
        }
        if (kind == FormatKind::Gif) {
            auto dec = wuffs_gif__decoder::alloc();
            if (!dec) return std::unexpected(DecodeError::OutOfMemory);
            return DecodeSingleWithWuffs(*dec, data, req);
        }
        auto dec = wuffs_bmp__decoder::alloc();
        if (!dec) return std::unexpected(DecodeError::OutOfMemory);
        return DecodeSingleWithWuffs(*dec, data, req);
    }
};

std::expected<qv::core::PixelFrame, DecodeError> DecodePngStreamingImpl(
    qv::core::IByteSource& src,
    uint32_t target_max_edge,
    const bool* cancel_flag,
    bool enforce_thumb_budget) {
    if (IsCancelled(cancel_flag)) return std::unexpected(DecodeError::Cancelled);
    const uint64_t file_size = src.Size();
    if (file_size < 33u) return std::unexpected(DecodeError::CorruptData);
    const uint64_t max_file = enforce_thumb_budget ? kPngStreamMaxFileBytes : kPngStreamMainMaxFileBytes;
    if (file_size > max_file) return std::unexpected(DecodeError::BudgetExceeded);

    // Read PNG signature + IHDR (first 33 bytes).
    uint8_t sig_ihdr[33]{};
    if (src.ReadAt(0, sig_ihdr) < 33u) return std::unexpected(DecodeError::CorruptData);
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (std::memcmp(sig_ihdr, kPngSig, 8) != 0 || std::memcmp(sig_ihdr + 12, "IHDR", 4) != 0) {
        return std::unexpected(DecodeError::CorruptData);
    }

    const uint32_t src_w = ReadU32BE(sig_ihdr + 16);
    const uint32_t src_h = ReadU32BE(sig_ihdr + 20);
    const uint8_t bit_depth = sig_ihdr[24];
    const uint8_t color_type = sig_ihdr[25];
    const uint8_t interlace = sig_ihdr[28];

    if (src_w == 0u || src_h == 0u) return std::unexpected(DecodeError::CorruptData);
    if (src_w > kPngStreamMaxEdge || src_h > kPngStreamMaxEdge) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    if (interlace != 0u || (bit_depth != 8u && bit_depth != 16u)) {
        return std::unexpected(DecodeError::Declined);
    }

    uint32_t channels = 0;
    if (color_type == 0u) channels = 1u;
    else if (color_type == 2u) channels = 3u;
    else if (color_type == 3u && bit_depth == 8u) channels = 1u;
    else if (color_type == 4u) channels = 2u;
    else if (color_type == 6u) channels = 4u;
    else return std::unexpected(DecodeError::Declined);

    const size_t bpp = static_cast<size_t>(channels) * (bit_depth == 16u ? 2u : 1u);
    const uint64_t row_bytes = static_cast<uint64_t>(src_w) * bpp;
    const uint64_t total_raw_bytes = (row_bytes + 1ull) * static_cast<uint64_t>(src_h);
    if (enforce_thumb_budget && total_raw_bytes > kPngStreamMaxRawBytes) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }

    const uint32_t max_edge = std::max<uint32_t>(target_max_edge, 16u);
    uint32_t dst_w = src_w;
    uint32_t dst_h = src_h;
    if (src_w > max_edge || src_h > max_edge) {
        if (src_w >= src_h) {
            dst_w = max_edge;
            dst_h = std::max<uint32_t>(1u, static_cast<uint32_t>((static_cast<uint64_t>(src_h) * max_edge) / src_w));
        } else {
            dst_h = max_edge;
            dst_w = std::max<uint32_t>(1u, static_cast<uint32_t>((static_cast<uint64_t>(src_w) * max_edge) / src_h));
        }
    }

    const uint32_t stride = dst_w * 4u;
    const size_t out_bytes = static_cast<size_t>(stride) * static_cast<size_t>(dst_h);
    auto* mem = qv::core::AllocFrameBytes(out_bytes);
    if (!mem) return std::unexpected(DecodeError::OutOfMemory);
    std::memset(mem, 0, out_bytes);
    struct OutGuard {
        uint8_t* p = nullptr;
        ~OutGuard() { if (p) qv::core::FreeFrameBytes(nullptr, p); }
    } out_guard{mem};

    // Two rolling scanlines + single-row accumulator (O(dst_w) memory, ~80 KB even for 4K preview of 377MP PNG!).
    std::vector<uint8_t> prev_row(static_cast<size_t>(row_bytes), 0);
    std::vector<uint8_t> cur_row_with_filter(static_cast<size_t>(row_bytes) + 1u, 0);
    size_t cur_row_fill = 0;
    uint32_t src_y = 0;

    std::vector<uint32_t> row_accum(static_cast<size_t>(dst_w) * 5u, 0u);
    uint32_t cur_dy = 0u;
    uint32_t rows_in_dy = 0u;
    auto flush_dy_row = [&]() {
        if (cur_dy >= dst_h || rows_in_dy == 0u) return;
        uint8_t* dst_row = mem + static_cast<size_t>(cur_dy) * stride;
        for (uint32_t x = 0; x < dst_w; ++x) {
            const uint32_t* slot = &row_accum[static_cast<size_t>(x) * 5u];
            const uint32_t cnt = slot[4];
            if (cnt > 0u) {
                dst_row[x * 4u + 0u] = static_cast<uint8_t>(slot[0] / cnt);
                dst_row[x * 4u + 1u] = static_cast<uint8_t>(slot[1] / cnt);
                dst_row[x * 4u + 2u] = static_cast<uint8_t>(slot[2] / cnt);
                dst_row[x * 4u + 3u] = static_cast<uint8_t>(slot[3] / cnt);
            } else {
                dst_row[x * 4u + 0u] = 0u;
                dst_row[x * 4u + 1u] = 0u;
                dst_row[x * 4u + 2u] = 0u;
                dst_row[x * 4u + 3u] = 255u;
            }
        }
        std::memset(row_accum.data(), 0, row_accum.size() * sizeof(uint32_t));
        rows_in_dy = 0u;
    };

    std::vector<uint8_t> plte;
    std::vector<uint8_t> trns;

    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) return std::unexpected(DecodeError::OutOfMemory);
    struct ZGuard {
        z_stream* s;
        ~ZGuard() { inflateEnd(s); }
    } zguard{&zs};

    std::vector<uint8_t> io_chunk(kStreamChunkBytes);
    uint64_t file_off = 8u;
    bool finished = false;
    const uint32_t step_x = std::max<uint32_t>(1u, src_w / (dst_w * 2u));

    while (file_off + 12u <= file_size && !finished) {
        if (IsCancelled(cancel_flag)) return std::unexpected(DecodeError::Cancelled);

        uint8_t chdr[8]{};
        if (src.ReadAt(file_off, chdr) < 8u) break;
        const uint32_t clen = ReadU32BE(chdr);
        const uint64_t payload_off = file_off + 8u;
        if (payload_off + clen + 4u > file_size) break;

        if (std::memcmp(chdr + 4, "PLTE", 4) == 0 && clen <= 768u) {
            plte.resize(clen);
            (void)src.ReadAt(payload_off, plte);
        } else if (std::memcmp(chdr + 4, "tRNS", 4) == 0 && clen <= 256u) {
            trns.resize(clen);
            (void)src.ReadAt(payload_off, trns);
        } else if (std::memcmp(chdr + 4, "IDAT", 4) == 0) {
            uint64_t rem = clen;
            uint64_t idat_off = payload_off;
            while (rem > 0u && !finished) {
                if (IsCancelled(cancel_flag)) return std::unexpected(DecodeError::Cancelled);
                const size_t want = static_cast<size_t>(std::min<uint64_t>(rem, io_chunk.size()));
                const size_t rd = src.ReadAt(idat_off, std::span<uint8_t>(io_chunk.data(), want));
                if (rd == 0u) break;
                idat_off += rd;
                rem -= rd;

                zs.next_in = io_chunk.data();
                zs.avail_in = static_cast<uInt>(rd);

                while (zs.avail_in > 0u && src_y < src_h) {
                    const size_t need = cur_row_with_filter.size() - cur_row_fill;
                    zs.next_out = cur_row_with_filter.data() + cur_row_fill;
                    zs.avail_out = static_cast<uInt>(need);
                    const int zrc = inflate(&zs, Z_NO_FLUSH);
                    cur_row_fill += (need - zs.avail_out);

                    if (cur_row_fill == cur_row_with_filter.size()) {
                        uint8_t* pixels = cur_row_with_filter.data() + 1u;
                        simd::PngUnfilterRow(cur_row_with_filter[0], pixels, prev_row.data(),
                                             static_cast<size_t>(row_bytes), static_cast<uint32_t>(bpp));

                        const uint32_t dy = static_cast<uint32_t>((static_cast<uint64_t>(src_y) * dst_h) / src_h);
                        if (dy != cur_dy) {
                            flush_dy_row();
                            cur_dy = dy;
                        }
                        if (rows_in_dy < 2u) {
                            for (uint32_t sx = 0; sx < src_w; sx += step_x) {
                                const uint32_t dx = static_cast<uint32_t>((static_cast<uint64_t>(sx) * dst_w) / src_w);
                                uint8_t bgra[4]{};
                                ExtractPngPixelBgra(pixels, sx, bit_depth, color_type, plte, trns, bgra);
                                uint32_t* slot = &row_accum[static_cast<size_t>(dx) * 5u];
                                slot[0] += bgra[0];
                                slot[1] += bgra[1];
                                slot[2] += bgra[2];
                                slot[3] += bgra[3];
                                slot[4] += 1u;
                            }
                            ++rows_in_dy;
                        }

                        std::memcpy(prev_row.data(), pixels, static_cast<size_t>(row_bytes));
                        cur_row_fill = 0;
                        ++src_y;
                    }

                    if (zrc == Z_STREAM_END) {
                        finished = true;
                        break;
                    }
                    if (zrc != Z_OK && zrc != Z_BUF_ERROR) {
                        return std::unexpected(DecodeError::CorruptData);
                    }
                }
            }
        } else if (std::memcmp(chdr + 4, "IEND", 4) == 0) {
            break;
        }

        file_off = payload_off + clen + 4u;
    }

    flush_dy_row();
    if (src_y == 0u) return std::unexpected(DecodeError::CorruptData);

    out_guard.p = nullptr;
    qv::core::PixelFrame frame{};
    frame.width = dst_w;
    frame.height = dst_h;
    frame.source_width = src_w;
    frame.source_height = src_h;
    frame.is_partial_preview = (dst_w < src_w || dst_h < src_h);
    frame.format = qv::core::PixelFormat::BGRA8;
    frame.planes[0].ptr = mem;
    frame.planes[0].width = dst_w;
    frame.planes[0].height = dst_h;
    frame.planes[0].stride = stride;
    frame.free_fn = &qv::core::FreeFrameBytes;
    frame.total_cpu_bytes = out_bytes;
    frame.color.nominal_bits = 8;
    frame.color.has_alpha = (color_type == 4u || color_type == 6u || !trns.empty());
    frame.color.is_premultiplied = false;
    return frame;
}

} // namespace

std::expected<qv::core::PixelFrame, DecodeError> DecodePngStreamingThumbnail(
    qv::core::IByteSource& src,
    uint32_t target_max_edge,
    const bool* cancel_flag) {
    return DecodePngStreamingImpl(src, target_max_edge, cancel_flag, true);
}

std::unique_ptr<IDecoder> CreateWuffsDecoder() {
    return std::make_unique<WuffsDecoder>();
}

} // namespace qv::codecs
