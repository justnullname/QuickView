#include "viewer_session.h"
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

std::string_view ExtractExtViewLocal(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/"), dot = p.find_last_of('.');
    return (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) ? std::string_view{} : p.substr(dot);
}

} // namespace

ViewerSession::ViewerSession(AppServices& services)
    : services_(services),
      cmd_bus_(qv::core::CreateCommandBus()),
      input_arbiter_(qv::core::CreateInputArbiter()),
      navigator_(qv::core::CreateFileNavigator(services.file_system.get())),
      frame_cache_(qv::core::CreateCpuFrameCache(services.governor.get())) {
    window_locked_ = !services_.config_store.Config().auto_fit_window;
    RegisterBuiltInCommands();
}

ViewerSession::~ViewerSession() {
    if (dir_watcher_) dir_watcher_->Stop();
    if (boot_slot_) boot_slot_->bound_window.store(nullptr, std::memory_order_release);
    if (primary_tex_ != qv::rhi::kInvalidTexture && services_.rhi) {
        services_.rhi->ReleaseTexture(primary_tex_);
        primary_tex_ = qv::rhi::kInvalidTexture;
    }
}

bool ViewerSession::CreateAndBoot(const qv::pal::WindowCreateDesc& wdesc,
                                  std::string_view initial_path_utf8,
                                  std::shared_ptr<BootFrameSlot> boot_slot) {
    qv::pal::WindowCallbacks cb{};
    BindWindowCallbacks(cb);
    window_ = qv::pal::CreateWin32Window(wdesc, cb);
    if (!window_) return false;
    alive_ = true;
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
        } else {
            window_->SetTimerMs(kTimerFrame0Fallback, 1500u);
        }
    } else {
        PresentFallbackBackgroundIfNeeded();
    }

    return true;
}

