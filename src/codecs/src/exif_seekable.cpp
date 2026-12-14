#include "qv_codecs/image_metadata.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace qv::codecs::detail {

namespace {

uint16_t ReadU16(const uint8_t* p, bool le) noexcept {
    return le ? static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u))
              : static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | static_cast<uint16_t>(p[1]));
}

uint32_t ReadU32(const uint8_t* p, bool le) noexcept {
    if (le) {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
               (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
    }
    return (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
}

bool ParseExifPayloadFlexible(std::span<const uint8_t> payload, ExifData& out) noexcept {
    if (payload.size() >= 14u && std::memcmp(payload.data(), "Exif\0\0", 6) == 0) {
        return ParseExifSegment(payload, out);
    }
    return ParseExifTiffBody(payload, out);
}

struct SeekableTiff {
    qv::core::SeekableByteReader& reader;
    uint64_t                      base = 0;
    uint64_t                      avail = 0;
    bool                          le = true;

    bool InBounds(uint64_t rel_off, uint64_t len) const noexcept { return rel_off <= avail && len <= (avail - rel_off); }
    bool ReadAt(uint64_t rel_off, std::span<uint8_t> dst) const noexcept { return InBounds(rel_off, dst.size()) && reader.ReadExactAt(base + rel_off, dst); }
    bool ReadU16At(uint64_t rel_off, uint16_t& out) const noexcept { uint8_t b[2]{}; if (!ReadAt(rel_off, b)) return false; out = ReadU16(b, le); return true; }
    bool ReadU32At(uint64_t rel_off, uint32_t& out) const noexcept { uint8_t b[4]{}; if (!ReadAt(rel_off, b)) return false; out = ReadU32(b, le); return true; }
    uint32_t ReadShortOrLong(uint16_t type, const uint8_t* val_ptr) const noexcept { return (type == 3u) ? ReadU16(val_ptr, le) : ((type == 4u) ? ReadU32(val_ptr, le) : 0u); }

    std::string ReadAsciiTag(uint32_t count, const uint8_t* val_ptr) const {
        if (count == 0u || count > 4096u) return {};
        if (count <= 4u) {
            size_t len = count;
            while (len > 0u && val_ptr[len - 1u] == '\0') --len;
            return std::string(qv::core::TrimAscii(std::string_view(reinterpret_cast<const char*>(val_ptr), len)));
        }
        const uint32_t off = ReadU32(val_ptr, le);
        if (!InBounds(off, count)) return {};
        std::vector<uint8_t> buf(count);
        if (!ReadAt(off, buf)) return {};
        size_t len = count;
        while (len > 0u && buf[len - 1u] == '\0') --len;
        return std::string(qv::core::TrimAscii(std::string_view(reinterpret_cast<const char*>(buf.data()), len)));
    }

    bool ReadRationalAt(uint16_t type, uint64_t rel_off, double& out_val) const noexcept {
        uint8_t b[8]{};
        if (!ReadAt(rel_off, b)) return false;
        if (type == 5u) {
            const uint32_t num = ReadU32(b, le);
            const uint32_t den = ReadU32(b + 4u, le);
            if (den == 0u) return false;
            out_val = static_cast<double>(num) / static_cast<double>(den);
            return std::isfinite(out_val);
        }
        if (type == 10u) {
            const int32_t num = static_cast<int32_t>(ReadU32(b, le));
            const int32_t den = static_cast<int32_t>(ReadU32(b + 4u, le));
            if (den == 0) return false;
            out_val = static_cast<double>(num) / static_cast<double>(den);
            return std::isfinite(out_val);
        }
        return false;
    }

    bool ReadRational(uint16_t type, const uint8_t* val_ptr, double& out_val) const noexcept {
        return ReadRationalAt(type, ReadU32(val_ptr, le), out_val);
    }

    bool ReadDmsTriple(uint16_t type, uint32_t count, const uint8_t* val_ptr, double& out_deg) const noexcept {
        if ((type != 5u && type != 10u) || count != 3u) return false;
        const uint32_t off = ReadU32(val_ptr, le);
        uint8_t b[24]{};
        if (!ReadAt(off, b)) return false;
        auto parse_r = [&](size_t boff, double& v) noexcept -> bool {
            if (type == 5u) {
                const uint32_t num = ReadU32(b + boff, le), den = ReadU32(b + boff + 4u, le);
                if (den == 0u) return false;
                v = static_cast<double>(num) / static_cast<double>(den);
            } else {
                const int32_t num = static_cast<int32_t>(ReadU32(b + boff, le));
                const int32_t den = static_cast<int32_t>(ReadU32(b + boff + 4u, le));
                if (den == 0) return false;
                v = static_cast<double>(num) / static_cast<double>(den);
            }
            return std::isfinite(v);
        };
        double d = 0.0, m = 0.0, s = 0.0;
        if (!parse_r(0u, d) || !parse_r(8u, m) || !parse_r(16u, s)) return false;
        const double deg = std::fabs(d) + (std::fabs(m) / 60.0) + (std::fabs(s) / 3600.0);
        if (!std::isfinite(deg)) return false;
        out_deg = deg;
        return true;
    }

    bool ReadIfdEntries(uint32_t ifd_off, uint16_t max_entries,
                        std::vector<uint8_t>& out_entries, uint16_t& out_count,
                        uint32_t* out_next_ifd = nullptr) const noexcept {
        uint16_t raw_cnt = 0;
        if (!ReadU16At(ifd_off, raw_cnt)) return false;
        out_count = std::min<uint16_t>(raw_cnt, max_entries);
        const uint64_t bytes = static_cast<uint64_t>(out_count) * 12u;
        if (!InBounds(static_cast<uint64_t>(ifd_off) + 2u, bytes)) {
            const uint64_t max_avail = (ifd_off + 2u <= avail) ? (avail - ifd_off - 2u) : 0u;
            out_count = static_cast<uint16_t>(max_avail / 12u);
        }
        out_entries.resize(static_cast<size_t>(out_count) * 12u);
        if (!out_entries.empty() && !ReadAt(static_cast<uint64_t>(ifd_off) + 2u, out_entries)) {
            return false;
        }
        if (out_next_ifd) {
            *out_next_ifd = 0u;
            const uint64_t next_off = static_cast<uint64_t>(ifd_off) + 2u + static_cast<uint64_t>(out_count) * 12u;
            (void)ReadU32At(next_off, *out_next_ifd);
        }
        return true;
    }
};

void ParseExifSubIfdSeekable(const SeekableTiff& st, uint32_t ifd_off, ExifData& out) noexcept {
    std::vector<uint8_t> entries;
    uint16_t num_entries = 0;
    if (!st.ReadIfdEntries(ifd_off, 512u, entries, num_entries)) return;

    for (uint16_t i = 0; i < num_entries; ++i) {
        const uint8_t* e = entries.data() + static_cast<size_t>(i) * 12u;
        const uint16_t tag = ReadU16(e, st.le);
        const uint16_t type = ReadU16(e + 2u, st.le);
        const uint32_t count = ReadU32(e + 4u, st.le);
        const uint8_t* val = e + 8u;
        switch (tag) {
            case 0x829A: (void)st.ReadRational(type, val, out.exposure_time); break;
            case 0x829D: (void)st.ReadRational(type, val, out.f_number); break;
            case 0x8822: out.exposure_program = static_cast<int16_t>(st.ReadShortOrLong(type, val)); break;
            case 0x8827: out.iso_speed = static_cast<uint16_t>(st.ReadShortOrLong(type, val)); break;
            case 0x9003: if (type == 2u) out.date_time_original = st.ReadAsciiTag(count, val); break;
            case 0x9201: out.has_shutter_speed_apex = st.ReadRational(type, val, out.shutter_speed_apex); break;
            case 0x9204: out.has_exposure_bias = st.ReadRational(type, val, out.exposure_bias); break;
            case 0x9207: out.metering_mode = static_cast<int16_t>(st.ReadShortOrLong(type, val)); break;
            case 0x9209: out.flash = static_cast<int16_t>(st.ReadShortOrLong(type, val)); break;
            case 0x920A: (void)st.ReadRational(type, val, out.focal_length); break;
            case 0x9291: if (type == 2u) out.sub_sec_time_original = st.ReadAsciiTag(count, val); break;
            case 0xA001: out.color_space = static_cast<uint16_t>(st.ReadShortOrLong(type, val)); break;
            case 0xA002: out.image_width = st.ReadShortOrLong(type, val); break;
            case 0xA003: out.image_height = st.ReadShortOrLong(type, val); break;
            case 0xA403: out.white_balance = static_cast<int16_t>(st.ReadShortOrLong(type, val)); break;
            case 0xA405: out.focal_length_35mm = static_cast<uint16_t>(st.ReadShortOrLong(type, val)); break;
            case 0xA433: if (type == 2u) out.lens_make = st.ReadAsciiTag(count, val); break;
            case 0xA434: if (type == 2u) out.lens_model = st.ReadAsciiTag(count, val); break;
            default: break;
        }
        if (st.reader.IsCancelled()) return;
    }
    if (out.exposure_time <= 0.0 && out.has_shutter_speed_apex && std::isfinite(out.shutter_speed_apex)) {
        out.exposure_time = std::pow(2.0, -std::clamp(out.shutter_speed_apex, -10.0, 20.0));
    }
}

void ParseGpsSubIfdSeekable(const SeekableTiff& st, uint32_t gps_off, ExifData& out) noexcept {
    std::vector<uint8_t> entries;
    uint16_t num_entries = 0;
    if (!st.ReadIfdEntries(gps_off, 128u, entries, num_entries)) return;

    char lat_ref = 'N', lon_ref = 'E';
    uint8_t alt_ref = 0u;
    bool has_lat = false, has_lon = false, has_alt = false;
    double lat_abs = 0.0, lon_abs = 0.0, alt_abs = 0.0;

    for (uint16_t i = 0; i < num_entries; ++i) {
        const uint8_t* e = entries.data() + static_cast<size_t>(i) * 12u;
        const uint16_t tag = ReadU16(e, st.le);
        const uint16_t type = ReadU16(e + 2u, st.le);
        const uint32_t count = ReadU32(e + 4u, st.le);
        const uint8_t* val = e + 8u;
        switch (tag) {
            case 0x0001: {
                const char c = static_cast<char>(val[0]);
                if (c == 'N' || c == 'n') lat_ref = 'N';
                else if (c == 'S' || c == 's') lat_ref = 'S';
                break;
            }
            case 0x0002: has_lat = st.ReadDmsTriple(type, count, val, lat_abs); break;
            case 0x0003: {
                const char c = static_cast<char>(val[0]);
                if (c == 'E' || c == 'e') lon_ref = 'E';
                else if (c == 'W' || c == 'w') lon_ref = 'W';
                break;
            }
            case 0x0004: has_lon = st.ReadDmsTriple(type, count, val, lon_abs); break;
            case 0x0005: alt_ref = val[0]; break;
            case 0x0006: {
                double v = 0.0;
                if ((type == 5u || type == 10u) && count >= 1u && st.ReadRational(type, val, v)) {
                    alt_abs = std::fabs(v);
                    has_alt = true;
                }
                break;
            }
            default: break;
        }
        if (st.reader.IsCancelled()) return;
    }

    if (has_lat && has_lon && lat_abs <= 90.0 && lon_abs <= 180.0) {
        out.has_gps = true;
        out.gps_latitude = (lat_ref == 'S') ? -lat_abs : lat_abs;
        out.gps_longitude = (lon_ref == 'W') ? -lon_abs : lon_abs;
        if (has_alt) {
            out.has_gps_altitude = true;
            out.gps_altitude = (alt_ref == 1u) ? -alt_abs : alt_abs;
        }
    }
}

void ParseIfd1ThumbnailSeekable(const SeekableTiff& st, uint32_t ifd1_off, ExifData& out) noexcept {
    if (ifd1_off == 0u) return;
    std::vector<uint8_t> entries;
    uint16_t num_entries = 0;
    if (!st.ReadIfdEntries(ifd1_off, 128u, entries, num_entries)) return;

    uint32_t thumb_rel = 0, thumb_len = 0;
    for (uint16_t i = 0; i < num_entries; ++i) {
        const uint8_t* e = entries.data() + static_cast<size_t>(i) * 12u;
        const uint16_t tag = ReadU16(e, st.le);
        const uint16_t type = ReadU16(e + 2u, st.le);
        if (tag == 0x0201) thumb_rel = st.ReadShortOrLong(type, e + 8u);
        else if (tag == 0x0202) thumb_len = st.ReadShortOrLong(type, e + 8u);
    }
    if (thumb_rel > 0u && thumb_len > 0u && st.InBounds(thumb_rel, thumb_len) &&
        st.base <= std::numeric_limits<uint32_t>::max() &&
        thumb_rel <= std::numeric_limits<uint32_t>::max() - static_cast<uint32_t>(st.base)) {
        out.thumb_offset = static_cast<uint32_t>(st.base + thumb_rel);
        out.thumb_length = thumb_len;
        out.has_thumbnail = true;
    }
}

constexpr uint8_t kIjgLumaZigzagSeek[64] = {
    16, 11, 12, 14, 12, 10, 16, 14, 13, 14, 18, 17, 16, 19, 24, 40,
    26, 24, 22, 22, 24, 49, 35, 37, 29, 40, 58, 51, 61, 60, 57, 51,
    56, 55, 64, 72, 92, 78, 64, 68, 87, 69, 55, 56, 80, 109, 81, 87,
    95, 98, 103, 104, 103, 62, 77, 113, 121, 112, 100, 120, 92, 101, 103, 99
};

int EstimateJpegQualitySeek(const uint16_t q[64]) noexcept {
    double ratio_sum = 0.0;
    bool all_ones = true;
    for (int i = 0; i < 64; ++i) {
        if (q[i] > 1u) all_ones = false;
        ratio_sum += static_cast<double>(q[i]) / static_cast<double>(kIjgLumaZigzagSeek[i]);
    }
    if (all_ones) return 100;
    const double scale = (ratio_sum / 64.0) * 100.0;
    const double est = (scale <= 100.0) ? (100.0 - scale * 0.5) : (5000.0 / scale);
    return std::clamp(static_cast<int>(std::lround(est)), 1, 100);
}

bool ReadNextJpegMarker(qv::core::SeekableByteReader& reader, uint8_t& out_marker) noexcept {
    uint8_t b = 0;
    while (reader.Remaining() > 0u) {
        if (!reader.ReadExact(std::span<uint8_t>(&b, 1u))) return false;
        if (b != 0xFFu) continue;
        while (b == 0xFFu) {
            if (reader.Remaining() == 0u || !reader.ReadExact(std::span<uint8_t>(&b, 1u))) return false;
        }
        out_marker = b;
        return true;
    }
    return false;
}

} // namespace

bool ParseExifTiffSeekable(qv::core::SeekableByteReader& reader, uint64_t tiff_base, ExifData& out) noexcept {
    out = ExifData{};
    if (tiff_base >= reader.Size() || reader.Size() - tiff_base < 8u) return false;
    uint8_t hdr[8]{};
    if (!reader.ReadExactAt(tiff_base, hdr)) return false;

    bool le = true;
    if (hdr[0] == 'I' && hdr[1] == 'I') le = true;
    else if (hdr[0] == 'M' && hdr[1] == 'M') le = false;
    else return false;

    if (ReadU16(hdr + 2u, le) != 42u) return false;
    const uint32_t ifd0_off = ReadU32(hdr + 4u, le);

    SeekableTiff st{reader, tiff_base, reader.Size() - tiff_base, le};
    std::vector<uint8_t> entries;
    uint16_t num_entries = 0;
    uint32_t ifd1_off = 0;
    if (!st.ReadIfdEntries(ifd0_off, 512u, entries, num_entries, &ifd1_off)) return false;

    uint32_t exif_sub_ifd = 0, gps_sub_ifd = 0;
    for (uint16_t i = 0; i < num_entries; ++i) {
        const uint8_t* e = entries.data() + static_cast<size_t>(i) * 12u;
        const uint16_t tag = ReadU16(e, le);
        const uint16_t type = ReadU16(e + 2u, le);
        const uint32_t count = ReadU32(e + 4u, le);
        const uint8_t* val = e + 8u;
        switch (tag) {
            case 0x010F: if (type == 2u) out.make = st.ReadAsciiTag(count, val); break;
            case 0x0110: if (type == 2u) out.model = st.ReadAsciiTag(count, val); break;
            case 0x0112: {
                const uint32_t ori = st.ReadShortOrLong(type, val);
                if (ori >= 1u && ori <= 8u) out.orientation = static_cast<uint8_t>(ori);
                break;
            }
            case 0x0131: if (type == 2u) out.software = st.ReadAsciiTag(count, val); break;
            case 0x0132: if (type == 2u) out.date_time = st.ReadAsciiTag(count, val); break;
            case 0x8769: exif_sub_ifd = st.ReadShortOrLong(type, val); break;
            case 0x8825: gps_sub_ifd = st.ReadShortOrLong(type, val); break;
            default: break;
        }
        if (reader.IsCancelled()) return false;
    }

    if (ifd1_off > 0u && ifd1_off != ifd0_off) ParseIfd1ThumbnailSeekable(st, ifd1_off, out);
    if (exif_sub_ifd > 0u && exif_sub_ifd != ifd0_off) ParseExifSubIfdSeekable(st, exif_sub_ifd, out);
    if (out.date_time_original.empty() && !out.date_time.empty()) out.date_time_original = out.date_time;
    if (gps_sub_ifd > 0u && gps_sub_ifd != ifd0_off) ParseGpsSubIfdSeekable(st, gps_sub_ifd, out);
    if (reader.IsCancelled()) return false;

    out.valid = true;
    return true;
}

bool ExtractExifFromJpegSeekable(qv::core::SeekableByteReader& reader,
                                 const MetadataProbeOptions& opts,
                                 ExifData& out,
                                 bool& out_oversized) noexcept {
    out = ExifData{};
    uint8_t soi[2]{};
    if (!reader.Seek(0u) || !reader.ReadExact(soi) || soi[0] != 0xFFu || soi[1] != 0xD8u) return false;

    for (uint32_t seg_idx = 0; seg_idx < 4096u; ++seg_idx) {
        uint8_t marker = 0;
        if (!ReadNextJpegMarker(reader, marker)) break;
        if (marker == 0xD9u || marker == 0xDAu) break; // EOI or SOS
        if (marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u)) continue;

        uint16_t seg_len = 0;
        if (!reader.ReadU16BE(seg_len) || seg_len < 2u) break;
        const size_t plen = static_cast<size_t>(seg_len) - 2u;
        if (plen > reader.Remaining()) break;

        if (marker == 0xE1u && plen >= 14u) {
            const uint64_t payload_pos = reader.Tell();
            uint8_t sig[6]{};
            if (!reader.ReadExact(sig)) break;
            if (std::memcmp(sig, "Exif\0\0", 6) == 0) {
                if (plen > opts.max_exif_payload_bytes) {
                    out_oversized = true;
                    return false;
                }
                std::vector<uint8_t> payload(plen);
                std::memcpy(payload.data(), sig, 6u);
                if (!reader.ReadExact(std::span<uint8_t>(payload).subspan(6u))) return false;
                if (ParseExifSegment(payload, out)) {
                    if (out.has_thumbnail && payload_pos <= std::numeric_limits<uint32_t>::max() &&
                        out.thumb_offset <= std::numeric_limits<uint32_t>::max() - static_cast<uint32_t>(payload_pos)) {
                        out.thumb_offset += static_cast<uint32_t>(payload_pos);
                    }
                    return true;
                }
                return false;
            }
            if (!reader.Seek(payload_pos + plen)) break;
        } else {
            if (!reader.Skip(plen)) break;
        }
    }
    return false;
}

