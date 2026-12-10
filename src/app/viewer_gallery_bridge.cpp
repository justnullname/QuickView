#include "viewer_gallery_bridge.h"
#include "viewer_color_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_session.h"
#include "viewer_toolbar_commands.h"
#include "viewer_ui_bridge.h"
#include "qv_core/str_util.h"
#include <windows.h>
#ifdef MOD_ALT
#undef MOD_ALT
#endif
#ifdef MOD_SHIFT
#undef MOD_SHIFT
#endif
#ifdef MOD_WIN
#undef MOD_WIN
#endif
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::app {

namespace {

bool EnvIsOne(const wchar_t* name) noexcept {
    wchar_t buf[16]{};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 16);
    return n == 1 && buf[0] == L'1';
}

const char* PixelFormatLabel(qv::core::PixelFormat fmt) noexcept {
    switch (fmt) {
        case qv::core::PixelFormat::BGRA8:      return "8-bit BGRA";
        case qv::core::PixelFormat::BGRX8:      return "8-bit BGRX";
        case qv::core::PixelFormat::RGBA8:      return "8-bit RGBA";
        case qv::core::PixelFormat::RGBA16U:    return "16-bit RGBA";
        case qv::core::PixelFormat::RGBA16F:    return "16-bit FP16 HDR";
        case qv::core::PixelFormat::RGBA32F:    return "32-bit FP32 HDR";
        case qv::core::PixelFormat::GRAY8:      return "8-bit Gray";
        case qv::core::PixelFormat::NV12:       return "8-bit YUV NV12";
        case qv::core::PixelFormat::P010:       return "10-bit YUV P010";
        case qv::core::PixelFormat::YUV420P8:   return "8-bit YUV 4:2:0";
        case qv::core::PixelFormat::YUV444P8:   return "8-bit YUV 4:4:4";
        case qv::core::PixelFormat::YUV444P10:  return "10-bit YUV 4:4:4";
        default:                                return "Unknown";
    }
}

std::string UppercaseExt(std::string_view ext_lower) {
    std::string out;
    out.reserve(ext_lower.size());
    for (char c : ext_lower) {
        if (c == '.') continue;
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        out.push_back(c);
    }
    return out;
}

std::string FormatExposureLine(const qv::codecs::ExifData& ex) {
    std::string out;
    char buf[64]{};
    if (ex.focal_length > 0.1) {
        std::snprintf(buf, sizeof(buf), "%.0fmm", ex.focal_length);
        out += buf;
    }
    if (ex.f_number > 0.1) {
        if (!out.empty()) out += "  ";
        std::snprintf(buf, sizeof(buf), "f/%.1f", ex.f_number);
        out += buf;
    }
    if (ex.exposure_time > 0.0) {
        if (!out.empty()) out += "  ";
        if (ex.exposure_time < 0.5) {
            const double denom = std::round(1.0 / ex.exposure_time);
            std::snprintf(buf, sizeof(buf), "1/%.0fs", std::max(1.0, denom));
        } else {
            std::snprintf(buf, sizeof(buf), "%.2fs", ex.exposure_time);
        }
        out += buf;
    }
    if (ex.iso_speed > 0u) {
        if (!out.empty()) out += "  ";
        std::snprintf(buf, sizeof(buf), "ISO %u", static_cast<unsigned>(ex.iso_speed));
        out += buf;
    }
    return out;
}

} // namespace

ViewerGalleryBridge::ViewerGalleryBridge()
    : alive_(std::make_shared<std::atomic<bool>>(true)) {
    env_m3b2_all_open_ = EnvIsOne(L"QV7_M3B2_ALL_OPEN");
}

ViewerGalleryBridge::~ViewerGalleryBridge() {
    if (alive_) alive_->store(false, std::memory_order_release);
}

