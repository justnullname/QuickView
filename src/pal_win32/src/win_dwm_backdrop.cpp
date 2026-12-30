#include "qv_pal/platform.h"
#include "pal_internal.h"
#include <windows.h>
#include <mutex>

namespace qv::pal::detail {

namespace {

struct DwmMargins {
    int left;
    int right;
    int top;
    int bottom;
};

struct DwmBlurBehind {
    DWORD dwFlags;
    BOOL  fEnable;
    HRGN  hRgnBlur;
    BOOL  fTransitionOnMaximized;
};

constexpr DWORD kDwmwaUseImmersiveDarkMode = 20u;
constexpr DWORD kDwmwaWindowCornerPreference = 33u;
constexpr DWORD kDwmwaBorderColor = 34u;
constexpr DWORD kDwmwaCaptionColor = 35u;
constexpr DWORD kDwmwaSystemBackdropType = 38u;
constexpr DWORD kDwmwaColorNone = 0xFFFFFFFEu;
constexpr DWORD kDwmwaColorDefault = 0xFFFFFFFFu;
constexpr int   kDwmcwDoNotRound = 1;
constexpr int   kDwmcwRound = 2;
constexpr int   kDwmsbtNone = 1;
constexpr int   kDwmsbtMainWindow = 2;      // Mica
constexpr int   kDwmsbtTransientWindow = 3; // Acrylic
constexpr int   kDwmsbtTabbedWindow = 4;    // Mica Alt
constexpr DWORD kDwmBbEnable = 0x00000001u;
constexpr DWORD kDwmBbBlurRegion = 0x00000002u;

struct ShellDropApi {
    using PFN_DragAcceptFiles = void(WINAPI*)(HWND, BOOL);
    using PFN_DragQueryFileW = UINT(WINAPI*)(HANDLE, UINT, LPWSTR, UINT);
    using PFN_DragFinish = void(WINAPI*)(HANDLE);

    PFN_DragAcceptFiles Accept = nullptr;
    PFN_DragQueryFileW  QueryFile = nullptr;
    PFN_DragFinish      Finish = nullptr;
};

const ShellDropApi& GetShellDropApi() noexcept {
    static ShellDropApi s_api{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE mod = LoadSysDll(L"shell32.dll");
        if (!mod) return;
        s_api.Accept = reinterpret_cast<ShellDropApi::PFN_DragAcceptFiles>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DragAcceptFiles")));
        s_api.QueryFile = reinterpret_cast<ShellDropApi::PFN_DragQueryFileW>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DragQueryFileW")));
        s_api.Finish = reinterpret_cast<ShellDropApi::PFN_DragFinish>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DragFinish")));
    });
    return s_api;
}

} // namespace

uint32_t QueryWindowDpiDynamic(HWND hwnd) noexcept {
    using PFN_GetDpiForWindow = UINT(WINAPI*)(HWND);
    static PFN_GetDpiForWindow s_fn = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE u32 = ::GetModuleHandleW(L"user32.dll");
        if (u32) {
            s_fn = reinterpret_cast<PFN_GetDpiForWindow>(
                reinterpret_cast<void*>(::GetProcAddress(u32, "GetDpiForWindow")));
        }
    });
    if (s_fn && hwnd) {
        const UINT d = s_fn(hwnd);
        if (d > 0) return static_cast<uint32_t>(d);
    }
    return 96u;
}

void ClampMaximizedBounds(HWND hwnd, RECT& io_rect) noexcept {
    HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!::GetMonitorInfoW(mon, &mi)) return;

    io_rect = mi.rcWork;
    const bool work_matches_mon =
        (mi.rcWork.left == mi.rcMonitor.left && mi.rcWork.top == mi.rcMonitor.top &&
         mi.rcWork.right == mi.rcMonitor.right && mi.rcWork.bottom == mi.rcMonitor.bottom);
    if (work_matches_mon && (io_rect.bottom - io_rect.top > 4)) {
        // Reserve 2px bottom wake gap for auto-hide taskbars (audit 01#8).
        io_rect.bottom -= 2;
    }
}

void EnableShellFileDrop(HWND hwnd) noexcept {
    const auto& sh = GetShellDropApi();
    if (sh.Accept && hwnd) {
        sh.Accept(hwnd, TRUE);
    }
}

std::string ExtractFirstDroppedFileUtf8(HANDLE hdrop) noexcept {
    const auto& sh = GetShellDropApi();
    std::string out;
    if (sh.QueryFile && hdrop) {
        wchar_t path_buf[2048]{};
        if (sh.QueryFile(hdrop, 0, path_buf, 2048) > 0) {
            out = Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(path_buf)));
        }
    }
    if (sh.Finish && hdrop) {
        sh.Finish(hdrop);
    }
    return out;
}

