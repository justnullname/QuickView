#pragma once
#include "qv_core/byte_source.h"
#include "qv_core/memory_governor.h"
#include "qv_core/pixel_frame.h"
#include "qv_rhi/sdf_ui.h"
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace qv::pal {

struct ImeAnchor {
    bool  active = false;
    float caret_x_px = 0.0f;
    float caret_y_px = 0.0f;
    float line_h_px = 16.0f;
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

// Win32 VirtualAlloc / VirtualFree hooks for qv::core::ScratchArena.
qv::core::VirtualMemOps GetWin32VirtualMemOps() noexcept;

} // namespace qv::pal
