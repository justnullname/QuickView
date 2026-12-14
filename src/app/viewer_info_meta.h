#pragma once
#include "qv_codecs/exif_parser.h"
#include "qv_codecs/image_metadata.h"
#include "qv_core/config_store.h"
#include "qv_core/pixel_frame.h"
#include "qv_pal/platform.h"
#include "qv_ui/info_panel.h"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qv::app {

class ViewerColorBridge;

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

// Populates HDR Summary + 14-field InfoPanelHdrProData from active ColorBridge, ImageMetadata, and Config.
void PopulateHdrProInfo(const ViewerColorBridge* color_bridge,
                        const qv::codecs::ImageMetadata* ready_meta,
                        qv::core::PixelFormat pix_fmt,
                        const qv::core::AppConfig* cfg,
                        qv::ui::InfoPanelData& out);

// Computes Shannon entropy H = -sum(p_i * log2(p_i)) from a 256-bin luminance histogram.
double ComputeShannonEntropyFromLumaHist(const uint32_t hist_luma[256], uint32_t total_pixels) noexcept;

// Computes sampled 1px-kernel Laplacian variance (<= 256x256 grid) for Sharpness telemetry.
bool ComputeSampledLaplacianSharpness(const qv::core::PixelFrame& frame, double& out_sharpness) noexcept;

} // namespace qv::app
