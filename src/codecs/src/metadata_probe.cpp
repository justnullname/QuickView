#include "qv_codecs/image_metadata.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::codecs {

namespace detail {
bool ExtractExifFromIsobmffOrJxl(std::span<const uint8_t> head, ExifData& out) noexcept;
bool ExtractExifFromIsobmffOrJxlSeekable(qv::core::SeekableByteReader& reader,
                                         const MetadataProbeOptions& opts,
                                         ExifData& out,
                                         bool& out_oversized) noexcept;
bool ParseExifTiffSeekable(qv::core::SeekableByteReader& reader, uint64_t tiff_base, ExifData& out) noexcept;
bool ExtractExifFromJpegSeekable(qv::core::SeekableByteReader& reader,
                                 const MetadataProbeOptions& opts,
                                 ExifData& out,
                                 bool& out_oversized) noexcept;
bool ExtractExifFromPngSeekable(qv::core::SeekableByteReader& reader,
                                const MetadataProbeOptions& opts,
                                ExifData& out,
                                bool& out_oversized) noexcept;
bool ExtractExifFromWebPSeekable(qv::core::SeekableByteReader& reader,
                                 const MetadataProbeOptions& opts,
                                 ExifData& out,
                                 bool& out_oversized) noexcept;
void ProbeJpegStructureSeekable(qv::core::SeekableByteReader& reader, ImageMetadata& out);
} // namespace detail

namespace {

uint16_t ReadU16BE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
}
uint32_t ReadU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
}
uint16_t ReadU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u));
}
uint32_t ReadU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
}
bool InBounds(size_t total, size_t off, size_t len) noexcept { return off <= total && len <= (total - off); }

std::string CleanPrintableAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c >= 0x20u && c <= 0x7Eu) out.push_back(static_cast<char>(c));
    }
    return std::string(qv::core::TrimAscii(out));
}

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp == 0u) return;
    if (cp < 0x80u) { out.push_back(static_cast<char>(cp)); return; }
    if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        return;
    }
    if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool ParseExifPayloadFlexible(std::span<const uint8_t> payload, ExifData& out) noexcept {
    if (payload.size() >= 14u && std::memcmp(payload.data(), "Exif\0\0", 6) == 0) {
        return ParseExifSegment(payload, out);
    }
    return ParseExifTiffBody(payload, out);
}

