#include "codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include "qv_core/pixel_frame.h"
#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <jxl/resizable_parallel_runner.h>
#include <jxl/resizable_parallel_runner_cxx.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace qv::codecs {

namespace {

constexpr size_t   kMaxSnapshotBudgetBytes = 256ull * 1024ull * 1024ull;
constexpr uint32_t kInitialSnapshotInterval = 20u;
constexpr uint32_t kMaxAnimCanvasAxis = 16384u;

class JxlAnimationDecoder final : public IAnimationDecoder {
public:
    JxlAnimationDecoder() = default;
    ~JxlAnimationDecoder() override = default;

    DecodeError Init(qv::core::IByteSource& src) {
        if (src.Size() > internal::kMaxInMemorySourceBytes) return DecodeError::BudgetExceeded;
        std::span<const uint8_t> view;
        if (!internal::LoadSourceBytesBounded(src, internal::kMaxInMemorySourceBytes, view, bytes_)) {
            return DecodeError::CorruptData;
        }
        if (bytes_.empty()) {
            bytes_.assign(view.begin(), view.end());
        }
        if (bytes_.size() < 2u) return DecodeError::CorruptData;

        // Zero-pixel header/frame scan to reject single-frame fake animations (Audit 02 #9).
        auto scan = JxlDecoderMake(nullptr);
        if (!scan) return DecodeError::OutOfMemory;
        if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(scan.get(), JXL_DEC_BASIC_INFO | JXL_DEC_FRAME)) {
            return DecodeError::CorruptData;
        }
        if (JXL_DEC_SUCCESS != JxlDecoderSetInput(scan.get(), bytes_.data(), bytes_.size())) {
            return DecodeError::CorruptData;
        }
        JxlDecoderCloseInput(scan.get());

        bool have_basic = false;
        for (;;) {
            const JxlDecoderStatus st = JxlDecoderProcessInput(scan.get());
            if (st == JXL_DEC_BASIC_INFO) {
                if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(scan.get(), &basic_info_)) {
                    return DecodeError::CorruptData;
                }
                if (!basic_info_.have_animation) return DecodeError::UnsupportedFormat;
                if (basic_info_.xsize == 0u || basic_info_.ysize == 0u) {
                    return DecodeError::CorruptData;
                }
                if (basic_info_.xsize > kMaxAnimCanvasAxis || basic_info_.ysize > kMaxAnimCanvasAxis ||
                    internal::ExceedsAnimCanvasBudget(basic_info_.xsize, basic_info_.ysize)) {
                    return DecodeError::BudgetExceeded;
                }
                have_basic = true;
                loop_count_ = basic_info_.animation.num_loops;
            } else if (st == JXL_DEC_FRAME) {
                uint32_t ms = 100u;
                JxlFrameHeader fh{};
                if (JXL_DEC_SUCCESS == JxlDecoderGetFrameHeader(scan.get(), &fh) &&
                    basic_info_.animation.tps_numerator > 0u) {
                    const double sec = static_cast<double>(fh.duration) *
                                       static_cast<double>(basic_info_.animation.tps_denominator) /
                                       static_cast<double>(basic_info_.animation.tps_numerator);
                    const uint32_t raw_ms = static_cast<uint32_t>(sec * 1000.0);
                    ms = (raw_ms < 10u) ? 100u : raw_ms;
                }
                delays_ms_.push_back(ms);
            } else if (st == JXL_DEC_SUCCESS) {
                break;
            } else {
                return DecodeError::CorruptData;
            }
        }