void ViewerGalleryBridge::ReleaseGpuResources(qv::rhi::IRhiDevice* rhi) noexcept {
    if (alive_) alive_->store(false, std::memory_order_release);
    if (rhi) {
        if (hist_gpu_tex_ != qv::rhi::kInvalidTexture) {
            rhi->ReleaseTexture(hist_gpu_tex_);
            hist_gpu_tex_ = qv::rhi::kInvalidTexture;
        }
        info_data_.hist_tex = qv::rhi::kInvalidTexture;
        for (auto& e : thumb_cache_) {
            if (e.tex != qv::rhi::kInvalidTexture) {
                rhi->ReleaseTexture(e.tex);
                e.tex = qv::rhi::kInvalidTexture;
            }
        }
    }
    thumb_cache_.clear();
    std::lock_guard<std::mutex> lk(thumb_mtx_);
    pending_uploads_.clear();
    in_flight_.clear();
}

void ViewerGalleryBridge::OnImageActivated(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                           std::string_view loader_name) noexcept {
    if (!loader_name.empty()) active_codec_name_.assign(loader_name);
    hist_cached_tex_ = qv::rhi::kInvalidTexture;
    hist_cached_valid_ = false;
    info_data_.has_histogram = false;
    (void)session;
    (void)ui_bridge;
}

bool ViewerGalleryBridge::CopyUtf8ToClipboard(std::string_view text_utf8) noexcept {
    if (text_utf8.empty()) return false;
    const std::u16string u16 = qv::pal::Utf8ToUtf16(text_utf8);
    if (u16.empty()) return false;
    if (!::OpenClipboard(nullptr)) return false;
    ::EmptyClipboard();
    const size_t bytes = (u16.size() + 1u) * sizeof(wchar_t);
    HGLOBAL hmem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (hmem) {
        if (void* dst = ::GlobalLock(hmem)) {
            std::memcpy(dst, u16.data(), u16.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(dst)[u16.size()] = L'\0';
            ::GlobalUnlock(hmem);
            ok = (::SetClipboardData(CF_UNICODETEXT, hmem) != nullptr);
        }
        if (!ok) ::GlobalFree(hmem);
    }
    ::CloseClipboard();
    return ok;
}

bool ViewerGalleryBridge::HandleKeyDown(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                        const qv::core::InputEvent& ev, uint64_t now_ms) noexcept {
    if (ev.type != qv::core::InputEventType::KeyDown) return false;
    const bool ctrl = (ev.mods & qv::core::MOD_CTRL) != 0;
    const bool alt = (ev.mods & qv::core::MOD_ALT) != 0;
    const bool shift = (ev.mods & qv::core::MOD_SHIFT) != 0;
    auto& root = ui_bridge.Root();

    // First route navigation keys to Gallery / Filmstrip when open
    if (root.Gallery().IsVisible() && !ctrl && !alt &&
        (ev.vk_code == VK_ESCAPE || ev.vk_code == VK_RETURN ||
         ev.vk_code == VK_LEFT || ev.vk_code == VK_RIGHT ||
         ev.vk_code == VK_UP || ev.vk_code == VK_DOWN)) {
        const auto panels = PreparePanelsContext(session, ui_bridge, false);
        uint32_t cw = 0, ch = 0;
        const float dpi = session.window_ ? session.window_->DpiScale() : 1.0f;
        if (session.window_) session.window_->GetClientSizePx(cw, ch);
        const auto out = root.HandleKeyDown(
            ev.vk_code, now_ms, static_cast<float>(cw), static_cast<float>(ch), dpi,
            &panels, session.input_arbiter_.get());
        ApplyUiOutcome(session, ui_bridge, out, now_ms);
        if (out.consumed) return true;
    }

    if (ev.is_auto_repeat || ctrl || alt) return false;

    if (ev.vk_code == VK_TAB && !shift) {
        const bool was_open = root.Info().IsOpen();
        root.Info().ToggleCompact();
        if (was_open && !root.Info().IsOpen()) {
            root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
        }
        ViewerToolbarCommands::RedrawAfterViewMutate(session);
        return true;
    }
    if (ev.vk_code == 'I' && !shift) {
        ToggleInfoCommand(session, ui_bridge);
        return true;
    }
    if (ev.vk_code == 'M' && !shift) {
        ToggleMinimapCommand(session, ui_bridge);
        return true;
    }
    if (ev.vk_code == 'T') {
        if (shift) {
            if (session.navigator_ && session.navigator_->IsSeedOnly()) {
                (void)session.navigator_->HydrateDirectory();
            }
            const bool was_open = root.Gallery().IsVisible();
            const int32_t idx = session.navigator_ ? static_cast<int32_t>(session.navigator_->CurrentIndex()) : 0;
            root.Gallery().ToggleFilmstrip(idx, now_ms);
            if (was_open && !root.Gallery().IsVisible()) {
                root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
            }
            SyncPinnedFilmstripCanvasShift(session, ui_bridge);
            ViewerToolbarCommands::RedrawAfterViewMutate(session);
        } else {
            ToggleGalleryCommand(session, ui_bridge);
        }
        return true;
    }
    return false;
}

void ViewerGalleryBridge::ToggleGalleryCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    const uint64_t now_ms = qv::pal::SteadyClockMs();
    auto& root = ui_bridge.Root();
    if (session.navigator_ && session.navigator_->IsSeedOnly()) {
        (void)session.navigator_->HydrateDirectory();
    }
    const bool was_open = root.Gallery().IsVisible();
    const int32_t idx = session.navigator_ ? static_cast<int32_t>(session.navigator_->CurrentIndex()) : 0;
    root.Gallery().ToggleFullGrid(idx, now_ms);
    if (was_open && !root.Gallery().IsVisible()) {
        root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
    }
    SyncPinnedFilmstripCanvasShift(session, ui_bridge);
    ViewerToolbarCommands::RedrawAfterViewMutate(session);
}

