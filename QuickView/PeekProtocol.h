/*
 * QuickView - Shared Quick Peek IPC & Config Protocol
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * Strictly pure Win32 / C++ POD header (kernel32 + user32 safe, zero STL/CRT bloat)
 * shared by QuickViewPeek.exe, qv_quick_peek.qvx, and QuickView.exe --peek-viewer.
 */

#pragma once

#include <windows.h>
#include <cstdint>

namespace QuickView::PeekProto {

inline constexpr uint32_t kConfigMagic   = 0x504B5651u; // "QVKP"
inline constexpr uint32_t kConfigVersion = 1u;

inline constexpr uint32_t kTriggerModeSpace  = 0u; // Dynamic VK_SPACE in Explorer / Desktop file list
inline constexpr uint32_t kTriggerModeCustom = 1u; // Global RegisterHotKey custom combo

inline constexpr uint32_t kConfigFlagAutoStart = 1u << 0;

inline constexpr uint32_t kDefaultIdleTimeoutSec = 45u;
inline constexpr uint32_t kMinIdleTimeoutSec     = 10u;
inline constexpr uint32_t kMaxIdleTimeoutSec     = 300u;

inline constexpr uint32_t EncodeTriggerHotkey(uint32_t win32Mods, uint32_t vk) noexcept {
    return ((win32Mods & 0xFu) << 8) | (vk & 0xFFu);
}

inline constexpr uint32_t DecodeTriggerHotkeyMods(uint32_t encoded) noexcept {
    return (encoded >> 8) & 0xFu;
}

inline constexpr uint32_t DecodeTriggerHotkeyVk(uint32_t encoded) noexcept {
    return encoded & 0xFFu;
}

inline constexpr uint32_t kDefaultTriggerHotkeyEncoded = EncodeTriggerHotkey(0u, VK_SPACE);

inline constexpr DWORD kDebounceHideMs       = 180u;
inline constexpr DWORD kColdLaunchCooldownMs = 800u;

// Window class names (separate unpackaged vs MSIX namespaces)
inline constexpr wchar_t kDaemonWndClassUnpackaged[] = L"QuickView_PeekDaemon_MsgWnd";
inline constexpr wchar_t kDaemonWndClassPackaged[]   = L"QuickView_PeekDaemon_MsgWnd_MSIX";
inline constexpr wchar_t kViewerWndClassUnpackaged[] = L"QuickView_PeekViewer_Wnd";
inline constexpr wchar_t kViewerWndClassPackaged[]   = L"QuickView_PeekViewer_Wnd_MSIX";

// Named mutex prefixes (suffixed with session ID: e.g. Local\QuickView_PeekDaemon_S1)
inline constexpr wchar_t kDaemonMutexPrefixUnpackaged[] = L"Local\\QuickView_PeekDaemon_S";
inline constexpr wchar_t kDaemonMutexPrefixPackaged[]   = L"Local\\QuickView_PeekDaemon_MSIX_S";
inline constexpr wchar_t kViewerMutexPrefixUnpackaged[] = L"Local\\QuickView_PeekViewer_S";
inline constexpr wchar_t kViewerMutexPrefixPackaged[]   = L"Local\\QuickView_PeekViewer_MSIX_S";

// Custom window messages
inline constexpr UINT WM_APP_PEEK_RELOAD   = WM_APP + 120; // -> daemon: reload config & rebind hotkey
inline constexpr UINT WM_APP_PEEK_SHUTDOWN = WM_APP + 121; // -> daemon: graceful exit
inline constexpr UINT WM_APP_PEEK_TRIGGER      = WM_APP + 122; // -> viewer: wParam=hwndTop, lParam=hwndTab (or kDesktopTabSentinel)
inline constexpr UINT WM_APP_PEEK_HIDE         = WM_APP + 123; // -> viewer: hide immediately & reset state
inline constexpr UINT WM_APP_PEEK_PROBE_HOTKEY = WM_APP + 124; // -> daemon: wParam=win32Mods, lParam=vk; returns 1 if available, 0 if occupied

// Sentinel value passed as targetTabHwnd when triggering from Desktop (Progman / WorkerW).
// Valid HWNDs on Windows are never equal to 1.
inline constexpr uintptr_t kDesktopTabSentinel = 1u;

// CLI flags for QuickView.exe --peek-viewer
inline constexpr wchar_t kArgPeekViewer[] = L"--peek-viewer";
inline constexpr wchar_t kArgTargetTop[]  = L"--peek-top";
inline constexpr wchar_t kArgTargetTab[]  = L"--peek-tab";

// Fixed-size binary config file written by qv_quick_peek.qvx and read directly by QuickViewPeek.exe
// via kernel32 CreateFileW/ReadFile (zero JSON parser or advapi32 dependency in daemon).
struct PeekDaemonConfig {
    uint32_t magic;
    uint32_t version;
    uint32_t structSize;
    uint32_t triggerMode;
    uint32_t hotkeyModifiers;
    uint32_t hotkeyVk;
    uint32_t idleTimeoutSec;
    uint32_t flags;
    wchar_t  hostExePath[520];
};

static_assert(sizeof(PeekDaemonConfig) == 32u + 520u * sizeof(wchar_t), "Unexpected PeekDaemonConfig layout");

inline void InitDefaultConfig(PeekDaemonConfig& cfg) noexcept {
    cfg.magic = kConfigMagic;
    cfg.version = kConfigVersion;
    cfg.structSize = sizeof(PeekDaemonConfig);
    cfg.triggerMode = kTriggerModeSpace;
    cfg.hotkeyModifiers = 0u;
    cfg.hotkeyVk = VK_SPACE;
    cfg.idleTimeoutSec = kDefaultIdleTimeoutSec;
    cfg.flags = 0u;
    for (size_t i = 0; i < 520; ++i) {
        cfg.hostExePath[i] = L'\0';
    }
}

inline void NormalizeConfig(PeekDaemonConfig& cfg) noexcept {
    cfg.hotkeyModifiers &= (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
    cfg.hotkeyVk &= 0xFFu;
    cfg.triggerMode = (cfg.hotkeyModifiers == 0u && cfg.hotkeyVk == VK_SPACE)
        ? kTriggerModeSpace
        : kTriggerModeCustom;
}

inline bool ValidateConfig(const PeekDaemonConfig& cfg) noexcept {
    if (cfg.magic != kConfigMagic) return false;
    if (cfg.version != kConfigVersion) return false;
    if (cfg.structSize != sizeof(PeekDaemonConfig)) return false;
    if (cfg.triggerMode != kTriggerModeSpace && cfg.triggerMode != kTriggerModeCustom) return false;
    if ((cfg.hotkeyVk & 0xFFu) == 0u) return false;
    if (cfg.hostExePath[519] != L'\0') return false;
    return true;
}

inline uint32_t ClampIdleTimeoutSec(uint32_t sec) noexcept {
    if (sec < kMinIdleTimeoutSec) return kMinIdleTimeoutSec;
    if (sec > kMaxIdleTimeoutSec) return kMaxIdleTimeoutSec;
    return sec;
}

inline bool IsCurrentProcessPackaged() noexcept {
    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    if (!hKernel32) return false;
    using FnGetCurrentPackageFullName = LONG(WINAPI*)(UINT32*, PWSTR);
    auto fx = reinterpret_cast<FnGetCurrentPackageFullName>(
        GetProcAddress(hKernel32, "GetCurrentPackageFullName"));
    if (!fx) return false;
    UINT32 len = 0;
    return fx(&len, nullptr) == ERROR_INSUFFICIENT_BUFFER;
}

inline const wchar_t* GetDaemonWndClass(bool isPackaged) noexcept {
    return isPackaged ? kDaemonWndClassPackaged : kDaemonWndClassUnpackaged;
}

inline const wchar_t* GetViewerWndClass(bool isPackaged) noexcept {
    return isPackaged ? kViewerWndClassPackaged : kViewerWndClassUnpackaged;
}

inline HWND FindDaemonWindow(bool isPackaged) noexcept {
    const wchar_t* cls = GetDaemonWndClass(isPackaged);
    HWND h = FindWindowExW(HWND_MESSAGE, nullptr, cls, nullptr);
    if (!h) {
        h = FindWindowW(cls, nullptr);
    }
    return h;
}

inline void FormatSessionScopedName(
    wchar_t* outBuf,
    size_t outCap,
    const wchar_t* prefix,
    DWORD sessionId) noexcept {
    if (!outBuf || outCap == 0) return;
    size_t pos = 0;
    if (prefix) {
        while (prefix[pos] != L'\0' && pos + 1 < outCap) {
            outBuf[pos] = prefix[pos];
            ++pos;
        }
    }
    wchar_t digits[16];
    size_t dCount = 0;
    DWORD v = sessionId;
    do {
        digits[dCount++] = static_cast<wchar_t>(L'0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && dCount < 16);
    while (dCount > 0 && pos + 1 < outCap) {
        outBuf[pos++] = digits[--dCount];
    }
    outBuf[pos] = L'\0';
}

inline void FormatHexU64(wchar_t* outBuf, size_t outCap, uint64_t val) noexcept {
    if (!outBuf || outCap < 3) return;
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    size_t pos = 0;
    outBuf[pos++] = L'0';
    outBuf[pos++] = L'x';
    bool started = false;
    for (int shift = 60; shift >= 0 && pos + 1 < outCap; shift -= 4) {
        const unsigned nib = static_cast<unsigned>((val >> shift) & 0xFu);
        if (nib != 0u || started || shift == 0) {
            started = true;
            outBuf[pos++] = kHex[nib];
        }
    }
    outBuf[pos] = L'\0';
}

inline bool ParseHexU64(const wchar_t* s, uint64_t& outVal) noexcept {
    if (!s || s[0] == L'\0') return false;
    if (s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) {
        s += 2;
    }
    if (*s == L'\0') return false;
    uint64_t v = 0;
    while (*s != L'\0') {
        uint64_t d = 0;
        if (*s >= L'0' && *s <= L'9') d = static_cast<uint64_t>(*s - L'0');
        else if (*s >= L'a' && *s <= L'f') d = static_cast<uint64_t>(10 + (*s - L'a'));
        else if (*s >= L'A' && *s <= L'F') d = static_cast<uint64_t>(10 + (*s - L'A'));
        else return false;
        v = (v << 4) | d;
        ++s;
    }
    outVal = v;
    return true;
}

} // namespace QuickView::PeekProto
