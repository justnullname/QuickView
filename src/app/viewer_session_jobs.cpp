#include "viewer_session.h"
#include "viewer_plugin_bridge.h"
#include "viewer_plugin_decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_core/format_registry.h"
#include "qv_core/str_util.h"
#include "qv_core/supported_extensions.h"
#include <algorithm>
#include <cstdint>

namespace qv::app {

namespace {

uint64_t HashPath64Jobs(std::string_view path_utf8) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : path_utf8) {
        h ^= (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
        h *= 1099511628211ull;
    }
    return h;
}

std::string_view ExtractExtViewJobs(std::string_view p) noexcept {
    return qv::core::ExtractExtensionUtf8(p);
}

} // namespace

ViewerSession::~ViewerSession() {
    alive_ = false;
    if (window_) window_->KillTimerId(kTimerAnimFrame);
    if (boot_slot_) boot_slot_->bound_window.store(nullptr, std::memory_order_release);
    if (dir_watcher_) dir_watcher_->Stop();

    // Cancel and synchronously drain all background jobs holding raw ViewerSession*
    // BEFORE tearing down any member or GPU/window resource (eliminates teardown UAF).
    if (services_.scheduler) {
        services_.scheduler->CancelLane(qv::core::JobLane::InteractiveDecode);
        services_.scheduler->CancelLane(qv::core::JobLane::PrefetchAndMip);
        services_.scheduler->CancelLane(qv::core::JobLane::ThumbnailAndIo);
        services_.scheduler->CancelLane(qv::core::JobLane::ComputeAndPlugin);
        services_.scheduler->WaitAllIdle();
    }

    if (media_bridge_) media_bridge_->Shutdown();
    if (titan_bridge_) titan_bridge_->Clear(services_.rhi.get());
    if (color_bridge_) color_bridge_->ReleaseGpuResources(services_.rhi.get());
    if (primary_tex_ != qv::rhi::kInvalidTexture && services_.rhi) {
        services_.rhi->ReleaseTexture(primary_tex_);
    }
    if (svg_roi_tex_ != qv::rhi::kInvalidTexture && services_.rhi) {
        services_.rhi->ReleaseTexture(svg_roi_tex_);
    }
    primary_tex_ = qv::rhi::kInvalidTexture;
    svg_roi_tex_ = qv::rhi::kInvalidTexture;
    if (native_hwnd_ && services_.rhi) {
        services_.rhi->OnWindowDestroyed(native_hwnd_);
    }
    native_hwnd_ = nullptr;
}

void ViewerSession::TeardownActiveMediaAndJobs() noexcept {
    if (window_) {
        window_->KillTimerId(kTimerFrame0Fallback);
        window_->KillTimerId(kTimerAnimFrame);
        window_->KillTimerId(kTimerSvgRoi);
        window_->KillTimerId(kTimerTitanDebounce);
        window_->KillTimerId(kTimerRapidFlip);
    }
    if (boot_slot_) {
        boot_slot_->bound_window.store(nullptr, std::memory_order_release);
        boot_slot_.reset();
    }
    uint64_t next_gen = 0;
    if (services_.scheduler) {
        next_gen = services_.scheduler->BumpGeneration(qv::core::JobLane::InteractiveDecode);
        if (!services_.scheduler->IsLaneIdle(qv::core::JobLane::ComputeAndPlugin)) {
            services_.scheduler->CancelLane(qv::core::JobLane::ComputeAndPlugin);
        }
        if (!services_.scheduler->IsLaneIdle(qv::core::JobLane::PrefetchAndMip)) {
            services_.scheduler->CancelLane(qv::core::JobLane::PrefetchAndMip);
        }
        if (!services_.scheduler->IsLaneIdle(qv::core::JobLane::ThumbnailAndIo)) {
            services_.scheduler->CancelLane(qv::core::JobLane::ThumbnailAndIo);
        }
    } else {
        next_gen = active_decode_gen_.load(std::memory_order_relaxed) + 1u;
    }
    {
        std::lock_guard<std::mutex> lk(completed_mtx_);
        active_decode_gen_.store(next_gen, std::memory_order_release);
        latest_decode_.reset();
    }
    if (titan_bridge_ && titan_bridge_->IsActive()) titan_bridge_->Clear(services_.rhi.get());
    if (media_bridge_) {
        media_bridge_->StopAnimation();
        media_bridge_->ClearSuppressNextActivation();
    }
    if (services_.rhi && window_ && media_bridge_ && media_bridge_->IsWebViewSvgActive()) {
        services_.rhi->SetWebViewVisualTransform(window_->NativeHandle(), false, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0u);
    }
    InvalidateSvgRoi();
}

