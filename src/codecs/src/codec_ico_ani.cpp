#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint32_t kMaxIcoEntries = 32u;
constexpr uint32_t kMaxAniFrames = 1024u;
constexpr uint32_t kMaxAniSteps = 4096u;
constexpr uint32_t kMaxAniFrameBytes = 32u * 1024u * 1024u;
constexpr uint32_t kMaxAniEdge = 4096u;

uint16_t RdU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t RdU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

int32_t RdI32LE(const uint8_t* p) noexcept {
    return static_cast<int32_t>(RdU32LE(p));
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

struct IcoEntry {
    uint16_t raw_index = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t bpp = 0;
    bool     is_png = false;
    uint32_t offset = 0;
    uint32_t size = 0;
};

bool ParseIcoDirectory(std::span<const uint8_t> data, std::vector<IcoEntry>& out) {
    out.clear();
    if (data.size() < 22u) return false;
    if (data[0] != 0u || data[1] != 0u || (data[2] != 1u && data[2] != 2u) || data[3] != 0u) return false;
    const uint16_t count = RdU16LE(data.data() + 4u);
    if (count == 0u || count > 256u) return false;
    const size_t dir_end = 6u + static_cast<size_t>(count) * 16u;
    if (dir_end > data.size()) return false;

    const uint32_t limit = std::min<uint32_t>(count, kMaxIcoEntries);
    out.reserve(limit);
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

    for (uint32_t i = 0; i < limit; ++i) {
        const uint8_t* e = data.data() + 6u + static_cast<size_t>(i) * 16u;
        const uint32_t sz = RdU32LE(e + 8u);
        const uint32_t off = RdU32LE(e + 12u);
        if (off < dir_end || sz == 0u || off > data.size() || sz > data.size() - off) continue;

        IcoEntry item{};
        item.raw_index = static_cast<uint16_t>(i);
        item.width = (e[0] == 0u) ? 256u : static_cast<uint16_t>(e[0]);
        item.height = (e[1] == 0u) ? 256u : static_cast<uint16_t>(e[1]);
        item.bpp = RdU16LE(e + 6u);
        item.offset = off;
        item.size = sz;
        item.is_png = (sz >= 8u && std::memcmp(data.data() + off, kPngSig, 8) == 0);
        out.push_back(item);
    }

    std::sort(out.begin(), out.end(), [](const IcoEntry& a, const IcoEntry& b) {
        const uint32_t area_a = static_cast<uint32_t>(a.width) * a.height;
        const uint32_t area_b = static_cast<uint32_t>(b.width) * b.height;
        if (area_a != area_b) return area_a > area_b;
        if (a.bpp != b.bpp) return a.bpp > b.bpp;
        return a.raw_index < b.raw_index;
    });
    return !out.empty();
}

// Pure C++ ICO DIB decoder (1/4/8/24/32bpp + XOR/AND mask, zero WIC dependency).
std::expected<qv::core::PixelFrame, DecodeError> DecodeIcoDib(
    std::span<const uint8_t> dib, const IcoEntry& entry) {
    if (dib.size() < 40u) return std::unexpected(DecodeError::CorruptData);
    const uint32_t hdr_sz = RdU32LE(dib.data());
    if (hdr_sz < 40u || hdr_sz > dib.size()) return std::unexpected(DecodeError::CorruptData);

    const int32_t raw_w = RdI32LE(dib.data() + 4u);
    const int32_t raw_h = RdI32LE(dib.data() + 8u);
    const uint16_t bpp = RdU16LE(dib.data() + 14u);
    const uint32_t comp = RdU32LE(dib.data() + 16u);
    const uint32_t clr_used = RdU32LE(dib.data() + 32u);

    if (comp != 0u) return std::unexpected(DecodeError::Declined);
    if (raw_h == std::numeric_limits<int32_t>::min()) return std::unexpected(DecodeError::CorruptData);
    const uint32_t w = (raw_w > 0) ? static_cast<uint32_t>(raw_w) : entry.width;
    const bool top_down = (raw_h < 0);
    const uint32_t abs_h = (raw_h < 0) ? static_cast<uint32_t>(-static_cast<int64_t>(raw_h))
                                       : static_cast<uint32_t>(raw_h);
    const uint32_t h = (abs_h >= 2u) ? (abs_h / 2u) : entry.height;
    if (w == 0u || h == 0u || w > kMaxAniEdge || h > kMaxAniEdge) {
        return std::unexpected(DecodeError::CorruptData);
    }

    uint32_t pal_entries = 0u;
    if (bpp <= 8u) {
        pal_entries = (clr_used > 0u) ? std::min<uint32_t>(clr_used, 256u) : (1u << bpp);
    }
    const size_t pal_off = hdr_sz;
    const size_t pal_bytes = static_cast<size_t>(pal_entries) * 4u;
    if (pal_off + pal_bytes > dib.size()) return std::unexpected(DecodeError::CorruptData);
    const uint8_t* palette = dib.data() + pal_off;

    const size_t xor_off = pal_off + pal_bytes;
    const size_t xor_stride = (((static_cast<size_t>(w) * bpp) + 31u) / 32u) * 4u;
    const size_t xor_bytes = xor_stride * h;
    if (xor_off + xor_bytes > dib.size()) return std::unexpected(DecodeError::CorruptData);

    const size_t and_off = xor_off + xor_bytes;
    const size_t and_stride = (((static_cast<size_t>(w) + 31u) / 32u) * 4u);
    const bool has_and = (and_off + and_stride * h <= dib.size());

    const uint32_t dst_stride = w * 4u;
    const size_t out_bytes = static_cast<size_t>(dst_stride) * h;
    uint8_t* out_mem = qv::core::AllocFrameBytes(out_bytes);
    if (!out_mem) return std::unexpected(DecodeError::OutOfMemory);

    bool any_nonzero_alpha32 = false;
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t sy = top_down ? y : (h - 1u - y);
        const uint8_t* srow = dib.data() + xor_off + static_cast<size_t>(sy) * xor_stride;
        uint8_t* drow = out_mem + static_cast<size_t>(y) * dst_stride;

        if (bpp == 32u) {
            std::memcpy(drow, srow, dst_stride);
            for (uint32_t x = 0; x < w; ++x) {
                if (drow[x * 4u + 3u] != 0u) any_nonzero_alpha32 = true;
            }
        } else if (bpp == 24u) {
            for (uint32_t x = 0; x < w; ++x) {
                drow[x * 4u + 0u] = srow[x * 3u + 0u];
                drow[x * 4u + 1u] = srow[x * 3u + 1u];
                drow[x * 4u + 2u] = srow[x * 3u + 2u];
                drow[x * 4u + 3u] = 255u;
            }
        } else if (bpp == 8u || bpp == 4u || bpp == 1u) {
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t idx = 0u;
                if (bpp == 8u) {
                    idx = srow[x];
                } else if (bpp == 4u) {
                    const uint8_t b = srow[x >> 1];
                    idx = ((x & 1u) == 0u) ? (b >> 4) : (b & 0x0Fu);
                } else {
                    idx = (srow[x >> 3] >> (7u - (x & 7u))) & 1u;
                }
                if (idx < pal_entries) {
                    drow[x * 4u + 0u] = palette[idx * 4u + 0u];
                    drow[x * 4u + 1u] = palette[idx * 4u + 1u];
                    drow[x * 4u + 2u] = palette[idx * 4u + 2u];
                } else {
                    drow[x * 4u + 0u] = drow[x * 4u + 1u] = drow[x * 4u + 2u] = 0u;
                }
                drow[x * 4u + 3u] = 255u;
            }
        } else {
            qv::core::FreeFrameBytes(nullptr, out_mem);
            return std::unexpected(DecodeError::Declined);
        }
    }

    // Apply AND transparency mask when bpp < 32 or 32bpp icon has all-zero alpha.
    if (has_and && (bpp < 32u || !any_nonzero_alpha32)) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t sy = top_down ? y : (h - 1u - y);
            const uint8_t* arow = dib.data() + and_off + static_cast<size_t>(sy) * and_stride;
            uint8_t* drow = out_mem + static_cast<size_t>(y) * dst_stride;
            for (uint32_t x = 0; x < w; ++x) {
                const bool transparent = ((arow[x >> 3] >> (7u - (x & 7u))) & 1u) != 0u;
                drow[x * 4u + 3u] = transparent ? 0u : 255u;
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
    frame.color.has_alpha = true;
    frame.color.is_premultiplied = false;
    return frame;
}

