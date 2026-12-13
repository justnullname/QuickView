#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint64_t kMaxJxlHeaderScanBytes = 512ull * 1024ull;
constexpr size_t   kJxlHeaderChunkBytes = 64u * 1024u;

inline bool IsCancelled(const bool* flag) noexcept {
    return flag && std::atomic_ref<bool>(*const_cast<bool*>(flag)).load(std::memory_order_acquire);
}

enum class HeaderReadStatus : uint8_t {
    Ok = 0,
    Cancelled,
    Corrupt
};

HeaderReadStatus ReadJxlBasicInfoBounded(
    qv::core::IByteSource& src,
    JxlBasicInfo& out_info,
    const bool* cancel_flag) {
    if (IsCancelled(cancel_flag)) return HeaderReadStatus::Cancelled;
    const uint64_t file_size = src.Size();
    if (file_size < 2u) return HeaderReadStatus::Corrupt;

    auto dec = JxlDecoderMake(nullptr);
    if (!dec || JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO)) {
        return HeaderReadStatus::Corrupt;
    }

    const uint64_t limit = std::min<uint64_t>(file_size, kMaxJxlHeaderScanBytes);
    std::span<const uint8_t> mapped_view{};
    if (src.IsMapped()) {
        mapped_view = src.MappedView();
        if (mapped_view.size() > limit) {
            mapped_view = mapped_view.subspan(0u, static_cast<size_t>(limit));
        }
    }

    uint64_t offset = 0u;
    bool closed = false;
    std::vector<uint8_t> buf;

    auto feed_next = [&]() -> bool {
        const size_t unconsumed = JxlDecoderReleaseInput(dec.get());
        if (!mapped_view.empty()) {
            if (offset >= mapped_view.size()) {
                if (!closed) {
                    JxlDecoderCloseInput(dec.get());
                    closed = true;
                }
                return false;
            }
            const size_t base = static_cast<size_t>(offset) - unconsumed;
            const size_t next_end = std::min<size_t>(
                mapped_view.size(), static_cast<size_t>(offset) + kJxlHeaderChunkBytes);
            offset = next_end;
            if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec.get(), mapped_view.data() + base, next_end - base)) {
                return false;
            }
            if (offset >= mapped_view.size()) {
                JxlDecoderCloseInput(dec.get());
                closed = true;
            }
            return true;
        }

        if (offset >= limit) {
            if (!closed) {
                JxlDecoderCloseInput(dec.get());
                closed = true;
            }
            return false;
        }

        std::vector<uint8_t> next;
        if (unconsumed > 0u && unconsumed <= buf.size()) {
            next.assign(buf.end() - static_cast<ptrdiff_t>(unconsumed), buf.end());
        }
        const size_t keep = next.size();
        const size_t want = static_cast<size_t>(std::min<uint64_t>(kJxlHeaderChunkBytes, limit - offset));
        next.resize(keep + want);
        const size_t got = src.ReadAt(offset, std::span<uint8_t>(next.data() + keep, want));
        next.resize(keep + got);
        offset += got;
        buf = std::move(next);
        if (got == 0u) {
            if (!closed) {
                JxlDecoderCloseInput(dec.get());
                closed = true;
            }
            return false;
        }
        if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec.get(), buf.data(), buf.size())) {
            return false;
        }
        if (offset >= limit) {
            JxlDecoderCloseInput(dec.get());
            closed = true;
        }
        return true;
    };

    if (!feed_next()) return HeaderReadStatus::Corrupt;

    for (;;) {
        if (IsCancelled(cancel_flag)) return HeaderReadStatus::Cancelled;
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
        if (st == JXL_DEC_BASIC_INFO) {
            if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec.get(), &out_info)) {
                return HeaderReadStatus::Corrupt;
            }
            return HeaderReadStatus::Ok;
        }
        if (st == JXL_DEC_NEED_MORE_INPUT) {
            if (!feed_next()) return HeaderReadStatus::Corrupt;
        } else {
            return HeaderReadStatus::Corrupt;
        }
    }
}

