#pragma once
#include "qv_codecs/decoder.h"
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include <cstdint>
#include <expected>
#include <string_view>

namespace qv::codecs {

struct PreviewRequest {
    uint32_t    target_max_edge = 320;
    const bool* cancel_flag = nullptr;
};

struct PreviewResult {
    qv::core::PixelFrame frame;
    bool                 used_embedded_thumbnail = false;
    bool                 used_streaming_downsample = false;
};

// Zero-full-map fast preview & thumbnail extractor:
//   - JPEG: reads <= 256 KiB prefix, validates EXIF thumbnail with 4 gates (valid JPEG > 512B,
//           parseable dimensions, max_edge >= max(target, 16), aspect ratio error < 5%),
//           inherits main EXIF orientation (2..8) when thumbnail lacks its own.
//   - PNG (> 16 MiB or > 16 MP): Wuffs 128 KiB streaming box-downsample, hard fuse at
//           > 256 MiB file / > 250,000px edge / > 512 MiB raw bytes, forbids full-decode fallback.
std::expected<PreviewResult, DecodeError> ExtractFastPreview(
    qv::core::IByteSource& src,
    std::string_view ext_utf8,
    const PreviewRequest& req);

// Direct entry point for Wuffs 128 KiB streaming PNG thumbnail (exposed for unit tests & preview).
std::expected<qv::core::PixelFrame, DecodeError> DecodePngStreamingThumbnail(
    qv::core::IByteSource& src,
    uint32_t target_max_edge,
    const bool* cancel_flag = nullptr);

} // namespace qv::codecs
