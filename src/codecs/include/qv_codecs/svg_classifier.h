#pragma once
#include "qv_codecs/decoder.h"
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

namespace qv::codecs {

// 64 MiB hard decompression ceiling for .svgz / .wmz / .emz (audit 02#7).
inline constexpr size_t kMaxGzipDecompressBytes = 64u * 1024u * 1024u;

struct SvgFeatureProfile {
    bool     has_filters = false;        // <filter>, CSS filter:, backdrop-filter:
    bool     has_text = false;           // <text>, <tspan>, <textPath>
    bool     has_anim_or_script = false; // <animate*>, <set>, <script>, @keyframes, animation:
    bool     has_foreign_object = false; // <foreignObject>
    bool     has_mask_or_pattern = false;// <mask>, <pattern> (handled natively by PlutoSVG)
    uint32_t heavy_filter_count = 0;     // Total <filter> tags + CSS filter/backdrop-filter uses
    bool     needs_webview = false;      // True iff any of the 4 heavy feature classes matched
};

// Zero-allocation single-pass XML/CSS lexical scanner.
// Skips XML comments, CDATA outside <style>, PIs, closing tags, and plain text nodes.
SvgFeatureProfile ClassifySvgFeatures(std::string_view svg_utf8) noexcept;

// Checks for gzip magic (0x1F 0x8B).
bool IsGzipStream(std::span<const uint8_t> bytes) noexcept;

// Streaming zlib gzip decompression with hard output byte cap (default 64 MiB).
// Returns DecodeError::BudgetExceeded immediately if uncompressed stream exceeds max_bytes.
std::expected<void, DecodeError> InflateGzipWithLimit(
    std::span<const uint8_t> gz_bytes,
    std::vector<uint8_t>& out_bytes,
    size_t max_bytes = kMaxGzipDecompressBytes);

} // namespace qv::codecs