FormatKind InferFormatFromHead(std::span<const uint8_t> head) noexcept {
    if (head.size() < 8u) return FormatKind::Unknown;
    if (head[0] == 0xFFu && head[1] == 0xD8u) return FormatKind::Jpeg;
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (std::memcmp(head.data(), kPngSig, 8) == 0) return FormatKind::Png;
    if (head.size() >= 12u && std::memcmp(head.data(), "RIFF", 4) == 0 &&
        std::memcmp(head.data() + 8u, "WEBP", 4) == 0) {
        return FormatKind::WebP;
    }
    if ((head[0] == 'I' && head[1] == 'I' && ReadU16LE(head.data() + 2u) == 42u) ||
        (head[0] == 'M' && head[1] == 'M' && ReadU16BE(head.data() + 2u) == 42u)) {
        return FormatKind::Tiff;
    }
    static constexpr uint8_t kJxlBox[12] = {0, 0, 0, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
    if (head.size() >= 12u && std::memcmp(head.data(), kJxlBox, 12) == 0) return FormatKind::Jxl;
    if (head.size() >= 12u && std::memcmp(head.data() + 4u, "ftyp", 4) == 0) {
        if (std::memcmp(head.data() + 8u, "avif", 4) == 0 || std::memcmp(head.data() + 8u, "avis", 4) == 0) {
            return FormatKind::Avif;
        }
        return FormatKind::Heif;
    }
    return FormatKind::Unknown;
}

bool ExtractExifFromPng(std::span<const uint8_t> head, ExifData& out) noexcept {
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (head.size() < 20u || std::memcmp(head.data(), kSig, 8) != 0) return false;
    for (size_t pos = 8u; InBounds(head.size(), pos, 12u);) {
        const uint32_t clen = ReadU32BE(head.data() + pos);
        const uint8_t* ctype = head.data() + pos + 4u;
        const size_t data_off = pos + 8u;
        if (!InBounds(head.size(), data_off, static_cast<size_t>(clen) + 4u)) break;
        if (std::memcmp(ctype, "eXIf", 4) == 0) return ParseExifPayloadFlexible(head.subspan(data_off, clen), out);
        if (std::memcmp(ctype, "IEND", 4) == 0) break;
        pos = data_off + static_cast<size_t>(clen) + 4u;
    }
    return false;
}

bool ExtractExifFromWebP(std::span<const uint8_t> head, ExifData& out) noexcept {
    if (head.size() < 20u || std::memcmp(head.data(), "RIFF", 4) != 0 ||
        std::memcmp(head.data() + 8u, "WEBP", 4) != 0) return false;
    for (size_t pos = 12u; InBounds(head.size(), pos, 8u);) {
        const uint8_t* fourcc = head.data() + pos;
        const uint32_t clen = ReadU32LE(head.data() + pos + 4u);
        const size_t data_off = pos + 8u;
        if (!InBounds(head.size(), data_off, clen)) break;
        if (std::memcmp(fourcc, "EXIF", 4) == 0) return ParseExifPayloadFlexible(head.subspan(data_off, clen), out);
        const size_t step = static_cast<size_t>(clen) + (clen & 1u);
        if (!InBounds(head.size(), data_off, step)) break;
        pos = data_off + step;
    }
    return false;
}

constexpr uint8_t kIjgLumaZigzag[64] = {
    16, 11, 12, 14, 12, 10, 16, 14, 13, 14, 18, 17, 16, 19, 24, 40,
    26, 24, 22, 22, 24, 49, 35, 37, 29, 40, 58, 51, 61, 60, 57, 51,
    56, 55, 64, 72, 92, 78, 64, 68, 87, 69, 55, 56, 80, 109, 81, 87,
    95, 98, 103, 104, 103, 62, 77, 113, 121, 112, 100, 120, 92, 101, 103, 99
};

int EstimateJpegQualityFromLumaDqt(const uint16_t q[64]) noexcept {
    double ratio_sum = 0.0;
    bool all_ones = true;
    for (int i = 0; i < 64; ++i) {
        if (q[i] > 1u) all_ones = false;
        ratio_sum += static_cast<double>(q[i]) / static_cast<double>(kIjgLumaZigzag[i]);
    }
    if (all_ones) return 100;
    const double scale = (ratio_sum / 64.0) * 100.0;
    const double est = (scale <= 100.0) ? (100.0 - scale * 0.5) : (5000.0 / scale);
    return std::clamp(static_cast<int>(std::lround(est)), 1, 100);
}

void ProbeJpegStructure(std::span<const uint8_t> buf, ImageMetadata& out) {
    if (buf.size() < 4u || buf[0] != 0xFFu || buf[1] != 0xD8u) return;
    size_t pos = 2u;
    bool has_dqt0 = false;
    uint16_t dqt0[64]{};

    while (pos + 4u <= buf.size()) {
        if (buf[pos] != 0xFFu) { ++pos; continue; }
        while (pos < buf.size() && buf[pos] == 0xFFu) ++pos;
        if (pos >= buf.size()) break;
        const uint8_t marker = buf[pos++];
        if (marker == 0xD9u || marker == 0xDAu) break;
        if (marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u)) continue;
        if (pos + 2u > buf.size()) break;
        const uint16_t seg_len = ReadU16BE(buf.data() + pos);
        if (seg_len < 2u || pos + seg_len > buf.size()) break;
        const uint8_t* seg = buf.data() + pos + 2u;
        const size_t plen = static_cast<size_t>(seg_len) - 2u;

        if (marker == 0xDBu && !has_dqt0) {
            size_t p = 0u;
            while (p < plen) {
                const uint8_t pq_tq = seg[p++];
                const uint8_t prec = (pq_tq >> 4u) & 0x0Fu;
                const uint8_t tq = pq_tq & 0x0Fu;
                const size_t tbytes = (prec == 0u) ? 64u : 128u;
                if (p + tbytes > plen) break;
                if (tq == 0u) {
                    for (int i = 0; i < 64; ++i) {
                        dqt0[i] = (prec == 0u) ? seg[p + i] : ReadU16BE(seg + p + i * 2);
                    }
                    has_dqt0 = true;
                    break;
                }
                p += tbytes;
            }
        } else if ((marker >= 0xC0u && marker <= 0xC3u) || (marker >= 0xC5u && marker <= 0xC7u) ||
                   (marker >= 0xC9u && marker <= 0xCBu) || (marker >= 0xCDu && marker <= 0xCFu)) {
            if (marker == 0xC2u || marker == 0xCAu) out.is_progressive = true;
            if (plen >= 6u) {
                out.bit_depth = seg[0];
                out.height = ReadU16BE(seg + 1u);
                out.width = ReadU16BE(seg + 3u);
                out.channels = seg[5];
                if (out.channels == 1u) {
                    out.chroma_subsampling_utf8 = "Gray";
                } else if (out.channels >= 3u && plen >= 15u) {
                    const uint8_t h0 = (seg[7] >> 4u) & 0x0Fu, v0 = seg[7] & 0x0Fu;
                    const uint8_t h1 = (seg[10] >> 4u) & 0x0Fu, v1 = seg[10] & 0x0Fu;
                    if (h1 > 0u && v1 > 0u) {
                        const uint8_t hr = h0 / h1, vr = v0 / v1;
                        if (hr == 1u && vr == 1u) out.chroma_subsampling_utf8 = "4:4:4";
                        else if (hr == 2u && vr == 1u) out.chroma_subsampling_utf8 = "4:2:2";
                        else if (hr == 2u && vr == 2u) out.chroma_subsampling_utf8 = "4:2:0";
                        else if (hr == 1u && vr == 2u) out.chroma_subsampling_utf8 = "4:4:0";
                    }
                }
            }
        }
        pos += seg_len;
    }

    out.format_details_utf8 = "JPEG";
    if (!out.chroma_subsampling_utf8.empty()) {
        out.format_details_utf8 += ' ';
        out.format_details_utf8 += out.chroma_subsampling_utf8;
    }
    if (has_dqt0) {
        out.estimated_quality = EstimateJpegQualityFromLumaDqt(dqt0);
        if (out.estimated_quality > 0) {
            char qbuf[16]{};
            std::snprintf(qbuf, sizeof(qbuf), " Q~%d", out.estimated_quality);
            out.format_details_utf8 += qbuf;
        }
    }
    if (out.is_progressive) out.format_details_utf8 += " Prog";
}

