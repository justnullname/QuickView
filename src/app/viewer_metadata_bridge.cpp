#include "viewer_metadata_bridge.h"
#include "viewer_color_bridge.h"
#include "viewer_info_meta.h"
#include "viewer_session.h"
#include <cstdio>
#include <new>
#include <utility>

namespace qv::app {

ViewerMetadataBridge::ViewerMetadataBridge()
    : alive_(std::make_shared<std::atomic<bool>>(true)) {}

ViewerMetadataBridge::~ViewerMetadataBridge() {
    if (alive_) alive_->store(false, std::memory_order_release);
    if (active_cancel_) active_cancel_->store(true, std::memory_order_release);
}

void ViewerMetadataBridge::OnImageChanged(std::string_view path_utf8,
                                          std::string_view loader_name) noexcept {
    if (path_utf8 == active_path_utf8_ && (loader_name.empty() || loader_name == loader_name_)) {
        return;
    }
    ++generation_;
    if (active_cancel_) {
        active_cancel_->store(true, std::memory_order_release);
        active_cancel_.reset();
    }
    active_path_utf8_.assign(path_utf8);
    if (!loader_name.empty()) {
        loader_name_.assign(loader_name);
    } else if (path_utf8.empty()) {
        loader_name_.clear();
    }
    state_ = qv::ui::MetadataLoadState::Idle;
    cached_meta_ = qv::codecs::ImageMetadata{};

    std::lock_guard<std::mutex> lk(result_mtx_);
    has_pending_result_ = false;
    pending_gen_ = 0u;
    pending_path_utf8_.clear();
    pending_meta_ = qv::codecs::ImageMetadata{};
    pending_state_ = qv::ui::MetadataLoadState::Idle;
}

void ViewerMetadataBridge::EnsureRequested(ViewerSession& session,
                                           bool is_full_mode,
                                           bool is_cloud_placeholder) noexcept {
    const qv::core::NavItem* cur = session.navigator_ ? session.navigator_->CurrentItem() : nullptr;
    const std::string_view cur_path = cur ? std::string_view(cur->full_path_utf8) : std::string_view{};
    const qv::core::ColorMeta cm = session.color_bridge_
                                       ? session.color_bridge_->FrameColorMeta()
                                       : qv::core::ColorMeta{};
    const bool has_lut3d = session.color_bridge_ && session.color_bridge_->HasLut3D();

    EnsureRequestedWithServices(
        session.services_.platform.get(),
        session.services_.scheduler.get(),
        session.window_.get(),
        cur_path,
        loader_name_,
        session.img_pix_fmt_,
        cm,
        has_lut3d,
        is_full_mode,
        is_cloud_placeholder);
}

void ViewerMetadataBridge::EnsureRequestedWithServices(qv::pal::IPlatform* platform,
                                                       qv::core::JobScheduler* scheduler,
                                                       qv::pal::IWindow* window,
                                                       std::string_view path_utf8,
                                                       std::string_view loader_name,
                                                       qv::core::PixelFormat pixel_format,
                                                       const qv::core::ColorMeta& color_meta,
                                                       bool has_lut3d,
                                                       bool is_full_mode,
                                                       bool is_cloud_placeholder) noexcept {
    if (path_utf8 != active_path_utf8_) {
        OnImageChanged(path_utf8, loader_name);
    }
    if (!is_full_mode) {
        return; // Compact or Hidden mode: never schedule L2 disk I/O.
    }
    if (active_path_utf8_.empty()) {
        state_ = qv::ui::MetadataLoadState::Idle;
        return;
    }
    if (state_ != qv::ui::MetadataLoadState::Idle) {
        return; // Already Pending, Ready, SkippedCloud, or Unavailable for this image.
    }
    if (is_cloud_placeholder) {
        state_ = qv::ui::MetadataLoadState::SkippedCloud;
        return;
    }
    if (!platform || !scheduler) {
        state_ = qv::ui::MetadataLoadState::Unavailable;
        return;
    }

    auto cancel_token = std::make_shared<std::atomic<bool>>(false);
    auto* jctx = new (std::nothrow) JobContext{
        alive_,
        cancel_token,
        this,
        platform,
        window,
        generation_,
        active_path_utf8_,
        loader_name_,
        pixel_format,
        color_meta,
        has_lut3d
    };
    if (!jctx) {
        state_ = qv::ui::MetadataLoadState::Unavailable;
        return;
    }

    active_cancel_ = std::move(cancel_token);
    state_ = qv::ui::MetadataLoadState::Pending;

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::ThumbnailAndIo;
    job.generation_id = generation_;
    job.priority = 10;
    job.requires_disk_io = true;
    job.run_fn = &ViewerMetadataBridge::RunProbeJob;
    job.cleanup_fn = &ViewerMetadataBridge::CleanupProbeJob;
    job.ctx = jctx;

    if (!scheduler->Submit(job)) {
        state_ = qv::ui::MetadataLoadState::Unavailable;
        active_cancel_.reset();
    }
}

bool ViewerMetadataBridge::OnMetadataReadyMessage(uint64_t generation) noexcept {
    std::lock_guard<std::mutex> lk(result_mtx_);
    if (!has_pending_result_) return false;
    if (pending_gen_ != generation_ || generation != generation_) {
        if (pending_gen_ < generation_) {
            has_pending_result_ = false;
        }
        return false;
    }
    if (pending_path_utf8_ != active_path_utf8_) {
        has_pending_result_ = false;
        return false;
    }
    cached_meta_ = std::move(pending_meta_);
    state_ = pending_state_;
    has_pending_result_ = false;
    return true;
}

void ViewerMetadataBridge::ApplyToInfoPanelData(std::string_view active_path_utf8,
                                                qv::ui::InfoPanelData& out_data) const noexcept {
    if (active_path_utf8.empty() || active_path_utf8 != active_path_utf8_) {
        out_data.metadata_state = qv::ui::MetadataLoadState::Idle;
        ApplyExifToInfoPanelData(qv::codecs::ExifData{}, out_data);
        out_data.gps_utf8.clear();
        out_data.gps_copy_utf8.clear();
        out_data.rating_stars = 0u;
        return;
    }

    out_data.metadata_state = state_;
    if (state_ == qv::ui::MetadataLoadState::Ready) {
        ApplyExifToInfoPanelData(cached_meta_.exif, out_data);
        out_data.gps_utf8 = cached_meta_.gps_formatted_utf8;
        if (cached_meta_.exif.has_gps) {
            char gbuf[64]{};
            std::snprintf(gbuf, sizeof(gbuf), "%.6f, %.6f",
                          cached_meta_.exif.gps_latitude, cached_meta_.exif.gps_longitude);
            out_data.gps_copy_utf8 = gbuf;
        } else {
            out_data.gps_copy_utf8.clear();
        }
        out_data.rating_stars = cached_meta_.rating_stars;
    } else {
        ApplyExifToInfoPanelData(qv::codecs::ExifData{}, out_data);
        out_data.gps_utf8.clear();
        out_data.gps_copy_utf8.clear();
        out_data.rating_stars = 0u;
    }
}

void ViewerMetadataBridge::RunProbeJob(void* raw_ctx, const bool* lane_cancel_flag) noexcept {
    auto* c = static_cast<JobContext*>(raw_ctx);
    if (!c || !c->owner || !c->platform) return;

    auto is_cancelled = [&]() noexcept -> bool {
        if (!c->alive || !c->alive->load(std::memory_order_acquire)) return true;
        if (c->cancel_token && c->cancel_token->load(std::memory_order_acquire)) return true;
        if (lane_cancel_flag && *lane_cancel_flag) return true;
        return false;
    };

    if (is_cancelled()) return;

    qv::codecs::ImageMetadata probed{};
    qv::ui::MetadataLoadState next_state = qv::ui::MetadataLoadState::Unavailable;

    if (c->platform->IsCloudPlaceholder(c->path_utf8)) {
        next_state = qv::ui::MetadataLoadState::SkippedCloud;
    } else {
        auto src = c->platform->OpenByteSource(c->path_utf8, false);
        if (is_cancelled()) return;
        if (src && src->Size() >= 8u) {
            qv::codecs::MetadataProbeOptions opts{};
            opts.loader_name = c->loader_name;
            opts.file_path_utf8 = c->path_utf8;
            opts.pixel_format = c->pixel_format;
            opts.color_meta = c->color_meta;
            opts.has_lut3d = c->has_lut3d;
            opts.cancel_flag = lane_cancel_flag;
            opts.want_exif = true;

            qv::codecs::MetadataProbeStatus probe_status = qv::codecs::MetadataProbeStatus::Ok;
            probed = qv::codecs::ProbeImageMetadata(
                *src, qv::codecs::FormatKind::Unknown, opts, &probe_status);
            if (is_cancelled() || probe_status == qv::codecs::MetadataProbeStatus::Cancelled) {
                return;
            }
            if (probe_status == qv::codecs::MetadataProbeStatus::Ok ||
                probe_status == qv::codecs::MetadataProbeStatus::Partial ||
                probed.exif.valid) {
                next_state = qv::ui::MetadataLoadState::Ready;
            } else {
                next_state = qv::ui::MetadataLoadState::Unavailable;
            }
        }
    }

    if (is_cancelled()) return;

    {
        std::lock_guard<std::mutex> lk(c->owner->result_mtx_);
        if (!c->alive || !c->alive->load(std::memory_order_acquire)) return;
        if (c->cancel_token && c->cancel_token->load(std::memory_order_acquire)) return;
        c->owner->pending_gen_ = c->generation;
        c->owner->pending_path_utf8_ = c->path_utf8;
        c->owner->pending_meta_ = std::move(probed);
        c->owner->pending_state_ = next_state;
        c->owner->has_pending_result_ = true;
    }

    if (c->window && c->alive && c->alive->load(std::memory_order_acquire)) {
        c->window->PostWindowAppMsg(kMsgMetadataReady, c->generation, 0);
    }
}

void ViewerMetadataBridge::CleanupProbeJob(void* raw_ctx) noexcept {
    delete static_cast<JobContext*>(raw_ctx);
}

} // namespace qv::app
