#include "viewer_session.h"
#include "viewer_gallery_bridge.h"
#include "viewer_plugin_bridge.h"
#include "qv_codecs/exif_parser.h"
#include "qv_core/str_util.h"
#include <windows.h>
#include <algorithm>
#include <cmath>

namespace qv::app {

namespace {

uint64_t HashPath64(std::string_view path_utf8) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : path_utf8) {
        h ^= (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
        h *= 1099511628211ull;
    }
    return h;
}

std::string_view ExtractFileNameView(std::string_view p) noexcept {
    const size_t pos = p.find_last_of("\\/");
    return (pos == std::string_view::npos) ? p : p.substr(pos + 1);
}

std::string_view ExtractParentDirView(std::string_view p) noexcept {
    const size_t pos = p.find_last_of("\\/");
    return (pos == std::string_view::npos) ? std::string_view{} : p.substr(0, pos);
}

} // namespace

ViewerSession::ViewerSession(AppServices& services)
    : services_(services),
      cmd_bus_(qv::core::CreateCommandBus()),
      input_arbiter_(qv::core::CreateInputArbiter()),
      navigator_(qv::core::CreateFileNavigator(services.file_system.get())),
      frame_cache_(qv::core::CreateCpuFrameCache(services.governor.get())),
      color_bridge_(std::make_unique<ViewerColorBridge>()),
      titan_bridge_(std::make_unique<ViewerTitanBridge>(services.governor.get())),
      media_bridge_(std::make_unique<ViewerMediaBridge>()),
      ui_bridge_(std::make_unique<ViewerUiBridge>()) {
    window_locked_ = !services_.config_store.Config().auto_fit_window;
    RegisterBuiltInCommands();
}

bool ViewerSession::CreateAndBoot(const qv::pal::WindowCreateDesc& wdesc,
                                  std::string_view initial_path_utf8,
                                  std::shared_ptr<BootFrameSlot> boot_slot) {
    qv::pal::WindowCallbacks cb{};
    BindWindowCallbacks(cb);
    if (ui_bridge_) ui_bridge_->WrapWindowCallbacks(cb);
    window_ = qv::pal::CreateWin32Window(wdesc, cb);
    if (!window_) return false;
    native_hwnd_ = window_->NativeHandle();
    alive_ = true;
    if (ui_bridge_) {
        UiTelemetryProviders tp{&services_, window_.get(), color_bridge_.get(), titan_bridge_.get(), media_bridge_.get(),
                                [](void* c) { static_cast<ViewerSession*>(c)->RenderCanvasGpu(false); }, this};
        ui_bridge_->AttachProviders(tp);
    }
    window_->GetClientSizePx(client_w_, client_h_);
    boot_slot_ = std::move(boot_slot);

    if (!initial_path_utf8.empty()) {
        if (services_.file_system->IsDirectory(initial_path_utf8)) {
            navigator_->OpenDirectory(initial_path_utf8);
            if (const auto* item = navigator_->CurrentItem()) {
                SubmitActiveDecode(navigator_->CurrentIndex(), item->full_path_utf8, false);
            }
        } else {
            navigator_->SeedSingleFile(initial_path_utf8);
        }
    }

    // Bind window to boot_slot and immediately check if Lane 0 already finished (audit 01#1)!
    if (boot_slot_) {
        boot_slot_->bound_window.store(window_.get(), std::memory_order_release);
        if (boot_slot_->completed.load(std::memory_order_acquire)) {
            ConsumeBootFrame0IfReady();
        } else if (services_.bench.mode != BenchMode::FirstFrame) {
            window_->SetTimerMs(kTimerFrame0Fallback, 1500u);
        }
    } else {
        PresentFallbackBackgroundIfNeeded();
    }

    return true;
}

