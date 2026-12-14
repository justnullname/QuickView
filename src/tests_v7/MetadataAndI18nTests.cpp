#include "qv_codecs/exif_parser.h"
#include "qv_codecs/image_metadata.h"
#include "qv_pal/platform.h"
#include "qv_ui/gallery_view.h"
#include "qv_ui/i18n_strings.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/minimap_view.h"
#include "qv_ui/toolbar_view.h"
#include "viewer_info_meta.h"
#include <gtest/gtest.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace {

void PushU16LE(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8u) & 0xFFu));
}

void PushU32LE(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8u) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 16u) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 24u) & 0xFFu));
}

void PushU16BE(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>((x >> 8u) & 0xFFu));
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
}

void PushU32BE(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>((x >> 24u) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 16u) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8u) & 0xFFu));
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
}

void PushFourCC(std::vector<uint8_t>& v, const char tag[4]) {
    v.insert(v.end(), tag, tag + 4);
}

void PatchU32LE(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    v[off] = static_cast<uint8_t>(x & 0xFFu);
    v[off + 1] = static_cast<uint8_t>((x >> 8u) & 0xFFu);
    v[off + 2] = static_cast<uint8_t>((x >> 16u) & 0xFFu);
    v[off + 3] = static_cast<uint8_t>((x >> 24u) & 0xFFu);
}

void PatchU32BE(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    v[off] = static_cast<uint8_t>((x >> 24u) & 0xFFu);
    v[off + 1] = static_cast<uint8_t>((x >> 16u) & 0xFFu);
    v[off + 2] = static_cast<uint8_t>((x >> 8u) & 0xFFu);
    v[off + 3] = static_cast<uint8_t>(x & 0xFFu);
}