bool ExtractExifFromPngSeekable(qv::core::SeekableByteReader& reader,
                                const MetadataProbeOptions& opts,
                                ExifData& out,
                                bool& out_oversized) noexcept {
    out = ExifData{};
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    uint8_t sig[8]{};
    if (!reader.Seek(0u) || !reader.ReadExact(sig) || std::memcmp(sig, kSig, 8u) != 0) return false;

    for (uint32_t chunk_idx = 0; chunk_idx < 4096u; ++chunk_idx) {
        uint32_t clen = 0;
        uint8_t ctype[4]{};
        if (!reader.ReadU32BE(clen) || !reader.ReadExact(ctype)) break;
        const uint64_t rem_chunk = static_cast<uint64_t>(clen) + 4u; // payload + CRC
        if (rem_chunk > reader.Remaining()) break;

        if (std::memcmp(ctype, "eXIf", 4u) == 0) {
            if (clen > opts.max_exif_payload_bytes) {
                out_oversized = true;
                return false;
            }
            std::vector<uint8_t> payload(clen);
            if (!reader.ReadExact(payload)) return false;
            return ParseExifPayloadFlexible(payload, out);
        }
        if (std::memcmp(ctype, "IEND", 4u) == 0) break;
        if (!reader.Skip(rem_chunk)) break;
    }
    return false;
}