void ViewerSession::ConsumeBootFrame0IfReady() {
    if (!boot_slot_ || !window_) return;
    if (!boot_slot_->completed.load(std::memory_order_acquire)) return;

    window_->KillTimerId(kTimerFrame0Fallback);

    qv::core::PixelFrame decoded;
    std::string loader;
    std::string path;
    bool ok = false, was_downsampled = false, ram_guard_skipped = false, wv_deferred = false;
    uint32_t def_w = 0, def_h = 0;
    PluginDecodeMeta boot_pmeta{};
    uint64_t t_io0 = 0, t_io1 = 0, t_pr0 = 0, t_pr1 = 0, t_ds = 0, t_de = 0;
    {
        std::lock_guard<std::mutex> lk(boot_slot_->mtx);
        decoded = std::move(boot_slot_->frame);
        loader = std::move(boot_slot_->loader_name);
        path = std::move(boot_slot_->path_utf8);
        boot_pmeta = std::move(boot_slot_->plugin_meta);
        ok = boot_slot_->succeeded;
        was_downsampled = boot_slot_->was_downsampled;
        ram_guard_skipped = boot_slot_->ram_guard_skipped;
        wv_deferred = boot_slot_->is_webview_deferred;
        def_w = boot_slot_->deferred_w; def_h = boot_slot_->deferred_h;
        t_io0 = boot_slot_->t_io_open_start_qpc; t_io1 = boot_slot_->t_io_open_end_qpc;
        t_pr0 = boot_slot_->t_probe_start_qpc; t_pr1 = boot_slot_->t_probe_end_qpc;
        t_ds = boot_slot_->t_dec_start_qpc; t_de = boot_slot_->t_dec_end_qpc;
    }
    boot_slot_->bound_window.store(nullptr, std::memory_order_release);
    boot_slot_.reset();

    // Late arrival after 1500ms fallback background was already presented (e.g. 51MP HEIF):
    // apply the decoded frame directly instead of dropping it!
    if (frame0_presented_) {
        if (ok && decoded.IsValid()) {
            const bool adapt = !window_locked_ && !window_->IsFullscreen() && !window_->IsMaximized();
            if (ApplyFrameToViewAndPresent(decoded, path, adapt)) ActivateMediaForPath(path, decoded);
            else if (media_bridge_) media_bridge_->ClearSuppressNextActivation();
            if (!services_.rhi->IsGpuReady()) {
                boot_full_frame_ = std::move(decoded);
            } else if (decoded.total_cpu_bytes <= 8u * 1024u * 1024u) {
                (void)frame_cache_->Insert(navigator_->CurrentIndex(), HashPath64(path), std::move(decoded));
            }
            if (hydrated_) ScheduleNeighborsPrefetch(+1);
        }
        return;
    }

    auto& bench = services_.bench;
    if (bench.mode == BenchMode::FirstFrame) {
        bench.t_io_open_start_qpc = t_io0;
        bench.t_io_open_end_qpc = t_io1;
        bench.t_probe_start_qpc = t_pr0;
        bench.t_probe_end_qpc = t_pr1;
        bench.t_decode_start_qpc = t_ds;
        bench.t_decode_end_qpc = t_de;
        bench.loader_name_utf8 = loader;
    }

    const auto& cfg = services_.config_store.Config();
    qv::rhi::Frame0BlitDesc f0{};
    f0.native_hwnd = window_->NativeHandle();
    f0.bg_mode = static_cast<qv::rhi::CanvasBgMode>(cfg.bg_mode);
    f0.bg_rgba8 = cfg.bg_color_rgba8;

    uint64_t src_pixels = 0;
    if (ok && decoded.IsValid()) {
        if (ui_bridge_ && !loader.empty()) ui_bridge_->OnActiveCodecChanged(loader);
        const uint32_t logical_src_w = decoded.source_width ? decoded.source_width : decoded.width;
        const uint32_t logical_src_h = decoded.source_height ? decoded.source_height : decoded.height;
        src_pixels = static_cast<uint64_t>(logical_src_w) * logical_src_h;
        img_raw_w_ = decoded.width;
        img_raw_h_ = decoded.height;
        img_logical_w_ = logical_src_w;
        img_logical_h_ = logical_src_h;
        img_pix_fmt_ = decoded.format;
        img_yuv_mat_ = decoded.color.yuv_matrix;
        img_yuv_full_ = decoded.color.yuv_full_range;
        color_bridge_->BindFrameColor(decoded, decoded.gain_map != nullptr);
        if (bench.mode == BenchMode::FirstFrame) {
            bench.color_scan_ms = color_bridge_->LastColorScanMs();
        }
        view_.transform.exif_orientation = decoded.exif_orientation;

        const auto vis_dim = qv::core::ComputeVisualDimensions(
            logical_src_w, logical_src_h, view_.transform);
        const float fit = qv::core::ComputeFitScale(
            static_cast<float>(vis_dim.width), static_cast<float>(vis_dim.height),
            static_cast<float>(client_w_), static_cast<float>(client_h_));
        const float init_scale = std::min(1.0f, fit);
        view_.scale = init_scale;
        view_.pan_x = 0.0f;
        view_.pan_y = 0.0f;

        const auto org = qv::core::ComputeSnappedRenderOrigin(
            static_cast<float>(vis_dim.width), static_cast<float>(vis_dim.height),
            init_scale, static_cast<float>(client_w_), static_cast<float>(client_h_),
            0.0f, 0.0f, true);

        if (decoded.format == qv::core::PixelFormat::BGRA8 || decoded.format == qv::core::PixelFormat::BGRX8) {
            f0.bgra_pixels = decoded.planes[0].ptr; f0.img_w = decoded.width; f0.img_h = decoded.height;
            f0.stride = decoded.planes[0].stride; f0.exif_orientation = decoded.exif_orientation;
            f0.has_alpha = decoded.color.has_alpha;
            f0.use_nearest = (img_logical_w_ <= 256u && img_logical_h_ <= 256u) || (init_scale >= 3.0f);
            f0.dst_rect[0] = org.x; f0.dst_rect[1] = org.y;
            f0.dst_rect[2] = static_cast<float>(vis_dim.width) * init_scale;
            f0.dst_rect[3] = static_cast<float>(vis_dim.height) * init_scale;
        }

        if (bench.mode == BenchMode::FirstFrame) {
            bench.img_width = logical_src_w;
            bench.img_height = logical_src_h;
        }

        boot_full_frame_ = std::move(decoded);
    } else if (wv_deferred) {
        img_logical_w_ = def_w; img_logical_h_ = def_h; img_raw_w_ = 0; img_raw_h_ = 0;
        const float fit = qv::core::ComputeFitScale(
            static_cast<float>(std::max(1u, def_w)), static_cast<float>(std::max(1u, def_h)),
            static_cast<float>(client_w_), static_cast<float>(client_h_));
        view_.scale = std::min(1.0f, fit); view_.pan_x = 0.0f; view_.pan_y = 0.0f;
    }

    (void)services_.rhi->PresentFrame0Gdi(f0);
    window_->ShowAndPresentInitial(true); // ShowWindow + UpdateWindow -> synchronous WM_PAINT BitBlt!
    frame0_presented_ = true;

    if (bench.mode == BenchMode::FirstFrame && !bench.frame0_recorded) {
        bench.t_commit_qpc = QueryQpcNow();
        qv::pal::DwmFlushSync();
        bench.t_present_qpc = QueryQpcNow();
        bench.t_frame0_present_qpc = bench.t_present_qpc;
        bench.frame0_private_ws_bytes = SampleProcessMemory().private_ws_bytes;
        bench.frame0_recorded = true;
        if (!ok) {
            WriteFirstFrameBenchJson(bench, ram_guard_skipped ? "ram_guard_skipped" : "error",
                                     services_.scheduler.get());
            window_->Close();
            return;
        }
    }

    if (ok && boot_pmeta.ok && ui_bridge_ && ui_bridge_->PluginBridge()) {
        ui_bridge_->PluginBridge()->BookMode().OnDocumentActivated(
            path, boot_pmeta.plugin_id, boot_pmeta.role, boot_pmeta.caps,
            boot_pmeta.page_index, boot_pmeta.page_count, img_logical_w_, img_logical_h_);
    }
    if (ok && img_logical_w_ > 0) RefreshWindowTitle();
    else if (!path.empty()) window_->SetTitle(ExtractFileNameView(path));

    window_->PostWindowAppMsg(kMsgDeferredHydrate, 0, 0);

    if (was_downsampled && !path.empty() && bench.mode != BenchMode::FirstFrame &&
        src_pixels <= 100'000'000ull) {
        SubmitActiveDecode(navigator_->CurrentIndex(), path, true);
    }

    if (services_.rhi->IsGpuReady()) {
        OnGpuReadyForTakeover();
    }
}