class GuardedJxlDecoder final : public IDecoder {
public:
    explicit GuardedJxlDecoder(std::unique_ptr<IDecoder> inner)
        : inner_(inner ? std::move(inner) : CreateJxlDecoder()) {}

    std::string_view Name() const noexcept override {
        return inner_ ? inner_->Name() : std::string_view("libjxl");
    }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        return inner_ ? inner_->Probe(src, ext_utf8, out_info) : false;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
        if (!inner_) return std::unexpected(DecodeError::UnsupportedFormat);

        JxlBasicInfo info{};
        const HeaderReadStatus hdr_st = ReadJxlBasicInfoBounded(src, info, req.cancel_flag);
        if (hdr_st == HeaderReadStatus::Cancelled) return std::unexpected(DecodeError::Cancelled);
        if (hdr_st != HeaderReadStatus::Ok) return std::unexpected(DecodeError::CorruptData);

        if (info.xsize == 0u || info.ysize == 0u) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (info.xsize > internal::kMaxJxlAxis || info.ysize > internal::kMaxJxlAxis) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        const bool preview_mode = req.is_thumbnail || req.fast_first_frame_preview || (req.target_max_edge > 0u);
        if (!preview_mode) {
            const bool fp16 = (info.bits_per_sample > 8u) && !req.is_thumbnail && req.prefer_hdr_fp16;
            const uint32_t bpp = fp16 ? 8u : 4u;
            if (internal::ExceedsFrameBudget(info.xsize, info.ysize, bpp, req)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
        } else {
            const uint64_t px = static_cast<uint64_t>(info.xsize) * static_cast<uint64_t>(info.ysize);
            if (px > internal::kGiantFrameBudgetBytes / 4ull) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            const bool need_ds =
                (px > 2000000ull ||
                 (req.target_max_edge > 0u && std::max(info.xsize, info.ysize) > req.target_max_edge));
            uint32_t dw = info.xsize;
            uint32_t dh = info.ysize;
            if (need_ds) {
                uint32_t cap = (req.target_max_edge > 0u) ? req.target_max_edge : 4096u;
                if (req.fast_first_frame_preview && req.target_max_edge == 0u) {
                    cap = std::clamp<uint32_t>(
                        std::max<uint32_t>(1u, std::max(info.xsize, info.ysize) / 8u), 512u, 4096u);
                }
                const uint32_t max_src = std::max(info.xsize, info.ysize);
                if (max_src > cap) {
                    const double sc = static_cast<double>(cap) / static_cast<double>(max_src);
                    dw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(info.xsize * sc)));
                    dh = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(info.ysize * sc)));
                }
            }
            if (internal::ExceedsThumbnailBudget(dw, dh, 4u)) {
                return std::unexpected(DecodeError::BudgetExceeded);
            }
        }

        return inner_->Decode(src, req);
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) override {
        if (IsCancelled(req.cancel_flag)) return std::unexpected(DecodeError::Cancelled);
        if (!inner_) return std::unexpected(DecodeError::UnsupportedFormat);
        if (req.dst_width == 0u || req.dst_height == 0u) {
            return std::unexpected(DecodeError::CorruptData);
        }

        JxlBasicInfo info{};
        const HeaderReadStatus hdr_st = ReadJxlBasicInfoBounded(src, info, req.cancel_flag);
        if (hdr_st == HeaderReadStatus::Cancelled) return std::unexpected(DecodeError::Cancelled);
        if (hdr_st != HeaderReadStatus::Ok) return std::unexpected(DecodeError::CorruptData);

        if (info.xsize == 0u || info.ysize == 0u) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (internal::ExceedsRegionBudget(
                info.xsize, info.ysize, req.dst_width, req.dst_height, internal::kMaxJxlAxis)) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        return inner_->DecodeRegion(src, req);
    }

private:
    std::unique_ptr<IDecoder> inner_;
};

} // namespace

std::unique_ptr<IDecoder> CreateGuardedJxlDecoder(std::unique_ptr<IDecoder> inner) {
    return std::make_unique<GuardedJxlDecoder>(std::move(inner));
}

} // namespace qv::codecs
