#include "viewer_gallery_bridge.h"
#include "viewer_color_bridge.h"
#include "viewer_info_meta.h"
#include "qv_codecs/image_metadata.h"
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

uint64_t HashPath64Gallery(std::string_view path_utf8) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : path_utf8) {
        h ^= (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
        h *= 1099511628211ull;
    }
    return h;
}

bool EnvIsOne(const wchar_t* name) noexcept {
    wchar_t buf[16]{};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 16);
    return n == 1 && buf[0] == L'1';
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

} // namespace

ViewerGalleryBridge::ViewerGalleryBridge()
    : alive_(std::make_shared<std::atomic<bool>>(true)) {
    env_m3b2_all_open_ = EnvIsOne(L"QV7_M3B2_ALL_OPEN");
    local_utc_offset_min_ = qv::pal::QueryLocalUtcOffsetMinutes();
}

ViewerGalleryBridge::~ViewerGalleryBridge() {
    if (alive_) alive_->store(false, std::memory_order_release);
}

void ViewerGalleryBridge::ReleaseGpuResources(qv::rhi::IRhiDevice* rhi) noexcept {
    if (alive_) alive_->store(false, std::memory_order_release);
    if (rhi && hist_gpu_tex_ != qv::rhi::kInvalidTexture) {
        rhi->ReleaseTexture(hist_gpu_tex_);
        hist_gpu_tex_ = qv::rhi::kInvalidTexture;
    }
    info_data_.hist_tex = qv::rhi::kInvalidTexture;
    EvictAllThumbnails(rhi);
    std::lock_guard<std::mutex> lk(thumb_mtx_);
    in_flight_.clear();
}

void ViewerGalleryBridge::SyncGalleryVisibilityCache(ViewerSession& session,
                                                     ViewerUiBridge& ui_bridge) noexcept {
    const bool visible = ui_bridge.Root().Gallery().IsVisible();
    const bool want_ent = ui_bridge.Root().Gallery().IsFullGrid() &&
                          ui_bridge.Root().Gallery().ViewStyle() == qv::ui::GalleryViewStyle::Detail &&
                          (ui_bridge.Root().Gallery().Config().detail_columns_mask & 0x20u) != 0u;
    want_detail_entropy_.store(want_ent, std::memory_order_release);
    SyncFullGridWindowBounds(session, ui_bridge);
    if (!visible && (was_gallery_visible_ || !thumb_cache_.empty() || HasPendingUploads())) {
        EvictAllThumbnails(session.services_.rhi.get());
    }
    was_gallery_visible_ = visible;
}

void ViewerGalleryBridge::OnImageActivated(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                           std::string_view loader_name) noexcept {
    if (!loader_name.empty()) active_codec_name_.assign(loader_name);
    hist_cached_tex_ = qv::rhi::kInvalidTexture;
    hist_cached_valid_ = false;
    hist_cached_is_dark_ = ui_bridge.Palette().is_dark;
    sharp_cached_path_.clear();
    info_data_.has_histogram = false;
    info_data_.has_sharpness = false;
    info_data_.has_entropy = false;
    const qv::core::NavItem* cur = session.navigator_ ? session.navigator_->CurrentItem() : nullptr;
    metadata_bridge_.OnImageChanged(cur ? std::string_view(cur->full_path_utf8) : std::string_view{}, active_codec_name_);
    if (!env_m3b2_all_open_) {
        ui_bridge.Root().Minimap().ResetOverride();
    }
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
        const float dpi = ui_bridge.EffectiveUiScale();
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
        const bool was_open = root.Info().IsOpen();
        root.Info().ToggleFull();
        if (was_open && !root.Info().IsOpen()) {
            root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
        }
        ViewerToolbarCommands::RedrawAfterViewMutate(session);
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
                if (auto* cfg = ui_bridge.ActiveConfig(); cfg && cfg->show_filmstrip) {
                    session.services_.config_store.Mutate(qv::core::kDomGallery, [](qv::core::AppConfig& c) {
                        c.show_filmstrip = false;
                    });
                }
            }
            SyncGalleryVisibilityCache(session, ui_bridge);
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
    SyncGalleryVisibilityCache(session, ui_bridge);
    SyncPinnedFilmstripCanvasShift(session, ui_bridge);
    ViewerToolbarCommands::RedrawAfterViewMutate(session);
}