void ViewerSession::PresentFallbackBackgroundIfNeeded() {
    if (!window_ || frame0_presented_) return;
    const auto& cfg = services_.config_store.Config();
    qv::rhi::Frame0BlitDesc f0{};
    f0.native_hwnd = window_->NativeHandle();
    f0.bg_mode = static_cast<qv::rhi::CanvasBgMode>(cfg.bg_mode);
    f0.bg_rgba8 = cfg.bg_color_rgba8;
    (void)services_.rhi->PresentFrame0Gdi(f0);
    window_->ShowAndPresentInitial(true);
    frame0_presented_ = true;
    window_->PostWindowAppMsg(kMsgDeferredHydrate, 0, 0);
}

void ViewerSession::OnGpuReadyForTakeover() {
    if (!window_ || !services_.rhi->IsGpuReady()) return;
    void* hwnd = window_->NativeHandle();
    if (services_.rhi->IsTakeoverCommitted(hwnd)) return;

    auto& bench = services_.bench;
    if (bench.mode == BenchMode::FirstFrame && !bench.frame0_recorded) return;
    if (!frame0_presented_) PresentFallbackBackgroundIfNeeded();

    if (boot_full_frame_.IsValid()) {
        if (primary_tex_ != qv::rhi::kInvalidTexture) services_.rhi->ReleaseTexture(primary_tex_);
        const uint64_t t_up0 = QueryQpcNow();
        primary_tex_ = services_.rhi->UploadPixelFrame(boot_full_frame_, false);
        const uint64_t t_up1 = QueryQpcNow();
        if (bench.mode == BenchMode::FirstFrame) {
            bench.t_gpu_upload_start_qpc = t_up0;
            bench.t_gpu_upload_end_qpc = t_up1;
        }
        if (const auto* cur = navigator_->CurrentItem()) {
            if (services_.plugin_host) titan_bridge_->SetPluginContext(services_.plugin_host.get(), &services_.config_store);
            titan_bridge_->BindImage(cur->full_path_utf8, qv::codecs::FormatKind::Unknown,
                                     img_logical_w_, img_logical_h_, img_raw_w_, img_raw_h_, services_.rhi.get());
            if (bench.mode == BenchMode::FirstFrame) {
                bench.is_titan = titan_bridge_->IsActive();
            }
            if (boot_full_frame_.total_cpu_bytes <= 8u * 1024u * 1024u) {
                frame_cache_->SetCurrentIndex(navigator_->CurrentIndex());
                (void)frame_cache_->Insert(navigator_->CurrentIndex(), HashPath64(cur->full_path_utf8), std::move(boot_full_frame_));
            }
        }
        boot_full_frame_.Release();
    }

    if (ui_bridge_) ui_bridge_->OnGpuReady();
    RenderCanvasGpu(false);
    (void)services_.rhi->CommitAtomicTakeover(hwnd);
    if (color_bridge_ && client_w_ > 0 && client_h_ > 0 &&
        color_bridge_->IsHdrOutputActive() != services_.rhi->IsSwapChainHdrScRgb(hwnd)) {
        services_.rhi->ResizeWindow(hwnd, client_w_, client_h_, color_bridge_->IsHdrOutputActive());
        RenderCanvasGpu(false);
    }
    if (services_.bench.mode == BenchMode::None &&
        (primary_tex_ != qv::rhi::kInvalidTexture || (img_logical_w_ > 0u && img_raw_w_ == 0u))) {
        if (const auto* cur = navigator_->CurrentItem()) {
            qv::core::PixelFrame d{};
            d.width = img_raw_w_; d.height = img_raw_h_;
            d.source_width = img_logical_w_; d.source_height = img_logical_h_;
            ActivateMediaForPath(cur->full_path_utf8, d);
        }
    }

    if (bench.mode == BenchMode::FirstFrame && !bench.first_frame_done) {
        qv::pal::DwmFlushSync();
        bench.t_gpu_takeover_qpc = QueryQpcNow();
        if (color_bridge_) {
            bench.lut_bake_ms = color_bridge_->LastLutBakeMs();
        }
        bench.first_frame_done = true;
        WriteFirstFrameBenchJson(bench, (img_raw_w_ > 0) ? "ok" : "error", services_.scheduler.get());
        window_->Close();
        return;
    }

    if (bench.mode == BenchMode::Flip && !bench.flip_ready_for_settle) {
        if (navigator_->IsSeedOnly()) {
            (void)navigator_->HydrateDirectory();
        }
        frame_cache_->SetCurrentIndex(navigator_->CurrentIndex());
        ScheduleNeighborsPrefetch(+1);
        bench.flip_ready_for_settle = true;
        window_->SetTimerMs(kTimerBenchSettle, 250u);
        return;
    }

    if (hydrated_) {
        ScheduleNeighborsPrefetch(+1);
    }
}

