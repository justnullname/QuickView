#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>

namespace qv::rhi { class IGlyphRasterizer; }

namespace qv::pal {
struct ImeAnchor;
struct WindowCallbacks;
} // namespace qv::pal

namespace qv::pal::detail {

struct OsVersionInfo {
    uint32_t major = 10;
    uint32_t minor = 0;
    uint32_t build = 19041;
};

HMODULE LoadSysDll(const wchar_t* dll_name) noexcept;
OsVersionInfo QueryRealOsVersion() noexcept;

struct DwmApiTable {
    using PFN_DwmFlush = HRESULT(WINAPI*)();
    using PFN_DwmExtendFrameIntoClientArea = HRESULT(WINAPI*)(HWND, const void*);
    using PFN_DwmSetWindowAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    using PFN_DwmEnableBlurBehindWindow = HRESULT(WINAPI*)(HWND, const void*);

    PFN_DwmFlush                     Flush = nullptr;
    PFN_DwmExtendFrameIntoClientArea ExtendFrame = nullptr;
    PFN_DwmSetWindowAttribute        SetAttr = nullptr;
    PFN_DwmEnableBlurBehindWindow    EnableBlurBehind = nullptr;
};

const DwmApiTable& GetDwmApi() noexcept;

void DetachDefaultIme(HWND hwnd) noexcept;
void UpdateWindowImeAnchor(void* native_hwnd, const ImeAnchor& anchor) noexcept;
bool HandleWindowImeOrCharMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                  bool window_active, const WindowCallbacks& cb,
                                  LRESULT& out_result) noexcept;
void CleanupWindowIme(HWND hwnd) noexcept;
uint32_t QueryWindowDpiDynamic(HWND hwnd) noexcept;
void ClampMaximizedBounds(HWND hwnd, RECT& io_rect) noexcept;
void ApplyMinTrackSize(HWND hwnd, int32_t min_w, int32_t min_h, void* lparam_mmi) noexcept;
void EnableShellFileDrop(HWND hwnd) noexcept;
std::string ExtractFirstDroppedFileUtf8(HANDLE hdrop) noexcept;
void ApplyImmersiveDarkFrame(HWND hwnd) noexcept;
struct DwmChromeCache {
    bool valid = false, is_dark = false, is_active = false, is_fullscreen = false, is_maximized = false, rounded = false;
    uint32_t border_argb8 = 0u;
};
void ApplyWindowThemeChrome(HWND hwnd, bool is_dark, uint32_t border_argb8,
                            bool is_active, bool is_fullscreen, bool is_maximized,
                            bool rounded_corners, DwmChromeCache* cache = nullptr) noexcept;
bool ApplyWindowBackdropStyle(HWND hwnd, BackdropStyle requested, bool is_fullscreen,
                              bool& io_blur_behind_active, BackdropStyle& out_applied) noexcept;
std::unique_ptr<qv::rhi::IGlyphRasterizer> CreateWin32DWriteRasterizer();

} // namespace qv::pal::detail
