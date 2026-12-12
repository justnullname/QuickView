#include "codec_internal.h"
#include "codec_tiff_internal.h"
#include "qv_codecs/decoder.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

using internal::kMaxTiffEdge;
using internal::TiffIfd;

constexpr uint32_t kMaxTiffPages = 4096u;
constexpr uint64_t kMaxMappedTiffBytes = 16384ull * 1024ull * 1024ull; // 16 GiB MMF ceiling for BigTIFF
constexpr uint64_t kMaxHeapTiffBytes = 2048ull * 1024ull * 1024ull;

struct EndianReader {
    std::span<const uint8_t> buf;
    bool le = true;

    uint16_t U16(uint64_t off) const noexcept {
        if (off > buf.size() || buf.size() - off < 2u) return 0;
        const size_t o = static_cast<size_t>(off);
        return le
            ? static_cast<uint16_t>(buf[o] | (static_cast<uint16_t>(buf[o + 1]) << 8))
            : static_cast<uint16_t>((static_cast<uint16_t>(buf[o]) << 8) | buf[o + 1]);
    }
    uint32_t U32(uint64_t off) const noexcept {
        if (off > buf.size() || buf.size() - off < 4u) return 0;
        const size_t o = static_cast<size_t>(off);
        return le
            ? (static_cast<uint32_t>(buf[o]) | (static_cast<uint32_t>(buf[o + 1]) << 8) |
               (static_cast<uint32_t>(buf[o + 2]) << 16) | (static_cast<uint32_t>(buf[o + 3]) << 24))
            : ((static_cast<uint32_t>(buf[o]) << 24) | (static_cast<uint32_t>(buf[o + 1]) << 16) |
               (static_cast<uint32_t>(buf[o + 2]) << 8) | static_cast<uint32_t>(buf[o + 3]));
    }
    uint64_t U64(uint64_t off) const noexcept {
        if (off > buf.size() || buf.size() - off < 8u) return 0;
        const uint64_t lo = U32(off);
        const uint64_t hi = U32(off + 4u);
        return le ? (lo | (hi << 32u)) : ((lo << 32u) | hi);
    }
};

bool LoadTiffSourceBytes(qv::core::IByteSource& src, std::span<const uint8_t>& out_view,
                         std::vector<uint8_t>& owned) {
    const uint64_t cap = src.IsMapped() ? kMaxMappedTiffBytes : kMaxHeapTiffBytes;
    return internal::LoadSourceBytesBounded(src, cap, out_view, owned);
}

bool CheckTiffHeader(std::span<const uint8_t> data, bool& out_le, bool& out_bigtiff, uint64_t& out_ifd0) noexcept {
    if (data.size() < 8u) return false;
    if (data[0] == 'I' && data[1] == 'I') out_le = true;
    else if (data[0] == 'M' && data[1] == 'M') out_le = false;
    else return false;

    const EndianReader rd{data, out_le};
    const uint16_t magic = rd.U16(2);
    if (magic == 43u) {
        if (data.size() < 16u || rd.U16(4) != 8u || rd.U16(6) != 0u) return false;
        out_bigtiff = true;
        out_ifd0 = rd.U64(8);
        return out_ifd0 >= 16u && out_ifd0 < data.size();
    }
    if (magic != 42u) return false;
    out_bigtiff = false;
    out_ifd0 = rd.U32(4);
    return out_ifd0 >= 8u && out_ifd0 < data.size();
}

uint64_t NextIfdOffset(const EndianReader& rd, bool bigtiff, uint64_t ifd_off) noexcept {
    const uint64_t cnt_sz = bigtiff ? 8u : 2u;
    const uint64_t ent_sz = bigtiff ? 20u : 12u;
    const uint64_t ptr_sz = bigtiff ? 8u : 4u;
    if (ifd_off == 0u || ifd_off > rd.buf.size() || rd.buf.size() - ifd_off < cnt_sz) return 0u;
    const uint64_t count = bigtiff ? rd.U64(ifd_off) : rd.U16(ifd_off);
    if (count > 65536u) return 0u;
    const uint64_t next_pos = ifd_off + cnt_sz + count * ent_sz;
    if (next_pos > rd.buf.size() || rd.buf.size() - next_pos < ptr_sz) return 0u;
    const uint64_t next_off = bigtiff ? rd.U64(next_pos) : rd.U32(next_pos);
    const uint64_t min_off = bigtiff ? 16u : 8u;
    return (next_off >= min_off && next_off < rd.buf.size()) ? next_off : 0u;
}