void ViewerSession::RunDeferredHydration() {
    if (!window_ || hydrated_) return;
    hydrated_ = true;

    // Kick off async MINIMUM_POWER GPU initialization AFTER Frame 0 is unveiled and committed,
    // ensuring zero d3d11.dll/UMD LdrpLoaderLock contention on the Frame 0 critical path.
    (void)services_.rhi->BeginAsyncInit(window_->NativeHandle(), true);

    const bool is_bench = (services_.bench.mode != BenchMode::None);
    window_->ApplyPostFrame0Hydration(/*enable_drag_drop=*/!is_bench);
    if (ui_bridge_) ui_bridge_->OnPostFrame0Hydrated();

    if (services_.bench.mode == BenchMode::FirstFrame) return;
    if (navigator_->IsSeedOnly()) {
        (void)navigator_->HydrateDirectory(); frame_cache_->SetCurrentIndex(navigator_->CurrentIndex());
    }
    if (!is_bench) {
        if (const auto* cur = navigator_->CurrentItem()) {
            const std::string_view dir = ExtractParentDirView(cur->full_path_utf8);
            if (!dir.empty()) {
                dir_watcher_ = qv::pal::CreateWin32FileWatcher();
                (void)dir_watcher_->WatchDirectory(dir, [](void* ctx) {
                    auto* self = static_cast<ViewerSession*>(ctx);
                    if (self->window_) self->window_->PostWindowAppMsg(kMsgDirChanged, 0, 0);
                }, this);
            }
        }
    }

    if (window_ && services_.rhi->IsTakeoverCommitted(window_->NativeHandle())) {
        ScheduleNeighborsPrefetch(+1);
    }
}