void ViewerSession::RebindDirectoryWatcherForDrop(std::string_view path_utf8) noexcept {
    if (!window_ || services_.bench.mode != BenchMode::None) return;
    std::string_view dir = path_utf8;
    if (services_.file_system && !services_.file_system->IsDirectory(path_utf8)) {
        const size_t sep = path_utf8.find_last_of("\\/");
        dir = (sep == std::string_view::npos) ? std::string_view{} : path_utf8.substr(0, sep);
    }
    if (dir_watcher_) {
        dir_watcher_->Stop();
        dir_watcher_.reset();
    }
    if (!dir.empty()) {
        dir_watcher_ = qv::pal::CreateWin32FileWatcher();
        if (dir_watcher_) {
            (void)dir_watcher_->WatchDirectory(dir, [](void* ctx) {
                auto* self = static_cast<ViewerSession*>(ctx);
                if (self->window_) self->window_->PostWindowAppMsg(kMsgDirChanged, 0, 0);
            }, this);
        }
    }
}

void ViewerSession::ResetCanvasForEmptyFolder() noexcept {
    if (services_.rhi && primary_tex_ != qv::rhi::kInvalidTexture) {
        services_.rhi->ReleaseTexture(primary_tex_);
    }
    primary_tex_ = qv::rhi::kInvalidTexture;
    primary_tex_vram_bytes_ = 0u;
    boot_full_frame_.Release();
    img_raw_w_ = 0u;
    img_raw_h_ = 0u;
    img_logical_w_ = 0u;
    img_logical_h_ = 0u;
    if (window_) {
        window_->SetTitle("QuickView");
        RenderCanvasGpu(false);
        window_->Invalidate();
    }
}

bool ViewerSession::TryStoreDecodeResult(std::unique_ptr<AsyncDecodeResult> res) noexcept {
    if (!res) return false;
    std::lock_guard<std::mutex> lk(completed_mtx_);
    const uint64_t active_gen = active_decode_gen_.load(std::memory_order_acquire);
    if (res->generation != active_gen) return false;
    if (latest_decode_ && res->generation <= latest_decode_->generation) return false;
    latest_decode_ = std::move(res);
    return true;
}

