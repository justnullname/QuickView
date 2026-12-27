#include "bench_hooks.h"
#include "boot_pipeline.h"
#include "viewer_session.h"
#include <windows.h>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr UINT kWmThreadRoutedOpen = WM_APP + 50u;

struct MultiWindowApp {
    qv::app::AppServices                           services;
    std::unique_ptr<qv::pal::IProcessRouter>       router;
    std::vector<std::unique_ptr<qv::app::ViewerSession>> sessions;
    DWORD                                          main_thread_id = 0;
    std::mutex                                     routed_mtx;
    std::vector<std::string>                       routed_paths;

    void PruneClosedAndCheckQuit() noexcept {
        sessions.erase(
            std::remove_if(sessions.begin(), sessions.end(),
                           [](const auto& s) { return !s || !s->IsAlive(); }),
            sessions.end());
        if (sessions.empty()) {
            ::PostQuitMessage(0);
        }
    }

    void DrainRoutedOpens() {
        std::vector<std::string> pending;
        {
            std::lock_guard<std::mutex> lk(routed_mtx);
            pending.swap(routed_paths);
        }
        for (const auto& path : pending) {
            if (services.config_store.Config().single_instance && !sessions.empty() && sessions[0]->IsAlive()) {
                sessions[0]->OpenPathInSession(path, true);
            } else {
                if (auto ns = qv::app::BootCreateViewerWindow(services, path)) {
                    sessions.push_back(std::move(ns));
                }
            }
        }
    }
};

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR lpCmdLine, int nCmdShow) {
    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    // 1. Capture t_main_qpc at instruction 0 before any allocation or config read.
    const uint64_t t_main_qpc = qv::app::QueryQpcNow();
    qv::core::SetFrameAllocHooks(qv::pal::GetWin32FrameAllocHooks());

    MultiWindowApp app{};
    app.main_thread_id = ::GetCurrentThreadId();
    app.services.platform = qv::pal::CreateWin32Platform();
    app.services.file_system = qv::pal::CreateWin32FileSystem();

    const std::vector<std::string> args = qv::pal::GetProcessCommandLineArgsUtf8();
    qv::app::ParseBenchCommandLine(t_main_qpc, args, *app.services.file_system, app.services.bench);

    // 2. Load config.json via single ReadFile (< 0.3 ms).
    const bool is_bench = (app.services.bench.mode != qv::app::BenchMode::None);
    app.services.config_store.SetBenchMode(is_bench);

    const std::string cfg_path = !app.services.bench.config_path_utf8.empty()
                                     ? app.services.bench.config_path_utf8
                                     : app.services.platform->ConfigPathUtf8();
    app.services.config_path_utf8 = cfg_path;
    std::vector<uint8_t> cfg_bytes;
    if (qv::pal::ReadWholeFileBytes(cfg_path, cfg_bytes)) {
        (void)app.services.config_store.LoadFromJsonBytes(cfg_bytes);
    }

    // 3. Headless --bench-decode fast path (zero HWND / zero D3D11 / zero DComp).
    if (app.services.bench.mode == qv::app::BenchMode::Decode) {
        return qv::app::RunHeadlessDecodeBenchmark(app.services.bench, *app.services.platform);
    }

    // 4. Single-instance / multi-window Named Pipe routing (bypassed in --bench-* modes).
    if (!is_bench) {
        app.router = qv::pal::CreateWin32ProcessRouter("QuickView7");
        const auto route_res = app.router->TryRoute(
            true, app.services.bench.input_path_utf8);
        if (route_res == qv::pal::RouteOutcome::RoutedToMaster) {
            return 0;
        }
        if (route_res == qv::pal::RouteOutcome::BecameMaster) {
            (void)app.router->StartMasterServer(
                [](void* ctx, std::string_view path_utf8, uint64_t) {
                    auto* self = static_cast<MultiWindowApp*>(ctx);
                    {
                        std::lock_guard<std::mutex> lk(self->routed_mtx);
                        self->routed_paths.emplace_back(path_utf8);
                    }
                    ::PostThreadMessageW(self->main_thread_id, kWmThreadRoutedOpen, 0, 0);
                },
                &app);
        }
    }

    // 5. Initialize MemoryBudgetGovernor, 1+N lane-isolated JobScheduler, CodecRegistry & Thin RHI.
    app.services.governor = qv::core::CreateMemoryBudgetGovernor();
    const auto hw_mem = qv::pal::QueryHardwareMemory();
    // Pass 0 dedicated VRAM before Frame 0 (zero sync DXGI stall -> 384 MiB default);
    // D3D11RhiDevice refreshes GpuVramPool asynchronously once the adapter is created.
    app.services.governor->ConfigureForHardware(hw_mem.total_ram_bytes, 0ull);
    app.services.governor->RegisterPressureTrimmer(&qv::pal::TrimWin32HotVmemSlots, nullptr);

    app.services.scheduler = qv::core::CreateJobScheduler(0u);
    app.services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    app.services.rhi = qv::rhi::CreateD3D11RhiDevice(app.services.governor.get());
    app.services.app_ctx = &app;
    app.services.on_last_window_closed = [](void* ctx) {
        static_cast<MultiWindowApp*>(ctx)->PruneClosedAndCheckQuit();
    };

    // 6. Boot initial ViewerSession (Frame 0 GDI unveiling + async MINIMUM_POWER DComp takeover).
    auto first_session = qv::app::BootCreateViewerWindow(
        app.services, app.services.bench.input_path_utf8);
    if (!first_session) {
        if (app.services.bench.mode == qv::app::BenchMode::FirstFrame) {
            qv::app::WriteFirstFrameBenchJson(app.services.bench, "error", app.services.scheduler.get());
        }
        if (app.router) app.router->Shutdown();
        return 1;
    }
    app.sessions.push_back(std::move(first_session));

    // 7. Lightweight Win32 message pump.
    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr && msg.message == kWmThreadRoutedOpen) {
            app.DrainRoutedOpens();
            continue;
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    if (app.router) {
        app.router->Shutdown();
    }
    if (app.services.scheduler) {
        app.services.scheduler->CancelLane(qv::core::JobLane::InteractiveDecode);
        app.services.scheduler->CancelLane(qv::core::JobLane::PrefetchAndMip);
        app.services.scheduler->CancelLane(qv::core::JobLane::ThumbnailAndIo);
        app.services.scheduler->CancelLane(qv::core::JobLane::ComputeAndPlugin);
        app.services.scheduler->WaitAllIdle();
    }
    app.sessions.clear();
    if (app.services.plugin_host) {
        app.services.plugin_host->ShutdownAllSafe();
    }
    return static_cast<int>(msg.wParam);
}
