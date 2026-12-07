#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include <zlib.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace qv::codecs::internal {
bool TiffDecompressLzw(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept;
bool TiffDecompressPackBits(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept;
void TiffApplyHorizontalPredictor(uint8_t* row, uint32_t width, uint32_t spp, uint16_t bps, bool little_endian) noexcept;
void TiffConvertCmyk8ToBgra(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t spp) noexcept;
} // namespace qv::codecs::internal

namespace qv::codecs {

namespace {

constexpr uint32_t kMaxTiffPages = 4096u;
constexpr uint32_t kMaxTiffEdge = 262144u;
constexpr uint64_t kMaxUnitUncompBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kGiantStripThumbCapBytes = 64ull * 1024ull * 1024ull;

struct EndianReader {
    std::span<const uint8_t> buf;
    bool le = true;

    uint16_t U16(size_t off) const noexcept {
        if (off + 2u > buf.size()) return 0;
        return le
            ? static_cast<uint16_t>(buf[off] | (static_cast<uint16_t>(buf[off + 1]) << 8))
            : static_cast<uint16_t>((static_cast<uint16_t>(buf[off]) << 8) | buf[off + 1]);
    }
    uint32_t U32(size_t off) const noexcept {
        if (off + 4u > buf.size()) return 0;
        return le
            ? (static_cast<uint32_t>(buf[off]) | (static_cast<uint32_t>(buf[off + 1]) << 8) |
               (static_cast<uint32_t>(buf[off + 2]) << 16) | (static_cast<uint32_t>(buf[off + 3]) << 24))
            : ((static_cast<uint32_t>(buf[off]) << 24) | (static_cast<uint32_t>(buf[off + 1]) << 16) |
               (static_cast<uint32_t>(buf[off + 2]) << 8) | static_cast<uint32_t>(buf[off + 3]));
    }
};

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
    std::vector<uint32_t> offsets;
    std::vector<uint32_t> byte_counts;
    std::vector<uint16_t> color_map;
    std::span<const uint8_t> icc_profile;
};

bool CheckTiffHeader(std::span<const uint8_t> data, bool& out_le, bool& out_bigtiff, uint32_t& out_ifd0) noexcept {
    if (data.size() < 8u) return false;
    if (data[0] == 'I' && data[1] == 'I') out_le = true;
    else if (data[0] == 'M' && data[1] == 'M') out_le = false;
    else return false;

    const EndianReader rd{data, out_le};
    const uint16_t magic = rd.U16(2);
    if (magic == 43u) {
        out_bigtiff = true;
        return true;
    }
    if (magic != 42u) return false;
    out_bigtiff = false;
    out_ifd0 = rd.U32(4);
    return out_ifd0 >= 8u && out_ifd0 < data.size();
}

uint32_t NextIfdOffset(const EndianReader& rd, uint32_t ifd_off) noexcept {
    if (ifd_off == 0u || static_cast<size_t>(ifd_off) + 2u > rd.buf.size()) return 0u;
    const uint16_t count = rd.U16(ifd_off);
    const size_t next_pos = static_cast<size_t>(ifd_off) + 2u + static_cast<size_t>(count) * 12u;
    if (next_pos + 4u > rd.buf.size()) return 0u;
    const uint32_t next_off = rd.U32(next_pos);
    return (next_off >= 8u && next_off < rd.buf.size()) ? next_off : 0u;
}

// Floyd's tortoise-and-hare cycle detection + 4096-page hard cap (Audit 02 #6).
uint32_t CountPagesLoopGuarded(const EndianReader& rd, uint32_t first_ifd,
                               uint32_t target_page, uint32_t* out_target_off) noexcept {
    uint32_t slow = first_ifd;
    uint32_t fast = first_ifd;
    uint32_t pages = 0u;
    if (out_target_off) *out_target_off = 0u;

    while (slow != 0u && pages < kMaxTiffPages) {
        if (out_target_off && pages == target_page) {
            *out_target_off = slow;
        }
        ++pages;
        slow = NextIfdOffset(rd, slow);
        if (fast != 0u) {
            fast = NextIfdOffset(rd, fast);
            if (fast != 0u) fast = NextIfdOffset(rd, fast);
        }
        if (slow != 0u && slow == fast) {
            break; // Cycle detected
        }
    }
    return pages;
}

uint32_t ReadTagScalar(const EndianReader& rd, uint16_t type, size_t val_off) noexcept {
    if (type == 3u) return rd.U16(val_off);
    if (type == 4u) return rd.U32(val_off);
    if (type == 1u && val_off < rd.buf.size()) return rd.buf[val_off];
    return 0u;
}

void ReadTagU32Array(const EndianReader& rd, uint16_t type, uint32_t count, size_t field_off,
                     std::vector<uint32_t>& out) {
    out.clear();
    if (count == 0u || count > 262144u) return;
    const size_t elem_sz = (type == 3u) ? 2u : ((type == 4u) ? 4u : 0u);
    if (elem_sz == 0u) return;
    const size_t total = static_cast<size_t>(count) * elem_sz;
    const size_t base = (total <= 4u) ? field_off : static_cast<size_t>(rd.U32(field_off));
    if (base + total > rd.buf.size()) return;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        out.push_back((type == 3u) ? rd.U16(base + i * 2u) : rd.U32(base + i * 4u));
    }
}

bool ParseIfd(const EndianReader& rd, uint32_t ifd_off, TiffIfd& out) {
    if (ifd_off == 0u || static_cast<size_t>(ifd_off) + 2u > rd.buf.size()) return false;
    const uint16_t entries = rd.U16(ifd_off);
    const size_t end_off = static_cast<size_t>(ifd_off) + 2u + static_cast<size_t>(entries) * 12u;
    if (end_off > rd.buf.size()) return false;

    for (uint16_t i = 0; i < entries; ++i) {
        const size_t e = static_cast<size_t>(ifd_off) + 2u + static_cast<size_t>(i) * 12u;
        const uint16_t tag = rd.U16(e);
        const uint16_t type = rd.U16(e + 2u);
        const uint32_t count = rd.U32(e + 4u);
        const size_t voff = e + 8u;

        switch (tag) {
            case 256u: out.width = ReadTagScalar(rd, type, voff); break;
            case 257u: out.height = ReadTagScalar(rd, type, voff); break;
            case 258u: {
                if (count == 1u) out.bps = static_cast<uint16_t>(ReadTagScalar(rd, type, voff));
                else if (count >= 2u && type == 3u) {
                    const size_t base = (count * 2u <= 4u) ? voff : static_cast<size_t>(rd.U32(voff));
                    if (base + 2u <= rd.buf.size()) out.bps = rd.U16(base);
                }
                break;
            }
            case 259u: out.compression = static_cast<uint16_t>(ReadTagScalar(rd, type, voff)); break;
            case 262u: out.photometric = static_cast<uint16_t>(ReadTagScalar(rd, type, voff)); break;
            case 273u: ReadTagU32Array(rd, type, count, voff, out.offsets); break;
            case 274u: out.orientation = static_cast<uint16_t>(ReadTagScalar(rd, type, voff)); break;
            case 277u: out.spp = static_cast<uint16_t>(ReadTagScalar(rd, type, voff)); break;
            case 278u: out.rows_per_strip = ReadTagScalar(rd, type, voff); break;
            case 279u: ReadTagU32Array(rd, type, count, voff, out.byte_counts); break;
            case 284u: out.planar_config = static_cast<uint16_t>(ReadTagScalar(rd, type, voff)); break;
            case 317u: out.predictor = static_cast<uint16_t>(ReadTagScalar(rd, type, voff)); break;
            case 320u: {
                if (type == 3u && count > 0u && count <= 768u) {
                    const size_t base = rd.U32(voff);
                    if (base + static_cast<size_t>(count) * 2u <= rd.buf.size()) {
                        out.color_map.resize(count);
                        for (uint32_t k = 0; k < count; ++k) out.color_map[k] = rd.U16(base + k * 2u);
                    }
                }
                break;
            }
            case 322u: out.tile_w = ReadTagScalar(rd, type, voff); break;
            case 323u: out.tile_h = ReadTagScalar(rd, type, voff); break;
            case 324u: ReadTagU32Array(rd, type, count, voff, out.offsets); break;
            case 325u: ReadTagU32Array(rd, type, count, voff, out.byte_counts); break;
            case 339u: out.sample_format = static_cast<uint16_t>(ReadTagScalar(rd, type, voff)); break;
            case 34675u: { // ICC profile
                if (count >= 128u && count <= internal::kMaxIccBytes) {
                    const size_t base = rd.U32(voff);
                    if (base + count <= rd.buf.size()) {
                        out.icc_profile = rd.buf.subspan(base, count);
                    }
                }
                break;
            }
            default: break;
        }
    }
    if (out.rows_per_strip == 0u) out.rows_per_strip = out.height;
    return out.width > 0u && out.height > 0u;
}

bool DecompressUnit(uint16_t comp, const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) noexcept {
    if (comp == 1u) {
        const size_t n = std::min(src_len, dst_len);
        std::memcpy(dst, src, n);
        if (n < dst_len) std::memset(dst + n, 0, dst_len - n);
        return true;
    }
    if (comp == 5u) return internal::TiffDecompressLzw(src, src_len, dst, dst_len);
    if (comp == 32773u) return internal::TiffDecompressPackBits(src, src_len, dst, dst_len);
    if (comp == 8u || comp == 32946u) {
        uLongf out_sz = static_cast<uLongf>(dst_len);
        return uncompress(dst, &out_sz, src, static_cast<uLong>(src_len)) == Z_OK;
    }
    return false;
}

void ConvertTiffRowToBgra(const TiffIfd& ifd, bool le, const uint8_t* src, uint8_t* dst, uint32_t width) noexcept {
    const bool is16 = (ifd.bps == 16u);
    auto rd8 = [is16, le](const uint8_t* p, size_t ch) noexcept -> uint8_t {
        if (!is16) return p[ch];
        return le ? p[ch * 2u + 1u] : p[ch * 2u];
    };

    if (ifd.photometric == 5u && ifd.spp >= 4u) { // CMYK
        if (!is16) {
            internal::TiffConvertCmyk8ToBgra(src, dst, width, ifd.spp);
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                const uint8_t* p = src + static_cast<size_t>(x) * ifd.spp * 2u;
                const uint32_t c = rd8(p, 0), m = rd8(p, 1), y = rd8(p, 2), k = rd8(p, 3);
                const uint32_t ik = 255u - k;
                dst[x * 4u + 0u] = static_cast<uint8_t>(((255u - y) * ik + 127u) / 255u);
                dst[x * 4u + 1u] = static_cast<uint8_t>(((255u - m) * ik + 127u) / 255u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(((255u - c) * ik + 127u) / 255u);
                dst[x * 4u + 3u] = (ifd.spp >= 5u) ? rd8(p, 4) : 255u;
            }
        }
        return;
    }

    if (ifd.photometric == 3u && !is16 && ifd.color_map.size() >= 768u) { // Palette
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t idx = src[x];
            dst[x * 4u + 2u] = static_cast<uint8_t>(ifd.color_map[idx] >> 8);
            dst[x * 4u + 1u] = static_cast<uint8_t>(ifd.color_map[256u + idx] >> 8);
            dst[x * 4u + 0u] = static_cast<uint8_t>(ifd.color_map[512u + idx] >> 8);
            dst[x * 4u + 3u] = 255u;
        }
        return;
    }

    const size_t stride_px = static_cast<size_t>(ifd.spp) * (is16 ? 2u : 1u);
    if (ifd.photometric == 0u || ifd.photometric == 1u) { // Grayscale
        const bool invert = (ifd.photometric == 0u);
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* p = src + static_cast<size_t>(x) * stride_px;
            uint8_t g = rd8(p, 0);
            if (invert) g = static_cast<uint8_t>(255u - g);
            dst[x * 4u + 0u] = g;
            dst[x * 4u + 1u] = g;
            dst[x * 4u + 2u] = g;
            dst[x * 4u + 3u] = (ifd.spp >= 2u) ? rd8(p, 1) : 255u;
        }
        return;
    }

    // RGB / RGBA
    for (uint32_t x = 0; x < width; ++x) {
        const uint8_t* p = src + static_cast<size_t>(x) * stride_px;
        dst[x * 4u + 2u] = rd8(p, 0);
        dst[x * 4u + 1u] = (ifd.spp >= 2u) ? rd8(p, 1) : rd8(p, 0);
        dst[x * 4u + 0u] = (ifd.spp >= 3u) ? rd8(p, 2) : rd8(p, 0);
        dst[x * 4u + 3u] = (ifd.spp >= 4u) ? rd8(p, 3) : 255u;
    }
}

class TiffDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "MiniTIFF"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::Tiff) return false;
        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 512ull * 1024ull * 1024ull, data, owned)) return false;

        bool le = true;
        bool bigtiff = false;
        uint32_t ifd0 = 0;
        if (!CheckTiffHeader(data, le, bigtiff, ifd0)) return false;

        out_info = ProbeInfo{};
        out_info.format = FormatKind::Tiff;
        out_info.format_name = "TIFF";
        if (bigtiff) return true; // Let Decode() return Declined for fallback

        const EndianReader rd{data, le};
        out_info.page_count = std::max<uint32_t>(1u, CountPagesLoopGuarded(rd, ifd0, 0u, nullptr));
        TiffIfd ifd{};
        if (ParseIfd(rd, ifd0, ifd)) {
            out_info.width = ifd.width;
            out_info.height = ifd.height;
            out_info.exif_orientation = (ifd.orientation >= 1u && ifd.orientation <= 8u)
                ? static_cast<uint8_t>(ifd.orientation) : 1u;
        }
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 512ull * 1024ull * 1024ull, data, owned)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        bool le = true;
        bool bigtiff = false;
        uint32_t ifd0 = 0;
        if (!CheckTiffHeader(data, le, bigtiff, ifd0)) return std::unexpected(DecodeError::CorruptData);
        if (bigtiff) return std::unexpected(DecodeError::Declined); // Audit 02 #6: BigTIFF fallback

        const EndianReader rd{data, le};
        uint32_t target_ifd = 0;
        const uint32_t pages = CountPagesLoopGuarded(rd, ifd0, req.page_index, &target_ifd);
        if (pages == 0u || target_ifd == 0u) return std::unexpected(DecodeError::CorruptData);

        TiffIfd ifd{};
        if (!ParseIfd(rd, target_ifd, ifd)) return std::unexpected(DecodeError::CorruptData);
        if (ifd.width > kMaxTiffEdge || ifd.height > kMaxTiffEdge) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        // Unsupported subsets explicitly return Declined for fallback (Audit 02 §1.1).
        const bool supported_comp = (ifd.compression == 1u || ifd.compression == 5u ||
                                     ifd.compression == 8u || ifd.compression == 32946u ||
                                     ifd.compression == 32773u);
        const bool supported_photo = (ifd.photometric <= 3u || ifd.photometric == 5u);
        if (!supported_comp || !supported_photo || ifd.planar_config != 1u ||
            (ifd.bps != 8u && ifd.bps != 16u) || ifd.sample_format == 3u ||
            (ifd.predictor != 1u && ifd.predictor != 2u) || ifd.spp == 0u || ifd.spp > 5u) {
            return std::unexpected(DecodeError::Declined);
        }

        if (req.is_thumbnail && internal::ExceedsThumbnailBudget(ifd.width, ifd.height, 4u)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        const bool is_tiled = (ifd.tile_w > 0u && ifd.tile_h > 0u);
        if (ifd.offsets.empty() || ifd.offsets.size() != ifd.byte_counts.size()) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const uint32_t dst_stride = ifd.width * 4u;
        const uint64_t out_bytes = static_cast<uint64_t>(dst_stride) * ifd.height;
        if (out_bytes > 512ull * 1024ull * 1024ull) return std::unexpected(DecodeError::BudgetExceeded);

        uint8_t* out_mem = qv::core::AllocFrameBytes(static_cast<size_t>(out_bytes));
        if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);
        std::memset(out_mem, 0, static_cast<size_t>(out_bytes));

        const size_t bytes_per_sample = (ifd.bps == 16u) ? 2u : 1u;
        const size_t src_px_bytes = static_cast<size_t>(ifd.spp) * bytes_per_sample;
        std::vector<uint8_t> unit_buf;

        if (!is_tiled) {
            const size_t strip_row_bytes = static_cast<size_t>(ifd.width) * src_px_bytes;
            for (size_t s = 0; s < ifd.offsets.size(); ++s) {
                if (req.cancel_flag && *req.cancel_flag) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::Cancelled);
                }
                const uint32_t y0 = static_cast<uint32_t>(s) * ifd.rows_per_strip;
                if (y0 >= ifd.height) break;
                const uint32_t rows = std::min(ifd.rows_per_strip, ifd.height - y0);
                const uint64_t need = static_cast<uint64_t>(rows) * strip_row_bytes;
                const uint64_t unit_cap = (req.is_thumbnail && ifd.rows_per_strip > 64u &&
                                           (ifd.compression == 5u || ifd.compression == 32773u))
                    ? kGiantStripThumbCapBytes : kMaxUnitUncompBytes;
                if (need > unit_cap) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::BudgetExceeded);
                }
                const size_t off = ifd.offsets[s];
                const size_t cnt = ifd.byte_counts[s];
                if (off + cnt > data.size()) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::CorruptData);
                }
                unit_buf.resize(static_cast<size_t>(need));
                if (!DecompressUnit(ifd.compression, data.data() + off, cnt, unit_buf.data(), unit_buf.size())) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::CorruptData);
                }
                for (uint32_t r = 0; r < rows; ++r) {
                    uint8_t* srow = unit_buf.data() + static_cast<size_t>(r) * strip_row_bytes;
                    if (ifd.predictor == 2u) {
                        internal::TiffApplyHorizontalPredictor(srow, ifd.width, ifd.spp, ifd.bps, le);
                    }
                    uint8_t* drow = out_mem + static_cast<size_t>(y0 + r) * dst_stride;
                    ConvertTiffRowToBgra(ifd, le, srow, drow, ifd.width);
                }
            }
        } else {
            const uint32_t tiles_x = (ifd.width + ifd.tile_w - 1u) / ifd.tile_w;
            const size_t tile_row_bytes = static_cast<size_t>(ifd.tile_w) * src_px_bytes;
            const uint64_t tile_bytes = static_cast<uint64_t>(tile_row_bytes) * ifd.tile_h;
            if (tile_bytes > kMaxUnitUncompBytes) {
                qv::core::FreeFrameBytes(nullptr, out_mem);
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            unit_buf.resize(static_cast<size_t>(tile_bytes));
            for (size_t t = 0; t < ifd.offsets.size(); ++t) {
                if (req.cancel_flag && *req.cancel_flag) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::Cancelled);
                }
                const uint32_t tx = static_cast<uint32_t>(t % tiles_x) * ifd.tile_w;
                const uint32_t ty = static_cast<uint32_t>(t / tiles_x) * ifd.tile_h;
                if (tx >= ifd.width || ty >= ifd.height) continue;
                const size_t off = ifd.offsets[t];
                const size_t cnt = ifd.byte_counts[t];
                if (off + cnt > data.size()) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::CorruptData);
                }
                if (!DecompressUnit(ifd.compression, data.data() + off, cnt, unit_buf.data(), unit_buf.size())) {
                    qv::core::FreeFrameBytes(nullptr, out_mem);
                    return std::unexpected(DecodeError::CorruptData);
                }
                const uint32_t cw = std::min(ifd.tile_w, ifd.width - tx);
                const uint32_t ch = std::min(ifd.tile_h, ifd.height - ty);
                for (uint32_t r = 0; r < ch; ++r) {
                    uint8_t* srow = unit_buf.data() + static_cast<size_t>(r) * tile_row_bytes;
                    if (ifd.predictor == 2u) {
                        internal::TiffApplyHorizontalPredictor(srow, ifd.tile_w, ifd.spp, ifd.bps, le);
                    }
                    uint8_t* drow = out_mem + static_cast<size_t>(ty + r) * dst_stride + static_cast<size_t>(tx) * 4u;
                    ConvertTiffRowToBgra(ifd, le, srow, drow, cw);
                }
            }
        }

        qv::core::PixelFrame frame{};
        frame.width = ifd.width;
        frame.height = ifd.height;
        frame.source_width = ifd.width;
        frame.source_height = ifd.height;
        frame.exif_orientation = (ifd.orientation >= 1u && ifd.orientation <= 8u)
            ? static_cast<uint8_t>(ifd.orientation) : 1u;
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0].ptr = out_mem;
        frame.planes[0].width = ifd.width;
        frame.planes[0].height = ifd.height;
        frame.planes[0].stride = dst_stride;
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = static_cast<size_t>(out_bytes);
        frame.color.nominal_bits = 8u;
        frame.color.has_alpha = (ifd.photometric == 2u && ifd.spp >= 4u) ||
                                ((ifd.photometric == 0u || ifd.photometric == 1u) && ifd.spp >= 2u) ||
                                (ifd.photometric == 5u && ifd.spp >= 5u);
        frame.color.is_premultiplied = false;

        // Audit 02 #10: Discard original CMYK ICC after converting CMYK to BGRA.
        if (ifd.photometric != 5u && !ifd.icc_profile.empty()) {
            (void)internal::AttachValidatedIcc(ifd.icc_profile, frame);
        }
        return frame;
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateTiffDecoder() {
    return std::make_unique<TiffDecoder>();
}

} // namespace qv::codecs