void ApplyImmersiveDarkFrame(HWND hwnd) noexcept {
    ApplyWindowThemeChrome(hwnd, true, 0u, true, false, false, true);
}

void ApplyWindowThemeChrome(HWND hwnd, bool is_dark, uint32_t border_argb8,
                            bool is_active, bool is_fullscreen, bool is_maximized,
                            bool rounded_corners, DwmChromeCache* cache) noexcept {
    if (!hwnd) return;
    if (cache && cache->valid &&
        cache->is_dark == is_dark && cache->border_argb8 == border_argb8 &&
        cache->is_active == is_active && cache->is_fullscreen == is_fullscreen &&
        cache->is_maximized == is_maximized && cache->rounded == rounded_corners) {
        return;
    }
    const auto& dwm = GetDwmApi();
    if (!dwm.SetAttr) return;
    const BOOL dark = is_dark ? TRUE : FALSE;
    (void)dwm.SetAttr(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));

    const auto os = QueryRealOsVersion();
    if (os.build >= 22000u) {
        // Align 1:1 with Win11 DWM & v6 SyncWindowDwmFrameAttributes:
        // 1) Native rounded corners outside fullscreen/maximized;
        // 2) Caption color disabled (NONE) so DWM never bleeds caption tint into borderless DComp;
        // 3) Inactive windows ALWAYS revert to DWMWA_COLOR_DEFAULT (native neutral dim 1px border).
        const int corner = (!is_fullscreen && !is_maximized && rounded_corners) ? kDwmcwRound : kDwmcwDoNotRound;
        (void)dwm.SetAttr(hwnd, kDwmwaWindowCornerPreference, &corner, sizeof(corner));
        const DWORD caption_none = kDwmwaColorNone;
        (void)dwm.SetAttr(hwnd, kDwmwaCaptionColor, &caption_none, sizeof(caption_none));

        DWORD border_color = kDwmwaColorDefault;
        if (is_fullscreen) {
            border_color = kDwmwaColorNone;
        } else if (is_active && border_argb8 != 0u) {
            const DWORD r = (border_argb8 >> 16u) & 0xFFu;
            const DWORD g = (border_argb8 >> 8u) & 0xFFu;
            const DWORD b = border_argb8 & 0xFFu;
            border_color = (b << 16u) | (g << 8u) | r; // COLORREF 0x00BBGGRR
        }
        (void)dwm.SetAttr(hwnd, kDwmwaBorderColor, &border_color, sizeof(border_color));
    }
    if (cache) {
        cache->valid = true; cache->is_dark = is_dark; cache->border_argb8 = border_argb8;
        cache->is_active = is_active; cache->is_fullscreen = is_fullscreen;
        cache->is_maximized = is_maximized; cache->rounded = rounded_corners;
    }
}

bool ApplyWindowBackdropStyle(HWND hwnd, BackdropStyle requested, bool is_fullscreen,
                              bool& io_blur_behind_active, BackdropStyle& out_applied) noexcept {
    if (!hwnd) return false;
    const auto& dwm = GetDwmApi();
    if (!dwm.ExtendFrame) return false;

    const auto os = QueryRealOsVersion();
    const bool is_win11 = (os.build >= 22000u);
    const bool has_system_backdrop_api = (os.build >= 22621u) && (dwm.SetAttr != nullptr);

    if (io_blur_behind_active && dwm.EnableBlurBehind) {
        DwmBlurBehind bb{kDwmBbEnable, FALSE, nullptr, FALSE};
        (void)dwm.EnableBlurBehind(hwnd, &bb);
        io_blur_behind_active = false;
    }

    if (requested == BackdropStyle::Opaque) {
        if (has_system_backdrop_api) {
            const int none_type = kDwmsbtNone;
            (void)dwm.SetAttr(hwnd, kDwmwaSystemBackdropType, &none_type, sizeof(none_type));
        }
        const DwmMargins m = is_fullscreen ? DwmMargins{0, 0, 0, 0} : DwmMargins{0, 0, 0, 1};
        (void)dwm.ExtendFrame(hwnd, &m);
        out_applied = BackdropStyle::Opaque;
        return true;
    }

    if (requested == BackdropStyle::TransparentOverlay) {
        // Safeguard #2: On Win11, MARGINS{-1,-1,-1,-1} + DWMSBT_NONE alone yields crystal-clear
        // per-pixel pass-through without DwmEnableBlurBehindWindow gray haze!
        if (has_system_backdrop_api) {
            const int none_type = kDwmsbtNone;
            (void)dwm.SetAttr(hwnd, kDwmwaSystemBackdropType, &none_type, sizeof(none_type));
        }
        const DwmMargins sheet{-1, -1, -1, -1};
        const HRESULT hr = dwm.ExtendFrame(hwnd, &sheet);
        if (!is_win11 && dwm.EnableBlurBehind) {
            HRGN empty_rgn = ::CreateRectRgn(0, 0, -1, -1);
            DwmBlurBehind bb{kDwmBbEnable | kDwmBbBlurRegion, TRUE, empty_rgn, FALSE};
            (void)dwm.EnableBlurBehind(hwnd, &bb);
            if (empty_rgn) ::DeleteObject(empty_rgn);
            io_blur_behind_active = true;
        }
        out_applied = BackdropStyle::TransparentOverlay;
        return SUCCEEDED(hr);
    }

    if (!has_system_backdrop_api) {
        (void)ApplyWindowBackdropStyle(hwnd, BackdropStyle::Opaque, is_fullscreen,
                                       io_blur_behind_active, out_applied);
        return false;
    }

    int sbt = kDwmsbtMainWindow;
    if (requested == BackdropStyle::MicaAlt) sbt = kDwmsbtTabbedWindow;
    else if (requested == BackdropStyle::Acrylic) sbt = kDwmsbtTransientWindow;

    const DwmMargins sheet{-1, -1, -1, -1};
    const HRESULT hr_ext = dwm.ExtendFrame(hwnd, &sheet);
    const HRESULT hr_sbt = dwm.SetAttr(hwnd, kDwmwaSystemBackdropType, &sbt, sizeof(sbt));
    out_applied = requested;
    return SUCCEEDED(hr_ext) && SUCCEEDED(hr_sbt);
}

} // namespace qv::pal::detail

