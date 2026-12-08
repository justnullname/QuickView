#include "qv_codecs/preview_extractor.h"
#include "qv_codecs/exif_parser.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr size_t   kJpegExifPrefixMax = 256u * 1024u;
constexpr uint64_t kPngStreamFileThreshold = 16ull * kMiB;
constexpr uint64_t kPngStreamPixelThreshold = 16000000ull;

class SliceByteSource final : public qv::core::IByteSource {
public:
    explicit SliceByteSource(std::span<const uint8_t> view) noexcept : view_(view) {}
    uint64_t Size() const noexcept override { return view_.size(); }
    bool IsMapped() const noexcept override { return true; }
    std::span<const uint8_t> MappedView() const noexcept override { return view_; }
    size_t ReadAt(uint64_t offset, std::span<uint8_t> dst) noexcept override {
        if (offset >= view_.size() || dst.empty()) return 0;
        const size_t avail = static_cast<size_t>(view_.size() - offset);
        const size_t n = std::min(avail, dst.size());
        std::memcpy(dst.data(), view_.data() + offset, n);
        return n;
    }

private:
    std::span<const uint8_t> view_;
};

std::expected<PreviewResult, DecodeError> ExtractJpegPreview(
    qv::core::IByteSource& src, const PreviewRequest& req) {
    const uint64_t file_size = src.Size();
    const size_t prefix_len = static_cast<size_t>(std::min<uint64_t>(file_size, kJpegExifPrefixMax));
    std::vector<uint8_t> prefix(prefix_len);
    const size_t rd = src.ReadAt(0, std::span<uint8_t>(prefix));
    prefix.resize(rd);

    const std::span<const uint8_t> prefix_span(prefix);
    SliceByteSource prefix_src(prefix_span);
    const FastHeaderProbe main_hdr = ProbeImageHeaderFast(prefix_src, ".jpg");

    ExifData exif{};
    if (ParseExifFromJpeg(prefix_span, exif) && exif.has_thumbnail) {
        // Gate 1: valid JPEG signature and > 512 bytes.
        const bool in_prefix =
            exif.thumb_offset < prefix_span.size() &&
            exif.thumb_length > 512u &&
            exif.thumb_length <= (prefix_span.size() - exif.thumb_offset);
        if (in_prefix) {
            const std::span<const uint8_t> thumb_bytes =
                prefix_span.subspan(exif.thumb_offset, exif.thumb_length);
            if (thumb_bytes.size() > 512u && thumb_bytes[0] == 0xFF && thumb_bytes[1] == 0xD8) {
                SliceByteSource thumb_src(thumb_bytes);
                const FastHeaderProbe thumb_hdr = ProbeImageHeaderFast(thumb_src, ".jpg");

                // Gate 2: parseable dimensions.
                if (thumb_hdr.valid && thumb_hdr.width > 0u && thumb_hdr.height > 0u) {
                    const uint32_t thumb_max = std::max(thumb_hdr.width, thumb_hdr.height);
                    const uint32_t min_required = std::max<uint32_t>(req.target_max_edge, 16u);

                    // Gate 3: max edge >= max(target, 16).
                    if (thumb_max >= min_required) {
                        // Gate 4: aspect ratio relative error strictly < 5% vs main image.
                        bool ar_ok = true;
                        if (main_hdr.valid && main_hdr.width > 0u && main_hdr.height > 0u) {
                            const double main_ar = static_cast<double>(main_hdr.width) / static_cast<double>(main_hdr.height);
                            const double thumb_ar = static_cast<double>(thumb_hdr.width) / static_cast<double>(thumb_hdr.height);
                            const double rel_err = std::fabs(thumb_ar - main_ar) / std::max(main_ar, 1e-6);
                            // Also check swapped AR in case thumbnail was pre-rotated while main wasn't.
                            const double inv_ar = static_cast<double>(thumb_hdr.height) / static_cast<double>(thumb_hdr.width);
                            const double rel_err_swapped = std::fabs(inv_ar - main_ar) / std::max(main_ar, 1e-6);
                            ar_ok = (std::min(rel_err, rel_err_swapped) < 0.05);
                        }

                        if (ar_ok) {
                            auto dec = CreateJpegDecoder();
                            DecodeRequest dreq{};
                            dreq.target_max_edge = req.target_max_edge;
                            dreq.is_thumbnail = true;
                            dreq.allow_yuv_output = false;
                            dreq.cancel_flag = req.cancel_flag;
                            auto decoded = dec->Decode(thumb_src, dreq);
                            if (decoded.has_value()) {
                                // Inherit main image EXIF orientation (2..8) when thumbnail lacks its own.
                                if (decoded->exif_orientation <= 1u && exif.orientation >= 2u && exif.orientation <= 8u) {
                                    decoded->exif_orientation = exif.orientation;
                                }
                                if (main_hdr.valid) {
                                    decoded->source_width = main_hdr.width;
                                    decoded->source_height = main_hdr.height;
                                }
                                PreviewResult out{};
                                out.frame = std::move(*decoded);
                                out.used_embedded_thumbnail = true;
                                return out;
                            }
                        }
                    }
                }
            }
        }
    }

    // Fallback: native TurboJPEG scaled decode (1/8..1/1 frequency-domain DCT scaling).
    auto dec = CreateJpegDecoder();
    DecodeRequest dreq{};
    dreq.target_max_edge = req.target_max_edge;
    dreq.is_thumbnail = true;
    dreq.allow_yuv_output = false;
    dreq.cancel_flag = req.cancel_flag;
    auto decoded = dec->Decode(src, dreq);
    if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
    }
    PreviewResult out{};
    out.frame = std::move(*decoded);
    out.used_embedded_thumbnail = false;
    return out;
}