        if (!have_basic || delays_ms_.size() <= 1u) {
            return DecodeError::UnsupportedFormat;
        }
        total_frames_ = static_cast<uint32_t>(delays_ms_.size());
        canvas_.assign(static_cast<size_t>(basic_info_.xsize) * basic_info_.ysize * 4u, 0u);
        runner_ = JxlResizableParallelRunnerMake(nullptr);
        return ResetDecoder() ? DecodeError::Ok : DecodeError::CorruptData;
    }

    uint32_t TotalFrames() const noexcept override { return total_frames_; }
    uint32_t LoopCount() const noexcept override { return loop_count_; }
    uint32_t FrameDelayMs(uint32_t frame_index) const noexcept override {
        if (frame_index >= delays_ms_.size()) return 100u;
        return delays_ms_[frame_index];
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeNextFrame(const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (!dec_ || finished_ || current_index_ >= total_frames_) {
            return std::unexpected(DecodeError::CorruptData);
        }
        if (!DecodeOneIntoCanvas(cancel_flag)) {
            if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
            return std::unexpected(DecodeError::CorruptData);
        }
        return CloneCanvasToFrame();
    }

    std::expected<qv::core::PixelFrame, DecodeError> SeekToFrame(
        uint32_t frame_index, const bool* cancel_flag) override {
        if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
        if (total_frames_ == 0u) return std::unexpected(DecodeError::CorruptData);
        if (frame_index >= total_frames_) frame_index = total_frames_ - 1u;

        if (frame_index < current_index_) {
            snapshots_enabled_ = true;
            // Fast path: exact snapshot hit avoids resetting decoder.
            for (const auto& s : snapshots_) {
                if (s.index == frame_index) {
                    canvas_ = s.bgra_canvas;
                    return CloneCanvasToFrame();
                }
            }
            if (!ResetDecoder()) return std::unexpected(DecodeError::CorruptData);
        } else if (finished_) {
            if (!ResetDecoder()) return std::unexpected(DecodeError::CorruptData);
        }

        while (current_index_ < frame_index) {
            if (!DecodeOneIntoCanvas(cancel_flag)) {
                if (cancel_flag && *cancel_flag) return std::unexpected(DecodeError::Cancelled);
                return std::unexpected(DecodeError::CorruptData);
            }
        }
        return DecodeNextFrame(cancel_flag);
    }

private:
    struct Snapshot {
        uint32_t             index = 0;
        std::vector<uint8_t> bgra_canvas;
    };

    bool ResetDecoder() {
        dec_ = JxlDecoderMake(nullptr);
        if (!dec_) return false;
        current_index_ = 0;
        finished_ = false;
        std::memset(canvas_.data(), 0, canvas_.size());

        if (runner_) {
            JxlResizableParallelRunnerSetThreads(runner_.get(), 2u);
            (void)JxlDecoderSetParallelRunner(dec_.get(), JxlResizableParallelRunner, runner_.get());
        }
        if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(
                dec_.get(), JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FRAME | JXL_DEC_FULL_IMAGE)) {
            return false;
        }
        (void)JxlDecoderSetCoalescing(dec_.get(), JXL_TRUE);
        (void)JxlDecoderSetKeepOrientation(dec_.get(), JXL_TRUE);
        if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec_.get(), bytes_.data(), bytes_.size())) {
            return false;
        }
        JxlDecoderCloseInput(dec_.get());
        return true;
    }

    void MaybeRecordSnapshot(uint32_t decoded_index) {
        if (!snapshots_enabled_) return;
        if ((decoded_index % snapshot_interval_) != 0u) return;
        for (const auto& s : snapshots_) {
            if (s.index == decoded_index) return;
        }
        Snapshot snap{};
        snap.index = decoded_index;
        snap.bgra_canvas = canvas_;
        snapshot_bytes_ += snap.bgra_canvas.size();
        snapshots_.push_back(std::move(snap));

        if (snapshot_bytes_ > kMaxSnapshotBudgetBytes && snapshots_.size() > 1u) {
            std::vector<Snapshot> thinned;
            thinned.reserve((snapshots_.size() + 1u) / 2u);
            snapshot_bytes_ = 0;
            for (size_t i = 0; i < snapshots_.size(); i += 2u) {
                snapshot_bytes_ += snapshots_[i].bgra_canvas.size();
                thinned.push_back(std::move(snapshots_[i]));
            }
            snapshots_ = std::move(thinned);
            snapshot_interval_ *= 2u;
        }
    }

    bool DecodeOneIntoCanvas(const bool* cancel_flag) {
        JxlPixelFormat fmt{4u, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0u};
        for (;;) {
            if (cancel_flag && *cancel_flag) return false;
            const JxlDecoderStatus st = JxlDecoderProcessInput(dec_.get());
            if (st == JXL_DEC_BASIC_INFO) {
                if (basic_info_.alpha_premultiplied == JXL_TRUE) {
                    (void)JxlDecoderSetUnpremultiplyAlpha(dec_.get(), JXL_TRUE);
                }
            } else if (st == JXL_DEC_COLOR_ENCODING) {
                JxlColorEncoding srgb{};
                srgb.color_space = JXL_COLOR_SPACE_RGB;
                srgb.white_point = JXL_WHITE_POINT_D65;
                srgb.primaries = JXL_PRIMARIES_SRGB;
                srgb.transfer_function = JXL_TRANSFER_FUNCTION_SRGB;
                srgb.rendering_intent = JXL_RENDERING_INTENT_PERCEPTUAL;
                (void)JxlDecoderSetOutputColorProfile(dec_.get(), &srgb, nullptr, 0);
            } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
                if (JXL_DEC_SUCCESS != JxlDecoderSetImageOutBuffer(dec_.get(), &fmt, canvas_.data(), canvas_.size())) {
                    return false;
                }
            } else if (st == JXL_DEC_FULL_IMAGE) {
                simd::SwizzleRgbaToBgraInPlace(canvas_.data(),
                                         static_cast<size_t>(basic_info_.xsize) * basic_info_.ysize);
                const uint32_t decoded_idx = current_index_++;
                MaybeRecordSnapshot(decoded_idx);
                return true;
            } else if (st == JXL_DEC_SUCCESS) {
                finished_ = true;
                return false;
            } else if (st == JXL_DEC_FRAME) {
                continue;
            } else {
                return false;
            }
        }
    }

    std::expected<qv::core::PixelFrame, DecodeError> CloneCanvasToFrame() const {
        const size_t nbytes = canvas_.size();
        uint8_t* dst = qv::core::AllocFrameBytes(nbytes);
        if (!dst) return std::unexpected(DecodeError::OutOfMemory);
        std::memcpy(dst, canvas_.data(), nbytes);

        qv::core::PixelFrame frame{};
        frame.width = basic_info_.xsize;
        frame.height = basic_info_.ysize;
        frame.source_width = basic_info_.xsize;
        frame.source_height = basic_info_.ysize;
        frame.exif_orientation = static_cast<uint8_t>(std::clamp<int>(basic_info_.orientation, 1, 8));
        frame.format = qv::core::PixelFormat::BGRA8;
        frame.planes[0] = {dst, basic_info_.xsize, basic_info_.ysize, basic_info_.xsize * 4u};
        frame.color.primaries = qv::core::ColorPrimaries::SRGB;
        frame.color.transfer = qv::core::TransferFn::SRGB;
        frame.color.has_alpha = (basic_info_.alpha_bits > 0u);
        frame.color.is_premultiplied = false;
        frame.free_fn = &qv::core::FreeFrameBytes;
        frame.total_cpu_bytes = nbytes;
        return frame;
    }

    std::vector<uint8_t>          bytes_;
    JxlBasicInfo                  basic_info_{};
    JxlDecoderPtr                 dec_;
    JxlResizableParallelRunnerPtr runner_;
    uint32_t                      total_frames_ = 0;
    uint32_t                      loop_count_ = 0;
    uint32_t                      current_index_ = 0;
    bool                          finished_ = false;
    std::vector<uint32_t>         delays_ms_;
    std::vector<uint8_t>          canvas_;
    bool                          snapshots_enabled_ = false;
    uint32_t                      snapshot_interval_ = kInitialSnapshotInterval;
    size_t                        snapshot_bytes_ = 0;
    std::vector<Snapshot>         snapshots_;
};

} // namespace

std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateJxlAnimationDecoder(
    qv::core::IByteSource& src) {
    auto anim = std::make_unique<JxlAnimationDecoder>();
    const DecodeError err = anim->Init(src);
    if (err != DecodeError::Ok) return std::unexpected(err);
    return anim;
}

} // namespace qv::codecs
