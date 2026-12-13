#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_core/str_util.h"
#include "qv_core/supported_extensions.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

uint16_t ReadU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool EqExt(std::string_view ext, std::string_view target) noexcept {
    return qv::core::EqualsIgnoreCaseAscii(ext, target);
}

// Step 1: Extension-priority interception for RAW and vector/document containers.
FormatKind DetectByPriorityExtension(std::string_view ext) noexcept {
    if (ext.empty()) return FormatKind::Unknown;
    if (qv::core::IsRawExtension(ext)) return FormatKind::Raw;
    if (EqExt(ext, ".svg") || EqExt(ext, ".svgz")) return FormatKind::Svg;
    if (EqExt(ext, ".emf") || EqExt(ext, ".emz")) return FormatKind::Emf;
    if (EqExt(ext, ".wmf") || EqExt(ext, ".wmz")) return FormatKind::Wmf;
    if (EqExt(ext, ".pdf") || EqExt(ext, ".ai")) return FormatKind::Pdf;
    return FormatKind::Unknown;
}

FormatKind DetectIsoBmffBrand(std::span<const uint8_t> h) noexcept {
    if (h.size() < 12u || std::memcmp(h.data() + 4, "ftyp", 4) != 0) {
        return FormatKind::Unknown;
    }
    auto check_brand = [](const uint8_t* b) noexcept -> FormatKind {
        if (std::memcmp(b, "avif", 4) == 0 || std::memcmp(b, "avis", 4) == 0) return FormatKind::Avif;
        if (std::memcmp(b, "crx ", 4) == 0) return FormatKind::Raw;
        if (std::memcmp(b, "heic", 4) == 0 || std::memcmp(b, "heix", 4) == 0 ||
            std::memcmp(b, "hevc", 4) == 0 || std::memcmp(b, "hevx", 4) == 0 ||
            std::memcmp(b, "mif1", 4) == 0 || std::memcmp(b, "msf1", 4) == 0) {
            return FormatKind::Heif;
        }
        return FormatKind::Unknown;
    };
    const FormatKind major = check_brand(h.data() + 8);
    if (major == FormatKind::Avif || major == FormatKind::Raw) return major;

    FormatKind fallback = major;
    for (size_t off = 16u; off + 4u <= h.size(); off += 4u) {
        const FormatKind compat = check_brand(h.data() + off);
        if (compat == FormatKind::Avif || compat == FormatKind::Raw) return compat;
        if (fallback == FormatKind::Unknown && compat != FormatKind::Unknown) fallback = compat;
    }
    return fallback != FormatKind::Unknown ? fallback : FormatKind::Heif;
}

