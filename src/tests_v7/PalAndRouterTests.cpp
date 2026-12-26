#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_core/file_navigator.h"
#include "qv_core/input_arbiter.h"
#include "qv_pal/platform.h"
#include <gtest/gtest.h>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string MakeUniqueTempDirUtf8(const char* prefix) {
    wchar_t tmp_base[MAX_PATH]{};
    ::GetTempPathW(MAX_PATH, tmp_base);
    wchar_t dir_buf[MAX_PATH]{};
    ::wsprintfW(dir_buf, L"%lsqv7_%hs_%lu_%llu",
                tmp_base, prefix, ::GetCurrentProcessId(),
                static_cast<unsigned long long>(::GetTickCount64()));
    ::CreateDirectoryW(dir_buf, nullptr);
    return qv::pal::Utf16ToUtf8(
        std::u16string_view(reinterpret_cast<const char16_t*>(dir_buf)));
}

void WriteBinaryFile(std::string_view path_utf8, const void* data, size_t len) {
    const std::u16string wpath = qv::pal::Utf8ToUtf16(path_utf8);
    HANDLE h = ::CreateFileW(reinterpret_cast<const wchar_t*>(wpath.c_str()),
                             GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(h, INVALID_HANDLE_VALUE);
    DWORD written = 0;
    if (len > 0) {
        ASSERT_NE(::WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr), 0);
        ASSERT_EQ(written, static_cast<DWORD>(len));
    }
    ::CloseHandle(h);
}

void RemoveTempDirFlat(std::string_view dir_utf8) {
    const std::u16string wdir = qv::pal::Utf8ToUtf16(dir_utf8);
    std::u16string pattern = wdir + u"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hf = ::FindFirstFileW(reinterpret_cast<const wchar_t*>(pattern.c_str()), &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) {
                continue;
            }
            std::u16string full = wdir + u"\\";
            full.append(reinterpret_cast<const char16_t*>(fd.cFileName));
            ::SetFileAttributesW(reinterpret_cast<const wchar_t*>(full.c_str()), FILE_ATTRIBUTE_NORMAL);
            ::DeleteFileW(reinterpret_cast<const wchar_t*>(full.c_str()));
        } while (::FindNextFileW(hf, &fd));
        ::FindClose(hf);
    }
    ::RemoveDirectoryW(reinterpret_cast<const wchar_t*>(wdir.c_str()));
}

TEST(PalAndRouterTests, CommandLineTokenizerAndGreedyReassembly) {
    const std::u16string raw =
        u"\"C:\\Program Files\\QuickView\\QuickView7.exe\" --bench-config \"D:\\cfg\\my ini.ini\" "
        u"D:\\My Photos\\Summer Trip 2026\\photo 01.jpg";
    const auto args = qv::pal::ParseCommandLineUtf8(raw);
    ASSERT_GE(args.size(), 6u);
    EXPECT_EQ(args[0], "C:\\Program Files\\QuickView\\QuickView7.exe");
    EXPECT_EQ(args[1], "--bench-config");
    EXPECT_EQ(args[2], "D:\\cfg\\my ini.ini");

    // Verify greedy unquoted path reassembly against real Win32FileSystem.
    const std::string tmp_dir = MakeUniqueTempDirUtf8("cli");
    const std::string sub_name = tmp_dir + "\\Summer Trip 2026";
    const std::u16string wsub = qv::pal::Utf8ToUtf16(sub_name);
    ::CreateDirectoryW(reinterpret_cast<const wchar_t*>(wsub.c_str()), nullptr);

    const std::string target_file = sub_name + "\\photo 01.jpg";
    const uint8_t dummy[4] = {0xFF, 0xD8, 0xFF, 0xD9};
    WriteBinaryFile(target_file, dummy, sizeof(dummy));

    const std::string raw_unquoted_cmd = "QuickView7.exe " + target_file;
    const std::u16string wcmd = qv::pal::Utf8ToUtf16(raw_unquoted_cmd);
    const auto split_tokens = qv::pal::ParseCommandLineUtf8(wcmd);
    ASSERT_GT(split_tokens.size(), 2u);

    std::vector<std::string_view> tail_views;
    for (size_t i = 1; i < split_tokens.size(); ++i) {
        tail_views.push_back(split_tokens[i]);
    }
    auto fs = qv::pal::CreateWin32FileSystem();
    const auto reassembled = qv::core::ReassembleUnquotedPath(tail_views, *fs);
    ASSERT_TRUE(reassembled.has_value());
    EXPECT_EQ(*reassembled, target_file);

    ::DeleteFileW(reinterpret_cast<const wchar_t*>(qv::pal::Utf8ToUtf16(target_file).c_str()));
    ::RemoveDirectoryW(reinterpret_cast<const wchar_t*>(wsub.c_str()));
    RemoveTempDirFlat(tmp_dir);
}