std::expected<qv::core::PixelFrame, DecodeError> DecodeSingleIcoBuffer(
    std::span<const uint8_t> data, const DecodeRequest& req) {
    std::vector<IcoEntry> entries;
    if (!ParseIcoDirectory(data, entries)) return std::unexpected(DecodeError::CorruptData);
    const uint32_t idx = std::min<uint32_t>(req.page_index, static_cast<uint32_t>(entries.size() - 1u));
    const IcoEntry& e = entries[idx];
    const std::span<const uint8_t> payload = data.subspan(e.offset, e.size);

    if (e.is_png) {
        SliceSource ps(payload);
        auto wuffs = CreateWuffsDecoder();
        return wuffs->Decode(ps, req);
    }
    return DecodeIcoDib(payload, e);
}

struct ParsedAni {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t default_jiffies = 6;
    std::vector<std::span<const uint8_t>> frames;
    std::vector<uint32_t> step_frame_idx;
    std::vector<uint32_t> step_delay_ms;
};

// Parses RIFF 'ACON' with strict bomb guards (1024 frames / 4096 steps / 32 MiB / 4096x4096).
bool ParseAniContainer(std::span<const uint8_t> data, ParsedAni& out) {
    if (data.size() < 12u || std::memcmp(data.data(), "RIFF", 4) != 0 ||
        std::memcmp(data.data() + 8u, "ACON", 4) != 0) {
        return false;
    }

    std::vector<uint32_t> rates;
    std::vector<uint32_t> seq;
    size_t pos = 12u;

    while (pos + 8u <= data.size()) {
        const uint8_t* id = data.data() + pos;
        const uint32_t sz = RdU32LE(data.data() + pos + 4u);
        pos += 8u;
        if (sz > data.size() - pos) break;

        if (std::memcmp(id, "anih", 4) == 0 && sz >= 36u) {
            const uint32_t num_frames = RdU32LE(data.data() + pos + 4u);
            const uint32_t num_steps = RdU32LE(data.data() + pos + 8u);
            out.width = RdU32LE(data.data() + pos + 12u);
            out.height = RdU32LE(data.data() + pos + 16u);
            out.default_jiffies = RdU32LE(data.data() + pos + 28u);
            if (num_frames > kMaxAniFrames || num_steps > kMaxAniSteps ||
                out.width > kMaxAniEdge || out.height > kMaxAniEdge) {
                return false;
            }
        } else if (std::memcmp(id, "rate", 4) == 0) {
            const uint32_t cnt = sz / 4u;
            if (cnt > kMaxAniSteps) return false;
            rates.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) rates[i] = RdU32LE(data.data() + pos + i * 4u);
        } else if (std::memcmp(id, "seq ", 4) == 0) {
            const uint32_t cnt = sz / 4u;
            if (cnt > kMaxAniSteps) return false;
            seq.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) seq[i] = RdU32LE(data.data() + pos + i * 4u);
        } else if (std::memcmp(id, "LIST", 4) == 0 && sz >= 4u &&
                   std::memcmp(data.data() + pos, "fram", 4) == 0) {
            size_t lp = pos + 4u;
            const size_t lend = pos + sz;
            while (lp + 8u <= lend) {
                const uint8_t* fid = data.data() + lp;
                const uint32_t fsz = RdU32LE(data.data() + lp + 4u);
                lp += 8u;
                if (fsz > lend - lp) break;
                if (std::memcmp(fid, "icon", 4) == 0) {
                    if (out.frames.size() >= kMaxAniFrames || fsz > kMaxAniFrameBytes) return false;
                    out.frames.push_back(data.subspan(lp, fsz));
                }
                lp += fsz + (fsz & 1u);
            }
        }
        pos += sz + (sz & 1u);
    }

    if (out.frames.empty()) return false;
    const size_t step_cnt = seq.empty() ? out.frames.size() : seq.size();
    if (step_cnt == 0u || step_cnt > kMaxAniSteps) return false;

    out.step_frame_idx.resize(step_cnt);
    out.step_delay_ms.resize(step_cnt);
    for (size_t i = 0; i < step_cnt; ++i) {
        const uint32_t fi = seq.empty() ? static_cast<uint32_t>(i) : seq[i];
        out.step_frame_idx[i] = (fi < out.frames.size()) ? fi : 0u;
        const uint32_t jiffies = (i < rates.size()) ? rates[i] : out.default_jiffies;
        const uint32_t ms = (jiffies == 0u) ? 100u : static_cast<uint32_t>((static_cast<uint64_t>(jiffies) * 1000u) / 60u);
        out.step_delay_ms[i] = std::clamp<uint32_t>(ms, 16u, 60000u);
    }
    return true;
}

class IcoAniDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "NativeIcoAni"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        const FormatKind kind = DetectFormat(src, ext_utf8);
        if (kind != FormatKind::Ico && kind != FormatKind::Cur && kind != FormatKind::Ani) return false;

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 64ull * 1024ull * 1024ull, data, owned)) return false;

        out_info = ProbeInfo{};
        out_info.format = kind;
        out_info.format_name = FormatKindName(kind);

        if (kind == FormatKind::Ani) {
            ParsedAni ani{};
            if (!ParseAniContainer(data, ani)) return false;
            out_info.width = ani.width;
            out_info.height = ani.height;
            out_info.page_count = static_cast<uint32_t>(ani.step_frame_idx.size());
            out_info.is_animated = (ani.step_frame_idx.size() > 1u);
            return true;
        }

        std::vector<IcoEntry> entries;
        if (!ParseIcoDirectory(data, entries)) return false;
        out_info.width = entries[0].width;
        out_info.height = entries[0].height;
        out_info.page_count = static_cast<uint32_t>(entries.size());
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) return std::unexpected(DecodeError::Cancelled);
        const FormatKind kind = DetectFormat(src, "");
        if (kind != FormatKind::Ico && kind != FormatKind::Cur && kind != FormatKind::Ani) {
            return std::unexpected(DecodeError::UnsupportedFormat);
        }

        std::span<const uint8_t> data;
        std::vector<uint8_t> owned;
        if (!internal::LoadSourceBytesBounded(src, 64ull * 1024ull * 1024ull, data, owned)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        if (kind == FormatKind::Ani) {
            ParsedAni ani{};
            if (!ParseAniContainer(data, ani)) return std::unexpected(DecodeError::BudgetExceeded);
            const uint32_t step = std::min<uint32_t>(
                req.page_index, static_cast<uint32_t>(ani.step_frame_idx.size() - 1u));
            const uint32_t fi = ani.step_frame_idx[step];
            DecodeRequest sub = req;
            sub.page_index = 0u;
            return DecodeSingleIcoBuffer(ani.frames[fi], sub);
        }

        return DecodeSingleIcoBuffer(data, req);
    }
};

