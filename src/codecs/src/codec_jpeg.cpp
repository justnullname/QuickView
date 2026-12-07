#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include <turbojpeg.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

void FreeMallocBuffer(void* ctx, void* ptr) {
    (void)ctx;
    std::free(ptr);
}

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
    auto* buf = static_cast<uint8_t*>(std::malloc(icc.size()));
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
        frame.free_fn = &FreeMallocBuffer;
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
                auto* mem = static_cast<uint8_t*>(std::malloc(pbytes));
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
        frame.format = qv::core::PixelFormat::BGRA8;
        const uint32_t stride = static_cast<uint32_t>(scaled_w) * 4u;
        const size_t total_bytes = static_cast<size_t>(stride) * static_cast<size_t>(scaled_h);
        auto* mem = static_cast<uint8_t*>(std::malloc(total_bytes));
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
};

} // namespace

std::unique_ptr<IDecoder> CreateJpegDecoder() {
    return std::make_unique<JpegDecoder>();
}

} // namespace qv::codecs
