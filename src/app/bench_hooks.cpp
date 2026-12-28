#define PSAPI_VERSION 2
#include "bench_hooks.h"
#include "viewer_media_bridge.h"
#include "viewer_plugin_decoder.h"
#include "qv_codecs/preview_extractor.h"
#include "qv_core/plugin_host.h"
#include "qv_core/str_util.h"
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>

namespace qv::app {

namespace {

bool ParseI64(std::string_view sv, int64_t& out) noexcept {
    if (sv.empty()) return false;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

void AppendJsonString(std::string& dst, std::string_view src) {
    dst.push_back('"');
    for (unsigned char c : src) {
        switch (c) {
            case '"':  dst += "\\\""; break;
            case '\\': dst += "\\\\"; break;
            case '\b': dst += "\\b"; break;
            case '\f': dst += "\\f"; break;
            case '\n': dst += "\\n"; break;
            case '\r': dst += "\\r"; break;
            case '\t': dst += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char esc[8]{};
                    std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned int>(c));
                    dst += esc;
                } else {
                    dst.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    dst.push_back('"');
}

bool WriteUtf8FileAtomic(std::string_view path_utf8, std::string_view content) noexcept {
    if (path_utf8.empty()) return false;
    const std::u16string wpath = qv::pal::Utf8ToUtf16(path_utf8);
    if (wpath.empty()) return false;

    HANDLE hf = ::CreateFileW(
        reinterpret_cast<const wchar_t*>(wpath.c_str()),
        GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;

    size_t off = 0;
    bool ok = true;
    while (off < content.size()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(content.size() - off, 64u * 1024u * 1024u));
        DWORD written = 0;
        if (!::WriteFile(hf, content.data() + off, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        off += written;
    }
    ::CloseHandle(hf);
    return ok;
}

std::string_view ExtractExtView(std::string_view path_utf8) noexcept {
    const size_t slash = path_utf8.find_last_of("\\/");
    const size_t dot = path_utf8.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
        return {};
    }
    return path_utf8.substr(dot);
}

} // namespace

uint64_t QueryQpcNow() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

uint64_t QueryQpcFrequency() noexcept {
    static uint64_t s_freq = 0;
    if (s_freq == 0) {
        LARGE_INTEGER li{};
        ::QueryPerformanceFrequency(&li);
        s_freq = static_cast<uint64_t>(li.QuadPart);
    }
    return s_freq;
}

double QpcDeltaToMs(uint64_t start_qpc, uint64_t end_qpc, uint64_t freq) noexcept {
    if (freq == 0 || end_qpc <= start_qpc) return 0.0;
    return static_cast<double>(end_qpc - start_qpc) * 1000.0 / static_cast<double>(freq);
}

ProcessMemCounters SampleProcessMemory() noexcept {
    ProcessMemCounters out{};
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (::K32GetProcessMemoryInfo(
            ::GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
            sizeof(pmc))) {
        out.working_set_bytes = static_cast<uint64_t>(pmc.WorkingSetSize);
        out.peak_ws_bytes = static_cast<uint64_t>(pmc.PeakWorkingSetSize);
        out.private_commit_bytes = static_cast<uint64_t>(pmc.PrivateUsage);
    }

    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    const uint64_t page_sz = si.dwPageSize ? static_cast<uint64_t>(si.dwPageSize) : 4096ull;

    size_t cap = 32768u;
    std::vector<uint8_t> buf;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const size_t bytes = sizeof(ULONG_PTR) + cap * sizeof(PSAPI_WORKING_SET_BLOCK);
        buf.assign(bytes, 0);
        auto* wsi = reinterpret_cast<PSAPI_WORKING_SET_INFORMATION*>(buf.data());
        if (::K32QueryWorkingSet(::GetCurrentProcess(), wsi, static_cast<DWORD>(bytes))) {
            uint64_t priv_pages = 0;
            for (ULONG_PTR i = 0; i < wsi->NumberOfEntries; ++i) {
                if (wsi->WorkingSetInfo[i].Shared == 0) {
                    ++priv_pages;
                }
            }
            out.private_ws_bytes = priv_pages * page_sz;
            break;
        }
        if (::GetLastError() != ERROR_BAD_LENGTH) break;
        cap = (wsi->NumberOfEntries > cap) ? (static_cast<size_t>(wsi->NumberOfEntries) + 4096u) : (cap * 2u);
    }

    if (out.private_ws_bytes == 0) {
        out.private_ws_bytes = out.private_commit_bytes;
    }
    return out;
}

void ParseBenchCommandLine(uint64_t t_main_qpc,
                           std::span<const std::string> args_utf8,
                           const qv::core::IFileSystem& fs,
                           BenchContext& out_ctx) {
    out_ctx = BenchContext{};
    out_ctx.t_main_qpc = t_main_qpc;
    out_ctx.qpc_freq = QueryQpcFrequency();

    std::vector<std::string_view> positional;
    for (size_t i = 1; i < args_utf8.size(); ++i) {
        const std::string_view a = args_utf8[i];
        if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-first-frame")) {
            out_ctx.mode = BenchMode::FirstFrame;
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-decode")) {
            out_ctx.mode = BenchMode::Decode;
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-flip") && i + 1 < args_utf8.size()) {
            out_ctx.mode = BenchMode::Flip;
            int64_t n = 70;
            if (ParseI64(args_utf8[++i], n) && n > 0) {
                out_ctx.flip_target_count = static_cast<int32_t>(n);
            }
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-decode-mode") && i + 1 < args_utf8.size()) {
            out_ctx.decode_mode = args_utf8[++i];
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-warmup") && i + 1 < args_utf8.size()) {
            int64_t w = 1;
            if (ParseI64(args_utf8[++i], w) && w >= 0) {
                out_ctx.warmup_iters = static_cast<int32_t>(w);
            }
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-iters") && i + 1 < args_utf8.size()) {
            int64_t it = 5;
            if (ParseI64(args_utf8[++i], it) && it > 0) {
                out_ctx.measure_iters = static_cast<int32_t>(it);
            }
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-t0-qpc") && i + 1 < args_utf8.size()) {
            int64_t q = 0;
            if (ParseI64(args_utf8[++i], q) && q > 0) {
                out_ctx.t0_qpc = static_cast<uint64_t>(q);
            }
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-config") && i + 1 < args_utf8.size()) {
            out_ctx.config_path_utf8 = args_utf8[++i];
        } else if (qv::core::EqualsIgnoreCaseAscii(a, "--bench-out") && i + 1 < args_utf8.size()) {
            out_ctx.out_path_utf8 = args_utf8[++i];
        } else if (!a.empty() && a[0] != '-') {
            positional.push_back(a);
        }
    }

    if (out_ctx.t0_qpc == 0) {
        out_ctx.t0_qpc = out_ctx.t_main_qpc;
    }

    if (!positional.empty()) {
        if (auto reassembled = qv::core::ReassembleUnquotedPath(positional, fs)) {
            out_ctx.input_path_utf8 = std::move(*reassembled);
        } else {
            out_ctx.input_path_utf8.assign(positional[0]);
        }
    }
}

int RunHeadlessDecodeBenchmark(const BenchContext& ctx, qv::pal::IPlatform& platform) {
    auto registry = qv::codecs::CreateDefaultCodecRegistry();
    const bool is_preview = qv::core::EqualsIgnoreCaseAscii(ctx.decode_mode, "preview");
    const std::string_view ext = ExtractExtView(ctx.input_path_utf8);

    std::string status = "error";
    std::string loader_name;
    uint32_t dec_w = 0, dec_h = 0, src_w = 0, src_h = 0;
    uint32_t hr_code = 0x80004005u;
    std::vector<double> iters_ms;

    std::vector<uint8_t> archive_img_bytes;
    std::string archive_img_ext;
    std::string_view effective_ext = ext;
    struct MemSrc final : public qv::core::IByteSource {
        std::span<const uint8_t> s;
        explicit MemSrc(std::span<const uint8_t> v) : s(v) {}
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
    std::unique_ptr<qv::core::IByteSource> src;
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".cbz") || qv::core::EqualsIgnoreCaseAscii(ext, ".zip") ||
        qv::core::EqualsIgnoreCaseAscii(ext, ".cbr") || qv::core::EqualsIgnoreCaseAscii(ext, ".rar")) {
        if (ViewerMediaBridge::TryOpenArchiveFirstImage(ctx.input_path_utf8, platform, archive_img_bytes, archive_img_ext)) {
            src = std::make_unique<MemSrc>(archive_img_bytes);
            effective_ext = archive_img_ext;
        }
    }
    if (!src) {
        src = platform.OpenByteSource(ctx.input_path_utf8, true);
    }
    const bool from_archive = !archive_img_bytes.empty();
    std::unique_ptr<qv::core::IPluginLoader> plugin_loader;
    std::unique_ptr<qv::core::IPluginHost> plugin_host;
    qv::core::ConfigStore bench_cfg;
    auto bench_fs = qv::pal::CreateWin32FileSystem();
    if (!ctx.config_path_utf8.empty()) {
        std::vector<uint8_t> cbytes;
        if (qv::pal::ReadWholeFileBytes(ctx.config_path_utf8, cbytes)) {
            (void)bench_cfg.LoadFromJsonBytes(cbytes);
        }
    }
    if (IsPluginEligibleExtension(effective_ext) && bench_fs) {
        plugin_loader = qv::pal::CreateWin32PluginLoader();
        if (plugin_loader) {
            plugin_host = qv::core::CreatePluginHost(plugin_loader.get(), bench_fs.get(), &bench_cfg);
            std::vector<qv::core::PluginRootDir> roots;
            std::string data_root;
            plugin_loader->ResolvePluginRoots(platform.ExeDirUtf8(), platform.IsPackagedMsix(),
                                              platform.IsPortableMode(), roots, data_root);
            (void)plugin_host->ScanManifestsStatic(roots, data_root, "en-US");
        }
    }
    const std::string_view plugin_path = from_archive ? std::string_view{} : std::string_view(ctx.input_path_utf8);
    if (src) {
        const auto probe = registry->DetectAndProbe(*src, effective_ext);
        loader_name.assign(probe.format_name);
        src_w = probe.width;
        src_h = probe.height;

        const int32_t total_runs = ctx.warmup_iters + ctx.measure_iters;
        iters_ms.reserve(static_cast<size_t>(ctx.measure_iters));

        for (int32_t r = 0; r < total_runs; ++r) {
            const uint64_t ts = QueryQpcNow();
            bool ok = false;
            bool capped = false;
            PluginDecodeMeta pmeta{};

            if (is_preview) {
                qv::codecs::PreviewRequest preq{};
                preq.target_max_edge = 320u;
                auto pres = qv::codecs::ExtractFastPreview(*src, effective_ext, preq);
                if (pres.has_value()) {
                    ok = true;
                    dec_w = pres->frame.width;
                    dec_h = pres->frame.height;
                    if (pres->frame.source_width > 0) src_w = pres->frame.source_width;
                    if (pres->frame.source_height > 0) src_h = pres->frame.source_height;
                } else if (pres.error() == qv::codecs::DecodeError::BudgetExceeded) {
                    capped = true;
                } else {
                    qv::codecs::DecodeRequest dreq{};
                    dreq.target_max_edge = 512u;
                    dreq.is_thumbnail = true;
                    dreq.allow_yuv_output = false;
                    auto dres = ViewerMediaBridge::DecodeWithPalFallback(
                        *registry, platform, *src, effective_ext, dreq,
                        plugin_host.get(), &bench_cfg, plugin_path, &pmeta);
                    if (dres.has_value()) {
                        ok = true;
                        dec_w = dres->width;
                        dec_h = dres->height;
                        if (dres->source_width > 0) src_w = dres->source_width;
                        if (dres->source_height > 0) src_h = dres->source_height;
                        if (pmeta.ok && !pmeta.loader_name.empty()) loader_name = pmeta.loader_name;
                    } else if (dres.error() == qv::codecs::DecodeError::BudgetExceeded) {
                        capped = true;
                    }
                }
            } else {
                qv::codecs::DecodeRequest dreq{};
                dreq.target_max_edge = 0u;
                dreq.allow_yuv_output = true;
                auto dres = ViewerMediaBridge::DecodeWithPalFallback(
                    *registry, platform, *src, effective_ext, dreq,
                    plugin_host.get(), &bench_cfg, plugin_path, &pmeta);
                if (dres.has_value()) {
                    ok = true;
                    dec_w = dres->width;
                    dec_h = dres->height;
                    src_w = dres->source_width ? dres->source_width : dres->width;
                    src_h = dres->source_height ? dres->source_height : dres->height;
                    if (pmeta.ok && !pmeta.loader_name.empty()) loader_name = pmeta.loader_name;
                } else if (dres.error() == qv::codecs::DecodeError::BudgetExceeded) {
                    capped = true;
                }
            }

            const uint64_t te = QueryQpcNow();
            if (capped) {
                status = "budget_capped";
                hr_code = 0;
                break;
            }
            if (!ok) {
                status = "error";
                break;
            }
            status = "ok";
            hr_code = 0;
            if (r >= ctx.warmup_iters) {
                iters_ms.push_back(QpcDeltaToMs(ts, te, ctx.qpc_freq));
            }
        }
    }