void ViewerGalleryBridge::ToggleInfoCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    const uint64_t now_ms = qv::pal::SteadyClockMs();
    auto& root = ui_bridge.Root();
    const bool was_open = root.Info().IsOpen();
    if (!was_open) {
        const auto* cfg = ui_bridge.ActiveConfig();
        const bool default_full = cfg && (cfg->toolbar_info_default == 1);
        root.Info().SetMode(default_full ? qv::ui::InfoPanelMode::Full : qv::ui::InfoPanelMode::Compact);
    } else {
        root.Info().ToggleFull();
    }
    if (was_open && !root.Info().IsOpen()) {
        root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
    }
    ViewerToolbarCommands::RedrawAfterViewMutate(session);
}

void ViewerGalleryBridge::ToggleMinimapCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    const uint64_t now_ms = qv::pal::SteadyClockMs();
    auto& root = ui_bridge.Root();
    UpdateMinimapInput(session);
    const float dpi = ui_bridge.EffectiveUiScale();
    const bool cur_vis = root.Minimap().IsVisible(minimap_in_, dpi);
    root.Minimap().Toggle(cur_vis);
    const bool next_vis = root.Minimap().IsVisible(minimap_in_, dpi);
    if (cur_vis && !next_vis) {
        root.NotifyOverlayClosed(now_ms, session.input_arbiter_.get());
    }
    const auto lang = ui_bridge.ActiveLanguage();
    std::string msg(qv::ui::GetString(lang, qv::ui::StringId::Settings_Label_ShowNavigator));
    msg += ": ";
    msg += qv::ui::GetString(lang, next_vis ? qv::ui::StringId::Settings_Option_On
                                            : qv::ui::StringId::Settings_Option_Off);
    ui_bridge.ShowTransientOsd(msg, now_ms);
    ViewerToolbarCommands::RedrawAfterViewMutate(session);
}

void ViewerGalleryBridge::ApplyUiOutcome(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                         const qv::ui::UiPointerOutcome& out, uint64_t now_ms) noexcept {
    ui_bridge.FlushPanelWritebacks(&out);
    if (out.pan_changed) {
        session.view_.pan_x = out.new_pan_x_px;
        session.view_.pan_y = out.new_pan_y_px;
        ViewerToolbarCommands::RedrawAfterViewMutate(session);
    }
    if (!out.copy_text_utf8.empty()) {
        if (CopyUtf8ToClipboard(out.copy_text_utf8)) {
            const auto fallback = qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_Copied);
            ui_bridge.ShowTransientOsd(
                out.copy_osd_utf8.empty() ? fallback : std::string_view(out.copy_osd_utf8), now_ms);
        }
    }
    if (!out.open_url_utf8.empty()) {
        (void)qv::pal::OpenExternalUrlUtf8(out.open_url_utf8);
    }
    if (out.win_ctrl_action != qv::ui::WindowControlButton::None) {
        ui_bridge.HandleWindowControlAction(out.win_ctrl_action);
        return;
    }
    SyncGalleryVisibilityCache(session, ui_bridge);
    if (out.gallery_open_index >= 0) {
        (void)session.JumpToIndexAndDecode(static_cast<size_t>(out.gallery_open_index));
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
    SyncGalleryVisibilityCache(session, ui_bridge);
    // Refresh gallery_items_ when Gallery is visible or during pointer interaction (!allow_gpu_work)
    // so directory hydration never rebuilds the vector on clean-canvas render frames.
    if (!allow_gpu_work || ui_bridge.Root().Gallery().IsVisible() ||
        ui_bridge.Root().Gallery().IsTopHotspotVisualVisible()) {
        SyncGalleryItems(session, ui_bridge);
    }
    if (allow_gpu_work && session.services_.rhi && ui_bridge.Root().Gallery().IsVisible()) {
        (void)PumpPendingThumbUploads(session.services_.rhi.get(), ui_bridge);
    }
    SyncPinnedFilmstripCanvasShift(session, ui_bridge);
    UpdateInfoPanelData(session, ui_bridge, allow_gpu_work);
    UpdateMinimapInput(session);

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
    const float dpi = ui_bridge.EffectiveUiScale();
    const auto vd = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    const float inset = ui_bridge.Root().Gallery().PinnedTopInsetPx(
        static_cast<float>(cw), static_cast<float>(ch), dpi, vd.width, vd.height);
    const float delta = inset - last_pinned_inset_px_;
    if (std::fabs(delta) > 0.5f) {
        last_pinned_inset_px_ = inset;
        session.view_.pan_y += delta * 0.5f;
        session.InvalidateSvgRoi();
        session.window_->Invalidate();
    }
}

