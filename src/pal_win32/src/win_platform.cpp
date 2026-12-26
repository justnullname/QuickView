#include "qv_pal/platform.h"
#include "fallback/fallback_internal.h"
#include "pal_internal.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <mutex>

namespace qv::pal {

namespace detail {

HMODULE LoadSysDll(const wchar_t* dll_name) noexcept {
    if (!dll_name) return nullptr;
    return ::LoadLibraryExW(dll_name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

OsVersionInfo QueryRealOsVersion() noexcept {
    static OsVersionInfo s_cached{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        struct RtlOsVer {
            ULONG dwOSVersionInfoSize;
            ULONG dwMajorVersion;
            ULONG dwMinorVersion;
            ULONG dwBuildNumber;
            ULONG dwPlatformId;
            WCHAR szCSDVersion[128];
        };
        using PFN_RtlGetVersion = LONG(WINAPI*)(RtlOsVer*);
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            auto fn = reinterpret_cast<PFN_RtlGetVersion>(
                reinterpret_cast<void*>(::GetProcAddress(ntdll, "RtlGetVersion")));
            if (fn) {
                RtlOsVer v{};
                v.dwOSVersionInfoSize = sizeof(v);
                if (fn(&v) == 0) {
                    s_cached.major = v.dwMajorVersion;
                    s_cached.minor = v.dwMinorVersion;
                    s_cached.build = v.dwBuildNumber;
                }
            }
        }
    });
    return s_cached;
}

const DwmApiTable& GetDwmApi() noexcept {
    static DwmApiTable s_tbl{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE mod = LoadSysDll(L"dwmapi.dll");
        if (!mod) return;
        s_tbl.Flush = reinterpret_cast<DwmApiTable::PFN_DwmFlush>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DwmFlush")));
        s_tbl.ExtendFrame = reinterpret_cast<DwmApiTable::PFN_DwmExtendFrameIntoClientArea>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DwmExtendFrameIntoClientArea")));
        s_tbl.SetAttr = reinterpret_cast<DwmApiTable::PFN_DwmSetWindowAttribute>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DwmSetWindowAttribute")));
        s_tbl.EnableBlurBehind = reinterpret_cast<DwmApiTable::PFN_DwmEnableBlurBehindWindow>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DwmEnableBlurBehindWindow")));
    });
    return s_tbl;
}

} // namespace detail

namespace {

constexpr DWORD kCloudAttrMask =
    FILE_ATTRIBUTE_OFFLINE |
    FILE_ATTRIBUTE_RECALL_ON_OPEN |
    FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;

bool SehSafeMemcpy(void* dst, const void* src, size_t len) noexcept {
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (::GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool IsSafeLocalFixedDrive(const std::u16string& wpath) noexcept {
    if (wpath.size() >= 2 && wpath[0] == u'\\' && wpath[1] == u'\\') {
        return false; // UNC network path -> forbid MMF to prevent page-fault hangs
    }
    if (wpath.size() >= 3 && wpath[1] == u':' && (wpath[2] == u'\\' || wpath[2] == u'/')) {
        wchar_t root[4] = {static_cast<wchar_t>(wpath[0]), L':', L'\\', L'\0'};
        const UINT dtype = ::GetDriveTypeW(root);
        return (dtype == DRIVE_FIXED || dtype == DRIVE_RAMDISK);
    }
    return true;
}

class WinByteSource final : public qv::core::IByteSource {
public:
    WinByteSource(HANDLE file, HANDLE mapping, const uint8_t* view, uint64_t size,
                  std::string path_utf8) noexcept
        : file_(file), mapping_(mapping), view_(view), size_(size),
          path_utf8_(std::move(path_utf8)) {}

    ~WinByteSource() override {
        if (view_) ::UnmapViewOfFile(view_);
        if (mapping_) ::CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE) ::CloseHandle(file_);
    }

    uint64_t Size() const noexcept override { return size_; }
    bool IsMapped() const noexcept override { return view_ != nullptr; }
    std::string_view SourcePathUtf8() const noexcept override { return path_utf8_; }

    std::span<const uint8_t> MappedView() const noexcept override {
        if (!view_) return {};
        return std::span<const uint8_t>(view_, static_cast<size_t>(size_));
    }

    size_t ReadAt(uint64_t offset, std::span<uint8_t> dst) noexcept override {
        if (offset >= size_ || dst.empty()) return 0;
        const uint64_t avail = size_ - offset;
        const size_t to_read = static_cast<size_t>(std::min<uint64_t>(avail, dst.size()));

        if (view_) {
            if (SehSafeMemcpy(dst.data(), view_ + offset, to_read)) {
                return to_read;
            }
            return 0;
        }

        if (file_ == INVALID_HANDLE_VALUE) return 0;
        size_t total = 0;
        while (total < to_read) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<size_t>(to_read - total, 64u * 1024u * 1024u));
            OVERLAPPED ov{};
            const uint64_t cur = offset + total;
            ov.Offset = static_cast<DWORD>(cur & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>(cur >> 32u);
            DWORD got = 0;
            if (!::ReadFile(file_, dst.data() + total, chunk, &got, &ov) || got == 0) {
                break;
            }
            total += got;
        }
        return total;
    }

private:
    HANDLE         file_ = INVALID_HANDLE_VALUE;
    HANDLE         mapping_ = nullptr;
    const uint8_t* view_ = nullptr;
    uint64_t       size_ = 0;
    std::string    path_utf8_;
};

uint16_t ReadTiffU16(const uint8_t* p, bool le) noexcept {
    return le ? static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8u))
              : static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
}

