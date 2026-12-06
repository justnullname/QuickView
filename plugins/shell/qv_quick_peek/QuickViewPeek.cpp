/*
 * QuickView - Ultra-Lightweight Resident Quick Peek Trigger Daemon (QuickViewPeek.exe)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * Strict architectural invariants:
 *   1. Imports ONLY kernel32.dll and user32.dll (zero COM / shell32 / advapi32 / GDI).
 *   2. Zero STL, zero heap allocations on hot path, /MT + /GS + -Oz + /OPT:REF,ICF.
 *   3. Zero WH_KEYBOARD_LL hooks: uses RegisterHotKey + exact dual SetWinEventHook.
 *   4. Double-checked <10us focus validation + SendInput replay on async WinEvent race.
 *   5. Cold-launch dedup guard + AllowSetForegroundWindow handoff + working-set trim.
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include "PeekProtocol.h"

namespace {

using namespace QuickView::PeekProto;

constexpr int kHotkeyIdTrigger = 1;
constexpr int kHotkeyIdProbe   = 3;

constexpr UINT_PTR kTimerTrimWorkingSet = 1;
constexpr UINT_PTR kTimerRecheckFocus   = 2;
constexpr UINT kTrimWorkingSetDelayMs   = 3000;
constexpr UINT kRecheckDelaysMs[3]      = { 60, 180, 400 };

bool g_isPackaged = false;
HWND g_msgHwnd = nullptr;
HWINEVENTHOOK g_hookFg = nullptr;
HWINEVENTHOOK g_hookFocus = nullptr;
HWINEVENTHOOK g_hookMinimizeEnd = nullptr;
DWORD g_focusHookPid = 0;
uint8_t g_recheckStep = 0;

bool g_hotkeyActive = false;
UINT g_registeredMods = 0;
UINT g_registeredVk = 0;

PeekDaemonConfig g_cfg{};
wchar_t g_explicitConfigPath[MAX_PATH * 2]{};

HANDLE g_launchingProc = nullptr;
ULONGLONG g_lastColdLaunchTick = 0;

// ─── Minimal Stack-Only String Helpers (Zero CRT/STL Overhead) ───────────────

inline bool StrEqW(const wchar_t* a, const wchar_t* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

inline wchar_t ToLowerAsciiW(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

inline bool StrEqNoCaseAsciiW(const wchar_t* a, const wchar_t* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (ToLowerAsciiW(*a) != ToLowerAsciiW(*b)) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

inline bool AppendW(wchar_t* dst, size_t cap, size_t& pos, const wchar_t* src) noexcept {
    if (!dst || !src || cap == 0) return false;
    while (*src != L'\0') {
        if (pos + 1 >= cap) {
            dst[pos] = L'\0';
            return false;
        }
        dst[pos++] = *src++;
    }
    dst[pos] = L'\0';
    return true;
}

inline bool FileExistsW(const wchar_t* path) noexcept {
    if (!path || path[0] == L'\0') return false;
    const DWORD attr = GetFileAttributesW(path);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

// Parse `--config <path>` directly from GetCommandLineW() without linking shell32.dll.
void ParseConfigPathFromCommandLine() noexcept {
    g_explicitConfigPath[0] = L'\0';
    const wchar_t* p = GetCommandLineW();
    if (!p) return;

    auto readToken = [](const wchar_t*& cur, wchar_t* out, size_t cap) noexcept -> bool {
        while (*cur == L' ' || *cur == L'\t') ++cur;
        if (*cur == L'\0') return false;
        size_t len = 0;
        bool inQuotes = false;
        while (*cur != L'\0') {
            const wchar_t ch = *cur++;
            if (ch == L'"') {
                inQuotes = !inQuotes;
                continue;
            }
            if (!inQuotes && (ch == L' ' || ch == L'\t')) {
                break;
            }
            if (len + 1 < cap) {
                out[len++] = ch;
            }
        }
        out[len] = L'\0';
        return true;
    };

    wchar_t tok[MAX_PATH * 2]{};
    // Skip argv[0]
    if (!readToken(p, tok, MAX_PATH * 2)) return;

    while (readToken(p, tok, MAX_PATH * 2)) {
        if (StrEqNoCaseAsciiW(tok, L"--config")) {
            readToken(p, g_explicitConfigPath, MAX_PATH * 2);
            break;
        }
    }
}

bool TryReadConfigFile(const wchar_t* path, PeekDaemonConfig& outCfg) noexcept {
    if (!path || path[0] == L'\0') return false;
    HANDLE hFile = CreateFileW(
        path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    PeekDaemonConfig tmp{};
    DWORD bytesRead = 0;
    const BOOL ok = ReadFile(hFile, &tmp, sizeof(tmp), &bytesRead, nullptr);
    CloseHandle(hFile);

    if (!ok || bytesRead != sizeof(tmp) || !ValidateConfig(tmp)) {
        return false;
    }
    NormalizeConfig(tmp);
    outCfg = tmp;
    return true;
}

bool ResolveHostExePath(wchar_t* outBuf, size_t outCap) noexcept;

void LoadConfig() noexcept {
    InitDefaultConfig(g_cfg);

    if (g_explicitConfigPath[0] != L'\0' && TryReadConfigFile(g_explicitConfigPath, g_cfg)) {
        return;
    }

    // Fallback 1: %LOCALAPPDATA%\QuickView\plugins_data\com.quickview.shell.quick_peek\qv_peek.cfg
    // (automatically redirected to package LocalCache inside MSIX).
    wchar_t localApp[MAX_PATH * 2]{};
    const DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH * 2);
    if (envLen > 0 && envLen < MAX_PATH * 2) {
        wchar_t cfgPath[MAX_PATH * 2]{};
        size_t pos = 0;
        if (AppendW(cfgPath, MAX_PATH * 2, pos, localApp) &&
            AppendW(cfgPath, MAX_PATH * 2, pos, L"\\QuickView\\plugins_data\\com.quickview.shell.quick_peek\\qv_peek.cfg")) {
            if (TryReadConfigFile(cfgPath, g_cfg)) {
                return;
            }
        }
    }

    // Fallback 2: sibling qv_peek.cfg next to QuickViewPeek.exe
    wchar_t selfPath[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, selfPath, MAX_PATH * 2);
    if (len > 0 && len < MAX_PATH * 2) {
        size_t lastSlash = len;
        while (lastSlash > 0 && selfPath[lastSlash - 1] != L'\\' && selfPath[lastSlash - 1] != L'/') {
            --lastSlash;
        }
        if (lastSlash > 0) {
            selfPath[lastSlash] = L'\0';
            size_t pos = lastSlash;
            if (AppendW(selfPath, MAX_PATH * 2, pos, L"qv_peek.cfg") &&
                TryReadConfigFile(selfPath, g_cfg)) {
                return;
            }
        }
    }

    // Fallback 3: portable plugins_data next to resolved QuickView.exe
    wchar_t hostExe[MAX_PATH * 2]{};
    if (ResolveHostExePath(hostExe, MAX_PATH * 2)) {
        size_t lastSlash = 0;
        for (size_t i = 0; hostExe[i] != L'\0'; ++i) {
            if (hostExe[i] == L'\\' || hostExe[i] == L'/') lastSlash = i + 1;
        }
        if (lastSlash > 0) {
            hostExe[lastSlash] = L'\0';
            size_t pos = lastSlash;
            if (AppendW(hostExe, MAX_PATH * 2, pos, L"plugins_data\\com.quickview.shell.quick_peek\\qv_peek.cfg")) {
                TryReadConfigFile(hostExe, g_cfg);
            }
        }
    }
}

// Resolve QuickView.exe: prefer explicit path in config, fall back to ancestor relative walk
// so portable directory moves self-heal automatically.
bool ResolveHostExePath(wchar_t* outBuf, size_t outCap) noexcept {
    if (!outBuf || outCap == 0) return false;
    outBuf[0] = L'\0';

    if (g_cfg.hostExePath[0] != L'\0' && FileExistsW(g_cfg.hostExePath)) {
        size_t pos = 0;
        return AppendW(outBuf, outCap, pos, g_cfg.hostExePath);
    }

    wchar_t dirBuf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, dirBuf, MAX_PATH * 2);
    if (len == 0 || len >= MAX_PATH * 2) return false;

    // Walk up to 5 parent directories looking for QuickView.exe
    // (covers plugins\shell\qv_quick_peek\ and versioned plugins\com.quickview.shell.quick_peek\pkg_*\).
    size_t curLen = len;
    for (int depth = 0; depth < 6; ++depth) {
        while (curLen > 0 && dirBuf[curLen - 1] != L'\\' && dirBuf[curLen - 1] != L'/') {
            --curLen;
        }
        if (curLen == 0) break;
        dirBuf[curLen] = L'\0';

        wchar_t candidate[MAX_PATH * 2]{};
        size_t pos = 0;
        if (AppendW(candidate, MAX_PATH * 2, pos, dirBuf) &&
            AppendW(candidate, MAX_PATH * 2, pos, L"QuickView.exe") &&
            FileExistsW(candidate)) {
            size_t outPos = 0;
            return AppendW(outBuf, outCap, outPos, candidate);
        }

        // Strip trailing slash for next parent step
        if (curLen > 3) {
            --curLen;
            dirBuf[curLen] = L'\0';
        } else {
            break;
        }
    }
    return false;
}

// ─── Focus & Explorer Active-Tab Resolution (< 10 us, user32.dll only) ───────

struct FocusTarget {
    bool eligibleForTrigger = false;
    bool isExplorerOrDesktop = false;
    bool isDesktop = false;
    HWND hwndTop = nullptr;
    HWND hwndTab = nullptr;
    HWND hwndFocus = nullptr;
};

HWND FindAncestorTabWindow(HWND hwndStart) noexcept {
    HWND cur = hwndStart;
    for (int depth = 0; cur && depth < 12; ++depth) {
        wchar_t cls[64]{};
        if (GetClassNameW(cur, cls, 64) > 0 && StrEqW(cls, L"ShellTabWindowClass")) {
            return cur;
        }
        cur = GetParent(cur);
    }
    return nullptr;
}

HWND FindFirstVisibleTabWindow(HWND hwndCabinet) noexcept {
    HWND child = FindWindowExW(hwndCabinet, nullptr, L"ShellTabWindowClass", nullptr);
    while (child) {
        if (IsWindowVisible(child)) return child;
        child = FindWindowExW(hwndCabinet, child, L"ShellTabWindowClass", nullptr);
    }
    return nullptr;
}

bool HasVisibleDefViewDescendant(HWND hwndParent, int maxDepth = 5) noexcept {
    if (!hwndParent || maxDepth <= 0) return false;
    HWND child = FindWindowExW(hwndParent, nullptr, nullptr, nullptr);
    while (child) {
        if (IsWindowVisible(child)) {
            wchar_t cls[32]{};
            if (GetClassNameW(child, cls, 32) > 0 && StrEqW(cls, L"SHELLDLL_DefView")) {
                return true;
            }
            if (maxDepth > 1 && HasVisibleDefViewDescendant(child, maxDepth - 1)) {
                return true;
            }
        }
        child = FindWindowExW(hwndParent, child, nullptr, nullptr);
    }
    return false;
}

FocusTarget InspectCurrentFocus() noexcept {
    FocusTarget out{};
    HWND fg = GetForegroundWindow();
    if (!fg) return out;

    wchar_t fgClass[64]{};
    if (GetClassNameW(fg, fgClass, 64) <= 0) return out;

    const bool isExplorer = StrEqW(fgClass, L"CabinetWClass");
    const bool isDesktop = !isExplorer && (StrEqW(fgClass, L"Progman") || StrEqW(fgClass, L"WorkerW"));
    if (!isExplorer && !isDesktop) return out;

    out.isExplorerOrDesktop = true;
    out.isDesktop = isDesktop;
    out.hwndTop = fg;
    if (isDesktop) {
        out.hwndTab = reinterpret_cast<HWND>(kDesktopTabSentinel);
    }

    if (IsIconic(fg)) {
        if (isExplorer) out.hwndTab = FindFirstVisibleTabWindow(fg);
        return out;
    }

    const DWORD fgTid = GetWindowThreadProcessId(fg, nullptr);
    if (fgTid == 0) {
        if (isExplorer) out.hwndTab = FindFirstVisibleTabWindow(fg);
        return out;
    }

    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (!GetGUIThreadInfo(fgTid, &gti)) {
        if (isExplorer) out.hwndTab = FindFirstVisibleTabWindow(fg);
        return out;
    }

    out.hwndFocus = gti.hwndFocus;

    if (isExplorer) {
        out.hwndTab = FindAncestorTabWindow(gti.hwndFocus);
        if (!out.hwndTab) {
            out.hwndTab = FindFirstVisibleTabWindow(fg);
        }
    }

    // Exclude menu mode, popup menus, and window move/size loops
    constexpr DWORD kBlockedGuiFlags =
        GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE;
    if ((gti.flags & kBlockedGuiFlags) != 0) return out;

    // Cross-thread Win11 XAML Island check (e.g. Explorer search box / address bar runs on an independent input thread).
    GUITHREADINFO globalGti{};
    globalGti.cbSize = sizeof(globalGti);
    if (GetGUIThreadInfo(0, &globalGti)) {
        if ((globalGti.flags & kBlockedGuiFlags) != 0 || globalGti.hwndCaret != nullptr) {
            return out;
        }
        if (globalGti.hwndFocus && globalGti.hwndFocus != gti.hwndFocus) {
            wchar_t gfClass[64]{};
            if (GetClassNameW(globalGti.hwndFocus, gfClass, 64) > 0) {
                const bool safeGlobalShellFocus =
                    StrEqW(gfClass, L"DirectUIHWND") ||
                    StrEqW(gfClass, L"SysListView32") ||
                    StrEqW(gfClass, L"SHELLDLL_DefView") ||
                    StrEqW(gfClass, L"ShellTabWindowClass") ||
                    StrEqW(gfClass, L"CabinetWClass") ||
                    (isDesktop && (StrEqW(gfClass, L"Progman") || StrEqW(gfClass, L"WorkerW")));
                if (!safeGlobalShellFocus) {
                    return out;
                }
            }
        }
    }

    if (!gti.hwndFocus) {
        // Taskbar activation on Win11 often surfaces Explorer before child focus settles.
        // Allow safely only when no caret is active and the active tab/desktop exposes a visible DefView.
        if (gti.hwndCaret == nullptr) {
            const bool hasDefView = isExplorer
                ? HasVisibleDefViewDescendant(out.hwndTab ? out.hwndTab : fg)
                : (HasVisibleDefViewDescendant(fg) || (fg == GetShellWindow()));
            if (hasDefView) {
                out.eligibleForTrigger = true;
            }
        }
        return out;
    }

    wchar_t focusClass[64]{};
    if (GetClassNameW(gti.hwndFocus, focusClass, 64) <= 0) return out;

    const bool isDirectUi = StrEqW(focusClass, L"DirectUIHWND");
    const bool isListView = !isDirectUi && StrEqW(focusClass, L"SysListView32");
    if (isDirectUi || isListView) {
        HWND parent = GetParent(gti.hwndFocus);
        if (parent) {
            wchar_t parentClass[64]{};
            if (GetClassNameW(parent, parentClass, 64) > 0 && StrEqW(parentClass, L"SHELLDLL_DefView")) {
                out.eligibleForTrigger = true;
            }
        }
        return out;
    }

    if (StrEqW(focusClass, L"SHELLDLL_DefView")) {
        out.eligibleForTrigger = true;
        return out;
    }

    const bool isSafeShellContainer =
        StrEqW(focusClass, L"ShellTabWindowClass") ||
        StrEqW(focusClass, L"CabinetWClass") ||
        (isDesktop && (StrEqW(focusClass, L"Progman") || StrEqW(focusClass, L"WorkerW")));
    if (isSafeShellContainer && gti.hwndCaret == nullptr) {
        const bool hasDefView = isExplorer
            ? HasVisibleDefViewDescendant(out.hwndTab ? out.hwndTab : fg)
            : (HasVisibleDefViewDescendant(fg) || (fg == GetShellWindow()));
        if (hasDefView) {
            out.eligibleForTrigger = true;
        }
    }
    return out;
}

void ReplaySingleKeyViaSendInput(uint32_t vk) noexcept {
    // Must be called ONLY after UnregisterHotKey so SendInput never re-triggers us.
    // Penetrates Win11 XAML Island controls (InputSiteWindowClass / DesktopChildSiteBridge),
    // whereas PostMessageW(WM_CHAR) is silently dropped by XAML Islands.
    if (vk == 0u || vk > 0xFFFFu) return;
    const WORD scanCode = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = static_cast<WORD>(vk);
    inputs[0].ki.wScan = scanCode;
    inputs[0].ki.dwFlags = 0;

    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = static_cast<WORD>(vk);
    inputs[1].ki.wScan = scanCode;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;

    SendInput(2, inputs, sizeof(INPUT));
}

// ─── Hotkey & WinEvent Lifecycle ─────────────────────────────────────────────

void ArmWorkingSetTrim(UINT delayMs = kTrimWorkingSetDelayMs) noexcept {
    if (g_msgHwnd) {
        SetTimer(g_msgHwnd, kTimerTrimWorkingSet, delayMs, nullptr);
    }
}

void EnsureTriggerHotkeyState(bool wantActive) noexcept {
    if (!g_msgHwnd) return;
    const UINT wantMods = (g_cfg.hotkeyModifiers & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN)) | MOD_NOREPEAT;
    const UINT wantVk = g_cfg.hotkeyVk & 0xFFu;

    if (!wantActive || wantVk == 0u) {
        if (g_hotkeyActive) {
            UnregisterHotKey(g_msgHwnd, kHotkeyIdTrigger);
            g_hotkeyActive = false;
            g_registeredMods = 0;
            g_registeredVk = 0;
        }
        return;
    }

    if (g_hotkeyActive && g_registeredMods == wantMods && g_registeredVk == wantVk) {
        return;
    }

    if (g_hotkeyActive) {
        UnregisterHotKey(g_msgHwnd, kHotkeyIdTrigger);
        g_hotkeyActive = false;
        g_registeredMods = 0;
        g_registeredVk = 0;
    }

    if (RegisterHotKey(g_msgHwnd, kHotkeyIdTrigger, wantMods, wantVk)) {
        g_hotkeyActive = true;
        g_registeredMods = wantMods;
        g_registeredVk = wantVk;
    }
}

void UnregisterAllHotkeys() noexcept {
    EnsureTriggerHotkeyState(false);
}

void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) noexcept;

void DetachFocusHook() noexcept {
    if (g_hookFocus) {
        UnhookWinEvent(g_hookFocus);
        g_hookFocus = nullptr;
    }
    if (g_hookMinimizeEnd) {
        UnhookWinEvent(g_hookMinimizeEnd);
        g_hookMinimizeEnd = nullptr;
    }
    g_focusHookPid = 0;
}

void UnhookWinEvents() noexcept {
    if (g_hookFg) {
        UnhookWinEvent(g_hookFg);
        g_hookFg = nullptr;
    }
    DetachFocusHook();
}

void AttachFocusHookForPid(DWORD pid) noexcept {
    if (pid == 0) return;
    if (g_hookFocus && g_hookMinimizeEnd && g_focusHookPid == pid) return;
    DetachFocusHook();
    g_hookFocus = SetWinEventHook(
        EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS,
        nullptr, OnWinEvent, pid, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    g_hookMinimizeEnd = SetWinEventHook(
        EVENT_SYSTEM_MINIMIZEEND, EVENT_SYSTEM_MINIMIZEEND,
        nullptr, OnWinEvent, pid, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (g_hookFocus || g_hookMinimizeEnd) {
        g_focusHookPid = pid;
    }
}

bool IsViewerForeground(HWND viewerHwnd) noexcept {
    if (!viewerHwnd || !IsWindow(viewerHwnd) || !IsWindowVisible(viewerHwnd)) return false;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    if (fg == viewerHwnd) return true;
    return GetAncestor(fg, GA_ROOTOWNER) == viewerHwnd;
}

void SyncTriggerState(bool startRecheckLadder, bool fromRecheckTimer) noexcept {
    if (!g_msgHwnd) return;

    HWND viewerHwnd = FindWindowW(GetViewerWndClass(g_isPackaged), nullptr);
    if (IsViewerForeground(viewerHwnd)) {
        KillTimer(g_msgHwnd, kTimerRecheckFocus);
        g_recheckStep = 0;
        DetachFocusHook();
        // Only register system hotkey on viewer foreground for Win-key combos (not captured by WM_KEYDOWN).
        EnsureTriggerHotkeyState((g_cfg.hotkeyModifiers & MOD_WIN) != 0u);
        ArmWorkingSetTrim();
        return;
    }

    const FocusTarget ft = InspectCurrentFocus();
    if (ft.isExplorerOrDesktop) {
        DWORD fgPid = 0;
        GetWindowThreadProcessId(ft.hwndTop, &fgPid);
        AttachFocusHookForPid(fgPid);
        EnsureTriggerHotkeyState(ft.eligibleForTrigger);

        if (ft.eligibleForTrigger) {
            KillTimer(g_msgHwnd, kTimerRecheckFocus);
            g_recheckStep = 0;
        } else if (startRecheckLadder) {
            g_recheckStep = 0;
            SetTimer(g_msgHwnd, kTimerRecheckFocus, kRecheckDelaysMs[0], nullptr);
        } else if (fromRecheckTimer && (g_recheckStep + 1u) < 3u) {
            ++g_recheckStep;
            SetTimer(g_msgHwnd, kTimerRecheckFocus, kRecheckDelaysMs[g_recheckStep], nullptr);
        }
    } else {
        EnsureTriggerHotkeyState(false);
        KillTimer(g_msgHwnd, kTimerRecheckFocus);
        g_recheckStep = 0;
        DetachFocusHook();
    }

    // Always arm working-set trim (including transitions between two non-Explorer windows)
    // so pages faulted in by WinEvent wakeups always fall back to ~0.1 MB when idle.
    ArmWorkingSetTrim();
}

void CALLBACK OnWinEvent(
    HWINEVENTHOOK,
    DWORD event,
    HWND,
    LONG,
    LONG,
    DWORD,
    DWORD) noexcept {
    const bool startLadder = (event == EVENT_SYSTEM_FOREGROUND || event == EVENT_SYSTEM_MINIMIZEEND);
    SyncTriggerState(startLadder, false);
}

void ApplyTriggerConfig() noexcept {
    UnregisterAllHotkeys();
    UnhookWinEvents();

    if (!g_msgHwnd) return;
    KillTimer(g_msgHwnd, kTimerRecheckFocus);
    g_recheckStep = 0;

    // Resident subscription is ONLY EVENT_SYSTEM_FOREGROUND; EVENT_OBJECT_FOCUS and
    // EVENT_SYSTEM_MINIMIZEEND are attached per-PID strictly while Explorer/Desktop is foreground.
    // Registered hotkeys stay strictly scoped to Explorer/Desktop (or Win-combo on active viewer),
    // preventing conflicts with normal QuickView and all other foreground applications.
    g_hookFg = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, OnWinEvent, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    SyncTriggerState(true, false);
}

// ─── Viewer Wakeup & Cold-Launch Dedup ───────────────────────────────────────

void CloseLaunchingHandleIfDone() noexcept {
    if (!g_launchingProc) return;
    if (WaitForSingleObject(g_launchingProc, 0) != WAIT_TIMEOUT) {
        CloseHandle(g_launchingProc);
        g_launchingProc = nullptr;
    }
}

void TriggerPeekViewer(HWND hwndTop, HWND hwndTab) noexcept {
    HWND viewerHwnd = FindWindowW(GetViewerWndClass(g_isPackaged), nullptr);
    if (viewerHwnd && IsWindow(viewerHwnd)) {
        CloseLaunchingHandleIfDone();
        if (g_launchingProc) {
            CloseHandle(g_launchingProc);
            g_launchingProc = nullptr;
        }
        DWORD viewerPid = 0;
        GetWindowThreadProcessId(viewerHwnd, &viewerPid);
        if (viewerPid != 0) {
            AllowSetForegroundWindow(viewerPid);
        }
        PostMessageW(
            viewerHwnd,
            WM_APP_PEEK_TRIGGER,
            reinterpret_cast<WPARAM>(hwndTop),
            reinterpret_cast<LPARAM>(hwndTab));
        ArmWorkingSetTrim();
        return;
    }

    // Cold-launch dedup guard: suppress rapid double-tap storm while viewer process is booting.
    CloseLaunchingHandleIfDone();
    const ULONGLONG now = GetTickCount64();
    if (g_launchingProc != nullptr && (now - g_lastColdLaunchTick) < kColdLaunchCooldownMs) {
        return;
    }
    if (g_launchingProc != nullptr) {
        CloseHandle(g_launchingProc);
        g_launchingProc = nullptr;
    }

    wchar_t hostExe[MAX_PATH * 2]{};
    if (!ResolveHostExePath(hostExe, MAX_PATH * 2)) {
        return;
    }

    wchar_t topHex[24]{};
    wchar_t tabHex[24]{};
    FormatHexU64(topHex, 24, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwndTop)));
    FormatHexU64(tabHex, 24, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwndTab)));

    wchar_t cmdLine[MAX_PATH * 2 + 128]{};
    size_t pos = 0;
    if (!AppendW(cmdLine, MAX_PATH * 2 + 128, pos, L"\"") ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, hostExe) ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, L"\" ") ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, kArgPeekViewer) ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, L" ") ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, kArgTargetTop) ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, L" ") ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, topHex) ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, L" ") ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, kArgTargetTab) ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, L" ") ||
        !AppendW(cmdLine, MAX_PATH * 2 + 128, pos, tabHex)) {
        return;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            hostExe, cmdLine, nullptr, nullptr, FALSE,
            CREATE_DEFAULT_ERROR_MODE, nullptr, nullptr, &si, &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        g_launchingProc = pi.hProcess;
        g_lastColdLaunchTick = now;
        ArmWorkingSetTrim();
    }
}

LRESULT ProbeHotkeyAvailability(HWND hwnd, WPARAM wParam, LPARAM lParam) noexcept {
    const UINT mods = (static_cast<UINT>(wParam) & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN)) | MOD_NOREPEAT;
    const UINT vk = static_cast<UINT>(lParam) & 0xFFu;
    if (vk == 0u) return 0;

    if (g_hotkeyActive && g_registeredMods == mods && g_registeredVk == vk) {
        return 1;
    }

    if (!RegisterHotKey(hwnd, kHotkeyIdProbe, mods, vk)) {
        return 0;
    }
    UnregisterHotKey(hwnd, kHotkeyIdProbe);
    return 1;
}

void HandleHotkey(WPARAM hotkeyId) noexcept {
    if (hotkeyId != kHotkeyIdTrigger) return;

    // Suppress accidental triggers during mouse drag/marquee selection at trigger instant.
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000)) {
        return;
    }

    HWND viewerHwnd = FindWindowW(GetViewerWndClass(g_isPackaged), nullptr);
    if (IsViewerForeground(viewerHwnd)) {
        PostMessageW(viewerHwnd, WM_APP_PEEK_HIDE, 0, 0);
        ArmWorkingSetTrim();
        return;
    }

    // Real-time double-check at trigger instant (<10us) to defeat async WinEvent race.
    const FocusTarget ft = InspectCurrentFocus();
    if (!ft.eligibleForTrigger) {
        EnsureTriggerHotkeyState(false);
        if ((g_cfg.hotkeyModifiers & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN)) == 0u) {
            ReplaySingleKeyViaSendInput(g_cfg.hotkeyVk);
        }
        ArmWorkingSetTrim();
        return;
    }
    TriggerPeekViewer(ft.hwndTop, ft.hwndTab);
}

LRESULT CALLBACK DaemonWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    switch (msg) {
    case WM_HOTKEY:
        HandleHotkey(wParam);
        return 0;

    case WM_APP_PEEK_RELOAD:
        LoadConfig();
        ApplyTriggerConfig();
        return 0;

    case WM_APP_PEEK_PROBE_HOTKEY:
        return ProbeHotkeyAvailability(hwnd, wParam, lParam);

    case WM_APP_PEEK_SHUTDOWN:
        DestroyWindow(hwnd);
        return 0;

    case WM_TIMER:
        if (wParam == kTimerRecheckFocus) {
            KillTimer(hwnd, kTimerRecheckFocus);
            SyncTriggerState(false, true);
        } else if (wParam == kTimerTrimWorkingSet) {
            KillTimer(hwnd, kTimerTrimWorkingSet);
            CloseLaunchingHandleIfDone();
            SetProcessWorkingSetSizeEx(
                GetCurrentProcess(),
                static_cast<SIZE_T>(-1),
                static_cast<SIZE_T>(-1),
                0);
        }
        return 0;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wParam) {
            UnregisterAllHotkeys();
            UnhookWinEvents();
        }
        return 0;

    case WM_DESTROY:
        UnregisterAllHotkeys();
        UnhookWinEvents();
        if (g_launchingProc) {
            CloseHandle(g_launchingProc);
            g_launchingProc = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    g_isPackaged = IsCurrentProcessPackaged();

    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);

    wchar_t mutexName[96]{};
    FormatSessionScopedName(
        mutexName, 96,
        g_isPackaged ? kDaemonMutexPrefixPackaged : kDaemonMutexPrefixUnpackaged,
        sessionId);

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, mutexName);
    if (!hMutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return 0;
    }

    ParseConfigPathFromCommandLine();
    LoadConfig();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DaemonWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = GetDaemonWndClass(g_isPackaged);
    if (!RegisterClassExW(&wc)) {
        CloseHandle(hMutex);
        return 2;
    }

    // Invisible top-level tool window (zero taskbar/Alt-Tab entry) so FindWindowW and
    // WM_QUERYENDSESSION/WM_ENDSESSION broadcasts both reach the daemon reliably.
    g_msgHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g_msgHwnd) {
        CloseHandle(hMutex);
        return 3;
    }
    ChangeWindowMessageFilterEx(g_msgHwnd, WM_APP_PEEK_RELOAD, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g_msgHwnd, WM_APP_PEEK_SHUTDOWN, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g_msgHwnd, WM_APP_PEEK_PROBE_HOTKEY, MSGFLT_ALLOW, nullptr);

    ApplyTriggerConfig();
    SetTimer(g_msgHwnd, kTimerTrimWorkingSet, 500, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        DispatchMessageW(&msg);
    }

    CloseHandle(hMutex);
    return 0;
}