void ViewerGalleryBridge::ParseExifHeaderCached(ViewerSession& session, std::string_view path_utf8,
                                                bool is_full_mode, bool is_cloud_placeholder) noexcept {
    metadata_bridge_.OnImageChanged(path_utf8, active_codec_name_);
    metadata_bridge_.EnsureRequested(session, is_full_mode, is_cloud_placeholder);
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

    const bool is_full_mode = ui_bridge.Root().Info().IsFull();
    ParseExifHeaderCached(session, info_data_.full_path_utf8, is_full_mode, cur ? cur->is_cloud_placeholder : false);
    metadata_bridge_.ApplyToInfoPanelData(info_data_.full_path_utf8, info_data_);

    const bool has_ready_meta = (info_data_.metadata_state == qv::ui::MetadataLoadState::Ready);
    const auto& ready_meta = metadata_bridge_.CachedMetadata();
    const uint16_t exif_cs = has_ready_meta ? ready_meta.exif.color_space : 0u;
    if (session.media_bridge_ && session.media_bridge_->IsAnimationActive() &&
        session.media_bridge_->AnimFrameCount() > 1u) {
        info_data_.is_animated = true;
        info_data_.anim_frame_delay_ms = session.media_bridge_->AnimFrameDelayMs();
        info_data_.anim_disposal = session.media_bridge_->AnimFrameDisposal();
        info_data_.page_index = session.media_bridge_->AnimFrameIndex() + 1u;
        info_data_.page_total = session.media_bridge_->AnimFrameCount();
    } else if (has_ready_meta && ready_meta.page_total > 1u) {
        info_data_.is_animated = false;
        info_data_.anim_frame_delay_ms = 0u;
        info_data_.anim_disposal = 0u;
        info_data_.page_index = ready_meta.page_index + 1u;
        info_data_.page_total = ready_meta.page_total;
    } else {
        info_data_.is_animated = false;
        info_data_.anim_frame_delay_ms = 0u;
        info_data_.anim_disposal = 0u;
        info_data_.page_index = 1u;
        info_data_.page_total = 1u;
    }

    info_data_.format_details_utf8 = (has_ready_meta && !ready_meta.format_details_utf8.empty())
                                         ? ready_meta.format_details_utf8
                                         : BuildFormatDetailsUtf8({}, active_codec_name_,
                                                                  info_data_.full_path_utf8, session.img_pix_fmt_);

    if (session.color_bridge_) {
        const auto& cm = session.color_bridge_->FrameColorMeta();
        info_data_.color_profile_utf8 = BuildColorProfileUtf8(
            session.color_bridge_->FrameIccBytes(), cm, exif_cs,
            session.color_bridge_->HasLut3D());
    } else {
        info_data_.color_profile_utf8 = BuildColorProfileUtf8(
            {}, qv::core::ColorMeta{}, exif_cs, false);
    }
    PopulateHdrProInfo(session.color_bridge_.get(), has_ready_meta ? &ready_meta : nullptr,
                       session.img_pix_fmt_, ui_bridge.ActiveConfig(), info_data_);

    if (sharp_cached_path_ != info_data_.full_path_utf8 && !info_data_.full_path_utf8.empty()) {
        sharp_cached_path_ = info_data_.full_path_utf8;
        double sharp_val = 0.0;
        bool sharp_ok = false;
        if (session.boot_full_frame_.IsValid()) {
            sharp_ok = ComputeSampledLaplacianSharpness(session.boot_full_frame_, sharp_val);
        } else if (session.frame_cache_) {
            if (const auto cached = session.frame_cache_->Find(HashPath64Gallery(info_data_.full_path_utf8))) {
                sharp_ok = ComputeSampledLaplacianSharpness(*cached, sharp_val);
            }
        }
        info_data_.has_sharpness = sharp_ok;
        info_data_.sharpness = sharp_val;
    }

    // On-demand 256-bin GPU histogram ONLY when Full panel is expanded and canvas texture changed
    if (allow_gpu_analysis && ui_bridge.Root().Info().IsFull() &&
        session.primary_tex_ != qv::rhi::kInvalidTexture && session.services_.rhi) {
        const bool is_dark = ui_bridge.Palette().is_dark;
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
                UploadHistogramTexture(session.services_.rhi.get(), is_dark);
                hist_cached_tex_ = session.primary_tex_;
                hist_cached_valid_ = true;
                hist_cached_is_dark_ = is_dark;
                if (res.total_pixels > 0u) {
                    info_data_.entropy = ComputeShannonEntropyFromLumaHist(res.hist_luma, res.total_pixels);
                    info_data_.has_entropy = true;
                } else if (session.shannon_entropy_ > 0.0f) {
                    info_data_.entropy = static_cast<double>(session.shannon_entropy_);
                    info_data_.has_entropy = true;
                } else {
                    info_data_.entropy = 0.0;
                    info_data_.has_entropy = false;
                }
            }
        } else if (hist_cached_is_dark_ != is_dark) {
            UploadHistogramTexture(session.services_.rhi.get(), is_dark);
            hist_cached_is_dark_ = is_dark;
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
    const auto* cfg = session.ui_bridge_ ? session.ui_bridge_->ActiveConfig() : nullptr;
    minimap_in_.pan_step_normal = cfg ? cfg->pan_step_normal : 20.0f;
    minimap_in_.invert_wheel = cfg ? cfg->invert_wheel : false;
    float top_inset = 0.0f;
    if (session.ui_bridge_ && session.ui_bridge_->Root().Gallery().IsFilmstrip()) {
        top_inset = session.ui_bridge_->Root().Gallery().FilmstripHeightPx(
            minimap_in_.viewport_w_px, minimap_in_.viewport_h_px,
            session.ui_bridge_->EffectiveUiScale(), vd.width, vd.height);
    }
    minimap_in_.top_inset_px = top_inset;
    minimap_in_.auto_enabled = true;
    minimap_in_.suppressed_by_overlay = false;
}

