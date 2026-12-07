#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_codecs/preview_extractor.h"
#include <zlib.h>
#include <algorithm>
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

#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__BASE
#define WUFFS_CONFIG__MODULE__CRC32
#define WUFFS_CONFIG__MODULE__ADLER32
#define WUFFS_CONFIG__MODULE__DEFLATE
#define WUFFS_CONFIG__MODULE__ZLIB
#define WUFFS_CONFIG__MODULE__PNG
#define WUFFS_CONFIG__MODULE__GIF
#define WUFFS_CONFIG__MODULE__LZW
#define WUFFS_CONFIG__MODULE__BMP
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#define WUFFS_CONFIG__DST_PIXEL_FORMAT__ENABLE_ALLOWLIST
#define WUFFS_CONFIG__DST_PIXEL_FORMAT__ALLOW_BGRA_NONPREMUL
#define WUFFS_IMPLEMENTATION
#include "wuffs-v0.4.c"

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace qv::codecs {

namespace {

constexpr size_t   kMaxIccDecompressedBytes = 4u * 1024u * 1024u;
constexpr uint64_t kPngStreamMaxFileBytes = 256ull * 1024ull * 1024ull;
constexpr uint32_t kPngStreamMaxEdge = 250000u;
constexpr uint64_t kPngStreamMaxRawBytes = 512ull * 1024ull * 1024ull;
constexpr size_t   kStreamChunkBytes = 128u * 1024u;

uint32_t ReadU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t Fnv1a64(std::span<const uint8_t> data) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : data) {
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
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

// Parses PNG ancillary color chunks (cICP > iCCP > sRGB) prior to IDAT.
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
            if (matrix == 0u) { // Only RGB matrix per PNG cICP contract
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
            if (nul + 2u < len && p[nul + 1] == 0u) { // compression method 0 = zlib
                const uint8_t* comp = p + nul + 2u;
                const size_t comp_len = len - (nul + 2u);
                z_stream zs{};
                if (inflateInit(&zs) == Z_OK) {
                    zs.next_in = const_cast<Bytef*>(comp);
                    zs.avail_in = static_cast<uInt>(comp_len);
                    std::vector<uint8_t> out;
                    uint8_t tmp[4096];
                    int zrc = Z_OK;
                    while (zrc == Z_OK && out.size() < kMaxIccDecompressedBytes) {
                        zs.next_out = tmp;
                        zs.avail_out = sizeof(tmp);
                        zrc = inflate(&zs, Z_NO_FLUSH);
                        const size_t produced = sizeof(tmp) - zs.avail_out;
                        if (out.size() + produced > kMaxIccDecompressedBytes) {
                            out.clear();
                            break;
                        }
                        out.insert(out.end(), tmp, tmp + produced);
                    }
                    inflateEnd(&zs);
                    if (zrc == Z_STREAM_END && out.size() >= 128u &&
                        std::memcmp(out.data() + 36, "acsp", 4) == 0) {
                        auto* buf = qv::core::AllocFrameBytes(out.size());
                        if (buf) {
                            std::memcpy(buf, out.data(), out.size());
                            frame.owned_icc_buf = buf;
                            frame.color.icc_bytes = buf;
                            frame.color.icc_size = static_cast<uint32_t>(out.size());
                            frame.color.icc_hash64 = Fnv1a64(std::span<const uint8_t>(buf, out.size()));
                            has_iccp = true;
                        }
                    }
                }
            }
        } else if (std::memcmp(type, "sRGB", 4) == 0 && len == 1u && !has_cicp && !has_iccp) {
            frame.color.primaries = qv::core::ColorPrimaries::SRGB;
            frame.color.transfer = qv::core::TransferFn::SRGB;
        }

        pos = payload_off + len + 4u;
    }
}