    const ProcessMemCounters mem = SampleProcessMemory();
    std::string json;
    json.reserve(1024);
    json += "{\n  \"status\": "; AppendJsonString(json, status);
    json += ",\n  \"decode_mode\": "; AppendJsonString(json, ctx.decode_mode);
    json += ",\n  \"loader_name\": "; AppendJsonString(json, loader_name);

    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
        ",\n  \"decoded_width\": %u,\n  \"decoded_height\": %u,\n"
        "  \"src_width\": %u,\n  \"src_height\": %u,\n  \"iterations_ms\": [",
        dec_w, dec_h, src_w, src_h);
    json += buf;

    for (size_t i = 0; i < iters_ms.size(); ++i) {
        char vbuf[48]{};
        std::snprintf(vbuf, sizeof(vbuf), "%s%.4f", (i == 0) ? "" : ", ", iters_ms[i]);
        json += vbuf;
    }
    std::snprintf(buf, sizeof(buf),
        "],\n  \"private_ws_bytes\": %llu,\n  \"working_set_bytes\": %llu,\n"
        "  \"peak_ws_bytes\": %llu,\n  \"private_commit_bytes\": %llu,\n  \"hr\": %u\n}\n",
        static_cast<unsigned long long>(mem.private_ws_bytes),
        static_cast<unsigned long long>(mem.working_set_bytes),
        static_cast<unsigned long long>(mem.peak_ws_bytes),
        static_cast<unsigned long long>(mem.private_commit_bytes),
        hr_code);
    json += buf;

