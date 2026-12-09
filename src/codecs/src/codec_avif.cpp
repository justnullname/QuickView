#include "qv_codecs/decoder.h"
#include "qv_codecs/color_math.h"
#include "qv_core/pixel_frame.h"
#include <avif/avif.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kThumbBudgetBytes = 256ull * kMiB;
constexpr uint32_t kThumbMaxAxis = 32768u;
constexpr size_t   kMaxIccBytes = 4u * 1024u * 1024u;

uint64_t HashFnv1a64(const uint8_t* data, size_t size) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

float SignedFractionToFloat(avifSignedFraction f, float fallback = 0.0f) noexcept {
    if (f.d == 0u) return fallback;
    return static_cast<float>(static_cast<double>(f.n) / static_cast<double>(f.d));
}

float UnsignedFractionToFloat(avifUnsignedFraction f, float fallback = 1.0f) noexcept {
    if (f.d == 0u) return fallback;
    return static_cast<float>(static_cast<double>(f.n) / static_cast<double>(f.d));
}

// ISO/IEC 23008-12: irot (CCW angle * 90 deg) applied first, then imir (axis 0=vertical, 1=horizontal).
uint8_t MapAvifTransformFlagsToExif(avifTransformFlags flags, uint8_t irot_angle, uint8_t imir_axis) noexcept {
    return MapAvifTransformToExifOrientation(
        (flags & AVIF_TRANSFORM_IROT) != 0u, irot_angle,
        (flags & AVIF_TRANSFORM_IMIR) != 0u, imir_axis);
}