void ViewerSession::ConsumeBootFrame0IfReady() {
    if (!boot_slot_ || !window_ || frame0_presented_) return;
    if (!boot_slot_->completed.load(std::memory_order_acquire)) return;

    window_->KillTimerId(kTimerFrame0Fallback);

    qv::core::PixelFrame decoded;
    std::string loader;
    std::string path;
    bool ok = false;
    bool was_downsampled = false;
    uint64_t t_ds = 0, t_de = 0;
    {
        std::lock_guard<std::mutex> lk(boot_slot_->mtx);
        decoded = std::move(boot_slot_->frame);
        loader = std::move(boot_slot_->loader_name);
        path = std::move(boot_slot_->path_utf8);
        ok = boot_slot_->succeeded;
        was_downsampled = boot_slot_->was_downsampled;
        t_ds = boot_slot_->t_dec_start_qpc;
        t_de = boot_slot_->t_dec_end_qpc;
    }

    auto& bench = services_.bench;
    if (bench.mode == BenchMode::FirstFrame) {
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
        const uint32_t logical_src_w = decoded.source_width ? decoded.source_width : decoded.width;
        const uint32_t logical_src_h = decoded.source_height ? decoded.source_height : decoded.height;
        src_pixels = static_cast<uint64_t>(logical_src_w) * logical_src_h;
        img_raw_w_ = decoded.width;
        img_raw_h_ = decoded.height;
        img_pix_fmt_ = decoded.format;
        img_yuv_mat_ = decoded.color.yuv_matrix;
        img_yuv_full_ = decoded.color.yuv_full_range;
        view_.transform.exif_orientation = decoded.exif_orientation;

        const auto vis_dim = qv::core::ComputeVisualDimensions(
            decoded.width, decoded.height, view_.transform);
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

        if (decoded.format == qv::core::PixelFormat::BGRA8 ||
            decoded.format == qv::core::PixelFormat::BGRX8) {
            f0.bgra_pixels = decoded.planes[0].ptr;
            f0.img_w = decoded.width;
            f0.img_h = decoded.height;
            f0.stride = decoded.planes[0].stride;
            f0.exif_orientation = decoded.exif_orientation;
            f0.has_alpha = decoded.color.has_alpha;
            f0.use_nearest = (img_raw_w_ <= 256u && img_raw_h_ <= 256u) || (init_scale >= 3.0f);
            f0.dst_rect[0] = org.x;
            f0.dst_rect[1] = org.y;
            f0.dst_rect[2] = static_cast<float>(vis_dim.width) * init_scale;
            f0.dst_rect[3] = static_cast<float>(vis_dim.height) * init_scale;
        }

        if (bench.mode == BenchMode::FirstFrame) {
            bench.img_width = logical_src_w;
            bench.img_height = logical_src_h;
        }

        boot_full_frame_ = std::move(decoded);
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
            WriteFirstFrameBenchJson(bench, "error");
            window_->Close();
            return;
        }
    }

    if (!path.empty()) {
        window_->SetTitle(ExtractFileNameView(path));
    }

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
    if (bench.mode == BenchMode::FirstFrame && !bench.frame0_recorded) {
        return;
    }

    if (!frame0_presented_) {
        PresentFallbackBackgroundIfNeeded();
    }

    if (boot_full_frame_.IsValid()) {
        if (primary_tex_ != qv::rhi::kInvalidTexture) {
            services_.rhi->ReleaseTexture(primary_tex_);
        }
        primary_tex_ = services_.rhi->UploadPixelFrame(boot_full_frame_, false);

        if (const auto* cur = navigator_->CurrentItem()) {
            const uint64_t kh = HashPath64(cur->full_path_utf8);
            frame_cache_->SetCurrentIndex(navigator_->CurrentIndex());
            (void)frame_cache_->Insert(navigator_->CurrentIndex(), kh, std::move(boot_full_frame_));
        } else {
            boot_full_frame_ = qv::core::PixelFrame{};
        }
    }

    RenderCanvasGpu(false);
    (void)services_.rhi->CommitAtomicTakeover(hwnd);

    if (bench.mode == BenchMode::FirstFrame && !bench.first_frame_done) {
        qv::pal::DwmFlushSync();
        bench.t_gpu_takeover_qpc = QueryQpcNow();
        bench.first_frame_done = true;
        WriteFirstFrameBenchJson(bench, (img_raw_w_ > 0) ? "ok" : "error");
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

    if (services_.bench.mode == BenchMode::FirstFrame) return;
    if (navigator_->IsSeedOnly()) {
        (void)navigator_->HydrateDirectory();
        frame_cache_->SetCurrentIndex(navigator_->CurrentIndex());
    }

    if (!is_bench) {
        if (const auto* cur = navigator_->CurrentItem()) {
            const std::string_view dir = ExtractParentDirView(cur->full_path_utf8);
            if (!dir.empty()) {
                dir_watcher_ = qv::pal::CreateWin32FileWatcher();
                (void)dir_watcher_->WatchDirectory(
                    dir,
                    [](void* ctx) {
                        auto* self = static_cast<ViewerSession*>(ctx);
                        if (self->window_) {
                            self->window_->PostWindowAppMsg(kMsgDirChanged, 0, 0);
                        }
                    },
                    this);
            }
        }
    }

    if (window_ && services_.rhi->IsTakeoverCommitted(window_->NativeHandle())) {
        ScheduleNeighborsPrefetch(+1);
    }
}

void ViewerSession::OpenPathInSession(std::string_view path_utf8, bool bring_to_front) {
    if (path_utf8.empty() || !window_) return;
    if (services_.file_system->IsDirectory(path_utf8)) { (void)navigator_->OpenDirectory(path_utf8); }
    else { (void)navigator_->SeedSingleFile(path_utf8); (void)navigator_->HydrateDirectory(); }
    if (bring_to_front) ::SetForegroundWindow(static_cast<HWND>(window_->NativeHandle()));
    if (const auto* cur = navigator_->CurrentItem()) {
        frame_cache_->SetCurrentIndex(navigator_->CurrentIndex());
        SubmitActiveDecode(navigator_->CurrentIndex(), cur->full_path_utf8,
                           services_.rhi->IsTakeoverCommitted(window_->NativeHandle()));
    }
}