// Floyd's tortoise-and-hare cycle detection + 4096-page hard cap (Audit 02 #6).
uint32_t CountPagesLoopGuarded(const EndianReader& rd, bool bigtiff, uint64_t first_ifd,
                               uint32_t target_page, uint64_t* out_target_off) noexcept {
    uint64_t slow = first_ifd;
    uint64_t fast = first_ifd;
    uint32_t pages = 0u;
    if (out_target_off) *out_target_off = 0u;

    while (slow != 0u && pages < kMaxTiffPages) {
        if (out_target_off && pages == target_page) {
            *out_target_off = slow;
        }
        ++pages;
        slow = NextIfdOffset(rd, bigtiff, slow);
        if (fast != 0u) {
            fast = NextIfdOffset(rd, bigtiff, fast);
            if (fast != 0u) fast = NextIfdOffset(rd, bigtiff, fast);
        }
        if (slow != 0u && slow == fast) {
            break; // Cycle detected
        }
    }
    return pages;
}

uint64_t ReadTagScalar64(const EndianReader& rd, uint16_t type, uint64_t val_off) noexcept {
    if (type == 3u) return rd.U16(val_off);
    if (type == 4u) return rd.U32(val_off);
    if (type == 16u || type == 17u || type == 18u) return rd.U64(val_off);
    if (type == 1u && val_off < rd.buf.size()) return rd.buf[static_cast<size_t>(val_off)];
    return 0u;
}

void ReadTagU64Array(const EndianReader& rd, bool bigtiff, uint16_t type, uint64_t count,
                     uint64_t field_off, std::vector<uint64_t>& out) {
    out.clear();
    if (count == 0u || count > 262144u) return;
    const uint64_t elem_sz = (type == 3u) ? 2u : ((type == 4u) ? 4u : ((type == 16u || type == 18u) ? 8u : 0u));
    if (elem_sz == 0u) return;
    const uint64_t total = count * elem_sz;
    const uint64_t inline_lim = bigtiff ? 8u : 4u;
    const uint64_t base = (total <= inline_lim) ? field_off : (bigtiff ? rd.U64(field_off) : rd.U32(field_off));
    if (base > rd.buf.size() || rd.buf.size() - base < total) return;
    out.reserve(static_cast<size_t>(count));
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t p = base + i * elem_sz;
        if (type == 3u) out.push_back(rd.U16(p));
        else if (type == 4u) out.push_back(rd.U32(p));
        else out.push_back(rd.U64(p));
    }
}

