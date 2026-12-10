#include "viewer_info_meta.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::app {

namespace {

uint16_t ReadU16BE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t ReadU32BE(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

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
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string UppercaseExtFromPath(std::string_view path_utf8) {
    const size_t dot = path_utf8.find_last_of('.');
    const size_t slash = path_utf8.find_last_of("\\/");
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
        return {};
    }
    std::string ext;
    for (size_t i = dot + 1u; i < path_utf8.size() && ext.size() < 12u; ++i) {
        char c = path_utf8[i];
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        ext.push_back(c);
    }
    if (ext == "JPG") return "JPEG";
    if (ext == "TIF") return "TIFF";
    return ext;
}

const char* PixelFormatDetailLabel(qv::core::PixelFormat fmt) noexcept {
    switch (fmt) {
        case qv::core::PixelFormat::BGRA8:     return "8-bit RGBA";
        case qv::core::PixelFormat::BGRX8:     return "8-bit RGB";
        case qv::core::PixelFormat::RGBA8:     return "8-bit RGBA";
        case qv::core::PixelFormat::RGBA16U:   return "16-bit RGBA";
        case qv::core::PixelFormat::RGBA16F:   return "16-bit FP16";
        case qv::core::PixelFormat::RGBA32F:   return "32-bit FP32";
        case qv::core::PixelFormat::GRAY8:     return "8-bit Gray";
        case qv::core::PixelFormat::NV12:      return "8-bit 4:2:0";
        case qv::core::PixelFormat::P010:      return "10-bit 4:2:0";
        case qv::core::PixelFormat::YUV420P8:  return "8-bit 4:2:0";
        case qv::core::PixelFormat::YUV444P8:  return "8-bit 4:4:4";
        case qv::core::PixelFormat::YUV444P10: return "10-bit 4:4:4";
        default:                               return "";
    }
}

// Standard IJG Annex K luminance quantization table (zigzag order) for Q estimation.
constexpr uint8_t kIjgLumaZigzag[64] = {
    16, 11, 12, 14, 12, 10, 16, 14,
    13, 14, 18, 17, 16, 19, 24, 40,
    26, 24, 22, 22, 24, 49, 35, 37,
    29, 40, 58, 51, 61, 60, 57, 51,
    56, 55, 64, 72, 92, 78, 64, 68,
    87, 69, 55, 56, 80, 109, 81, 87,
    95, 98, 103, 104, 103, 62, 77, 113,
    121, 112, 100, 120, 92, 101, 103, 99
};

int EstimateJpegQualityFromLumaDqt(const uint16_t q[64]) noexcept {
    double ratio_sum = 0.0;
    int valid_cnt = 0;
    int all_ones = 1;
    for (int i = 0; i < 64; ++i) {
        if (q[i] > 1u) all_ones = 0;
        if (kIjgLumaZigzag[i] > 0u) {
            ratio_sum += static_cast<double>(q[i]) / static_cast<double>(kIjgLumaZigzag[i]);
            ++valid_cnt;
        }
    }
    if (all_ones) return 100;
    if (valid_cnt == 0) return -1;
    const double scale = (ratio_sum / static_cast<double>(valid_cnt)) * 100.0;
    double est = 0.0;
    if (scale <= 100.0) {
        est = 100.0 - scale * 0.5;
    } else {
        est = 5000.0 / scale;
    }
    return std::clamp(static_cast<int>(std::lround(est)), 1, 100);
}

std::string ProbeJpegDetails(std::span<const uint8_t> buf) {
    if (buf.size() < 4u || buf[0] != 0xFFu || buf[1] != 0xD8u) return {};
    size_t pos = 2u;
    std::string chroma;
    bool progressive = false;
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

        if (marker == 0xDBu && !has_dqt0) { // DQT
            size_t p = 0u;
            while (p < plen) {
                const uint8_t pq_tq = seg[p++];
                const uint8_t prec = (pq_tq >> 4) & 0x0Fu;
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
            if (marker == 0xC2u || marker == 0xCAu) progressive = true;
            if (plen >= 6u) {
                const uint8_t ncomp = seg[5];
                if (ncomp == 1u) {
                    chroma = "Gray";
                } else if (ncomp >= 3u && plen >= 6u + 9u) {
                    const uint8_t hv0 = seg[7];
                    const uint8_t hv1 = seg[10];
                    const uint8_t h0 = (hv0 >> 4) & 0x0Fu;
                    const uint8_t v0 = hv0 & 0x0Fu;
                    const uint8_t h1 = (hv1 >> 4) & 0x0Fu;
                    const uint8_t v1 = hv1 & 0x0Fu;
                    if (h1 > 0u && v1 > 0u) {
                        const uint8_t hr = h0 / h1;
                        const uint8_t vr = v0 / v1;
                        if (hr == 1u && vr == 1u) chroma = "4:4:4";
                        else if (hr == 2u && vr == 1u) chroma = "4:2:2";
                        else if (hr == 2u && vr == 2u) chroma = "4:2:0";
                        else if (hr == 1u && vr == 2u) chroma = "4:4:0";
                    }
                }
            }
        }
        pos += seg_len;
    }

    std::string out = "JPEG";
    if (!chroma.empty()) {
        out += ' ';
        out += chroma;
    }
    if (has_dqt0) {
        const int q = EstimateJpegQualityFromLumaDqt(dqt0);
        if (q > 0) {
            char qbuf[16]{};
            std::snprintf(qbuf, sizeof(qbuf), " Q~%d", q);
            out += qbuf;
        }
    }
    if (progressive) out += " Prog";
    return out;
}

std::string ProbePngDetails(std::span<const uint8_t> buf) {
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (buf.size() < 26u || std::memcmp(buf.data(), kSig, 8) != 0 ||
        std::memcmp(buf.data() + 12, "IHDR", 4) != 0) {
        return {};
    }
    const uint8_t bit_depth = buf[24];
    const uint8_t color_type = buf[25];
    const char* ct = "RGB";
    switch (color_type) {
        case 0u: ct = "Gray"; break;
        case 2u: ct = "RGB"; break;
        case 3u: ct = "Indexed"; break;
        case 4u: ct = "GrayA"; break;
        case 6u: ct = "RGBA"; break;
        default: break;
    }
    char out[48]{};
    std::snprintf(out, sizeof(out), "PNG %u-bit %s", static_cast<unsigned>(bit_depth), ct);
    return std::string(out);
}

std::string ProbeWebpDetails(std::span<const uint8_t> buf) {
    if (buf.size() < 24u || std::memcmp(buf.data(), "RIFF", 4) != 0 ||
        std::memcmp(buf.data() + 8, "WEBP", 4) != 0) {
        return {};
    }
    if (std::memcmp(buf.data() + 12, "VP8L", 4) == 0) return "WebP Lossless";
    if (std::memcmp(buf.data() + 12, "VP8 ", 4) == 0) return "WebP Lossy";
    if (std::memcmp(buf.data() + 12, "VP8X", 4) == 0) {
        const uint8_t flags = buf[20];
        std::string s = "WebP";
        if (flags & 0x02u) s += " Anim";
        if (flags & 0x10u) s += " RGBA";
        return s;
    }
    return "WebP";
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

const char* FlashLabel(int16_t flash) noexcept {
    if (flash < 0) return "";
    const bool fired = (flash & 0x01) != 0;
    const int mode = (flash >> 3) & 0x03;
    if (!fired) {
        if (mode == 2) return "Off (Compulsory)";
        if (mode == 3) return "Off (Auto)";
        return "No Flash";
    }
    if (mode == 1) return "Fired (Compulsory)";
    if (mode == 3) return "Fired (Auto)";
    return "Fired";
}

const char* MeteringLabel(int16_t m) noexcept {
    switch (m) {
        case 1: return "Average";
        case 2: return "Center-Weighted";
        case 3: return "Spot";
        case 4: return "Multi-Spot";
        case 5: return "Pattern";
        case 6: return "Partial";
        default: return "";
    }
}

const char* ExposureProgramLabel(int16_t p) noexcept {
    switch (p) {
        case 1: return "Manual";
        case 2: return "Normal";
        case 3: return "Aperture Priority";
        case 4: return "Shutter Priority";
        case 5: return "Creative";
        case 6: return "Action";
        case 7: return "Portrait";
        case 8: return "Landscape";
        default: return "";
    }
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

        // ICC v2 'desc' tag: [0..3]='desc', [4..7]=0, [8..11]=ascii_len, [12..]=ASCII string
        if (std::memcmp(tag, "desc", 4) == 0 && sz >= 12u) {
            const uint32_t alen = ReadU32BE(tag + 8u);
            const size_t avail = std::min<size_t>(alen, static_cast<size_t>(sz) - 12u);
            size_t actual = avail;
            while (actual > 0u && tag[12u + actual - 1u] == 0u) --actual;
            return CleanPrintableAscii(std::string_view(reinterpret_cast<const char*>(tag + 12u), actual));
        }

        // ICC v4 'mluc' tag: [0..3]='mluc', [8..11]=num_records, [12..15]=rec_size (>=12)
        if (std::memcmp(tag, "mluc", 4) == 0 && sz >= 28u) {
            const uint32_t num_rec = ReadU32BE(tag + 8u);
            const uint32_t rec_sz = ReadU32BE(tag + 12u);
            if (num_rec > 0u && rec_sz >= 12u && 16u + rec_sz <= sz) {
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

std::string BuildFormatDetailsUtf8(std::span<const uint8_t> header_bytes,
                                   std::string_view loader_name,
                                   std::string_view file_path_utf8,
                                   qv::core::PixelFormat pix_fmt) {
    if (!header_bytes.empty()) {
        if (std::string j = ProbeJpegDetails(header_bytes); !j.empty()) return j;
        if (std::string p = ProbePngDetails(header_bytes); !p.empty()) return p;
        if (std::string w = ProbeWebpDetails(header_bytes); !w.empty()) return w;
    }

    std::string base;
    if (!loader_name.empty() && loader_name != "N/A" && loader_name != "Unknown") {
        base.assign(loader_name);
    } else {
        base = UppercaseExtFromPath(file_path_utf8);
    }
    if (base.empty()) base = "Image";

    const char* pf = PixelFormatDetailLabel(pix_fmt);
    if (pf && pf[0] != '\0') {
        base += ' ';
        base += pf;
    }
    return base;
}

std::string BuildColorProfileUtf8(std::span<const uint8_t> icc_bytes,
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

void ApplyExifToInfoPanelData(const qv::codecs::ExifData& ex, qv::ui::InfoPanelData& out) {
    out.camera_utf8.clear();
    out.exposure_utf8.clear();
    out.exposure_bias_utf8.clear();
    out.lens_utf8.clear();
    out.focal_utf8.clear();
    out.focal_35mm_utf8.clear();
    out.flash_utf8.clear();
    out.white_balance_utf8.clear();
    out.metering_mode_utf8.clear();
    out.exposure_program_utf8.clear();
    out.software_utf8.clear();
    out.date_taken_utf8.clear();

    if (!ex.valid) return;

    if (!ex.model.empty()) {
        if (!ex.make.empty() && ex.model.find(ex.make) == std::string::npos) {
            out.camera_utf8 = ex.make + " " + ex.model;
        } else {
            out.camera_utf8 = ex.model;
        }
    } else if (!ex.make.empty()) {
        out.camera_utf8 = ex.make;
    }

    // v6 Exp order: "ISO 400  f/8.0  1/60s"
    char buf[64]{};
    auto append_exp = [&](std::string_view part) {
        if (part.empty()) return;
        if (!out.exposure_utf8.empty()) out.exposure_utf8 += "  ";
        out.exposure_utf8.append(part);
    };
    if (ex.iso_speed > 0u) {
        std::snprintf(buf, sizeof(buf), "ISO %u", static_cast<unsigned>(ex.iso_speed));
        append_exp(buf);
    }
    if (ex.f_number > 0.05) {
        std::snprintf(buf, sizeof(buf), "f/%.1f", ex.f_number);
        append_exp(buf);
    }
    if (ex.exposure_time > 0.0) {
        if (ex.exposure_time < 0.5) {
            const double denom = std::max(1.0, std::round(1.0 / ex.exposure_time));
            std::snprintf(buf, sizeof(buf), "1/%.0fs", denom);
        } else {
            std::snprintf(buf, sizeof(buf), "%.2fs", ex.exposure_time);
        }
        append_exp(buf);
    }

    if (ex.has_exposure_bias && std::fabs(ex.exposure_bias) >= 0.05) {
        std::snprintf(buf, sizeof(buf), "%+.1f EV", ex.exposure_bias);
        out.exposure_bias_utf8 = buf;
    }

    out.lens_utf8 = ex.lens_model;
    if (ex.focal_length > 0.1) {
        if (std::fabs(ex.focal_length - std::round(ex.focal_length)) < 0.05) {
            std::snprintf(buf, sizeof(buf), "%.0fmm", ex.focal_length);
        } else {
            std::snprintf(buf, sizeof(buf), "%.1fmm", ex.focal_length);
        }
        out.focal_utf8 = buf;
        if (ex.focal_length_35mm > 0u &&
            static_cast<int>(std::lround(ex.focal_length)) != static_cast<int>(ex.focal_length_35mm)) {
            std::snprintf(buf, sizeof(buf), "(%umm eq)", static_cast<unsigned>(ex.focal_length_35mm));
            out.focal_35mm_utf8 = buf;
        }
    }

    if (const char* fl = FlashLabel(ex.flash); fl[0] != '\0') out.flash_utf8 = fl;
    if (ex.white_balance == 0) out.white_balance_utf8 = "Auto";
    else if (ex.white_balance == 1) out.white_balance_utf8 = "Manual";
    if (const char* mm = MeteringLabel(ex.metering_mode); mm[0] != '\0') out.metering_mode_utf8 = mm;
    if (const char* ep = ExposureProgramLabel(ex.exposure_program); ep[0] != '\0') out.exposure_program_utf8 = ep;
    out.software_utf8 = ex.software;
    out.date_taken_utf8 = ex.date_time_original;
}

} // namespace qv::app
