#pragma once
#include "qv_core/byte_source.h"
#include "qv_core/file_navigator.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/memory_governor.h"
#include "qv_core/pixel_frame.h"
#include "qv_rhi/sdf_ui.h"
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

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
                                          uint32_t target_max_edge, qv::core::PixelFrame& out_frame) = 0;
    virtual bool RasterizeMetafileFallback(qv::core::IByteSource& src, uint32_t max_edge,
                                           qv::core::PixelFrame& out_frame) = 0;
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
    void (*on_timer)(void* ctx, uint32_t timer_id) = nullptr;
    void (*on_drop_file)(void* ctx, std::string_view path_utf8) = nullptr;
    void (*on_app_message)(void* ctx, uint32_t msg_offset, uint64_t wparam, int64_t lparam) = nullptr;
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
    virtual void PostWindowAppMsg(uint32_t msg_offset, uint64_t wparam = 0, int64_t lparam = 0) noexcept = 0;
    virtual void SetTimerMs(uint32_t timer_id, uint32_t elapse_ms) noexcept = 0;
    virtual void KillTimerId(uint32_t timer_id) noexcept = 0;
    virtual void Close() noexcept = 0;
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

// Zero-DLL command line parser (tokenizes Win32 quote/backslash rules without shell32.dll).
std::vector<std::string> ParseCommandLineUtf8(std::u16string_view raw_cmd_line);
std::vector<std::string> GetProcessCommandLineArgsUtf8();

// Single-ReadFile fast reader (< 0.3 ms for QuickView.ini) and system queries.
bool ReadWholeFileBytes(std::string_view path_utf8, std::vector<uint8_t>& out_bytes);
uint64_t SteadyClockMs() noexcept;
HardwareMemoryInfo QueryHardwareMemory() noexcept;
uint32_t QueryPrimaryMonitorWorkAreaPx(int32_t out_rect[4], float* out_dpi_scale = nullptr) noexcept;
void DwmFlushSync() noexcept;

// Platform service factories.
std::unique_ptr<IPlatform> CreateWin32Platform();
std::unique_ptr<qv::core::IFileSystem> CreateWin32FileSystem();
std::unique_ptr<IFileWatcher> CreateWin32FileWatcher();
std::unique_ptr<IProcessRouter> CreateWin32ProcessRouter(std::string_view pipe_tag = "QuickView7");
std::unique_ptr<IWindow> CreateWin32Window(const WindowCreateDesc& desc, const WindowCallbacks& cb);

} // namespace qv::pal