uint32_t ReadTiffU32(const uint8_t* p, bool le) noexcept {
    if (le) {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
               (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
    }
    return (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
}

uint64_t ParseSortableDateAscii(const char* s, size_t len) noexcept {
    // Expects "YYYY:MM:DD HH:MM:SS" (>= 19 bytes).
    if (len < 19) return 0;
    uint64_t acc = 0;
    const int idxs[14] = {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18};
    for (int idx : idxs) {
        const char c = s[idx];
        if (c < '0' || c > '9') return 0;
        acc = acc * 10ull + static_cast<uint64_t>(c - '0');
    }
    return acc;
}

uint64_t ProbeJpegExifTimestampFast(const wchar_t* wpath) noexcept {
    HANDLE hf = ::CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    uint8_t buf[65536];
    DWORD got = 0;
    const BOOL ok = ::ReadFile(hf, buf, sizeof(buf), &got, nullptr);
    ::CloseHandle(hf);
    if (!ok || got < 16 || buf[0] != 0xFF || buf[1] != 0xD8) return 0;

    size_t pos = 2;
    while (pos + 4 <= got) {
        if (buf[pos] != 0xFF) break;
        while (pos < got && buf[pos] == 0xFF) ++pos;
        if (pos >= got) break;
        const uint8_t marker = buf[pos++];
        if (marker == 0xDA || marker == 0xD9) break;
        if (pos + 2 > got) break;
        const uint16_t slen = static_cast<uint16_t>((buf[pos] << 8u) | buf[pos + 1]);
        if (slen < 2 || pos + slen > got) break;

        if (marker == 0xE1 && slen >= 16 && std::memcmp(buf + pos + 2, "Exif\0\0", 6) == 0) {
            const uint8_t* tiff = buf + pos + 8;
            const size_t tlen = slen - 8;
            const bool le = (tiff[0] == 'I' && tiff[1] == 'I');
            if (!le && !(tiff[0] == 'M' && tiff[1] == 'M')) return 0;
            if (ReadTiffU16(tiff + 2, le) != 42u) return 0;
            const uint32_t ifd0 = ReadTiffU32(tiff + 4, le);
            if (ifd0 + 2 > tlen) return 0;

            uint32_t exif_ifd = 0;
            const uint16_t n0 = ReadTiffU16(tiff + ifd0, le);
            for (uint16_t i = 0; i < n0 && ifd0 + 2 + (i + 1) * 12u <= tlen; ++i) {
                const uint8_t* e = tiff + ifd0 + 2 + i * 12u;
                const uint16_t tag = ReadTiffU16(e, le);
                if (tag == 0x8769u) {
                    exif_ifd = ReadTiffU32(e + 8, le);
                } else if (tag == 0x0132u) {
                    const uint32_t cnt = ReadTiffU32(e + 4, le);
                    const uint32_t off = ReadTiffU32(e + 8, le);
                    if (cnt >= 19 && off + 19 <= tlen) {
                        const uint64_t ts = ParseSortableDateAscii(reinterpret_cast<const char*>(tiff + off), 19);
                        if (ts != 0) return ts;
                    }
                }
            }
            if (exif_ifd != 0 && exif_ifd + 2 <= tlen) {
                const uint16_t ne = ReadTiffU16(tiff + exif_ifd, le);
                for (uint16_t i = 0; i < ne && exif_ifd + 2 + (i + 1) * 12u <= tlen; ++i) {
                    const uint8_t* e = tiff + exif_ifd + 2 + i * 12u;
                    if (ReadTiffU16(e, le) == 0x9003u) {
                        const uint32_t cnt = ReadTiffU32(e + 4, le);
                        const uint32_t off = ReadTiffU32(e + 8, le);
                        if (cnt >= 19 && off + 19 <= tlen) {
                            return ParseSortableDateAscii(reinterpret_cast<const char*>(tiff + off), 19);
                        }
                    }
                }
            }
            return 0;
        }
        pos += slen;
    }
    return 0;
}

class Win32FileSystem final : public qv::core::IFileSystem {
public:
    bool Exists(std::string_view path_utf8) const noexcept override {
        const std::u16string w = Utf8ToUtf16(path_utf8);
        if (w.empty()) return false;
        return ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(w.c_str())) != INVALID_FILE_ATTRIBUTES;
    }

    bool IsDirectory(std::string_view path_utf8) const noexcept override {
        const std::u16string w = Utf8ToUtf16(path_utf8);
        if (w.empty()) return false;
        const DWORD attr = ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(w.c_str()));
        return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
    }

    bool EnumerateDirectory(std::string_view dir_utf8,
                            std::vector<qv::core::DirEntry>& out_entries) const override {
        out_entries.clear();
        std::u16string wdir = Utf8ToUtf16(dir_utf8);
        if (wdir.empty()) return false;
        while (!wdir.empty() && (wdir.back() == u'\\' || wdir.back() == u'/')) {
            wdir.pop_back();
        }
        const std::string clean_dir = Utf16ToUtf8(wdir);
        std::u16string pattern = wdir + u"\\*";

        WIN32_FIND_DATAW fd{};
        HANDLE hf = ::FindFirstFileExW(
            reinterpret_cast<const wchar_t*>(pattern.c_str()),
            FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hf == INVALID_HANDLE_VALUE) return false;

        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }
            qv::core::DirEntry entry{};
            entry.name_utf8 = Utf16ToUtf8(
                std::u16string_view(reinterpret_cast<const char16_t*>(fd.cFileName)));
            entry.full_path_utf8.reserve(clean_dir.size() + 1 + entry.name_utf8.size());
            entry.full_path_utf8.append(clean_dir);
            entry.full_path_utf8.push_back('\\');
            entry.full_path_utf8.append(entry.name_utf8);
            entry.size_bytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32u) | fd.nFileSizeLow;
            entry.mtime_100ns = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32u) |
                                fd.ftLastWriteTime.dwLowDateTime;
            entry.is_directory = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            entry.is_cloud_placeholder = (fd.dwFileAttributes & kCloudAttrMask) != 0;
            out_entries.push_back(std::move(entry));
        } while (::FindNextFileW(hf, &fd));

        ::FindClose(hf);
        return true;
    }

    uint64_t ReadExifTimestamp(std::string_view path_utf8) const noexcept override {
        const std::u16string w = Utf8ToUtf16(path_utf8);
        if (w.empty()) return 0;
        const DWORD attr = ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(w.c_str()));
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & kCloudAttrMask) != 0) {
            return 0; // Never hydrate cloud placeholders during EXIF sort!
        }
        return ProbeJpegExifTimestampFast(reinterpret_cast<const wchar_t*>(w.c_str()));
    }
};

