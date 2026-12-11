#include "qv_pal/platform.h"
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

namespace qv::pal {

std::vector<std::string> ParseCommandLineUtf8(std::u16string_view raw) {
    std::vector<std::string> args;
    size_t i = 0;
    const size_t n = raw.size();

    while (i < n && (raw[i] == u' ' || raw[i] == u'\t')) {
        ++i;
    }
    if (i >= n) return args;

    // Parse argv[0] (executable path): quotes do not apply backslash-escaping rules in Win32 argv[0].
    {
        std::u16string arg0;
        bool in_quotes = false;
        while (i < n) {
            const char16_t c = raw[i];
            if (c == u'"') {
                in_quotes = !in_quotes;
                ++i;
                continue;
            }
            if (!in_quotes && (c == u' ' || c == u'\t')) {
                break;
            }
            arg0.push_back(c);
            ++i;
        }
        args.push_back(Utf16ToUtf8(arg0));
    }

    // Parse remaining arguments following standard CommandLineToArgvW backslash/quote rules.
    while (i < n) {
        while (i < n && (raw[i] == u' ' || raw[i] == u'\t')) {
            ++i;
        }
        if (i >= n) break;

        std::u16string cur;
        bool in_quotes = false;
        while (i < n) {
            size_t num_slashes = 0;
            while (i < n && raw[i] == u'\\') {
                ++num_slashes;
                ++i;
            }
            if (i < n && raw[i] == u'"') {
                cur.append(num_slashes / 2, u'\\');
                if ((num_slashes & 1u) == 0u) {
                    if (in_quotes && i + 1 < n && raw[i + 1] == u'"') {
                        cur.push_back(u'"');
                        ++i;
                    } else {
                        in_quotes = !in_quotes;
                    }
                } else {
                    cur.push_back(u'"');
                }
                ++i;
                continue;
            }
            cur.append(num_slashes, u'\\');
            if (i >= n) break;
            if (!in_quotes && (raw[i] == u' ' || raw[i] == u'\t')) {
                break;
            }
            cur.push_back(raw[i]);
            ++i;
        }
        args.push_back(Utf16ToUtf8(cur));
    }
    return args;
}

std::vector<std::string> GetProcessCommandLineArgsUtf8() {
    const wchar_t* cmd = ::GetCommandLineW();
    if (!cmd) return {};
    return ParseCommandLineUtf8(
        std::u16string_view(reinterpret_cast<const char16_t*>(cmd)));
}

namespace {

constexpr DWORD kPipeBufBytes = 8192u;
constexpr DWORD kRouteTimeoutMs = 1500u;
constexpr int   kRouteRetries = 3;
constexpr DWORD kRouteRetrySleepMs = 80u;

struct RouteWireHeader {
    uint64_t fg_hwnd_val = 0;
    uint32_t utf8_len = 0;
    uint32_t magic = 0x51563752u; // 'QV7R'
};

bool QueryIsPackagedFast() noexcept {
    using PFN_GetCurrentPackageFullName = LONG(WINAPI*)(UINT32*, PWSTR);
    HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
    if (!k32) return false;
    auto fn = reinterpret_cast<PFN_GetCurrentPackageFullName>(
        reinterpret_cast<void*>(::GetProcAddress(k32, "GetCurrentPackageFullName")));
    if (!fn) return false;
    UINT32 len = 0;
    return fn(&len, nullptr) != 15700L;
}

class Win32ProcessRouter final : public IProcessRouter {
public:
    explicit Win32ProcessRouter(std::string_view tag) {
        DWORD session_id = 0;
        ::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
        const char* pkg = QueryIsPackagedFast() ? "_MSIX" : "";

        char m_utf8[256]{};
        std::snprintf(m_utf8, sizeof(m_utf8), "Local\\%.*s%s_Master_S%lu",
                      static_cast<int>(tag.size()), tag.data(), pkg,
                      static_cast<unsigned long>(session_id));
        mutex_name_ = Utf8ToUtf16(m_utf8);

        char p_utf8[256]{};
        std::snprintf(p_utf8, sizeof(p_utf8), "\\\\.\\pipe\\%.*s%s_Route_S%lu",
                      static_cast<int>(tag.size()), tag.data(), pkg,
                      static_cast<unsigned long>(session_id));
        pipe_name_ = Utf8ToUtf16(p_utf8);
    }