void ProbePngStructure(std::span<const uint8_t> buf, ImageMetadata& out) {
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (buf.size() < 26u || std::memcmp(buf.data(), kSig, 8) != 0 ||
        std::memcmp(buf.data() + 12u, "IHDR", 4) != 0) {
        return;
    }
    out.width = ReadU32BE(buf.data() + 16u);
    out.height = ReadU32BE(buf.data() + 20u);
    out.bit_depth = buf[24];
    out.is_lossless = true;
    const uint8_t color_type = buf[25];
    const char* ct = "RGB";
    switch (color_type) {
        case 0u: ct = "Gray"; out.channels = 1u; break;
        case 2u: ct = "RGB"; out.channels = 3u; break;
        case 3u: ct = "Indexed"; out.channels = 3u; break;
        case 4u: ct = "GrayA"; out.channels = 2u; out.has_alpha = true; break;
        case 6u: ct = "RGBA"; out.channels = 4u; out.has_alpha = true; break;
        default: break;
    }
    char detail[48]{};
    std::snprintf(detail, sizeof(detail), "PNG %u-bit %s", static_cast<unsigned>(out.bit_depth), ct);
    out.format_details_utf8 = detail;
}

void ProbeWebpStructure(std::span<const uint8_t> buf, ImageMetadata& out) {
    if (buf.size() < 24u || std::memcmp(buf.data(), "RIFF", 4) != 0 ||
        std::memcmp(buf.data() + 8u, "WEBP", 4) != 0) return;
    out.bit_depth = 8u;
    const uint8_t* chunk = buf.data() + 12u;
    if (std::memcmp(chunk, "VP8L", 4) == 0) {
        out.is_lossless = true;
        out.format_details_utf8 = "WebP Lossless";
        if (buf.size() >= 25u && chunk[8] == 0x2Fu) {
            const uint32_t bits = ReadU32LE(chunk + 9u);
            out.width = (bits & 0x3FFFu) + 1u;
            out.height = ((bits >> 14u) & 0x3FFFu) + 1u;
            out.has_alpha = ((bits >> 28u) & 1u) != 0u;
        }
        return;
    }
    if (std::memcmp(chunk, "VP8 ", 4) == 0) {
        out.format_details_utf8 = "WebP Lossy";
        if (buf.size() >= 30u && chunk[11] == 0x9Du && chunk[12] == 0x01u && chunk[13] == 0x2Au) {
            out.width = static_cast<uint32_t>(ReadU16LE(chunk + 14u) & 0x3FFFu);
            out.height = static_cast<uint32_t>(ReadU16LE(chunk + 16u) & 0x3FFFu);
        }
        return;
    }
    if (std::memcmp(chunk, "VP8X", 4) == 0 && buf.size() >= 30u) {
        const uint8_t flags = buf[20];
        out.is_animated = (flags & 0x02u) != 0u;
        out.has_alpha = (flags & 0x10u) != 0u;
        out.width = 1u + (static_cast<uint32_t>(chunk[12]) | (static_cast<uint32_t>(chunk[13]) << 8u) | (static_cast<uint32_t>(chunk[14]) << 16u));
        out.height = 1u + (static_cast<uint32_t>(chunk[15]) | (static_cast<uint32_t>(chunk[16]) << 8u) | (static_cast<uint32_t>(chunk[17]) << 16u));
        out.format_details_utf8 = "WebP";
        if (out.is_animated) out.format_details_utf8 += " Anim";
        if (out.has_alpha) out.format_details_utf8 += " RGBA";
        return;
    }
    out.format_details_utf8 = "WebP";
}

