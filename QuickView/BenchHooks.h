// BenchHooks.h - Zero-overhead benchmark harness hooks for QuickView
#pragma once

#include <windows.h>
#include <psapi.h>
#include <dwmapi.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace QuickView::Bench {

enum class BenchMode : uint8_t {
    None = 0,
    FirstFrame,
    Decode,
    Flip
};

struct MemorySnapshot {
    uint64_t privateWsBytes = 0;
    uint64_t workingSetBytes = 0;
    uint64_t peakWsBytes = 0;
    uint64_t privateCommitBytes = 0;
};

struct FlipStepRecord {
    int index = 0;
    std::string fileUtf8;
    double commitMs = 0.0;
    double presentMs = 0.0;
    MemorySnapshot mem{};
    bool error = false;
};

struct BenchState {
    BenchMode mode = BenchMode::None;
    std::wstring configPath;
    std::wstring outPath;
    std::wstring inputPath;
    std::string decodeMode = "full";
    int warmupIters = 1;
    int measureIters = 5;
    int flipTargetCount = 70;

    uint64_t qpcFreq = 0;
    uint64_t t0Qpc = 0;
    uint64_t tMainQpc = 0;
    uint64_t tDecodeStartQpc = 0;
    uint64_t tDecodeEndQpc = 0;
    uint64_t tCommitQpc = 0;
    uint64_t tPresentQpc = 0;

    uint32_t width = 0;
    uint32_t height = 0;
    bool isTitan = false;
    bool isWebViewSvg = false;
    std::string loaderNameUtf8;

    bool firstFramePendingOnPaint = false;
    bool firstFrameDone = false;

    // Flip benchmark state
    bool flipSequenceStarted = false;
    bool flipWaitingImageEvent = false;
    bool flipPendingOnPaint = false;
    int flipDoneCount = 0;
    uint64_t currentFlipStartQpc = 0;
    uint64_t expectedFlipImageId = 0;
    std::string currentFlipFileUtf8;
    bool currentFlipError = false;
    std::vector<FlipStepRecord> flipSteps;
};

inline BenchState& State() noexcept {
    static BenchState s_state;
    return s_state;
}

inline bool IsActive() noexcept {
    return State().mode != BenchMode::None;
}

inline uint64_t QueryQpc() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

inline uint64_t QueryQpcFreq() noexcept {
    auto& st = State();
    if (st.qpcFreq == 0) {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        st.qpcFreq = static_cast<uint64_t>(li.QuadPart);
    }
    return st.qpcFreq;
}

inline double QpcDeltaMs(uint64_t startQpc, uint64_t endQpc) noexcept {
    const uint64_t freq = QueryQpcFreq();
    if (freq == 0 || endQpc <= startQpc) return 0.0;
    return static_cast<double>(endQpc - startQpc) * 1000.0 / static_cast<double>(freq);
}

