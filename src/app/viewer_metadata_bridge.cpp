#include "viewer_metadata_bridge.h"
#include "viewer_color_bridge.h"
#include "viewer_info_meta.h"
#include "viewer_session.h"
#include <cstdio>
#include <new>
#include <utility>

namespace qv::app {

ViewerMetadataBridge::ViewerMetadataBridge()
    : shared_(std::make_shared<SharedState>()) {}

ViewerMetadataBridge::~ViewerMetadataBridge() {
    if (active_cancel_) {
        active_cancel_->store(true, std::memory_order_release);
    }
    if (shared_) {
        std::lock_guard<std::mutex> lk(shared_->result_mtx);
        shared_->alive.store(false, std::memory_order_release);
        shared_->window = nullptr;
    }
}

void ViewerMetadataBridge::DetachWindow() noexcept {
    if (shared_) {
        std::lock_guard<std::mutex> lk(shared_->result_mtx);
        shared_->window = nullptr;
    }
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
    cached_plugin_rows_.clear();

    if (shared_) {
        std::lock_guard<std::mutex> lk(shared_->result_mtx);
        shared_->has_pending_result = false;
        shared_->pending_gen = 0u;
        shared_->pending_path_utf8.clear();
        shared_->pending_meta = qv::codecs::ImageMetadata{};
        shared_->pending_plugin_rows.clear();
        shared_->pending_state = qv::ui::MetadataLoadState::Idle;
    }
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
        is_cloud_placeholder,
        session.services_.plugin_host.get());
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
                                                       bool is_cloud_placeholder,
                                                       qv::core::IPluginHost* plugin_host) noexcept {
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
    if (state_ == qv::ui::MetadataLoadState::Pending && shared_) {
        std::lock_guard<std::mutex> lk(shared_->result_mtx);
        if (shared_->has_pending_result &&
            shared_->pending_gen == generation_ &&
            shared_->pending_path_utf8 == active_path_utf8_) {
            cached_meta_ = std::move(shared_->pending_meta);
            cached_plugin_rows_ = std::move(shared_->pending_plugin_rows);
            state_ = shared_->pending_state;
            shared_->has_pending_result = false;
            return;
        }
        if (!shared_->in_flight || shared_->in_flight_gen != generation_) {
            // Prior job was cancelled/dropped externally (e.g. CancelLane on ThumbnailAndIo); resubmit cleanly.
            state_ = qv::ui::MetadataLoadState::Idle;
        }
    }
    if (state_ != qv::ui::MetadataLoadState::Idle) {
        return; // Already Pending, Ready, SkippedCloud, or Unavailable for this image.
    }
    if (is_cloud_placeholder) {
        state_ = qv::ui::MetadataLoadState::SkippedCloud;
        return;
    }
    if (!platform || !scheduler || !shared_) {
        state_ = qv::ui::MetadataLoadState::Unavailable;
        return;
    }

    auto cancel_token = std::make_shared<std::atomic<bool>>(false);
    auto* jctx = new (std::nothrow) JobContext{
        shared_,
        cancel_token,
        platform,
        plugin_host,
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

    {
        std::lock_guard<std::mutex> lk(shared_->result_mtx);
        shared_->window = window;
        shared_->in_flight = true;
        shared_->in_flight_gen = generation_;
    }

    active_cancel_ = std::move(cancel_token);
    state_ = qv::ui::MetadataLoadState::Pending;

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::ThumbnailAndIo;
    // generation_id = 0u: ThumbnailAndIo lane_gen_ is bumped independently by CancelLane()
    // on navigation/open; per-image staleness is enforced via cancel_token + generation_.
    job.generation_id = 0u;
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
    if (!shared_) return false;
    std::lock_guard<std::mutex> lk(shared_->result_mtx);
    if (!shared_->has_pending_result) return false;
    if (shared_->pending_gen != generation_ || generation != generation_) {
        if (shared_->pending_gen < generation_) {
            shared_->has_pending_result = false;
        }
        return false;
    }
    if (shared_->pending_path_utf8 != active_path_utf8_) {
        shared_->has_pending_result = false;
        return false;
    }
    cached_meta_ = std::move(shared_->pending_meta);
    cached_plugin_rows_ = std::move(shared_->pending_plugin_rows);
    state_ = shared_->pending_state;
    shared_->has_pending_result = false;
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
        out_data.has_gps = false;
        out_data.has_gps_alt = false;
        out_data.gps_lat = 0.0;
        out_data.gps_lon = 0.0;
        out_data.gps_alt_m = 0.0;
        out_data.plugin_info_rows.clear();
        return;
    }

    out_data.metadata_state = state_;
    if (state_ == qv::ui::MetadataLoadState::Ready) {
        ApplyExifToInfoPanelData(cached_meta_.exif, out_data);
        out_data.plugin_info_rows.clear();
        out_data.plugin_info_rows.reserve(cached_plugin_rows_.size());
        for (const auto& pr : cached_plugin_rows_) {
            out_data.plugin_info_rows.push_back({pr.key_utf8, pr.value_utf8, pr.copy_utf8});
        }
        out_data.gps_utf8 = cached_meta_.gps_formatted_utf8;
        out_data.has_gps = cached_meta_.exif.has_gps;
        out_data.has_gps_alt = cached_meta_.exif.has_gps_altitude;
        out_data.gps_lat = cached_meta_.exif.gps_latitude;
        out_data.gps_lon = cached_meta_.exif.gps_longitude;
        out_data.gps_alt_m = cached_meta_.exif.gps_altitude;
        if (cached_meta_.exif.has_gps) {
            char gbuf[64]{};
            std::snprintf(gbuf, sizeof(gbuf), "%.5f, %.5f",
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
        out_data.has_gps = false;
        out_data.has_gps_alt = false;
        out_data.gps_lat = 0.0;
        out_data.gps_lon = 0.0;
        out_data.gps_alt_m = 0.0;
        out_data.plugin_info_rows.clear();
    }
}

void ViewerMetadataBridge::RunProbeJob(void* raw_ctx, const bool* lane_cancel_flag) noexcept {
    auto* c = static_cast<JobContext*>(raw_ctx);
    if (!c || !c->shared || !c->platform) return;

    auto is_cancelled = [&]() noexcept -> bool {
        if (!c->shared->alive.load(std::memory_order_acquire)) return true;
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
            opts.cancel_atomic = c->cancel_token.get();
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

    std::vector<qv::core::PluginInfoRowCopy> plugin_rows;
    if (c->plugin_host && next_state != qv::ui::MetadataLoadState::SkippedCloud && !is_cancelled()) {
        const size_t slash = c->path_utf8.find_last_of("\\/");
        const size_t dot = c->path_utf8.find_last_of('.');
        const std::string_view ext = (dot == std::string::npos || (slash != std::string::npos && dot < slash))
                                         ? std::string_view{}
                                         : std::string_view(c->path_utf8).substr(dot);
        if (c->plugin_host->QueryPluginInfoRows(c->path_utf8, ext, c->cancel_token.get(), plugin_rows) &&
            next_state == qv::ui::MetadataLoadState::Unavailable) {
            next_state = qv::ui::MetadataLoadState::Ready;
        }
    }

    if (is_cancelled()) return;

    std::lock_guard<std::mutex> lk(c->shared->result_mtx);
    if (!c->shared->alive.load(std::memory_order_acquire)) return;
    if (c->cancel_token && c->cancel_token->load(std::memory_order_acquire)) return;
    c->shared->pending_gen = c->generation;
    c->shared->pending_path_utf8 = c->path_utf8;
    c->shared->pending_meta = std::move(probed);
    c->shared->pending_plugin_rows = std::move(plugin_rows);
    c->shared->pending_state = next_state;
    c->shared->has_pending_result = true;
    if (c->shared->window) {
        c->shared->window->PostWindowAppMsg(kMsgMetadataReady, c->generation, 0);
    }
}

void ViewerMetadataBridge::CleanupProbeJob(void* raw_ctx) noexcept {
    auto* c = static_cast<JobContext*>(raw_ctx);
    if (c && c->shared) {
        std::lock_guard<std::mutex> lk(c->shared->result_mtx);
        if (c->shared->in_flight_gen == c->generation) {
            c->shared->in_flight = false;
        }
    }
    delete c;
}

} // namespace qv::app