void ViewerGalleryBridge::ToggleInfoCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    const uint64_t now_ms = qv::pal::SteadyClockMs();
    auto& root = ui_bridge.Root();
    const bool was_open = root.Info().IsOpen();
    root.Info().ToggleFull();
    if (was_open && !root.Info().IsOpen()) {
        root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
    }
    ViewerToolbarCommands::RedrawAfterViewMutate(session);
}

void ViewerGalleryBridge::ToggleMinimapCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    const uint64_t now_ms = qv::pal::SteadyClockMs();
    auto& root = ui_bridge.Root();
    UpdateMinimapInput(session);
    const float dpi = session.window_ ? session.window_->DpiScale() : 1.0f;
    const bool cur_vis = root.Minimap().IsVisible(minimap_in_, dpi);
    root.Minimap().Toggle(cur_vis);
    if (cur_vis) {
        root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
    }
    ui_bridge.ShowTransientOsd(cur_vis ? "Minimap: Hidden" : "Minimap: Auto/Show", now_ms);
    ViewerToolbarCommands::RedrawAfterViewMutate(session);
}

void ViewerGalleryBridge::ApplyUiOutcome(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                         const qv::ui::UiPointerOutcome& out, uint64_t now_ms) noexcept {
    if (out.pan_changed) {
        session.view_.pan_x = out.new_pan_x_px;
        session.view_.pan_y = out.new_pan_y_px;
        ViewerToolbarCommands::RedrawAfterViewMutate(session);
    }
    if (!out.copy_text_utf8.empty()) {
        if (CopyUtf8ToClipboard(out.copy_text_utf8)) {
            ui_bridge.ShowTransientOsd(
                out.copy_osd_utf8.empty() ? "Copied" : std::string_view(out.copy_osd_utf8), now_ms);
        }
    }
    if (out.gallery_open_index >= 0 && session.navigator_) {
        const size_t target = static_cast<size_t>(out.gallery_open_index);
        if (target < session.navigator_->Count() && session.navigator_->JumpToIndex(target)) {
            if (const auto* item = session.navigator_->CurrentItem()) {
                session.SubmitActiveDecode(session.navigator_->CurrentIndex(), item->full_path_utf8, true);
            }
        }
    }
    SyncPinnedFilmstripCanvasShift(session, ui_bridge);
}

bool ViewerGalleryBridge::HasPendingUploads() const noexcept {
    std::lock_guard<std::mutex> lk(thumb_mtx_);
    return !pending_uploads_.empty();
}

