#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include <algorithm>
#include <cstring>
#include <vector>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "wuffs_config.h"
#include "wuffs-v0.4.c"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

// Declaration-only stb_image (single implementation lives in codec_exr_hdr.cpp).
#define STBI_NO_STDIO
#include "stb_image.h"

namespace qv::codecs {

namespace {

constexpr uint32_t kMaxPcxEdge = 32768u;
constexpr size_t   kEpsXmpHeadScan = 4u * 1024u * 1024u;
constexpr size_t   kEpsXmpTailScan = 512u * 1024u;
constexpr size_t   kEpsMaxXmpDecodedBytes = 4u * 1024u * 1024u;
constexpr size_t   kEpsAsciiScanCap = 64u * 1024u;
constexpr uint32_t kEpsAsciiMaxEdge = 8192u;
constexpr uint64_t kEpsAsciiMaxPixels = 64ull * 1024ull * 1024ull;

uint16_t RdU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t RdU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

class SliceSource final : public qv::core::IByteSource {
public:
    explicit SliceSource(std::span<const uint8_t> s) : s_(s) {}
    uint64_t Size() const noexcept override { return s_.size(); }
    bool IsMapped() const noexcept override { return true; }
    std::span<const uint8_t> MappedView() const noexcept override { return s_; }
    size_t ReadAt(uint64_t o, std::span<uint8_t> d) noexcept override {
        if (o >= s_.size()) return 0;
        const size_t n = std::min<size_t>(d.size(), static_cast<size_t>(s_.size() - o));
        std::memcpy(d.data(), s_.data() + o, n);
        return n;
    }
private:
    std::span<const uint8_t> s_;
};

template <typename DecoderT>
std::expected<qv::core::PixelFrame, DecodeError> DecodeWuffsLeaf(
    DecoderT& dec, std::span<const uint8_t> data, const DecodeRequest& req) {
    if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

    wuffs_base__io_buffer src_buf = wuffs_base__ptr_u8__reader(
        const_cast<uint8_t*>(data.data()), data.size(), true);
    wuffs_base__image_config ic{};
    wuffs_base__status st = dec.decode_image_config(&ic, &src_buf);
    if (!wuffs_base__status__is_ok(&st)) return std::unexpected(DecodeError::CorruptData);

    const uint32_t w = wuffs_base__pixel_config__width(&ic.pixcfg);
    const uint32_t h = wuffs_base__pixel_config__height(&ic.pixcfg);
    if (w == 0u || h == 0u || w > 65536u || h > 65536u) return std::unexpected(DecodeError::CorruptData);
    if (req.is_thumbnail && internal::ExceedsThumbnailBudget(w, h, 4u)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }

    const bool is_opaque =
        ic.pixcfg.pixel_format().transparency() == WUFFS_BASE__PIXEL_ALPHA_TRANSPARENCY__OPAQUE;
    wuffs_base__pixel_config__set(
        &ic.pixcfg, WUFFS_BASE__PIXEL_FORMAT__BGRA_NONPREMUL,
        WUFFS_BASE__PIXEL_SUBSAMPLING__NONE, w, h);

    const uint64_t wb_len = dec.workbuf_len().max_incl;
    if (wb_len > 256ull * 1024ull * 1024ull) return std::unexpected(DecodeError::BudgetExceeded);
    uint8_t* wb = (wb_len > 0u) ? qv::core::AllocFrameBytes(static_cast<size_t>(wb_len)) : nullptr;
    if (wb_len > 0u && !wb) return std::unexpected(DecodeError::OutOfMemory);
    struct WbGuard { uint8_t* p; ~WbGuard() { qv::core::FreeFrameBytes(nullptr, p); } } guard{wb};

    const uint32_t stride = w * 4u;
    const size_t bytes = static_cast<size_t>(stride) * h;
    uint8_t* mem = qv::core::AllocFrameBytes(bytes);
    if (!mem) return std::unexpected(DecodeError::OutOfMemory);
    std::memset(mem, 0, bytes);

    wuffs_base__pixel_buffer pb{};
    st = wuffs_base__pixel_buffer__set_from_slice(&pb, &ic.pixcfg, wuffs_base__make_slice_u8(mem, bytes));
    if (!wuffs_base__status__is_ok(&st)) {
        qv::core::FreeFrameBytes(nullptr, mem);
        return std::unexpected(DecodeError::CorruptData);
    }

    wuffs_base__frame_config fc{};
    st = dec.decode_frame_config(&fc, &src_buf);
    if (!wuffs_base__status__is_ok(&st)) {
        qv::core::FreeFrameBytes(nullptr, mem);
        return std::unexpected(DecodeError::CorruptData);
    }
    st = dec.decode_frame(&pb, &src_buf, WUFFS_BASE__PIXEL_BLEND__SRC,
                          wuffs_base__make_slice_u8(wb, static_cast<size_t>(wb_len)), nullptr);
    if (!wuffs_base__status__is_ok(&st)) {
        qv::core::FreeFrameBytes(nullptr, mem);
        return std::unexpected(DecodeError::CorruptData);
    }

    qv::core::PixelFrame frame{};
    frame.width = w;
    frame.height = h;
    frame.source_width = w;
    frame.source_height = h;
    frame.format = qv::core::PixelFormat::BGRA8;
    frame.planes[0] = {mem, w, h, stride};
    frame.free_fn = &qv::core::FreeFrameBytes;
    frame.total_cpu_bytes = bytes;
    frame.color.nominal_bits = 8u;
    frame.color.has_alpha = !is_opaque;
    frame.color.is_premultiplied = false;
    return frame;
}

// Native PCX RLE decoder (8bpp 256-color palette and 24bpp 3-plane RGB; max 32768x32768).
std::expected<qv::core::PixelFrame, DecodeError> DecodePcx(
    std::span<const uint8_t> data, const DecodeRequest& req) {
    if (data.size() < 128u || data[0] != 0x0Au || data[2] != 1u) {
        return std::unexpected(DecodeError::CorruptData);
    }
    const uint8_t bpp = data[3];
    const uint16_t xmin = RdU16LE(data.data() + 4u);
    const uint16_t ymin = RdU16LE(data.data() + 6u);
    const uint16_t xmax = RdU16LE(data.data() + 8u);
    const uint16_t ymax = RdU16LE(data.data() + 10u);
    const uint8_t planes = data[65];
    const uint16_t bytes_per_line = RdU16LE(data.data() + 66u);
    if (xmax < xmin || ymax < ymin) return std::unexpected(DecodeError::CorruptData);

    const uint32_t w = static_cast<uint32_t>(xmax - xmin) + 1u;
    const uint32_t h = static_cast<uint32_t>(ymax - ymin) + 1u;
    if (w == 0u || h == 0u || w > kMaxPcxEdge || h > kMaxPcxEdge) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    if (bpp != 8u || (planes != 1u && planes != 3u) || bytes_per_line < w) {
        return std::unexpected(DecodeError::Declined);
    }
    if (req.is_thumbnail && internal::ExceedsThumbnailBudget(w, h, 4u)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }

    const uint8_t* pal256 = nullptr;
    if (planes == 1u) {
        if (data.size() < 128u + 769u || data[data.size() - 769u] != 0x0Cu) {
            return std::unexpected(DecodeError::CorruptData);
        }
        pal256 = data.data() + (data.size() - 768u);
    }

    const uint32_t dst_stride = w * 4u;
    const size_t out_bytes = static_cast<size_t>(dst_stride) * h;
    uint8_t* out_mem = qv::core::AllocFrameBytes(out_bytes);
    if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);