    ~Win32ProcessRouter() override { Shutdown(); }

    RouteOutcome TryRoute(bool single_instance_enabled, std::string_view path_utf8) override {
        if (!single_instance_enabled) {
            return RouteOutcome::Independent;
        }

        HANDLE mtx = ::CreateMutexW(
            nullptr, TRUE, reinterpret_cast<const wchar_t*>(mutex_name_.c_str()));
        if (!mtx) {
            return RouteOutcome::Independent;
        }
        if (::GetLastError() != ERROR_ALREADY_EXISTS) {
            master_mutex_ = mtx;
            return RouteOutcome::BecameMaster;
        }

        // Master already exists: forward payload and delegate foreground right (audit 01#4).
        ::CloseHandle(mtx);

        HWND fg = ::GetForegroundWindow();
        if (!fg) fg = ::GetShellWindow();

        std::vector<uint8_t> packet(sizeof(RouteWireHeader) + path_utf8.size());
        RouteWireHeader hdr{};
        hdr.fg_hwnd_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fg));
        hdr.utf8_len = static_cast<uint32_t>(path_utf8.size());
        std::memcpy(packet.data(), &hdr, sizeof(hdr));
        if (!path_utf8.empty()) {
            std::memcpy(packet.data() + sizeof(hdr), path_utf8.data(), path_utf8.size());
        }

        const auto* wpipe = reinterpret_cast<const wchar_t*>(pipe_name_.c_str());
        for (int attempt = 0; attempt < kRouteRetries; ++attempt) {
            if (!::WaitNamedPipeW(wpipe, kRouteTimeoutMs)) {
                ::Sleep(kRouteRetrySleepMs);
                continue;
            }
            HANDLE hp = ::CreateFileW(wpipe, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hp == INVALID_HANDLE_VALUE) {
                ::Sleep(kRouteRetrySleepMs);
                continue;
            }
            DWORD written = 0;
            const BOOL ok = ::WriteFile(
                hp, packet.data(), static_cast<DWORD>(packet.size()), &written, nullptr);
            ::FlushFileBuffers(hp);
            ::CloseHandle(hp);
            if (!ok || written != packet.size()) {
                continue;
            }

            // Transfer foreground activation permission and clear IDC_APPSTARTING cursor (audit 01#4).
            ::AllowSetForegroundWindow(ASFW_ANY);
            MSG msg{};
            ::PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
            return RouteOutcome::RoutedToMaster;
        }

        return RouteOutcome::Independent;
    }

    bool StartMasterServer(
        void (*on_routed_path)(void* ctx, std::string_view path_utf8, uint64_t fg_caller_hwnd),
        void* ctx) override {
        if (!on_routed_path || server_thread_.joinable()) return false;

        stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        connect_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_event_ || !connect_event_) {
            Shutdown();
            return false;
        }

