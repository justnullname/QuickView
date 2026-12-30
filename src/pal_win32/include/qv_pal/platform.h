#pragma once
#include "qv_core/byte_source.h"
#include "qv_core/file_navigator.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/memory_governor.h"
#include "qv_core/ocr_service.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/theme_system.h"
#include "qv_core/types.h"
#include "qv_rhi/sdf_ui.h"
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core { class IPluginLoader; struct OpenFilterGroup; }

namespace qv::pal {

struct ImeAnchor {
    bool  active = false;
    float caret_x_px = 0.0f;
    float caret_y_px = 0.0f;
    float line_h_px = 16.0f;
};

struct HardwareMemoryInfo {
    uint64_t total_ram_bytes = 0;
    uint64_t avail_ram_bytes = 0;
    uint64_t avail_pagefile_bytes = 0;
};

struct DisplayColorState {
    uint64_t             monitor_id = 0;
    bool                 is_valid = false;
    bool                 is_hdr_active = false;
    bool                 is_hdr_supported = false;
    bool                 is_wcg_acm_active = false;
    float                max_luminance_nits = 80.0f;
    float                sdr_white_nits = 80.0f;
    float                red_xy[2] = {0.64f, 0.33f};
    float                green_xy[2] = {0.30f, 0.60f};
    float                blue_xy[2] = {0.15f, 0.06f};
    float                white_xy[2] = {0.3127f, 0.3290f};
    uint64_t             monitor_icc_hash64 = 0;
    std::vector<uint8_t> monitor_icc_bytes;

    // Enforces audit 02#11 safety clamps: SDR white <=0 -> 80 nits, HDR peak <400 -> 1000 nits.
    float EffectiveSdrWhiteNits() const noexcept;
    float EffectivePeakNits(float peak_nits_override = 0.0f) const noexcept;
    float HdrHeadroomStops(float peak_nits_override = 0.0f) const noexcept;
};

// Pure debounce helper for cross-monitor GainMap reload throttling (250ms & >= 0.05 stops, audit 02#11).
struct CrossMonitorReloadDebouncer {
    uint64_t last_reload_ms = 0;
    float    last_headroom_stops = -1.0f;
    bool     has_baseline = false;