void ViewerSession::OpenPathInSession(std::string_view path_utf8, bool bring_to_front) {
    if (path_utf8.empty() || !window_) return;
    TeardownActiveMediaAndJobs();
    if (ui_bridge_ && ui_bridge_->Root().Gallery().IsFullGrid()) {
        ui_bridge_->Root().Gallery().Close(false);
        if (auto* gb = ui_bridge_->GalleryBridge()) gb->SyncGalleryVisibilityCache(*this, *ui_bridge_);
    }
    view_.scale = 1.0f; view_.pan_x = 0.0f; view_.pan_y = 0.0f;
    view_.transform = qv::core::TransformState{}; qv::core::CancelSmoothZoom(view_);
    if (services_.file_system->IsDirectory(path_utf8)) { (void)navigator_->OpenDirectory(path_utf8); }
    else { (void)navigator_->SeedSingleFile(path_utf8); (void)navigator_->HydrateDirectory(); }
    RebindDirectoryWatcherForDrop(path_utf8);
    if (bring_to_front) ::SetForegroundWindow(static_cast<HWND>(window_->NativeHandle()));
    if (const auto* cur = navigator_->CurrentItem()) {
        frame_cache_->SetCurrentIndex(navigator_->CurrentIndex());
        SubmitActiveDecode(navigator_->CurrentIndex(), cur->full_path_utf8,
                           services_.rhi && services_.rhi->IsTakeoverCommitted(window_->NativeHandle()));
    } else {
        ResetCanvasForEmptyFolder();
    }
}