bool ViewerGalleryBridge::HasActiveThumbWork() const noexcept {
    std::lock_guard<std::mutex> lk(thumb_mtx_);
    return !pending_uploads_.empty() || !in_flight_.empty();
}

qv::ui::UiPanelsContext ViewerGalleryBridge::PreparePanelsContext(
    ViewerSession& session, ViewerUiBridge& ui_bridge, bool allow_gpu_work) noexcept {
    bound_session_ = &session;
    if (env_m3b2_all_open_ && !applied_demo_init_ && session.img_logical_w_ > 0u) {
        applied_demo_init_ = true;
        const uint64_t now_ms = qv::pal::SteadyClockMs();
        ui_bridge.Root().Info().SetMode(qv::ui::InfoPanelMode::Full);
        ui_bridge.Root().Minimap().SetOverride(qv::ui::MinimapOverride::Show);
        if (session.navigator_ && session.navigator_->IsSeedOnly()) {
            (void)session.navigator_->HydrateDirectory();
        }
        const int32_t cur_idx = session.navigator_ ? static_cast<int32_t>(session.navigator_->CurrentIndex()) : 0;
        ui_bridge.Root().Gallery().SetPinned(true);
        ui_bridge.Root().Gallery().Open(qv::ui::GalleryMode::Filmstrip, cur_idx, now_ms);
        const float min_ov_w = (static_cast<float>(session.client_w_) * 1.6f) / static_cast<float>(session.img_logical_w_);
        const float min_ov_h = (static_cast<float>(session.client_h_) * 1.6f) / static_cast<float>(std::max(1u, session.img_logical_h_));
        session.view_.scale = std::max({2.0f, min_ov_w, min_ov_h});
    }
    if (allow_gpu_work && session.services_.rhi) {
        (void)PumpPendingThumbUploads(session.services_.rhi.get(), ui_bridge);
    }
    SyncPinnedFilmstripCanvasShift(session, ui_bridge);
    UpdateInfoPanelData(session, ui_bridge, allow_gpu_work);
    UpdateMinimapInput(session);
    SyncGalleryItems(session);

    qv::ui::UiPanelsContext ctx{};
    ctx.info = &info_data_;
    ctx.minimap = &minimap_in_;
    ctx.gallery = &gallery_src_;
    return ctx;
}

void ViewerGalleryBridge::SyncPinnedFilmstripCanvasShift(ViewerSession& session,
                                                         ViewerUiBridge& ui_bridge) noexcept {
    if (!session.window_) return;
    uint32_t cw = 0, ch = 0;
    session.window_->GetClientSizePx(cw, ch);
    const float dpi = session.window_->DpiScale();
    const auto vd = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    const float inset = ui_bridge.Root().Gallery().PinnedTopInsetPx(
        static_cast<float>(cw), static_cast<float>(ch), dpi, vd.width, vd.height);
    const float delta = inset - last_pinned_inset_px_;
    if (std::fabs(delta) > 0.5f) {
        last_pinned_inset_px_ = inset;
        session.view_.pan_y += delta * 0.5f;
    }
}

void ViewerGalleryBridge::ParseExifHeaderCached(ViewerSession& session, std::string_view path_utf8,
                                                bool is_cloud_placeholder) noexcept {
    if (exif_cached_path_ == path_utf8) return;
    exif_cached_path_.assign(path_utf8);
    exif_cached_ = qv::codecs::ExifData{};
    if (path_utf8.empty() || is_cloud_placeholder || !session.services_.platform) return;
    if (session.services_.platform->IsCloudPlaceholder(path_utf8)) return;

    auto src = session.services_.platform->OpenByteSource(path_utf8, false);
    if (!src || src->Size() < 16u) return;
    const size_t read_len = static_cast<size_t>(std::min<uint64_t>(src->Size(), 65536u));
    std::vector<uint8_t> hdr(read_len);
    const size_t got = src->ReadAt(0, hdr);
    if (got >= 16u) {
        (void)qv::codecs::ParseExifFromJpeg(std::span<const uint8_t>(hdr.data(), got), exif_cached_);
    }
}