void PopulateAvifColorMeta(const avifImage* img, qv::core::PixelFrame& frame) {
    frame.color.nominal_bits = static_cast<uint8_t>(std::clamp<uint32_t>(img->depth, 8u, 16u));
    frame.color.has_alpha = (img->alphaPlane != nullptr);
    frame.color.is_premultiplied = false;
    frame.color.yuv_full_range = (img->yuvRange == AVIF_RANGE_FULL);

    switch (img->colorPrimaries) {
        case AVIF_COLOR_PRIMARIES_BT709:    frame.color.primaries = qv::core::ColorPrimaries::SRGB; break;
        case AVIF_COLOR_PRIMARIES_BT2020:   frame.color.primaries = qv::core::ColorPrimaries::Rec2020; break;
        case AVIF_COLOR_PRIMARIES_SMPTE432: frame.color.primaries = qv::core::ColorPrimaries::DisplayP3; break;
        default: break;
    }
    switch (img->transferCharacteristics) {
        case AVIF_TRANSFER_CHARACTERISTICS_SRGB:     frame.color.transfer = qv::core::TransferFn::SRGB; break;
        case AVIF_TRANSFER_CHARACTERISTICS_LINEAR:   frame.color.transfer = qv::core::TransferFn::Linear; break;
        case AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084:frame.color.transfer = qv::core::TransferFn::PQ; break;
        case AVIF_TRANSFER_CHARACTERISTICS_HLG:      frame.color.transfer = qv::core::TransferFn::HLG; break;
        case AVIF_TRANSFER_CHARACTERISTICS_BT709:    frame.color.transfer = qv::core::TransferFn::Rec709; break;
        case AVIF_TRANSFER_CHARACTERISTICS_BT470M:   frame.color.transfer = qv::core::TransferFn::Gamma22; break;
        case AVIF_TRANSFER_CHARACTERISTICS_BT470BG:  frame.color.transfer = qv::core::TransferFn::Gamma28; break;
        default: break;
    }
    switch (img->matrixCoefficients) {
        case AVIF_MATRIX_COEFFICIENTS_BT709:      frame.color.yuv_matrix = qv::core::YuvMatrix::BT709; break;
        case AVIF_MATRIX_COEFFICIENTS_BT2020_NCL:
        case AVIF_MATRIX_COEFFICIENTS_BT2020_CL:  frame.color.yuv_matrix = qv::core::YuvMatrix::BT2020; break;
        case AVIF_MATRIX_COEFFICIENTS_BT601:
        case AVIF_MATRIX_COEFFICIENTS_BT470BG:    frame.color.yuv_matrix = qv::core::YuvMatrix::BT601; break;
        case AVIF_MATRIX_COEFFICIENTS_IDENTITY:   frame.color.yuv_matrix = qv::core::YuvMatrix::Identity; break;
        default:
            frame.color.yuv_matrix = qv::core::YuvMatrix::BT709;
            break;
    }

    if (img->clli.maxCLL > 0u || img->clli.maxPALL > 0u) {
        frame.color.max_cll_nits = static_cast<float>(img->clli.maxCLL);
        frame.color.max_fall_nits = static_cast<float>(img->clli.maxPALL);
    }

    if (img->icc.data && img->icc.size >= 128u && img->icc.size <= kMaxIccBytes &&
        std::memcmp(img->icc.data + 36, "acsp", 4) == 0) {
        uint8_t* icc_buf = qv::core::AllocFrameBytes(img->icc.size);
        if (icc_buf) {
            std::memcpy(icc_buf, img->icc.data, img->icc.size);
            frame.owned_icc_buf = icc_buf;
            frame.color.icc_bytes = icc_buf;
            frame.color.icc_size = static_cast<uint32_t>(img->icc.size);
            frame.color.icc_hash64 = HashFnv1a64(icc_buf, img->icc.size);
            if (frame.color.primaries == qv::core::ColorPrimaries::Unknown ||
                frame.color.transfer == qv::core::TransferFn::Unknown) {
                qv::core::ColorPrimaries icc_prim = qv::core::ColorPrimaries::Unknown;
                qv::core::TransferFn icc_tf = qv::core::TransferFn::Unknown;
                if (TryParseIccCicp(icc_buf, img->icc.size, &icc_prim, &icc_tf)) {
                    if (frame.color.primaries == qv::core::ColorPrimaries::Unknown &&
                        icc_prim != qv::core::ColorPrimaries::Unknown) {
                        frame.color.primaries = icc_prim;
                    }
                    if (frame.color.transfer == qv::core::TransferFn::Unknown &&
                        icc_tf != qv::core::TransferFn::Unknown) {
                        frame.color.transfer = icc_tf;
                    }
                }
            }
        }
    }
}

