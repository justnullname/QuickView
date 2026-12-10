#include "qv_pal/platform.h"
#include <windows.h>
#include <cstdio>
#include <string>

namespace qv::pal {

namespace {

bool EnsureParentDirectoriesExist(const std::u16string& full_path) noexcept {
    const size_t last_sep = full_path.find_last_of(u"\\/");
    if (last_sep == std::u16string::npos || last_sep == 0) {
        return true;
    }

    std::u16string dir = full_path.substr(0, last_sep);
    // Skip drive root (e.g. "C:\") or UNC prefix.
    size_t pos = 0;
    if (dir.size() >= 2 && dir[1] == u':') {
        pos = 2;
    } else if (dir.size() >= 2 && (dir[0] == u'\\' || dir[0] == u'/') &&
               (dir[1] == u'\\' || dir[1] == u'/')) {
        pos = 2;
        const size_t host_end = dir.find_first_of(u"\\/", pos);
        if (host_end == std::u16string::npos) return true;
        pos = dir.find_first_of(u"\\/", host_end + 1);
        if (pos == std::u16string::npos) return true;
    }

    while (pos < dir.size()) {
        while (pos < dir.size() && (dir[pos] == u'\\' || dir[pos] == u'/')) {
            ++pos;
        }
        if (pos >= dir.size()) break;
        const size_t next = dir.find_first_of(u"\\/", pos);
        const size_t end = (next == std::u16string::npos) ? dir.size() : next;
        const std::u16string prefix = dir.substr(0, end);
        const DWORD attrs = ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(prefix.c_str()));
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            if (!::CreateDirectoryW(reinterpret_cast<const wchar_t*>(prefix.c_str()), nullptr)) {
                const DWORD err = ::GetLastError();
                if (err != ERROR_ALREADY_EXISTS) {
                    return false;
                }
            }
        }
        pos = end;
    }
    return true;
}

} // namespace

bool WriteFileAtomic(std::string_view path_utf8, std::span<const uint8_t> bytes) noexcept {
    if (path_utf8.empty()) return false;

    const std::u16string dst_w = Utf8ToUtf16(path_utf8);
    if (dst_w.empty()) return false;
    if (!EnsureParentDirectoriesExist(dst_w)) return false;

    char suffix[64]{};
    const int slen = std::snprintf(
        suffix, sizeof(suffix), ".tmp.%lu.%lu",
        static_cast<unsigned long>(::GetCurrentProcessId()),
        static_cast<unsigned long>(::GetCurrentThreadId()));
    if (slen <= 0) return false;

    std::string tmp_utf8;
    tmp_utf8.reserve(path_utf8.size() + static_cast<size_t>(slen));
    tmp_utf8.append(path_utf8.data(), path_utf8.size());
    tmp_utf8.append(suffix, static_cast<size_t>(slen));

    const std::u16string tmp_w = Utf8ToUtf16(tmp_utf8);
    if (tmp_w.empty()) return false;

    HANDLE hf = ::CreateFileW(
        reinterpret_cast<const wchar_t*>(tmp_w.c_str()),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool ok = true;
    size_t offset = 0;
    while (offset < bytes.size()) {
        const size_t remaining = bytes.size() - offset;
        const DWORD chunk = remaining > 0x40000000u ? 0x40000000u : static_cast<DWORD>(remaining);
        DWORD written = 0;
        if (!::WriteFile(hf, bytes.data() + offset, chunk, &written, nullptr) ||
            written != chunk) {
            ok = false;
            break;
        }
        offset += written;
    }

    if (ok && !::FlushFileBuffers(hf)) {
        ok = false;
    }
    ::CloseHandle(hf);

    if (!ok) {
        ::DeleteFileW(reinterpret_cast<const wchar_t*>(tmp_w.c_str()));
        return false;
    }

    if (!::MoveFileExW(
            reinterpret_cast<const wchar_t*>(tmp_w.c_str()),
            reinterpret_cast<const wchar_t*>(dst_w.c_str()),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(reinterpret_cast<const wchar_t*>(tmp_w.c_str()));
        return false;
    }
    return true;
}

std::string ResolveConfigJsonPathUtf8(bool is_msix, std::string_view exe_dir_utf8,
                                      bool* out_is_portable) {
    if (out_is_portable) {
        *out_is_portable = false;
    }

    if (!is_msix && !exe_dir_utf8.empty()) {
        std::string local_cfg(exe_dir_utf8);
        local_cfg.append("\\config.json");
        const std::u16string wcfg = Utf8ToUtf16(local_cfg);
        if (!wcfg.empty() &&
            ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(wcfg.c_str())) !=
                INVALID_FILE_ATTRIBUTES) {
            if (out_is_portable) {
                *out_is_portable = true;
            }
            return local_cfg;
        }
    }

    wchar_t appdata[MAX_PATH]{};
    const DWORD alen = ::GetEnvironmentVariableW(L"LOCALAPPDATA", appdata, MAX_PATH);
    if (alen > 0 && alen < MAX_PATH) {
        std::string base = Utf16ToUtf8(
            std::u16string_view(reinterpret_cast<const char16_t*>(appdata), alen));
        base.append("\\QuickView\\config.json");
        return base;
    }

    std::string fallback(exe_dir_utf8);
    if (!fallback.empty()) {
        fallback.append("\\");
    }
    fallback.append("config.json");
    return fallback;
}

} // namespace qv::pal
