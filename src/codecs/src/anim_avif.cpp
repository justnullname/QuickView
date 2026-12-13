#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_core/pixel_frame.h"
#include <avif/avif.h>
#include <algorithm>
#include <cstring>
#include <thread>
#include <vector>

namespace qv::codecs {

namespace {

class AvifAnimationDecoder final : public IAnimationDecoder {
public:
    AvifAnimationDecoder() = default;
    ~AvifAnimationDecoder() override {
        if (rgb_.pixels) avifRGBImageFreePixels(&rgb_);
        if (dec_) avifDecoderDestroy(dec_);
    }

    DecodeError Init(qv::core::IByteSource& src) {
        if (src.Size() > internal::kMaxInMemorySourceBytes) return DecodeError::BudgetExceeded;
        std::span<const uint8_t> view;
        if (!internal::LoadSourceBytesBounded(src, internal::kMaxInMemorySourceBytes, view, bytes_)) {
            return DecodeError::CorruptData;
        }
        if (bytes_.empty()) {
            bytes_.assign(view.begin(), view.end());
        }
        if (bytes_.size() < 16u) return DecodeError::CorruptData;

        dec_ = avifDecoderCreate();
        if (!dec_) return DecodeError::OutOfMemory;
        uint32_t hw = std::thread::hardware_concurrency();
        dec_->maxThreads = static_cast<int>(std::clamp<uint32_t>(hw ? hw : 4u, 1u, 16u));
        dec_->codecChoice = AVIF_CODEC_CHOICE_AUTO;
        dec_->strictFlags = AVIF_STRICT_DISABLED;

        if (avifDecoderSetIOMemory(dec_, bytes_.data(), bytes_.size()) != AVIF_RESULT_OK) {
            return DecodeError::CorruptData;
        }
        (void)avifDecoderSetSource(dec_, AVIF_DECODER_SOURCE_TRACKS);
        if (avifDecoderParse(dec_) != AVIF_RESULT_OK || dec_->imageCount <= 1) {
            (void)avifDecoderSetSource(dec_, AVIF_DECODER_SOURCE_AUTO);
            if (avifDecoderParse(dec_) != AVIF_RESULT_OK) {
                return DecodeError::CorruptData;
            }
        }
        if (dec_->imageCount <= 1) return DecodeError::UnsupportedFormat;
        if (!dec_->image || dec_->image->width == 0u || dec_->image->height == 0u) {
            return DecodeError::CorruptData;
        }
        if (internal::ExceedsAnimCanvasBudget(dec_->image->width, dec_->image->height)) {
            return DecodeError::BudgetExceeded;
        }

        total_frames_ = static_cast<uint32_t>(dec_->imageCount);
        loop_count_ = (dec_->repetitionCount < 0) ? 0u : static_cast<uint32_t>(dec_->repetitionCount);

        delays_ms_.resize(total_frames_, 100u);
        for (uint32_t i = 0; i < total_frames_; ++i) {
            avifImageTiming timing{};
            if (avifDecoderNthImageTiming(dec_, i, &timing) == AVIF_RESULT_OK) {
                const uint32_t ms = static_cast<uint32_t>(timing.duration * 1000.0);
                delays_ms_[i] = (ms < 10u) ? 100u : ms;
            }
        }
        return DecodeError::Ok;
    }

    uint32_t TotalFrames() const noexcept override { return total_frames_; }
    uint32_t LoopCount() const noexcept override { return loop_count_; }
    uint32_t FrameDelayMs(uint32_t frame_index) const noexcept override {
        if (frame_index >= delays_ms_.size()) return 100u;
        return delays_ms_[frame_index];
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeNextFrame(const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (!dec_ || total_frames_ == 0u) return std::unexpected(DecodeError::CorruptData);
        const avifResult res = avifDecoderNextImage(dec_);
        if (res != AVIF_RESULT_OK) return std::unexpected(DecodeError::CorruptData);
        return BuildCurrentFrame(cancel_flag);
    }

    std::expected<qv::core::PixelFrame, DecodeError> SeekToFrame(
        uint32_t frame_index, const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (!dec_ || total_frames_ == 0u) return std::unexpected(DecodeError::CorruptData);
        if (frame_index >= total_frames_) frame_index = total_frames_ - 1u;
        if (avifDecoderNthImage(dec_, frame_index) != AVIF_RESULT_OK) {
            return std::unexpected(DecodeError::CorruptData);
        }
        return BuildCurrentFrame(cancel_flag);
    }

private:
    bool EnsureRgbBuffer() {
        if (!dec_ || !dec_->image) return false;
        if (internal::ExceedsAnimCanvasBudget(dec_->image->width, dec_->image->height)) return false;
        if (rgb_.pixels && rgb_.width == dec_->image->width && rgb_.height == dec_->image->height) {
            return true;
        }
        if (rgb_.pixels) {
            avifRGBImageFreePixels(&rgb_);
            rgb_ = {};
        }
        avifRGBImageSetDefaults(&rgb_, dec_->image);
        rgb_.format = AVIF_RGB_FORMAT_BGRA;
        rgb_.depth = 8;
        rgb_.alphaPremultiplied = AVIF_FALSE; // Straight Alpha (v7 invariant)
        rgb_.maxThreads = dec_->maxThreads;
        return avifRGBImageAllocatePixels(&rgb_) == AVIF_RESULT_OK;
    }

    std::expected<qv::core::PixelFrame, DecodeError> BuildCurrentFrame(const bool* cancel_flag) {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (!EnsureRgbBuffer()) return std::unexpected(DecodeError::OutOfMemory);
        if (avifImageYUVToRGB(dec_->image, &rgb_) != AVIF_RESULT_OK) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const uint32_t stride = rgb_.width * 4u;
        const size_t nbytes = static_cast<size_t>(stride) * rgb_.height;
        uint8_t* dst = qv::core::AllocFrameBytes(nbytes);
        if (!dst) return std::unexpected(DecodeError::OutOfMemory);
        for (uint32_t y = 0; y < rgb_.height; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * stride,
                        rgb_.pixels + static_cast<size_t>(y) * rgb_.rowBytes,
                        stride);
        }

        qv::core::PixelFrame frame{};
        frame.width = rgb_.width;
        frame.height = rgb_.height;
        frame.source_width = rgb_.width;
        frame.source_height = rgb_.height;
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {dst, rgb_.width, rgb_.height, stride};
        frame.color.has_alpha = (dec_->image->alphaPlane != nullptr);
        frame.color.is_premultiplied = false;
        frame.color.primaries = qv::core::ColorPrimaries::SRGB;
        frame.color.transfer = qv::core::TransferFn::SRGB;
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = nbytes;
        return frame;
    }

    std::vector<uint8_t>  bytes_;
    avifDecoder*          dec_ = nullptr;
    avifRGBImage          rgb_{};
    uint32_t              total_frames_ = 0;
    uint32_t              loop_count_ = 0;
    std::vector<uint32_t> delays_ms_;
};

} // namespace

std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateAvifAnimationDecoder(
    qv::core::IByteSource& src) {
    auto anim = std::make_unique<AvifAnimationDecoder>();
    const DecodeError err = anim->Init(src);
    if (err != DecodeError::Ok) return std::unexpected(err);
    return anim;
}

} // namespace qv::codecs
