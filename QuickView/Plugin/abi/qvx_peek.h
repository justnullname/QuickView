#pragma once
// ============================================================================
// qvx_peek.h - QuickView Plugin Architecture v3 Quick Peek Service ABI
// ============================================================================
// Pure C11 / C++23 POD interface for ultra-lightweight QuickLook-style preview:
// 1. Controls lifecycle & hot-reloading of the resident trigger daemon (QuickViewPeek.exe).
// 2. Manages per-user autostart (non-MSIX HKCU\Run).
// 3. Resolves selected file/folder paths in Win11 multi-tab Explorer & Desktop
//    using a cached IShellWindows instance inside --peek-viewer.
// ============================================================================

#include "qvx_core.h"

#define QVX_PEEK_INTERFACE_VERSION 0x00030000u

#ifdef __cplusplus
extern "C" {
#endif

typedef enum QVX_PeekDaemonState {
    QVX_PEEK_STATE_STOPPED = 0,
    QVX_PEEK_STATE_RUNNING = 1
} QVX_PeekDaemonState;

typedef enum QVX_PeekAutoStartState {
    QVX_PEEK_AUTOSTART_DISABLED           = 0,
    QVX_PEEK_AUTOSTART_ENABLED            = 1,
    QVX_PEEK_AUTOSTART_DISABLED_BY_USER   = 2, // MSIX Task Manager / Settings disabled by user
    QVX_PEEK_AUTOSTART_DISABLED_BY_POLICY = 3
} QVX_PeekAutoStartState;

typedef struct QVX_Peek_VTable {
    uint32_t struct_size;       // sizeof(QVX_Peek_VTable)
    uint32_t interface_version; // QVX_PEEK_INTERFACE_VERSION

    // Query whether the session's QuickViewPeek.exe resident daemon is currently alive.
    int32_t (*get_daemon_state)(int32_t* out_state);

    // Persist current plugin configuration, sync autostart, and start (or hot-reload) QuickViewPeek.exe.
    int32_t (*start_or_reload)(const char* host_exe_utf8);

    // Gracefully terminate QuickViewPeek.exe (and optionally remove autostart entry).
    int32_t (*stop_daemon)(bool remove_autostart);

    // Query whether autostart (HKCU\Run or MSIX StartupTask) is currently enabled.
    int32_t (*get_autostart_state)(bool* out_enabled);

    // Resolve the currently selected filesystem path for (target_top_hwnd, target_tab_hwnd).
    // target_tab_hwnd == 1 queries Desktop (SWC_DESKTOP).
    // Returns:
    //   QVX_OK      - resolved filesystem path written to out_path_utf8 (NUL-terminated)
    //   QVX_S_FALSE - no item selected (or virtual non-filesystem item); caller should ignore
    //   QVX_E_*     - COM/IPC error
    int32_t (*resolve_selected_path)(
        uint64_t target_top_hwnd,
        uint64_t target_tab_hwnd,
        char*    out_path_utf8,
        uint32_t max_out_bytes
    );

    // Query current trigger key configuration so --peek-viewer knows which key toggles hide.
    // out_mode: 0 = SpaceInExplorer, 1 = CustomGlobalHotkey
    int32_t (*get_trigger_config)(
        uint32_t* out_mode,
        uint32_t* out_modifiers,
        uint32_t* out_vk,
        uint32_t* out_idle_timeout_sec
    );

    // Detailed autostart status (distinguishes DisabledByUser / DisabledByPolicy in MSIX).
    int32_t (*get_autostart_detail)(int32_t* out_state);

    // Probe whether a system hotkey combination (win32 modifiers + virtual key) can be registered.
    // Returns QVX_OK if available, QVX_S_FALSE if already occupied by another app/OS, QVX_E_* on invalid arg.
    int32_t (*probe_hotkey)(uint32_t modifiers, uint32_t vk);
} QVX_Peek_VTable;

#ifdef __cplusplus
}
#endif