const char* PrimariesName(qv::core::ColorPrimaries p) noexcept {
    switch (p) {
        case qv::core::ColorPrimaries::SRGB:      return "sRGB";
        case qv::core::ColorPrimaries::DisplayP3: return "Display P3";
        case qv::core::ColorPrimaries::AdobeRGB:  return "Adobe RGB";
        case qv::core::ColorPrimaries::Rec2020:   return "Rec.2020";
        case qv::core::ColorPrimaries::ProPhoto:  return "ProPhoto RGB";
        default:                                  return "";
    }
}

const char* PixelFormatDetailLabel(qv::core::PixelFormat fmt) noexcept {
    switch (fmt) {
        case qv::core::PixelFormat::BGRA8: case qv::core::PixelFormat::RGBA8: return "8-bit RGBA";
        case qv::core::PixelFormat::BGRX8:     return "8-bit RGB";
        case qv::core::PixelFormat::RGBA16U:   return "16-bit RGBA";
        case qv::core::PixelFormat::RGBA16F:   return "16-bit FP16";
        case qv::core::PixelFormat::RGBA32F:   return "32-bit FP32";
        case qv::core::PixelFormat::GRAY8:     return "8-bit Gray";
        case qv::core::PixelFormat::NV12: case qv::core::PixelFormat::YUV420P8: return "8-bit 4:2:0";
        case qv::core::PixelFormat::P010:      return "10-bit 4:2:0";
        case qv::core::PixelFormat::YUV444P8:  return "8-bit 4:4:4";
        case qv::core::PixelFormat::YUV444P10: return "10-bit 4:4:4";
        default:                               return "";
    }
}

std::string UppercaseExtFromPath(std::string_view path_utf8) {
    const size_t dot = path_utf8.find_last_of('.');
    const size_t slash = path_utf8.find_last_of("\\/");
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    std::string ext;
    for (size_t i = dot + 1u; i < path_utf8.size() && ext.size() < 12u; ++i) {
        char c = path_utf8[i];
        ext.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
    }
    if (ext == "JPG") return "JPEG";
    if (ext == "TIF") return "TIFF";
    return ext;
}

} // namespace