bool ExtractExifFromWebPSeekable(qv::core::SeekableByteReader& reader,
                                 const MetadataProbeOptions& opts,
                                 ExifData& out,
                                 bool& out_oversized) noexcept {
    out = ExifData{};
    uint8_t hdr[12]{};
    if (!reader.Seek(0u) || !reader.ReadExact(hdr)) return false;
    if (std::memcmp(hdr, "RIFF", 4u) != 0 || std::memcmp(hdr + 8u, "WEBP", 4u) != 0) return false;

    for (uint32_t chunk_idx = 0; chunk_idx < 4096u; ++chunk_idx) {
        uint8_t fourcc[4]{};
        uint32_t clen = 0;
        if (!reader.ReadExact(fourcc) || !reader.ReadU32LE(clen)) break;
        if (clen > reader.Remaining()) break;

        if (std::memcmp(fourcc, "EXIF", 4u) == 0) {
            if (clen > opts.max_exif_payload_bytes) {
                out_oversized = true;
                return false;
            }
            std::vector<uint8_t> payload(clen);
            if (!reader.ReadExact(payload)) return false;
            return ParseExifPayloadFlexible(payload, out);
        }
        const uint64_t step = static_cast<uint64_t>(clen) + (clen & 1u);
        if (!reader.Skip(step)) break;
    }
    return false;
}