bool ViewerSession::NavigateStep(int32_t delta) {
    if (delta == 0 || !window_) return false;
    const bool moved = (delta > 0) ? navigator_->Next() : navigator_->Prev();
    if (!moved) return false;

    const int64_t idx = navigator_->CurrentIndex();
    const auto* item = navigator_->CurrentItem();
    if (!item) return false;

    frame_cache_->SetCurrentIndex(idx);
    (void)frame_cache_->EvictFarFrom(idx, 1);

    const uint64_t kh = HashPath64(item->full_path_utf8);
    if (const auto* cached = frame_cache_->Find(kh)) {
        ApplyFrameToViewAndPresent(*cached, item->full_path_utf8,
                                   !window_locked_ && !window_->IsFullscreen() && !window_->IsMaximized());
        if (services_.bench.mode == BenchMode::Flip && services_.bench.flip_step_in_flight) {
            CompleteBenchFlipStep(false);
        } else {
            ScheduleNeighborsPrefetch(delta);
        }
        return true;
    }

    const uint64_t now = qv::pal::SteadyClockMs();
    if (services_.bench.mode == BenchMode::None && (now - last_nav_tick_ms_) < 75u) {
        last_nav_tick_ms_ = now;
        pending_coalesce_delta_ = (delta > 0) ? 1 : -1;
        services_.scheduler->CancelLane(qv::core::JobLane::InteractiveDecode);
        window_->SetTitle(ExtractFileNameView(item->full_path_utf8));
        window_->SetTimerMs(kTimerRapidFlip, 75u);
        return true;
    }
    last_nav_tick_ms_ = now;

    SubmitActiveDecode(idx, item->full_path_utf8,
                       services_.rhi->IsTakeoverCommitted(window_->NativeHandle()));
    return true;
}

void ViewerSession::SubmitActiveDecode(int64_t nav_index, std::string_view path_utf8, bool allow_yuv) {
    const uint64_t gen = services_.scheduler->BumpGeneration(qv::core::JobLane::InteractiveDecode);
    active_decode_gen_ = gen;

    struct DecodeTaskCtx {
        ViewerSession* session = nullptr;
        uint64_t       gen = 0;
        int64_t        nav_index = -1;
        uint64_t       key_hash = 0;
        std::string    path;
        bool           allow_yuv = true;
    };

    auto* tctx = new DecodeTaskCtx{
        this, gen, nav_index, HashPath64(path_utf8), std::string(path_utf8), allow_yuv
    };

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::InteractiveDecode;
    job.generation_id = gen;
    job.priority = 1000;
    job.requires_disk_io = true;
    job.ctx = tctx;
    job.cleanup_fn = [](void* p) { delete static_cast<DecodeTaskCtx*>(p); };
    job.run_fn = [](void* p, const bool* cancel_flag) {
        auto* c = static_cast<DecodeTaskCtx*>(p);
        if (cancel_flag && *cancel_flag) return;

        auto res = std::make_unique<AsyncDecodeResult>();
        res->generation = c->gen;
        res->nav_index = c->nav_index;
        res->key_hash = c->key_hash;
        res->path_utf8 = c->path;

        auto src = c->session->services_.platform->OpenByteSource(c->path, true);
        if (src) {
            const std::string_view ext = ExtractExtViewLocal(c->path);
            qv::codecs::DecodeRequest req{};
            req.allow_yuv_output = c->allow_yuv;
            req.cancel_flag = cancel_flag;
            const auto probe = c->session->services_.codecs->DetectAndProbe(*src, ext);
            if (probe.width > 16384u || probe.height > 16384u ||
                static_cast<uint64_t>(probe.width) * probe.height > 100'000'000ull) {
                req.fast_first_frame_preview = true;
                req.target_max_edge = 4096u;
                req.allow_yuv_output = false;
            }
            auto dec = c->session->services_.codecs->DecodeAuto(*src, ext, req);
            if (dec.has_value()) {
                res->frame = std::move(*dec);
                res->ok = true;
            }
        }
        if (cancel_flag && *cancel_flag) return;

        {
            std::lock_guard<std::mutex> lk(c->session->completed_mtx_);
            c->session->latest_decode_ = std::move(res);
        }
        if (c->session->window_) {
            c->session->window_->PostWindowAppMsg(kMsgDecodeReady, 0, 0);
        }
    };

    (void)services_.scheduler->Submit(job);
}