void ExtractAvifGainMap(const avifImage* img, qv::core::PixelFrame& frame, int max_threads) {
    if (!img || !img->gainMap || !img->gainMap->image) return;
    const avifGainMap* gm = img->gainMap;
    const avifImage* gimg = gm->image;
    if (gimg->width == 0 || gimg->height == 0) return;

    const bool is_mono = (gimg->yuvFormat == AVIF_PIXEL_FORMAT_YUV400);
    const uint8_t channels = is_mono ? 1u : 4u;
    const uint32_t stride = gimg->width * channels;
    const size_t byte_size = static_cast<size_t>(stride) * gimg->height;
    uint8_t* dst = qv::core::AllocFrameBytes(byte_size);
    if (!dst) return;

    if (is_mono && gimg->yuvPlanes[0]) {
        if (gimg->depth == 8u) {
            for (uint32_t y = 0; y < gimg->height; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * stride,
                            gimg->yuvPlanes[0] + static_cast<size_t>(y) * gimg->yuvRowBytes[0],
                            gimg->width);
            }
        } else {
            const uint32_t shift = gimg->depth > 8u ? (gimg->depth - 8u) : 0u;
            for (uint32_t y = 0; y < gimg->height; ++y) {
                const auto* sr = reinterpret_cast<const uint16_t*>(
                    gimg->yuvPlanes[0] + static_cast<size_t>(y) * gimg->yuvRowBytes[0]);
                uint8_t* dr = dst + static_cast<size_t>(y) * stride;
                for (uint32_t x = 0; x < gimg->width; ++x) {
                    dr[x] = static_cast<uint8_t>(std::min<uint32_t>(255u, sr[x] >> shift));
                }
            }
        }
    } else {
        avifRGBImage rgb{};
        avifRGBImageSetDefaults(&rgb, gimg);
        rgb.format = AVIF_RGB_FORMAT_RGBA;
        rgb.depth = 8;
        rgb.alphaPremultiplied = AVIF_FALSE;
        rgb.maxThreads = max_threads;
        if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK) {
            qv::core::FreeFrameBytes(nullptr, dst);
            return;
        }
        if (avifImageYUVToRGB(gimg, &rgb) != AVIF_RESULT_OK) {
            avifRGBImageFreePixels(&rgb);
            qv::core::FreeFrameBytes(nullptr, dst);
            return;
        }
        if (is_mono) {
            for (uint32_t y = 0; y < gimg->height; ++y) {
                const uint8_t* sr = rgb.pixels + static_cast<size_t>(y) * rgb.rowBytes;
                uint8_t* dr = dst + static_cast<size_t>(y) * stride;
                for (uint32_t x = 0; x < gimg->width; ++x) dr[x] = sr[x * 4u];
            }
        } else {
            for (uint32_t y = 0; y < gimg->height; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * stride,
                            rgb.pixels + static_cast<size_t>(y) * rgb.rowBytes,
                            stride);
            }
        }
        avifRGBImageFreePixels(&rgb);
    }

    auto out = std::make_unique<qv::core::GainMapData>();
    out->width = gimg->width;
    out->height = gimg->height;
    out->stride = stride;
    out->channels = channels;
    for (int c = 0; c < 3; ++c) {
        out->gain_map_min[c] = SignedFractionToFloat(gm->gainMapMin[c], 0.0f);
        out->gain_map_max[c] = SignedFractionToFloat(gm->gainMapMax[c], 1.0f);
        out->gamma[c] = std::max(0.001f, UnsignedFractionToFloat(gm->gainMapGamma[c], 1.0f));
        out->offset_sdr[c] = SignedFractionToFloat(gm->baseOffset[c], 0.015625f);
        out->offset_hdr[c] = SignedFractionToFloat(gm->alternateOffset[c], 0.015625f);
    }
    const float base_hr = UnsignedFractionToFloat(gm->baseHdrHeadroom, 0.0f);
    const float alt_hr = UnsignedFractionToFloat(gm->alternateHdrHeadroom, 1.5f);
    out->base_is_hdr = (base_hr > alt_hr);
    out->hdr_capacity_min = std::min(base_hr, alt_hr);
    out->hdr_capacity_max = std::max(base_hr, alt_hr);
    out->pixels = dst;
    out->byte_size = byte_size;

    frame.gain_map = std::move(out);
    frame.total_cpu_bytes += byte_size;
}