void ProbeJpegStructureSeekable(qv::core::SeekableByteReader& reader, ImageMetadata& out) {
    uint8_t soi[2]{};
    if (!reader.Seek(0u) || !reader.ReadExact(soi) || soi[0] != 0xFFu || soi[1] != 0xD8u) return;

    bool has_dqt0 = false, has_sof = false;
    uint16_t dqt0[64]{};

    for (uint32_t seg_idx = 0; seg_idx < 4096u && !(has_dqt0 && has_sof); ++seg_idx) {
        uint8_t marker = 0;
        if (!ReadNextJpegMarker(reader, marker)) break;
        if (marker == 0xD9u || marker == 0xDAu) break;
        if (marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u)) continue;

        uint16_t seg_len = 0;
        if (!reader.ReadU16BE(seg_len) || seg_len < 2u) break;
        const size_t plen = static_cast<size_t>(seg_len) - 2u;
        if (plen > reader.Remaining()) break;

        const bool is_sof = (marker >= 0xC0u && marker <= 0xC3u) || (marker >= 0xC5u && marker <= 0xC7u) ||
                            (marker >= 0xC9u && marker <= 0xCBu) || (marker >= 0xCDu && marker <= 0xCFu);
        if ((marker == 0xDBu && !has_dqt0) || (is_sof && !has_sof)) {
            std::vector<uint8_t> seg(plen);
            if (!reader.ReadExact(seg)) break;
            if (marker == 0xDBu) {
                size_t p = 0u;
                while (p < plen) {
                    const uint8_t pq_tq = seg[p++];
                    const uint8_t prec = (pq_tq >> 4u) & 0x0Fu, tq = pq_tq & 0x0Fu;
                    const size_t tbytes = (prec == 0u) ? 64u : 128u;
                    if (p + tbytes > plen) break;
                    if (tq == 0u) {
                        for (int i = 0; i < 64; ++i) {
                            dqt0[i] = (prec == 0u) ? seg[p + i] : ReadU16(seg.data() + p + i * 2u, false);
                        }
                        has_dqt0 = true;
                        break;
                    }
                    p += tbytes;
                }
            } else {
                has_sof = true;
                if (marker == 0xC2u || marker == 0xCAu) out.is_progressive = true;
                if (plen >= 6u) {
                    out.bit_depth = seg[0];
                    out.height = ReadU16(seg.data() + 1u, false);
                    out.width = ReadU16(seg.data() + 3u, false);
                    out.channels = seg[5];
                    if (out.channels == 1u) {
                        out.chroma_subsampling_utf8 = "Gray";
                    } else if (out.channels >= 3u && plen >= 15u) {
                        const uint8_t h0 = (seg[7] >> 4u) & 0x0Fu, v0 = seg[7] & 0x0Fu;
                        const uint8_t h1 = (seg[10] >> 4u) & 0x0Fu, v1 = seg[10] & 0x0Fu;
                        if (h1 > 0u && v1 > 0u) {
                            const uint8_t hr = h0 / h1, vr = v0 / v1;
                            if (hr == 1u && vr == 1u) out.chroma_subsampling_utf8 = "4:4:4";
                            else if (hr == 2u && vr == 1u) out.chroma_subsampling_utf8 = "4:2:2";
                            else if (hr == 2u && vr == 2u) out.chroma_subsampling_utf8 = "4:2:0";
                            else if (hr == 1u && vr == 2u) out.chroma_subsampling_utf8 = "4:4:0";
                        }
                    }
                }
            }
        } else {
            if (!reader.Skip(plen)) break;
        }
    }

    out.format_details_utf8 = "JPEG";
    if (!out.chroma_subsampling_utf8.empty()) {
        out.format_details_utf8 += ' ';
        out.format_details_utf8 += out.chroma_subsampling_utf8;
    }
    if (has_dqt0) {
        out.estimated_quality = EstimateJpegQualitySeek(dqt0);
        if (out.estimated_quality > 0) {
            char qbuf[16]{};
            std::snprintf(qbuf, sizeof(qbuf), " Q~%d", out.estimated_quality);
            out.format_details_utf8 += qbuf;
        }
    }
    if (out.is_progressive) out.format_details_utf8 += " Prog";
}

} // namespace qv::codecs::detail