bool ViewerSession::JumpToIndexAndDecode(size_t target_index) {
    if (!window_ || !navigator_) return false;
    if (!navigator_->IsSeedOnly() && target_index >= navigator_->Count()) return false;
    TeardownActiveMediaAndJobs();
    if (!navigator_->JumpToIndex(target_index)) return false;
    const int64_t idx = navigator_->CurrentIndex(); const auto* item = navigator_->CurrentItem();
    if (!item) return false;
    frame_cache_->SetCurrentIndex(idx); (void)frame_cache_->EvictFarFrom(idx, 1);
    if (const auto cached = frame_cache_->Find(HashPath64(item->full_path_utf8))) {
        const bool adapt = !window_locked_ && !window_->IsFullscreen() && !window_->IsMaximized();
        if (ApplyFrameToViewAndPresent(*cached, item->full_path_utf8, adapt)) ActivateMediaForPath(item->full_path_utf8, *cached);
        else if (media_bridge_) media_bridge_->ClearSuppressNextActivation();
        if (services_.scheduler) ScheduleNeighborsPrefetch(+1);
        return true;
    }
    SubmitActiveDecode(idx, item->full_path_utf8,
                       services_.rhi && services_.rhi->IsTakeoverCommitted(window_->NativeHandle()));
    return true;
}

bool ViewerSession::NavigateStep(int32_t delta) {
    if (delta == 0 || !window_) return false;
    if (ui_bridge_ && ui_bridge_->PluginBridge() && ui_bridge_->PluginBridge()->BookMode().TryStepPage(*this, *ui_bridge_, delta)) return true;
    TeardownActiveMediaAndJobs();
    if (!((delta > 0) ? navigator_->Next() : navigator_->Prev())) return false;
    const int64_t idx = navigator_->CurrentIndex(); const auto* item = navigator_->CurrentItem();
    if (!item) return false;
    frame_cache_->SetCurrentIndex(idx); (void)frame_cache_->EvictFarFrom(idx, 1);
    if (const auto cached = frame_cache_->Find(HashPath64(item->full_path_utf8))) {
        const bool adapt = !window_locked_ && !window_->IsFullscreen() && !window_->IsMaximized();
        if (ApplyFrameToViewAndPresent(*cached, item->full_path_utf8, adapt)) ActivateMediaForPath(item->full_path_utf8, *cached);
        else if (media_bridge_) media_bridge_->ClearSuppressNextActivation();
        if (services_.bench.mode == BenchMode::Flip && services_.bench.flip_step_in_flight) CompleteBenchFlipStep(false);
        else ScheduleNeighborsPrefetch(delta);
        return true;
    }
    const uint64_t now = qv::pal::SteadyClockMs();
    if (services_.bench.mode == BenchMode::None && (now - last_nav_tick_ms_) < 75u) {
        last_nav_tick_ms_ = now; pending_coalesce_delta_ = (delta > 0) ? 1 : -1;
        services_.scheduler->CancelLane(qv::core::JobLane::InteractiveDecode);
        window_->SetTitle(ExtractFileNameView(item->full_path_utf8)); window_->SetTimerMs(kTimerRapidFlip, 75u);
        return true;
    }
    last_nav_tick_ms_ = now;
    SubmitActiveDecode(idx, item->full_path_utf8,
                       services_.rhi && services_.rhi->IsTakeoverCommitted(window_->NativeHandle()));
    return true;
}