std::expected<PreviewResult, DecodeError> ExtractPngPreview(
    qv::core::IByteSource& src, const PreviewRequest& req) {
    const uint64_t file_size = src.Size();
    const FastHeaderProbe hdr = ProbeImageHeaderFast(src, ".png");
    const uint64_t pixels = hdr.valid ? (static_cast<uint64_t>(hdr.width) * static_cast<uint64_t>(hdr.height)) : 0ull;

    const bool use_streaming = (file_size > kPngStreamFileThreshold) || (pixels > kPngStreamPixelThreshold);
    if (use_streaming) {
        auto streamed = DecodePngStreamingThumbnail(src, req.target_max_edge, req.cancel_flag);
        if (streamed.has_value()) {
            PreviewResult out{};
            out.frame = std::move(*streamed);
            out.used_streaming_downsample = true;
            return out;
        }
        // Audit 02 #2: forbid full-decode fallback when streaming fails on huge PNGs (>128 MiB or >256 MiB pixel budget).
        const uint64_t raw_rgba_bytes = pixels * 4ull;
        if (file_size > 128ull * kMiB || raw_rgba_bytes > 256ull * kMiB ||
            streamed.error() == DecodeError::BudgetExceeded ||
            streamed.error() == DecodeError::Cancelled) {
            return std::unexpected(streamed.error());
        }
    }

    // Small/medium PNG direct decode via Wuffs.
    auto dec = CreateWuffsDecoder();
    DecodeRequest dreq{};
    dreq.target_max_edge = req.target_max_edge;
    dreq.is_thumbnail = true;
    dreq.allow_yuv_output = false;
    dreq.cancel_flag = req.cancel_flag;
    auto decoded = dec->Decode(src, dreq);
    if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
    }
    PreviewResult out{};
    out.frame = std::move(*decoded);
    return out;
}

} // namespace