// Step 2: 64-byte magic sniffing with ICO secondary validation, WBMP ftyp guard, and TGA 3-check.
FormatKind DetectByMagic64(std::span<const uint8_t> h, uint64_t total_size) noexcept {
    const size_t n = h.size();
    if (n < 2u) return FormatKind::Unknown;

    // JPEG
    if (n >= 3u && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) return FormatKind::Jpeg;

    // PNG
    static constexpr uint8_t kPng[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n >= 8u && std::memcmp(h.data(), kPng, 8) == 0) return FormatKind::Png;

    // RIFF: WebP / ANI
    if (n >= 12u && std::memcmp(h.data(), "RIFF", 4) == 0) {
        if (std::memcmp(h.data() + 8, "WEBP", 4) == 0) return FormatKind::WebP;
        if (std::memcmp(h.data() + 8, "ACON", 4) == 0) return FormatKind::Ani;
    }

    // GIF
    if (n >= 6u && (std::memcmp(h.data(), "GIF87a", 6) == 0 || std::memcmp(h.data(), "GIF89a", 6) == 0)) {
        return FormatKind::Gif;
    }

    // JXL (naked codestream or ISOBMFF container)
    if (h[0] == 0xFF && h[1] == 0x0A) return FormatKind::Jxl;
    static constexpr uint8_t kJxlBox[12] = {0, 0, 0, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
    if (n >= 12u && std::memcmp(h.data(), kJxlBox, 12) == 0) return FormatKind::Jxl;

    // ISOBMFF (AVIF / HEIF / CR3) - must run BEFORE WBMP!
    if (n >= 12u && std::memcmp(h.data() + 4, "ftyp", 4) == 0) {
        return DetectIsoBmffBrand(h);
    }

    // BMP
    if (h[0] == 'B' && h[1] == 'M' && total_size >= 14u) return FormatKind::Bmp;

    // DDS / PSD / EXR / HDR / QOI / PDF
    if (n >= 4u && std::memcmp(h.data(), "DDS ", 4) == 0) return FormatKind::Dds;
    if (n >= 4u && std::memcmp(h.data(), "8BPS", 4) == 0) return FormatKind::Psd;
    if (n >= 4u && h[0] == 0x76 && h[1] == 0x2F && h[2] == 0x31 && h[3] == 0x01) return FormatKind::Exr;
    if (n >= 10u && (std::memcmp(h.data(), "#?RADIANCE", 10) == 0 || std::memcmp(h.data(), "#?RGBE", 6) == 0)) {
        return FormatKind::Hdr;
    }
    if (n >= 4u && std::memcmp(h.data(), "qoif", 4) == 0) return FormatKind::Qoi;
    if (n >= 5u && std::memcmp(h.data(), "%PDF-", 5) == 0) return FormatKind::Pdf;

    // TIFF / JXR
    if (n >= 4u) {
        if (h[0] == 'I' && h[1] == 'I' && h[2] == 0xBC && h[3] == 0x01) return FormatKind::Jxr;
        if ((h[0] == 'I' && h[1] == 'I' && (h[2] == 42 || h[2] == 43) && h[3] == 0) ||
            (h[0] == 'M' && h[1] == 'M' && h[2] == 0 && (h[3] == 42 || h[3] == 43))) {
            return FormatKind::Tiff;
        }
    }

    // PNM (P1..P7)
    if (n >= 3u && h[0] == 'P' && h[1] >= '1' && h[1] <= '7' &&
        (h[2] == ' ' || h[2] == '\n' || h[2] == '\r' || h[2] == '\t')) {
        return FormatKind::Pnm;
    }

    // EPS
    if (n >= 4u && ((h[0] == 0xC5 && h[1] == 0xD0 && h[2] == 0xD3 && h[3] == 0xC6) ||
                    (n >= 11u && std::memcmp(h.data(), "%!PS-Adobe-", 11) == 0))) {
        return FormatKind::Eps;
    }

    // ICO / CUR with strict secondary validation (audit 02 #4):
    // total_size >= 22, count in [1..256], first entry offset >= 6 + count * 16.
    if (n >= 22u && total_size >= 22u && h[0] == 0 && h[1] == 0 && (h[2] == 1 || h[2] == 2) && h[3] == 0) {
        const uint16_t count = ReadU16LE(h.data() + 4);
        const uint32_t first_off = ReadU32LE(h.data() + 18);
        const uint32_t min_off = 6u + static_cast<uint32_t>(count) * 16u;
        if (count >= 1u && count <= 256u && first_off >= min_off && first_off < total_size) {
            return (h[2] == 1) ? FormatKind::Ico : FormatKind::Cur;
        }
    }

    // PCX
    if (n >= 4u && h[0] == 0x0A && h[1] <= 5u && h[2] == 1u &&
        (h[3] == 1u || h[3] == 2u || h[3] == 4u || h[3] == 8u)) {
        return FormatKind::Pcx;
    }

    // TGA heuristic placed AFTER all explicit magics, with strict 3-check (audit 02 #4):
    // colormap_type in {0, 1}, image_type in {1,2,3,9,10,11}, valid bpp in {8,15,16,24,32}, non-zero dims.
    if (n >= 18u) {
        const uint8_t cmap_type = h[1];
        const uint8_t img_type = h[2];
        const uint16_t w = ReadU16LE(h.data() + 12);
        const uint16_t h_px = ReadU16LE(h.data() + 14);
        const uint8_t bpp = h[16];
        const bool valid_cmap = (cmap_type == 0u || cmap_type == 1u);
        const bool valid_type = (img_type == 1u || img_type == 2u || img_type == 3u ||
                                 img_type == 9u || img_type == 10u || img_type == 11u);
        const bool valid_bpp = (bpp == 8u || bpp == 15u || bpp == 16u || bpp == 24u || bpp == 32u);
        if (valid_cmap && valid_type && valid_bpp && w > 0u && h_px > 0u) {
            return FormatKind::Tga;
        }
    }

    // WBMP: starts with 0x00 0x00, explicitly guards against offset-4 'ftyp' (already handled above).
    if (n >= 4u && h[0] == 0x00 && h[1] == 0x00 && h[2] > 0u && h[3] > 0u) {
        if (!(n >= 8u && std::memcmp(h.data() + 4, "ftyp", 4) == 0)) {
            return FormatKind::Wbmp;
        }
    }

    return FormatKind::Unknown;
}

// Step 3: Extension fallback when magic is unknown.
FormatKind DetectByFallbackExtension(std::string_view ext) noexcept {
    if (ext.empty()) return FormatKind::Unknown;
    if (EqExt(ext, ".jpg") || EqExt(ext, ".jpeg") || EqExt(ext, ".jpe") || EqExt(ext, ".jfif")) return FormatKind::Jpeg;
    if (EqExt(ext, ".png") || EqExt(ext, ".apng")) return FormatKind::Png;
    if (EqExt(ext, ".gif")) return FormatKind::Gif;
    if (EqExt(ext, ".bmp") || EqExt(ext, ".dib")) return FormatKind::Bmp;
    if (EqExt(ext, ".webp")) return FormatKind::WebP;
    if (EqExt(ext, ".tga") || EqExt(ext, ".icb") || EqExt(ext, ".vda") || EqExt(ext, ".vst")) return FormatKind::Tga;
    if (EqExt(ext, ".jxl")) return FormatKind::Jxl;
    if (EqExt(ext, ".dds")) return FormatKind::Dds;
    if (EqExt(ext, ".jxr") || EqExt(ext, ".wdp") || EqExt(ext, ".hdp")) return FormatKind::Jxr;
    if (EqExt(ext, ".heic") || EqExt(ext, ".heif") || EqExt(ext, ".hif")) return FormatKind::Heif;
    if (EqExt(ext, ".avif") || EqExt(ext, ".avifs")) return FormatKind::Avif;
    if (EqExt(ext, ".ani")) return FormatKind::Ani;
    if (EqExt(ext, ".eps")) return FormatKind::Eps;
    if (EqExt(ext, ".wbmp")) return FormatKind::Wbmp;
    return FormatKind::Unknown;
}

class CodecRegistryImpl final : public CodecRegistry {
public:
    void RegisterDecoder(std::unique_ptr<IDecoder> decoder, int priority) override {
        if (!decoder) return;
        entries_.push_back(Entry{std::move(decoder), priority});
        std::stable_sort(entries_.begin(), entries_.end(),
                         [](const Entry& a, const Entry& b) { return a.priority > b.priority; });
    }

    ProbeInfo DetectAndProbe(qv::core::IByteSource& src, std::string_view ext_utf8) override {
        ProbeInfo info{};
        const FormatKind kind = DetectFormat(src, ext_utf8);
        info.format = kind;
        info.format_name = FormatKindName(kind);

        for (const auto& e : entries_) {
            ProbeInfo candidate{};
            if (e.decoder->Probe(src, ext_utf8, candidate)) {
                if (candidate.format == FormatKind::Unknown) {
                    candidate.format = kind;
                }
                if (candidate.format_name.empty()) {
                    candidate.format_name = FormatKindName(candidate.format);
                }
                return candidate;
            }
        }

        const FastHeaderProbe fast = ProbeImageHeaderFast(src, ext_utf8);
        if (fast.valid) {
            info.width = fast.width;
            info.height = fast.height;
            info.exif_orientation = fast.exif_orientation;
        }
        return info;
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeAuto(
        qv::core::IByteSource& src, std::string_view ext_utf8, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) {
            return std::unexpected(DecodeError::Cancelled);
        }
        if (src.Size() == 0) {
            return std::unexpected(DecodeError::CorruptData);
        }

        DecodeError last_err = DecodeError::UnsupportedFormat;
        for (const auto& e : entries_) {
            ProbeInfo probe{};
            if (!e.decoder->Probe(src, ext_utf8, probe)) {
                continue;
            }
            auto res = e.decoder->Decode(src, req);
            if (res.has_value()) {
                return res;
            }
            last_err = res.error();
            if (last_err == DecodeError::Cancelled || last_err == DecodeError::BudgetExceeded) {
                return res;
            }
            // If a decoder explicitly declined (e.g. CMYK JPEG), allow lower-priority fallback decoders.
            if (last_err != DecodeError::Declined && last_err != DecodeError::UnsupportedFormat) {
                return res;
            }
        }
        return std::unexpected(last_err);
    }

    std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateAnimationDecoder(
        qv::core::IByteSource& src, std::string_view ext_utf8) override {
        const FormatKind kind = DetectFormat(src, ext_utf8);
        switch (kind) {
            case FormatKind::WebP: return CreateWebPAnimationDecoder(src);
            case FormatKind::Avif: return CreateAvifAnimationDecoder(src);
            case FormatKind::Jxl:  return CreateJxlAnimationDecoder(src);
            case FormatKind::Gif:  return CreateGifAnimationDecoder(src);
            case FormatKind::Png:  return CreateApngAnimationDecoder(src);
            case FormatKind::Ani:  return CreateAniAnimationDecoder(src);
            default:               return std::unexpected(DecodeError::UnsupportedFormat);
        }
    }

private:
    struct Entry {
        std::unique_ptr<IDecoder> decoder;
        int                       priority = 0;
    };
    std::vector<Entry> entries_;
};

} // namespace