bool ViewerSession::ApplyFrameToViewAndPresent(const qv::core::PixelFrame& frame,
                                               std::string_view path_utf8,
                                               bool adapt_window) {
    if (!window_ || !frame.IsValid()) {
        if (media_bridge_) media_bridge_->SuppressNextActivationOnce();
        return false;
    }

    void* hwnd = window_->NativeHandle();
    const bool gpu_ready = services_.rhi && services_.rhi->IsGpuReady();
    if (gpu_ready && !TrySwapPrimaryTexture(frame)) {
        if (media_bridge_) media_bridge_->SuppressNextActivationOnce();
        return false;
    }
    if (media_bridge_) media_bridge_->ClearSuppressNextActivation();

    img_logical_w_ = frame.source_width ? frame.source_width : frame.width;
    img_logical_h_ = frame.source_height ? frame.source_height : frame.height;
    img_raw_w_ = frame.width;
    img_raw_h_ = frame.height;
    img_pix_fmt_ = frame.format;
    img_yuv_mat_ = frame.color.yuv_matrix;
    img_yuv_full_ = frame.color.yuv_full_range;
    color_bridge_->BindFrameColor(frame, frame.gain_map != nullptr);
    titan_bridge_->BindImage(path_utf8, qv::codecs::FormatKind::Unknown,
                             img_logical_w_, img_logical_h_, img_raw_w_, img_raw_h_, services_.rhi.get());
    view_.transform = qv::core::TransformState{};
    view_.transform.exif_orientation = frame.exif_orientation;
    qv::core::CancelSmoothZoom(view_);

    const auto vis = qv::core::ComputeVisualDimensions(img_logical_w_, img_logical_h_, view_.transform);
    InvalidateSvgRoi();

    bool did_resize = false;
    if (adapt_window && !window_->IsMinimized()) {
        int32_t wrect[4]{}, work[4]{};
        window_->GetWindowRectPx(wrect); window_->GetMonitorWorkAreaPx(work);
        qv::core::ViewportConstraints vc{};
        vc.viewport_w = static_cast<float>(client_w_); vc.viewport_h = static_cast<float>(client_h_);
        vc.work_area = {static_cast<float>(work[0]), static_cast<float>(work[1]),
                        static_cast<float>(work[2]), static_cast<float>(work[3])};
        vc.ui_scale = ui_bridge_ ? ui_bridge_->EffectiveUiScale() : window_->DpiScale();
        vc.min_window_w = 200.0f * vc.ui_scale; vc.min_window_h = 150.0f * vc.ui_scale;
        vc.window_locked = false;
        const qv::core::RectF cur_r{static_cast<float>(wrect[0]), static_cast<float>(wrect[1]),
                                    static_cast<float>(wrect[2]), static_cast<float>(wrect[3])};
        const auto adapted = qv::core::ComputeAdaptedWindowRect(
            static_cast<float>(vis.width), static_cast<float>(vis.height), cur_r, vc);
        if (adapted.should_resize) {
            in_programmatic_resize_ = true;
            window_->SetWindowRectPx(static_cast<int32_t>(std::lround(adapted.window_rect.x)),
                                     static_cast<int32_t>(std::lround(adapted.window_rect.y)),
                                     static_cast<int32_t>(std::lround(adapted.window_rect.width)),
                                     static_cast<int32_t>(std::lround(adapted.window_rect.height)), false);
            in_programmatic_resize_ = false;
            window_->GetClientSizePx(client_w_, client_h_);
            did_resize = true;
        }
    }

    const float fit = qv::core::ComputeFitScale(static_cast<float>(vis.width), static_cast<float>(vis.height),
                                                static_cast<float>(client_w_), static_cast<float>(client_h_));
    view_.scale = std::min(1.0f, fit); view_.pan_x = 0.0f; view_.pan_y = 0.0f;
    RefreshWindowTitle();

    if (gpu_ready) {
        if (did_resize && client_w_ > 0 && client_h_ > 0 && services_.rhi->IsTakeoverCommitted(hwnd)) {
            services_.rhi->ResizeWindow(hwnd, client_w_, client_h_, services_.rhi->IsSwapChainHdrScRgb(hwnd));
        }
        if (primary_tex_ != qv::rhi::kInvalidTexture) {
            RenderCanvasGpu(false);
            if (!services_.rhi->IsTakeoverCommitted(hwnd)) (void)services_.rhi->CommitAtomicTakeover(hwnd);
        }
    } else if (frame.format == qv::core::PixelFormat::BGRA8) {
        const auto& cfg = services_.config_store.Config();
        qv::rhi::Frame0BlitDesc f0{hwnd, frame.planes[0].ptr, frame.width, frame.height,
                                   frame.planes[0].stride, frame.exif_orientation, frame.color.has_alpha,
                                   false, static_cast<qv::rhi::CanvasBgMode>(cfg.bg_mode), {}, cfg.bg_color_rgba8};
        (void)services_.rhi->PresentFrame0Gdi(f0);
    }
    return true;
}