std::string ExtractIccDescriptionUtf8(std::span<const uint8_t> icc_bytes) {
    if (icc_bytes.size() < 132u) return {};
    const uint32_t tag_count = std::min<uint32_t>(ReadU32BE(icc_bytes.data() + 128u), 256u);
    for (uint32_t i = 0u; i < tag_count; ++i) {
        const size_t entry_off = 132u + static_cast<size_t>(i) * 12u;
        if (entry_off + 12u > icc_bytes.size()) break;
        if (std::memcmp(icc_bytes.data() + entry_off, "desc", 4) != 0) continue;

        const uint32_t off = ReadU32BE(icc_bytes.data() + entry_off + 4u);
        const uint32_t sz = ReadU32BE(icc_bytes.data() + entry_off + 8u);
        if (sz < 12u || off > icc_bytes.size() || sz > icc_bytes.size() - off) return {};
        const uint8_t* tag = icc_bytes.data() + off;

        if (std::memcmp(tag, "desc", 4) == 0 && sz >= 12u) {
            const uint32_t alen = ReadU32BE(tag + 8u);
            size_t actual = std::min<size_t>(alen, static_cast<size_t>(sz) - 12u);
            while (actual > 0u && tag[12u + actual - 1u] == 0u) --actual;
            return CleanPrintableAscii(std::string_view(reinterpret_cast<const char*>(tag + 12u), actual));
        }
        if (std::memcmp(tag, "mluc", 4) == 0 && sz >= 28u) {
            const uint32_t num_rec = ReadU32BE(tag + 8u);
            const uint32_t rec_sz = ReadU32BE(tag + 12u);
            if (num_rec > 0u && rec_sz >= 12u && rec_sz <= sz - 16u) {
                const uint32_t str_len = ReadU32BE(tag + 20u);
                const uint32_t str_off = ReadU32BE(tag + 24u);
                if (str_off < sz && str_len <= sz - str_off && str_len >= 2u) {
                    std::string out;
                    const uint32_t chars = std::min<uint32_t>(str_len / 2u, 128u);
                    for (uint32_t c = 0u; c < chars; ++c) {
                        const uint16_t u16 = ReadU16BE(tag + str_off + c * 2u);
                        if (u16 == 0u) break;
                        AppendUtf8Codepoint(out, u16);
                    }
                    return std::string(qv::core::TrimAscii(out));
                }
            }
        }
    }
    return {};
}

std::string FormatColorProfileUtf8(std::span<const uint8_t> icc_bytes,
                                   const qv::core::ColorMeta& color_meta,
                                   uint16_t exif_color_space,
                                   bool has_lut3d) {
    if (!icc_bytes.empty()) {
        std::string desc = ExtractIccDescriptionUtf8(icc_bytes);
        if (desc.empty()) {
            const char* pn = PrimariesName(color_meta.primaries);
            desc = (pn && pn[0] != '\0') ? std::string(pn) : std::string("Embedded");
        }
        return desc + " [ICC]";
    }
    const char* pn = PrimariesName(color_meta.primaries);
    if (pn && pn[0] != '\0' && color_meta.primaries != qv::core::ColorPrimaries::SRGB) {
        return std::string(pn) + (has_lut3d ? " [ICC]" : " (Tagged)");
    }
    if (exif_color_space == 2u) return "Adobe RGB (EXIF)";
    if (exif_color_space == 1u) return "sRGB (EXIF)";
    return "sRGB (Untagged)";
}

bool ExtractExifFromContainer(std::span<const uint8_t> head, FormatKind kind, ExifData& out_exif) noexcept {
    out_exif = ExifData{};
    if (head.size() < 8u) return false;
    const FormatKind eff = (kind == FormatKind::Unknown) ? InferFormatFromHead(head) : kind;
    switch (eff) {
        case FormatKind::Jpeg: return ParseExifFromJpeg(head, out_exif);
        case FormatKind::Png:  return ExtractExifFromPng(head, out_exif);
        case FormatKind::WebP: return ExtractExifFromWebP(head, out_exif);
        case FormatKind::Tiff:
        case FormatKind::Raw:  return ParseExifTiffBody(head, out_exif);
        case FormatKind::Avif:
        case FormatKind::Heif:
        case FormatKind::Jxl:  return detail::ExtractExifFromIsobmffOrJxl(head, out_exif);
        default:               return false;
    }
}