void ViewerGalleryBridge::SyncGalleryItems(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    gallery_src_.lookup_thumb = &ViewerGalleryBridge::LookupThumbThunk;
    gallery_src_.notify_visible_range = &ViewerGalleryBridge::NotifyVisibleRangeThunk;
    gallery_src_.user_ctx = this;
    const auto vd = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    gallery_src_.main_img_oriented_w = vd.width;
    gallery_src_.main_img_oriented_h = vd.height;
    const auto* cfg = ui_bridge.ActiveConfig();
    gallery_src_.always_show_filmstrip = env_m3b2_all_open_ || (cfg && cfg->show_filmstrip);
    gallery_src_.local_utc_offset_minutes = local_utc_offset_min_;

    if (!session.navigator_) {
        gallery_items_.clear();
        gallery_ext_storage_.clear();
        gallery_synced_gen_ = ~uint64_t{0};
        gallery_src_.items = {};
        gallery_src_.active_nav_index = -1;
        return;
    }

    gallery_src_.active_nav_index = static_cast<int32_t>(session.navigator_->CurrentIndex());
    const uint64_t nav_gen = session.navigator_->Generation();
    if (nav_gen != gallery_synced_gen_) {
        gallery_synced_gen_ = nav_gen;
        EvictAllThumbnails(session.services_.rhi.get());
        const auto nav_items = session.navigator_->Items();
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
            gv.full_path_utf8 = nav_items[i].full_path_utf8;
            gv.format_utf8 = gallery_ext_storage_[i];
            gv.size_bytes = nav_items[i].size_bytes;
            gv.mtime_100ns = static_cast<int64_t>(nav_items[i].mtime_100ns);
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
