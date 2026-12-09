#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include <cstdio>
#include <jpeglib.h>
#include <turbojpeg.h>
#include <algorithm>
#include <atomic>
#include <csetjmp>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

uint64_t Fnv1a64(std::span<const uint8_t> data) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : data) {
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
}

uint16_t ReadU16BE(const uint8_t* p) noexcept {
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

bool LoadAllBytes(qv::core::IByteSource& src, std::span<const uint8_t>& out_view, std::vector<uint8_t>& owned) {
    if (src.IsMapped()) {
        out_view = src.MappedView();
        return !out_view.empty();
    }
    const uint64_t sz = src.Size();
    if (sz == 0 || sz > 512ull * 1024ull * 1024ull) return false;
    owned.resize(static_cast<size_t>(sz));
    size_t off = 0;
    while (off < owned.size()) {
        const size_t rd = src.ReadAt(off, std::span<uint8_t>(owned.data() + off, owned.size() - off));
        if (rd == 0) break;
        off += rd;
    }
    owned.resize(off);
    out_view = owned;
    return !out_view.empty();
}

// Extracts and concatenates multi-segment APP2 "ICC_PROFILE\0" chunks from JPEG stream.
std::vector<uint8_t> ExtractJpegIcc(std::span<const uint8_t> data) {
    if (data.size() < 4u || data[0] != 0xFF || data[1] != 0xD8) return {};

    struct Chunk {
        uint8_t seq = 0;
        const uint8_t* ptr = nullptr;
        size_t len = 0;
    };
    std::vector<Chunk> chunks;
    uint8_t total_chunks = 0;

    size_t pos = 2u;
    while (pos + 4u <= data.size()) {
        if (data[pos] != 0xFF) {
            ++pos;
            continue;
        }
        while (pos < data.size() && data[pos] == 0xFF) ++pos;
        if (pos >= data.size()) break;
        const uint8_t marker = data[pos++];
        if (marker == 0xD9 || marker == 0xDA) break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;

        if (pos + 2u > data.size()) break;
        const uint16_t seg_len = ReadU16BE(data.data() + pos);
        if (seg_len < 2u || pos + seg_len > data.size()) break;

        if (marker == 0xE2 && seg_len > 16u) {
            const uint8_t* payload = data.data() + pos + 2u;
            const size_t plen = static_cast<size_t>(seg_len) - 2u;
            if (plen > 14u && std::memcmp(payload, "ICC_PROFILE\0", 12) == 0) {
                const uint8_t seq = payload[12];
                const uint8_t cnt = payload[13];
                if (seq >= 1u && cnt >= 1u && seq <= cnt) {
                    total_chunks = cnt;
                    chunks.push_back(Chunk{seq, payload + 14u, plen - 14u});
                }
            }
        }
        pos += seg_len;
    }

    if (chunks.empty() || total_chunks == 0u) return {};
    std::sort(chunks.begin(), chunks.end(), [](const Chunk& a, const Chunk& b) { return a.seq < b.seq; });

    size_t total_len = 0;
    for (const auto& c : chunks) total_len += c.len;
    if (total_len == 0 || total_len > 4u * 1024u * 1024u) return {};

    std::vector<uint8_t> icc;
    icc.reserve(total_len);
    for (const auto& c : chunks) {
        icc.insert(icc.end(), c.ptr, c.ptr + c.len);
    }
    return icc;
}

void AttachIccToFrame(qv::core::PixelFrame& frame, const std::vector<uint8_t>& icc) noexcept {
    if (icc.size() < 128u || std::memcmp(icc.data() + 36, "acsp", 4) != 0) return;
    auto* buf = qv::core::AllocFrameBytes(icc.size());
    if (!buf) return;
    std::memcpy(buf, icc.data(), icc.size());
    frame.owned_icc_buf = buf;
    frame.color.icc_bytes = buf;
    frame.color.icc_size = static_cast<uint32_t>(icc.size());
    frame.color.icc_hash64 = Fnv1a64(std::span<const uint8_t>(buf, icc.size()));
}

tjscalingfactor ChooseScalingFactor(int src_w, int src_h, uint32_t target_max_edge) noexcept {
    if (target_max_edge == 0u || src_w <= 0 || src_h <= 0) {
        return tjscalingfactor{1, 1};
    }
    const int max_src = std::max(src_w, src_h);
    if (static_cast<uint32_t>(max_src) <= target_max_edge) {
        return tjscalingfactor{1, 1};
    }

    int num_factors = 0;
    tjscalingfactor* factors = tjGetScalingFactors(&num_factors);
    if (!factors || num_factors <= 0) {
        return tjscalingfactor{1, 1};
    }

    // Pick the smallest scaling factor whose scaled max edge is >= target_max_edge (down to 1/8).
    tjscalingfactor best{1, 1};
    int best_edge = max_src;
    for (int i = 0; i < num_factors; ++i) {
        const int sw = TJSCALED(src_w, factors[i]);
        const int sh = TJSCALED(src_h, factors[i]);
        const int smax = std::max(sw, sh);
        if (static_cast<uint32_t>(smax) >= target_max_edge && smax < best_edge) {
            best = factors[i];
            best_edge = smax;
        }
    }
    // If even 1/8 is still larger than target_max_edge, the loop above picks 1/8.
    return best;
}

struct JpegLongjmpErr {
    jpeg_error_mgr pub;
    std::jmp_buf   jb;
};

void OnJpegErrorLongjmp(j_common_ptr cinfo) noexcept {
    auto* err = reinterpret_cast<JpegLongjmpErr*>(cinfo->err);
    std::longjmp(err->jb, 1);
}

inline bool IsJpegCancelled(const bool* flag) noexcept {
    return flag && std::atomic_ref<const bool>(*flag).load(std::memory_order_acquire);
}

// Interruptible scanline decode for giant JPEG Masters: supports < 20 ms atomic cancel & RAM guard.
std::expected<qv::core::PixelFrame, DecodeError> DecodeGiantJpegInterruptible(
    std::span<const uint8_t> data, const tjscalingfactor& sf,
    uint8_t exif_orientation, const std::vector<uint8_t>& icc, const DecodeRequest& req) {
    if (IsJpegCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
    if (req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) return std::unexpected(DecodeError::BudgetExceeded);

    jpeg_decompress_struct cinfo{};
    JpegLongjmpErr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = &OnJpegErrorLongjmp;
    jerr.pub.output_message = [](j_common_ptr) {};

    uint8_t* volatile alloc_mem = nullptr;
    if (setjmp(jerr.jb) != 0) {
        jpeg_destroy_decompress(&cinfo);
        if (alloc_mem) qv::core::FreeFrameBytes(nullptr, alloc_mem);
        return std::unexpected(DecodeError::CorruptData);
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data.data(), static_cast<unsigned long>(data.size()));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return std::unexpected(DecodeError::CorruptData);
    }
    cinfo.dct_method = JDCT_IFAST;
    cinfo.out_color_space = JCS_EXT_BGRA;
    cinfo.scale_num = static_cast<unsigned int>(sf.num);
    cinfo.scale_denom = static_cast<unsigned int>(sf.denom);
    (void)jpeg_start_decompress(&cinfo);

    const uint32_t out_w = cinfo.output_width, out_h = cinfo.output_height, stride = out_w * 4u;
    const size_t total_bytes = static_cast<size_t>(stride) * out_h;
    alloc_mem = qv::core::AllocFrameBytes(total_bytes);
    if (!alloc_mem) { jpeg_destroy_decompress(&cinfo); return std::unexpected(DecodeError::OutOfMemory); }

    JSAMPROW rows[64]{};
    uint32_t lines_since_check = 0;
    while (cinfo.output_scanline < cinfo.output_height) {
        if (IsJpegCancelled(req.cancel_flag)) {
            jpeg_destroy_decompress(&cinfo); qv::core::FreeFrameBytes(nullptr, alloc_mem);
            return std::unexpected(DecodeError::Cancelled);
        }
        if (lines_since_check >= 256u) {
            lines_since_check = 0;
            if (req.memory_guard_fn && !req.memory_guard_fn(req.memory_guard_ctx)) {
                jpeg_destroy_decompress(&cinfo); qv::core::FreeFrameBytes(nullptr, alloc_mem);
                return std::unexpected(DecodeError::BudgetExceeded);
            }
        }
        const uint32_t batch = std::min<uint32_t>(cinfo.output_height - cinfo.output_scanline, 64u);
        for (uint32_t i = 0; i < batch; ++i) {
            rows[i] = alloc_mem + static_cast<size_t>(cinfo.output_scanline + i) * stride;
        }
        const JDIMENSION got = jpeg_read_scanlines(&cinfo, rows, batch);
        if (got == 0u) break;
        lines_since_check += got;
    }
    (void)jpeg_finish_decompress(&cinfo);
    qv::core::PixelFrame frame{};
    frame.width = out_w; frame.height = out_h;
    frame.source_width = cinfo.image_width; frame.source_height = cinfo.image_height;
    frame.exif_orientation = exif_orientation; frame.format = qv::core::PixelFormat::BGRA8;
    frame.planes[0] = {alloc_mem, out_w, out_h, stride};
    frame.free_fn = &qv::core::FreeFrameBytes; frame.total_cpu_bytes = total_bytes; frame.color.nominal_bits = 8;
    alloc_mem = nullptr;
    jpeg_destroy_decompress(&cinfo);
    AttachIccToFrame(frame, icc);
    return frame;
}

// Fast progressive JPEG Frame 0 preview: decodes only DC + initial low-frequency AC scan(s)
// via libjpeg buffered-image mode (< 3 ms vs ~28 ms for 12-scan progressive JPEGs),
// while marking frame.is_partial_preview = true so full-scan YUV refines immediately post-Frame-0.
bool TryDecodeProgressiveFastFrame0(std::span<const uint8_t> data,
                                    const tjscalingfactor& sf,
                                    uint8_t exif_orientation,
                                    const std::vector<uint8_t>& icc,
                                    qv::core::PixelFrame& out_frame) noexcept {
    jpeg_decompress_struct cinfo{};
    JpegLongjmpErr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = &OnJpegErrorLongjmp;
    jerr.pub.output_message = [](j_common_ptr) {};

    uint8_t* volatile alloc_mem = nullptr;
    if (setjmp(jerr.jb) != 0) {
        jpeg_destroy_decompress(&cinfo);
        if (alloc_mem) qv::core::FreeFrameBytes(nullptr, alloc_mem);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data.data(), static_cast<unsigned long>(data.size()));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK || !cinfo.progressive_mode ||
        cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    cinfo.buffered_image = TRUE;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;
    cinfo.do_block_smoothing = FALSE;
    cinfo.out_color_space = JCS_EXT_BGRA;
    cinfo.scale_num = static_cast<unsigned int>(sf.num);
    cinfo.scale_denom = static_cast<unsigned int>(sf.denom);

    (void)jpeg_start_decompress(&cinfo);

    int target_scans = 2;
    while (!jpeg_input_complete(&cinfo)) {
        const int st = jpeg_consume_input(&cinfo);
        if (st == JPEG_SUSPENDED) break;
        if (cinfo.input_scan_number == 1) {
            if (cinfo.comps_in_scan < cinfo.num_components) {
                target_scans = cinfo.num_components + 1;
            } else if (sf.denom >= 8) {
                target_scans = 1; // 1/8 IDCT exclusively uses DC coefficients
            } else {
                target_scans = 2; // Interleaved DC + first AC luma scan
            }
        }
        if (st == JPEG_REACHED_EOI ||
            (st == JPEG_SCAN_COMPLETED && cinfo.input_scan_number >= target_scans)) {
            break;
        }
    }

    const bool partial = !jpeg_input_complete(&cinfo);
    (void)jpeg_start_output(&cinfo, cinfo.input_scan_number);

    const uint32_t out_w = cinfo.output_width;
    const uint32_t out_h = cinfo.output_height;
    const uint32_t stride = out_w * 4u;
    const size_t total_bytes = static_cast<size_t>(stride) * out_h;
    alloc_mem = qv::core::AllocFrameBytes(total_bytes);
    if (!alloc_mem) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = alloc_mem + static_cast<size_t>(cinfo.output_scanline) * stride;
        if (jpeg_read_scanlines(&cinfo, &row, 1) == 0) break;
    }
    (void)jpeg_finish_output(&cinfo);

    out_frame = qv::core::PixelFrame{};
    out_frame.width = out_w;
    out_frame.height = out_h;
    out_frame.source_width = cinfo.image_width;
    out_frame.source_height = cinfo.image_height;
    out_frame.exif_orientation = exif_orientation;
    out_frame.is_partial_preview = partial;
    out_frame.format = qv::core::PixelFormat::BGRA8;
    out_frame.planes[0] = {alloc_mem, out_w, out_h, stride};
    out_frame.free_fn = &qv::core::FreeFrameBytes;
    out_frame.total_cpu_bytes = total_bytes;
    out_frame.color.nominal_bits = 8;
    alloc_mem = nullptr; // Ownership transferred to out_frame
    jpeg_destroy_decompress(&cinfo);

    AttachIccToFrame(out_frame, icc);
    return true;
}

class JpegDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "TurboJPEG"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (DetectFormat(src, ext_utf8) != FormatKind::Jpeg) return false;
        const FastHeaderProbe fast = ProbeImageHeaderFast(src, ext_utf8);
        out_info = ProbeInfo{};
        out_info.format = FormatKind::Jpeg;
        out_info.format_name = "JPEG";
        out_info.width = fast.width;
        out_info.height = fast.height;
        out_info.exif_orientation = fast.exif_orientation;
        out_info.prefer_yuv_direct = true;
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) {
            return std::unexpected(DecodeError::Cancelled);
        }

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned_bytes;
        if (!LoadAllBytes(src, data, owned_bytes) || data.size() < 4u) {
            return std::unexpected(DecodeError::CorruptData);
        }

        tjhandle tj = tjInitDecompress();
        if (!tj) return std::unexpected(DecodeError::OutOfMemory);

        struct TjGuard {
            tjhandle h;
            ~TjGuard() { if (h) tjDestroy(h); }
        } guard{tj};

        int width = 0, height = 0, subsamp = 0, colorspace = 0;
        if (tjDecompressHeader3(tj, data.data(), static_cast<unsigned long>(data.size()),
                                &width, &height, &subsamp, &colorspace) != 0) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (width <= 0 || height <= 0) {
            return std::unexpected(DecodeError::CorruptData);
        }

        // Decline CMYK/YCCK so color-managed / fallback pipeline handles it cleanly.
        if (colorspace == TJCS_CMYK || colorspace == TJCS_YCCK) {
            return std::unexpected(DecodeError::Declined);
        }

        const tjscalingfactor sf = ChooseScalingFactor(width, height, req.target_max_edge);
        const int scaled_w = TJSCALED(width, sf);
        const int scaled_h = TJSCALED(height, sf);
        if (scaled_w <= 0 || scaled_h <= 0) {
            return std::unexpected(DecodeError::CorruptData);
        }

        ExifData exif{};
        const size_t exif_scan_len = std::min<size_t>(data.size(), 256u * 1024u);
        (void)ParseExifFromJpeg(data.subspan(0, exif_scan_len), exif);
        const std::vector<uint8_t> icc = ExtractJpegIcc(data);
        const uint8_t orient = exif.valid ? exif.orientation : 1u;

        if (req.fast_first_frame_preview && !req.allow_yuv_output) {
            qv::core::PixelFrame fast_frame{};
            if (TryDecodeProgressiveFastFrame0(data, sf, orient, icc, fast_frame)) {
                return fast_frame;
            }
        }

        const bool can_yuv =
            req.allow_yuv_output && !req.is_thumbnail &&
            (sf.num == 1 && sf.denom == 1) &&
            (colorspace == TJCS_YCbCr) &&
            (subsamp == TJSAMP_420 || subsamp == TJSAMP_444);

        qv::core::PixelFrame frame{};
        frame.width = static_cast<uint32_t>(scaled_w);
        frame.height = static_cast<uint32_t>(scaled_h);
        frame.source_width = static_cast<uint32_t>(width);
        frame.source_height = static_cast<uint32_t>(height);
        frame.exif_orientation = exif.valid ? exif.orientation : 1u;
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.color.nominal_bits = 8;
        frame.color.has_alpha = false;
        frame.color.is_premultiplied = false;

        if (can_yuv) {
            frame.format = (subsamp == TJSAMP_420) ? qv::core::PixelFormat::YUV420P8
                                                   : qv::core::PixelFormat::YUV444P8;
            frame.color.yuv_matrix = qv::core::YuvMatrix::BT601;
            frame.color.yuv_full_range = true;

            unsigned char* plane_ptrs[3] = {nullptr, nullptr, nullptr};
            int plane_strides[3] = {0, 0, 0};
            size_t total_bytes = 0;

            for (int p = 0; p < 3; ++p) {
                const int pw = tjPlaneWidth(p, scaled_w, subsamp);
                const int ph = tjPlaneHeight(p, scaled_h, subsamp);
                if (pw <= 0 || ph <= 0) {
                    return std::unexpected(DecodeError::CorruptData);
                }
                const int stride = (pw + 3) & ~3;
                const size_t pbytes = static_cast<size_t>(stride) * static_cast<size_t>(ph);
                auto* mem = qv::core::AllocFrameBytes(pbytes);
                if (!mem) {
                    return std::unexpected(DecodeError::OutOfMemory);
                }
                frame.planes[p].ptr = mem;
                frame.planes[p].width = static_cast<uint32_t>(pw);
                frame.planes[p].height = static_cast<uint32_t>(ph);
                frame.planes[p].stride = static_cast<uint32_t>(stride);
                plane_ptrs[p] = mem;
                plane_strides[p] = stride;
                total_bytes += pbytes;
            }
            frame.total_cpu_bytes = total_bytes;

            const int rc = tjDecompressToYUVPlanes(
                tj, data.data(), static_cast<unsigned long>(data.size()),
                plane_ptrs, scaled_w, plane_strides, scaled_h, TJFLAG_FASTDCT);
            if (rc != 0) {
                return std::unexpected(DecodeError::CorruptData);
            }
            AttachIccToFrame(frame, icc);
            return frame;
        }

        // BGRA8 straight-alpha output (used for Frame 0 GDI, thumbnails, grayscale, or scaled decode).
        if (req.allow_giant_master ||
            (static_cast<uint64_t>(scaled_w) * static_cast<uint64_t>(scaled_h) > 64'000'000ull)) {
            return DecodeGiantJpegInterruptible(data, sf, orient, icc, req);
        }
        frame.format = qv::core::PixelFormat::BGRA8;
        const uint32_t stride = static_cast<uint32_t>(scaled_w) * 4u;
        const size_t total_bytes = static_cast<size_t>(stride) * static_cast<size_t>(scaled_h);
        auto* mem = qv::core::AllocFrameBytes(total_bytes);
        if (!mem) {
            return std::unexpected(DecodeError::OutOfMemory);
        }
        frame.planes[0].ptr = mem;
        frame.planes[0].width = static_cast<uint32_t>(scaled_w);
        frame.planes[0].height = static_cast<uint32_t>(scaled_h);
        frame.planes[0].stride = stride;
        frame.total_cpu_bytes = total_bytes;

        const int rc = tjDecompress2(
            tj, data.data(), static_cast<unsigned long>(data.size()),
            mem, scaled_w, static_cast<int>(stride), scaled_h, TJPF_BGRA, TJFLAG_FASTDCT);
        if (rc != 0) {
            return std::unexpected(DecodeError::CorruptData);
        }

        AttachIccToFrame(frame, icc);
        return frame;
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (req.dst_width == 0u || req.dst_height == 0u) return std::unexpected(DecodeError::CorruptData);

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned_bytes;
        if (!LoadAllBytes(src, data, owned_bytes)) return std::unexpected(DecodeError::CorruptData);

        tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
        if (!tj) return std::unexpected(DecodeError::OutOfMemory);
        struct Tj3Guard { tjhandle h; ~Tj3Guard() { if (h) tj3Destroy(h); } } guard{tj};

        if (tj3DecompressHeader(tj, data.data(), data.size()) != 0) {
            return std::unexpected(DecodeError::CorruptData);
        }
        const int width = tj3Get(tj, TJPARAM_JPEGWIDTH);
        const int height = tj3Get(tj, TJPARAM_JPEGHEIGHT);
        const int subsamp = tj3Get(tj, TJPARAM_SUBSAMP);
        const int colorspace = tj3Get(tj, TJPARAM_COLORSPACE);
        const int progressive = tj3Get(tj, TJPARAM_PROGRESSIVE);
        if (width <= 0 || height <= 0) return std::unexpected(DecodeError::CorruptData);
        if (colorspace == TJCS_CMYK || colorspace == TJCS_YCCK || progressive != 0) {
            // Progressive JPEGs require full DCT coefficient buffers; decline so Tier 3 Master cache handles them once.
            return std::unexpected(DecodeError::Declined);
        }

        const float l = std::clamp(req.norm_rect[0], 0.0f, 1.0f);
        const float t = std::clamp(req.norm_rect[1], 0.0f, 1.0f);
        const float r = std::clamp(req.norm_rect[2], l, 1.0f);
        const float b = std::clamp(req.norm_rect[3], t, 1.0f);
        const float roi_frac_w = std::max(1e-6f, r - l);
        const float roi_frac_h = std::max(1e-6f, b - t);
        const uint32_t eff_full_w = static_cast<uint32_t>(static_cast<double>(req.dst_width) / roi_frac_w + 0.5);
        const uint32_t eff_full_h = static_cast<uint32_t>(static_cast<double>(req.dst_height) / roi_frac_h + 0.5);
        const tjscalingfactor sf = ChooseScalingFactor(width, height, std::max(eff_full_w, eff_full_h));

        if (tj3SetScalingFactor(tj, sf) != 0) return std::unexpected(DecodeError::CorruptData);
        const int sw = TJSCALED(width, sf);
        const int sh = TJSCALED(height, sf);
        if (sw <= 0 || sh <= 0) return std::unexpected(DecodeError::CorruptData);

        const int rx0 = std::clamp(static_cast<int>(l * sw), 0, sw - 1);
        const int ry0 = std::clamp(static_cast<int>(t * sh), 0, sh - 1);
        const int rx1 = std::clamp(static_cast<int>(r * sw + 0.999f), rx0 + 1, sw);
        const int ry1 = std::clamp(static_cast<int>(b * sh + 0.999f), ry0 + 1, sh);

        // TurboJPEG 3 cropping requires x aligned to scaled MCU width.
        int mcu_w = (subsamp >= 0 && subsamp < TJ_NUMSAMP) ? tjMCUWidth[subsamp] : 16;
        mcu_w = std::max(1, TJSCALED(mcu_w, sf));
        const int aligned_x = (rx0 / mcu_w) * mcu_w;
        const int crop_w = std::clamp(rx1 - aligned_x, 1, sw - aligned_x);
        const int crop_h = std::clamp(ry1 - ry0, 1, sh - ry0);
        tjregion region{aligned_x, ry0, crop_w, crop_h};
        if (tj3SetCroppingRegion(tj, region) != 0) {
            return std::unexpected(DecodeError::Declined);
        }

        const uint64_t crop_bytes = static_cast<uint64_t>(crop_w) * static_cast<uint64_t>(crop_h) * 4ull;
        if (crop_bytes > 256ull * 1024ull * 1024ull) return std::unexpected(DecodeError::BudgetExceeded);

        std::vector<uint8_t> crop_buf(static_cast<size_t>(crop_bytes));
        (void)tj3Set(tj, TJPARAM_FASTDCT, 1);
        if (tj3Decompress8(tj, data.data(), data.size(), crop_buf.data(), crop_w * 4, TJPF_BGRA) != 0) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);

        auto frame = qv::core::AllocateBgra8Frame(req.dst_width, req.dst_height);
        if (!frame.IsValid()) return std::unexpected(DecodeError::OutOfMemory);
        frame.source_width = static_cast<uint32_t>(width);
        frame.source_height = static_cast<uint32_t>(height);

        const int sub_x = rx0 - aligned_x;
        const int sub_w = std::max(1, rx1 - rx0);
        const int sub_h = std::max(1, ry1 - ry0);
        const uint32_t dst_stride = frame.planes[0].stride;
        for (uint32_t dy = 0; dy < req.dst_height; ++dy) {
            const int sy = std::min(crop_h - 1, static_cast<int>((static_cast<uint64_t>(dy) * sub_h) / req.dst_height));
            const uint8_t* srow = crop_buf.data() + static_cast<size_t>(sy) * crop_w * 4u;
            uint8_t* drow = frame.planes[0].ptr + static_cast<size_t>(dy) * dst_stride;
            if (static_cast<uint32_t>(sub_w) == req.dst_width) {
                std::memcpy(drow, srow + static_cast<size_t>(sub_x) * 4u, static_cast<size_t>(req.dst_width) * 4u);
            } else {
                for (uint32_t dx = 0; dx < req.dst_width; ++dx) {
                    const int sx = std::min(crop_w - 1, sub_x + static_cast<int>((static_cast<uint64_t>(dx) * sub_w) / req.dst_width));
                    std::memcpy(drow + static_cast<size_t>(dx) * 4u, srow + static_cast<size_t>(sx) * 4u, 4u);
                }
            }
        }
        frame.color.nominal_bits = 8;
        frame.color.has_alpha = false;
        frame.color.is_premultiplied = false;
        return frame;
    }
};

} // namespace

std::unique_ptr<IDecoder> CreateJpegDecoder() {
    return std::make_unique<JpegDecoder>();
}

} // namespace qv::codecs