void ViewerSession::SubmitActiveDecode(int64_t nav_index, std::string_view path_utf8, bool allow_yuv) {
    const uint64_t gen = services_.scheduler->BumpGeneration(qv::core::JobLane::InteractiveDecode);
    active_decode_gen_.store(gen, std::memory_order_release);

    struct DecodeTaskCtx {
        ViewerSession* session = nullptr;
        uint64_t       gen = 0;
        int64_t        nav_index = -1;
        uint64_t       key_hash = 0;
        std::string    path;
        bool           allow_yuv = true;
        bool           force_full_raw = false;
    };

    const std::string_view ext_v = ExtractExtViewJobs(path_utf8);
    const bool force_full_raw = services_.config_store.Config().force_raw_decode;
    auto* tctx = new DecodeTaskCtx{
        this, gen, nav_index, HashPath64Jobs(path_utf8), std::string(path_utf8), allow_yuv, force_full_raw
    };

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::InteractiveDecode;
    job.generation_id = gen;
    job.priority = 1000;
    job.requires_disk_io = true;
    job.is_heavy_format = services_.format_registry.IsHeavyDecodeExtension(ext_v);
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

        const std::string_view ext = ExtractExtViewJobs(c->path);
        std::string eff_ext(ext);
        std::unique_ptr<qv::core::IByteSource> src;
        std::vector<uint8_t> archive_bytes;
        bool from_archive = false;
        if (qv::core::IsArchiveExtension(ext) && c->session->services_.platform) {
            std::string entry_ext;
            if (ViewerMediaBridge::TryOpenArchiveFirstImage(
                    c->path, *c->session->services_.platform, archive_bytes, entry_ext,
                    &c->session->services_.format_registry)) {
                EnsurePluginHostHydratedForExtension(c->session->services_, entry_ext);
                struct MemArchiveSrc final : public qv::core::IByteSource {
                    std::span<const uint8_t> s;
                    explicit MemArchiveSrc(std::span<const uint8_t> v) : s(v) {}
                    uint64_t Size() const noexcept override { return s.size(); }
                    bool IsMapped() const noexcept override { return true; }
                    std::span<const uint8_t> MappedView() const noexcept override { return s; }
                    size_t ReadAt(uint64_t off, std::span<uint8_t> dst) noexcept override {
                        if (off >= s.size() || dst.empty()) return 0;
                        const size_t n = std::min<size_t>(static_cast<size_t>(s.size() - off), dst.size());
                        std::memcpy(dst.data(), s.data() + off, n);
                        return n;
                    }
                };
                src = std::make_unique<MemArchiveSrc>(archive_bytes);
                eff_ext = std::move(entry_ext);
                from_archive = true;
            }
        }
        if (!src) {
            EnsurePluginHostHydratedForExtension(c->session->services_, ext);
            // Stream JXL via ReadFile instead of MMF so 1.75 GB lossless JXLs never pin huge MMF views.
            const bool use_mmap = !qv::core::EqualsIgnoreCaseAscii(ext, ".jxl");
            src = c->session->services_.platform->OpenByteSource(c->path, use_mmap);
        }
        if (src) {
            qv::codecs::DecodeRequest req{};
            req.allow_yuv_output = c->allow_yuv;
            req.force_full_raw = c->force_full_raw;
            req.cancel_flag = cancel_flag;
            const auto probe = c->session->services_.codecs->DetectAndProbe(*src, eff_ext);
            if (c->session->services_.bench.mode == BenchMode::None && probe.is_vector &&
                ViewerMediaBridge::SvgSourceNeedsWebView(*src, eff_ext)) {
                res->is_webview_deferred = true;
                res->deferred_w = probe.width;
                res->deferred_h = probe.height;
                res->ok = true;
            } else {
                const uint64_t px = static_cast<uint64_t>(probe.width) * probe.height;
                const bool is_giant = (probe.width > 16384u || probe.height > 16384u ||
                                       px > 100'000'000ull || src->Size() > 256ull * 1024ull * 1024ull);
                bool allow_decode = true;
                bool local_cancel = false;
                if (is_giant) {
                    req.fast_first_frame_preview = true;
                    req.target_max_edge = 4096u;
                    req.allow_yuv_output = false;
                    req.memory_guard_fn = &IsTitanSystemMemorySafe;
                    const auto mem = qv::pal::QueryHardwareMemory();
                    uint64_t est_peak = 64ull * qv::core::kTitanMiB;
                    if (qv::core::EqualsIgnoreCaseAscii(eff_ext, ".jxl")) {
                        // Lossless Modular giant JXLs (>256 MiB & >100MP) expand ~4x file size / ~16 B/px in libjxl.
                        est_peak = (src->Size() > 256ull * qv::core::kTitanMiB && px > 100'000'000ull)
                                       ? std::max<uint64_t>(px * 16ull, src->Size() * 4ull)
                                       : std::min<uint64_t>(src->Size(), 512ull * qv::core::kTitanMiB);
                    }
                    allow_decode = qv::core::CheckTitanPreviewAdaptiveBudget(
                        est_peak, mem.total_ram_bytes, mem.avail_ram_bytes, mem.avail_pagefile_bytes);
                    if (!allow_decode) {
                        res->ram_guard_skipped = true;
                    }
                }
                if (allow_decode) {
                    std::unique_ptr<ScopedSystemMemoryWatchdog> watchdog;
                    if (is_giant) {
                        req.cancel_flag = &local_cancel;
                        watchdog = std::make_unique<ScopedSystemMemoryWatchdog>(&local_cancel, cancel_flag);
                    }
                    const std::string_view pass_path = from_archive ? std::string_view{} : std::string_view(c->path);
                    auto dec = ViewerMediaBridge::DecodeWithPalFallback(
                        *c->session->services_.codecs, *c->session->services_.platform, *src, eff_ext, req,
                        c->session->services_.plugin_host.get(), &c->session->services_.config_store,
                        pass_path, &res->plugin_meta);
                    const bool mem_tripped = watchdog && watchdog->TrippedByMemory();
                    watchdog.reset();
                    if (dec.has_value()) {
                        res->frame = std::move(*dec);
                        if (res->plugin_meta.ok && !res->plugin_meta.loader_name.empty()) {
                            res->loader_name = res->plugin_meta.loader_name;
                        }
                        if (from_archive && c->session->services_.format_registry.IsDocument(eff_ext) &&
                            archive_bytes.size() <= 64u * 1024u * 1024u) {
                            res->archive_entry_name = "archive_doc" + eff_ext;
                            res->archive_entry_bytes = std::make_shared<const std::vector<uint8_t>>(std::move(archive_bytes));
                        }
                        res->ok = true;
                    } else {
                        if (mem_tripped || dec.error() == qv::codecs::DecodeError::BudgetExceeded) {
                            res->ram_guard_skipped = true;
                        }
                        if (is_giant) {
                            qv::pal::TrimWin32HotVmemSlots(nullptr);
                        }
                    }
                }
            }
        }
        if (cancel_flag && *cancel_flag) return;

        if (c->session->TryStoreDecodeResult(std::move(res)) && c->session->window_) {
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
        if (!item || item->is_cloud_placeholder || item->size_bytes > 16ull * 1024ull * 1024ull) continue;
        const std::string_view pext = ExtractExtViewJobs(item->full_path_utf8);
        const bool has_small_img_plugin = services_.plugin_host && item->size_bytes <= 2ull * 1024ull * 1024ull &&
            [&]() noexcept {
                const auto* d = services_.plugin_host->FindDecoderForExtension(pext, QVX_DECODER_PRIORITY_OVERRIDE, &services_.config_store);
                return d && d->decoder.role == QVX_DECODER_ROLE_IMAGE;
            }();
        if (!has_small_img_plugin &&
            qv::core::GetBuiltInDecodeTier(pext) == qv::core::BuiltInDecodeTier::SlowOsFallback) {
            continue;
        }
        const uint64_t kh = HashPath64Jobs(item->full_path_utf8);
        if (frame_cache_->Contains(kh)) continue;

        struct PrefetchCtx { ViewerSession* session; int64_t nav_index; uint64_t key_hash; std::string path; };
        auto* pctx = new PrefetchCtx{this, idx, kh, item->full_path_utf8};
        qv::core::JobDesc job{qv::core::JobLane::PrefetchAndMip, gen, prios[i], true, false, false,
            [](void* p, const bool* cancel_flag) {
                auto* c = static_cast<PrefetchCtx*>(p);
                if ((cancel_flag && *cancel_flag) || c->session->frame_cache_->Contains(c->key_hash)) return;
                auto src = c->session->services_.platform->OpenByteSource(c->path, true);
                if (!src) return;
                const std::string_view ext = ExtractExtViewJobs(c->path);
                const auto fast = qv::codecs::ProbeImageHeaderFast(*src, ext);
                if (!fast.valid || fast.width > 8192u || fast.height > 8192u ||
                    static_cast<uint64_t>(fast.width) * fast.height > 36'000'000ull) {
                    return;
                }
                qv::codecs::DecodeRequest req{}; req.allow_yuv_output = true; req.cancel_flag = cancel_flag;
                auto dec = ViewerMediaBridge::DecodeWithPalFallback(
                    *c->session->services_.codecs, *c->session->services_.platform, *src, ext, req,
                    c->session->services_.plugin_host.get(), &c->session->services_.config_store, c->path);
                if (dec.has_value() && !(cancel_flag && *cancel_flag) && dec->total_cpu_bytes <= 16u * 1024u * 1024u) {
                    (void)c->session->frame_cache_->Insert(c->nav_index, c->key_hash, std::move(*dec));
                }
            },
            [](void* p) { delete static_cast<PrefetchCtx*>(p); }, pctx};
        (void)services_.scheduler->Submit(job);
    }
}

} // namespace qv::app
