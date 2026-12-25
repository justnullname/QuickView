#include "viewer_gallery_bridge.h"
#include "viewer_info_meta.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include "qv_codecs/image_metadata.h"
#include "qv_core/pixel_frame.h"
#include <algorithm>
#include <cstring>

namespace qv::app {

void ViewerGalleryBridge::SyncFullGridWindowBounds(ViewerSession& session,
                                                   ViewerUiBridge& ui_bridge) noexcept {
    if (!session.window_) return;
    const bool is_grid = ui_bridge.Root().Gallery().IsFullGrid();
    if (is_grid == fullgrid_sizing_active_) return;
    fullgrid_sizing_active_ = is_grid;

    if (is_grid) {
        if (!session.window_->IsFullscreen() && !session.window_->IsMaximized() &&
            !session.window_->IsMinimized()) {
            session.window_->GetWindowRectPx(fullgrid_saved_rect_);
            int32_t work[4]{};
            session.window_->GetMonitorWorkAreaPx(work);
            const auto* cfg = ui_bridge.ActiveConfig();
            const float min_dp = cfg ? cfg->gallery_min_size : 600.0f;
            int32_t min_w = 0, min_h = 0;
            qv::pal::ComputeFullGridMinClientSizePx(min_dp, ui_bridge.EffectiveUiScale(), work, min_w, min_h);
            session.window_->SetMinTrackSizePx(min_w, min_h);
            if (fullgrid_saved_rect_[2] < min_w || fullgrid_saved_rect_[3] < min_h) {
                const int32_t nw = std::max(fullgrid_saved_rect_[2], min_w);
                const int32_t nh = std::max(fullgrid_saved_rect_[3], min_h);
                int32_t nx = fullgrid_saved_rect_[0] - (nw - fullgrid_saved_rect_[2]) / 2;
                int32_t ny = fullgrid_saved_rect_[1] - (nh - fullgrid_saved_rect_[3]) / 2;
                if (work[2] > 0 && work[3] > 0) {
                    nx = std::clamp(nx, work[0], work[0] + std::max<int32_t>(0, work[2] - nw));
                    ny = std::clamp(ny, work[1], work[1] + std::max<int32_t>(0, work[3] - nh));
                }
                session.window_->SetWindowRectPx(nx, ny, nw, nh, false);
            }
        } else {
            fullgrid_saved_rect_[2] = 0;
            fullgrid_saved_rect_[3] = 0;
        }
    } else {
        session.window_->SetMinTrackSizePx(0, 0);
        if (fullgrid_saved_rect_[2] > 0 && fullgrid_saved_rect_[3] > 0 &&
            !session.window_->IsFullscreen() && !session.window_->IsMaximized() &&
            !session.window_->IsMinimized()) {
            session.window_->SetWindowRectPx(fullgrid_saved_rect_[0], fullgrid_saved_rect_[1],
                                             fullgrid_saved_rect_[2], fullgrid_saved_rect_[3], false);
        }
        fullgrid_saved_rect_[2] = 0;
        fullgrid_saved_rect_[3] = 0;
    }
}

bool ProbeGalleryHeaderDimensionsFromSource(qv::core::IByteSource& src,
                                            qv::codecs::CodecRegistry& codecs,
                                            std::string_view ext_lower,
                                            uint32_t& out_w,
                                            uint32_t& out_h,
                                            const bool* cancel_flag) noexcept {
    out_w = 0u;
    out_h = 0u;
    const auto probe = codecs.DetectAndProbe(src, ext_lower);
    qv::codecs::MetadataProbeOptions opts{};
    opts.cancel_flag = cancel_flag;
    opts.want_exif = false;
    opts.max_read_bytes = 512u * 1024u;
    opts.max_read_ops = 16u;
    const auto meta = qv::codecs::ProbeImageMetadata(src, probe.format, opts, nullptr);
    out_w = (meta.width > 0u) ? meta.width : probe.width;
    out_h = (meta.height > 0u) ? meta.height : probe.height;
    return (out_w > 0u && out_h > 0u);
}

float ComputeThumbnailShannonEntropyBits(const qv::core::PixelFrame& frame) noexcept {
    using PF = qv::core::PixelFormat;
    if (!frame.IsValid() || frame.width == 0u || frame.height == 0u || !frame.planes[0].ptr) {
        return 0.0f;
    }
    if (frame.format != PF::BGRA8 && frame.format != PF::BGRX8 && frame.format != PF::RGBA8) {
        return 0.0f;
    }
    const bool is_rgba = (frame.format == PF::RGBA8);
    const uint32_t step_x = std::max<uint32_t>(1u, frame.width / 128u);
    const uint32_t step_y = std::max<uint32_t>(1u, frame.height / 128u);
    uint32_t hist[256]{};
    uint32_t total = 0u;
    for (uint32_t y = 0; y < frame.height; y += step_y) {
        const uint8_t* row = frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride;
        for (uint32_t x = 0; x < frame.width; x += step_x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4u;
            const uint32_t r = is_rgba ? p[0] : p[2];
            const uint32_t g = p[1];
            const uint32_t b = is_rgba ? p[2] : p[0];
            const uint32_t luma = (r * 77u + g * 150u + b * 29u) >> 8u;
            ++hist[std::min<uint32_t>(255u, luma)];
            ++total;
        }
    }
    if (total == 0u) return 0.0f;
    return static_cast<float>(ComputeShannonEntropyFromLumaHist(hist, total));
}

} // namespace qv::app