namespace qv::pal {

qv::core::SystemThemeSnapshot QueryWin32SystemTheme() noexcept {
    qv::core::SystemThemeSnapshot snap{};
    snap.system_is_dark = true;
    snap.accent_argb8 = 0xFF0078D4u;

    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0)) {
        snap.high_contrast = (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
    }

    using PFN_RegGetValueW = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);
    static PFN_RegGetValueW s_reg_get = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE adv = detail::LoadSysDll(L"advapi32.dll");
        if (adv) {
            s_reg_get = reinterpret_cast<PFN_RegGetValueW>(
                reinterpret_cast<void*>(::GetProcAddress(adv, "RegGetValueW")));
        }
    });

    if (s_reg_get) {
        DWORD apps_light = 0;
        DWORD sz = sizeof(apps_light);
        if (s_reg_get(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &apps_light, &sz) == ERROR_SUCCESS) {
            snap.system_is_dark = (apps_light == 0u);
        }

        DWORD prevalence = 0;
        sz = sizeof(prevalence);
        if (s_reg_get(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\DWM",
                      L"ColorPrevalence", RRF_RT_REG_DWORD, nullptr, &prevalence, &sz) == ERROR_SUCCESS) {
            snap.color_prevalence = (prevalence != 0u);
        }

        DWORD abgr = 0;
        sz = sizeof(abgr);
        if (s_reg_get(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\DWM",
                      L"AccentColor", RRF_RT_REG_DWORD, nullptr, &abgr, &sz) == ERROR_SUCCESS) {
            const uint32_t r = abgr & 0xFFu;
            const uint32_t g = (abgr >> 8u) & 0xFFu;
            const uint32_t b = (abgr >> 16u) & 0xFFu;
            snap.accent_argb8 = 0xFF000000u | (r << 16u) | (g << 8u) | b;
        }

        uint8_t pal_raw[32]{};
        DWORD pal_sz = sizeof(pal_raw);
        if (s_reg_get(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                      L"AccentPalette", RRF_RT_REG_BINARY, nullptr, pal_raw, &pal_sz) == ERROR_SUCCESS &&
            pal_sz >= 28u) {
            for (size_t i = 0; i < 7u; ++i) {
                snap.accent_palette[i] = 0xFF000000u |
                    (static_cast<uint32_t>(pal_raw[i * 4u + 0u]) << 16u) |
                    (static_cast<uint32_t>(pal_raw[i * 4u + 1u]) << 8u) |
                    static_cast<uint32_t>(pal_raw[i * 4u + 2u]);
            }
        }
    }
    return snap;
}

void MinimizeWindowHwnd(void* native_hwnd) noexcept {
    HWND hwnd = static_cast<HWND>(native_hwnd);
    if (hwnd && ::IsWindow(hwnd)) {
        ::ShowWindow(hwnd, SW_MINIMIZE);
    }
}

void ToggleMaximizeRestoreHwnd(void* native_hwnd) noexcept {
    HWND hwnd = static_cast<HWND>(native_hwnd);
    if (hwnd && ::IsWindow(hwnd)) {
        ::ShowWindow(hwnd, ::IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
    }
}

} // namespace qv::pal
