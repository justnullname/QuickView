#include "qv_codecs/exif_parser.h"
#include "qv_codecs/image_metadata.h"
#include "qv_core/seekable_byte_reader.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

namespace qv::codecs::detail {

namespace {

uint16_t ReadU16BE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
}

uint32_t ReadU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
}

uint64_t ReadU64BE(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(ReadU32BE(p)) << 32u) | static_cast<uint64_t>(ReadU32BE(p + 4u));
}

bool InBounds(size_t total, size_t off, size_t len) noexcept {
    return off <= total && len <= (total - off);
}

uint64_t ReadSizedBE(const uint8_t* p, uint8_t nbytes) noexcept {
    uint64_t v = 0;
    for (uint8_t i = 0; i < nbytes; ++i) v = (v << 8u) | p[i];
    return v;
}

bool ParseExifBoxPayload(std::span<const uint8_t> payload, ExifData& out) noexcept {
    if (payload.size() < 12u) return false;
    const uint32_t tiff_off = ReadU32BE(payload.data());
    const size_t body_start = 4u;
    auto parse_flex = [&](std::span<const uint8_t> s) noexcept -> bool {
        if (s.size() >= 14u && std::memcmp(s.data(), "Exif\0\0", 6) == 0) {
            return ParseExifSegment(s, out);
        }
        return ParseExifTiffBody(s, out);
    };
    if (tiff_off <= payload.size() - body_start) {
        if (parse_flex(payload.subspan(body_start + tiff_off))) return true;
    }
    return parse_flex(payload.subspan(body_start));
}

bool ParseIsobmffBoxHeader(std::span<const uint8_t> buf, size_t pos,
                           uint8_t out_type[4], size_t& out_payload_off, size_t& out_end) noexcept {
    if (!InBounds(buf.size(), pos, 8u)) return false;
    uint64_t sz = ReadU32BE(buf.data() + pos);
    std::memcpy(out_type, buf.data() + pos + 4u, 4);
    size_t hdr = 8u;
    if (sz == 1u) {
        if (!InBounds(buf.size(), pos, 16u)) return false;
        sz = ReadU64BE(buf.data() + pos + 8u);
        hdr = 16u;
    } else if (sz == 0u) {
        sz = buf.size() - pos;
    }
    if (sz < hdr || sz > buf.size() - pos) return false;
    out_payload_off = pos + hdr;
    out_end = pos + static_cast<size_t>(sz);
    return true;
}

bool FindExifItemIdInIinf(std::span<const uint8_t> iinf, uint32_t& out_item_id) noexcept {
    if (iinf.size() < 6u) return false;
    const uint8_t ver = iinf[0];
    size_t pos = (ver == 0u) ? 6u : 8u;
    if (pos > iinf.size()) return false;
    const uint32_t count = (ver == 0u) ? ReadU16BE(iinf.data() + 4u) : ReadU32BE(iinf.data() + 4u);
    const uint32_t capped = std::min<uint32_t>(count, 256u);
    for (uint32_t i = 0; i < capped; ++i) {
        uint8_t btype[4]{};
        size_t poff = 0, bend = 0;
        if (!ParseIsobmffBoxHeader(iinf, pos, btype, poff, bend)) break;
        pos = bend;
        if (std::memcmp(btype, "infe", 4) != 0 || bend - poff < 12u) continue;
        const uint8_t* p = iinf.data() + poff;
        if (p[0] == 2u && bend - poff >= 12u && std::memcmp(p + 8u, "Exif", 4) == 0) {
            out_item_id = ReadU16BE(p + 4u);
            return true;
        }
        if (p[0] == 3u && bend - poff >= 14u && std::memcmp(p + 10u, "Exif", 4) == 0) {
            out_item_id = ReadU32BE(p + 4u);
            return true;
        }
    }
    return false;
}