ImageMetadata ProbeImageMetadata(const uint8_t* head, size_t head_len, FormatKind kind,
                                 const MetadataProbeOptions& opts) {
    ImageMetadata out{};
    const std::span<const uint8_t> view = (head && head_len > 0u)
        ? std::span<const uint8_t>(head, head_len)
        : std::span<const uint8_t>{};

    out.format = (kind == FormatKind::Unknown && !view.empty()) ? InferFormatFromHead(view) : kind;
    out.page_index = opts.page_index;
    out.page_total = std::max<uint32_t>(1u, opts.page_total);
    out.primaries = opts.color_meta.primaries;
    out.transfer = opts.color_meta.transfer;
    out.max_cll_nits = opts.color_meta.max_cll_nits;
    out.max_fall_nits = opts.color_meta.max_fall_nits;
    out.is_hdr = (opts.pixel_format == qv::core::PixelFormat::RGBA16F ||
                  opts.pixel_format == qv::core::PixelFormat::RGBA32F ||
                  opts.color_meta.transfer == qv::core::TransferFn::PQ ||
                  opts.color_meta.transfer == qv::core::TransferFn::HLG);

    if (!view.empty()) {
        if (out.format == FormatKind::Jpeg) ProbeJpegStructure(view, out);
        else if (out.format == FormatKind::Png) ProbePngStructure(view, out);
        else if (out.format == FormatKind::WebP) ProbeWebpStructure(view, out);
        (void)ExtractExifFromContainer(view, out.format, out.exif);
    }

    if (out.format_details_utf8.empty()) {
        std::string base;
        if (!opts.loader_name.empty() && opts.loader_name != "N/A" && opts.loader_name != "Unknown") {
            base.assign(opts.loader_name);
        } else if (out.format != FormatKind::Unknown) {
            base.assign(FormatKindName(out.format));
        } else {
            base = UppercaseExtFromPath(opts.file_path_utf8);
        }
        if (base.empty()) base = "Image";
        if (const char* pf = PixelFormatDetailLabel(opts.pixel_format); pf && pf[0] != '\0') {
            base += ' ';
            base += pf;
        }
        out.format_details_utf8 = std::move(base);
    }
    if (out.bit_depth == 0u && opts.color_meta.nominal_bits > 0u) out.bit_depth = opts.color_meta.nominal_bits;
    if (!opts.icc_bytes.empty()) out.icc_description_utf8 = ExtractIccDescriptionUtf8(opts.icc_bytes);
    out.color_profile_utf8 = FormatColorProfileUtf8(opts.icc_bytes, opts.color_meta, out.exif.color_space, opts.has_lut3d);
    if (out.exif.has_gps) out.gps_formatted_utf8 = FormatGpsCoordinatesUtf8(out.exif);
    return out;
}

namespace {

bool DispatchSeekableExif(qv::core::SeekableByteReader& reader, FormatKind eff,
                          const MetadataProbeOptions& opts, ExifData& out_exif,
                          bool& out_oversized, bool& out_supported) noexcept {
    out_supported = true;
    switch (eff) {
        case FormatKind::Jpeg: return detail::ExtractExifFromJpegSeekable(reader, opts, out_exif, out_oversized);
        case FormatKind::Png:  return detail::ExtractExifFromPngSeekable(reader, opts, out_exif, out_oversized);
        case FormatKind::WebP: return detail::ExtractExifFromWebPSeekable(reader, opts, out_exif, out_oversized);
        case FormatKind::Tiff:
        case FormatKind::Raw:  return detail::ParseExifTiffSeekable(reader, 0u, out_exif);
        case FormatKind::Avif:
        case FormatKind::Heif:
        case FormatKind::Jxl:  return detail::ExtractExifFromIsobmffOrJxlSeekable(reader, opts, out_exif, out_oversized);
        default:               out_supported = false; return false;
    }
}

} // namespace

bool ExtractExifFromContainer(qv::core::IByteSource& src, FormatKind kind,
                              ExifData& out_exif, const MetadataProbeOptions& opts) noexcept {
    out_exif = ExifData{};
    if (src.Size() < 8u) return false;
    qv::core::SeekableByteReader reader(
        src, {opts.cancel_flag, opts.max_read_bytes, opts.max_read_ops, opts.cancel_atomic});
    FormatKind eff = kind;
    if (eff == FormatKind::Unknown) {
        uint8_t head[16]{};
        const size_t n = static_cast<size_t>(std::min<uint64_t>(src.Size(), sizeof(head)));
        if (!reader.ReadExactAt(0u, std::span<uint8_t>(head, n))) return false;
        eff = InferFormatFromHead(std::span<const uint8_t>(head, n));
    }
    bool oversized = false, supported = true;
    return DispatchSeekableExif(reader, eff, opts, out_exif, oversized, supported);
}