    (void)WriteUtf8FileAtomic(ctx.out_path_utf8, json);
    return (status == "ok" || status == "budget_capped") ? 0 : 1;
}

void WriteFirstFrameBenchJson(const BenchContext& ctx, const char* status,
                              const qv::core::JobScheduler* scheduler) {
    const ProcessMemCounters mem = SampleProcessMemory();
    const qv::core::JobSchedulerStats sstats =
        scheduler ? scheduler->GetStats() : qv::core::JobSchedulerStats{};
    const double t0_to_main_ms = QpcDeltaToMs(ctx.t0_qpc, ctx.t_main_qpc, ctx.qpc_freq);
    const double io_open_map_ms = QpcDeltaToMs(ctx.t_io_open_start_qpc, ctx.t_io_open_end_qpc, ctx.qpc_freq);
    const double probe_header_ms = QpcDeltaToMs(ctx.t_probe_start_qpc, ctx.t_probe_end_qpc, ctx.qpc_freq);
    const double commit_ms = QpcDeltaToMs(ctx.t0_qpc, ctx.t_commit_qpc, ctx.qpc_freq);
    const double present_ms = QpcDeltaToMs(ctx.t0_qpc, ctx.t_present_qpc, ctx.qpc_freq);
    const double frame0_ms = QpcDeltaToMs(ctx.t0_qpc, ctx.t_frame0_present_qpc, ctx.qpc_freq);
    const double takeover_ms = QpcDeltaToMs(ctx.t0_qpc, ctx.t_gpu_takeover_qpc, ctx.qpc_freq);
    const double gpu_upload_ms = QpcDeltaToMs(ctx.t_gpu_upload_start_qpc, ctx.t_gpu_upload_end_qpc, ctx.qpc_freq);
    const double decode_ms = (ctx.t_decode_end_qpc > ctx.t_decode_start_qpc && ctx.t_decode_start_qpc > 0)
                                 ? QpcDeltaToMs(ctx.t_decode_start_qpc, ctx.t_decode_end_qpc, ctx.qpc_freq)
                                 : 0.0;

    std::string json;
    json.reserve(2048);
    json += "{\n  \"status\": "; AppendJsonString(json, status);
    json += ",\n  \"path\": "; AppendJsonString(json, ctx.input_path_utf8);
    json += ",\n  \"loader_name\": "; AppendJsonString(json, ctx.loader_name_utf8);

    char num[1536]{};
    std::snprintf(num, sizeof(num),
        ",\n  \"width\": %u,\n  \"height\": %u,\n"
        "  \"is_titan\": %s,\n  \"is_webview_svg\": %s,\n"
        "  \"qpc_freq\": %llu,\n  \"t0_qpc\": %llu,\n  \"t_main_qpc\": %llu,\n"
        "  \"t_decode_start_qpc\": %llu,\n  \"t_decode_end_qpc\": %llu,\n"
        "  \"t_commit_qpc\": %llu,\n  \"t_present_qpc\": %llu,\n"
        "  \"t_frame0_present_qpc\": %llu,\n  \"t_gpu_takeover_qpc\": %llu,\n"
        "  \"total_commit_ms\": %.4f,\n  \"total_present_ms\": %.4f,\n"
        "  \"t_frame0_present_ms\": %.4f,\n  \"t_gpu_takeover_ms\": %.4f,\n"
        "  \"decode_ms\": %.4f,\n"
        "  \"pipeline_stages_ms\": {\n"
        "    \"t0_to_main\": %.4f,\n"
        "    \"io_open_map\": %.4f,\n"
        "    \"probe_header\": %.4f,\n"
        "    \"decode\": %.4f,\n"
        "    \"color_scan\": %.4f,\n"
        "    \"lut_bake\": %.4f,\n"
        "    \"gpu_upload\": %.4f,\n"
        "    \"first_present\": %.4f,\n"
        "    \"gpu_takeover\": %.4f\n"
        "  },\n"
        "  \"scheduler_stats\": {\n"
        "    \"fast_thread_count\": %u,\n"
        "    \"heavy_thread_count\": %u,\n"
        "    \"dropped_stale_jobs\": %llu,\n"
        "    \"atomic_cancels\": %llu\n"
        "  },\n"
        "  \"frame0_private_ws_bytes\": %llu,\n"
        "  \"private_ws_bytes\": %llu,\n  \"working_set_bytes\": %llu,\n"
        "  \"peak_ws_bytes\": %llu,\n  \"private_commit_bytes\": %llu\n}\n",
        ctx.img_width, ctx.img_height,
        ctx.is_titan ? "true" : "false",
        ctx.is_webview_svg ? "true" : "false",
        static_cast<unsigned long long>(ctx.qpc_freq),
        static_cast<unsigned long long>(ctx.t0_qpc),
        static_cast<unsigned long long>(ctx.t_main_qpc),
        static_cast<unsigned long long>(ctx.t_decode_start_qpc),
        static_cast<unsigned long long>(ctx.t_decode_end_qpc),
        static_cast<unsigned long long>(ctx.t_commit_qpc),
        static_cast<unsigned long long>(ctx.t_present_qpc),
        static_cast<unsigned long long>(ctx.t_frame0_present_qpc),
        static_cast<unsigned long long>(ctx.t_gpu_takeover_qpc),
        commit_ms, present_ms, frame0_ms, takeover_ms, decode_ms,
        t0_to_main_ms, io_open_map_ms, probe_header_ms, decode_ms,
        ctx.color_scan_ms, ctx.lut_bake_ms, gpu_upload_ms, frame0_ms, takeover_ms,
        sstats.fast_thread_count, sstats.heavy_thread_count,
        static_cast<unsigned long long>(sstats.dropped_stale_jobs),
        static_cast<unsigned long long>(sstats.atomic_cancels),
        static_cast<unsigned long long>(ctx.frame0_private_ws_bytes),
        static_cast<unsigned long long>(mem.private_ws_bytes),
        static_cast<unsigned long long>(mem.working_set_bytes),
        static_cast<unsigned long long>(mem.peak_ws_bytes),
        static_cast<unsigned long long>(mem.private_commit_bytes));
    json += num;
    (void)WriteUtf8FileAtomic(ctx.out_path_utf8, json);
}

