#pragma once
#include "qv_codecs/exif_parser.h"
#include "qv_core/pixel_frame.h"
#include "qv_ui/info_panel.h"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qv::app {

// Extracts the human-readable profile description from an ICC v2 ('desc') or v4 ('mluc') profile.
std::string ExtractIccDescriptionUtf8(std::span<const uint8_t> icc_bytes);

// Probes the first 64 KiB header bytes for format-specific details (JPEG chroma + IJG Q estimate,
// PNG bit-depth/color-type, WebP lossy/lossless, etc.). Never returns "N/A".
std::string BuildFormatDetailsUtf8(std::span<const uint8_t> header_bytes,
                                   std::string_view loader_name,
                                   std::string_view file_path_utf8,
                                   qv::core::PixelFormat pix_fmt);

// Formats the color profile label matching v6 InfoPanel ("<ICC desc> [ICC]" or "<Space> (Untagged)").
std::string BuildColorProfileUtf8(std::span<const uint8_t> icc_bytes,
                                  const qv::core::ColorMeta& color_meta,
                                  uint16_t exif_color_space,
                                  bool has_lut3d);

// Populates all EXIF-derived InfoPanelData fields (Camera, Exp, Bias, Lens, Focal, Flash, W.Bal,
// Meter, Prog, Program, Date) from a parsed ExifData struct.
void ApplyExifToInfoPanelData(const qv::codecs::ExifData& ex, qv::ui::InfoPanelData& out);

} // namespace qv::app