ImageMetadata ProbeImageMetadata(qv::core::IByteSource& src, FormatKind kind,
                                 const MetadataProbeOptions& opts, MetadataProbeStatus* out_status) {
    ImageMetadata out{};
    out.page_index = opts.page_index; out.page_total = std::max<uint32_t>(1u, opts.page_total);
    out.primaries = opts.color_meta.primaries; out.transfer = opts.color_meta.transfer;
    out.max_cll_nits = opts.color_meta.max_cll_nits; out.max_fall_nits = opts.color_meta.max_fall_nits;
    out.is_hdr = (opts.pixel_format == qv::core::PixelFormat::RGBA16F || opts.pixel_format == qv::core::PixelFormat::RGBA32F ||
                  opts.color_meta.transfer == qv::core::TransferFn::PQ || opts.color_meta.transfer == qv::core::TransferFn::HLG);

    MetadataProbeStatus status = MetadataProbeStatus::Ok;
    qv::core::SeekableByteReader reader(
        src, {opts.cancel_flag, opts.max_read_bytes, opts.max_read_ops, opts.cancel_atomic});
    if (reader.IsCancelled()) {
        status = MetadataProbeStatus::Cancelled;
    } else if (src.Size() >= 8u) {
        uint8_t head[64]{};
        const size_t hlen = static_cast<size_t>(std::min<uint64_t>(src.Size(), sizeof(head)));
        if (reader.ReadExactAt(0u, std::span<uint8_t>(head, hlen))) {
            const std::span<const uint8_t> hview(head, hlen);
            out.format = (kind == FormatKind::Unknown) ? InferFormatFromHead(hview) : kind;
            if (out.format == FormatKind::Jpeg) detail::ProbeJpegStructureSeekable(reader, out);
            else if (out.format == FormatKind::Png) ProbePngStructure(hview, out);
            else if (out.format == FormatKind::WebP) ProbeWebpStructure(hview, out);

            bool oversized = false, supported = true;
            if (opts.want_exif && !reader.IsCancelled()) {
                (void)DispatchSeekableExif(reader, out.format, opts, out.exif, oversized, supported);
                if (!supported) status = MetadataProbeStatus::Unsupported;
            }
            if (reader.LastStatus() == qv::core::ByteReadStatus::Cancelled) status = MetadataProbeStatus::Cancelled;
            else if (reader.LastStatus() == qv::core::ByteReadStatus::BudgetExceeded) status = MetadataProbeStatus::BudgetExceeded;
            else if (oversized || !opts.want_exif) status = MetadataProbeStatus::Partial;
        } else if (reader.LastStatus() == qv::core::ByteReadStatus::Cancelled) status = MetadataProbeStatus::Cancelled;
        else if (reader.LastStatus() == qv::core::ByteReadStatus::BudgetExceeded) status = MetadataProbeStatus::BudgetExceeded;
    } else {
        out.format = kind; status = MetadataProbeStatus::Unsupported;
    }

    if (out.format_details_utf8.empty()) {
        std::string base = (!opts.loader_name.empty() && opts.loader_name != "N/A" && opts.loader_name != "Unknown")
                               ? std::string(opts.loader_name)
                               : (out.format != FormatKind::Unknown ? std::string(FormatKindName(out.format)) : UppercaseExtFromPath(opts.file_path_utf8));
        if (base.empty()) base = "Image";
        if (const char* pf = PixelFormatDetailLabel(opts.pixel_format); pf && pf[0] != '\0') { base += ' '; base += pf; }
        out.format_details_utf8 = std::move(base);
    }
    if (out.bit_depth == 0u && opts.color_meta.nominal_bits > 0u) out.bit_depth = opts.color_meta.nominal_bits;
    if (!opts.icc_bytes.empty()) out.icc_description_utf8 = ExtractIccDescriptionUtf8(opts.icc_bytes);
    out.color_profile_utf8 = FormatColorProfileUtf8(opts.icc_bytes, opts.color_meta, out.exif.color_space, opts.has_lut3d);
    if (out.exif.has_gps) out.gps_formatted_utf8 = FormatGpsCoordinatesUtf8(out.exif);
    if (out_status) *out_status = status;
    return out;
}

} // namespace qv::codecs