std::expected<PreviewResult, DecodeError> ExtractFastPreview(
    qv::core::IByteSource& src,
    std::string_view ext_utf8,
    const PreviewRequest& req) {
    if (req.cancel_flag && *req.cancel_flag) {
        return std::unexpected(DecodeError::Cancelled);
    }
    if (src.Size() == 0) {
        return std::unexpected(DecodeError::CorruptData);
    }

    const FormatKind kind = DetectFormat(src, ext_utf8);
    if (kind == FormatKind::Jpeg) {
        return ExtractJpegPreview(src, req);
    }
    if (kind == FormatKind::Png) {
        return ExtractPngPreview(src, req);
    }
    if (kind == FormatKind::Jxl) {
        auto dec = CreateJxlDecoder();
        DecodeRequest dreq{};
        dreq.target_max_edge = req.target_max_edge;
        dreq.is_thumbnail = true;
        dreq.fast_first_frame_preview = true;
        dreq.allow_yuv_output = false;
        dreq.cancel_flag = req.cancel_flag;
        // For >32 MiB JXL files, stream only the first 8 MiB prefix to extract 1:8 DC (Audit 02 #3).
        constexpr uint64_t kJxlPrefixThreshold = 32ull * kMiB;
        constexpr size_t   kJxlPrefixCap = 8u * 1024u * 1024u;
        std::expected<qv::core::PixelFrame, DecodeError> decoded = std::unexpected(DecodeError::CorruptData);
        if (src.Size() > kJxlPrefixThreshold) {
            if (src.IsMapped()) {
                auto mv = src.MappedView();
                SliceByteSource prefix_src(mv.subspan(0, std::min(mv.size(), kJxlPrefixCap)));
                decoded = dec->Decode(prefix_src, dreq);
            } else {
                std::vector<uint8_t> prefix(kJxlPrefixCap);
                const size_t got = src.ReadAt(0, std::span<uint8_t>(prefix));
                prefix.resize(got);
                SliceByteSource prefix_src(prefix);
                decoded = dec->Decode(prefix_src, dreq);
            }
        } else {
            decoded = dec->Decode(src, dreq);
        }
        if (!decoded.has_value()) return std::unexpected(decoded.error());
        PreviewResult out{};
        out.frame = std::move(*decoded);
        out.used_streaming_downsample = true;
        return out;
    }
    if (kind == FormatKind::Avif) {
        auto dec = CreateAvifDecoder();
        DecodeRequest dreq{};
        dreq.target_max_edge = req.target_max_edge;
        dreq.is_thumbnail = true;
        dreq.allow_yuv_output = false;
        dreq.cancel_flag = req.cancel_flag;
        auto decoded = dec->Decode(src, dreq);
        if (!decoded.has_value()) return std::unexpected(decoded.error());
        PreviewResult out{};
        out.frame = std::move(*decoded);
        return out;
    }
    if (kind == FormatKind::WebP) {
        auto dec = CreateWebPDecoder();
        DecodeRequest dreq{};
        dreq.target_max_edge = req.target_max_edge;
        dreq.is_thumbnail = true;
        dreq.allow_yuv_output = false;
        dreq.cancel_flag = req.cancel_flag;
        auto decoded = dec->Decode(src, dreq);
        if (!decoded.has_value()) return std::unexpected(decoded.error());
        PreviewResult out{};
        out.frame = std::move(*decoded);
        return out;
    }

    // Fallback for GIF/BMP via Wuffs.
    if (kind == FormatKind::Gif || kind == FormatKind::Bmp) {
        auto dec = CreateWuffsDecoder();
        DecodeRequest dreq{};
        dreq.target_max_edge = req.target_max_edge;
        dreq.is_thumbnail = true;
        dreq.allow_yuv_output = false;
        dreq.cancel_flag = req.cancel_flag;
        auto decoded = dec->Decode(src, dreq);
        if (!decoded.has_value()) return std::unexpected(decoded.error());
        PreviewResult out{};
        out.frame = std::move(*decoded);
        return out;
    }

    // PSD/PSB embedded 8BIM preview, RAW embedded thumbnail (no demosaic), TIFF/EXR/ICO/Legacy.
    if (kind == FormatKind::Psd || kind == FormatKind::Raw || kind == FormatKind::Tiff ||
        kind == FormatKind::Exr || kind == FormatKind::Hdr || kind == FormatKind::Ico ||
        kind == FormatKind::Cur || kind == FormatKind::Ani || kind == FormatKind::Tga ||
        kind == FormatKind::Qoi || kind == FormatKind::Pcx || kind == FormatKind::Pnm ||
        kind == FormatKind::Wbmp || kind == FormatKind::Eps) {
        auto reg = CreateDefaultCodecRegistry();
        DecodeRequest dreq{};
        dreq.target_max_edge = req.target_max_edge;
        dreq.is_thumbnail = true;
        dreq.allow_yuv_output = false;
        dreq.cancel_flag = req.cancel_flag;
        auto decoded = reg->DecodeAuto(src, ext_utf8, dreq);
        if (!decoded.has_value()) return std::unexpected(decoded.error());
        PreviewResult out{};
        out.frame = std::move(*decoded);
        out.used_embedded_thumbnail = (kind == FormatKind::Raw || kind == FormatKind::Psd);
        return out;
    }

    (void)kKiB;
    return std::unexpected(DecodeError::UnsupportedFormat);
}

} // namespace qv::codecs
