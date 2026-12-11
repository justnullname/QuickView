#include "qv_core/config_store.h"
#include "qv_core/file_navigator.h"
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

} // namespace
