// QuickView v7.0 Standalone Raw Decode Reference Benchmark Tool
// Strictly isolated from QuickView7.exe (zero HWND / D3D11 / DComp / UI linkage).
// Measures pure I/O open+map, fast header probe, and raw codec decode latency.

#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_core/str_util.h"
#include "qv_pal/platform.h"
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

uint64_t QpcNow() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

uint64_t QpcFreq() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceFrequency(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

double QpcMs(uint64_t a, uint64_t b, uint64_t freq) noexcept {
    if (freq == 0 || b <= a) return 0.0;
    return static_cast<double>(b - a) * 1000.0 / static_cast<double>(freq);
}

std::string_view ExtView(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
        return {};
    }
    return p.substr(dot);
}

bool ParseInt(std::string_view sv, int& out) noexcept {
    if (sv.empty()) return false;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

void PrintJsonString(std::string_view s) {
    std::putchar('"');
    for (unsigned char c : s) {
        if (c == '"') std::fputs("\\\"", stdout);
        else if (c == '\\') std::fputs("\\\\", stdout);
        else if (c < 0x20u) std::printf("\\u%04x", static_cast<unsigned>(c));
        else std::putchar(static_cast<int>(c));
    }
    std::putchar('"');
}

} // namespace

int main() {
    qv::core::SetFrameAllocHooks(qv::pal::GetWin32FrameAllocHooks());
    const std::vector<std::string> args = qv::pal::GetProcessCommandLineArgsUtf8();

    std::string input_path;
    int warmup = 1;
    int iters = 3;
    int max_edge = 0;
    bool allow_yuv = false;

    for (size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--warmup" && i + 1 < args.size()) {
            (void)ParseInt(args[++i], warmup);
        } else if (a == "--iters" && i + 1 < args.size()) {
            (void)ParseInt(args[++i], iters);
        } else if (a == "--max-edge" && i + 1 < args.size()) {
            (void)ParseInt(args[++i], max_edge);
        } else if (a == "--allow-yuv") {
            allow_yuv = true;
        } else if (!a.empty() && a[0] != '-') {
            input_path = args[i];
        }
    }

    if (input_path.empty()) {
        std::fputs("Usage: QuickView7RawDecodeRef [--warmup N] [--iters N] [--max-edge PX] [--allow-yuv] <image_path>\n", stderr);
        return 2;
    }

    warmup = std::max(0, warmup);
    iters = std::max(1, iters);

    auto platform = qv::pal::CreateWin32Platform();
    auto codecs = qv::codecs::CreateDefaultCodecRegistry();
    const uint64_t freq = QpcFreq();
    const std::string_view ext = ExtView(input_path);
    const bool use_mmap = !qv::core::EqualsIgnoreCaseAscii(ext, ".jxl");

    const uint64_t t_io0 = QpcNow();
    auto src = platform->OpenByteSource(input_path, use_mmap);
    const uint64_t t_io1 = QpcNow();
    if (!src) {
        std::fputs("{\"status\":\"open_failed\"}\n", stdout);
        return 1;
    }

    const uint64_t t_pr0 = QpcNow();
    const auto fast = qv::codecs::ProbeImageHeaderFast(*src, ext);
    const auto probe = codecs->DetectAndProbe(*src, ext);
    const uint64_t t_pr1 = QpcNow();

    std::vector<double> dec_ms;
    dec_ms.reserve(static_cast<size_t>(iters));
    uint32_t out_w = 0, out_h = 0;
    uint32_t src_w = probe.width ? probe.width : fast.width;
    uint32_t src_h = probe.height ? probe.height : fast.height;
    std::string status = "error";

    for (int r = 0; r < warmup + iters; ++r) {
        qv::codecs::DecodeRequest req{};
        req.target_max_edge = static_cast<uint32_t>(std::max(0, max_edge));
        req.allow_yuv_output = allow_yuv;
        req.fast_first_frame_preview = (max_edge > 0);

        const uint64_t td0 = QpcNow();
        auto res = codecs->DecodeAuto(*src, ext, req);
        const uint64_t td1 = QpcNow();

        if (!res.has_value()) {
            if (res.error() == qv::codecs::DecodeError::BudgetExceeded) {
                status = "budget_capped";
            } else {
                status = "decode_failed";
            }
            break;
        }
        status = "ok";
        out_w = res->width;
        out_h = res->height;
        if (res->source_width > 0) src_w = res->source_width;
        if (res->source_height > 0) src_h = res->source_height;
        if (r >= warmup) {
            dec_ms.push_back(QpcMs(td0, td1, freq));
        }
    }

    std::sort(dec_ms.begin(), dec_ms.end());
    const double med = dec_ms.empty() ? 0.0 : dec_ms[dec_ms.size() / 2u];

    std::fputs("{\"status\":", stdout);
    PrintJsonString(status);
    std::fputs(",\"path\":", stdout);
    PrintJsonString(input_path);
    std::fputs(",\"loader_name\":", stdout);
    PrintJsonString(probe.format_name);
    std::printf(
        ",\"size_bytes\":%llu,\"src_width\":%u,\"src_height\":%u,\"out_width\":%u,\"out_height\":%u,"
        "\"io_open_map_ms\":%.4f,\"probe_header_ms\":%.4f,\"decode_median_ms\":%.4f,\"iterations_ms\":[",
        static_cast<unsigned long long>(src->Size()),
        src_w, src_h, out_w, out_h,
        QpcMs(t_io0, t_io1, freq),
        QpcMs(t_pr0, t_pr1, freq),
        med);
    for (size_t i = 0; i < dec_ms.size(); ++i) {
        std::printf("%s%.4f", (i == 0) ? "" : ",", dec_ms[i]);
    }
    std::fputs("]}\n", stdout);
    return (status == "ok" || status == "budget_capped") ? 0 : 1;
}