void ViewerSession::RefreshWindowTitle() noexcept {
    if (!window_) return;
    const auto* item = navigator_ ? navigator_->CurrentItem() : nullptr;
    window_->SetTitle(item ? ExtractFileNameView(item->full_path_utf8) : std::string_view("QuickView"));
    if (titan_bridge_ && titan_bridge_->ConsumeUiStateDirty() &&
        services_.rhi && services_.rhi->IsGpuReady()) {
        RenderCanvasGpu(false);
    }
}

void ViewerSession::HandleDecodeFailure(const AsyncDecodeResult& res) {
    InvalidateSvgRoi();
    if (titan_bridge_) titan_bridge_->Clear(services_.rhi.get());
    if (media_bridge_) media_bridge_->StopAnimation();
    if (services_.rhi && window_) {
        if (primary_tex_ != qv::rhi::kInvalidTexture) {
            services_.rhi->ReleaseTexture(primary_tex_);
            primary_tex_ = qv::rhi::kInvalidTexture;
            primary_tex_vram_bytes_ = 0u;
        }
        if (media_bridge_ && media_bridge_->IsWebViewSvgActive()) services_.rhi->SetWebViewVisualTransform(window_->NativeHandle(), false, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0u);
    }
    img_logical_w_ = 0; img_logical_h_ = 0; img_raw_w_ = 0; img_raw_h_ = 0;
    if (window_) {
        window_->SetTitle(ExtractFileNameView(res.path_utf8));
    }
    if (res.ram_guard_skipped && ui_bridge_) {
        ui_bridge_->ShowTransientOsd("[Skipped: RAM Guard]", qv::pal::SteadyClockMs(), 2800u, -1.0f, true);
    }
    RenderCanvasGpu(false);
    if (services_.bench.mode == BenchMode::Flip && services_.bench.flip_step_in_flight) {
        CompleteBenchFlipStep(true);
    }
}

void ViewerSession::SyncWebViewVisualAtomic() noexcept {
    if (!window_ || !media_bridge_ || !services_.rhi || !services_.rhi->IsGpuReady()) return;
    const auto& cfg = services_.config_store.Config();
    uint32_t bg_c = cfg.bg_color_rgba8;
    if (overlay_transparent_) bg_c = 0x00000000u;
    else if (cfg.bg_mode == static_cast<uint32_t>(qv::rhi::CanvasBgMode::LightSolid)) bg_c = 0xFFF2F2F2u;
    else if (cfg.bg_mode == static_cast<uint32_t>(qv::rhi::CanvasBgMode::Checkerboard)) bg_c = 0xFF1E1E1Eu;
    media_bridge_->SyncWebViewVisual(window_->NativeHandle(), view_, client_w_, client_h_, bg_c, *services_.rhi);
}

bool ViewerSession::DirectoryHasOtherWebFiles(std::string_view current_path_utf8) const noexcept {
    if (!navigator_) return false;
    const size_t n = navigator_->Count();
    for (size_t i = 0; i < n; ++i) {
        const auto* it = navigator_->ItemAt(i);
        if (!it || it->full_path_utf8 == current_path_utf8) continue;
        const size_t dot = it->full_path_utf8.find_last_of('.');
        if (dot == std::string::npos) continue;
        const std::string_view ext(it->full_path_utf8.data() + dot, it->full_path_utf8.size() - dot);
        if (qv::core::EqualsIgnoreCaseAscii(ext, ".svg") || qv::core::EqualsIgnoreCaseAscii(ext, ".svgz")) {
            return true;
        }
    }
    return false;
}

} // namespace qv::app