TEST(PalAndRouterTests, PlatformMmfStreamAndCloudPlaceholderCheck) {
    const std::string tmp_dir = MakeUniqueTempDirUtf8("mmf");
    const std::string bin_path = tmp_dir + "\\sample.bin";
    const std::string cfg_path = tmp_dir + "\\config.json";

    std::vector<uint8_t> payload(8192);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 131u) & 0xFFu);
    }
    WriteBinaryFile(bin_path, payload.data(), payload.size());

    const char cfg_json[] = R"({"schema_version":1,"general":{"single_instance":false},"controls":{"zoom_step":1.25}})";
    WriteBinaryFile(cfg_path, cfg_json, sizeof(cfg_json) - 1);

    std::vector<uint8_t> read_cfg;
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(cfg_path, read_cfg));
    qv::core::ConfigStore cfg;
    ASSERT_TRUE(cfg.LoadFromJsonBytes(read_cfg));
    EXPECT_FALSE(cfg.Config().single_instance);
    EXPECT_NEAR(cfg.Config().zoom_step, 1.25f, 1e-4f);

    auto pal = qv::pal::CreateWin32Platform();
    ASSERT_NE(pal, nullptr);

    // 1. Memory-mapped ByteSource
    auto mmf_src = pal->OpenByteSource(bin_path, true);
    ASSERT_NE(mmf_src, nullptr);
    EXPECT_TRUE(mmf_src->IsMapped());
    EXPECT_EQ(mmf_src->Size(), payload.size());
    ASSERT_EQ(mmf_src->MappedView().size(), payload.size());
    EXPECT_EQ(std::memcmp(mmf_src->MappedView().data(), payload.data(), payload.size()), 0);
    mmf_src.reset();

    // 2. Unmapped streaming ByteSource
    auto stream_src = pal->OpenByteSource(bin_path, false);
    ASSERT_NE(stream_src, nullptr);
    EXPECT_FALSE(stream_src->IsMapped());
    uint8_t slice[64]{};
    EXPECT_EQ(stream_src->ReadAt(100, slice), 64u);
    EXPECT_EQ(std::memcmp(slice, payload.data() + 100, 64), 0);
    stream_src.reset();

    // 3. Offline attribute -> cloud placeholder guard
    EXPECT_FALSE(pal->IsCloudPlaceholder(bin_path));
    const std::u16string wbin = qv::pal::Utf8ToUtf16(bin_path);
    ::SetFileAttributesW(reinterpret_cast<const wchar_t*>(wbin.c_str()),
                         FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_OFFLINE);
    EXPECT_TRUE(pal->IsCloudPlaceholder(bin_path));
    ::SetFileAttributesW(reinterpret_cast<const wchar_t*>(wbin.c_str()), FILE_ATTRIBUTE_NORMAL);

    RemoveTempDirFlat(tmp_dir);
}