    const size_t scan_bytes = static_cast<size_t>(bytes_per_line) * planes;
    std::vector<uint8_t> scan(scan_bytes, 0u);
    size_t pos = 128u;
    const size_t data_end = (planes == 1u) ? (data.size() - 769u) : data.size();

    for (uint32_t y = 0; y < h; ++y) {
        if ((y & 63u) == 0u && req.cancel_flag && *req.cancel_flag) {
            qv::core::FreeFrameBytes(nullptr, out_mem);
            return std::unexpected(DecodeError::Cancelled);
        }
        size_t di = 0;
        while (di < scan_bytes && pos < data_end) {
            const uint8_t b = data[pos++];
            if ((b & 0xC0u) == 0xC0u) {
                const uint32_t run = b & 0x3Fu;
                if (pos >= data_end) break;
                const uint8_t val = data[pos++];
                const size_t n = std::min<size_t>(run, scan_bytes - di);
                std::memset(scan.data() + di, val, n);
                di += n;
            } else {
                scan[di++] = b;
            }
        }
        uint8_t* drow = out_mem + static_cast<size_t>(y) * dst_stride;
        if (planes == 3u) {
            const uint8_t* pr = scan.data();
            const uint8_t* pg = scan.data() + bytes_per_line;
            const uint8_t* pb = scan.data() + static_cast<size_t>(bytes_per_line) * 2u;
            for (uint32_t x = 0; x < w; ++x) {
                drow[x * 4u + 0u] = pb[x];
                drow[x * 4u + 1u] = pg[x];
                drow[x * 4u + 2u] = pr[x];
                drow[x * 4u + 3u] = 255u;
            }
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t idx = scan[x];
                drow[x * 4u + 0u] = pal256[idx * 3u + 2u];
                drow[x * 4u + 1u] = pal256[idx * 3u + 1u];
                drow[x * 4u + 2u] = pal256[idx * 3u + 0u];
                drow[x * 4u + 3u] = 255u;
            }
        }
    }