// Builds a valid Little-Endian TIFF EXIF payload with IFD0, Exif SubIFD, and GPS SubIFD.
std::vector<uint8_t> BuildSyntheticTiffExif(bool south, bool west, bool below_sea, bool refs_after_coords) {
    std::vector<uint8_t> t;
    // TIFF Header (8 bytes)
    t.push_back('I'); t.push_back('I');
    PushU16LE(t, 42u);
    PushU32LE(t, 8u); // IFD0 offset

    // IFD0: 5 entries (Make, Model, DateTime, ExifOffset, GPSInfo)
    PushU16LE(t, 5u);
    auto add_entry = [&](uint16_t tag, uint16_t type, uint32_t count, uint32_t val_or_off) -> size_t {
        PushU16LE(t, tag);
        PushU16LE(t, type);
        PushU32LE(t, count);
        const size_t val_pos = t.size();
        PushU32LE(t, val_or_off);
        return val_pos;
    };

    const char* make_str = "Sony";
    const char* model_str = "ILCE-7M4";
    const char* dt_str = "2026:12:10 15:30:45";
    const size_t off_make = add_entry(0x010Fu, 2u, 5u, 0u);
    const size_t off_model = add_entry(0x0110u, 2u, 9u, 0u);
    const size_t off_dt = add_entry(0x0132u, 2u, 20u, 0u);
    const size_t off_exif_ptr = add_entry(0x8769u, 4u, 1u, 0u);
    const size_t off_gps_ptr = add_entry(0x8825u, 4u, 1u, 0u);
    PushU32LE(t, 0u); // next IFD

    auto append_str = [&](const char* s, size_t patch_pos) {
        PatchU32LE(t, patch_pos, static_cast<uint32_t>(t.size()));
        t.insert(t.end(), s, s + std::strlen(s) + 1u);
    };
    append_str(make_str, off_make);
    append_str(model_str, off_model);
    append_str(dt_str, off_dt);

    // Exif SubIFD: ShutterSpeedValue (APEX 7.0 -> 1/128s), SubSecTimeOriginal ("456"),
    // LensMake ("Zeiss"), LensModel ("Planar 50mm")
    PatchU32LE(t, off_exif_ptr, static_cast<uint32_t>(t.size()));
    PushU16LE(t, 4u);
    const size_t off_shutter = add_entry(0x9201u, 10u, 1u, 0u);
    // Inline 4-byte ASCII "456\0"
    const uint32_t subsec_inline = static_cast<uint32_t>('4') | (static_cast<uint32_t>('5') << 8u) |
                                   (static_cast<uint32_t>('6') << 16u);
    (void)add_entry(0x9291u, 2u, 4u, subsec_inline);
    const size_t off_lens_make = add_entry(0xA433u, 2u, 6u, 0u);
    const size_t off_lens_model = add_entry(0xA434u, 2u, 12u, 0u);
    PushU32LE(t, 0u);

    PatchU32LE(t, off_shutter, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 700u);
    PushU32LE(t, 100u); // APEX Tv = 7.0 -> ExposureTime = 2^-7 = 1/128s
    append_str("Zeiss", off_lens_make);
    append_str("Planar 50mm", off_lens_model);

    // GPS SubIFD: 6 entries (LatRef, Lat, LonRef, Lon, AltRef, Alt)
    PatchU32LE(t, off_gps_ptr, static_cast<uint32_t>(t.size()));
    PushU16LE(t, 6u);
    size_t off_lat = 0, off_lon = 0, off_alt = 0;
    const uint32_t lat_ref_val = static_cast<uint32_t>(south ? 'S' : 'N');
    const uint32_t lon_ref_val = static_cast<uint32_t>(west ? 'W' : 'E');
    const uint32_t alt_ref_val = below_sea ? 1u : 0u;
    if (!refs_after_coords) {
        (void)add_entry(0x0001u, 2u, 2u, lat_ref_val);
        off_lat = add_entry(0x0002u, 5u, 3u, 0u);
        (void)add_entry(0x0003u, 2u, 2u, lon_ref_val);
        off_lon = add_entry(0x0004u, 5u, 3u, 0u);
        (void)add_entry(0x0005u, 1u, 1u, alt_ref_val);
        off_alt = add_entry(0x0006u, 5u, 1u, 0u);
    } else {
        off_lat = add_entry(0x0002u, 5u, 3u, 0u);
        (void)add_entry(0x0001u, 2u, 2u, lat_ref_val);
        off_lon = add_entry(0x0004u, 5u, 3u, 0u);
        (void)add_entry(0x0003u, 2u, 2u, lon_ref_val);
        off_alt = add_entry(0x0006u, 5u, 1u, 0u);
        (void)add_entry(0x0005u, 1u, 1u, alt_ref_val);
    }
    PushU32LE(t, 0u);

    // Lat = 35 deg, 40 min, 52.32 sec -> 35.6812 deg
    PatchU32LE(t, off_lat, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 35u);   PushU32LE(t, 1u);
    PushU32LE(t, 40u);   PushU32LE(t, 1u);
    PushU32LE(t, 5232u); PushU32LE(t, 100u);

    // Lon = 139 deg, 46 min, 1.56 sec -> 139.7671 deg
    PatchU32LE(t, off_lon, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 139u); PushU32LE(t, 1u);
    PushU32LE(t, 46u);  PushU32LE(t, 1u);
    PushU32LE(t, 156u); PushU32LE(t, 100u);

    // Alt = 42.0 m
    PatchU32LE(t, off_alt, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 420u); PushU32LE(t, 10u);

    return t;
}

bool IsValidUtf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 <= 0x7Fu) {
            ++i;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
            if ((b1 & 0xC0u) != 0x80u) return false;
            i += 2u;
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2u >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && b1 < 0xA0u) return false; // overlong
            if (b0 == 0xEDu && b1 >= 0xA0u) return false; // surrogate
            i += 3u;
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3u >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2u]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && b1 < 0x90u) return false; // overlong
            if (b0 == 0xF4u && b1 > 0x8Fu) return false; // > U+10FFFF
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}

} // namespace

TEST(MetadataAndI18nTests, ExifNewTagsApexFallbackAndGpsNorthEast) {
    const auto tiff = BuildSyntheticTiffExif(false, false, false, false);
    qv::codecs::ExifData ex{};
    ASSERT_TRUE(qv::codecs::ParseExifTiffBody(tiff, ex));
    EXPECT_TRUE(ex.valid);
    EXPECT_EQ(ex.make, "Sony");
    EXPECT_EQ(ex.model, "ILCE-7M4");
    EXPECT_EQ(ex.date_time, "2026:12:10 15:30:45");
    EXPECT_EQ(ex.date_time_original, "2026:12:10 15:30:45");
    EXPECT_EQ(ex.sub_sec_time_original, "456");
    EXPECT_EQ(ex.lens_make, "Zeiss");
    EXPECT_EQ(ex.lens_model, "Planar 50mm");
    EXPECT_TRUE(ex.has_shutter_speed_apex);
    EXPECT_NEAR(ex.shutter_speed_apex, 7.0, 1e-6);
    EXPECT_NEAR(ex.exposure_time, 1.0 / 128.0, 1e-6);

    ASSERT_TRUE(ex.has_gps);
    EXPECT_NEAR(ex.gps_latitude, 35.6812, 1e-4);
    EXPECT_NEAR(ex.gps_longitude, 139.7671, 1e-4);
    ASSERT_TRUE(ex.has_gps_altitude);
    EXPECT_NEAR(ex.gps_altitude, 42.0, 1e-4);

    const std::string fmt = qv::codecs::FormatGpsCoordinatesUtf8(ex);
    EXPECT_NE(fmt.find("35.6812"), std::string::npos);
    EXPECT_NE(fmt.find(" N, "), std::string::npos);
    EXPECT_NE(fmt.find("139.7671"), std::string::npos);
    EXPECT_NE(fmt.find(" E (42m)"), std::string::npos);
}

