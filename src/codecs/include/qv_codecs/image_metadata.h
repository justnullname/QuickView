#pragma once
#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/seekable_byte_reader.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qv::codecs {

struct ImageMetadata {
    FormatKind               format = FormatKind::Unknown;
    uint32_t                 width = 0;
    uint32_t                 height = 0;
    uint8_t                  bit_depth = 0;
    uint8_t                  channels = 0;
    bool                     has_alpha = false;
    bool                     is_animated = false;
    bool                     is_progressive = false;
    bool                     is_lossless = false;
    int                      estimated_quality = -1; // JPEG IJG Q estimate (-1 if N/A)

    // Multi-page / multi-frame
    uint32_t                 page_index = 0;
    uint32_t                 page_total = 1;

    // Color & HDR
    qv::core::ColorPrimaries primaries = qv::core::ColorPrimaries::Unknown;
    qv::core::TransferFn     transfer = qv::core::TransferFn::Unknown;
    float                    max_cll_nits = 0.0f;
    float                    max_fall_nits = 0.0f;
    bool                     is_hdr = false;
    std::string              icc_description_utf8;
    std::string              color_profile_utf8;

    // Encoding details (e.g. "JPEG 4:2:0 Q~92 Prog", "PNG 8-bit RGBA", "WebP Lossless")
    std::string              format_details_utf8;
    std::string              chroma_subsampling_utf8;

    // Full EXIF + GPS
    ExifData                 exif{};
    std::string              gps_formatted_utf8;

    // M4 / M5 reserved metadata slots
    uint8_t                  rating_stars = 0;
    bool                     has_paired_raw = false;
    std::string              paired_raw_path_utf8;
};

enum class MetadataProbeStatus : uint8_t {
    Ok = 0,
    Partial,        // Header probed, EXIF skipped or truncated by budget
    Cancelled,      // Aborted via MetadataProbeOptions::cancel_flag or cancel_atomic
    BudgetExceeded, // Hit max_read_bytes or max_read_ops
    Unsupported
};

struct MetadataProbeOptions {
    std::string_view         loader_name{};
    std::string_view         file_path_utf8{};
    qv::core::PixelFormat    pixel_format = qv::core::PixelFormat::Unknown;
    qv::core::ColorMeta      color_meta{};
    std::span<const uint8_t> icc_bytes{};
    bool                     has_lut3d = false;
    uint32_t                 page_index = 0;
    uint32_t                 page_total = 1;
    // L2 chunk-skipping controls:
    const bool*              cancel_flag = nullptr;
    const std::atomic<bool>* cancel_atomic = nullptr;
    uint32_t                 max_read_bytes = 2u * 1024u * 1024u;
    uint32_t                 max_read_ops = 64u;
    uint32_t                 max_exif_payload_bytes = 512u * 1024u;
    bool                     want_exif = true;
};

// Extracts human-readable profile description from ICC v2 ('desc') or v4 ('mluc').
std::string ExtractIccDescriptionUtf8(std::span<const uint8_t> icc_bytes);

// Formats color profile label ("<ICC desc> [ICC]" / "<Space> (Tagged)" / "sRGB (Untagged)").
std::string FormatColorProfileUtf8(std::span<const uint8_t> icc_bytes,
                                   const qv::core::ColorMeta& color_meta,
                                   uint16_t exif_color_space,
                                   bool has_lut3d);

// Multi-container EXIF extraction: JPEG (APP1), PNG (eXIf), WebP (EXIF),
// TIFF/RAW (direct TIFF header), AVIF/HEIF/JXL (ISOBMFF/box Exif).
bool ExtractExifFromContainer(qv::core::IByteSource& src,
                              FormatKind kind,
                              ExifData& out_exif,
                              const MetadataProbeOptions& opts = {}) noexcept;

ImageMetadata ProbeImageMetadata(qv::core::IByteSource& src,
                                 FormatKind kind,
                                 const MetadataProbeOptions& opts = {},
                                 MetadataProbeStatus* out_status = nullptr);

// Existing slice overloads remain unchanged for unit tests and in-memory callers.
bool ExtractExifFromContainer(std::span<const uint8_t> head, FormatKind kind, ExifData& out_exif) noexcept;

// Unified metadata probe across containers (zero OS dependencies).
ImageMetadata ProbeImageMetadata(const uint8_t* head, size_t head_len, FormatKind kind,
                                 const MetadataProbeOptions& opts = {});

} // namespace qv::codecs