    qv::core::PixelFrame frame{};
    frame.width = w;
    frame.height = h;
    frame.source_width = w;
    frame.source_height = h;
    frame.format = qv::core::PixelFormat::BGRA8;
    frame.planes[0] = {out_mem, w, h, dst_stride};
    frame.free_fn = &qv::core::FreeFrameBytes;
    frame.total_cpu_bytes = out_bytes;
    frame.color.nominal_bits = 8u;
    frame.color.has_alpha = false;
    frame.color.is_premultiplied = false;
    return frame;
}

int Base64Val(uint8_t c) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool DecodeBase64Bounded(std::span<const uint8_t> in, size_t max_out, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (uint8_t c : in) {
        if (c == '=' ) break;
        const int v = Base64Val(c);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out.size() >= max_out) return false;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    return !out.empty();
}

int HexVal(uint8_t c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 4-level zero-dependency EPS embedded preview extractor (Audit 02 §1.1 & #8).
std::expected<qv::core::PixelFrame, DecodeError> DecodeEpsPreview(
    std::span<const uint8_t> data, const DecodeRequest& req) {
    // Level 1 & 2: Binary DOS EPS (C5 D0 D3 C6) -> TIFF or WMF
    if (data.size() >= 30u && data[0] == 0xC5u && data[1] == 0xD0u && data[2] == 0xD3u && data[3] == 0xC6u) {
        const uint32_t wmf_off = RdU32LE(data.data() + 12u);
        const uint32_t wmf_len = RdU32LE(data.data() + 16u);
        const uint32_t tiff_off = RdU32LE(data.data() + 20u);
        const uint32_t tiff_len = RdU32LE(data.data() + 24u);
        if (tiff_len >= 8u && tiff_off <= data.size() && tiff_len <= data.size() - tiff_off) {
            SliceSource ts(data.subspan(tiff_off, tiff_len));
            auto tdec = CreateTiffDecoder();
            auto res = tdec->Decode(ts, req);
            if (res.has_value()) return res;
        }
        if (wmf_len >= 8u && wmf_off <= data.size() && wmf_len <= data.size() - wmf_off) {
            return std::unexpected(DecodeError::Declined); // WMF handled by PAL fallback
        }
    }

    // Level 3: XMP Base64 JPEG (<xmpGImg:image> / <xapGImg:image>) in head 4MiB or tail 512KiB
    auto try_xmp_range = [&](size_t start, size_t end) -> std::expected<qv::core::PixelFrame, DecodeError> {
        const std::string_view sv(reinterpret_cast<const char*>(data.data() + start), end - start);
        static constexpr std::string_view kOpenTags[2] = {"<xmpGImg:image>", "<xapGImg:image>"};
        static constexpr std::string_view kCloseTags[2] = {"</xmpGImg:image>", "</xapGImg:image>"};
        for (int t = 0; t < 2; ++t) {
            const size_t o = sv.find(kOpenTags[t]);
            if (o == std::string_view::npos) continue;
            const size_t body = o + kOpenTags[t].size();
            const size_t c = sv.find(kCloseTags[t], body);
            if (c == std::string_view::npos || c <= body) continue;
            std::vector<uint8_t> jpeg;
            if (!DecodeBase64Bounded(data.subspan(start + body, c - body), kEpsMaxXmpDecodedBytes, jpeg)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            if (jpeg.size() >= 3u && jpeg[0] == 0xFFu && jpeg[1] == 0xD8u) {
                SliceSource js(jpeg);
                auto jdec = CreateJpegDecoder();
                return jdec->Decode(js, req);
            }
        }
        return std::unexpected(DecodeError::UnsupportedFormat);
    };

    const size_t head_end = std::min(data.size(), kEpsXmpHeadScan);
    if (auto r = try_xmp_range(0u, head_end); r.has_value() || r.error() == DecodeError::BudgetExceeded) {
        return r;
    }
    if (data.size() > kEpsXmpHeadScan) {
        const size_t tail_start = (data.size() > kEpsXmpTailScan) ? (data.size() - kEpsXmpTailScan) : 0u;
        if (auto r = try_xmp_range(tail_start, data.size()); r.has_value() || r.error() == DecodeError::BudgetExceeded) {
            return r;
        }
    }

    // Level 4: ASCII EPSI (%%BeginPreview: w h depth lines) within first 64 KiB
    const size_t ascii_end = std::min(data.size(), kEpsAsciiScanCap);
    const std::string_view head_sv(reinterpret_cast<const char*>(data.data()), ascii_end);
    const size_t bp = head_sv.find("%%BeginPreview:");
    if (bp != std::string_view::npos) {
        size_t p = bp + 15u;
        auto parse_u32 = [&](uint32_t& out_v) -> bool {
            while (p < ascii_end && (data[p] == ' ' || data[p] == '\t')) ++p;
            if (p >= ascii_end || data[p] < '0' || data[p] > '9') return false;
            uint64_t val = 0;
            while (p < ascii_end && data[p] >= '0' && data[p] <= '9') {
                val = val * 10u + (data[p] - '0');
                if (val > 0xFFFFFFFFull) return false;
                ++p;
            }
            out_v = static_cast<uint32_t>(val);
            return true;
        };
        uint32_t w = 0, h = 0, depth = 0, lines = 0;
        if (parse_u32(w) && parse_u32(h) && parse_u32(depth) && parse_u32(lines)) {
            if (w == 0u || h == 0u || w > kEpsAsciiMaxEdge || h > kEpsAsciiMaxEdge ||
                static_cast<uint64_t>(w) * h > kEpsAsciiMaxPixels) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            if (depth == 1u || depth == 2u || depth == 4u || depth == 8u) {
                while (p < data.size() && data[p] != '\n') ++p;
                if (p < data.size()) ++p;
                const uint32_t stride = w * 4u;
                const size_t out_bytes = static_cast<size_t>(stride) * h;
                uint8_t* out_mem = qv::core::AllocFrameBytes(out_bytes);
                if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);
                std::memset(out_mem, 255, out_bytes);

                const uint32_t row_hex_bytes = (w * depth + 7u) / 8u;
                std::vector<uint8_t> row_raw(row_hex_bytes, 0u);
                for (uint32_t y = 0; y < h && p < data.size(); ++y) {
                    size_t bi = 0;
                    int hi = -1;
                    while (bi < row_hex_bytes && p < data.size()) {
                        const uint8_t c = data[p++];
                        if (c == '%' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
                        const int hv = HexVal(c);
                        if (hv < 0) break;
                        if (hi < 0) hi = hv;
                        else { row_raw[bi++] = static_cast<uint8_t>((hi << 4) | hv); hi = -1; }
                    }
                    uint8_t* drow = out_mem + static_cast<size_t>(y) * stride;
                    const uint32_t mask = (1u << depth) - 1u;
                    for (uint32_t x = 0; x < w; ++x) {
                        const uint32_t bit_pos = x * depth;
                        const uint8_t byte_val = row_raw[bit_pos >> 3];
                        const uint32_t shift = 8u - depth - (bit_pos & 7u);
                        const uint32_t sample = (byte_val >> shift) & mask;
                        // EPSI: 0 = white, max = black
                        const uint8_t gray = static_cast<uint8_t>(255u - (sample * 255u) / mask);
                        drow[x * 4u + 0u] = gray;
                        drow[x * 4u + 1u] = gray;
                        drow[x * 4u + 2u] = gray;
                        drow[x * 4u + 3u] = 255u;
                    }
                }
                qv::core::PixelFrame frame{};
                frame.width = w;
                frame.height = h;
                frame.source_width = w;
                frame.source_height = h;
                frame.format = qv::core::PixelFormat::BGRA8;
                frame.planes[0] = {out_mem, w, h, stride};
                frame.free_fn = &qv::core::FreeFrameBytes;
                frame.total_cpu_bytes = out_bytes;
                frame.color.nominal_bits = 8u;
                frame.color.has_alpha = false;
                frame.color.is_premultiplied = false;
                return frame;
            }
        }
    }

    return std::unexpected(DecodeError::UnsupportedFormat);
}

std::expected<qv::core::PixelFrame, DecodeError> DecodePnm16Fallback(
    std::span<const uint8_t> data, const DecodeRequest& req) {
    if (data.size() < 11u || data[0] != 'P' || (data[1] != '5' && data[1] != '6')) {
        return std::unexpected(DecodeError::CorruptData);
    }
    const bool is_rgb = (data[1] == '6');
    size_t pos = 2u;
    auto next_uint = [&](uint32_t& out) -> bool {
        while (pos < data.size()) {
            const uint8_t c = data[pos];
            if (c == '#') { while (pos < data.size() && data[pos] != '\n') ++pos; }
            else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
            else break;
        }
        if (pos >= data.size() || data[pos] < '0' || data[pos] > '9') return false;
        uint64_t v = 0;
        while (pos < data.size() && data[pos] >= '0' && data[pos] <= '9') {
            v = v * 10u + static_cast<uint64_t>(data[pos++] - '0');
            if (v > 65536u) return false;
        }
        out = static_cast<uint32_t>(v);
        return true;
    };
    uint32_t w = 0, h = 0, maxval = 0;
    if (!next_uint(w) || !next_uint(h) || !next_uint(maxval) ||
        w == 0u || h == 0u || w > 65536u || h > 65536u || maxval <= 255u || maxval > 65535u) {
        return std::unexpected(DecodeError::CorruptData);
    }
    if (pos >= data.size()) return std::unexpected(DecodeError::CorruptData);
    ++pos; // single whitespace delimiter after maxval
    if (req.is_thumbnail && internal::ExceedsThumbnailBudget(w, h, 4u)) {
        return std::unexpected(DecodeError::BudgetExceeded);
    }
    const size_t ch = is_rgb ? 3u : 1u;
    const uint64_t need = static_cast<uint64_t>(w) * h * ch * 2ull;
    if (pos > data.size() || data.size() - pos < need) return std::unexpected(DecodeError::CorruptData);

    auto frame = qv::core::AllocateBgra8Frame(w, h);
    if (!frame.IsValid()) return std::unexpected(DecodeError::OutOfMemory);
    const uint8_t* src = data.data() + pos;
    for (uint32_t y = 0; y < h; ++y) {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);
        uint8_t* dst = frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride;
        for (uint32_t x = 0; x < w; ++x) {
            if (is_rgb) {
                const uint8_t* p = src + (static_cast<size_t>(y) * w + x) * 6u;
                dst[x * 4u + 2u] = p[0]; // High byte of BE 16-bit R
                dst[x * 4u + 1u] = p[2]; // G
                dst[x * 4u + 0u] = p[4]; // B
                dst[x * 4u + 3u] = 255u;
            } else {
                const uint8_t g = src[(static_cast<size_t>(y) * w + x) * 2u];
                dst[x * 4u + 0u] = g; dst[x * 4u + 1u] = g; dst[x * 4u + 2u] = g; dst[x * 4u + 3u] = 255u;
            }
        }
    }
    frame.color.nominal_bits = 8;
    frame.color.has_alpha = false;
    frame.color.is_premultiplied = false;
    return frame;
}

class StbEpsTgaDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "WuffsStbEpsLegacy"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        const FormatKind kind = DetectFormat(src, ext_utf8);
        if (kind != FormatKind::Tga && kind != FormatKind::Qoi && kind != FormatKind::Pnm &&
            kind != FormatKind::Wbmp && kind != FormatKind::Pcx && kind != FormatKind::Eps) {
            return false;
        }
        out_info = ProbeInfo{};
        out_info.format = kind;
        out_info.format_name = FormatKindName(kind);
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);
        const FormatKind kind = DetectFormat(src, "");

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 256ull * 1024ull * 1024ull, data, owned)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        if (kind == FormatKind::Tga) {
            auto dec = wuffs_targa__decoder::alloc();
            if (!dec) return std::unexpected(DecodeError::OutOfMemory);
            return DecodeWuffsLeaf(*dec, data, req);
        }
        if (kind == FormatKind::Qoi) {
            auto dec = wuffs_qoi__decoder::alloc();
            if (!dec) return std::unexpected(DecodeError::OutOfMemory);
            return DecodeWuffsLeaf(*dec, data, req);
        }
        if (kind == FormatKind::Pnm) {
            auto dec = wuffs_netpbm__decoder::alloc();
            if (!dec) return std::unexpected(DecodeError::OutOfMemory);
            auto res = DecodeWuffsLeaf(*dec, data, req);
            if (res.has_value() || res.error() == DecodeError::Cancelled || res.error() == DecodeError::BudgetExceeded) {
                return res;
            }
            return DecodePnm16Fallback(data, req);
        }
        if (kind == FormatKind::Wbmp) {
            auto dec = wuffs_wbmp__decoder::alloc();
            if (!dec) return std::unexpected(DecodeError::OutOfMemory);
            return DecodeWuffsLeaf(*dec, data, req);
        }
        if (kind == FormatKind::Pcx) {
            return DecodePcx(data, req);
        }
        if (kind == FormatKind::Eps) {
            return DecodeEpsPreview(data, req);
        }

        // Generic stb_image fallback (e.g. PIC)
        int w = 0, h = 0, c = 0;
        if (stbi_info_from_memory(data.data(), static_cast<int>(data.size()), &w, &h, &c) && w > 0 && h > 0) {
            if (req.is_thumbnail && internal::ExceedsThumbnailBudget(static_cast<uint32_t>(w), static_cast<uint32_t>(h), 4u)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            unsigned char* px = stbi_load_from_memory(data.data(), static_cast<int>(data.size()), &w, &h, &c, 4);
            if (!px) return std::unexpected(DecodeError::CorruptData);
            const uint32_t stride = static_cast<uint32_t>(w) * 4u;
            const size_t bytes = static_cast<size_t>(stride) * static_cast<size_t>(h);
            uint8_t* mem = qv::core::AllocFrameBytes(bytes);
            if (!mem) {
                stbi_image_free(px);
                return std::unexpected(DecodeError::OutOfMemory);
            }
            std::memcpy(mem, px, bytes);
            stbi_image_free(px);
            simd::SwizzleRgbaToBgraInPlace(mem, static_cast<size_t>(w) * static_cast<size_t>(h));

            qv::core::PixelFrame frame{};
            frame.width = static_cast<uint32_t>(w);
            frame.height = static_cast<uint32_t>(h);
            frame.source_width = frame.width;
            frame.source_height = frame.height;
            frame.format = qv::core::PixelFormat::BGRA8;
            frame.planes[0] = {mem, frame.width, frame.height, stride};
            frame.free_fn = &qv::core::FreeFrameBytes;
            frame.total_cpu_bytes = bytes;
            frame.color.nominal_bits = 8u;
            frame.color.has_alpha = (c == 4 || c == 2);
            frame.color.is_premultiplied = false;
            return frame;
        }

        return std::unexpected(DecodeError::UnsupportedFormat);
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateStbEpsTgaDecoder() {
    return std::make_unique<StbEpsTgaDecoder>();
}

} // namespace qv::codecs