TEST(PalAndRouterTests, DirWatcherDebounceAndSelfEchoSuppression) {
    const std::string tmp_dir = MakeUniqueTempDirUtf8("watch");
    auto watcher = qv::pal::CreateWin32FileWatcher();
    ASSERT_NE(watcher, nullptr);

    std::atomic<int> fire_count{0};
    ASSERT_TRUE(watcher->WatchDirectory(
        tmp_dir,
        [](void* ctx) {
            static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
        },
        &fire_count));

    // Give ReadDirectoryChangesW thread a brief moment to arm overlapped wait.
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    // 1. Self-echo suppression window (600ms): rapid writes inside window must be ignored.
    watcher->SuppressSelfEchoMs(600);
    const uint8_t b = 0x42;
    WriteBinaryFile(tmp_dir + "\\echo_1.xmp", &b, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(420));
    EXPECT_EQ(fire_count.load(), 0);

    // Wait for echo window to expire.
    std::this_thread::sleep_for(std::chrono::milliseconds(260));

    // 2. Burst of 4 file creations within 120ms -> coalesced by 300ms sliding debounce into 1 callback!
    for (int i = 0; i < 4; ++i) {
        char name[32]{};
        std::snprintf(name, sizeof(name), "\\burst_%d.jpg", i);
        WriteBinaryFile(tmp_dir + name, &b, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    // Wait up to 900ms for the single coalesced callback.
    for (int attempt = 0; attempt < 30 && fire_count.load() == 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    EXPECT_EQ(fire_count.load(), 1);

    watcher->Stop();
    RemoveTempDirFlat(tmp_dir);
}

TEST(PalAndRouterTests, ProcessRouterLoopbackForwarding) {
    char tag[64]{};
    std::snprintf(tag, sizeof(tag), "QuickView7Test_%lu_%llu",
                  ::GetCurrentProcessId(),
                  static_cast<unsigned long long>(::GetTickCount64()));

    auto master = qv::pal::CreateWin32ProcessRouter(tag);
    ASSERT_NE(master, nullptr);
    EXPECT_EQ(master->TryRoute(true, "D:\\initial.jpg"), qv::pal::RouteOutcome::BecameMaster);

    struct RecvState {
        std::string path;
        uint64_t    fg_hwnd = 0;
        std::atomic<bool> received{false};
    } recv;

    ASSERT_TRUE(master->StartMasterServer(
        [](void* ctx, std::string_view path_utf8, uint64_t fg) {
            auto* st = static_cast<RecvState*>(ctx);
            st->path.assign(path_utf8);
            st->fg_hwnd = fg;
            st->received.store(true, std::memory_order_release);
        },
        &recv));

    // Second router instance with same tag must detect master and route payload over Named Pipe.
    auto client = qv::pal::CreateWin32ProcessRouter(tag);
    ASSERT_NE(client, nullptr);
    const std::string expected_path = "D:\\Photos\\Routed Image 2026.png";
    EXPECT_EQ(client->TryRoute(true, expected_path), qv::pal::RouteOutcome::RoutedToMaster);

    for (int i = 0; i < 40 && !recv.received.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(recv.received.load());
    EXPECT_EQ(recv.path, expected_path);

    master->Shutdown();
}

TEST(PalAndRouterTests, DirWatcherStopDuringDebounceCallback) {
    struct ScopedHandle {
        HANDLE h = nullptr;
        ~ScopedHandle() {
            if (h && h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(h);
            }
        }
    };

    const std::string tmp_dir = MakeUniqueTempDirUtf8("watch_stop");
    auto watcher = qv::pal::CreateWin32FileWatcher();
    ASSERT_NE(watcher, nullptr);

    ScopedHandle entered{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ScopedHandle release{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_NE(entered.h, nullptr);
    ASSERT_NE(release.h, nullptr);

    struct CallbackSync {
        HANDLE entered_event = nullptr;
        HANDLE release_event = nullptr;
        std::atomic<int> calls{0};
    } sync{entered.h, release.h, {0}};

    ASSERT_TRUE(watcher->WatchDirectory(
        tmp_dir,
        [](void* ctx) {
            auto* st = static_cast<CallbackSync*>(ctx);
            st->calls.fetch_add(1, std::memory_order_relaxed);
            ::SetEvent(st->entered_event);
            (void)::WaitForSingleObject(st->release_event, 500);
        },
        &sync));

    // Brief yield so WorkerLoop arms the initial ReadDirectoryChangesW.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    const uint8_t b = 0x5A;
    WriteBinaryFile(tmp_dir + "\\trigger.jpg", &b, 1);

    // Wait until WorkerLoop is actively executing the WAIT_TIMEOUT debounce callback
    // while its stack-allocated OVERLAPPED and notify_buf remain armed.
    ASSERT_EQ(::WaitForSingleObject(entered.h, 2000), WAIT_OBJECT_0);

    // Invoke Stop() from another thread while the callback is active, and emit another
    // directory change so the armed overlapped I/O must be cancelled and drained cleanly.
    std::thread stopper([&watcher]() { watcher->Stop(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    WriteBinaryFile(tmp_dir + "\\during_stop.jpg", &b, 1);
    ::SetEvent(release.h);
    stopper.join();

    EXPECT_EQ(sync.calls.load(std::memory_order_relaxed), 1);
    RemoveTempDirFlat(tmp_dir);
}

TEST(PalAndRouterTests, ProcessRouterShutdownDuringStalledRead) {
    char tag[64]{};
    std::snprintf(tag, sizeof(tag), "QuickView7Stall_%lu_%llu",
                  ::GetCurrentProcessId(),
                  static_cast<unsigned long long>(::GetTickCount64()));

    auto master = qv::pal::CreateWin32ProcessRouter(tag);
    ASSERT_NE(master, nullptr);
    EXPECT_EQ(master->TryRoute(true, "D:\\initial.jpg"), qv::pal::RouteOutcome::BecameMaster);

    std::atomic<int> routed_count{0};
    ASSERT_TRUE(master->StartMasterServer(
        [](void* ctx, std::string_view /*path_utf8*/, uint64_t /*fg*/) {
            static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
        },
        &routed_count));

    DWORD session_id = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    char pipe_utf8[256]{};
    std::snprintf(pipe_utf8, sizeof(pipe_utf8), "\\\\.\\pipe\\%s_Route_S%lu",
                  tag, static_cast<unsigned long>(session_id));
    const std::u16string wpipe = qv::pal::Utf8ToUtf16(pipe_utf8);

    // Connect a silent client that never writes, parking ServerLoop inside overlapped ReadFile.
    HANDLE client_pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 20; ++attempt) {
        client_pipe = ::CreateFileW(
            reinterpret_cast<const wchar_t*>(wpipe.c_str()),
            GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (client_pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        ::Sleep(5);
    }
    ASSERT_NE(client_pipe, INVALID_HANDLE_VALUE);

    // Allow ServerLoop to accept the connection and issue the pending overlapped ReadFile.
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    // Signal Shutdown() promptly rather than waiting for the 1500ms ReadFile timeout;
    // ServerLoop must cancel and synchronously drain rov before unwinding stack buffers.
    master->Shutdown();
    ::CloseHandle(client_pipe);

    EXPECT_EQ(routed_count.load(std::memory_order_relaxed), 0);
}

struct WindowArbiterHarness {
    std::unique_ptr<qv::core::InputArbiter> arbiter;
    std::vector<qv::core::InputEvent>       events;
    std::vector<qv::core::InputResult>      results;

    explicit WindowArbiterHarness(const qv::core::InputArbiterConfig& cfg = {})
        : arbiter(qv::core::CreateInputArbiter(cfg)) {}

    static void OnInput(void* ctx, const qv::core::InputEvent& ev) noexcept {
        auto* self = static_cast<WindowArbiterHarness*>(ctx);
        self->events.push_back(ev);
        self->results.push_back(self->arbiter->Process(ev, qv::core::WHEN_HAS_IMAGE));
    }

    size_t CountType(qv::core::InputEventType type) const noexcept {
        size_t count = 0;
        for (const auto& ev : events) {
            if (ev.type == type) ++count;
        }
        return count;
    }

    void Clear() noexcept {
        events.clear();
        results.clear();
    }
};

std::unique_ptr<qv::pal::IWindow> CreateTestCaptureWindow(WindowArbiterHarness& harness) {
    qv::pal::WindowCreateDesc desc{};
    desc.title_utf8 = "QuickView7CaptureTest";
    desc.width = 640;
    desc.height = 480;
    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = &harness;
    cb.on_input = &WindowArbiterHarness::OnInput;
    return qv::pal::CreateWin32Window(desc, cb);
}

TEST(PalAndRouterTests, Win32WindowLeftClickDoubleClickAndDragReleaseOrder) {
    qv::core::InputArbiterConfig cfg{};
    cfg.enable_double_click_toggle = true;
    cfg.double_click_delay_ms = 220;
    cfg.drag_threshold_dip = 4.0f;
    WindowArbiterHarness harness(cfg);

    auto wnd = CreateTestCaptureWindow(harness);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    ASSERT_NE(hwnd, nullptr);

    // 1. Left-click release must emit MouseUp without CaptureLost, arm single-click timer,
    //    release capture, and allow a timely WM_LBUTTONDBLCLK to trigger double-click zoom.
    ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(100, 100));
    EXPECT_EQ(::GetCapture(), hwnd);
    ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(100, 100));
    EXPECT_EQ(::GetCapture(), nullptr);
    EXPECT_EQ(harness.CountType(qv::core::InputEventType::CaptureLost), 0u);
    ASSERT_EQ(harness.events.size(), 2u);
    EXPECT_EQ(harness.events[0].type, qv::core::InputEventType::MouseDown);
    EXPECT_EQ(harness.events[1].type, qv::core::InputEventType::MouseUp);
    EXPECT_EQ(harness.results[1].outcome, qv::core::InputOutcome::ConsumedOnly);
    EXPECT_EQ(harness.results[1].arm_timer_ms, cfg.double_click_delay_ms);

    ::SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(100, 100));
    ASSERT_EQ(harness.results.size(), 3u);
    EXPECT_EQ(harness.results[2].outcome, qv::core::InputOutcome::ExecuteCommand);
    EXPECT_EQ(harness.results[2].command_id, cfg.cmd_double_click_left);

    // Clear suppress_next_left_up_ from the double-click sequence.
    ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(100, 100));
    harness.Clear();

    // 2. Drag release must emit BeginCanvasPan on move and EndCanvasPan on MouseUp without CaptureLost.
    ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(120, 120));
    EXPECT_EQ(::GetCapture(), hwnd);
    ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(160, 140));
    ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(160, 140));
    EXPECT_EQ(::GetCapture(), nullptr);
    EXPECT_EQ(harness.CountType(qv::core::InputEventType::CaptureLost), 0u);
    ASSERT_EQ(harness.results.size(), 3u);
    EXPECT_EQ(harness.results[1].outcome, qv::core::InputOutcome::BeginCanvasPan);
    EXPECT_EQ(harness.results[2].outcome, qv::core::InputOutcome::EndCanvasPan);
}

TEST(PalAndRouterTests, Win32WindowRightClickAndChordedButtonRelease) {
    WindowArbiterHarness harness;
    auto wnd = CreateTestCaptureWindow(harness);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    ASSERT_NE(hwnd, nullptr);

    // 1. Right-click release within deadzone must produce ShowContextMenu without CaptureLost.
    ::SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(200, 200));
    EXPECT_EQ(::GetCapture(), hwnd);
    ::SendMessageW(hwnd, WM_RBUTTONUP, 0, MAKELPARAM(201, 201));
    EXPECT_EQ(::GetCapture(), nullptr);
    EXPECT_EQ(harness.CountType(qv::core::InputEventType::CaptureLost), 0u);
    ASSERT_EQ(harness.events.size(), 2u);
    EXPECT_EQ(harness.events[1].type, qv::core::InputEventType::MouseUp);
    EXPECT_EQ(harness.events[1].button, qv::core::MouseButton::Right);
    EXPECT_EQ(harness.results[1].outcome, qv::core::InputOutcome::ShowContextMenu);
    harness.Clear();

    // 2. Chorded button release: releasing Left while Right is still held keeps capture active
    //    until Right is also released, emitting zero CaptureLost events.
    ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(220, 220));
    EXPECT_EQ(::GetCapture(), hwnd);
    ::SendMessageW(hwnd, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, MAKELPARAM(220, 220));
    EXPECT_EQ(::GetCapture(), hwnd);

    ::SendMessageW(hwnd, WM_LBUTTONUP, MK_RBUTTON, MAKELPARAM(220, 220));
    EXPECT_EQ(::GetCapture(), hwnd);
    EXPECT_EQ(harness.CountType(qv::core::InputEventType::CaptureLost), 0u);

    ::SendMessageW(hwnd, WM_RBUTTONUP, 0, MAKELPARAM(220, 220));
    EXPECT_EQ(::GetCapture(), nullptr);
    EXPECT_EQ(harness.CountType(qv::core::InputEventType::CaptureLost), 0u);
    ASSERT_EQ(harness.events.size(), 4u);
    EXPECT_EQ(harness.events[2].type, qv::core::InputEventType::MouseUp);
    EXPECT_EQ(harness.events[2].button, qv::core::MouseButton::Left);
    EXPECT_EQ(harness.events[3].type, qv::core::InputEventType::MouseUp);
    EXPECT_EQ(harness.events[3].button, qv::core::MouseButton::Right);
    EXPECT_EQ(harness.results[3].outcome, qv::core::InputOutcome::ShowContextMenu);
}

TEST(PalAndRouterTests, Win32WindowExternalCaptureTheftEmitsCaptureLost) {
    WindowArbiterHarness harness;
    auto wnd = CreateTestCaptureWindow(harness);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    ASSERT_NE(hwnd, nullptr);

    qv::pal::WindowCreateDesc other_desc{};
    other_desc.title_utf8 = "QuickView7OtherCaptureWindow";
    other_desc.width = 200;
    other_desc.height = 200;
    auto other_wnd = qv::pal::CreateWin32Window(other_desc, {});
    ASSERT_NE(other_wnd, nullptr);
    HWND other_hwnd = static_cast<HWND>(other_wnd->NativeHandle());
    ASSERT_NE(other_hwnd, nullptr);

    // Begin a left drag on wnd, then let another window steal capture externally.
    ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(100, 100));
    EXPECT_EQ(::GetCapture(), hwnd);
    ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(140, 120));
    ASSERT_EQ(harness.results.size(), 2u);
    EXPECT_EQ(harness.results[1].outcome, qv::core::InputOutcome::BeginCanvasPan);

    ::SetCapture(other_hwnd);
    EXPECT_EQ(::GetCapture(), other_hwnd);
    EXPECT_EQ(harness.CountType(qv::core::InputEventType::CaptureLost), 1u);
    ASSERT_EQ(harness.events.size(), 3u);
    EXPECT_EQ(harness.events[2].type, qv::core::InputEventType::CaptureLost);

    // Subsequent MouseUp on wnd after external capture theft must see reset arbiter state
    // and must not release capture owned by other_hwnd.
    ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(140, 120));
    EXPECT_EQ(::GetCapture(), other_hwnd);
    ASSERT_EQ(harness.results.size(), 4u);
    EXPECT_EQ(harness.results[3].outcome, qv::core::InputOutcome::Ignored);

    ::ReleaseCapture();
}