    bool ShouldTriggerReload(float new_headroom_stops, uint64_t now_ms) noexcept;
    void Reset() noexcept;
};

class IDisplayColorMonitor {
public:
    virtual ~IDisplayColorMonitor() = default;
    virtual bool QueryForWindow(void* native_hwnd, DisplayColorState& out_state) = 0;
    virtual bool QueryForPrimaryMonitor(DisplayColorState& out_state) = 0;
    virtual void InvalidateCache() noexcept = 0;
    virtual size_t CachedMonitorCount() const noexcept = 0;
};

struct HotVmemStats {
    size_t cached_slot_count = 0;
    size_t cached_bytes = 0;
    uint64_t hit_count = 0;
    uint64_t miss_count = 0;
    uint64_t release_count = 0;
};

enum class BackdropStyle : uint8_t {
    Opaque = 0,
    TransparentOverlay = 1,
    Mica = 2,
    MicaAlt = 3,
    Acrylic = 4
};

enum class RouteOutcome : uint8_t {
    Independent = 0,
    BecameMaster = 1,
    RoutedToMaster = 2
};

// Strictly isolated in qv_pal_win32/fallback/ (runtime LoadLibrary("d2d1.dll") / gdiplus.dll).
class IFallbackRasterizer {
public:
    virtual ~IFallbackRasterizer() = default;
    virtual bool RasterizePdfPageFallback(qv::core::IByteSource& src, uint32_t page_index,
                                          uint32_t target_max_edge, qv::core::PixelFrame& out_frame,
                                          uint32_t* out_page_count = nullptr) = 0;
    virtual bool RasterizePdfPageRoiFallback(qv::core::IByteSource& src, uint32_t page_index,
                                             const float norm_rect[4],
                                             uint32_t dst_w, uint32_t dst_h,
                                             qv::core::PixelFrame& out_frame) = 0;
    virtual bool RasterizeMetafileFallback(qv::core::IByteSource& src, uint32_t max_edge,
                                           qv::core::PixelFrame& out_frame) = 0;
    virtual bool RasterizeWicFallback(qv::core::IByteSource& src, uint32_t target_max_edge,
                                      qv::core::PixelFrame& out_frame,
                                      const bool* cancel_flag = nullptr) = 0;
    virtual bool RecognizeOcrFallback(const qv::core::PixelFrame& bgra,
                                      std::string_view lang_hint,
                                      const bool* cancel_flag,
                                      qv::core::OcrDocument& out_doc) {
        (void)bgra; (void)lang_hint; (void)cancel_flag; out_doc.Clear();
        return false;
    }
};

class IFileWatcher {
public:
    virtual ~IFileWatcher() = default;
    virtual bool WatchDirectory(std::string_view dir_utf8,
                                void (*on_debounced_change)(void* ctx), void* ctx) = 0;
    virtual void SuppressSelfEchoMs(uint32_t window_ms) noexcept = 0;
    virtual void Stop() noexcept = 0;
};

class IProcessRouter {
public:
    virtual ~IProcessRouter() = default;
    virtual RouteOutcome TryRoute(bool single_instance_enabled, std::string_view path_utf8) = 0;
    virtual bool StartMasterServer(
        void (*on_routed_path)(void* ctx, std::string_view path_utf8, uint64_t fg_caller_hwnd),
        void* ctx) = 0;
    virtual void Shutdown() noexcept = 0;
};

struct WindowCreateDesc {
    std::string_view title_utf8 = "QuickView";
    int32_t          x = 100;
    int32_t          y = 100;
    int32_t          width = 800;
    int32_t          height = 600;
    bool             always_on_top = false;
    bool             start_maximized = false;
    bool             start_fullscreen = false;
};

struct WindowCallbacks {
    void* user_ctx = nullptr;
    void (*on_paint)(void* ctx, void* native_hwnd) = nullptr;
    void (*on_resize)(void* ctx, void* native_hwnd, uint32_t client_w, uint32_t client_h,
                      bool is_minimized, bool is_maximized) = nullptr;
    void (*on_dpi_changed)(void* ctx, void* native_hwnd, uint32_t new_dpi,
                           const int32_t suggested_rect[4]) = nullptr;
    void (*on_input)(void* ctx, const qv::core::InputEvent& ev) = nullptr;
    void (*on_ime_composition)(void* ctx, std::string_view comp_utf8, uint32_t cursor_utf8_bytes) = nullptr;
    void (*on_timer)(void* ctx, uint32_t timer_id) = nullptr;
    void (*on_drop_file)(void* ctx, std::string_view path_utf8) = nullptr;
    void (*on_app_message)(void* ctx, uint32_t msg_offset, uint64_t wparam, int64_t lparam) = nullptr;
    void (*on_theme_changed)(void* ctx, void* native_hwnd) = nullptr;
    bool (*on_close_requested)(void* ctx, void* native_hwnd) = nullptr;
    void (*on_destroyed)(void* ctx, void* native_hwnd) = nullptr;
};

class IWindow {
public:
    virtual ~IWindow() = default;
    virtual void* NativeHandle() const noexcept = 0;
    // Unveils hidden window via ShowWindow + UpdateWindow so Frame 0 blits synchronously in WM_PAINT.
    virtual void ShowAndPresentInitial(bool activate) noexcept = 0;
    virtual bool IsVisible() const noexcept = 0;
    virtual void Invalidate() noexcept = 0;
    virtual void SetTitle(std::string_view title_utf8) = 0;
    virtual void SetWindowRectPx(int32_t x, int32_t y, int32_t w, int32_t h, bool activate) noexcept = 0;
    virtual void GetWindowRectPx(int32_t out_rect[4]) const noexcept = 0;
    virtual void GetNormalRestoreRectPx(int32_t out_rect[4]) const noexcept = 0;
    virtual void GetClientSizePx(uint32_t& out_w, uint32_t& out_h) const noexcept = 0;
    virtual void GetMonitorWorkAreaPx(int32_t out_rect[4]) const noexcept = 0;
    virtual float DpiScale() const noexcept = 0;
    virtual void SetAlwaysOnTop(bool topmost) noexcept = 0;
    virtual bool IsAlwaysOnTop() const noexcept = 0;
    virtual void SetFullscreen(bool fullscreen) noexcept = 0;
    virtual bool IsFullscreen() const noexcept = 0;
    virtual bool IsMinimized() const noexcept = 0;
    virtual bool IsMaximized() const noexcept = 0;
    // Deferred post-Frame-0 hydration: loads dwmapi/imm32/shell32 only AFTER Frame 0 is presented.
    virtual void ApplyPostFrame0Hydration(bool enable_drag_drop) noexcept = 0;
    virtual bool SetBackdropStyle(BackdropStyle style) noexcept = 0;
    virtual BackdropStyle GetBackdropStyle() const noexcept = 0;
    virtual void ApplyThemeChrome(bool is_dark, uint32_t border_argb8) noexcept = 0;
    virtual void SetRoundedCorners(bool rounded) noexcept { (void)rounded; }
    virtual void PostWindowAppMsg(uint32_t msg_offset, uint64_t wparam = 0, int64_t lparam = 0) noexcept = 0;
    virtual void SetTimerMs(uint32_t timer_id, uint32_t elapse_ms) noexcept = 0;
    virtual void KillTimerId(uint32_t timer_id) noexcept = 0;
    virtual void SetCursorShape(qv::core::CursorShape shape) noexcept { (void)shape; }
    virtual void SetMinTrackSizePx(int32_t min_w, int32_t min_h) noexcept { (void)min_w; (void)min_h; }
    virtual void Close() noexcept = 0;
};

struct PopupCallbacks {
    void* user_ctx = nullptr;
    void (*on_mouse_move)(void* ctx, float local_x_px, float local_y_px) = nullptr;
    void (*on_mouse_leave)(void* ctx) = nullptr;
    void (*on_mouse_button)(void* ctx, qv::core::MouseButton button, bool down,
                            float local_x_px, float local_y_px) = nullptr;
    void (*on_mouse_wheel)(void* ctx, float delta, float local_x_px, float local_y_px) = nullptr;
    void (*on_paint)(void* ctx, void* native_hwnd) = nullptr;
};

// Zero-focus-churn pooled popup window (WS_POPUP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP).
class IPopupWindow {
public:
    virtual ~IPopupWindow() = default;
    virtual void* NativeHandle() const noexcept = 0;
    virtual void PrepareBoundsPx(int32_t screen_x, int32_t screen_y, int32_t w, int32_t h) noexcept {
        (void)screen_x; (void)screen_y; (void)w; (void)h;
    }
    virtual void ShowAtPx(int32_t screen_x, int32_t screen_y, int32_t w, int32_t h) noexcept = 0;
    virtual void Hide() noexcept = 0;
    virtual bool IsVisible() const noexcept = 0;
    // backdrop_style: 0=Acrylic (DWMSBT_TRANSIENTWINDOW), 1=Mica (DWMSBT_MAINWINDOW), 2=Mica Alt (DWMSBT_TABBEDWINDOW).
    virtual void ConfigureBackdrop(int32_t backdrop_style, bool glass_enabled,
                                   bool is_dark, bool rounded_corners) noexcept = 0;
    virtual void GetScreenRectPx(int32_t out_rect[4]) const noexcept = 0;
    virtual void GetClientSizePx(uint32_t& out_w, uint32_t& out_h) const noexcept = 0;
    virtual float DpiScale() const noexcept = 0;
    virtual void SetCursorShape(qv::core::CursorShape shape) noexcept = 0;
};

class IPlatform {
public:
    virtual ~IPlatform() = default;
    virtual bool IsPackagedMsix() const noexcept = 0;
    virtual bool IsPortableMode() const noexcept = 0;
    virtual std::string ExeDirUtf8() const = 0;
    virtual std::string ConfigPathUtf8() const = 0;
    virtual std::unique_ptr<qv::core::IByteSource> OpenByteSource(
        std::string_view path_utf8, bool allow_mmap) = 0;
    virtual bool IsCloudPlaceholder(std::string_view path_utf8) const noexcept = 0;
    virtual qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept = 0;
    virtual IFallbackRasterizer& FallbackRasterizer() noexcept = 0;
    virtual void UpdateImeAnchor(void* native_hwnd, const ImeAnchor& anchor) noexcept = 0;
};

// Single authorized UTF-8 <-> UTF-16 conversion entrypoints (implemented in win_utf8.cpp).
std::u16string Utf8ToUtf16(std::string_view utf8);
std::string Utf16ToUtf8(std::u16string_view utf16);

// Win32 VirtualAlloc / VirtualFree hooks for qv::core::ScratchArena and large PixelFrames.
qv::core::VirtualMemOps GetWin32VirtualMemOps() noexcept;
qv::core::FrameAllocHooks GetWin32FrameAllocHooks() noexcept;
// Bounded hot-page slot trimmer (MEM_RELEASE) for MemoryBudgetGovernor pressure/standby callbacks.
void TrimWin32HotVmemSlots(void* unused_ctx = nullptr) noexcept;
// Direct hot-page pool entrypoints & stats (also testable under Debug-ASan without weakening frame ASan).
void* AllocHotVmemBytes(size_t bytes) noexcept;
void FreeHotVmemBytes(void* ptr) noexcept;
// Isolated VirtualAlloc(MEM_RESERVE|MEM_COMMIT) / VirtualFree(MEM_RELEASE) for Titan Tier 3 Master cache
// (strictly bypasses HotVmemPool so closing/switching giant images leaves zero residual commit).
void* AllocDedicatedVirtualBytes(size_t bytes) noexcept;
void FreeDedicatedVirtualBytes(void* ptr) noexcept;
// Queries available free bytes on the %TEMP% volume (0 on failure).
uint64_t QueryTempDirFreeBytes() noexcept;
// Direct Sparse Temp-MMF allocation (>=256 MiB giant frames in WinFrameAlloc, also directly testable under ASan).
// Falls back safely to VirtualAlloc if %TEMP% free space < total + min_free_reserve_bytes or mapping fails.
void* AllocSparseTempMmfBytes(size_t bytes,
                              uint64_t min_free_reserve_bytes = 512ull * 1024ull * 1024ull,
                              bool* out_used_mmf = nullptr) noexcept;
void FreeSparseTempMmfBytes(void* ptr) noexcept;
// Flushes dirty mapped pages and trims working set for a completed stripe (page-aligned inward).
void FlushAndTrimMmfRange(void* addr, size_t bytes) noexcept;
void TrimExpiredHotVmemSlots(uint64_t now_ms, uint64_t idle_ttl_ms = 2000u) noexcept;
HotVmemStats GetHotVmemStats() noexcept;
void ResetHotVmemForTesting() noexcept;

// Zero-DLL command line parser (tokenizes Win32 quote/backslash rules without shell32.dll).
std::vector<std::string> ParseCommandLineUtf8(std::u16string_view raw_cmd_line);
std::vector<std::string> GetProcessCommandLineArgsUtf8();

// Single-ReadFile fast reader (< 0.3 ms for config.json), atomic replace writer, and path resolver.
bool ReadWholeFileBytes(std::string_view path_utf8, std::vector<uint8_t>& out_bytes);
bool WriteFileAtomic(std::string_view path_utf8, std::span<const uint8_t> bytes) noexcept;
std::string ResolveConfigJsonPathUtf8(bool is_msix, std::string_view exe_dir_utf8,
                                      bool* out_is_portable = nullptr);
uint64_t SteadyClockMs() noexcept;
HardwareMemoryInfo QueryHardwareMemory() noexcept;
uint32_t QueryPrimaryMonitorWorkAreaPx(int32_t out_rect[4], float* out_dpi_scale = nullptr) noexcept;
qv::core::SystemThemeSnapshot QueryWin32SystemTheme() noexcept;
std::string_view DetectSystemLocaleBcp47() noexcept;
void DwmFlushSync() noexcept;
bool OpenExternalUrlUtf8(std::string_view url_utf8) noexcept;
int32_t QueryLocalUtcOffsetMinutes() noexcept;
void ComputeFullGridMinClientSizePx(float min_size_dp, float dpi_scale,
                                    const int32_t work_area[4],
                                    int32_t& out_w, int32_t& out_h) noexcept;

// Platform service factories.
std::unique_ptr<IPlatform> CreateWin32Platform();
std::unique_ptr<qv::core::IFileSystem> CreateWin32FileSystem();
std::unique_ptr<IFileWatcher> CreateWin32FileWatcher();
std::unique_ptr<IProcessRouter> CreateWin32ProcessRouter(std::string_view pipe_tag = "QuickView7");
std::unique_ptr<IWindow> CreateWin32Window(const WindowCreateDesc& desc, const WindowCallbacks& cb);
std::unique_ptr<IPopupWindow> CreateWin32PopupWindow(void* owner_hwnd, const PopupCallbacks& cb);
std::unique_ptr<IDisplayColorMonitor> CreateWin32DisplayColorMonitor();
std::unique_ptr<qv::core::IPluginLoader> CreateWin32PluginLoader();

bool GetWindowClientScreenRectPx(void* native_hwnd, int32_t out_rect[4]) noexcept;
void MinimizeWindowHwnd(void* native_hwnd) noexcept;
void ToggleMaximizeRestoreHwnd(void* native_hwnd) noexcept;
bool QueryMonitorWorkAreaAtPointPx(int32_t screen_x, int32_t screen_y,
                                   int32_t out_rect[4], float* out_dpi_scale = nullptr) noexcept;
bool ShowOpenImageFileDialogUtf8(void* owner_hwnd, std::string& out_path_utf8,
                                 std::span<const qv::core::OpenFilterGroup> filter_groups = {},
                                 std::string_view all_files_label_utf8 = {}) noexcept;
bool ShowSaveJsonFileDialogUtf8(void* owner_hwnd, std::string_view default_name_utf8, std::string& out_path_utf8) noexcept;
bool ShowOpenJsonFileDialogUtf8(void* owner_hwnd, std::string& out_path_utf8) noexcept;
bool ShowFileInExplorerUtf8(std::string_view file_path_utf8) noexcept;
bool MoveFileToRecycleBinUtf8(void* owner_hwnd, std::string_view file_path_utf8) noexcept;
bool EditFileInDefaultAppUtf8(std::string_view file_path_utf8) noexcept;
bool ShowOpenWithDialogUtf8(void* owner_hwnd, std::string_view file_path_utf8) noexcept;
bool OpenParentFolderUtf8(std::string_view file_path_utf8) noexcept;
bool OpenFolderUtf8(std::string_view dir_path_utf8) noexcept;

} // namespace qv::pal