bool FindItemExtentInIloc(std::span<const uint8_t> iloc, uint32_t target_id,
                          uint64_t& out_off, uint64_t& out_len) noexcept {
    if (iloc.size() < 8u) return false;
    const uint8_t ver = iloc[0];
    const uint8_t off_sz = (iloc[4] >> 4u) & 0x0Fu;
    const uint8_t len_sz = iloc[4] & 0x0Fu;
    const uint8_t base_sz = (iloc[5] >> 4u) & 0x0Fu;
    const uint8_t idx_sz = (ver == 1u || ver == 2u) ? (iloc[5] & 0x0Fu) : 0u;
    if (off_sz > 8u || len_sz > 8u || base_sz > 8u || idx_sz > 8u) return false;

    size_t pos = 6u;
    uint32_t item_count = 0;
    if (ver < 2u) {
        if (!InBounds(iloc.size(), pos, 2u)) return false;
        item_count = ReadU16BE(iloc.data() + pos);
        pos += 2u;
    } else if (ver == 2u) {
        if (!InBounds(iloc.size(), pos, 4u)) return false;
        item_count = ReadU32BE(iloc.data() + pos);
        pos += 4u;
    } else {
        return false;
    }

    const uint32_t capped = std::min<uint32_t>(item_count, 512u);
    for (uint32_t i = 0; i < capped; ++i) {
        uint32_t item_id = 0;
        if (ver < 2u) {
            if (!InBounds(iloc.size(), pos, 2u)) return false;
            item_id = ReadU16BE(iloc.data() + pos);
            pos += 2u;
        } else {
            if (!InBounds(iloc.size(), pos, 4u)) return false;
            item_id = ReadU32BE(iloc.data() + pos);
            pos += 4u;
        }
        uint8_t method = 0;
        if (ver == 1u || ver == 2u) {
            if (!InBounds(iloc.size(), pos, 2u)) return false;
            method = iloc[pos + 1u] & 0x0Fu;
            pos += 2u;
        }
        if (!InBounds(iloc.size(), pos, static_cast<size_t>(2u + base_sz + 2u))) return false;
        pos += 2u;
        const uint64_t base_off = ReadSizedBE(iloc.data() + pos, base_sz);
        pos += base_sz;
        const uint16_t ext_cnt = ReadU16BE(iloc.data() + pos);
        pos += 2u;
        const size_t ext_stride = static_cast<size_t>(idx_sz + off_sz + len_sz);
        if (!InBounds(iloc.size(), pos, static_cast<size_t>(ext_cnt) * ext_stride)) return false;
        if (item_id == target_id && method == 0u && ext_cnt >= 1u) {
            const uint8_t* ep = iloc.data() + pos + idx_sz;
            const uint64_t rel_off = ReadSizedBE(ep, off_sz);
            if (rel_off > std::numeric_limits<uint64_t>::max() - base_off) return false;
            out_off = base_off + rel_off;
            out_len = ReadSizedBE(ep + off_sz, len_sz);
            return out_len >= 12u;
        }
        pos += static_cast<size_t>(ext_cnt) * ext_stride;
    }
    return false;
}

} // namespace

bool ExtractExifFromIsobmffOrJxl(std::span<const uint8_t> head, ExifData& out) noexcept {
    size_t pos = 0u;
    std::span<const uint8_t> iinf_span{};
    std::span<const uint8_t> iloc_span{};

    while (pos < head.size()) {
        uint8_t btype[4]{};
        size_t poff = 0, bend = 0;
        if (!ParseIsobmffBoxHeader(head, pos, btype, poff, bend)) break;
        pos = bend;

        if (std::memcmp(btype, "Exif", 4) == 0) {
            if (ParseExifBoxPayload(head.subspan(poff, bend - poff), out)) return true;
        } else if (std::memcmp(btype, "meta", 4) == 0 && bend - poff >= 12u) {
            size_t cpos = poff + 4u;
            while (cpos < bend) {
                uint8_t ctype[4]{};
                size_t cpoff = 0, cbend = 0;
                if (!ParseIsobmffBoxHeader(head.subspan(0, bend), cpos, ctype, cpoff, cbend)) break;
                cpos = cbend;
                if (std::memcmp(ctype, "iinf", 4) == 0) iinf_span = head.subspan(cpoff, cbend - cpoff);
                else if (std::memcmp(ctype, "iloc", 4) == 0) iloc_span = head.subspan(cpoff, cbend - cpoff);
                else if (std::memcmp(ctype, "Exif", 4) == 0) {
                    if (ParseExifBoxPayload(head.subspan(cpoff, cbend - cpoff), out)) return true;
                }
            }
        }
    }

    uint32_t exif_id = 0;
    uint64_t ext_off = 0, ext_len = 0;
    if (!iinf_span.empty() && !iloc_span.empty() &&
        FindExifItemIdInIinf(iinf_span, exif_id) &&
        FindItemExtentInIloc(iloc_span, exif_id, ext_off, ext_len) &&
        ext_off <= head.size() && ext_len <= head.size() - ext_off) {
        return ParseExifBoxPayload(head.subspan(static_cast<size_t>(ext_off), static_cast<size_t>(ext_len)), out);
    }
    return false;
}