bool ParseIfd(const EndianReader& rd, bool bigtiff, uint64_t ifd_off, TiffIfd& out) {
    const uint64_t cnt_sz = bigtiff ? 8u : 2u;
    const uint64_t ent_sz = bigtiff ? 20u : 12u;
    const uint64_t inline_lim = bigtiff ? 8u : 4u;
    if (ifd_off == 0u || ifd_off > rd.buf.size() || rd.buf.size() - ifd_off < cnt_sz) return false;
    const uint64_t entries = bigtiff ? rd.U64(ifd_off) : rd.U16(ifd_off);
    if (entries > 65536u) return false;
    const uint64_t end_off = ifd_off + cnt_sz + entries * ent_sz;
    if (end_off > rd.buf.size()) return false;

    for (uint64_t i = 0; i < entries; ++i) {
        const uint64_t e = ifd_off + cnt_sz + i * ent_sz;
        const uint16_t tag = rd.U16(e);
        const uint16_t type = rd.U16(e + 2u);
        const uint64_t count = bigtiff ? rd.U64(e + 4u) : rd.U32(e + 4u);
        const uint64_t voff = e + (bigtiff ? 12u : 8u);

        switch (tag) {
            case 256u: out.width = static_cast<uint32_t>(ReadTagScalar64(rd, type, voff)); break;
            case 257u: out.height = static_cast<uint32_t>(ReadTagScalar64(rd, type, voff)); break;
            case 258u: {
                if (count == 1u) out.bps = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff));
                else if (count >= 2u && type == 3u) {
                    const uint64_t base = (count <= inline_lim / 2u) ? voff : (bigtiff ? rd.U64(voff) : rd.U32(voff));
                    if (base <= rd.buf.size() && rd.buf.size() - base >= 2u) out.bps = rd.U16(base);
                }
                break;
            }
            case 259u: out.compression = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff)); break;
            case 262u: out.photometric = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff)); break;
            case 273u: ReadTagU64Array(rd, bigtiff, type, count, voff, out.offsets); break;
            case 274u: out.orientation = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff)); break;
            case 277u: out.spp = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff)); break;
            case 278u: out.rows_per_strip = static_cast<uint32_t>(ReadTagScalar64(rd, type, voff)); break;
            case 279u: ReadTagU64Array(rd, bigtiff, type, count, voff, out.byte_counts); break;
            case 284u: out.planar_config = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff)); break;
            case 317u: out.predictor = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff)); break;
            case 320u: {
                if (type == 3u && count > 0u && count <= 768u) {
                    const uint64_t base = bigtiff ? rd.U64(voff) : rd.U32(voff);
                    if (base <= rd.buf.size() && rd.buf.size() - base >= count * 2u) {
                        out.color_map.resize(static_cast<size_t>(count));
                        for (uint64_t k = 0; k < count; ++k) out.color_map[static_cast<size_t>(k)] = rd.U16(base + k * 2u);
                    }
                }
                break;
            }
            case 322u: out.tile_w = static_cast<uint32_t>(ReadTagScalar64(rd, type, voff)); break;
            case 323u: out.tile_h = static_cast<uint32_t>(ReadTagScalar64(rd, type, voff)); break;
            case 324u: ReadTagU64Array(rd, bigtiff, type, count, voff, out.offsets); break;
            case 325u: ReadTagU64Array(rd, bigtiff, type, count, voff, out.byte_counts); break;
            case 339u: out.sample_format = static_cast<uint16_t>(ReadTagScalar64(rd, type, voff)); break;
            case 34675u: { // ICC profile
                if (count >= 128u && count <= internal::kMaxIccBytes) {
                    const uint64_t base = bigtiff ? rd.U64(voff) : rd.U32(voff);
                    if (base <= rd.buf.size() && rd.buf.size() - base >= count) {
                        out.icc_profile = rd.buf.subspan(static_cast<size_t>(base), static_cast<size_t>(count));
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

class TiffDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "MiniTIFF"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::Tiff) return false;
        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!LoadTiffSourceBytes(src, data, owned)) return false;

        bool le = true;
        bool bigtiff = false;
        uint64_t ifd0 = 0;
        if (!CheckTiffHeader(data, le, bigtiff, ifd0)) return false;

        out_info = ProbeInfo{};
        out_info.format = FormatKind::Tiff;
        out_info.format_name = "TIFF";

        const EndianReader rd{data, le};
        out_info.page_count = std::max<uint32_t>(1u, CountPagesLoopGuarded(rd, bigtiff, ifd0, 0u, nullptr));
        TiffIfd ifd{};
        if (ParseIfd(rd, bigtiff, ifd0, ifd)) {
            out_info.width = ifd.width;
            out_info.height = ifd.height;
            out_info.exif_orientation = (ifd.orientation >= 1u && ifd.orientation <= 8u)
                ? static_cast<uint8_t>(ifd.orientation) : 1u;
        }
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (internal::IsTiffCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!LoadTiffSourceBytes(src, data, owned)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        bool le = true;
        bool bigtiff = false;
        uint64_t ifd0 = 0;
        if (!CheckTiffHeader(data, le, bigtiff, ifd0)) return std::unexpected(DecodeError::CorruptData);

        const EndianReader rd{data, le};
        uint64_t target_ifd = 0;
        const uint32_t pages = CountPagesLoopGuarded(rd, bigtiff, ifd0, req.page_index, &target_ifd);
        if (pages == 0u || target_ifd == 0u) return std::unexpected(DecodeError::CorruptData);

        TiffIfd ifd{};
        if (!ParseIfd(rd, bigtiff, target_ifd, ifd)) return std::unexpected(DecodeError::CorruptData);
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

        if (ifd.offsets.empty() || ifd.offsets.size() != ifd.byte_counts.size()) {
            return std::unexpected(DecodeError::CorruptData);
        }

        uint32_t dst_w = ifd.width;
        uint32_t dst_h = ifd.height;
        uint32_t max_edge = req.target_max_edge;
        if (max_edge == 0u && static_cast<uint64_t>(dst_w) * dst_h * 4ull > 512ull * 1024ull * 1024ull) {
            max_edge = 4096u;
        }
        if (max_edge > 0u && (dst_w > max_edge || dst_h > max_edge)) {
            const double s = std::min(static_cast<double>(max_edge) / static_cast<double>(dst_w),
                                      static_cast<double>(max_edge) / static_cast<double>(dst_h));
            dst_w = std::max(1u, static_cast<uint32_t>(static_cast<double>(dst_w) * s + 0.5));
            dst_h = std::max(1u, static_cast<uint32_t>(static_cast<double>(dst_h) * s + 0.5));
        }

        auto res = internal::DecodeTiffBox(data, le, ifd, 0u, 0u, ifd.width, ifd.height, dst_w, dst_h,
                                           req.cancel_flag, req.is_thumbnail);
        if (!res.has_value()) return res;
        res->is_partial_preview = (dst_w < ifd.width || dst_h < ifd.height);
        return res;
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) override {
        if (internal::IsTiffCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
        if (req.dst_width == 0u || req.dst_height == 0u) return std::unexpected(DecodeError::CorruptData);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!LoadTiffSourceBytes(src, data, owned)) {
            return std::unexpected(DecodeError::CorruptData);
        }
        bool le = true, bigtiff = false;
        uint64_t ifd0 = 0;
        if (!CheckTiffHeader(data, le, bigtiff, ifd0)) return std::unexpected(DecodeError::CorruptData);

        const EndianReader rd{data, le};
        uint64_t target_ifd = 0;
        const uint32_t pages = CountPagesLoopGuarded(rd, bigtiff, ifd0, req.page_index, &target_ifd);
        if (pages == 0u || target_ifd == 0u) return std::unexpected(DecodeError::CorruptData);
        TiffIfd ifd{};
        if (!ParseIfd(rd, bigtiff, target_ifd, ifd)) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (ifd.width > kMaxTiffEdge || ifd.height > kMaxTiffEdge) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }
        if (ifd.offsets.empty() || ifd.offsets.size() != ifd.byte_counts.size()) {
            return std::unexpected(DecodeError::CorruptData);
        }
        const bool ok_comp = (ifd.compression == 1u || ifd.compression == 5u ||
                              ifd.compression == 8u || ifd.compression == 32946u || ifd.compression == 32773u);
        if (!ok_comp || (ifd.photometric > 3u && ifd.photometric != 5u) || ifd.planar_config != 1u ||
            (ifd.bps != 8u && ifd.bps != 16u) || ifd.sample_format == 3u ||
            (ifd.predictor != 1u && ifd.predictor != 2u) || ifd.spp == 0u || ifd.spp > 5u) {
            return std::unexpected(DecodeError::Declined);
        }

        auto sanitize_coord = [](float v, double fallback) noexcept -> double {
            const double d = static_cast<double>(v);
            if (!std::isfinite(d)) return fallback;
            return std::clamp(d, 0.0, 1.0);
        };
        const double l = sanitize_coord(req.norm_rect[0], 0.0);
        const double t = sanitize_coord(req.norm_rect[1], 0.0);
        const double r = std::clamp(sanitize_coord(req.norm_rect[2], 1.0), l, 1.0);
        const double b = std::clamp(sanitize_coord(req.norm_rect[3], 1.0), t, 1.0);
        const double w_d = static_cast<double>(ifd.width);
        const double h_d = static_cast<double>(ifd.height);
        const uint32_t rx = std::min<uint32_t>(ifd.width - 1u, static_cast<uint32_t>(l * w_d));
        const uint32_t ry = std::min<uint32_t>(ifd.height - 1u, static_cast<uint32_t>(t * h_d));
        const uint32_t rx1 = std::max<uint32_t>(rx + 1u, std::min<uint32_t>(ifd.width, static_cast<uint32_t>(r * w_d + 0.999)));
        const uint32_t ry1 = std::max<uint32_t>(ry + 1u, std::min<uint32_t>(ifd.height, static_cast<uint32_t>(b * h_d + 0.999)));
        return internal::DecodeTiffBox(data, le, ifd, rx, ry, rx1 - rx, ry1 - ry, req.dst_width, req.dst_height,
                                       req.cancel_flag, false);
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateTiffDecoder() {
    return std::make_unique<TiffDecoder>();
}

} // namespace qv::codecs