TEST(PalAndRouterTests, Win32WindowWmDestroyClearsUserDataBeforeOnDestroyed) {
    struct DestroyCtx {
        std::unique_ptr<qv::pal::IWindow> window;
        bool                              on_destroyed_called = false;
        LONG_PTR                          userdata_in_on_destroyed = -1;
        bool                              native_handle_null_in_on_destroyed = false;
    } ctx;

    qv::pal::WindowCreateDesc desc{};
    desc.title_utf8 = "QuickView7DestroyTeardownTest";
    desc.width = 320;
    desc.height = 240;

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = &ctx;
    cb.on_destroyed = [](void* raw_ctx, void* native_hwnd) {
        auto* st = static_cast<DestroyCtx*>(raw_ctx);
        st->on_destroyed_called = true;
        st->userdata_in_on_destroyed =
            ::GetWindowLongPtrW(static_cast<HWND>(native_hwnd), GWLP_USERDATA);
        st->native_handle_null_in_on_destroyed = (st->window && st->window->NativeHandle() == nullptr);
        // Mirror MultiWindowApp::PruneClosedAndCheckQuit: destroy IWindow synchronously inside WM_DESTROY.
        st->window.reset();
    };

    ctx.window = qv::pal::CreateWin32Window(desc, cb);
    ASSERT_NE(ctx.window, nullptr);
    HWND hwnd = static_cast<HWND>(ctx.window->NativeHandle());
    ASSERT_NE(hwnd, nullptr);
    EXPECT_NE(::GetWindowLongPtrW(hwnd, GWLP_USERDATA), 0);

    // Send WM_CLOSE synchronously: triggers ::DestroyWindow -> WM_DESTROY (frees ctx.window)
    // followed by WM_NCDESTROY. With GWLP_USERDATA cleared before on_destroyed, StaticWndProc
    // routes WM_NCDESTROY to DefWindowProcW with zero heap use-after-free.
    ::SendMessageW(hwnd, WM_CLOSE, 0, 0);

    EXPECT_TRUE(ctx.on_destroyed_called);
    EXPECT_EQ(ctx.userdata_in_on_destroyed, 0);
    EXPECT_TRUE(ctx.native_handle_null_in_on_destroyed);
    EXPECT_EQ(ctx.window, nullptr);
    EXPECT_FALSE(::IsWindow(hwnd));
}

