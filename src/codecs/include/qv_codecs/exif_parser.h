#pragma once
#include "qv_core/byte_source.h"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qv::codecs {

struct ExifData {
    uint8_t     orientation = 1; // 1..8
    uint32_t    image_width = 0;
    uint32_t    image_height = 0;
    uint16_t    iso_speed = 0;
    uint16_t    color_space = 0; // 1=sRGB, 2=AdobeRGB, 65535=Uncalibrated
    double      exposure_time = 0.0;
    double      shutter_speed_apex = 0.0;
    bool        has_shutter_speed_apex = false;
    double      f_number = 0.0;
    double      focal_length = 0.0;
    double      exposure_bias = 0.0;
    bool        has_exposure_bias = false;
    uint16_t    focal_length_35mm = 0;
    int16_t     flash = -1;            // -1 = absent; bit 0 = fired
    int16_t     white_balance = -1;    // -1 = absent; 0 = Auto, 1 = Manual
    int16_t     metering_mode = -1;    // -1 = absent; EXIF 0x9207 enum
    int16_t     exposure_program = -1; // -1 = absent; EXIF 0x8822 enum
    std::string make;
    std::string model;
    std::string software;
    std::string date_time;             // EXIF 0x0132 fallback
    std::string date_time_original;    // EXIF 0x9003 (falls back to 0x0132 when absent)
    std::string sub_sec_time_original; // EXIF 0x9291
    std::string lens_make;             // EXIF 0xA433
    std::string lens_model;            // EXIF 0xA434

    // GPS IFD (0x8825) decoded coordinates.
    bool        has_gps = false;
    double      gps_latitude = 0.0;    // Signed decimal degrees (+N, -S)
    double      gps_longitude = 0.0;   // Signed decimal degrees (+E, -W)
    bool        has_gps_altitude = false;
    double      gps_altitude = 0.0;    // Meters (+above sea level, -below)

    // Embedded IFD1 JPEG thumbnail location relative to start of TIFF header (or JPEG buffer).
    uint32_t    thumb_offset = 0;
    uint32_t    thumb_length = 0;
    bool        has_thumbnail = false;
    bool        valid = false;
};

struct FastHeaderProbe {
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t  exif_orientation = 1;
    bool     valid = false;
};

// Bounds-checked zero-dependency EXIF parser for JPEG APP1 / raw EXIF segments / raw TIFF body.
bool ParseExifFromJpeg(std::span<const uint8_t> jpeg_bytes, ExifData& out_exif) noexcept;
bool ParseExifSegment(std::span<const uint8_t> exif_segment, ExifData& out_exif) noexcept;
bool ParseExifTiffBody(std::span<const uint8_t> tiff_bytes, ExifData& out_exif) noexcept;

// Formats signed decimal GPS coordinates (+optional altitude) as clean UTF-8.
std::string FormatGpsCoordinatesUtf8(double latitude, double longitude,
                                     bool has_altitude = false, double altitude_m = 0.0);
std::string FormatGpsCoordinatesUtf8(const ExifData& exif);

// Fast 64 KiB header probe for width, height, and EXIF orientation (JPEG/PNG/GIF/BMP/WebP).
FastHeaderProbe ProbeImageHeaderFast(qv::core::IByteSource& src, std::string_view ext_utf8) noexcept;

// Parses EXIF DateTimeOriginal ("YYYY:MM:DD HH:MM:SS") to a sortable uint64_t (0 on failure).
uint64_t ParseExifDateTimeSortable(std::string_view dt_str) noexcept;

} // namespace qv::codecs