class AniAnimationDecoder final : public IAnimationDecoder {
public:
    DecodeError Init(qv::core::IByteSource& src) {
        const uint64_t sz = src.Size();
        if (sz < 12u || sz > 64ull * 1024ull * 1024ull) return DecodeError::BudgetExceeded;
        bytes_.resize(static_cast<size_t>(sz));
        const size_t got = src.ReadAt(0, bytes_);
        bytes_.resize(got);
        if (!ParseAniContainer(bytes_, ani_) || ani_.step_frame_idx.size() <= 1u) {
            return DecodeError::UnsupportedFormat;
        }
        return DecodeError::Ok;
    }

    uint32_t TotalFrames() const noexcept override { return static_cast<uint32_t>(ani_.step_frame_idx.size()); }
    uint32_t LoopCount() const noexcept override { return 0u; } // Infinite loop
    uint32_t FrameDelayMs(uint32_t frame_index) const noexcept override {
        if (ani_.step_delay_ms.empty()) return 100u;
        return ani_.step_delay_ms[std::min<uint32_t>(frame_index, static_cast<uint32_t>(ani_.step_delay_ms.size() - 1u))];
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeNextFrame(const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (next_step_ >= ani_.step_frame_idx.size()) return std::unexpected(DecodeError::CorruptData);
        return SeekToFrame(next_step_, cancel_flag);
    }

    std::expected<qv::core::PixelFrame, DecodeError> SeekToFrame(
        uint32_t frame_index, const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (frame_index >= ani_.step_frame_idx.size()) return std::unexpected(DecodeError::CorruptData);
        const uint32_t fi = ani_.step_frame_idx[frame_index];
        DecodeRequest req{};
        req.cancel_flag = cancel_flag;
        auto res = DecodeSingleIcoBuffer(ani_.frames[fi], req);
        if (res.has_value()) next_step_ = frame_index + 1u;
        return res;
    }

private:
    std::vector<uint8_t> bytes_;
    ParsedAni            ani_{};
    uint32_t             next_step_ = 0u;
};

} // namespace

std::unique_ptr<IDecoder> CreateIcoAniDecoder() {
    return std::make_unique<IcoAniDecoder>();
}

std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateAniAnimationDecoder(
    qv::core::IByteSource& src) {
    auto dec = std::make_unique<AniAnimationDecoder>();
    const DecodeError err = dec->Init(src);
    if (err != DecodeError::Ok) return std::unexpected(err);
    return dec;
}

} // namespace qv::codecs