TEST(PalAndRouterTests, Win32WindowDirectDestructionClearsUserDataAndWindow) {
    bool on_destroyed_called = false;

    qv::pal::WindowCreateDesc desc{};
    desc.title_utf8 = "QuickView7DirectDestroyTest";
    desc.width = 320;
    desc.height = 240;

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = &on_destroyed_called;
    cb.on_destroyed = [](void* raw_ctx, void*) {
        *static_cast<bool*>(raw_ctx) = true;
    };

    auto wnd = qv::pal::CreateWin32Window(desc, cb);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    ASSERT_NE(hwnd, nullptr);
    EXPECT_NE(::GetWindowLongPtrW(hwnd, GWLP_USERDATA), 0);

    // Direct destruction via ~Win32Window clears GWLP_USERDATA before ::DestroyWindow,
    // so neither WM_DESTROY nor WM_NCDESTROY re-enters Win32Window.
    wnd.reset();
    EXPECT_FALSE(on_destroyed_called);
    EXPECT_FALSE(::IsWindow(hwnd));
}

TEST(PalAndRouterTests, Win32ImeFocusAttachDetachAndSurrogateCharSmoke) {
    struct ImeTestCtx {
        std::vector<uint32_t> chars;
        std::string           last_comp;
        uint32_t              ime_starts = 0u;
        uint32_t              ime_ends = 0u;
    } ctx{};

    qv::pal::WindowCreateDesc desc{};
    desc.title_utf8 = "QuickView7ImeSmokeTest";
    desc.width = 400;
    desc.height = 300;

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = &ctx;
    cb.on_input = [](void* raw, const qv::core::InputEvent& ev) {
        auto* c = static_cast<ImeTestCtx*>(raw);
        if (ev.type == qv::core::InputEventType::CharInput) c->chars.push_back(ev.utf32_char);
        else if (ev.type == qv::core::InputEventType::ImeStart) ++c->ime_starts;
        else if (ev.type == qv::core::InputEventType::ImeEnd) ++c->ime_ends;
    };
    cb.on_ime_composition = [](void* raw, std::string_view comp_utf8, uint32_t) {
        static_cast<ImeTestCtx*>(raw)->last_comp.assign(comp_utf8);
    };

    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);
    auto wnd = qv::pal::CreateWin32Window(desc, cb);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    ASSERT_NE(hwnd, nullptr);

    using PFN_ImmGetContext = HANDLE(WINAPI*)(HWND);
    using PFN_ImmReleaseContext = BOOL(WINAPI*)(HWND, HANDLE);
    HMODULE imm = ::LoadLibraryExW(L"imm32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ASSERT_NE(imm, nullptr);
    auto fn_get = reinterpret_cast<PFN_ImmGetContext>(reinterpret_cast<void*>(::GetProcAddress(imm, "ImmGetContext")));
    auto fn_rel = reinterpret_cast<PFN_ImmReleaseContext>(reinterpret_cast<void*>(::GetProcAddress(imm, "ImmReleaseContext")));
    ASSERT_NE(fn_get, nullptr);
    ASSERT_NE(fn_rel, nullptr);

    // Post-Frame-0 hydration detaches default HIMC so single-key hotkeys never pop IME.
    wnd->ApplyPostFrame0Hydration(false);
    HANDLE h_detached = fn_get(hwnd);
    EXPECT_EQ(h_detached, nullptr);

    // Focus-anchored IME attaches HIMC cleanly.
    qv::pal::ImeAnchor on{true, 120.0f, 96.0f, 20.0f};
    platform->UpdateImeAnchor(hwnd, on);
    HANDLE h_attached = fn_get(hwnd);
    EXPECT_NE(h_attached, nullptr);
    if (h_attached) fn_rel(hwnd, h_attached);

    // UTF-16 surrogate pair assembly via WM_CHAR -> U+1F600 (😀), control chars ignored.
    ::SendMessageW(hwnd, WM_CHAR, 0x000Du, 0); // Enter ignored
    ::SendMessageW(hwnd, WM_CHAR, 0xD83Du, 0); // High surrogate
    ::SendMessageW(hwnd, WM_CHAR, 0xDE00u, 0); // Low surrogate
    ::SendMessageW(hwnd, WM_CHAR, 0x4E2Du, 0); // '中'
    ASSERT_EQ(ctx.chars.size(), 2u);
    EXPECT_EQ(ctx.chars[0], 0x1F600u);
    EXPECT_EQ(ctx.chars[1], 0x4E2Du);

    // Blur detaches HIMC back to hotkey-safe state.
    qv::pal::ImeAnchor off{false, 0.0f, 0.0f, 16.0f};
    platform->UpdateImeAnchor(hwnd, off);
    EXPECT_EQ(fn_get(hwnd), nullptr);

    wnd.reset();
    ::FreeLibrary(imm);
}

} // namespace