void WriteFlipBenchJson(const BenchContext& ctx, const char* status,
                        const qv::core::JobScheduler* scheduler) {
    const ProcessMemCounters final_mem = SampleProcessMemory();
    const qv::core::JobSchedulerStats sstats =
        scheduler ? scheduler->GetStats() : qv::core::JobSchedulerStats{};
    std::string json;
    json.reserve(8192);
    json += "{\n  \"status\": "; AppendJsonString(json, status);

    char hdr[768]{};
    std::snprintf(hdr, sizeof(hdr),
        ",\n  \"requested_flips\": %d,\n  \"completed_flips\": %zu,\n"
        "  \"final_private_ws_bytes\": %llu,\n  \"final_private_commit_bytes\": %llu,\n"
        "  \"peak_ws_bytes\": %llu,\n"
        "  \"scheduler_stats\": {\n"
        "    \"fast_thread_count\": %u,\n"
        "    \"heavy_thread_count\": %u,\n"
        "    \"dropped_stale_jobs\": %llu,\n"
        "    \"atomic_cancels\": %llu\n"
        "  },\n  \"steps\": [\n",
        ctx.flip_target_count,
        ctx.flip_steps.size(),
        static_cast<unsigned long long>(final_mem.private_ws_bytes),
        static_cast<unsigned long long>(final_mem.private_commit_bytes),
        static_cast<unsigned long long>(final_mem.peak_ws_bytes),
        sstats.fast_thread_count, sstats.heavy_thread_count,
        static_cast<unsigned long long>(sstats.dropped_stale_jobs),
        static_cast<unsigned long long>(sstats.atomic_cancels));
    json += hdr;

    for (size_t i = 0; i < ctx.flip_steps.size(); ++i) {
        const auto& s = ctx.flip_steps[i];
        char p1[96]{};
        std::snprintf(p1, sizeof(p1), "    { \"index\": %d, \"file\": ", s.index);
        json += p1;
        AppendJsonString(json, s.file_utf8);
        char p2[384]{};
        std::snprintf(p2, sizeof(p2),
            ", \"commit_ms\": %.4f, \"present_ms\": %.4f, "
            "\"private_ws_bytes\": %llu, \"private_commit_bytes\": %llu, "
            "\"peak_ws_bytes\": %llu, \"error\": %s }%s\n",
            s.commit_ms, s.present_ms,
            static_cast<unsigned long long>(s.mem.private_ws_bytes),
            static_cast<unsigned long long>(s.mem.private_commit_bytes),
            static_cast<unsigned long long>(s.mem.peak_ws_bytes),
            s.error ? "true" : "false",
            (i + 1 < ctx.flip_steps.size()) ? "," : "");
        json += p2;
    }
    json += "  ]\n}\n";
    (void)WriteUtf8FileAtomic(ctx.out_path_utf8, json);
}

} // namespace qv::app