class Win32Platform final : public IPlatform {
public:
    Win32Platform() noexcept {
        // Detect MSIX via dynamic kernel32!GetCurrentPackageFullName (no AppModel.lib static import).
        using PFN_GetCurrentPackageFullName = LONG(WINAPI*)(UINT32*, PWSTR);
        HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
        if (k32) {
            auto fn = reinterpret_cast<PFN_GetCurrentPackageFullName>(
                reinterpret_cast<void*>(::GetProcAddress(k32, "GetCurrentPackageFullName")));
            if (fn) {
                UINT32 len = 0;
                const LONG rc = fn(&len, nullptr);
                is_msix_ = (rc != 15700L); // APPMODEL_ERROR_NO_PACKAGE == 15700
            }
        }

        wchar_t mod_buf[1024]{};
        const DWORD n = ::GetModuleFileNameW(nullptr, mod_buf, 1024);
        if (n > 0 && n < 1024) {
            std::u16string full(reinterpret_cast<const char16_t*>(mod_buf), n);
            const size_t slash = full.find_last_of(u"\\/");
            if (slash != std::u16string::npos) {
                full.resize(slash);
            }
            exe_dir_utf8_ = Utf16ToUtf8(full);
        }

        config_path_utf8_ = ResolveConfigJsonPathUtf8(is_msix_, exe_dir_utf8_, &is_portable_);
    }