void ViewerSession::ScheduleNeighborsPrefetch(int32_t last_step_dir) {
    if (!services_.scheduler->IsLaneIdle(qv::core::JobLane::InteractiveDecode)) return;
    const size_t total = navigator_->Count();
    if (total <= 1) return;

    const int64_t cur = navigator_->CurrentIndex();
    const int32_t dir = (last_step_dir >= 0) ? 1 : -1;
    const int64_t offsets[2] = {dir, -dir};
    const int32_t prios[2] = {100, 50};
    const uint64_t gen = services_.scheduler->BumpGeneration(qv::core::JobLane::PrefetchAndMip);

    for (int i = 0; i < 2; ++i) {
        int64_t idx = cur + offsets[i];
        if (idx < 0) idx += static_cast<int64_t>(total);
        if (idx >= static_cast<int64_t>(total)) idx %= static_cast<int64_t>(total);
        if (idx == cur) continue;

        const auto* item = navigator_->ItemAt(static_cast<size_t>(idx));
        if (!item || item->is_cloud_placeholder || item->size_bytes > 16ull * 1024ull * 1024ull) {
            continue;
        }

        const uint64_t kh = HashPath64(item->full_path_utf8);
        if (frame_cache_->Contains(kh)) continue;

        struct PrefetchCtx {
            ViewerSession* session = nullptr;
            int64_t        nav_index = 0;
            uint64_t       key_hash = 0;
            std::string    path;
        };
        auto* pctx = new PrefetchCtx{this, idx, kh, item->full_path_utf8};

        qv::core::JobDesc job{};
        job.lane = qv::core::JobLane::PrefetchAndMip;
        job.generation_id = gen;
        job.priority = prios[i];
        job.requires_disk_io = true;
        job.ctx = pctx;
        job.cleanup_fn = [](void* p) { delete static_cast<PrefetchCtx*>(p); };
        job.run_fn = [](void* p, const bool* cancel_flag) {
            auto* c = static_cast<PrefetchCtx*>(p);
            if (cancel_flag && *cancel_flag) return;
            if (c->session->frame_cache_->Contains(c->key_hash)) return;

            auto src = c->session->services_.platform->OpenByteSource(c->path, true);
            if (!src) return;
            const std::string_view ext = ExtractExtViewLocal(c->path);
            const auto fast = qv::codecs::ProbeImageHeaderFast(*src, ext);
            if (fast.valid && (fast.width > 8192u || fast.height > 8192u ||
                               static_cast<uint64_t>(fast.width) * fast.height > 36'000'000ull)) {
                return;
            }
            qv::codecs::DecodeRequest req{};
            req.allow_yuv_output = true;
            req.cancel_flag = cancel_flag;
            auto dec = c->session->services_.codecs->DecodeAuto(*src, ext, req);
            if (dec.has_value() && !(cancel_flag && *cancel_flag)) {
                (void)c->session->frame_cache_->Insert(
                    c->nav_index, c->key_hash, std::move(*dec));
            }
        };
        (void)services_.scheduler->Submit(job);
    }
}