FormatKind DetectFormat(qv::core::IByteSource& src, std::string_view ext_utf8) noexcept {
    // Step 1: RAW & vector extension priority.
    const FormatKind step1 = DetectByPriorityExtension(ext_utf8);
    if (step1 != FormatKind::Unknown) {
        return step1;
    }

    // Step 2: First 64 bytes magic sniffing.
    const uint64_t total_size = src.Size();
    if (total_size >= 2u) {
        std::array<uint8_t, 64> buf{};
        const size_t want = static_cast<size_t>(std::min<uint64_t>(total_size, buf.size()));
        const size_t got = src.ReadAt(0, std::span<uint8_t>(buf.data(), want));
        const FormatKind step2 = DetectByMagic64(std::span<const uint8_t>(buf.data(), got), total_size);
        if (step2 != FormatKind::Unknown) {
            return step2;
        }
    }

    // Step 3: Extension fallback.
    return DetectByFallbackExtension(ext_utf8);
}

std::string_view FormatKindName(FormatKind kind) noexcept {
    switch (kind) {
        case FormatKind::Jpeg: return "JPEG";
        case FormatKind::Png:  return "PNG";
        case FormatKind::Gif:  return "GIF";
        case FormatKind::Bmp:  return "BMP";
        case FormatKind::WebP: return "WebP";
        case FormatKind::Avif: return "AVIF";
        case FormatKind::Heif: return "HEIF";
        case FormatKind::Jxl:  return "JXL";
        case FormatKind::Tiff: return "TIFF";
        case FormatKind::Ico:  return "ICO";
        case FormatKind::Cur:  return "CUR";
        case FormatKind::Ani:  return "ANI";
        case FormatKind::Psd:  return "PSD";
        case FormatKind::Exr:  return "EXR";
        case FormatKind::Hdr:  return "HDR";
        case FormatKind::Dds:  return "DDS";
        case FormatKind::Jxr:  return "JXR";
        case FormatKind::Tga:  return "TGA";
        case FormatKind::Qoi:  return "QOI";
        case FormatKind::Pcx:  return "PCX";
        case FormatKind::Pnm:  return "PNM";
        case FormatKind::Wbmp: return "WBMP";
        case FormatKind::Svg:  return "SVG";
        case FormatKind::Emf:  return "EMF";
        case FormatKind::Wmf:  return "WMF";
        case FormatKind::Eps:  return "EPS";
        case FormatKind::Pdf:  return "PDF";
        case FormatKind::Raw:  return "RAW";
        case FormatKind::Unknown:
        default:               return "Unknown";
    }
}

