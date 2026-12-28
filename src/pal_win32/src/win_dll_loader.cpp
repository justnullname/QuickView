#include "qv_pal/platform.h"
#include "qv_core/plugin_host.h"
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qv::pal {

namespace {

bool CreateDirectoryRecursiveUtf8(std::string_view dir_utf8) noexcept {
    if (dir_utf8.empty()) return false;
    std::u16string dir = Utf8ToUtf16(dir_utf8);
    if (dir.empty()) return false;
    while (!dir.empty() && (dir.back() == u'\\' || dir.back() == u'/')) dir.pop_back();
    if (dir.empty()) return false;

    size_t pos = 0u;
    if (dir.size() >= 2u && dir[1] == u':') {
        pos = 2u;
    } else if (dir.size() >= 2u && (dir[0] == u'\\' || dir[0] == u'/') &&
               (dir[1] == u'\\' || dir[1] == u'/')) {
        pos = 2u;
        const size_t host_end = dir.find_first_of(u"\\/", pos);
        if (host_end == std::u16string::npos) return true;
        pos = dir.find_first_of(u"\\/", host_end + 1u);
        if (pos == std::u16string::npos) return true;
    }

    while (pos <= dir.size()) {
        while (pos < dir.size() && (dir[pos] == u'\\' || dir[pos] == u'/')) ++pos;
        if (pos >= dir.size()) break;
        const size_t next = dir.find_first_of(u"\\/", pos);
        const size_t end = (next == std::u16string::npos) ? dir.size() : next;
        const std::u16string prefix = dir.substr(0u, end);
        const DWORD attrs = ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(prefix.c_str()));
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            if (!::CreateDirectoryW(reinterpret_cast<const wchar_t*>(prefix.c_str()), nullptr)) {
                if (::GetLastError() != ERROR_ALREADY_EXISTS) return false;
            }
        } else if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            return false;
        }
        pos = end;
    }
    return true;
}

bool IsDirWritableProbe(std::string_view dir_utf8) noexcept {
    if (dir_utf8.empty()) return false;
    const std::u16string wdir = Utf8ToUtf16(dir_utf8);
    if (wdir.empty()) return false;
    const DWORD attrs = ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(wdir.c_str()));
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) return false;
    if ((attrs & FILE_ATTRIBUTE_READONLY) != 0u) return false;
    return true;
}

std::string JoinPath(std::string_view base, std::string_view leaf) {
    std::string out(base);
    while (!out.empty() && (out.back() == '\\' || out.back() == '/')) out.pop_back();
    if (!out.empty()) out.push_back('\\');
    out.append(leaf);
    return out;
}

std::string QueryLocalAppDataUtf8() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) return {};
    return Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(buf), n));
}

void SweepPendingDeletesRecursive(const std::u16string& wdir, uint32_t depth) noexcept {
    if (depth > qv::core::kMaxPluginScanDepth) return;
    std::u16string pattern = wdir;
    if (!pattern.empty() && pattern.back() != u'\\' && pattern.back() != u'/') pattern.push_back(u'\\');
    pattern.push_back(u'*');

    WIN32_FIND_DATAW fd{};
    HANDLE hf = ::FindFirstFileExW(
        reinterpret_cast<const wchar_t*>(pattern.c_str()),
        FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0u);
    if (hf == INVALID_HANDLE_VALUE) return;

    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        std::u16string child = wdir;
        if (!child.empty() && child.back() != u'\\' && child.back() != u'/') child.push_back(u'\\');
        child.append(reinterpret_cast<const char16_t*>(fd.cFileName));

        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0u) {
                SweepPendingDeletesRecursive(child, depth + 1u);
            }
            continue;
        }

        const std::u16string_view name_sv(reinterpret_cast<const char16_t*>(fd.cFileName));
        if (name_sv.find(u".pending_delete.") != std::u16string_view::npos) {
            ::SetFileAttributesW(reinterpret_cast<const wchar_t*>(child.c_str()), FILE_ATTRIBUTE_NORMAL);
            (void)::DeleteFileW(reinterpret_cast<const wchar_t*>(child.c_str()));
        }
    } while (::FindNextFileW(hf, &fd));

    ::FindClose(hf);
}

class Win32PluginLoader final : public qv::core::IPluginLoader {
public:
    void* LoadPluginModule(std::string_view entry_abs_path_utf8) noexcept override {
        if (entry_abs_path_utf8.empty()) return nullptr;
        const std::u16string wpath = Utf8ToUtf16(entry_abs_path_utf8);
        if (wpath.empty()) return nullptr;
        // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR requires a canonical absolute Win32 path (backslashes, no relative prefix).
        wchar_t full_buf[4096]{};
        const DWORD n = ::GetFullPathNameW(
            reinterpret_cast<const wchar_t*>(wpath.c_str()), 4096u, full_buf, nullptr);
        const wchar_t* load_path = (n > 0u && n < 4096u) ? full_buf : reinterpret_cast<const wchar_t*>(wpath.c_str());
        // Resolve private DLLs residing alongside the .qvx binary without hijacking System32.
        constexpr DWORD kLoadFlags =
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
        HMODULE mod = ::LoadLibraryExW(load_path, nullptr, kLoadFlags);
        return static_cast<void*>(mod);
    }

