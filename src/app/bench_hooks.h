#pragma once
#include "qv_codecs/decoder.h"
#include "qv_core/config_store.h"
#include "qv_core/file_navigator.h"
#include "qv_core/memory_governor.h"
#include "qv_pal/platform.h"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::app {

enum class BenchMode : uint8_t {
    None = 0,
    FirstFrame = 1,
    Decode = 2,
    Flip = 3
};

struct ProcessMemCounters {
    uint64_t private_ws_bytes = 0;
    uint64_t working_set_bytes = 0;
    uint64_t peak_ws_bytes = 0;
    uint64_t private_commit_bytes = 0;
};

struct FlipStepMetric {
    int32_t            index = 0;
    std::string        file_utf8;
    double             commit_ms = 0.0;
    double             present_ms = 0.0;
    ProcessMemCounters mem{};
    bool               error = false;
};

struct BenchContext {
    BenchMode   mode = BenchMode::None;
    std::string config_path_utf8;
    std::string out_path_utf8;
    std::string input_path_utf8;
    std::string decode_mode = "full";
    int32_t     warmup_iters = 1;
    int32_t     measure_iters = 5;
    int32_t     flip_target_count = 70;

    uint64_t    qpc_freq = 0;
    uint64_t    t0_qpc = 0;
    uint64_t    t_main_qpc = 0;
    uint64_t    t_io_open_start_qpc = 0;
    uint64_t    t_io_open_end_qpc = 0;
    uint64_t    t_probe_start_qpc = 0;
    uint64_t    t_probe_end_qpc = 0;
    uint64_t    t_decode_start_qpc = 0;
    uint64_t    t_decode_end_qpc = 0;
    uint64_t    t_gpu_upload_start_qpc = 0;
    uint64_t    t_gpu_upload_end_qpc = 0;
    uint64_t    t_commit_qpc = 0;
    uint64_t    t_present_qpc = 0;
    uint64_t    t_frame0_present_qpc = 0;
    uint64_t    t_gpu_takeover_qpc = 0;
    double      color_scan_ms = 0.0;
    double      lut_bake_ms = 0.0;
    uint64_t    frame0_private_ws_bytes = 0;

    uint32_t    img_width = 0;
    uint32_t    img_height = 0;
    bool        is_titan = false;
    bool        is_webview_svg = false;
    std::string loader_name_utf8;

    bool        frame0_recorded = false;
    bool        first_frame_done = false;

    bool        flip_ready_for_settle = false;
    bool        flip_running = false;
    bool        flip_step_in_flight = false;
    int32_t     flip_completed = 0;
    uint64_t    flip_step_start_qpc = 0;
    std::string flip_step_file_utf8;
    std::vector<FlipStepMetric> flip_steps;
};

uint64_t QueryQpcNow() noexcept;
uint64_t QueryQpcFrequency() noexcept;
double QpcDeltaToMs(uint64_t start_qpc, uint64_t end_qpc, uint64_t freq) noexcept;
ProcessMemCounters SampleProcessMemory() noexcept;

void ParseBenchCommandLine(uint64_t t_main_qpc,
                           std::span<const std::string> args_utf8,
                           const qv::core::IFileSystem& fs,
                           BenchContext& out_ctx);

// Headless --bench-decode runner (zero HWND / zero D3D11 / zero DComp).
int RunHeadlessDecodeBenchmark(const BenchContext& ctx, qv::pal::IPlatform& platform);

void WriteFirstFrameBenchJson(const BenchContext& ctx, const char* status,
                              const qv::core::JobScheduler* scheduler = nullptr);
void WriteFlipBenchJson(const BenchContext& ctx, const char* status,
                        const qv::core::JobScheduler* scheduler = nullptr);

} // namespace qv::app