    bool IsPackagedMsix() const noexcept override { return is_msix_; }
    bool IsPortableMode() const noexcept override { return is_portable_; }
    std::string ExeDirUtf8() const override { return exe_dir_utf8_; }
    std::string ConfigPathUtf8() const override { return config_path_utf8_; }

    std::unique_ptr<qv::core::IByteSource> OpenByteSource(
        std::string_view path_utf8, bool allow_mmap) override {
        const std::u16string wpath = Utf8ToUtf16(path_utf8);
        if (wpath.empty()) return nullptr;

        HANDLE hf = ::CreateFileW(reinterpret_cast<const wchar_t*>(wpath.c_str()), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return nullptr;

        LARGE_INTEGER fsize{};
        if (!::GetFileSizeEx(hf, &fsize) || fsize.QuadPart <= 0) {
            ::CloseHandle(hf);
            return nullptr;
        }
        const uint64_t size = static_cast<uint64_t>(fsize.QuadPart);

        if (allow_mmap && IsSafeLocalFixedDrive(wpath)) {
            HANDLE hmap = ::CreateFileMappingW(hf, nullptr, PAGE_READONLY, 0, 0, nullptr);
            if (hmap) {
                auto* view = static_cast<const uint8_t*>(
                    ::MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0));
                if (view) {
                    return std::make_unique<WinByteSource>(hf, hmap, view, size, std::string(path_utf8));
                }
                ::CloseHandle(hmap);
            }
        }
        return std::make_unique<WinByteSource>(hf, nullptr, nullptr, size, std::string(path_utf8));
    }

    bool IsCloudPlaceholder(std::string_view path_utf8) const noexcept override {
        const std::u16string wpath = Utf8ToUtf16(path_utf8);
        if (wpath.empty()) return false;
        const DWORD attr = ::GetFileAttributesW(reinterpret_cast<const wchar_t*>(wpath.c_str()));
        return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & kCloudAttrMask) != 0);
    }

    qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override {
        std::call_once(glyph_once_, [this]() {
            glyph_rasterizer_ = detail::CreateWin32DWriteRasterizer();
        });
        return *glyph_rasterizer_;
    }
    IFallbackRasterizer& FallbackRasterizer() noexcept override {
        std::call_once(fallback_once_, [this]() {
            fallback_rasterizer_ = fallback::CreateWin32FallbackRasterizer();
        });
        return *fallback_rasterizer_;
    }

    void UpdateImeAnchor(void* native_hwnd, const ImeAnchor& anchor) noexcept override {
        detail::UpdateWindowImeAnchor(native_hwnd, anchor);
    }

    ~Win32Platform() override {
        fallback::ShutdownWicWorker();
    }

private:
    bool                                 is_msix_ = false;
    bool                                 is_portable_ = false;
    std::string                                exe_dir_utf8_;
    std::string                                config_path_utf8_;
    std::once_flag                             glyph_once_;
    std::unique_ptr<qv::rhi::IGlyphRasterizer> glyph_rasterizer_;
    std::once_flag                             fallback_once_;
    std::unique_ptr<IFallbackRasterizer>       fallback_rasterizer_;
};

} // namespace

bool ReadWholeFileBytes(std::string_view path_utf8, std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    const std::u16string wpath = Utf8ToUtf16(path_utf8);
    if (wpath.empty()) return false;

    HANDLE hf = ::CreateFileW(reinterpret_cast<const wchar_t*>(wpath.c_str()), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(hf, &sz) || sz.QuadPart < 0 || sz.QuadPart > 64ll * 1024ll * 1024ll) {
        ::CloseHandle(hf);
        return false;
    }
    const size_t len = static_cast<size_t>(sz.QuadPart);
    out_bytes.resize(len);
    DWORD got = 0;
    const BOOL ok = (len == 0) ? TRUE : ::ReadFile(hf, out_bytes.data(), static_cast<DWORD>(len), &got, nullptr);
    ::CloseHandle(hf);
    if (!ok || got != len) {
        out_bytes.clear();
        return false;
    }
    return true;
}

uint64_t SteadyClockMs() noexcept {
    static uint64_t s_freq = 0;
    if (s_freq == 0) {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        s_freq = static_cast<uint64_t>(f.QuadPart);
    }
    LARGE_INTEGER c{};
    ::QueryPerformanceCounter(&c);
    return (s_freq > 0) ? (static_cast<uint64_t>(c.QuadPart) * 1000ull / s_freq) : ::GetTickCount64();
}

