#include "boot_pipeline.h"
#include "viewer_media_bridge.h"
#include "viewer_plugin_decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>

namespace qv::app {

namespace {

std::string_view GetExtView(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
        return {};
    }
    return p.substr(dot);
}

bool IsHeavyBootExt(std::string_view ext) noexcept {
    return qv::core::EqualsIgnoreCaseAscii(ext, ".heic") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".heif") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".hif") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".jxr") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".wdp") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".hdp") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".pdf") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".ai");
}

} // namespace

std::unique_ptr<ViewerSession> BootCreateViewerWindow(
    AppServices& services,
    std::string_view initial_path_utf8) {
    // Keep LdrpLoaderLock 100% free during Frame 0 decode + ShowWindow unveiling;
    // async MINIMUM_POWER D3D11/DComp initialization kicks off immediately post-Frame-0!
    int32_t work_area[4] = {0, 0, 1920, 1040};
    float dpi_scale = 1.0f;
    (void)qv::pal::QueryPrimaryMonitorWorkAreaPx(work_area, &dpi_scale);

    uint32_t peek_w = 0;
    uint32_t peek_h = 0;
    uint8_t  peek_exif = 1;

    std::shared_ptr<BootFrameSlot> boot_slot;
    const bool has_file = !initial_path_utf8.empty() &&
                          !services.file_system->IsDirectory(initial_path_utf8);

    if (has_file) {
        const std::string_view boot_ext = GetExtView(initial_path_utf8);
        const bool boot_use_mmap = !qv::core::EqualsIgnoreCaseAscii(boot_ext, ".jxl");
        const uint64_t t_io0 = QueryQpcNow();
        auto pre_opened_src = services.platform->OpenByteSource(initial_path_utf8, boot_use_mmap);
        const uint64_t t_io1 = QueryQpcNow();
        const uint64_t t_pr0 = t_io1;
        if (pre_opened_src) {
            const auto fast = qv::codecs::ProbeImageHeaderFast(*pre_opened_src, boot_ext);
            if (fast.valid) {
                peek_w = fast.width;
                peek_h = fast.height;
                peek_exif = fast.exif_orientation;
            }
        }
        const uint64_t t_pr1 = QueryQpcNow();

        // 2. Submit Lane 0 Frame 0 decode in parallel BEFORE CreateWindowExW!
        boot_slot = std::make_shared<BootFrameSlot>();
        boot_slot->path_utf8.assign(initial_path_utf8);
        boot_slot->t_io_open_start_qpc = t_io0;
        boot_slot->t_io_open_end_qpc = t_io1;
        boot_slot->t_probe_start_qpc = t_pr0;
        boot_slot->t_probe_end_qpc = t_pr1;

        const uint32_t vp_max_edge = static_cast<uint32_t>(
            std::max<int32_t>(work_area[2], work_area[3]));

        struct Frame0JobCtx {
            AppServices*                            services = nullptr;
            std::shared_ptr<BootFrameSlot>          slot;
            std::unique_ptr<qv::core::IByteSource>  src;
            uint32_t                                vp_max_edge = 1920;
            uint32_t                                peek_max_edge = 0;
        };

        auto* jctx = new Frame0JobCtx{
            &services, boot_slot, std::move(pre_opened_src), vp_max_edge, std::max(peek_w, peek_h)
        };

        const uint64_t gen = services.scheduler->BumpGeneration(qv::core::JobLane::InteractiveDecode);
        qv::core::JobDesc job{};
        job.lane = qv::core::JobLane::InteractiveDecode;
        job.generation_id = gen;
        job.priority = 10000;
        job.requires_disk_io = true;
        job.is_heavy_format = IsHeavyBootExt(GetExtView(initial_path_utf8));
        job.ctx = jctx;
        job.cleanup_fn = [](void* p) { delete static_cast<Frame0JobCtx*>(p); };
        job.run_fn = [](void* p, const bool* cancel_flag) {
            auto* c = static_cast<Frame0JobCtx*>(p);
            const uint64_t ts = QueryQpcNow();
            bool ok = false;
            bool downsampled = false;
            bool ram_guard_skipped = false;
            bool wv_deferred = false;
            uint32_t def_w = 0, def_h = 0;
            qv::core::PixelFrame frame;
            std::string loader;
            PluginDecodeMeta pmeta{};

            const std::string_view ext = GetExtView(c->slot->path_utf8);
            const bool use_mmap = !qv::core::EqualsIgnoreCaseAscii(ext, ".jxl");
            if (!c->src) {
                c->src = c->services->platform->OpenByteSource(c->slot->path_utf8, use_mmap);
            }
            if (c->src) {
                EnsurePluginHostHydratedForExtension(*c->services, ext);
                const auto probe = c->services->codecs->DetectAndProbe(*c->src, ext);
                loader.assign(probe.format_name);

                // In interactive mode, complex SVGs (filters/text/anim/foreignObject) skip LunaSVG
                // Frame 0 rasterization so users never see a flash of broken gradients or missing text;
                // WebViewSvgHost takes over seamlessly right after GPU takeover.
                const bool defer_complex_svg =
                    (c->services->bench.mode == BenchMode::None) &&
                    probe.is_vector &&
                    ViewerMediaBridge::SvgSourceNeedsWebView(*c->src, ext);

                if (defer_complex_svg) {
                    wv_deferred = true;
                    def_w = probe.width;
                    def_h = probe.height;
                } else {
                    qv::codecs::DecodeRequest req{};
                    req.allow_yuv_output = false;
                    req.fast_first_frame_preview = true;
                    if (probe.is_vector) {
                        req.target_max_edge = std::min(c->vp_max_edge, 1024u);
                    } else if (c->peek_max_edge > c->vp_max_edge * 2u) {
                        req.target_max_edge = c->vp_max_edge;
                        downsampled = true;
                    } else if (IsPluginEligibleExtension(ext) && c->src->Size() > 16ull * 1024ull * 1024ull) {
                        req.target_max_edge = 4096u;
                    }
                    req.cancel_flag = cancel_flag;

                    const uint64_t px = static_cast<uint64_t>(probe.width) * probe.height;
                    const bool is_giant = (probe.width > 16384u || probe.height > 16384u ||
                                           px > 100'000'000ull || c->src->Size() > 256ull * 1024ull * 1024ull);
                    bool allow_decode = true;
                    bool local_cancel = false;
                    if (is_giant) {
                        req.target_max_edge = std::min<uint32_t>(
                            req.target_max_edge ? req.target_max_edge : 4096u, 4096u);
                        req.memory_guard_fn = &IsTitanSystemMemorySafe;
                        const auto mem = qv::pal::QueryHardwareMemory();
                        uint64_t est_peak = 64ull * qv::core::kTitanMiB;
                        if (qv::core::EqualsIgnoreCaseAscii(ext, ".jxl")) {
                            est_peak = (c->src->Size() > 256ull * qv::core::kTitanMiB && px > 100'000'000ull)
                                           ? std::max<uint64_t>(px * 16ull, c->src->Size() * 4ull)
                                           : std::min<uint64_t>(c->src->Size(), 512ull * qv::core::kTitanMiB);
                        }
                        allow_decode = qv::core::CheckTitanMasterMemoryBudget(
                            est_peak, mem.avail_ram_bytes, mem.avail_pagefile_bytes);
                        if (!allow_decode) {
                            ram_guard_skipped = true;
                        }
                    }

                    if (allow_decode) {
                        std::unique_ptr<ScopedSystemMemoryWatchdog> watchdog;
                        if (is_giant) {
                            req.cancel_flag = &local_cancel;
                            watchdog = std::make_unique<ScopedSystemMemoryWatchdog>(&local_cancel, cancel_flag);
                        }
                        auto dec = ViewerMediaBridge::DecodeWithPalFallback(
                            *c->services->codecs, *c->services->platform, *c->src, ext, req,
                            c->services->plugin_host.get(), &c->services->config_store, c->slot->path_utf8, &pmeta);
                        const bool mem_tripped = watchdog && watchdog->TrippedByMemory();
                        watchdog.reset();
                        if (dec.has_value()) {
                            frame = std::move(*dec);
                            if (pmeta.ok && !pmeta.loader_name.empty()) loader = pmeta.loader_name;
                            ok = true;
                            if (frame.is_partial_preview ||
                                frame.source_width > frame.width ||
                                frame.source_height > frame.height) {
                                downsampled = true;
                            }
                        } else {
                            if (mem_tripped || dec.error() == qv::codecs::DecodeError::BudgetExceeded) {
                                ram_guard_skipped = true;
                            }
                            if (is_giant) {
                                qv::pal::TrimWin32HotVmemSlots(nullptr);
                            }
                        }
                    }
                }
            }
            const uint64_t te = QueryQpcNow();

            {
                std::lock_guard<std::mutex> lk(c->slot->mtx);
                c->slot->frame = std::move(frame);
                c->slot->loader_name = std::move(loader);
                c->slot->t_dec_start_qpc = ts;
                c->slot->t_dec_end_qpc = te;
                c->slot->was_downsampled = downsampled;
                c->slot->succeeded = ok;
                c->slot->ram_guard_skipped = ram_guard_skipped;
                c->slot->is_webview_deferred = wv_deferred;
                c->slot->deferred_w = def_w;
                c->slot->deferred_h = def_h;
                c->slot->plugin_meta = std::move(pmeta);
                c->slot->completed.store(true, std::memory_order_release);
            }

            if (auto* wnd = c->slot->bound_window.load(std::memory_order_acquire)) {
                wnd->PostWindowAppMsg(ViewerSession::kMsgFrame0Ready, 0, 0);
            }
        };
        (void)services.scheduler->Submit(job);
    }

    // 3. Compute exact initial window bounds while Lane 0 & GPU init run concurrently!
    const auto& cfg = services.config_store.Config();
    int32_t win_w = static_cast<int32_t>(std::lround(800.0f * dpi_scale));
    int32_t win_h = static_cast<int32_t>(std::lround(600.0f * dpi_scale));
    win_w = std::min<int32_t>(win_w, static_cast<int32_t>(work_area[2] * 0.9f));
    win_h = std::min<int32_t>(win_h, static_cast<int32_t>(work_area[3] * 0.9f));
    int32_t win_x = work_area[0] + (work_area[2] - win_w) / 2;
    int32_t win_y = work_area[1] + (work_area[3] - win_h) / 2;

    if (peek_w > 0 && peek_h > 0) {
        qv::core::TransformState ts{};
        ts.exif_orientation = peek_exif;
        ts.auto_rotate = true;
        const auto vis = qv::core::ComputeVisualDimensions(peek_w, peek_h, ts);

        qv::core::ViewportConstraints vc{};
        vc.viewport_w = static_cast<float>(win_w);
        vc.viewport_h = static_cast<float>(win_h);
        vc.work_area = {static_cast<float>(work_area[0]), static_cast<float>(work_area[1]),
                        static_cast<float>(work_area[2]), static_cast<float>(work_area[3])};
        vc.ui_scale = dpi_scale;
        vc.min_window_w = 200.0f * dpi_scale;
        vc.min_window_h = 150.0f * dpi_scale;
        vc.max_screen_ratio = 0.80f;
        vc.window_locked = false;

        const qv::core::RectF cur_r{
            static_cast<float>(win_x), static_cast<float>(win_y),
            static_cast<float>(win_w), static_cast<float>(win_h)};
        const auto adapted = qv::core::ComputeAdaptedWindowRect(
            static_cast<float>(vis.width), static_cast<float>(vis.height), cur_r, vc);
        if (adapted.should_resize) {
            win_x = static_cast<int32_t>(std::lround(adapted.window_rect.x));
            win_y = static_cast<int32_t>(std::lround(adapted.window_rect.y));
            win_w = static_cast<int32_t>(std::lround(adapted.window_rect.width));
            win_h = static_cast<int32_t>(std::lround(adapted.window_rect.height));
        }
    }

    auto session = std::make_unique<ViewerSession>(services);

    // Build callbacks directly bound to session via public static thunks? Let's expose a clean friend/factory!
    // Wait: let's add a CreateBoundWindow method on ViewerSession so callbacks bind cleanly!
    qv::pal::WindowCreateDesc wdesc{};
    wdesc.title_utf8 = "QuickView";
    wdesc.x = win_x;
    wdesc.y = win_y;
    wdesc.width = win_w;
    wdesc.height = win_h;
    wdesc.always_on_top = cfg.always_on_top;

    if (!session->CreateAndBoot(wdesc, initial_path_utf8, std::move(boot_slot))) {
        return nullptr;
    }
    return session;
}

} // namespace qv::app