        on_routed_ = on_routed_path;
        user_ctx_ = ctx;
        stop_requested_.store(false, std::memory_order_release);
        server_thread_ = std::thread([this]() { ServerLoop(); });
        return true;
    }

    void Shutdown() noexcept override {
        stop_requested_.store(true, std::memory_order_release);
        if (stop_event_) ::SetEvent(stop_event_);
        if (server_thread_.joinable()) {
            server_thread_.join();
        }
        if (connect_event_) {
            ::CloseHandle(connect_event_);
            connect_event_ = nullptr;
        }
        if (stop_event_) {
            ::CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
        if (master_mutex_) {
            ::ReleaseMutex(master_mutex_);
            ::CloseHandle(master_mutex_);
            master_mutex_ = nullptr;
        }
        on_routed_ = nullptr;
        user_ctx_ = nullptr;
    }

private:
    void ServerLoop() noexcept {
        const auto* wpipe = reinterpret_cast<const wchar_t*>(pipe_name_.c_str());
        uint8_t buf[kPipeBufBytes];

        while (!stop_requested_.load(std::memory_order_acquire)) {
            HANDLE hp = ::CreateNamedPipeW(
                wpipe,
                PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                PIPE_UNLIMITED_INSTANCES,
                0,
                kPipeBufBytes,
                0,
                nullptr);
            if (hp == INVALID_HANDLE_VALUE) {
                ::Sleep(50);
                continue;
            }

            ::ResetEvent(connect_event_);
            OVERLAPPED ov{};
            ov.hEvent = connect_event_;
            const BOOL conn = ::ConnectNamedPipe(hp, &ov);
            if (!conn) {
                const DWORD err = ::GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE waits[2] = {stop_event_, connect_event_};
                    const DWORD w = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    if (w == WAIT_OBJECT_0 || stop_requested_.load(std::memory_order_acquire)) {
                        ::CancelIoEx(hp, &ov);
                        DWORD dummy = 0;
                        (void)::GetOverlappedResult(hp, &ov, &dummy, TRUE);
                        ::CloseHandle(hp);
                        break;
                    }
                    DWORD dummy = 0;
                    if (!::GetOverlappedResult(hp, &ov, &dummy, FALSE)) {
                        ::CloseHandle(hp);
                        continue;
                    }
                } else if (err != ERROR_PIPE_CONNECTED) {
                    ::CloseHandle(hp);
                    ::Sleep(25);
                    continue;
                }
            }

            ::ResetEvent(connect_event_);
            OVERLAPPED rov{};
            rov.hEvent = connect_event_;
            DWORD got = 0;
            BOOL rd = ::ReadFile(hp, buf, sizeof(buf), &got, &rov);
            if (!rd && ::GetLastError() == ERROR_IO_PENDING) {
                HANDLE waits[2] = {stop_event_, connect_event_};
                if (::WaitForMultipleObjects(2, waits, FALSE, 1500) == WAIT_OBJECT_0 + 1) {
                    rd = ::GetOverlappedResult(hp, &rov, &got, FALSE);
                    if (!rd && ::GetLastError() == ERROR_IO_INCOMPLETE) {
                        ::CancelIoEx(hp, &rov);
                        DWORD dummy = 0;
                        (void)::GetOverlappedResult(hp, &rov, &dummy, TRUE);
                    }
                } else {
                    ::CancelIoEx(hp, &rov);
                    DWORD dummy = 0;
                    (void)::GetOverlappedResult(hp, &rov, &dummy, TRUE);
                }
            }
            ::DisconnectNamedPipe(hp);
            ::CloseHandle(hp);

            if (rd && got >= sizeof(RouteWireHeader)) {
                RouteWireHeader hdr{};
                std::memcpy(&hdr, buf, sizeof(hdr));
                if (hdr.magic == 0x51563752u &&
                    sizeof(hdr) + hdr.utf8_len <= got &&
                    on_routed_) {
                    const std::string_view pview(
                        reinterpret_cast<const char*>(buf + sizeof(hdr)), hdr.utf8_len);
                    on_routed_(user_ctx_, pview, hdr.fg_hwnd_val);
                }
            }
        }
    }

    std::u16string    mutex_name_;
    std::u16string    pipe_name_;
    HANDLE            master_mutex_ = nullptr;
    HANDLE            stop_event_ = nullptr;
    HANDLE            connect_event_ = nullptr;
    std::atomic<bool> stop_requested_{false};
    void (*on_routed_)(void* ctx, std::string_view path_utf8, uint64_t fg_hwnd) = nullptr;
    void*             user_ctx_ = nullptr;
    std::thread       server_thread_;
};

} // namespace

std::unique_ptr<IProcessRouter> CreateWin32ProcessRouter(std::string_view pipe_tag) {
    return std::make_unique<Win32ProcessRouter>(pipe_tag);
}

} // namespace qv::pal