TEST(MetadataAndI18nTests, GpsSouthWestBelowSeaLevelOrderIndependent) {
    const auto tiff = BuildSyntheticTiffExif(true, true, true, true);
    qv::codecs::ExifData ex{};
    ASSERT_TRUE(qv::codecs::ParseExifTiffBody(tiff, ex));
    ASSERT_TRUE(ex.has_gps);
    EXPECT_NEAR(ex.gps_latitude, -35.6812, 1e-4);
    EXPECT_NEAR(ex.gps_longitude, -139.7671, 1e-4);
    ASSERT_TRUE(ex.has_gps_altitude);
    EXPECT_NEAR(ex.gps_altitude, -42.0, 1e-4);

    const std::string fmt = qv::codecs::FormatGpsCoordinatesUtf8(ex);
    EXPECT_NE(fmt.find(" S, "), std::string::npos);
    EXPECT_NE(fmt.find(" W (-42m)"), std::string::npos);
}

TEST(MetadataAndI18nTests, MultiContainerPngWebpTiffJxlAndIsobmffExif) {
    const auto tiff = BuildSyntheticTiffExif(false, false, false, false);

    // 1. PNG with IHDR + eXIf + IEND
    {
        std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        PushU32BE(png, 13u);
        PushFourCC(png, "IHDR");
        PushU32BE(png, 320u);
        PushU32BE(png, 240u);
        png.push_back(8u); // bit depth
        png.push_back(6u); // RGBA
        png.push_back(0u); png.push_back(0u); png.push_back(0u);
        PushU32BE(png, 0u); // CRC placeholder

        PushU32BE(png, static_cast<uint32_t>(tiff.size()));
        PushFourCC(png, "eXIf");
        png.insert(png.end(), tiff.begin(), tiff.end());
        PushU32BE(png, 0u); // CRC

        PushU32BE(png, 0u);
        PushFourCC(png, "IEND");
        PushU32BE(png, 0u);

        const auto meta = qv::codecs::ProbeImageMetadata(png.data(), png.size(), qv::codecs::FormatKind::Unknown);
        EXPECT_EQ(meta.format, qv::codecs::FormatKind::Png);
        EXPECT_EQ(meta.width, 320u);
        EXPECT_EQ(meta.height, 240u);
        EXPECT_EQ(meta.bit_depth, 8u);
        EXPECT_TRUE(meta.has_alpha);
        EXPECT_EQ(meta.format_details_utf8, "PNG 8-bit RGBA");
        EXPECT_TRUE(meta.exif.valid);
        EXPECT_EQ(meta.exif.model, "ILCE-7M4");
        EXPECT_TRUE(meta.exif.has_gps);
    }

    // 2. WebP with VP8X + EXIF chunk
    {
        std::vector<uint8_t> webp;
        PushFourCC(webp, "RIFF");
        PushU32LE(webp, 0u); // size patched below
        PushFourCC(webp, "WEBP");
        PushFourCC(webp, "VP8X");
        PushU32LE(webp, 10u);
        webp.push_back(0x12u); // Alpha + Anim flags
        webp.push_back(0u); webp.push_back(0u); webp.push_back(0u);
        // width-1 = 639, height-1 = 479
        webp.push_back(static_cast<uint8_t>(639u & 0xFFu));
        webp.push_back(static_cast<uint8_t>((639u >> 8u) & 0xFFu));
        webp.push_back(0u);
        webp.push_back(static_cast<uint8_t>(479u & 0xFFu));
        webp.push_back(static_cast<uint8_t>((479u >> 8u) & 0xFFu));
        webp.push_back(0u);

        PushFourCC(webp, "EXIF");
        PushU32LE(webp, static_cast<uint32_t>(tiff.size()));
        webp.insert(webp.end(), tiff.begin(), tiff.end());
        if (tiff.size() & 1u) webp.push_back(0u);
        PatchU32LE(webp, 4u, static_cast<uint32_t>(webp.size() - 8u));

        const auto meta = qv::codecs::ProbeImageMetadata(webp.data(), webp.size(), qv::codecs::FormatKind::Unknown);
        EXPECT_EQ(meta.format, qv::codecs::FormatKind::WebP);
        EXPECT_EQ(meta.width, 640u);
        EXPECT_EQ(meta.height, 480u);
        EXPECT_TRUE(meta.is_animated);
        EXPECT_TRUE(meta.has_alpha);
        EXPECT_EQ(meta.format_details_utf8, "WebP Anim RGBA");
        EXPECT_TRUE(meta.exif.valid);
        EXPECT_EQ(meta.exif.lens_make, "Zeiss");
    }

    // 3. Direct TIFF / RAW header
    {
        qv::codecs::ExifData ex{};
        ASSERT_TRUE(qv::codecs::ExtractExifFromContainer(tiff, qv::codecs::FormatKind::Raw, ex));
        EXPECT_EQ(ex.make, "Sony");
    }

    // 4. JXL container with top-level Exif box
    {
        std::vector<uint8_t> jxl = {0, 0, 0, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
        PushU32BE(jxl, static_cast<uint32_t>(8u + 4u + tiff.size()));
        PushFourCC(jxl, "Exif");
        PushU32BE(jxl, 0u); // tiff_header_offset
        jxl.insert(jxl.end(), tiff.begin(), tiff.end());

        qv::codecs::ExifData ex{};
        ASSERT_TRUE(qv::codecs::ExtractExifFromContainer(jxl, qv::codecs::FormatKind::Unknown, ex));
        EXPECT_EQ(ex.model, "ILCE-7M4");
    }

    // 5. ISOBMFF (AVIF) with meta -> iinf(infe v2 "Exif") + iloc -> mdat Exif payload
    {
        std::vector<uint8_t> avif;
        // ftyp box (16 bytes)
        PushU32BE(avif, 16u);
        PushFourCC(avif, "ftyp");
        PushFourCC(avif, "avif");
        PushU32BE(avif, 0u);

        // Build iinf box containing 1 infe v2 box (item_id=7, type="Exif")
        std::vector<uint8_t> infe;
        PushU32BE(infe, 20u);
        PushFourCC(infe, "infe");
        infe.push_back(2u); infe.push_back(0u); infe.push_back(0u); infe.push_back(0u);
        PushU16BE(infe, 7u); // item_id
        PushU16BE(infe, 0u); // protection
        PushFourCC(infe, "Exif");

        std::vector<uint8_t> iinf;
        PushU32BE(iinf, static_cast<uint32_t>(14u + infe.size()));
        PushFourCC(iinf, "iinf");
        iinf.push_back(0u); iinf.push_back(0u); iinf.push_back(0u); iinf.push_back(0u);
        PushU16BE(iinf, 1u);
        iinf.insert(iinf.end(), infe.begin(), infe.end());

        // Build iloc v1 box (offset_size=4, length_size=4, base=0, index=0)
        std::vector<uint8_t> iloc;
        PushU32BE(iloc, 32u);
        PushFourCC(iloc, "iloc");
        iloc.push_back(1u); iloc.push_back(0u); iloc.push_back(0u); iloc.push_back(0u);
        iloc.push_back(0x44u); // offset_size=4, length_size=4
        iloc.push_back(0x00u); // base_offset_size=0, index_size=0
        PushU16BE(iloc, 1u);   // item_count
        PushU16BE(iloc, 7u);   // item_id
        PushU16BE(iloc, 0u);   // construction_method=0
        PushU16BE(iloc, 0u);   // data_ref_idx
        PushU16BE(iloc, 1u);   // extent_count
        const size_t iloc_off_patch = iloc.size();
        PushU32BE(iloc, 0u);   // extent_offset (patched)
        PushU32BE(iloc, static_cast<uint32_t>(4u + tiff.size()));

        // meta box = 12 + iinf + iloc
        const size_t meta_start = avif.size();
        PushU32BE(avif, static_cast<uint32_t>(12u + iinf.size() + iloc.size()));
        PushFourCC(avif, "meta");
        avif.push_back(0u); avif.push_back(0u); avif.push_back(0u); avif.push_back(0u);
        avif.insert(avif.end(), iinf.begin(), iinf.end());
        const size_t iloc_global_off = avif.size();
        avif.insert(avif.end(), iloc.begin(), iloc.end());

        // mdat box
        PushU32BE(avif, static_cast<uint32_t>(8u + 4u + tiff.size()));
        PushFourCC(avif, "mdat");
        const uint32_t payload_offset = static_cast<uint32_t>(avif.size());
        PushU32BE(avif, 0u); // Exif tiff_header_offset
        avif.insert(avif.end(), tiff.begin(), tiff.end());

        (void)meta_start;
        PatchU32BE(avif, iloc_global_off + iloc_off_patch, payload_offset);

        const auto meta = qv::codecs::ProbeImageMetadata(avif.data(), avif.size(), qv::codecs::FormatKind::Unknown);
        EXPECT_EQ(meta.format, qv::codecs::FormatKind::Avif);
        EXPECT_TRUE(meta.exif.valid);
        EXPECT_EQ(meta.exif.make, "Sony");
        EXPECT_EQ(meta.exif.lens_model, "Planar 50mm");
    }
}

TEST(MetadataAndI18nTests, MalformedAndTruncatedContainersNeverCrash) {
    const std::vector<std::vector<uint8_t>> bad_inputs = {
        {},
        {0xFFu, 0xD8u, 0xFFu, 0xE1u, 0xFFu, 0xFFu, 'E', 'x', 'i', 'f', 0, 0},
        {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0xFF, 0xFF, 0xFF, 0xFF, 'e', 'X', 'I', 'f'},
        {'R', 'I', 'F', 'F', 0xFF, 0xFF, 0xFF, 0x7F, 'W', 'E', 'B', 'P', 'E', 'X', 'I', 'F', 0xFF, 0xFF, 0x00, 0x00},
        {'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x25, 0x88, 4, 0, 1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0x7F},
        {0, 0, 0, 16, 'f', 't', 'y', 'p', 'a', 'v', 'i', 'f', 0, 0, 0, 0, 0, 0, 0, 4, 'm', 'e', 't', 'a'},
    };
    for (const auto& buf : bad_inputs) {
        qv::codecs::ExifData ex{};
        (void)qv::codecs::ExtractExifFromContainer(buf, qv::codecs::FormatKind::Unknown, ex);
        const auto meta = qv::codecs::ProbeImageMetadata(buf.data(), buf.size(), qv::codecs::FormatKind::Unknown);
        EXPECT_GE(meta.page_total, 1u);
    }
}

TEST(MetadataAndI18nTests, AllEightLanguagesCompleteValidUtf8AndResolution) {
    constexpr qv::ui::Language kAllLangs[qv::ui::kLanguageCount] = {
        qv::ui::Language::EnUs, qv::ui::Language::ZhCn, qv::ui::Language::ZhTw, qv::ui::Language::JaJp,
        qv::ui::Language::RuRu, qv::ui::Language::DeDe, qv::ui::Language::EsEs, qv::ui::Language::FrFr,
    };

    ASSERT_GT(qv::ui::kStringCount, 0u);
    std::set<std::string_view> locales;
    for (qv::ui::Language lang : kAllLangs) {
        const auto loc = qv::ui::LanguageBcp47(lang);
        ASSERT_FALSE(loc.empty());
        ASSERT_TRUE(IsValidUtf8(loc));
        locales.insert(loc);
        for (uint32_t sid = 0u; sid < qv::ui::kStringCount; ++sid) {
            const auto sv = qv::ui::GetString(lang, static_cast<qv::ui::StringId>(sid));
            ASSERT_FALSE(sv.empty()) << "Empty string at lang=" << static_cast<int>(lang) << " sid=" << sid;
            ASSERT_TRUE(IsValidUtf8(sv)) << "Invalid UTF-8 at lang=" << static_cast<int>(lang) << " sid=" << sid;
        }
    }
    EXPECT_EQ(locales.size(), qv::ui::kLanguageCount);

    // Runtime language switching and .rdata pointer lifetime safety
    const auto en_no_img = qv::ui::GetString(qv::ui::Language::EnUs, qv::ui::StringId::OSD_NoImage);
    const auto zh_no_img = qv::ui::GetString(qv::ui::Language::ZhCn, qv::ui::StringId::OSD_NoImage);
    const auto en_no_img_again = qv::ui::GetString(qv::ui::Language::EnUs, qv::ui::StringId::OSD_NoImage);
    EXPECT_NE(en_no_img, zh_no_img);
    EXPECT_EQ(en_no_img, en_no_img_again);
    EXPECT_EQ(en_no_img.data(), en_no_img_again.data());

    // ResolveAutoLanguage coverage
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("zh-HK"), qv::ui::Language::ZhTw);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("zh-TW"), qv::ui::Language::ZhTw);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("zh-Hant-MO"), qv::ui::Language::ZhTw);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("zh-SG"), qv::ui::Language::ZhCn);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("zh-CN"), qv::ui::Language::ZhCn);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("zh"), qv::ui::Language::ZhCn);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("ja-JP"), qv::ui::Language::JaJp);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("ru-RU"), qv::ui::Language::RuRu);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("de-DE"), qv::ui::Language::DeDe);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("es-ES"), qv::ui::Language::EsEs);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("fr-FR"), qv::ui::Language::FrFr);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage("ko-KR"), qv::ui::Language::EnUs);
    EXPECT_EQ(qv::ui::ResolveAutoLanguage(""), qv::ui::Language::EnUs);

    // IsCjkLanguage coverage
    EXPECT_TRUE(qv::ui::IsCjkLanguage(qv::ui::Language::ZhCn));
    EXPECT_TRUE(qv::ui::IsCjkLanguage(qv::ui::Language::ZhTw));
    EXPECT_TRUE(qv::ui::IsCjkLanguage(qv::ui::Language::JaJp));
    EXPECT_FALSE(qv::ui::IsCjkLanguage(qv::ui::Language::EnUs));
    EXPECT_FALSE(qv::ui::IsCjkLanguage(qv::ui::Language::RuRu));
    EXPECT_FALSE(qv::ui::IsCjkLanguage(qv::ui::Language::DeDe));
    EXPECT_FALSE(qv::ui::IsCjkLanguage(qv::ui::Language::EsEs));
    EXPECT_FALSE(qv::ui::IsCjkLanguage(qv::ui::Language::FrFr));
    EXPECT_FALSE(qv::ui::IsCjkLanguage(qv::ui::Language::Auto));

    // PAL system locale probe
    const std::string_view sys_bcp47 = qv::pal::DetectSystemLocaleBcp47();
    EXPECT_FALSE(sys_bcp47.empty());
    EXPECT_NE(qv::ui::ResolveAutoLanguage(sys_bcp47), qv::ui::Language::Auto);
}