void ViewerSession::ApplyFrameToViewAndPresent(const qv::core::PixelFrame& frame,
                                               std::string_view path_utf8,
                                               bool adapt_window) {
    if (!window_ || !frame.IsValid()) return;

    img_raw_w_ = frame.source_width ? frame.source_width : frame.width;
    img_raw_h_ = frame.source_height ? frame.source_height : frame.height;
    img_pix_fmt_ = frame.format;
    img_yuv_mat_ = frame.color.yuv_matrix;
    img_yuv_full_ = frame.color.yuv_full_range;
    view_.transform = qv::core::TransformState{};
    view_.transform.exif_orientation = frame.exif_orientation;
    qv::core::CancelSmoothZoom(view_);

    const auto vis = qv::core::ComputeVisualDimensions(frame.width, frame.height, view_.transform);

    if (adapt_window && !window_->IsMinimized()) {
        int32_t wrect[4]{};
        int32_t work[4]{};
        window_->GetWindowRectPx(wrect);
        window_->GetMonitorWorkAreaPx(work);

        qv::core::ViewportConstraints vc{};
        vc.viewport_w = static_cast<float>(client_w_);
        vc.viewport_h = static_cast<float>(client_h_);
        vc.work_area = {static_cast<float>(work[0]), static_cast<float>(work[1]),
                        static_cast<float>(work[2]), static_cast<float>(work[3])};
        vc.ui_scale = window_->DpiScale();
        vc.min_window_w = 200.0f * vc.ui_scale;
        vc.min_window_h = 150.0f * vc.ui_scale;
        vc.window_locked = false;

        const qv::core::RectF cur_r{
            static_cast<float>(wrect[0]), static_cast<float>(wrect[1]),
            static_cast<float>(wrect[2]), static_cast<float>(wrect[3])};
        const auto adapted = qv::core::ComputeAdaptedWindowRect(
            static_cast<float>(vis.width), static_cast<float>(vis.height), cur_r, vc);
        if (adapted.should_resize) {
            in_programmatic_resize_ = true;
            window_->SetWindowRectPx(
                static_cast<int32_t>(std::lround(adapted.window_rect.x)),
                static_cast<int32_t>(std::lround(adapted.window_rect.y)),
                static_cast<int32_t>(std::lround(adapted.window_rect.width)),
                static_cast<int32_t>(std::lround(adapted.window_rect.height)),
                false);
            in_programmatic_resize_ = false;
            window_->GetClientSizePx(client_w_, client_h_);
        }
    }

    const float fit = qv::core::ComputeFitScale(
        static_cast<float>(vis.width), static_cast<float>(vis.height),
        static_cast<float>(client_w_), static_cast<float>(client_h_));
    view_.scale = std::min(1.0f, fit);
    view_.pan_x = 0.0f;
    view_.pan_y = 0.0f;

    window_->SetTitle(ExtractFileNameView(path_utf8));

    void* hwnd = window_->NativeHandle();
    if (services_.rhi->IsGpuReady()) {
        const auto new_tex = services_.rhi->UploadPixelFrame(frame, false);
        if (new_tex != qv::rhi::kInvalidTexture) {
            if (primary_tex_ != qv::rhi::kInvalidTexture) {
                services_.rhi->ReleaseTexture(primary_tex_);
            }
            primary_tex_ = new_tex;
            img_raw_w_ = frame.width;
            img_raw_h_ = frame.height;
            RenderCanvasGpu(false);
            if (!services_.rhi->IsTakeoverCommitted(hwnd)) {
                (void)services_.rhi->CommitAtomicTakeover(hwnd);
            }
        }
    } else if (frame.format == qv::core::PixelFormat::BGRA8) {
        const auto& cfg = services_.config_store.Config();
        qv::rhi::Frame0BlitDesc f0{};
        f0.native_hwnd = hwnd;
        f0.bgra_pixels = frame.planes[0].ptr;
        f0.img_w = frame.width;
        f0.img_h = frame.height;
        f0.stride = frame.planes[0].stride;
        f0.exif_orientation = frame.exif_orientation;
        f0.has_alpha = frame.color.has_alpha;
        f0.bg_mode = static_cast<qv::rhi::CanvasBgMode>(cfg.bg_mode);
        f0.bg_rgba8 = cfg.bg_color_rgba8;
        (void)services_.rhi->PresentFrame0Gdi(f0);
    }
}

} // namespace qv::app
