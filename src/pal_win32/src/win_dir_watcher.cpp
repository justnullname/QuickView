#include "qv_pal/platform.h"
#include <windows.h>
#include <atomic>
#include <thread>

namespace qv::pal {

namespace {

constexpr uint32_t kDebounceWindowMs = 300u;

class Win32FileWatcher final : public IFileWatcher {
public:
    Win32FileWatcher() = default;
    ~Win32FileWatcher() override { Stop(); }

    bool WatchDirectory(std::string_view dir_utf8,
                        void (*on_debounced_change)(void* ctx), void* ctx) override {
        Stop();
        if (dir_utf8.empty() || !on_debounced_change) return false;

        const std::u16string wdir = Utf8ToUtf16(dir_utf8);
        if (wdir.empty()) return false;

        HANDLE dir_handle = ::CreateFileW(
            reinterpret_cast<const wchar_t*>(wdir.c_str()),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (dir_handle == INVALID_HANDLE_VALUE) {
            return false;
        }

        HANDLE stop_evt = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE io_evt = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_evt || !io_evt) {
            if (stop_evt) ::CloseHandle(stop_evt);
            if (io_evt) ::CloseHandle(io_evt);
            ::CloseHandle(dir_handle);
            return false;
        }

        dir_handle_ = dir_handle;
        stop_event_ = stop_evt;
        io_event_ = io_evt;
        callback_ = on_debounced_change;
        user_ctx_ = ctx;
        stop_requested_.store(false, std::memory_order_release);

        worker_ = std::thread([this]() { WorkerLoop(); });
        return true;
    }

    void SuppressSelfEchoMs(uint32_t window_ms) noexcept override {
        const uint64_t until = SteadyClockMs() + window_ms;
        suppress_until_ms_.store(until, std::memory_order_release);
    }

    void Stop() noexcept override {
        stop_requested_.store(true, std::memory_order_release);
        if (stop_event_) {
            ::SetEvent(stop_event_);
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        if (dir_handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(dir_handle_);
            dir_handle_ = INVALID_HANDLE_VALUE;
        }
        if (io_event_) {
            ::CloseHandle(io_event_);
            io_event_ = nullptr;
        }
        if (stop_event_) {
            ::CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
        callback_ = nullptr;
        user_ctx_ = nullptr;
    }

private:
    void WorkerLoop() noexcept {
        alignas(DWORD) uint8_t notify_buf[8192];
        bool pending_debounce = false;
        uint64_t last_change_ms = 0;
        bool io_armed = false;
        OVERLAPPED ov{};

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!io_armed) {
                ::ResetEvent(io_event_);
                ov = OVERLAPPED{};
                ov.hEvent = io_event_;
                DWORD unused = 0;
                const BOOL ok = ::ReadDirectoryChangesW(
                    dir_handle_,
                    notify_buf,
                    sizeof(notify_buf),
                    FALSE, // Non-recursive single directory level (audit 01 §1.2)
                    FILE_NOTIFY_CHANGE_FILE_NAME,
                    &unused,
                    &ov,
                    nullptr);
                if (!ok && ::GetLastError() != ERROR_IO_PENDING) {
                    break;
                }
                io_armed = true;
            }

            DWORD timeout_ms = INFINITE;
            if (pending_debounce) {
                const uint64_t now = SteadyClockMs();
                const uint64_t elapsed = (now >= last_change_ms) ? (now - last_change_ms) : 0;
                timeout_ms = (elapsed >= kDebounceWindowMs)
                                 ? 0
                                 : static_cast<DWORD>(kDebounceWindowMs - elapsed);
            }

            HANDLE handles[2] = {stop_event_, io_event_};
            const DWORD wait_rc = ::WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
            if (wait_rc == WAIT_OBJECT_0) {
                break;
            }
            if (wait_rc == WAIT_OBJECT_0 + 1) {
                DWORD transferred = 0;
                const BOOL got = ::GetOverlappedResult(dir_handle_, &ov, &transferred, FALSE);
                if (!got && ::GetLastError() == ERROR_IO_INCOMPLETE) {
                    continue;
                }
                io_armed = false;
                if (got && transferred > 0) {
                    const uint64_t now = SteadyClockMs();
                    const uint64_t suppress_until = suppress_until_ms_.load(std::memory_order_acquire);
                    if (now >= suppress_until) {
                        pending_debounce = true;
                        last_change_ms = now;
                    }
                }
                continue;
            }
            if (wait_rc == WAIT_TIMEOUT && pending_debounce) {
                pending_debounce = false;
                const uint64_t now = SteadyClockMs();
                if (now >= suppress_until_ms_.load(std::memory_order_acquire) && callback_) {
                    callback_(user_ctx_);
                }
            }
        }

        if (io_armed) {
            ::CancelIoEx(dir_handle_, &ov);
            DWORD transferred = 0;
            (void)::GetOverlappedResult(dir_handle_, &ov, &transferred, TRUE);
            io_armed = false;
        }
    }

    HANDLE              dir_handle_ = INVALID_HANDLE_VALUE;
    HANDLE              stop_event_ = nullptr;
    HANDLE              io_event_ = nullptr;
    std::atomic<bool>   stop_requested_{false};
    std::atomic<uint64_t> suppress_until_ms_{0};
    void (*callback_)(void* ctx) = nullptr;
    void*               user_ctx_ = nullptr;
    std::thread         worker_;
};

} // namespace

std::unique_ptr<IFileWatcher> CreateWin32FileWatcher() {
    return std::make_unique<Win32FileWatcher>();
}

} // namespace qv::pal