HardwareMemoryInfo QueryHardwareMemory() noexcept {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (::GlobalMemoryStatusEx(&ms)) {
        return HardwareMemoryInfo{ms.ullTotalPhys, ms.ullAvailPhys, ms.ullAvailPageFile};
    }
    constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;
    return HardwareMemoryInfo{16ull * kGiB, 8ull * kGiB, 16ull * kGiB};
}

std::string_view DetectSystemLocaleBcp47() noexcept {
    const LANGID lid = ::GetUserDefaultUILanguage();
    switch (PRIMARYLANGID(lid)) {
        case LANG_CHINESE: {
            const WORD sub = SUBLANGID(lid);
            return (sub == SUBLANG_CHINESE_SIMPLIFIED || sub == SUBLANG_CHINESE_SINGAPORE)
                       ? "zh-CN" : "zh-TW";
        }
        case LANG_JAPANESE: return "ja-JP";
        case LANG_RUSSIAN:  return "ru-RU";
        case LANG_GERMAN:   return "de-DE";
        case LANG_SPANISH:  return "es-ES";
        case LANG_FRENCH:   return "fr-FR";
        default:            return "en-US";
    }
}

void* AllocDedicatedVirtualBytes(size_t bytes) noexcept {
    if (bytes == 0u) return nullptr;
    return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void FreeDedicatedVirtualBytes(void* ptr) noexcept {
    if (ptr) {
        ::VirtualFree(ptr, 0, MEM_RELEASE);
    }
}

uint32_t QueryPrimaryMonitorWorkAreaPx(int32_t out_rect[4], float* out_dpi_scale) noexcept {
    POINT pt{};
    ::GetCursorPos(&pt);
    HMONITOR mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
        out_rect[0] = mi.rcWork.left;
        out_rect[1] = mi.rcWork.top;
        out_rect[2] = mi.rcWork.right - mi.rcWork.left;
        out_rect[3] = mi.rcWork.bottom - mi.rcWork.top;
    } else {
        out_rect[0] = 0;
        out_rect[1] = 0;
        out_rect[2] = ::GetSystemMetrics(SM_CXSCREEN);
        out_rect[3] = ::GetSystemMetrics(SM_CYSCREEN);
    }
    uint32_t dpi = 96u;
    HDC screen_dc = ::GetDC(nullptr);
    if (screen_dc) {
        const int log_px = ::GetDeviceCaps(screen_dc, LOGPIXELSX);
        if (log_px > 0) dpi = static_cast<uint32_t>(log_px);
        ::ReleaseDC(nullptr, screen_dc);
    }
    if (out_dpi_scale) *out_dpi_scale = static_cast<float>(dpi) / 96.0f;
    return dpi;
}

void DwmFlushSync() noexcept {
    const auto& dwm = detail::GetDwmApi();
    if (dwm.Flush) {
        (void)dwm.Flush();
    }
}

bool OpenExternalUrlUtf8(std::string_view url_utf8) noexcept {
    if (url_utf8.empty() || url_utf8.size() > 2048u) return false;
    const bool ok_scheme = (url_utf8.size() > 7u && url_utf8.substr(0, 7) == "http://") ||
                           (url_utf8.size() > 8u && url_utf8.substr(0, 8) == "https://");
    if (!ok_scheme) return false;
    for (unsigned char c : url_utf8) {
        if (c <= 0x20u || c == 0x7Fu) return false;
    }
    const std::u16string u16 = Utf8ToUtf16(url_utf8);
    if (u16.empty()) return false;
    using PFN_ShellExecuteW = HINSTANCE(WINAPI*)(HWND, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, INT);
    static PFN_ShellExecuteW s_shell_exec = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (HMODULE mod = detail::LoadSysDll(L"shell32.dll")) {
            s_shell_exec = reinterpret_cast<PFN_ShellExecuteW>(
                reinterpret_cast<void*>(::GetProcAddress(mod, "ShellExecuteW")));
        }
    });
    if (!s_shell_exec) return false;
    const HINSTANCE rc = s_shell_exec(
        nullptr, L"open", reinterpret_cast<const wchar_t*>(u16.c_str()),
        nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(rc) > 32;
}

std::unique_ptr<IPlatform> CreateWin32Platform() {
    return std::make_unique<Win32Platform>();
}

std::unique_ptr<qv::core::IFileSystem> CreateWin32FileSystem() {
    return std::make_unique<Win32FileSystem>();
}

} // namespace qv::pal