bool CopyNativeYuvPlanes(const avifImage* img, qv::core::PixelFrame& frame) {
    const uint32_t w = img->width;
    const uint32_t h = img->height;
    const bool is_420 = (img->yuvFormat == AVIF_PIXEL_FORMAT_YUV420);
    const bool is_444 = (img->yuvFormat == AVIF_PIXEL_FORMAT_YUV444);
    if (!is_420 && !is_444) return false;
    if (!img->yuvPlanes[0] || !img->yuvPlanes[1] || !img->yuvPlanes[2]) return false;

    const uint32_t cw = is_420 ? (w + 1u) / 2u : w;
    const uint32_t ch = is_420 ? (h + 1u) / 2u : h;

    if (img->depth == 8u) {
        const size_t y_bytes = static_cast<size_t>(w) * h;
        const size_t c_bytes = static_cast<size_t>(cw) * ch;
        uint8_t* py = qv::core::AllocFrameBytes(y_bytes);
        uint8_t* pu = qv::core::AllocFrameBytes(c_bytes);
        uint8_t* pv = qv::core::AllocFrameBytes(c_bytes);
        if (!py || !pu || !pv) {
            if (py) qv::core::FreeFrameBytes(nullptr, py);
            if (pu) qv::core::FreeFrameBytes(nullptr, pu);
            if (pv) qv::core::FreeFrameBytes(nullptr, pv);
            return false;
        }
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(py + static_cast<size_t>(y) * w, img->yuvPlanes[0] + static_cast<size_t>(y) * img->yuvRowBytes[0], w);
        }
        for (uint32_t y = 0; y < ch; ++y) {
            std::memcpy(pu + static_cast<size_t>(y) * cw, img->yuvPlanes[1] + static_cast<size_t>(y) * img->yuvRowBytes[1], cw);
            std::memcpy(pv + static_cast<size_t>(y) * cw, img->yuvPlanes[2] + static_cast<size_t>(y) * img->yuvRowBytes[2], cw);
        }
        frame.format = is_420 ? qv::core::PixelFormat::YUV420P8 : qv::core::PixelFormat::YUV444P8;
        frame.planes[0] = {py, w, h, w};
        frame.planes[1] = {pu, cw, ch, cw};
        frame.planes[2] = {pv, cw, ch, cw};
        frame.total_cpu_bytes = y_bytes + c_bytes * 2u;
        return true;
    }

    if (img->depth == 10u || img->depth == 12u) {
        const uint32_t shift = 16u - img->depth; // 10-bit << 6, 12-bit << 4 (MSB aligned)
        const uint32_t y_stride = w * 2u;
        const size_t y_bytes = static_cast<size_t>(y_stride) * h;

        if (is_420) {
            // P010: Y (R16 MSB) + interleaved UV (R16G16 MSB).
            const uint32_t uv_stride = cw * 4u;
            const size_t uv_bytes = static_cast<size_t>(uv_stride) * ch;
            uint8_t* py = qv::core::AllocFrameBytes(y_bytes);
            uint8_t* puv = qv::core::AllocFrameBytes(uv_bytes);
            if (!py || !puv) {
                if (py) qv::core::FreeFrameBytes(nullptr, py);
                if (puv) qv::core::FreeFrameBytes(nullptr, puv);
                return false;
            }
            for (uint32_t y = 0; y < h; ++y) {
                const auto* sy = reinterpret_cast<const uint16_t*>(img->yuvPlanes[0] + static_cast<size_t>(y) * img->yuvRowBytes[0]);
                auto* dy = reinterpret_cast<uint16_t*>(py + static_cast<size_t>(y) * y_stride);
                for (uint32_t x = 0; x < w; ++x) dy[x] = static_cast<uint16_t>(sy[x] << shift);
            }
            for (uint32_t y = 0; y < ch; ++y) {
                const auto* su = reinterpret_cast<const uint16_t*>(img->yuvPlanes[1] + static_cast<size_t>(y) * img->yuvRowBytes[1]);
                const auto* sv = reinterpret_cast<const uint16_t*>(img->yuvPlanes[2] + static_cast<size_t>(y) * img->yuvRowBytes[2]);
                auto* duv = reinterpret_cast<uint16_t*>(puv + static_cast<size_t>(y) * uv_stride);
                for (uint32_t x = 0; x < cw; ++x) {
                    duv[x * 2u + 0u] = static_cast<uint16_t>(su[x] << shift);
                    duv[x * 2u + 1u] = static_cast<uint16_t>(sv[x] << shift);
                }
            }
            frame.format = qv::core::PixelFormat::P010;
            frame.planes[0] = {py, w, h, y_stride};
            frame.planes[1] = {puv, cw, ch, uv_stride};
            frame.planes[2] = {};
            frame.total_cpu_bytes = y_bytes + uv_bytes;
            return true;
        }

        // YUV444P10: planar Y + U + V (MSB aligned uint16).
        uint8_t* py = qv::core::AllocFrameBytes(y_bytes);
        uint8_t* pu = qv::core::AllocFrameBytes(y_bytes);
        uint8_t* pv = qv::core::AllocFrameBytes(y_bytes);
        if (!py || !pu || !pv) {
            if (py) qv::core::FreeFrameBytes(nullptr, py);
            if (pu) qv::core::FreeFrameBytes(nullptr, pu);
            if (pv) qv::core::FreeFrameBytes(nullptr, pv);
            return false;
        }
        auto copy_plane = [&](int plane_idx, uint8_t* dst) {
            for (uint32_t y = 0; y < h; ++y) {
                const auto* s = reinterpret_cast<const uint16_t*>(img->yuvPlanes[plane_idx] + static_cast<size_t>(y) * img->yuvRowBytes[plane_idx]);
                auto* d = reinterpret_cast<uint16_t*>(dst + static_cast<size_t>(y) * y_stride);
                for (uint32_t x = 0; x < w; ++x) d[x] = static_cast<uint16_t>(s[x] << shift);
            }
        };
        copy_plane(0, py);
        copy_plane(1, pu);
        copy_plane(2, pv);
        frame.format = qv::core::PixelFormat::YUV444P10;
        frame.planes[0] = {py, w, h, y_stride};
        frame.planes[1] = {pu, w, h, y_stride};
        frame.planes[2] = {pv, w, h, y_stride};
        frame.total_cpu_bytes = y_bytes * 3u;
        return true;
    }

    return false;
}