void ViewerGalleryBridge::UpdateInfoPanelData(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                              bool allow_gpu_analysis) noexcept {
    if (!ui_bridge.Root().Info().IsOpen()) return;

    const qv::core::NavItem* cur = session.navigator_ ? session.navigator_->CurrentItem() : nullptr;
    info_data_.file_name_utf8 = cur ? cur->name_utf8 : std::string();
    info_data_.full_path_utf8 = cur ? cur->full_path_utf8 : std::string();
    if (session.navigator_ && session.navigator_->Count() > 0u) {
        info_data_.queue_index = static_cast<uint32_t>(std::max<int64_t>(0, session.navigator_->CurrentIndex()) + 1);
        info_data_.queue_total = static_cast<uint32_t>(session.navigator_->Count());
    } else {
        info_data_.queue_index = 0;
        info_data_.queue_total = 0;
    }
    const auto vd = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    info_data_.image_width = vd.width;
    info_data_.image_height = vd.height;
    info_data_.zoom_scale = session.view_.scale;
    info_data_.file_size_bytes = cur ? cur->size_bytes : 0u;

    ParseExifHeaderCached(session, info_data_.full_path_utf8, cur ? cur->is_cloud_placeholder : false);
    if (exif_cached_.valid) {
        if (!exif_cached_.model.empty()) {
            if (!exif_cached_.make.empty() &&
                exif_cached_.model.find(exif_cached_.make) == std::string::npos) {
                info_data_.camera_utf8 = exif_cached_.make + " " + exif_cached_.model;
            } else {
                info_data_.camera_utf8 = exif_cached_.model;
            }
        } else {
            info_data_.camera_utf8.clear();
        }
        info_data_.exposure_utf8 = FormatExposureLine(exif_cached_);
        info_data_.date_taken_utf8 = exif_cached_.date_time_original;
    } else {
        info_data_.camera_utf8.clear();
        info_data_.exposure_utf8.clear();
        info_data_.date_taken_utf8.clear();
    }

    if (session.color_bridge_) {
        info_data_.color_profile_utf8 = session.color_bridge_->HasLut3D()
                                            ? "Managed [ICC]"
                                            : "sRGB (Untagged)";
        char hbuf[64]{};
        if (session.color_bridge_->IsHdrOutputActive()) {
            std::snprintf(hbuf, sizeof(hbuf), "HDR scRGB (%.0f nits)",
                          static_cast<double>(session.color_bridge_->EffectivePeakNits()));
        } else {
            std::snprintf(hbuf, sizeof(hbuf), "SDR OKLab (%.0f nits)",
                          static_cast<double>(session.color_bridge_->EffectivePeakNits()));
        }
        info_data_.hdr_summary_utf8 = hbuf;
    } else {
        info_data_.color_profile_utf8 = "sRGB (Untagged)";
        info_data_.hdr_summary_utf8 = "SDR";
    }

    info_data_.format_details_utf8 = active_codec_name_ + "  " + PixelFormatLabel(session.img_pix_fmt_);

    // On-demand 256-bin GPU histogram ONLY when Full panel is expanded and canvas texture changed
    if (allow_gpu_analysis && ui_bridge.Root().Info().IsFull() &&
        session.primary_tex_ != qv::rhi::kInvalidTexture && session.services_.rhi) {
        if (!hist_cached_valid_ || hist_cached_tex_ != session.primary_tex_) {
            const auto res = session.services_.rhi->RunImageAnalysis(
                session.primary_tex_, qv::rhi::kInvalidTexture, false);
            if (res.succeeded) {
                std::memcpy(info_data_.hist_r, res.hist_r, sizeof(info_data_.hist_r));
                std::memcpy(info_data_.hist_g, res.hist_g, sizeof(info_data_.hist_g));
                std::memcpy(info_data_.hist_b, res.hist_b, sizeof(info_data_.hist_b));
                info_data_.has_histogram = true;
                info_data_.hist_map_range = (session.color_bridge_ && session.color_bridge_->IsHdrOutputActive())
                                                ? std::max(1.0f, session.color_bridge_->EffectivePeakNits() / 80.0f)
                                                : 1.0f;
                UploadHistogramTexture(session.services_.rhi.get(), ui_bridge.Palette().is_dark);
                hist_cached_tex_ = session.primary_tex_;
                hist_cached_valid_ = true;
            }
        }
    }
}