bool ParseIsobmffBoxHeaderSeekable(qv::core::SeekableByteReader& reader, uint64_t pos, uint64_t limit_end,
                                   uint8_t out_type[4], uint64_t& out_payload_off, uint64_t& out_end) noexcept {
    if (pos > limit_end || limit_end - pos < 8u) return false;
    if (!reader.Seek(pos)) return false;
    uint32_t sz32 = 0;
    if (!reader.ReadU32BE(sz32) || !reader.ReadExact(std::span<uint8_t>(out_type, 4u))) return false;
    uint64_t sz = sz32;
    uint64_t hdr = 8u;
    if (sz == 1u) {
        if (limit_end - pos < 16u || !reader.ReadU64BE(sz)) return false;
        hdr = 16u;
    } else if (sz == 0u) {
        sz = limit_end - pos;
    }
    if (sz < hdr || sz > limit_end - pos) return false;
    out_payload_off = pos + hdr;
    out_end = pos + sz;
    return true;
}

bool ExtractExifFromIsobmffOrJxlSeekable(qv::core::SeekableByteReader& reader,
                                         const MetadataProbeOptions& opts,
                                         ExifData& out,
                                         bool& out_oversized) noexcept {
    out = ExifData{};
    const uint64_t total = reader.Size();
    uint64_t pos = 0u;
    std::vector<uint8_t> iinf_buf;
    std::vector<uint8_t> iloc_buf;
    static constexpr uint64_t kMaxMetaChildBytes = 256u * 1024u;

    for (uint32_t box_idx = 0; box_idx < 1024u && pos < total; ++box_idx) {
        uint8_t btype[4]{};
        uint64_t poff = 0, bend = 0;
        if (!ParseIsobmffBoxHeaderSeekable(reader, pos, total, btype, poff, bend)) break;
        pos = bend;

        if (std::memcmp(btype, "Exif", 4u) == 0) {
            const uint64_t plen = bend - poff;
            if (plen > opts.max_exif_payload_bytes) {
                out_oversized = true;
                return false;
            }
            std::vector<uint8_t> payload(static_cast<size_t>(plen));
            if (reader.Seek(poff) && reader.ReadExact(payload) && ParseExifBoxPayload(payload, out)) {
                return true;
            }
        } else if (std::memcmp(btype, "meta", 4u) == 0 && bend - poff >= 12u) {
            uint64_t cpos = poff + 4u; // FullBox version + flags
            for (uint32_t child_idx = 0; child_idx < 512u && cpos < bend; ++child_idx) {
                uint8_t ctype[4]{};
                uint64_t cpoff = 0, cbend = 0;
                if (!ParseIsobmffBoxHeaderSeekable(reader, cpos, bend, ctype, cpoff, cbend)) break;
                cpos = cbend;
                const uint64_t clen = cbend - cpoff;

                if (std::memcmp(ctype, "iinf", 4u) == 0 && clen <= kMaxMetaChildBytes) {
                    iinf_buf.resize(static_cast<size_t>(clen));
                    if (!reader.Seek(cpoff) || !reader.ReadExact(iinf_buf)) iinf_buf.clear();
                } else if (std::memcmp(ctype, "iloc", 4u) == 0 && clen <= kMaxMetaChildBytes) {
                    iloc_buf.resize(static_cast<size_t>(clen));
                    if (!reader.Seek(cpoff) || !reader.ReadExact(iloc_buf)) iloc_buf.clear();
                } else if (std::memcmp(ctype, "Exif", 4u) == 0) {
                    if (clen > opts.max_exif_payload_bytes) {
                        out_oversized = true;
                        return false;
                    }
                    std::vector<uint8_t> payload(static_cast<size_t>(clen));
                    if (reader.Seek(cpoff) && reader.ReadExact(payload) && ParseExifBoxPayload(payload, out)) {
                        return true;
                    }
                }
            }
        }
    }

    uint32_t exif_id = 0;
    uint64_t ext_off = 0, ext_len = 0;
    if (!iinf_buf.empty() && !iloc_buf.empty() &&
        FindExifItemIdInIinf(iinf_buf, exif_id) &&
        FindItemExtentInIloc(iloc_buf, exif_id, ext_off, ext_len)) {
        if (ext_len > opts.max_exif_payload_bytes) {
            out_oversized = true;
            return false;
        }
        if (ext_off <= total && ext_len <= total - ext_off) {
            std::vector<uint8_t> payload(static_cast<size_t>(ext_len));
            if (reader.Seek(ext_off) && reader.ReadExact(payload)) {
                return ParseExifBoxPayload(payload, out);
            }
        }
    }
    return false;
}

} // namespace qv::codecs::detail