    void* ResolveSymbol(void* module_handle, std::string_view symbol_name) noexcept override {
        if (!module_handle || symbol_name.empty()) return nullptr;
        std::string zname(symbol_name);
        FARPROC sym = ::GetProcAddress(static_cast<HMODULE>(module_handle), zname.c_str());
        return reinterpret_cast<void*>(sym);
    }

    void FreePluginModule(void* module_handle) noexcept override {
        // Callers MUST only invoke this on failed qvx_init / header validation.
        if (module_handle) {
            (void)::FreeLibrary(static_cast<HMODULE>(module_handle));
        }
    }

    void CleanupPendingDeletes(std::string_view root_dir_utf8) noexcept override {
        if (root_dir_utf8.empty()) return;
        std::u16string wdir = Utf8ToUtf16(root_dir_utf8);
        if (wdir.empty()) return;
        while (!wdir.empty() && (wdir.back() == u'\\' || wdir.back() == u'/')) wdir.pop_back();
        if (wdir.empty()) return;
        SweepPendingDeletesRecursive(wdir, 0u);
    }

    bool ReadFileLimited(std::string_view path_utf8, size_t max_bytes,
                         std::vector<uint8_t>& out_bytes) const override {
        out_bytes.clear();
        if (path_utf8.empty() || max_bytes == 0u) return false;
        const std::u16string wpath = Utf8ToUtf16(path_utf8);
        if (wpath.empty()) return false;

        HANDLE hf = ::CreateFileW(
            reinterpret_cast<const wchar_t*>(wpath.c_str()),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        if (hf == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER sz{};
        if (!::GetFileSizeEx(hf, &sz) || sz.QuadPart < 0 ||
            static_cast<uint64_t>(sz.QuadPart) > max_bytes) {
            ::CloseHandle(hf);
            return false;
        }
        const size_t len = static_cast<size_t>(sz.QuadPart);
        out_bytes.resize(len);
        size_t offset = 0u;
        bool ok = true;
        while (offset < len) {
            const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(len - offset, 0x40000000u));
            DWORD got = 0u;
            if (!::ReadFile(hf, out_bytes.data() + offset, chunk, &got, nullptr) || got == 0u) {
                ok = false;
                break;
            }
            offset += got;
        }
        ::CloseHandle(hf);
        if (!ok || offset != len) {
            out_bytes.clear();
            return false;
        }
        return true;
    }

    bool WriteFileBytesAtomic(std::string_view path_utf8,
                              std::span<const uint8_t> bytes) noexcept override {
        const size_t sep = path_utf8.find_last_of("\\/");
        if (sep != std::string_view::npos && sep > 0u) {
            (void)CreateDirectoryRecursiveUtf8(path_utf8.substr(0u, sep));
        }
        return WriteFileAtomic(path_utf8, bytes);
    }

    void ResolvePluginRoots(std::string_view exe_dir_utf8, bool is_msix, bool is_portable,
                            std::vector<qv::core::PluginRootDir>& out_scan_roots,
                            std::string& out_data_root) const override {
        out_scan_roots.clear();
        out_data_root.clear();

        const std::string app_plugins = exe_dir_utf8.empty() ? std::string{} : JoinPath(exe_dir_utf8, "plugins");
        const std::string local_app_data = QueryLocalAppDataUtf8();
        const std::string user_base = local_app_data.empty()
                                          ? std::string{}
                                          : JoinPath(local_app_data, "QuickView");

        if (is_msix) {
            // MSIX package install dir is strictly read-only; isolate data under LOCALAPPDATA.
            if (!app_plugins.empty()) {
                out_scan_roots.push_back({app_plugins, /*is_builtin_msix=*/true, /*is_app_dir=*/true, /*writable=*/false});
            }
            out_data_root = !user_base.empty() ? JoinPath(user_base, "plugins_data")
                                               : JoinPath(exe_dir_utf8, "plugins_data");
            return;
        }

        if (is_portable) {
            if (!app_plugins.empty()) {
                out_scan_roots.push_back({app_plugins, false, true, IsDirWritableProbe(app_plugins)});
            }
            out_data_root = JoinPath(exe_dir_utf8, "plugins_data");
            return;
        }

        // Standard installed layout: app dir first, then user dir; data always in LOCALAPPDATA.
        if (!app_plugins.empty()) {
            out_scan_roots.push_back({app_plugins, false, true, IsDirWritableProbe(app_plugins)});
        }
        if (!user_base.empty()) {
            const std::string user_plugins = JoinPath(user_base, "plugins");
            out_scan_roots.push_back({user_plugins, false, false, true});
            out_data_root = JoinPath(user_base, "plugins_data");
        } else {
            out_data_root = JoinPath(exe_dir_utf8, "plugins_data");
        }
    }

    bool EnsureDirUtf8(std::string_view dir_utf8) const noexcept override {
        return CreateDirectoryRecursiveUtf8(dir_utf8);
    }
};

} // namespace

std::unique_ptr<qv::core::IPluginLoader> CreateWin32PluginLoader() {
    return std::make_unique<Win32PluginLoader>();
}

} // namespace qv::pal