void ViewerGalleryBridge::UpdateMinimapInput(ViewerSession& session) noexcept {
    const auto vd = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    minimap_in_.primary_tex = session.primary_tex_;
    minimap_in_.oriented_w = vd.width;
    minimap_in_.oriented_h = vd.height;
    const auto eff = qv::core::ComputeVisualTransform(session.view_.transform);
    minimap_in_.ortho_rot_flip = qv::rhi::PackOrthoRotFlipD4(eff.total_rot_steps, eff.phys_flip_h);
    minimap_in_.zoom_scale = session.view_.scale;
    minimap_in_.pan_x_px = session.view_.pan_x;
    minimap_in_.pan_y_px = session.view_.pan_y;
    minimap_in_.viewport_w_px = static_cast<float>(session.client_w_);
    minimap_in_.viewport_h_px = static_cast<float>(session.client_h_);
    minimap_in_.auto_enabled = true;
    minimap_in_.suppressed_by_overlay = false;
}

void ViewerGalleryBridge::SyncGalleryItems(ViewerSession& session) noexcept {
    gallery_src_.lookup_thumb = &ViewerGalleryBridge::LookupThumbThunk;
    gallery_src_.notify_visible_range = &ViewerGalleryBridge::NotifyVisibleRangeThunk;
    gallery_src_.user_ctx = this;
    const auto vd = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    gallery_src_.main_img_oriented_w = vd.width;
    gallery_src_.main_img_oriented_h = vd.height;
    gallery_src_.always_show_filmstrip = env_m3b2_all_open_;

    if (!session.navigator_) {
        gallery_items_.clear();
        gallery_src_.items = {};
        gallery_src_.active_nav_index = -1;
        return;
    }

    gallery_src_.active_nav_index = static_cast<int32_t>(session.navigator_->CurrentIndex());
    const auto nav_items = session.navigator_->Items();
    const std::string_view first_path = nav_items.empty() ? std::string_view() : std::string_view(nav_items[0].full_path_utf8);
    if (nav_items.size() != gallery_synced_count_ || first_path != gallery_synced_first_path_) {
        gallery_synced_count_ = nav_items.size();
        gallery_synced_first_path_.assign(first_path);
        gallery_ext_storage_.clear();
        gallery_ext_storage_.reserve(nav_items.size());
        gallery_items_.clear();
        gallery_items_.reserve(nav_items.size());
        for (const auto& it : nav_items) {
            gallery_ext_storage_.push_back(UppercaseExt(it.ext_lower));
        }
        for (size_t i = 0; i < nav_items.size(); ++i) {
            qv::ui::GalleryItemView gv{};
            gv.name_utf8 = nav_items[i].name_utf8;
            gv.ext_upper = gallery_ext_storage_[i];
            gv.size_bytes = nav_items[i].size_bytes;
            gv.is_cloud_placeholder = nav_items[i].is_cloud_placeholder;
            gallery_items_.push_back(gv);
        }
    }
    gallery_src_.items = gallery_items_;
}

qv::ui::GalleryThumbInfo ViewerGalleryBridge::LookupThumbThunk(void* ctx, size_t item_index,
                                                               uint32_t desired_tier_px) {
    return ctx ? static_cast<ViewerGalleryBridge*>(ctx)->LookupThumb(item_index, desired_tier_px)
               : qv::ui::GalleryThumbInfo{};
}

void ViewerGalleryBridge::NotifyVisibleRangeThunk(void* ctx, size_t first_idx, size_t last_idx,
                                                  size_t center_idx, uint32_t desired_tier_px) {
    if (ctx) {
        static_cast<ViewerGalleryBridge*>(ctx)->RequestVisibleThumbs(first_idx, last_idx, center_idx, desired_tier_px);
    }
}

} // namespace qv::app