void DownsampleBgraBox(const uint8_t* src, uint32_t sw, uint32_t sh, uint32_t sstride,
                       uint8_t* dst, uint32_t dw, uint32_t dh, uint32_t dstride) noexcept {
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t sy = std::min<uint32_t>(sh - 1u, static_cast<uint32_t>((static_cast<uint64_t>(y) * sh) / dh));
        const uint8_t* srow = src + static_cast<size_t>(sy) * sstride;
        uint8_t* drow = dst + static_cast<size_t>(y) * dstride;
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t sx = std::min<uint32_t>(sw - 1u, static_cast<uint32_t>((static_cast<uint64_t>(x) * sw) / dw));
            std::memcpy(drow + static_cast<size_t>(x) * 4u, srow + static_cast<size_t>(sx) * 4u, 4u);
        }
    }
}

bool LoadAllBytes(qv::core::IByteSource& src, std::vector<uint8_t>& owned, std::span<const uint8_t>& out_view) {
    if (src.IsMapped()) {
        out_view = src.MappedView();
        return !out_view.empty();
    }
    const uint64_t sz = src.Size();
    if (sz == 0) return false;
    owned.resize(static_cast<size_t>(sz));
    const size_t got = src.ReadAt(0, std::span<uint8_t>(owned));
    owned.resize(got);
    out_view = owned;
    return !out_view.empty();
}

