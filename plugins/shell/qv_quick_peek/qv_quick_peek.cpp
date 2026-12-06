/*
 * QuickView - Quick Peek Control & Explorer Selection Resolver Plugin (qv_quick_peek.qvx)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * Responsibilities:
 *   1. Manages QuickViewPeek.exe resident daemon lifecycle (start / hot-reload / graceful stop).
 *   2. Persists binary qv_peek.cfg and per-user autostart:
 *      - Unpackaged / Portable: HKCU\Software\Microsoft\Windows\CurrentVersion\Run
 *      - MSIX / Store: Windows.ApplicationModel.StartupTask ("QuickViewPeekStartupTask")
 *   3. Provides cached IShellWindows targeted active-tab / desktop selection resolution
 *      inside QuickView.exe --peek-viewer (4-7 ms warm latency, zero pollution of main EXE).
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
#include <roapi.h>
#include <winstring.h>
#include <windows.applicationmodel.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <string_view>

#include "PeekProtocol.h"
#include "Plugin/abi/qvx_core.h"
#include "Plugin/abi/qvx_peek.h"

#ifndef QVX_PLUGIN_VERSION_STR
#define QVX_PLUGIN_VERSION_STR "0.1.0"
#endif

using Microsoft::WRL::ComPtr;
using namespace QuickView::PeekProto;

namespace {

constexpr wchar_t kAutoStartRegSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kAutoStartValueName[] = L"QuickViewPeek";
constexpr wchar_t kDaemonExeName[]           = L"QuickViewPeek.exe";
constexpr wchar_t kConfigFileName[]          = L"qv_peek.cfg";
constexpr wchar_t kMsixStartupTaskId[]       = L"QuickViewPeekStartupTask";

QVX_HostServices g_host{};
bool g_hostValid = false;
bool g_isPackaged = false;

std::mutex g_stateMutex;
std::mutex g_daemonOpMutex;
std::mutex g_shellWindowsMutex;
// Locale order: 0:en-US, 1:zh-CN, 2:zh-TW, 3:ja-JP, 4:ru-RU, 5:de-DE, 6:es-ES, 7:fr-FR
uint8_t g_localeIdx = 0;
std::wstring g_pluginDir;
std::wstring g_dataDir;
std::wstring g_lastHostExe;

// User-configurable parameters synced by PluginHost
uint32_t g_triggerHotkeyEncoded = kDefaultTriggerHotkeyEncoded;
bool     g_autoStart = false;
bool     g_hasSyncedAutoStart = false;
bool     g_lastSyncedAutoStart = false;
int32_t  g_idleTimeoutSec = static_cast<int32_t>(kDefaultIdleTimeoutSec);
bool     g_paramsModifiedInProc = false;
uint64_t g_lastKnownDiskMtime = 0;

// Cached IShellWindows instance for 4-7 ms warm lookups on the --peek-viewer STA thread.
// Stored as a raw interface pointer to avoid DLL_PROCESS_DETACH static ComPtr destruction deadlocks.
IShellWindows* g_cachedShellWindows = nullptr;
DWORD g_shellWindowsThreadId = 0;

// ─── UTF-8 / Wide / Locale Helpers ───────────────────────────────────────────

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

uint8_t ParseLocaleIndex(std::string_view lang) noexcept {
    if (lang.empty()) return 0;
    if (lang.starts_with("zh-TW") || lang.starts_with("zh-HK") || lang.starts_with("zh-Hant") ||
        lang.starts_with("zh_TW") || lang.starts_with("zh_HK")) {
        return 2;
    }
    if (lang.starts_with("zh")) return 1;
    if (lang.starts_with("ja")) return 3;
    if (lang.starts_with("ru")) return 4;
    if (lang.starts_with("de")) return 5;
    if (lang.starts_with("es")) return 6;
    if (lang.starts_with("fr")) return 7;
    return 0;
}

uint32_t SanitizeEncodedHotkey(uint32_t encoded) noexcept {
    const uint32_t mods = DecodeTriggerHotkeyMods(encoded) & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
    const uint32_t vk = DecodeTriggerHotkeyVk(encoded);
    if (vk == 0u) return kDefaultTriggerHotkeyEncoded;
    return EncodeTriggerHotkey(mods, vk);
}

void EnsureDirRecursive(const std::wstring& dir) noexcept {
    if (dir.empty()) return;
    DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) return;

    size_t pos = 0;
    if (dir.size() >= 2 && dir[1] == L':') pos = 3;
    while (pos <= dir.size()) {
        size_t next = dir.find_first_of(L"\\/", pos);
        if (next == std::wstring::npos) next = dir.size();
        if (next > 0) {
            std::wstring sub = dir.substr(0, next);
            CreateDirectoryW(sub.c_str(), nullptr);
        }
        if (next == dir.size()) break;
        pos = next + 1;
    }
}

std::wstring BuildConfigPathLocked() {
    std::wstring base = !g_dataDir.empty() ? g_dataDir : g_pluginDir;
    if (base.empty()) return {};
    if (base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    return base + kConfigFileName;
}

std::wstring BuildDaemonExePathLocked() {
    if (g_pluginDir.empty()) return {};
    std::wstring p = g_pluginDir;
    if (p.back() != L'\\' && p.back() != L'/') p.push_back(L'\\');
    return p + kDaemonExeName;
}

PeekDaemonConfig BuildBinaryConfigLocked(const std::wstring& hostExe) {
    PeekDaemonConfig cfg{};
    InitDefaultConfig(cfg);
    const uint32_t encoded = SanitizeEncodedHotkey(g_triggerHotkeyEncoded);
    cfg.hotkeyModifiers = DecodeTriggerHotkeyMods(encoded);
    cfg.hotkeyVk = DecodeTriggerHotkeyVk(encoded);
    cfg.triggerMode = (cfg.hotkeyModifiers == 0u && cfg.hotkeyVk == VK_SPACE)
        ? kTriggerModeSpace
        : kTriggerModeCustom;
    cfg.idleTimeoutSec = ClampIdleTimeoutSec(static_cast<uint32_t>(g_idleTimeoutSec > 0 ? g_idleTimeoutSec : 45));
    cfg.flags = g_autoStart ? kConfigFlagAutoStart : 0u;
    if (!hostExe.empty() && hostExe.size() < 519) {
        std::memcpy(cfg.hostExePath, hostExe.c_str(), (hostExe.size() + 1) * sizeof(wchar_t));
    }
    return cfg;
}

uint64_t QueryFileMtimeTicks(const std::wstring& path) noexcept {
    if (path.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
           static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
}

bool TryReadBinaryConfig(const std::wstring& cfgPath, PeekDaemonConfig& outCfg, uint64_t* outMtime = nullptr) noexcept {
    if (cfgPath.empty()) return false;
    HANDLE hFile = CreateFileW(
        cfgPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    FILETIME ftWrite{};
    if (outMtime) {
        if (GetFileTime(hFile, nullptr, nullptr, &ftWrite)) {
            *outMtime = (static_cast<uint64_t>(ftWrite.dwHighDateTime) << 32) |
                        static_cast<uint64_t>(ftWrite.dwLowDateTime);
        } else {
            *outMtime = 0;
        }
    }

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

bool WriteConfigFileAtomically(const std::wstring& cfgPath, const PeekDaemonConfig& cfg) noexcept {
    if (cfgPath.empty()) return false;
    const size_t slash = cfgPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        EnsureDirRecursive(cfgPath.substr(0, slash));
    }

    const std::wstring tmpPath =
        cfgPath + L"." + std::to_wstring(GetCurrentProcessId()) +
        L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    HANDLE hFile = CreateFileW(
        tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    const BOOL ok = WriteFile(hFile, &cfg, sizeof(cfg), &written, nullptr);
    CloseHandle(hFile);
    if (!ok || written != sizeof(cfg)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), cfgPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

// ─── MSIX StartupTask WinRT Bridge (Zero-Exceptions / No-RTTI) ──────────────

struct RawHStringRef {
    HSTRING_HEADER hdr{};
    HSTRING str = nullptr;
    RawHStringRef(const wchar_t* s, UINT32 len) noexcept {
        WindowsCreateStringReference(s, len, &hdr, &str);
    }
    explicit RawHStringRef(const wchar_t* s) noexcept
        : RawHStringRef(s, static_cast<UINT32>(wcslen(s))) {}
};

class RoInitGuard {
public:
    RoInitGuard() noexcept {
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        if (hr == RPC_E_CHANGED_MODE) {
            hr = RoInitialize(RO_INIT_SINGLETHREADED);
        }
        m_uninit = (hr == S_OK || hr == S_FALSE);
        m_ok = SUCCEEDED(hr);
    }
    ~RoInitGuard() {
        if (m_uninit) RoUninitialize();
    }
    RoInitGuard(const RoInitGuard&) = delete;
    RoInitGuard& operator=(const RoInitGuard&) = delete;
    bool IsOk() const noexcept { return m_ok; }
private:
    bool m_ok = false;
    bool m_uninit = false;
};

template <typename OpT, typename HandlerT>
class WinRtCompletedHandler final : public HandlerT {
public:
    explicit WinRtCompletedHandler(HANDLE evt) noexcept : m_evt(evt) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IAgileObject || riid == __uuidof(HandlerT)) {
            *ppv = static_cast<HandlerT*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_ref.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG c = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) delete this;
        return static_cast<ULONG>(c);
    }

    HRESULT STDMETHODCALLTYPE Invoke(OpT*, AsyncStatus status) override {
        HRESULT hrRes = E_FAIL;
        if (status == Completed) hrRes = S_OK;
        else if (status == Canceled) hrRes = E_ABORT;
        m_hr.store(hrRes, std::memory_order_release);
        if (m_evt) SetEvent(m_evt);
        return S_OK;
    }

    HANDLE EventHandle() const noexcept { return m_evt; }
    HRESULT ResultHr() const noexcept { return m_hr.load(std::memory_order_acquire); }

private:
    ~WinRtCompletedHandler() {
        if (m_evt) {
            CloseHandle(m_evt);
            m_evt = nullptr;
        }
    }
    std::atomic<LONG> m_ref{1};
    HANDLE m_evt = nullptr;
    std::atomic<HRESULT> m_hr{E_FAIL};
};

template <typename OpT, typename HandlerT>
HRESULT AwaitWinRtAsyncOp(OpT* asyncOp) noexcept {
    if (!asyncOp) return E_INVALIDARG;
    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!evt) return HRESULT_FROM_WIN32(GetLastError());

    auto* rawHandler = new (std::nothrow) WinRtCompletedHandler<OpT, HandlerT>(evt);
    if (!rawHandler) {
        CloseHandle(evt);
        return E_OUTOFMEMORY;
    }
    ComPtr<WinRtCompletedHandler<OpT, HandlerT>> handler;
    handler.Attach(rawHandler);

    HRESULT hr = asyncOp->put_Completed(handler.Get());
    if (FAILED(hr)) {
        return hr;
    }

    HANDLE waitHandles[1] = { handler->EventHandle() };
    DWORD waitIdx = 0;
    hr = CoWaitForMultipleHandles(
        COWAIT_DISPATCH_CALLS | COWAIT_DISPATCH_WINDOW_MESSAGES,
        5000,
        1,
        waitHandles,
        &waitIdx);
    if (FAILED(hr)) {
        ComPtr<IAsyncInfo> asyncInfo;
        if (SUCCEEDED(asyncOp->QueryInterface(IID_PPV_ARGS(&asyncInfo))) && asyncInfo) {
            asyncInfo->Cancel();
        }
        return hr;
    }
    return handler->ResultHr();
}

QVX_PeekAutoStartState MapWinRtStartupState(ABI::Windows::ApplicationModel::StartupTaskState st) noexcept {
    using ABI::Windows::ApplicationModel::StartupTaskState;
    switch (st) {
        case StartupTaskState::StartupTaskState_Enabled:
        case StartupTaskState::StartupTaskState_EnabledByPolicy:
            return QVX_PEEK_AUTOSTART_ENABLED;
        case StartupTaskState::StartupTaskState_DisabledByUser:
            return QVX_PEEK_AUTOSTART_DISABLED_BY_USER;
        case StartupTaskState::StartupTaskState_DisabledByPolicy:
            return QVX_PEEK_AUTOSTART_DISABLED_BY_POLICY;
        case StartupTaskState::StartupTaskState_Disabled:
        default:
            return QVX_PEEK_AUTOSTART_DISABLED;
    }
}

HRESULT GetMsixStartupTask(ComPtr<ABI::Windows::ApplicationModel::IStartupTask>& outTask) noexcept {
    using namespace ABI::Windows::ApplicationModel;
    outTask.Reset();

    RawHStringRef className(RuntimeClass_Windows_ApplicationModel_StartupTask);
    ComPtr<IStartupTaskStatics> statics;
    HRESULT hr = RoGetActivationFactory(className.str, IID_PPV_ARGS(&statics));
    if (FAILED(hr) || !statics) return hr;

    using OpTask = __FIAsyncOperation_1_Windows__CApplicationModel__CStartupTask;
    using HandlerTask = __FIAsyncOperationCompletedHandler_1_Windows__CApplicationModel__CStartupTask;
    ComPtr<OpTask> asyncOp;
    RawHStringRef taskId(kMsixStartupTaskId);
    hr = statics->GetAsync(taskId.str, &asyncOp);
    if (FAILED(hr) || !asyncOp) return hr;

    hr = AwaitWinRtAsyncOp<OpTask, HandlerTask>(asyncOp.Get());
    if (FAILED(hr)) return hr;

    return asyncOp->GetResults(&outTask);
}

QVX_PeekAutoStartState QueryMsixStartupTaskState() noexcept {
    RoInitGuard ro;
    if (!ro.IsOk()) return QVX_PEEK_AUTOSTART_DISABLED;

    ComPtr<ABI::Windows::ApplicationModel::IStartupTask> task;
    if (FAILED(GetMsixStartupTask(task)) || !task) {
        return QVX_PEEK_AUTOSTART_DISABLED;
    }

    ABI::Windows::ApplicationModel::StartupTaskState st{};
    if (FAILED(task->get_State(&st))) {
        return QVX_PEEK_AUTOSTART_DISABLED;
    }
    return MapWinRtStartupState(st);
}

bool SetMsixStartupTaskEnabled(bool enable) noexcept {
    using namespace ABI::Windows::ApplicationModel;
    RoInitGuard ro;
    if (!ro.IsOk()) return false;

    ComPtr<IStartupTask> task;
    if (FAILED(GetMsixStartupTask(task)) || !task) {
        return false;
    }

    if (!enable) {
        return SUCCEEDED(task->Disable());
    }

    using OpState = __FIAsyncOperation_1_Windows__CApplicationModel__CStartupTaskState;
    using HandlerState = __FIAsyncOperationCompletedHandler_1_Windows__CApplicationModel__CStartupTaskState;
    ComPtr<OpState> asyncOp;
    HRESULT hr = task->RequestEnableAsync(&asyncOp);
    if (FAILED(hr) || !asyncOp) return false;

    hr = AwaitWinRtAsyncOp<OpState, HandlerState>(asyncOp.Get());
    if (FAILED(hr)) return false;

    StartupTaskState st{};
    if (FAILED(asyncOp->GetResults(&st))) return false;
    return st == StartupTaskState::StartupTaskState_Enabled ||
           st == StartupTaskState::StartupTaskState_EnabledByPolicy;
}

bool SyncAutoStart(bool enable, const std::wstring& daemonExe, const std::wstring& cfgPath) noexcept {
    if (g_isPackaged) {
        return SetMsixStartupTaskEnabled(enable);
    }

    HKEY hKey = nullptr;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER, kAutoStartRegSubkey, 0, nullptr,
            REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    LSTATUS rc = ERROR_SUCCESS;
    if (enable && !daemonExe.empty()) {
        std::wstring cmd = L"\"" + daemonExe + L"\"";
        if (!cfgPath.empty()) {
            cmd += L" --config \"" + cfgPath + L"\"";
        }
        const DWORD cb = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
        rc = RegSetValueExW(hKey, kAutoStartValueName, 0, REG_SZ,
            reinterpret_cast<const BYTE*>(cmd.c_str()), cb);
    } else {
        rc = RegDeleteValueW(hKey, kAutoStartValueName);
        if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
    }

    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS;
}

QVX_PeekAutoStartState QueryAutoStartDetail() noexcept {
    if (g_isPackaged) {
        return QueryMsixStartupTaskState();
    }

    QVX_PeekAutoStartState state = QVX_PEEK_AUTOSTART_DISABLED;
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kAutoStartRegSubkey, 0, KEY_QUERY_VALUE, &hKey) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD cb = 0;
        LSTATUS rc = RegQueryValueExW(hKey, kAutoStartValueName, nullptr, &type, nullptr, &cb);
        if (rc == ERROR_SUCCESS && type == REG_SZ && cb > sizeof(wchar_t) && cb <= 2048) {
            std::wstring val(cb / sizeof(wchar_t), L'\0');
            if (RegQueryValueExW(hKey, kAutoStartValueName, nullptr, &type, reinterpret_cast<BYTE*>(val.data()), &cb) == ERROR_SUCCESS) {
                while (!val.empty() && val.back() == L'\0') val.pop_back();
                std::wstring exePath;
                if (!val.empty() && val.front() == L'"') {
                    const size_t q2 = val.find(L'"', 1);
                    if (q2 != std::wstring::npos) exePath = val.substr(1, q2 - 1);
                } else {
                    const size_t sp = val.find(L' ');
                    exePath = (sp == std::wstring::npos) ? val : val.substr(0, sp);
                }
                if (!exePath.empty() && GetFileAttributesW(exePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    state = QVX_PEEK_AUTOSTART_ENABLED;
                }
            }
        }
        RegCloseKey(hKey);
    }
    return state;
}

// ─── Localized Dynamic Parameter Descriptors (8 Languages) ───────────────────

struct LocalizedParams {
    QVX_ParamDesc descs[3]{};
    bool initialized = false;
};

LocalizedParams g_params{};

// Locale order: 0:en-US, 1:zh-CN, 2:zh-TW, 3:ja-JP, 4:ru-RU, 5:de-DE, 6:es-ES, 7:fr-FR
const char* PickLoc(const char* const (&table)[8]) noexcept {
    return table[g_localeIdx < 8 ? g_localeIdx : 0];
}

void RebuildLocalizedParamsLocked() {
    static constexpr const char* kLabelHotkey[8] = {
        "Trigger Hotkey",
        "触发快捷键",
        "觸發快捷鍵",
        "トリガーホットキー",
        "Клавиша предпросмотра",
        "Auslöse-Hotkey",
        "Atajo de activación",
        "Raccourci d'aperçu"
    };
    static constexpr const char* kTipHotkey[8] = {
        "Active only in Explorer/Desktop (and while the peek viewer is focused). Zero keyboard hooks and zero conflict with other apps.",
        "仅在资源管理器/桌面（及预览窗聚焦时）动态生效。无键盘钩子，不与常规 QuickView 或其他软件抢占冲突。",
        "僅在檔案總管/桌面（及預覽視窗聚焦時）動態生效。無鍵盤掛鉤，不與常規 QuickView 或其他軟體衝突。",
        "エクスプローラー／デスクトップ（およびプレビュー表示中）のみ動的に有効化されます。他アプリと競合しません。",
        "Действует только в Проводнике/на рабочем столе (и в окне предпросмотра), без конфликтов с другими приложениями.",
        "Nur im Explorer/Desktop (und im Vorschaufenster) aktiv. Keine Konflikte mit anderen Anwendungen.",
        "Solo activo en Explorador/Escritorio (y en la vista previa). Sin ganchos de teclado ni conflictos con otras apps.",
        "Actif uniquement dans l'Explorateur/Bureau (et la fenêtre d'aperçu). Aucun conflit avec d'autres applications."
    };

    static constexpr const char* kLabelAutoStart[8] = {
        "Start Automatically with Windows", "随 Windows 开机自启", "隨 Windows 開機自動啟動", "Windows 起動時に自動開始", "Запускать вместе с Windows", "Mit Windows automatisch starten", "Iniciar automáticamente con Windows", "Démarrer automatiquement avec Windows"
    };
    static constexpr const char* kTipAutoStart[8] = {
        "Launches the ultra-lightweight (< 0.5 MB RAM, 0% CPU) QuickViewPeek trigger daemon automatically at sign-in.",
        "开机登录时自动启动超微常驻触发守护进程 QuickViewPeek（< 0.5 MB 内存，0% CPU）。",
        "開機登入時自動啟動超微常駐觸發守護進程 QuickViewPeek（< 0.5 MB 記憶體，0% CPU）。",
        "サインイン時に超軽量（0.5 MB 未満・CPU 0%）の QuickViewPeek トリガー常駐プロセスを自動起動します。",
        "Автоматически запускает сверхлёгкий фоновый триггер QuickViewPeek (< 0.5 МБ ОЗУ, 0% ЦП) при входе в Windows.",
        "Startet den ultraleichten Trigger-Dienst QuickViewPeek (< 0,5 MB RAM, 0 % CPU) automatisch bei der Anmeldung.",
        "Inicia automáticamente el servicio ultraligero QuickViewPeek (< 0,5 MB RAM, 0 % CPU) al iniciar sesión en Windows.",
        "Lance automatiquement le démon léger QuickViewPeek (< 0,5 Mo RAM, 0 % CPU) à l'ouverture de session Windows."
    };

    static constexpr const char* kLabelTimeout[8] = {
        "Warm-Standby Recycle Delay", "预览窗热驻留回收时长", "預覽視窗熱駐留回收時間", "ウォーム待機解放までの時間", "Задержка выгрузки тёплого окна", "Warm-Standby-Freigabeverzögerung", "Retraso de liberación en espera", "Délai de libération en veille"
    };
    static constexpr const char* kTipTimeout[8] = {
        "After closing a preview, QuickView keeps its GPU context warm for instant re-open, then exits automatically to 0 MB.",
        "关闭预览后保留 GPU 上下文实现 <5ms 秒切下一张，超时自动退出释放全部内存。",
        "關閉預覽後保留 GPU 上下文實現 <5ms 秒切下一張，逾時自動退出釋放全部記憶體。",
        "プレビュー終了後も GPU コンテキストを保持して即座に次を表示し、タイムアウト後に完全終了してメモリを 0 MB に解放します。",
        "После закрытия предпросмотра контекст GPU сохраняется для мгновенного повторного открытия, затем выгружается в 0 МБ.",
        "Hält den GPU-Kontext nach dem Schließen für sofortiges Wiederöffnen warm und beendet sich nach Ablauf auf 0 MB.",
        "Mantiene el contexto GPU tras cerrar la vista previa para reabrir al instante y luego sale liberando toda la memoria.",
        "Garde le contexte GPU chaud après fermeture pour une réouverture instantanée, puis quitte automatiquement à 0 Mo."
    };
    static constexpr const char* kFmtSec[8] = {
        "%d s", "%d 秒", "%d 秒", "%d 秒", "%d с", "%d s", "%d s", "%d s"
    };

    // 0: trigger_hotkey (encoded 12-bit: (win32Mods << 8) | vk; default VK_SPACE = 32)
    auto& d0 = g_params.descs[0];
    d0 = {};
    d0.struct_size = sizeof(QVX_ParamDesc);
    d0.id = "trigger_hotkey";
    d0.label = PickLoc(kLabelHotkey);
    d0.tooltip = PickLoc(kTipHotkey);
    d0.type = QVX_PARAM_TYPE_INT;
    d0.int_param.min_val = 0;
    d0.int_param.max_val = 4095;
    d0.int_param.step = 1;
    d0.int_param.default_val = static_cast<int32_t>(kDefaultTriggerHotkeyEncoded);
    d0.int_param.format_str = nullptr;

    // 1: auto_start
    auto& d1 = g_params.descs[1];
    d1 = {};
    d1.struct_size = sizeof(QVX_ParamDesc);
    d1.id = "auto_start";
    d1.label = PickLoc(kLabelAutoStart);
    d1.tooltip = PickLoc(kTipAutoStart);
    d1.type = QVX_PARAM_TYPE_BOOL;
    d1.bool_param.default_val = false;

    // 2: idle_timeout_sec
    auto& d2 = g_params.descs[2];
    d2 = {};
    d2.struct_size = sizeof(QVX_ParamDesc);
    d2.id = "idle_timeout_sec";
    d2.label = PickLoc(kLabelTimeout);
    d2.tooltip = PickLoc(kTipTimeout);
    d2.type = QVX_PARAM_TYPE_INT;
    d2.int_param.min_val = static_cast<int32_t>(kMinIdleTimeoutSec);
    d2.int_param.max_val = static_cast<int32_t>(kMaxIdleTimeoutSec);
    d2.int_param.step = 5;
    d2.int_param.default_val = static_cast<int32_t>(kDefaultIdleTimeoutSec);
    d2.int_param.format_str = PickLoc(kFmtSec);

    g_params.initialized = true;
}

// ─── QVX_Peek_VTable Implementation ──────────────────────────────────────────

int32_t Peek_GetDaemonState(int32_t* outState) {
    if (!outState) return QVX_E_INVALIDARG;
    HWND hDaemon = FindDaemonWindow(g_isPackaged);
    *outState = (hDaemon && IsWindow(hDaemon)) ? QVX_PEEK_STATE_RUNNING : QVX_PEEK_STATE_STOPPED;
    return QVX_OK;
}

int32_t Peek_StartOrReload(const char* hostExeUtf8) {
    std::lock_guard<std::mutex> opLock(g_daemonOpMutex);
    std::wstring daemonExe;
    std::wstring cfgPath;
    PeekDaemonConfig cfg{};
    bool autoStart = false;
    bool needSyncAutoStart = false;

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (hostExeUtf8 && hostExeUtf8[0] != '\0') {
            g_lastHostExe = Utf8ToWide(hostExeUtf8);
        }
        daemonExe = BuildDaemonExePathLocked();
        cfgPath = BuildConfigPathLocked();
        cfg = BuildBinaryConfigLocked(g_lastHostExe);
        autoStart = g_autoStart;
        needSyncAutoStart = !g_hasSyncedAutoStart || (g_lastSyncedAutoStart != autoStart);
    }

    if (daemonExe.empty() || GetFileAttributesW(daemonExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return QVX_E_MISSING_ASSET;
    }

    if (!WriteConfigFileAtomically(cfgPath, cfg)) {
        return QVX_E_FAIL;
    }
    const uint64_t newMtime = QueryFileMtimeTicks(cfgPath);
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_paramsModifiedInProc = false;
        g_lastKnownDiskMtime = newMtime;
    }
    if (needSyncAutoStart) {
        if (SyncAutoStart(autoStart, daemonExe, cfgPath)) {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_hasSyncedAutoStart = true;
            g_lastSyncedAutoStart = autoStart;
        }
    }

    HWND hDaemon = FindDaemonWindow(g_isPackaged);
    if (hDaemon && IsWindow(hDaemon)) {
        PostMessageW(hDaemon, WM_APP_PEEK_RELOAD, 0, 0);
        return QVX_OK;
    }

    std::wstring cmdLine = L"\"" + daemonExe + L"\"";
    if (!cfgPath.empty()) {
        cmdLine += L" --config \"" + cfgPath + L"\"";
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(
            daemonExe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
            CREATE_DEFAULT_ERROR_MODE, nullptr, nullptr, &si, &pi)) {
        return QVX_E_FAIL;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return QVX_OK;
}

int32_t Peek_StopDaemon(bool removeAutostart) {
    std::lock_guard<std::mutex> opLock(g_daemonOpMutex);
    if (removeAutostart) {
        if (SyncAutoStart(false, {}, {})) {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_hasSyncedAutoStart = true;
            g_lastSyncedAutoStart = false;
        }
    }

    HWND hDaemon = FindDaemonWindow(g_isPackaged);
    if (hDaemon && IsWindow(hDaemon)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hDaemon, &pid);
        HANDLE hProc = (pid != 0) ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
        PostMessageW(hDaemon, WM_APP_PEEK_SHUTDOWN, 0, 0);
        if (hProc) {
            WaitForSingleObject(hProc, 1500);
            CloseHandle(hProc);
        }
    }
    return QVX_OK;
}

int32_t Peek_GetAutoStartDetail(int32_t* outState) {
    if (!outState) return QVX_E_INVALIDARG;
    *outState = static_cast<int32_t>(QueryAutoStartDetail());
    return QVX_OK;
}

int32_t Peek_GetAutoStartState(bool* outEnabled) {
    if (!outEnabled) return QVX_E_INVALIDARG;
    *outEnabled = (QueryAutoStartDetail() == QVX_PEEK_AUTOSTART_ENABLED);
    return QVX_OK;
}

int32_t QueryFirstSelectedPathFromBrowser(IShellBrowser* browser, std::wstring& outPath) {
    outPath.clear();
    if (!browser) return QVX_S_FALSE;

    ComPtr<IShellView> shellView;
    HRESULT hr = browser->QueryActiveShellView(&shellView);
    if (FAILED(hr) || !shellView) return QVX_S_FALSE;

    ComPtr<IFolderView2> folderView;
    hr = shellView.As(&folderView);
    if (FAILED(hr) || !folderView) return QVX_S_FALSE;

    ComPtr<IShellItemArray> items;
    hr = folderView->GetSelection(FALSE, &items);
    if (FAILED(hr) || !items) return QVX_S_FALSE;

    DWORD count = 0;
    if (FAILED(items->GetCount(&count)) || count == 0) {
        return QVX_S_FALSE;
    }

    ComPtr<IShellItem> first;
    if (FAILED(items->GetItemAt(0, &first)) || !first) return QVX_S_FALSE;

    PWSTR pszPath = nullptr;
    hr = first->GetDisplayName(SIGDN_FILESYSPATH, &pszPath);
    if (FAILED(hr) || !pszPath || pszPath[0] == L'\0') {
        if (pszPath) CoTaskMemFree(pszPath);
        return QVX_S_FALSE;
    }

    outPath.assign(pszPath);
    CoTaskMemFree(pszPath);
    return QVX_OK;
}

void ReleaseShellWindowsCacheOnOwnerThreadLocked() noexcept {
    if (g_cachedShellWindows && g_shellWindowsThreadId == GetCurrentThreadId()) {
        g_cachedShellWindows->Release();
        g_cachedShellWindows = nullptr;
        g_shellWindowsThreadId = 0;
    }
}

HRESULT EnsureShellWindows(ComPtr<IShellWindows>& outSw) {
    std::lock_guard<std::mutex> lock(g_shellWindowsMutex);
    const DWORD tid = GetCurrentThreadId();
    if (g_cachedShellWindows && g_shellWindowsThreadId == tid) {
        outSw = g_cachedShellWindows;
        return S_OK;
    }

    // Never Release() an STA proxy from a different thread; overwrite only on owner thread.
    if (g_cachedShellWindows && g_shellWindowsThreadId == tid) {
        g_cachedShellWindows->Release();
        g_cachedShellWindows = nullptr;
        g_shellWindowsThreadId = 0;
    }

    ComPtr<IShellWindows> sw;
    HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw));
    if (SUCCEEDED(hr) && sw) {
        if (!g_cachedShellWindows || g_shellWindowsThreadId == tid) {
            g_cachedShellWindows = sw.Get();
            g_cachedShellWindows->AddRef();
            g_shellWindowsThreadId = tid;
        }
        outSw = sw;
    }
    return hr;
}

int32_t ResolvePathOnce(IShellWindows* sw, uint64_t targetTop, uint64_t targetTab, std::wstring& outPath, bool& outRpcError) {
    outPath.clear();
    outRpcError = false;
    if (!sw) return QVX_E_FAIL;

    if (targetTab == static_cast<uint64_t>(kDesktopTabSentinel)) {
        VARIANT vEmpty{};
        VariantInit(&vEmpty);
        long hwndVal = 0;
        ComPtr<IDispatch> disp;
        const HRESULT hr = sw->FindWindowSW(&vEmpty, &vEmpty, SWC_DESKTOP, &hwndVal, SWFO_NEEDDISPATCH, &disp);
        if (FAILED(hr)) {
            outRpcError = true;
            return QVX_E_FAIL;
        }
        if (!disp) return QVX_S_FALSE;
        ComPtr<IServiceProvider> sp;
        if (FAILED(disp.As(&sp)) || !sp) return QVX_S_FALSE;
        ComPtr<IShellBrowser> browser;
        if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) return QVX_S_FALSE;
        return QueryFirstSelectedPathFromBrowser(browser.Get(), outPath);
    }

    const HWND wantTop = reinterpret_cast<HWND>(static_cast<uintptr_t>(targetTop));
    const HWND wantTab = reinterpret_cast<HWND>(static_cast<uintptr_t>(targetTab));
    if (!wantTop && !wantTab) {
        return QVX_S_FALSE;
    }

    long count = 0;
    const HRESULT hrCount = sw->get_Count(&count);
    if (FAILED(hrCount)) {
        outRpcError = true;
        return QVX_E_FAIL;
    }

    HWND fallbackActiveTab = wantTab;
    if (!fallbackActiveTab && wantTop && IsWindow(wantTop)) {
        HWND child = FindWindowExW(wantTop, nullptr, L"ShellTabWindowClass", nullptr);
        while (child) {
            if (IsWindowVisible(child)) {
                fallbackActiveTab = child;
                break;
            }
            child = FindWindowExW(wantTop, child, L"ShellTabWindowClass", nullptr);
        }
    }

    ComPtr<IShellBrowser> singleTopFallbackBrowser;
    ComPtr<IShellBrowser> topSelfMatchBrowser;
    int topMatchCount = 0;

    for (long i = 0; i < count; ++i) {
        VARIANT vIdx{};
        vIdx.vt = VT_I4;
        vIdx.lVal = i;
        ComPtr<IDispatch> disp;
        if (FAILED(sw->Item(vIdx, &disp)) || !disp) continue;

        ComPtr<IWebBrowserApp> webApp;
        if (FAILED(disp.As(&webApp)) || !webApp) continue;

        SHANDLE_PTR rawTop = 0;
        if (FAILED(webApp->get_HWND(&rawTop))) continue;
        if (wantTop && reinterpret_cast<HWND>(rawTop) != wantTop) continue;

        ComPtr<IServiceProvider> sp;
        if (FAILED(webApp.As(&sp)) || !sp) continue;

        ComPtr<IShellBrowser> browser;
        if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) continue;

        ++topMatchCount;
        if (topMatchCount == 1) {
            singleTopFallbackBrowser = browser;
        } else {
            singleTopFallbackBrowser.Reset();
        }

        HWND hwndTab = nullptr;
        browser->GetWindow(&hwndTab);
        if (fallbackActiveTab && (!hwndTab || hwndTab != fallbackActiveTab)) {
            if (wantTop && hwndTab == wantTop && !topSelfMatchBrowser) {
                topSelfMatchBrowser = browser;
            }
            continue;
        }

        return QueryFirstSelectedPathFromBrowser(browser.Get(), outPath);
    }

    if (topSelfMatchBrowser) {
        return QueryFirstSelectedPathFromBrowser(topSelfMatchBrowser.Get(), outPath);
    }

    if (wantTop && topMatchCount == 1 && singleTopFallbackBrowser) {
        return QueryFirstSelectedPathFromBrowser(singleTopFallbackBrowser.Get(), outPath);
    }

    return QVX_S_FALSE;
}

int32_t Peek_ResolveSelectedPath(
    uint64_t targetTopHwnd,
    uint64_t targetTabHwnd,
    char* outPathUtf8,
    uint32_t maxOutBytes) {
    if (!outPathUtf8 || maxOutBytes == 0) return QVX_E_INVALIDARG;
    outPathUtf8[0] = '\0';

    ComPtr<IShellWindows> sw;
    if (FAILED(EnsureShellWindows(sw)) || !sw) {
        return QVX_E_FAIL;
    }

    std::wstring path;
    bool rpcError = false;
    int32_t rc = ResolvePathOnce(sw.Get(), targetTopHwnd, targetTabHwnd, path, rpcError);
    if (rpcError) {
        {
            std::lock_guard<std::mutex> lock(g_shellWindowsMutex);
            ReleaseShellWindowsCacheOnOwnerThreadLocked();
        }
        if (SUCCEEDED(EnsureShellWindows(sw)) && sw) {
            rc = ResolvePathOnce(sw.Get(), targetTopHwnd, targetTabHwnd, path, rpcError);
        }
    }

    if (rc != QVX_OK || path.empty()) {
        return rc;
    }

    const std::string utf8 = WideToUtf8(path);
    if (utf8.empty() || utf8.size() + 1 > maxOutBytes) {
        return QVX_E_FAIL;
    }
    std::memcpy(outPathUtf8, utf8.c_str(), utf8.size() + 1);
    return QVX_OK;
}

int32_t Peek_GetTriggerConfig(
    uint32_t* outMode,
    uint32_t* outModifiers,
    uint32_t* outVk,
    uint32_t* outIdleTimeoutSec) {
    std::wstring cfgPath;
    bool modifiedInProc = false;
    uint64_t knownMtime = 0;
    uint32_t encodedFallback = kDefaultTriggerHotkeyEncoded;
    uint32_t fallbackIdle = kDefaultIdleTimeoutSec;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        cfgPath = BuildConfigPathLocked();
        modifiedInProc = g_paramsModifiedInProc;
        knownMtime = g_lastKnownDiskMtime;
        encodedFallback = SanitizeEncodedHotkey(g_triggerHotkeyEncoded);
        fallbackIdle = ClampIdleTimeoutSec(static_cast<uint32_t>(g_idleTimeoutSec > 0 ? g_idleTimeoutSec : 45));
    }

    PeekDaemonConfig diskCfg{};
    uint64_t diskMtime = 0;
    const bool hasDisk = TryReadBinaryConfig(cfgPath, diskCfg, &diskMtime);
    const bool diskNewerThanInProc = hasDisk && (diskMtime != 0) && (diskMtime != knownMtime);
    if (hasDisk && (!modifiedInProc || diskNewerThanInProc)) {
        if (diskNewerThanInProc) {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_lastKnownDiskMtime = diskMtime;
            g_paramsModifiedInProc = false;
        }
        if (outMode) *outMode = diskCfg.triggerMode;
        if (outModifiers) *outModifiers = diskCfg.hotkeyModifiers;
        if (outVk) *outVk = diskCfg.hotkeyVk;
        if (outIdleTimeoutSec) *outIdleTimeoutSec = ClampIdleTimeoutSec(diskCfg.idleTimeoutSec);
    } else {
        const uint32_t mods = DecodeTriggerHotkeyMods(encodedFallback);
        const uint32_t vk = DecodeTriggerHotkeyVk(encodedFallback);
        const uint32_t mode = (mods == 0u && vk == VK_SPACE) ? kTriggerModeSpace : kTriggerModeCustom;
        if (outMode) *outMode = mode;
        if (outModifiers) *outModifiers = mods;
        if (outVk) *outVk = vk;
        if (outIdleTimeoutSec) *outIdleTimeoutSec = fallbackIdle;
    }
    return QVX_OK;
}

int32_t Peek_ProbeHotkey(uint32_t modifiers, uint32_t vk) {
    const uint32_t cleanMods = modifiers & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
    const uint32_t cleanVk = vk & 0xFFu;
    if (cleanVk == 0u) return QVX_E_INVALIDARG;

    HWND hDaemon = FindDaemonWindow(g_isPackaged);
    if (hDaemon && IsWindow(hDaemon)) {
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(
                hDaemon, WM_APP_PEEK_PROBE_HOTKEY,
                static_cast<WPARAM>(cleanMods), static_cast<LPARAM>(cleanVk),
                SMTO_ABORTIFHUNG, 500, &res)) {
            return (res != 0) ? QVX_OK : QVX_S_FALSE;
        }
    }

    constexpr int kLocalProbeId = 0x5156;
    if (!RegisterHotKey(nullptr, kLocalProbeId, cleanMods | MOD_NOREPEAT, cleanVk)) {
        return QVX_S_FALSE;
    }
    UnregisterHotKey(nullptr, kLocalProbeId);
    return QVX_OK;
}

const QVX_Peek_VTable g_peekVTable = {
    sizeof(QVX_Peek_VTable),
    QVX_PEEK_INTERFACE_VERSION,
    &Peek_GetDaemonState,
    &Peek_StartOrReload,
    &Peek_StopDaemon,
    &Peek_GetAutoStartState,
    &Peek_ResolveSelectedPath,
    &Peek_GetTriggerConfig,
    &Peek_GetAutoStartDetail,
    &Peek_ProbeHotkey
};

// ─── Core QVX Header Callbacks ───────────────────────────────────────────────

const void* Plugin_GetInterface(uint32_t interfaceId, uint32_t interfaceVersion) {
    if (interfaceId == QVX_IFACE_PEEK && interfaceVersion == QVX_PEEK_INTERFACE_VERSION) {
        return &g_peekVTable;
    }
    return nullptr;
}

int32_t Plugin_SetLanguage(const char* bcp47Lang) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_localeIdx = ParseLocaleIndex(bcp47Lang ? bcp47Lang : "");
    RebuildLocalizedParamsLocked();
    return QVX_OK;
}

uint32_t Plugin_GetParamCount(void) {
    return 3u;
}

const QVX_ParamDesc* Plugin_GetParamDesc(uint32_t index) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (!g_params.initialized) RebuildLocalizedParamsLocked();
    if (index >= 3u) return nullptr;
    return &g_params.descs[index];
}

int32_t Plugin_SetParamNumber(const char* paramId, float value) {
    if (!paramId) return QVX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const int32_t iv = static_cast<int32_t>(std::lround(value));
    const std::string_view id(paramId);
    if (id == "trigger_hotkey") {
        g_triggerHotkeyEncoded = SanitizeEncodedHotkey(iv >= 0 ? static_cast<uint32_t>(iv) : kDefaultTriggerHotkeyEncoded);
    } else if (id == "auto_start") {
        g_autoStart = (value != 0.0f);
    } else if (id == "idle_timeout_sec") {
        g_idleTimeoutSec = static_cast<int32_t>(ClampIdleTimeoutSec(static_cast<uint32_t>(iv > 0 ? iv : 45)));
    } else {
        return QVX_E_INVALIDARG;
    }
    if (!g_paramsModifiedInProc) {
        g_lastKnownDiskMtime = QueryFileMtimeTicks(BuildConfigPathLocked());
    }
    g_paramsModifiedInProc = true;
    return QVX_OK;
}

const QVX_PluginHeader g_pluginHeader = {
    sizeof(QVX_PluginHeader),
    QVX_ABI_VERSION,
    "com.quickview.shell.quick_peek",
    "Quick Peek",
    "QuickView Core Team",
    QVX_PLUGIN_VERSION_STR,
    QVX_FLAG_NONE,
    (1u << QVX_IFACE_PEEK),
    &Plugin_GetInterface,
    &Plugin_SetLanguage,
    &Plugin_GetParamCount,
    &Plugin_GetParamDesc,
    &Plugin_SetParamNumber,
    nullptr,
    nullptr,
    nullptr,
    nullptr
};

} // namespace

extern "C" {

QVX_API bool qvx_init(const QVX_HostServices* host, const QVX_PluginHeader** out_header) {
    if (!host || !out_header) return false;
    if (host->struct_size < sizeof(QVX_HostServices) || host->abi_version != QVX_ABI_VERSION) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_host = *host;
    g_hostValid = true;
    g_isPackaged = IsCurrentProcessPackaged();

    if (g_host.get_plugin_dir) {
        const char* pd = g_host.get_plugin_dir(g_host.host_ctx);
        if (pd && pd[0] != '\0') g_pluginDir = Utf8ToWide(pd);
    }
    if (g_host.get_data_dir) {
        const char* dd = g_host.get_data_dir(g_host.host_ctx);
        if (dd && dd[0] != '\0') g_dataDir = Utf8ToWide(dd);
    }
    g_paramsModifiedInProc = false;
    g_lastKnownDiskMtime = QueryFileMtimeTicks(BuildConfigPathLocked());
    g_hasSyncedAutoStart = false;
    if (!g_params.initialized) {
        RebuildLocalizedParamsLocked();
    }

    *out_header = &g_pluginHeader;
    return true;
}

QVX_API void qvx_shutdown(void) {
    {
        std::lock_guard<std::mutex> swLock(g_shellWindowsMutex);
        ReleaseShellWindowsCacheOnOwnerThreadLocked();
    }
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_hostValid = false;
}

} // extern "C"
