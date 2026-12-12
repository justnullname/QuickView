#include "qv_codecs/exif_parser.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace qv::codecs {

namespace detail {
void ParseGpsSubIfd(const uint8_t* tiff_data, size_t tiff_size, bool le,
                    uint32_t gps_ifd_off, ExifData& out) noexcept;
} // namespace detail

namespace {

uint16_t ReadU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint16_t ReadU16BE(const uint8_t* p) noexcept {
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

uint32_t ReadU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t ReadU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint16_t ReadU16(const uint8_t* p, bool le) noexcept {
    return le ? ReadU16LE(p) : ReadU16BE(p);
}

uint32_t ReadU32(const uint8_t* p, bool le) noexcept {
    return le ? ReadU32LE(p) : ReadU32BE(p);
}

struct TiffView {
    const uint8_t* data = nullptr;
    size_t         size = 0;
    bool           le = true;

    bool InBounds(size_t off, size_t len) const noexcept {
        return off <= size && len <= (size - off);
    }
};

std::string ReadAsciiTag(const TiffView& tv, uint32_t count, const uint8_t* entry_val_ptr) {
    if (count == 0 || count > 4096u) return {};
    const uint8_t* src = nullptr;
    if (count <= 4u) {
        src = entry_val_ptr;
    } else {
        const uint32_t off = ReadU32(entry_val_ptr, tv.le);
        if (!tv.InBounds(off, count)) return {};
        src = tv.data + off;
    }
    size_t len = count;
    while (len > 0 && src[len - 1] == '\0') --len;
    std::string_view sv(reinterpret_cast<const char*>(src), len);
    return std::string(qv::core::TrimAscii(sv));
}

bool ReadRational(const TiffView& tv, uint16_t type, const uint8_t* entry_val_ptr, double& out_val) noexcept {
    const uint32_t off = ReadU32(entry_val_ptr, tv.le);
    if (!tv.InBounds(off, 8u)) return false;
    if (type == 5u) { // Unsigned rational
        const uint32_t num = ReadU32(tv.data + off, tv.le);
        const uint32_t den = ReadU32(tv.data + off + 4u, tv.le);
        if (den == 0u) return false;
        out_val = static_cast<double>(num) / static_cast<double>(den);
        return true;
    }
    if (type == 10u) { // Signed rational
        const int32_t num = static_cast<int32_t>(ReadU32(tv.data + off, tv.le));
        const int32_t den = static_cast<int32_t>(ReadU32(tv.data + off + 4u, tv.le));
        if (den == 0) return false;
        out_val = static_cast<double>(num) / static_cast<double>(den);
        return true;
    }
    return false;
}

uint32_t ReadShortOrLong(const TiffView& tv, uint16_t type, const uint8_t* entry_val_ptr) noexcept {
    if (type == 3u) return ReadU16(entry_val_ptr, tv.le);
    if (type == 4u) return ReadU32(entry_val_ptr, tv.le);
    return 0u;
}

void ParseExifSubIfd(const TiffView& tv, uint32_t ifd_off, ExifData& out) noexcept {
    if (!tv.InBounds(ifd_off, 2u)) return;
    const uint16_t num_entries = std::min<uint16_t>(ReadU16(tv.data + ifd_off, tv.le), 512u);
    size_t pos = static_cast<size_t>(ifd_off) + 2u;

    for (uint16_t i = 0; i < num_entries; ++i, pos += 12u) {
        if (!tv.InBounds(pos, 12u)) break;
        const uint8_t* e = tv.data + pos;
        const uint16_t tag = ReadU16(e, tv.le);
        const uint16_t type = ReadU16(e + 2, tv.le);
        const uint32_t count = ReadU32(e + 4, tv.le);
        const uint8_t* val_ptr = e + 8;

        switch (tag) {
            case 0x829A: // ExposureTime
                (void)ReadRational(tv, type, val_ptr, out.exposure_time);
                break;
            case 0x829D: // FNumber
                (void)ReadRational(tv, type, val_ptr, out.f_number);
                break;
            case 0x8822: // ExposureProgram
                out.exposure_program = static_cast<int16_t>(ReadShortOrLong(tv, type, val_ptr));
                break;
            case 0x8827: // ISOSpeedRatings
                out.iso_speed = static_cast<uint16_t>(ReadShortOrLong(tv, type, val_ptr));
                break;
            case 0x9003: // DateTimeOriginal
                if (type == 2u) out.date_time_original = ReadAsciiTag(tv, count, val_ptr);
                break;
            case 0x9201: // ShutterSpeedValue (APEX Tv)
                out.has_shutter_speed_apex = ReadRational(tv, type, val_ptr, out.shutter_speed_apex);
                break;
            case 0x9204: // ExposureBiasValue
                out.has_exposure_bias = ReadRational(tv, type, val_ptr, out.exposure_bias);
                break;
            case 0x9207: // MeteringMode
                out.metering_mode = static_cast<int16_t>(ReadShortOrLong(tv, type, val_ptr));
                break;
            case 0x9209: // Flash
                out.flash = static_cast<int16_t>(ReadShortOrLong(tv, type, val_ptr));
                break;
            case 0x920A: // FocalLength
                (void)ReadRational(tv, type, val_ptr, out.focal_length);
                break;
            case 0x9291: // SubSecTimeOriginal
                if (type == 2u) out.sub_sec_time_original = ReadAsciiTag(tv, count, val_ptr);
                break;
            case 0xA001: // ColorSpace
                out.color_space = static_cast<uint16_t>(ReadShortOrLong(tv, type, val_ptr));
                break;
            case 0xA002: // PixelXDimension
                out.image_width = ReadShortOrLong(tv, type, val_ptr);
                break;
            case 0xA003: // PixelYDimension
                out.image_height = ReadShortOrLong(tv, type, val_ptr);
                break;
            case 0xA403: // WhiteBalance
                out.white_balance = static_cast<int16_t>(ReadShortOrLong(tv, type, val_ptr));
                break;
            case 0xA405: // FocalLengthIn35mmFilm
                out.focal_length_35mm = static_cast<uint16_t>(ReadShortOrLong(tv, type, val_ptr));
                break;
            case 0xA433: // LensMake
                if (type == 2u) out.lens_make = ReadAsciiTag(tv, count, val_ptr);
                break;
            case 0xA434: // LensModel
                if (type == 2u) out.lens_model = ReadAsciiTag(tv, count, val_ptr);
                break;
            default:
                break;
        }
    }

    // APEX ShutterSpeedValue (0x9201) fallback when ExposureTime (0x829A) is absent: T = 2^(-Tv).
    if (out.exposure_time <= 0.0 && out.has_shutter_speed_apex && std::isfinite(out.shutter_speed_apex)) {
        const double clamped_tv = std::clamp(out.shutter_speed_apex, -10.0, 20.0);
        out.exposure_time = std::pow(2.0, -clamped_tv);
    }
}

void ParseIfd1Thumbnail(const TiffView& tv, uint32_t ifd1_off, size_t tiff_base_in_jpeg, ExifData& out) noexcept {
    if (ifd1_off == 0u || !tv.InBounds(ifd1_off, 2u)) return;
    const uint16_t num_entries = std::min<uint16_t>(ReadU16(tv.data + ifd1_off, tv.le), 128u);
    size_t pos = static_cast<size_t>(ifd1_off) + 2u;

    uint32_t thumb_rel_off = 0;
    uint32_t thumb_len = 0;
    for (uint16_t i = 0; i < num_entries; ++i, pos += 12u) {
        if (!tv.InBounds(pos, 12u)) break;
        const uint8_t* e = tv.data + pos;
        const uint16_t tag = ReadU16(e, tv.le);
        const uint16_t type = ReadU16(e + 2, tv.le);
        const uint8_t* val_ptr = e + 8;

        if (tag == 0x0201) { // JPEGInterchangeFormat
            thumb_rel_off = ReadShortOrLong(tv, type, val_ptr);
        } else if (tag == 0x0202) { // JPEGInterchangeFormatLength
            thumb_len = ReadShortOrLong(tv, type, val_ptr);
        }
    }

    if (thumb_rel_off > 0u && thumb_len > 0u && tv.InBounds(thumb_rel_off, thumb_len) &&
        tiff_base_in_jpeg <= std::numeric_limits<uint32_t>::max() &&
        thumb_rel_off <= std::numeric_limits<uint32_t>::max() - tiff_base_in_jpeg) {
        out.thumb_offset = static_cast<uint32_t>(tiff_base_in_jpeg + thumb_rel_off);
        out.thumb_length = thumb_len;
        out.has_thumbnail = true;
    }
}

bool ParseTiffBody(std::span<const uint8_t> tiff_bytes, size_t tiff_base_in_jpeg, ExifData& out) noexcept {
    if (tiff_bytes.size() < 8u) return false;
    bool le = true;
    if (tiff_bytes[0] == 'I' && tiff_bytes[1] == 'I') {
        le = true;
    } else if (tiff_bytes[0] == 'M' && tiff_bytes[1] == 'M') {
        le = false;
    } else {
        return false;
    }

    if (ReadU16(tiff_bytes.data() + 2, le) != 42u) return false;
    const uint32_t ifd0_off = ReadU32(tiff_bytes.data() + 4, le);

    TiffView tv{tiff_bytes.data(), tiff_bytes.size(), le};
    if (!tv.InBounds(ifd0_off, 2u)) return false;

    const uint16_t num_entries = std::min<uint16_t>(ReadU16(tv.data + ifd0_off, le), 512u);
    size_t pos = static_cast<size_t>(ifd0_off) + 2u;
    uint32_t exif_sub_ifd = 0;
    uint32_t gps_sub_ifd = 0;

    for (uint16_t i = 0; i < num_entries; ++i, pos += 12u) {
        if (!tv.InBounds(pos, 12u)) break;
        const uint8_t* e = tv.data + pos;
        const uint16_t tag = ReadU16(e, le);
        const uint16_t type = ReadU16(e + 2, le);
        const uint32_t count = ReadU32(e + 4, le);
        const uint8_t* val_ptr = e + 8;

        switch (tag) {
            case 0x010F: // Make
                if (type == 2u) out.make = ReadAsciiTag(tv, count, val_ptr);
                break;
            case 0x0110: // Model
                if (type == 2u) out.model = ReadAsciiTag(tv, count, val_ptr);
                break;
            case 0x0112: { // Orientation
                const uint32_t ori = ReadShortOrLong(tv, type, val_ptr);
                if (ori >= 1u && ori <= 8u) out.orientation = static_cast<uint8_t>(ori);
                break;
            }
            case 0x0131: // Software
                if (type == 2u) out.software = ReadAsciiTag(tv, count, val_ptr);
                break;
            case 0x0132: // DateTime (fallback when DateTimeOriginal is absent)
                if (type == 2u) out.date_time = ReadAsciiTag(tv, count, val_ptr);
                break;
            case 0x8769: // ExifOffset SubIFD
                exif_sub_ifd = ReadShortOrLong(tv, type, val_ptr);
                break;
            case 0x8825: // GPSInfo SubIFD
                gps_sub_ifd = ReadShortOrLong(tv, type, val_ptr);
                break;
            default:
                break;
        }
    }

    // Next IFD pointer (IFD1 thumbnail) sits immediately after IFD0 entries.
    if (tv.InBounds(pos, 4u)) {
        const uint32_t ifd1_off = ReadU32(tv.data + pos, le);
        if (ifd1_off != ifd0_off) {
            ParseIfd1Thumbnail(tv, ifd1_off, tiff_base_in_jpeg, out);
        }
    }

    if (exif_sub_ifd > 0u && exif_sub_ifd != ifd0_off) {
        ParseExifSubIfd(tv, exif_sub_ifd, out);
    }

    if (out.date_time_original.empty() && !out.date_time.empty()) {
        out.date_time_original = out.date_time;
    }

    if (gps_sub_ifd > 0u && gps_sub_ifd != ifd0_off) {
        detail::ParseGpsSubIfd(tv.data, tv.size, tv.le, gps_sub_ifd, out);
    }

    out.valid = true;
    return true;
}

bool ProbeJpegHeader(std::span<const uint8_t> buf, FastHeaderProbe& out) noexcept {
    if (buf.size() < 4u || buf[0] != 0xFF || buf[1] != 0xD8) return false;
    size_t pos = 2u;
    bool got_dim = false;
    bool got_exif = false;

    while (pos + 4u <= buf.size()) {
        if (buf[pos] != 0xFF) {
            ++pos;
            continue;
        }
        while (pos < buf.size() && buf[pos] == 0xFF) ++pos;
        if (pos >= buf.size()) break;
        const uint8_t marker = buf[pos++];
        if (marker == 0xD9 || marker == 0xDA) break; // EOI or SOS
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;

        if (pos + 2u > buf.size()) break;
        const uint16_t seg_len = ReadU16BE(buf.data() + pos);
        if (seg_len < 2u || pos + seg_len > buf.size()) break;

        // SOF0..SOF3, SOF5..SOF7, SOF9..SOF11, SOF13..SOF15
        const bool is_sof =
            (marker >= 0xC0 && marker <= 0xC3) ||
            (marker >= 0xC5 && marker <= 0xC7) ||
            (marker >= 0xC9 && marker <= 0xCB) ||
            (marker >= 0xCD && marker <= 0xCF);
        if (is_sof && seg_len >= 7u) {
            out.height = ReadU16BE(buf.data() + pos + 3u);
            out.width = ReadU16BE(buf.data() + pos + 5u);
            got_dim = (out.width > 0u && out.height > 0u);
        } else if (marker == 0xE1 && !got_exif && seg_len > 8u) {
            ExifData exif{};
            if (ParseExifSegment(buf.subspan(pos + 2u, seg_len - 2u), exif)) {
                out.exif_orientation = exif.orientation;
                got_exif = true;
            }
        }

        if (got_dim && got_exif) break;
        pos += seg_len;
    }

    out.valid = got_dim;
    return got_dim;
}

bool ProbeWebPHeader(std::span<const uint8_t> buf, FastHeaderProbe& out) noexcept {
    if (buf.size() < 30u) return false;
    if (std::memcmp(buf.data(), "RIFF", 4) != 0 || std::memcmp(buf.data() + 8, "WEBP", 4) != 0) {
        return false;
    }
    const uint8_t* chunk = buf.data() + 12;
    if (std::memcmp(chunk, "VP8X", 4) == 0) {
        out.width = 1u + (static_cast<uint32_t>(chunk[12]) | (static_cast<uint32_t>(chunk[13]) << 8) |
                          (static_cast<uint32_t>(chunk[14]) << 16));
        out.height = 1u + (static_cast<uint32_t>(chunk[15]) | (static_cast<uint32_t>(chunk[16]) << 8) |
                           (static_cast<uint32_t>(chunk[17]) << 16));
        out.valid = (out.width > 0u && out.height > 0u);
        return out.valid;
    }
    if (std::memcmp(chunk, "VP8 ", 4) == 0 && buf.size() >= 30u) {
        if (chunk[11] == 0x9D && chunk[12] == 0x01 && chunk[13] == 0x2A) {
            out.width = static_cast<uint32_t>(ReadU16LE(chunk + 14) & 0x3FFFu);
            out.height = static_cast<uint32_t>(ReadU16LE(chunk + 16) & 0x3FFFu);
            out.valid = (out.width > 0u && out.height > 0u);
            return out.valid;
        }
    }
    if (std::memcmp(chunk, "VP8L", 4) == 0 && buf.size() >= 25u && chunk[8] == 0x2F) {
        const uint32_t bits = ReadU32LE(chunk + 9);
        out.width = (bits & 0x3FFFu) + 1u;
        out.height = ((bits >> 14) & 0x3FFFu) + 1u;
        out.valid = (out.width > 0u && out.height > 0u);
        return out.valid;
    }
    return false;
}

} // namespace

bool ParseExifTiffBody(std::span<const uint8_t> tiff_bytes, ExifData& out_exif) noexcept {
    out_exif = ExifData{};
    return ParseTiffBody(tiff_bytes, 0u, out_exif);
}

bool ParseExifSegment(std::span<const uint8_t> exif_segment, ExifData& out_exif) noexcept {
    out_exif = ExifData{};
    if (exif_segment.size() < 14u) return false;
    if (std::memcmp(exif_segment.data(), "Exif\0\0", 6) != 0) return false;
    return ParseTiffBody(exif_segment.subspan(6u), 6u, out_exif);
}

bool ParseExifFromJpeg(std::span<const uint8_t> jpeg_bytes, ExifData& out_exif) noexcept {
    out_exif = ExifData{};
    if (jpeg_bytes.size() < 4u || jpeg_bytes[0] != 0xFF || jpeg_bytes[1] != 0xD8) {
        return false;
    }
    size_t pos = 2u;
    while (pos + 4u <= jpeg_bytes.size()) {
        if (jpeg_bytes[pos] != 0xFF) {
            ++pos;
            continue;
        }
        while (pos < jpeg_bytes.size() && jpeg_bytes[pos] == 0xFF) ++pos;
        if (pos >= jpeg_bytes.size()) break;
        const uint8_t marker = jpeg_bytes[pos++];
        if (marker == 0xD9 || marker == 0xDA) break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;

        if (pos + 2u > jpeg_bytes.size()) break;
        const uint16_t seg_len = ReadU16BE(jpeg_bytes.data() + pos);
        if (seg_len < 2u || pos + seg_len > jpeg_bytes.size()) break;

        if (marker == 0xE1 && seg_len > 8u) {
            const size_t payload_off = pos + 2u;
            const size_t payload_len = static_cast<size_t>(seg_len) - 2u;
            if (payload_len >= 14u && std::memcmp(jpeg_bytes.data() + payload_off, "Exif\0\0", 6) == 0) {
                const size_t tiff_base = payload_off + 6u;
                return ParseTiffBody(jpeg_bytes.subspan(tiff_base, payload_len - 6u), tiff_base, out_exif);
            }
        }
        pos += seg_len;
    }
    return false;
}

FastHeaderProbe ProbeImageHeaderFast(qv::core::IByteSource& src, std::string_view ext_utf8) noexcept {
    (void)ext_utf8;
    FastHeaderProbe out{};
    const uint64_t total = src.Size();
    if (total < 12u) return out;

    const size_t probe_len = static_cast<size_t>(std::min<uint64_t>(total, 65536ull));
    std::vector<uint8_t> heap_buf;
    std::span<const uint8_t> view;
    if (src.IsMapped() && src.MappedView().size() >= probe_len) {
        view = src.MappedView().subspan(0, probe_len);
    } else {
        heap_buf.resize(probe_len);
        const size_t rd = src.ReadAt(0, std::span<uint8_t>(heap_buf.data(), probe_len));
        view = std::span<const uint8_t>(heap_buf.data(), rd);
    }
    if (view.size() < 12u) return out;

    // JPEG
    if (view[0] == 0xFF && view[1] == 0xD8) {
        (void)ProbeJpegHeader(view, out);
        return out;
    }
    // PNG
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (view.size() >= 24u && std::memcmp(view.data(), kPngSig, 8) == 0 &&
        std::memcmp(view.data() + 12, "IHDR", 4) == 0) {
        out.width = ReadU32BE(view.data() + 16);
        out.height = ReadU32BE(view.data() + 20);
        out.valid = (out.width > 0u && out.height > 0u);
        return out;
    }
    // GIF
    if (view.size() >= 10u && (std::memcmp(view.data(), "GIF87a", 6) == 0 ||
                               std::memcmp(view.data(), "GIF89a", 6) == 0)) {
        out.width = ReadU16LE(view.data() + 6);
        out.height = ReadU16LE(view.data() + 8);
        out.valid = (out.width > 0u && out.height > 0u);
        return out;
    }
    // BMP
    if (view.size() >= 26u && view[0] == 'B' && view[1] == 'M') {
        const uint32_t dib_size = ReadU32LE(view.data() + 14);
        if (dib_size == 12u) {
            out.width = ReadU16LE(view.data() + 18);
            out.height = ReadU16LE(view.data() + 20);
        } else if (dib_size >= 40u) {
            const int32_t w = static_cast<int32_t>(ReadU32LE(view.data() + 18));
            const int32_t h = static_cast<int32_t>(ReadU32LE(view.data() + 22));
            out.width = (w > 0) ? static_cast<uint32_t>(w) : 0u;
            if (h == std::numeric_limits<int32_t>::min()) {
                out.height = 0u;
            } else {
                out.height = (h < 0) ? static_cast<uint32_t>(-static_cast<int64_t>(h))
                                     : static_cast<uint32_t>(h);
            }
        }
        out.valid = (out.width > 0u && out.height > 0u);
        return out;
    }
    // WebP
    if (ProbeWebPHeader(view, out)) {
        return out;
    }

    return out;
}

uint64_t ParseExifDateTimeSortable(std::string_view dt_str) noexcept {
    // Expected: "YYYY:MM:DD HH:MM:SS"
    if (dt_str.size() < 19u) return 0u;
    auto parse_digits = [](std::string_view s, size_t off, size_t len, uint64_t& out) noexcept -> bool {
        uint64_t v = 0;
        for (size_t i = 0; i < len; ++i) {
            const char c = s[off + i];
            if (c < '0' || c > '9') return false;
            v = v * 10u + static_cast<uint64_t>(c - '0');
        }
        out = v;
        return true;
    };

    uint64_t y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (!parse_digits(dt_str, 0, 4, y) || !parse_digits(dt_str, 5, 2, mo) ||
        !parse_digits(dt_str, 8, 2, d) || !parse_digits(dt_str, 11, 2, h) ||
        !parse_digits(dt_str, 14, 2, mi) || !parse_digits(dt_str, 17, 2, sec)) {
        return 0u;
    }
    if (y < 1900u || mo < 1u || mo > 12u || d < 1u || d > 31u || h > 23u || mi > 59u || sec > 59u) {
        return 0u;
    }
    return (((((y * 100u + mo) * 100u + d) * 100u + h) * 100u + mi) * 100u + sec);
}

} // namespace qv::codecs