class AvifDecoderImpl final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "libavif-dav1d"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::Avif) return false;

        std::vector<uint8_t> owned;
        std::span<const uint8_t> view;
        if (!LoadAllBytes(src, owned, view)) return false;

        avifDecoder* dec = avifDecoderCreate();
        if (!dec) return false;
        dec->codecChoice = AVIF_CODEC_CHOICE_AUTO;
        dec->strictFlags = AVIF_STRICT_DISABLED;
        dec->ignoreExif = AVIF_TRUE;
        dec->ignoreXMP = AVIF_TRUE;

        bool ok = false;
        if (avifDecoderSetIOMemory(dec, view.data(), view.size()) == AVIF_RESULT_OK &&
            avifDecoderParse(dec) == AVIF_RESULT_OK && dec->image) {
            out_info.format = FormatKind::Avif;
            out_info.format_name = "AVIF";
            out_info.width = dec->image->width;
            out_info.height = dec->image->height;
            out_info.page_count = static_cast<uint32_t>(std::max<int>(1, dec->imageCount));
            out_info.is_animated = (dec->imageCount > 1);
            out_info.exif_orientation = MapAvifTransformFlagsToExif(
                dec->image->transformFlags, dec->image->irot.angle, dec->image->imir.axis);
            out_info.prefer_yuv_direct = !dec->alphaPresent &&
                (dec->image->yuvFormat == AVIF_PIXEL_FORMAT_YUV420 ||
                 dec->image->yuvFormat == AVIF_PIXEL_FORMAT_YUV444);
            ok = (out_info.width > 0u && out_info.height > 0u);
        }
        avifDecoderDestroy(dec);
        return ok;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

        std::vector<uint8_t> owned;
        std::span<const uint8_t> view;
        if (!LoadAllBytes(src, owned, view)) return std::unexpected(DecodeError::CorruptData);

        avifDecoder* dec = avifDecoderCreate();
        if (!dec) return std::unexpected(DecodeError::OutOfMemory);
        struct DecGuard {
            avifDecoder* d;
            ~DecGuard() { if (d) avifDecoderDestroy(d); }
        } guard{dec};

        uint32_t hw = std::thread::hardware_concurrency();
        dec->maxThreads = static_cast<int>(std::clamp<uint32_t>(hw ? hw : 4u, 1u, 16u));
        dec->codecChoice = AVIF_CODEC_CHOICE_AUTO;
        dec->strictFlags = AVIF_STRICT_DISABLED;
        dec->imageContentToDecode = AVIF_IMAGE_CONTENT_COLOR_AND_ALPHA | AVIF_IMAGE_CONTENT_GAIN_MAP;

        if (avifDecoderSetIOMemory(dec, view.data(), view.size()) != AVIF_RESULT_OK ||
            avifDecoderParse(dec) != AVIF_RESULT_OK || !dec->image) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

        const uint32_t w = dec->image->width;
        const uint32_t h = dec->image->height;
        if (w == 0 || h == 0) return std::unexpected(DecodeError::CorruptData);

        // Audit 02 #1: 256 MiB pixel budget fuse for thumbnails (4B/px -> 64MP, 8B/px -> 32MP, axis <= 32768).
        if (req.is_thumbnail) {
            const uint64_t bpp = (dec->image->depth > 8u) ? 8ull : 4ull;
            const uint64_t est = static_cast<uint64_t>(w) * h * bpp;
            if (w > kThumbMaxAxis || h > kThumbMaxAxis || est > kThumbBudgetBytes) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
        }

        const uint32_t target_idx = (dec->imageCount > 1 && req.page_index < static_cast<uint32_t>(dec->imageCount))
                                        ? req.page_index
                                        : 0u;
        const avifResult dres = (target_idx == 0u) ? avifDecoderNextImage(dec) : avifDecoderNthImage(dec, target_idx);
        if (dres != AVIF_RESULT_OK) return std::unexpected(DecodeError::CorruptData);
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

        const avifImage* img = dec->image;
        qv::core::PixelFrame frame{};
        frame.width = img->width;
        frame.height = img->height;
        frame.source_width = img->width;
        frame.source_height = img->height;
        frame.exif_orientation = MapAvifTransformFlagsToExif(
            img->transformFlags, img->irot.angle, img->imir.axis);
        frame.free_fn = &qv::core::FreeFrameBytes;
        PopulateAvifColorMeta(img, frame);

        const bool has_alpha = (img->alphaPlane != nullptr);
        const bool need_scale = (req.target_max_edge > 0u && std::max(img->width, img->height) > req.target_max_edge);
        const bool can_yuv_direct = req.allow_yuv_output && !has_alpha && !need_scale &&
                                    (img->yuvFormat == AVIF_PIXEL_FORMAT_YUV420 ||
                                     img->yuvFormat == AVIF_PIXEL_FORMAT_YUV444) &&
                                    (img->depth == 8u || img->depth == 10u || img->depth == 12u);

        if (can_yuv_direct && CopyNativeYuvPlanes(img, frame)) {
            ExtractAvifGainMap(img, frame, dec->maxThreads);
            return frame;
        }

        // Convert to Straight BGRA8 or RGBA16U (never scale alpha AVIF in YUV domain - Audit 02 #10).
        const bool use_16u = (img->depth > 8u) && !req.is_thumbnail && !need_scale;
        avifRGBImage rgb{};
        avifRGBImageSetDefaults(&rgb, img);
        rgb.format = use_16u ? AVIF_RGB_FORMAT_RGBA : AVIF_RGB_FORMAT_BGRA;
        rgb.depth = use_16u ? 16u : 8u;
        rgb.alphaPremultiplied = AVIF_FALSE;
        rgb.maxThreads = dec->maxThreads;
        if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK) {
            return std::unexpected(DecodeError::OutOfMemory);
        }
        if (avifImageYUVToRGB(img, &rgb) != AVIF_RESULT_OK) {
            avifRGBImageFreePixels(&rgb);
            return std::unexpected(DecodeError::CorruptData);
        }

        if (need_scale && !use_16u) {
            const uint32_t max_src = std::max(img->width, img->height);
            const double sc = static_cast<double>(req.target_max_edge) / static_cast<double>(max_src);
            const uint32_t dw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(img->width * sc)));
            const uint32_t dh = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(img->height * sc)));
            const uint32_t dstride = dw * 4u;
            const size_t dbytes = static_cast<size_t>(dstride) * dh;
            uint8_t* dst = qv::core::AllocFrameBytes(dbytes);
            if (!dst) {
                avifRGBImageFreePixels(&rgb);
                return std::unexpected(DecodeError::OutOfMemory);
            }
            DownsampleBgraBox(rgb.pixels, img->width, img->height, rgb.rowBytes, dst, dw, dh, dstride);
            avifRGBImageFreePixels(&rgb);
            frame.width = dw;
            frame.height = dh;
            frame.format = qv::core::PixelFormat::BGRA8;
            frame.planes[0] = {dst, dw, dh, dstride};
            frame.total_cpu_bytes = dbytes;
            return frame;
        }

        const uint32_t bpp = use_16u ? 8u : 4u;
        const uint32_t stride = img->width * bpp;
        const size_t bytes = static_cast<size_t>(stride) * img->height;
        uint8_t* dst = qv::core::AllocFrameBytes(bytes);
        if (!dst) {
            avifRGBImageFreePixels(&rgb);
            return std::unexpected(DecodeError::OutOfMemory);
        }
        for (uint32_t y = 0; y < img->height; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * stride,
                        rgb.pixels + static_cast<size_t>(y) * rgb.rowBytes,
                        stride);
        }
        avifRGBImageFreePixels(&rgb);

        frame.format = use_16u ? qv::core::PixelFormat::RGBA16U : qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {dst, img->width, img->height, stride};
        frame.total_cpu_bytes = bytes;
        ExtractAvifGainMap(img, frame, dec->maxThreads);
        return frame;
    }
};

} // namespace

uint8_t MapAvifTransformToExifOrientation(
    bool has_irot, uint8_t irot_angle, bool has_imir, uint8_t imir_axis) noexcept {
    const uint8_t angle = has_irot ? (irot_angle & 3u) : 0u;
    if (!has_imir) {
        static constexpr uint8_t kNoMirror[4] = {1u, 8u, 3u, 6u};
        return kNoMirror[angle];
    }
    if (imir_axis == 0u) {
        static constexpr uint8_t kVertMirror[4] = {4u, 5u, 2u, 7u};
        return kVertMirror[angle];
    }
    static constexpr uint8_t kHorizMirror[4] = {2u, 7u, 4u, 5u};
    return kHorizMirror[angle];
}

std::unique_ptr<IDecoder> CreateAvifDecoder() {
    return std::make_unique<AvifDecoderImpl>();
}

} // namespace qv::codecs