DecodeLane ClassifyDecodeLane(const ProbeInfo& info, uint64_t file_size_bytes) noexcept {
    constexpr uint64_t kMiB = 1024ull * 1024ull;
    constexpr uint64_t kKiB = 1024ull;

    if (info.width > 16384u || info.height > 16384u) {
        return DecodeLane::Heavy;
    }
    const uint64_t pixels = static_cast<uint64_t>(info.width) * static_cast<uint64_t>(info.height);

    switch (info.format) {
        case FormatKind::Jxl:
            return (file_size_bytes < kMiB && pixels < 2000000ull) ? DecodeLane::Fast : DecodeLane::Heavy;
        case FormatKind::Jpeg:
        case FormatKind::Bmp:
            return (pixels <= 8500000ull) ? DecodeLane::Fast : DecodeLane::Heavy;
        case FormatKind::Png:
        case FormatKind::WebP:
        case FormatKind::Gif:
        case FormatKind::Avif:
        case FormatKind::Heif:
            return (pixels <= 4000000ull) ? DecodeLane::Fast : DecodeLane::Heavy;
        case FormatKind::Raw:
        case FormatKind::Tiff:
            return (info.has_embedded_preview && pixels < 2000000ull) ? DecodeLane::Fast : DecodeLane::Heavy;
        case FormatKind::Svg:
            return (file_size_bytes <= 512ull * kKiB) ? DecodeLane::Fast : DecodeLane::Heavy;
        default:
            return (file_size_bytes < 2ull * kMiB && pixels < 2100000ull) ? DecodeLane::Fast : DecodeLane::Heavy;
    }
}

std::unique_ptr<CodecRegistry> CreateDefaultCodecRegistry() {
    auto reg = std::make_unique<CodecRegistryImpl>();
    reg->RegisterDecoder(CreateJpegDecoder(), 100);
    reg->RegisterDecoder(CreateWuffsDecoder(), 90);
    reg->RegisterDecoder(CreateGuardedJxlDecoder(CreateJxlDecoder()), 88);
    reg->RegisterDecoder(CreateAvifDecoder(), 86);
    reg->RegisterDecoder(CreateWebPDecoder(), 85);
    reg->RegisterDecoder(CreateTiffDecoder(), 80);
    reg->RegisterDecoder(CreatePsdDecoder(), 75);
    reg->RegisterDecoder(CreateExrHdrDecoder(), 70);
    reg->RegisterDecoder(CreateIcoAniDecoder(), 65);
    reg->RegisterDecoder(CreateStbEpsTgaDecoder(), 60);
    reg->RegisterDecoder(CreateSvgDecoder(), 58);
    reg->RegisterDecoder(CreateRawDecoder(), 55);
    return reg;
}

uint32_t GetCodecsLayerVersion() noexcept {
    return 0x07000100u;
}

} // namespace qv::codecs