inline std::string WideToUtf8Bench(std::wstring_view w) {
    if (w.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline void AppendJsonEscaped(std::string& dst, std::string_view src) {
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
                if (c < 0x20) {
                    char buf[8]{};
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    dst += buf;
                } else {
                    dst.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    dst.push_back('"');
}

inline bool WriteUtf8File(const std::wstring& path, std::string_view content) noexcept {
    if (path.empty()) return false;
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    const char* ptr = content.data();
    size_t remaining = content.size();
    bool ok = true;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>((remaining > 0x40000000ULL) ? 0x40000000ULL : remaining);
        DWORD written = 0;
        if (!WriteFile(hFile, ptr, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }
    CloseHandle(hFile);
    return ok;
}

inline MemorySnapshot SampleMemory() noexcept {
    MemorySnapshot snap{};
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        snap.workingSetBytes = static_cast<uint64_t>(pmc.WorkingSetSize);
        snap.peakWsBytes = static_cast<uint64_t>(pmc.PeakWorkingSetSize);
        snap.privateCommitBytes = static_cast<uint64_t>(pmc.PrivateUsage);
    }

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uint64_t pageSize = si.dwPageSize ? static_cast<uint64_t>(si.dwPageSize) : 4096ULL;

    size_t capacity = 32768;
    std::vector<uint8_t> buffer;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const size_t bytes = sizeof(ULONG_PTR) + capacity * sizeof(PSAPI_WORKING_SET_EX_INFORMATION);
        buffer.assign(bytes, 0);
        // QueryWorkingSetEx takes an array of PSAPI_WORKING_SET_EX_INFORMATION directly (not a header count struct),
        // whereas QueryWorkingSet fills PSAPI_WORKING_SET_INFORMATION { ULONG_PTR NumberOfEntries; ... }.
        auto* wsInfo = reinterpret_cast<PSAPI_WORKING_SET_INFORMATION*>(buffer.data());
        if (QueryWorkingSet(GetCurrentProcess(), wsInfo, static_cast<DWORD>(bytes))) {
            uint64_t privatePages = 0;
            const ULONG_PTR count = wsInfo->NumberOfEntries;
            for (ULONG_PTR i = 0; i < count; ++i) {
                if (wsInfo->WorkingSetInfo[i].Shared == 0) {
                    ++privatePages;
                }
            }
            snap.privateWsBytes = privatePages * pageSize;
            break;
        }
        if (GetLastError() != ERROR_BAD_LENGTH) {
            break;
        }
        capacity = (wsInfo->NumberOfEntries > capacity) ? (static_cast<size_t>(wsInfo->NumberOfEntries) + 4096) : (capacity * 2);
    }

    if (snap.privateWsBytes == 0) {
        snap.privateWsBytes = snap.privateCommitBytes;
    }
    return snap;
}

inline bool ParseSigned64(const wchar_t* s, int64_t& out) noexcept {
    if (!s || s[0] == L'\0') return false;
    wchar_t* end = nullptr;
    const long long val = _wcstoi64(s, &end, 10);
    if (end == s || (end && *end != L'\0')) return false;
    out = static_cast<int64_t>(val);
    return true;
}

inline void ParseArgs(int argc, const wchar_t* const* argv) noexcept {
    auto& st = State();
    st.tMainQpc = QueryQpc();
    QueryQpcFreq();

    if (!argv || argc <= 1) return;

    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        if (_wcsicmp(argv[i], L"--bench-first-frame") == 0) {
            st.mode = BenchMode::FirstFrame;
        } else if (_wcsicmp(argv[i], L"--bench-decode") == 0) {
            st.mode = BenchMode::Decode;
        } else if (_wcsicmp(argv[i], L"--bench-flip") == 0 && i + 1 < argc && argv[i + 1]) {
            st.mode = BenchMode::Flip;
            int64_t n = 70;
            if (ParseSigned64(argv[++i], n) && n > 0) {
                st.flipTargetCount = static_cast<int>(n);
            }
        } else if (_wcsicmp(argv[i], L"--bench-decode-mode") == 0 && i + 1 < argc && argv[i + 1]) {
            st.decodeMode = WideToUtf8Bench(argv[++i]);
        } else if (_wcsicmp(argv[i], L"--bench-warmup") == 0 && i + 1 < argc && argv[i + 1]) {
            int64_t w = 1;
            if (ParseSigned64(argv[++i], w) && w >= 0) {
                st.warmupIters = static_cast<int>(w);
            }
        } else if (_wcsicmp(argv[i], L"--bench-iters") == 0 && i + 1 < argc && argv[i + 1]) {
            int64_t it = 5;
            if (ParseSigned64(argv[++i], it) && it > 0) {
                st.measureIters = static_cast<int>(it);
            }
        } else if (_wcsicmp(argv[i], L"--bench-t0-qpc") == 0 && i + 1 < argc && argv[i + 1]) {
            int64_t q = 0;
            if (ParseSigned64(argv[++i], q) && q > 0) {
                st.t0Qpc = static_cast<uint64_t>(q);
            }
        } else if (_wcsicmp(argv[i], L"--bench-config") == 0 && i + 1 < argc && argv[i + 1]) {
            st.configPath = argv[++i];
        } else if (_wcsicmp(argv[i], L"--bench-out") == 0 && i + 1 < argc && argv[i + 1]) {
            st.outPath = argv[++i];
        } else if (argv[i][0] != L'-') {
            st.inputPath = argv[i];
        }
    }

    if (st.t0Qpc == 0) {
        st.t0Qpc = st.tMainQpc;
    }
}

inline void WriteFirstFrameResult(const char* status, const std::wstring& path, const MemorySnapshot& mem) {
    const auto& st = State();
    std::string json;
    json.reserve(1024);
    char numBuf[1024]{};

    json += "{\n";
    json += "  \"status\": "; AppendJsonEscaped(json, status); json += ",\n";
    json += "  \"path\": "; AppendJsonEscaped(json, WideToUtf8Bench(path)); json += ",\n";
    json += "  \"loader_name\": "; AppendJsonEscaped(json, st.loaderNameUtf8); json += ",\n";

    snprintf(numBuf, sizeof(numBuf),
        "  \"width\": %u,\n"
        "  \"height\": %u,\n"
        "  \"is_titan\": %s,\n"
        "  \"is_webview_svg\": %s,\n"
        "  \"qpc_freq\": %llu,\n"
        "  \"t0_qpc\": %llu,\n"
        "  \"t_main_qpc\": %llu,\n"
        "  \"t_decode_start_qpc\": %llu,\n"
        "  \"t_decode_end_qpc\": %llu,\n"
        "  \"t_commit_qpc\": %llu,\n"
        "  \"t_present_qpc\": %llu,\n"
        "  \"total_commit_ms\": %.4f,\n"
        "  \"total_present_ms\": %.4f,\n"
        "  \"decode_ms\": %.4f,\n"
        "  \"private_ws_bytes\": %llu,\n"
        "  \"working_set_bytes\": %llu,\n"
        "  \"peak_ws_bytes\": %llu,\n"
        "  \"private_commit_bytes\": %llu\n",
        st.width,
        st.height,
        st.isTitan ? "true" : "false",
        st.isWebViewSvg ? "true" : "false",
        static_cast<unsigned long long>(st.qpcFreq),
        static_cast<unsigned long long>(st.t0Qpc),
        static_cast<unsigned long long>(st.tMainQpc),
        static_cast<unsigned long long>(st.tDecodeStartQpc),
        static_cast<unsigned long long>(st.tDecodeEndQpc),
        static_cast<unsigned long long>(st.tCommitQpc),
        static_cast<unsigned long long>(st.tPresentQpc),
        QpcDeltaMs(st.t0Qpc, st.tCommitQpc),
        QpcDeltaMs(st.t0Qpc, st.tPresentQpc),
        (st.tDecodeEndQpc > st.tDecodeStartQpc && st.tDecodeStartQpc > 0) ? QpcDeltaMs(st.tDecodeStartQpc, st.tDecodeEndQpc) : 0.0,
        static_cast<unsigned long long>(mem.privateWsBytes),
        static_cast<unsigned long long>(mem.workingSetBytes),
        static_cast<unsigned long long>(mem.peakWsBytes),
        static_cast<unsigned long long>(mem.privateCommitBytes));
    json += numBuf;
    json += "}\n";

    WriteUtf8File(st.outPath, json);
}

inline void WriteFlipResult(const char* status) {
    const auto& st = State();
    const MemorySnapshot finalMem = SampleMemory();
    std::string json;
    json.reserve(8192);
    char numBuf[1024]{};

    json += "{\n";
    json += "  \"status\": "; AppendJsonEscaped(json, status); json += ",\n";
    snprintf(numBuf, sizeof(numBuf),
        "  \"requested_flips\": %d,\n"
        "  \"completed_flips\": %zu,\n"
        "  \"final_private_ws_bytes\": %llu,\n"
        "  \"final_private_commit_bytes\": %llu,\n"
        "  \"peak_ws_bytes\": %llu,\n"
        "  \"steps\": [\n",
        st.flipTargetCount,
        st.flipSteps.size(),
        static_cast<unsigned long long>(finalMem.privateWsBytes),
        static_cast<unsigned long long>(finalMem.privateCommitBytes),
        static_cast<unsigned long long>(finalMem.peakWsBytes));
    json += numBuf;

    for (size_t i = 0; i < st.flipSteps.size(); ++i) {
        const auto& s = st.flipSteps[i];
        json += "    { \"index\": ";
        snprintf(numBuf, sizeof(numBuf), "%d, \"file\": ", s.index);
        json += numBuf;
        AppendJsonEscaped(json, s.fileUtf8);
        snprintf(numBuf, sizeof(numBuf),
            ", \"commit_ms\": %.4f, \"present_ms\": %.4f, \"private_ws_bytes\": %llu, \"private_commit_bytes\": %llu, \"peak_ws_bytes\": %llu, \"error\": %s }",
            s.commitMs,
            s.presentMs,
            static_cast<unsigned long long>(s.mem.privateWsBytes),
            static_cast<unsigned long long>(s.mem.privateCommitBytes),
            static_cast<unsigned long long>(s.mem.peakWsBytes),
            s.error ? "true" : "false");
        json += numBuf;
        if (i + 1 < st.flipSteps.size()) json += ",";
        json += "\n";
    }
    json += "  ]\n}\n";
    WriteUtf8File(st.outPath, json);
}

} // namespace QuickView::Bench