TEST(MetadataAndI18nTests, AllFourPanelsEightLanguageUtf8Labels) {
    constexpr qv::ui::Language kAllLangs[qv::ui::kLanguageCount] = {
        qv::ui::Language::EnUs, qv::ui::Language::ZhCn, qv::ui::Language::ZhTw, qv::ui::Language::JaJp,
        qv::ui::Language::RuRu, qv::ui::Language::DeDe, qv::ui::Language::EsEs, qv::ui::Language::FrFr,
    };

    std::set<std::string_view> tb_tips;
    std::set<std::string> gal_sel_lbls;

    for (qv::ui::Language lang : kAllLangs) {
        const auto tb_tip = qv::ui::ResolveToolbarTooltip(lang, "view.gallery", false, true);
        const auto info_file = qv::ui::InfoPanel::LocalizedFieldLabel(lang, "File");
        const auto info_gps = qv::ui::InfoPanel::LocalizedFieldLabel(lang, "GPS");
        const auto gal_auto = qv::ui::GalleryView::LocalizedAutoLabel(lang);
        const auto gal_empty = qv::ui::GalleryView::LocalizedEmptyState(lang);
        const auto gal_cloud = qv::ui::GalleryView::LocalizedCloudBadge(lang);
        const std::string gal_sel = qv::ui::GalleryView::FormatSelectedCount(3u, lang);

        for (std::string_view s : {tb_tip, info_file, info_gps, gal_auto, gal_empty, gal_cloud, std::string_view(gal_sel)}) {
            ASSERT_FALSE(s.empty());
            ASSERT_TRUE(IsValidUtf8(s));
        }
        EXPECT_EQ(info_file, "File");
        EXPECT_EQ(info_gps, "GPS");
        tb_tips.insert(tb_tip);
        gal_sel_lbls.insert(gal_sel);
    }

    EXPECT_GE(tb_tips.size(), 6u);
    EXPECT_EQ(gal_sel_lbls.size(), 8u);
}