template <typename DecoderT>
std::expected<qv::core::PixelFrame, DecodeError> DecodeSingleWithWuffs(
    DecoderT& dec,
    std::span<const uint8_t> data,
    const bool* cancel_flag) {
    if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);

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
    if (workbuf_len > 256ull * 1024ull * 1024ull) {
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

    st = dec.decode_frame(
        &pb, &src_buf, WUFFS_BASE__PIXEL_BLEND__SRC,
        wuffs_base__make_slice_u8(wb_ptr, wb_size), nullptr);
    if (!wuffs_base__status__is_ok(&st)) {
        qv::core::FreeFrameBytes(nullptr, mem);
        return std::unexpected(DecodeError::CorruptData);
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

uint8_t PaethPredictor(uint8_t a, uint8_t b, uint8_t c) noexcept {
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = std::abs(p - static_cast<int>(a));
    const int pb = std::abs(p - static_cast<int>(b));
    const int pc = std::abs(p - static_cast<int>(c));
    if (pa <= pb && pa <= pc) return a;
    return (pb <= pc) ? b : c;
}

void UnfilterPngRow(uint8_t filter, uint8_t* cur, const uint8_t* prev, size_t row_bytes, size_t bpp) noexcept {
    switch (filter) {
        case 0: break;
        case 1: // Sub
            for (size_t i = bpp; i < row_bytes; ++i) {
                cur[i] = static_cast<uint8_t>(cur[i] + cur[i - bpp]);
            }
            break;
        case 2: // Up
            for (size_t i = 0; i < row_bytes; ++i) {
                cur[i] = static_cast<uint8_t>(cur[i] + prev[i]);
            }
            break;
        case 3: // Average
            for (size_t i = 0; i < row_bytes; ++i) {
                const int left = (i >= bpp) ? cur[i - bpp] : 0;
                cur[i] = static_cast<uint8_t>(cur[i] + ((left + prev[i]) >> 1));
            }
            break;
        case 4: // Paeth
            for (size_t i = 0; i < row_bytes; ++i) {
                const uint8_t a = (i >= bpp) ? cur[i - bpp] : 0;
                const uint8_t b = prev[i];
                const uint8_t c = (i >= bpp) ? prev[i - bpp] : 0;
                cur[i] = static_cast<uint8_t>(cur[i] + PaethPredictor(a, b, c));
            }
            break;
        default:
            break;
    }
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
        if (req.cancel_flag && *req.cancel_flag) {
            return std::unexpected(DecodeError::Cancelled);
        }

        const FormatKind kind = DetectFormat(src, "");
        if (kind != FormatKind::Png && kind != FormatKind::Gif && kind != FormatKind::Bmp) {
            return std::unexpected(DecodeError::UnsupportedFormat);
        }

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned_bytes;
        if (!LoadAllBytes(src, data, owned_bytes)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        if (kind == FormatKind::Png) {
            auto dec = std::make_unique<wuffs_png__decoder>();
            wuffs_base__status st = dec->initialize(
                sizeof(*dec), WUFFS_VERSION, WUFFS_INITIALIZE__DEFAULT_OPTIONS);
            if (!wuffs_base__status__is_ok(&st)) return std::unexpected(DecodeError::OutOfMemory);
            dec->set_quirk(WUFFS_BASE__QUIRK_IGNORE_CHECKSUM, 1);
            auto res = DecodeSingleWithWuffs(*dec, data, req.cancel_flag);
            if (res.has_value()) {
                ParsePngColorChunks(data, *res);
            }
            return res;
        }
        if (kind == FormatKind::Gif) {
            auto dec = std::make_unique<wuffs_gif__decoder>();
            wuffs_base__status st = dec->initialize(
                sizeof(*dec), WUFFS_VERSION, WUFFS_INITIALIZE__DEFAULT_OPTIONS);
            if (!wuffs_base__status__is_ok(&st)) return std::unexpected(DecodeError::OutOfMemory);
            return DecodeSingleWithWuffs(*dec, data, req.cancel_flag);
        }
        auto dec = std::make_unique<wuffs_bmp__decoder>();
        wuffs_base__status st = dec->initialize(
            sizeof(*dec), WUFFS_VERSION, WUFFS_INITIALIZE__DEFAULT_OPTIONS);
        if (!wuffs_base__status__is_ok(&st)) return std::unexpected(DecodeError::OutOfMemory);
        return DecodeSingleWithWuffs(*dec, data, req.cancel_flag);
    }
};

} // namespace

std::expected<qv::core::PixelFrame, DecodeError> DecodePngStreamingThumbnail(
    qv::core::IByteSource& src,
    uint32_t target_max_edge,
    const bool* cancel_flag) {
    if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
    const uint64_t file_size = src.Size();
    if (file_size < 33u) return std::unexpected(DecodeError::CorruptData);
    if (file_size > kPngStreamMaxFileBytes) return std::unexpected(DecodeError::BudgetExceeded);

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
    if (total_raw_bytes > kPngStreamMaxRawBytes) {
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

    // Two rolling scanlines + box-filter accumulator for target thumbnail.
    std::vector<uint8_t> prev_row(static_cast<size_t>(row_bytes), 0);
    std::vector<uint8_t> cur_row_with_filter(static_cast<size_t>(row_bytes) + 1u, 0);
    size_t cur_row_fill = 0;
    uint32_t src_y = 0;

    std::vector<uint64_t> accum(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 5u, 0);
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

    while (file_off + 12u <= file_size && !finished) {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);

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
                if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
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
                        UnfilterPngRow(cur_row_with_filter[0], pixels, prev_row.data(),
                                       static_cast<size_t>(row_bytes), bpp);

                        const uint32_t dy = static_cast<uint32_t>((static_cast<uint64_t>(src_y) * dst_h) / src_h);
                        const uint32_t step_x = std::max<uint32_t>(1u, src_w / (dst_w * 2u));
                        for (uint32_t sx = 0; sx < src_w; sx += step_x) {
                            const uint32_t dx = static_cast<uint32_t>((static_cast<uint64_t>(sx) * dst_w) / src_w);
                            uint8_t bgra[4]{};
                            ExtractPngPixelBgra(pixels, sx, bit_depth, color_type, plte, trns, bgra);
                            uint64_t* slot = &accum[(static_cast<size_t>(dy) * dst_w + dx) * 5u];
                            slot[0] += bgra[0];
                            slot[1] += bgra[1];
                            slot[2] += bgra[2];
                            slot[3] += bgra[3];
                            slot[4] += 1u;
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

    if (src_y == 0u) return std::unexpected(DecodeError::CorruptData);

    const uint32_t stride = dst_w * 4u;
    const size_t out_bytes = static_cast<size_t>(stride) * static_cast<size_t>(dst_h);
    auto* mem = qv::core::AllocFrameBytes(out_bytes);
    if (!mem) return std::unexpected(DecodeError::OutOfMemory);

    for (uint32_t y = 0; y < dst_h; ++y) {
        uint8_t* dst_row = mem + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < dst_w; ++x) {
            const uint64_t* slot = &accum[(static_cast<size_t>(y) * dst_w + x) * 5u];
            const uint64_t cnt = slot[4];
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
    }

    qv::core::PixelFrame frame{};
    frame.width = dst_w;
    frame.height = dst_h;
    frame.source_width = src_w;
    frame.source_height = src_h;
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

std::unique_ptr<IDecoder> CreateWuffsDecoder() {
    return std::make_unique<WuffsDecoder>();
}

} // namespace qv::codecs
