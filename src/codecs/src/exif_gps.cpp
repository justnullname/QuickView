#include "qv_codecs/exif_parser.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::codecs {

namespace {

uint16_t ReadU16(const uint8_t* p, bool le) noexcept {
    return le ? static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u))
              : static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | static_cast<uint16_t>(p[1]));
}

uint32_t ReadU32(const uint8_t* p, bool le) noexcept {
    if (le) {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8u) |
               (static_cast<uint32_t>(p[2]) << 16u) |
               (static_cast<uint32_t>(p[3]) << 24u);
    }
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

bool InBounds(size_t total, size_t off, size_t len) noexcept {
    return off <= total && len <= (total - off);
}

bool ReadRationalAt(const uint8_t* data, size_t size, bool le,
                    uint16_t type, size_t off, double& out_val) noexcept {
    if (!InBounds(size, off, 8u)) return false;
    if (type == 5u) {
        const uint32_t num = ReadU32(data + off, le);
        const uint32_t den = ReadU32(data + off + 4u, le);
        if (den == 0u) return false;
        out_val = static_cast<double>(num) / static_cast<double>(den);
        return std::isfinite(out_val);
    }
    if (type == 10u) {
        const int32_t num = static_cast<int32_t>(ReadU32(data + off, le));
        const int32_t den = static_cast<int32_t>(ReadU32(data + off + 4u, le));
        if (den == 0) return false;
        out_val = static_cast<double>(num) / static_cast<double>(den);
        return std::isfinite(out_val);
    }
    return false;
}

bool ReadDmsTriple(const uint8_t* data, size_t size, bool le,
                   uint16_t type, uint32_t count, const uint8_t* val_ptr,
                   double& out_deg) noexcept {
    if ((type != 5u && type != 10u) || count != 3u) return false;
    const uint32_t off = ReadU32(val_ptr, le);
    if (!InBounds(size, off, 24u)) return false;

    double d = 0.0;
    double m = 0.0;
    double s = 0.0;
    if (!ReadRationalAt(data, size, le, type, off, d) ||
        !ReadRationalAt(data, size, le, type, static_cast<size_t>(off) + 8u, m) ||
        !ReadRationalAt(data, size, le, type, static_cast<size_t>(off) + 16u, s)) {
        return false;
    }
    const double deg = std::fabs(d) + (std::fabs(m) / 60.0) + (std::fabs(s) / 3600.0);
    if (!std::isfinite(deg)) return false;
    out_deg = deg;
    return true;
}

} // namespace

namespace detail {

void ParseGpsSubIfd(const uint8_t* tiff_data, size_t tiff_size, bool le,
                    uint32_t gps_ifd_off, ExifData& out) noexcept {
    if (!tiff_data || !InBounds(tiff_size, gps_ifd_off, 2u)) return;
    const uint16_t num_entries = std::min<uint16_t>(ReadU16(tiff_data + gps_ifd_off, le), 128u);
    size_t pos = static_cast<size_t>(gps_ifd_off) + 2u;

    char lat_ref = 'N';
    char lon_ref = 'E';
    uint8_t alt_ref = 0u;
    bool has_lat = false;
    bool has_lon = false;
    bool has_alt = false;
    double lat_abs = 0.0;
    double lon_abs = 0.0;
    double alt_abs = 0.0;

    for (uint16_t i = 0; i < num_entries; ++i, pos += 12u) {
        if (!InBounds(tiff_size, pos, 12u)) break;
        const uint8_t* e = tiff_data + pos;
        const uint16_t tag = ReadU16(e, le);
        const uint16_t type = ReadU16(e + 2u, le);
        const uint32_t count = ReadU32(e + 4u, le);
        const uint8_t* val_ptr = e + 8u;

        switch (tag) {
            case 0x0001: { // GPSLatitudeRef ('N' or 'S')
                const char c = static_cast<char>(val_ptr[0]);
                if (c == 'N' || c == 'n') lat_ref = 'N';
                else if (c == 'S' || c == 's') lat_ref = 'S';
                break;
            }
            case 0x0002: // GPSLatitude (3 rationals: deg, min, sec)
                has_lat = ReadDmsTriple(tiff_data, tiff_size, le, type, count, val_ptr, lat_abs);
                break;
            case 0x0003: { // GPSLongitudeRef ('E' or 'W')
                const char c = static_cast<char>(val_ptr[0]);
                if (c == 'E' || c == 'e') lon_ref = 'E';
                else if (c == 'W' || c == 'w') lon_ref = 'W';
                break;
            }
            case 0x0004: // GPSLongitude (3 rationals: deg, min, sec)
                has_lon = ReadDmsTriple(tiff_data, tiff_size, le, type, count, val_ptr, lon_abs);
                break;
            case 0x0005: // GPSAltitudeRef (0 = above sea level, 1 = below)
                alt_ref = val_ptr[0];
                break;
            case 0x0006: { // GPSAltitude (rational, meters)
                if ((type == 5u || type == 10u) && count >= 1u) {
                    const uint32_t off = ReadU32(val_ptr, le);
                    double v = 0.0;
                    if (ReadRationalAt(tiff_data, tiff_size, le, type, off, v)) {
                        alt_abs = std::fabs(v);
                        has_alt = true;
                    }
                }
                break;
            }
            default:
                break;
        }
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

} // namespace detail

std::string FormatGpsCoordinatesUtf8(double latitude, double longitude,
                                     bool has_altitude, double altitude_m) {
    if (!std::isfinite(latitude) || !std::isfinite(longitude)) return {};
    const char ns = (latitude < 0.0) ? 'S' : 'N';
    const char ew = (longitude < 0.0) ? 'W' : 'E';
    char buf[96]{};
    if (has_altitude && std::isfinite(altitude_m)) {
        std::snprintf(buf, sizeof(buf), "%.4f\xC2\xB0 %c, %.4f\xC2\xB0 %c (%.0fm)",
                      std::fabs(latitude), ns, std::fabs(longitude), ew, altitude_m);
    } else {
        std::snprintf(buf, sizeof(buf), "%.4f\xC2\xB0 %c, %.4f\xC2\xB0 %c",
                      std::fabs(latitude), ns, std::fabs(longitude), ew);
    }
    return std::string(buf);
}

std::string FormatGpsCoordinatesUtf8(const ExifData& exif) {
    if (!exif.has_gps) return {};
    return FormatGpsCoordinatesUtf8(
        exif.gps_latitude, exif.gps_longitude, exif.has_gps_altitude, exif.gps_altitude);
}

} // namespace qv::codecs