TEST(MetadataAndI18nTests, InfoPanelUrlValidationEntropySharpnessAndHdrProI18n) {
    // R2: URL validation rejects unsafe schemes, control chars, and whitespace.
    EXPECT_FALSE(qv::pal::OpenExternalUrlUtf8(""));
    EXPECT_FALSE(qv::pal::OpenExternalUrlUtf8("file:///C:/Windows/win.ini"));
    EXPECT_FALSE(qv::pal::OpenExternalUrlUtf8("javascript:alert(1)"));
    EXPECT_FALSE(qv::pal::OpenExternalUrlUtf8("https://bing.com/maps?q=1,2\n"));
    EXPECT_FALSE(qv::pal::OpenExternalUrlUtf8("http://example.com/with space"));

    // R6: Shannon entropy from 256-bin histogram
    uint32_t uniform_hist[256]{};
    for (int i = 0; i < 256; ++i) uniform_hist[i] = 10u;
    EXPECT_NEAR(qv::app::ComputeShannonEntropyFromLumaHist(uniform_hist, 2560u), 8.0, 1e-4);

    uint32_t flat_hist[256]{};
    flat_hist[128] = 1000u;
    EXPECT_NEAR(qv::app::ComputeShannonEntropyFromLumaHist(flat_hist, 1000u), 0.0, 1e-6);

    // R6: Sampled Laplacian sharpness (flat vs checkerboard)
    auto flat_frame = qv::core::AllocateBgra8Frame(64u, 64u);
    ASSERT_TRUE(flat_frame.IsValid());
    for (uint32_t y = 0; y < 64u; ++y) {
        std::memset(flat_frame.planes[0].ptr + y * flat_frame.planes[0].stride, 128, 64u * 4u);
    }
    double sharp_flat = -1.0;
    ASSERT_TRUE(qv::app::ComputeSampledLaplacianSharpness(flat_frame, sharp_flat));
    EXPECT_NEAR(sharp_flat, 0.0, 1e-6);

    auto sharp_frame = qv::core::AllocateBgra8Frame(64u, 64u);
    ASSERT_TRUE(sharp_frame.IsValid());
    for (uint32_t y = 0; y < 64u; ++y) {
        uint8_t* row = sharp_frame.planes[0].ptr + y * sharp_frame.planes[0].stride;
        for (uint32_t x = 0; x < 64u; ++x) {
            const uint8_t v = ((x ^ y) & 1u) ? 255u : 0u;
            row[x * 4u + 0u] = v; row[x * 4u + 1u] = v; row[x * 4u + 2u] = v; row[x * 4u + 3u] = 255u;
        }
    }
    double sharp_edge = 0.0;
    ASSERT_TRUE(qv::app::ComputeSampledLaplacianSharpness(sharp_frame, sharp_edge));
    EXPECT_GT(sharp_edge, 1000.0);

    // R6: All 8 languages provide non-empty valid UTF-8 for Info_HdrPro_* & HUD_Tip_*
    constexpr qv::ui::Language kAllLangs[qv::ui::kLanguageCount] = {
        qv::ui::Language::EnUs, qv::ui::Language::ZhCn, qv::ui::Language::ZhTw, qv::ui::Language::JaJp,
        qv::ui::Language::RuRu, qv::ui::Language::DeDe, qv::ui::Language::EsEs, qv::ui::Language::FrFr,
    };
    for (qv::ui::Language lang : kAllLangs) {
        EXPECT_FALSE(qv::ui::GetString(lang, qv::ui::StringId::Info_HdrPro_Show).empty());
        EXPECT_FALSE(qv::ui::GetString(lang, qv::ui::StringId::Info_HdrPro_Hide).empty());
        EXPECT_FALSE(qv::ui::GetString(lang, qv::ui::StringId::HUD_Tip_Sharp_Desc).empty());
        EXPECT_FALSE(qv::ui::GetString(lang, qv::ui::StringId::HUD_Tip_Ent_Desc).empty());
        EXPECT_FALSE(qv::ui::GetString(lang, qv::ui::StringId::HUD_Tip_BPP_Desc).empty());
    }
}
