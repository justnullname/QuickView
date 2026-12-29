#pragma once
#include "viewer_plugin_decoder.h"
#include "qv_codecs/archive_vfs.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/svg_classifier.h"
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/view_state.h"
#include "qv_pal/explorer_cursor.h"
#include "qv_pal/platform.h"
#include "qv_pal/webview_svg_host.h"
#include "qv_rhi/rhi_device.h"
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

namespace qv::core { class FormatRegistry; }

namespace qv::app {

struct SvgRoiResult {
    qv::core::PixelFrame frame;
    float                pan_x = 0.0f;
    float                pan_y = 0.0f;
    uint32_t             dst_w = 0;
    uint32_t             dst_h = 0;
};

// Bridges SVG (LunaSVG debounced ROI + WebView2 4-class routing), PAL fallbacks
// (WinRT PDF / GDI+ Metafile / WIC), animation playback, ArchiveVFS, and Explorer cursor.
// All heavy subsystems (WebView2, COM, fallbacks) are strictly lazy-loaded post-Frame-0.
class ViewerMediaBridge {
public:
    static constexpr uint32_t kSvgRoiDebounceMs = 250u;

    ViewerMediaBridge() = default;
    ~ViewerMediaBridge();

    ViewerMediaBridge(const ViewerMediaBridge&) = delete;
    ViewerMediaBridge& operator=(const ViewerMediaBridge&) = delete;

    // Unified decode helper: tries built-in CodecRegistry first, then PAL isolated fallbacks
    // (WinRT PDF, GDI+ Metafile WMF/EMF/WMZ/EMZ, WIC for HEIC/BigTIFF/DDS/JXR).
    static std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> DecodeWithPalFallback(
        qv::codecs::CodecRegistry& codecs,
        qv::pal::IPlatform& platform,
        qv::core::IByteSource& src,
        std::string_view ext_utf8,
        const qv::codecs::DecodeRequest& req,
        qv::core::IPluginHost* plugin_host = nullptr,
        const qv::core::ConfigStore* config_store = nullptr,
        std::string_view file_path_utf8 = {},
        PluginDecodeMeta* out_plugin_meta = nullptr);

    // Notifies bridge that a new path is active; handles WebView2 complex SVG routing,
    // static PlutoSVG ROI state, and animation decoder arming.
    void OnImageActivated(void* native_hwnd,
                          std::string_view path_utf8,
                          const qv::core::PixelFrame& frame,
                          uint32_t viewport_w,
                          uint32_t viewport_h,
                          bool dir_has_other_web_files,
                          qv::pal::IPlatform& platform,
                          qv::codecs::CodecRegistry& codecs,
                          qv::rhi::IRhiDevice& rhi,
                          qv::pal::WebViewSurfaceReadyFn on_wv_ready,
                          void* cb_ctx);

    bool AcceptWebViewSurfaceReady(uint64_t generation_id,
                                   const qv::pal::WebViewSvgSurfaceInfo& info) noexcept;

    void SyncWebViewVisual(void* native_hwnd,
                           const qv::core::ViewState& view,
                           uint32_t client_w,
                           uint32_t client_h,
                           uint32_t backdrop_rgba8,
                           qv::rhi::IRhiDevice& rhi) const noexcept;

    void OnViewportResized(uint32_t client_w, uint32_t client_h, uint32_t max_texture_dim) noexcept;

    // Quick check for Frame 0: returns true if .svg/.svgz requires WebView2 (avoids flashing broken static preview).
    static bool SvgSourceNeedsWebView(qv::core::IByteSource& src, std::string_view ext_utf8);

    // Debounced SVG ROI refresh (LunaSVG 1:1 screen-aligned matrix ROI or WebView2 viewBox ROI).
    bool RefreshSvgRoiIfNeeded(const qv::core::ViewState& view,
                               uint32_t client_w,
                               uint32_t client_h,
                               uint32_t max_texture_dim,
                               qv::pal::IPlatform& platform,
                               SvgRoiResult& out_roi);

    // Steps animation decoder if active; returns next frame delay in ms (0 if not animated).
    uint32_t StepAnimation(qv::core::PixelFrame& out_frame);
    void StopAnimation() noexcept;
    void SuppressNextActivationOnce() noexcept { suppress_next_activation_ = true; }
    void ClearSuppressNextActivation() noexcept { suppress_next_activation_ = false; }
    bool IsAnimationActive() const noexcept { return anim_decoder_ != nullptr; }
    uint32_t AnimFrameIndex() const noexcept { return anim_frame_idx_; }
    uint32_t AnimFrameCount() const noexcept { return anim_decoder_ ? anim_decoder_->TotalFrames() : 0u; }
    uint32_t AnimFrameDelayMs() const noexcept;
    uint8_t AnimFrameDisposal() const noexcept;
    bool IsStaticSvgActive() const noexcept { return is_static_svg_; }
    bool IsStaticSvgMasked() const noexcept { return is_static_svg_masked_; }
    bool IsWebViewSvgActive() const noexcept { return is_webview_svg_; }
    bool IsWebViewSurfaceReady() const noexcept { return is_webview_svg_ && webview_surface_ready_; }
    bool IsWebViewRoiAllowed() const noexcept { return is_webview_svg_ && webview_allow_roi_; }
    uint64_t ActiveGeneration() const noexcept { return active_gen_; }

    // Periodic idle retention tick for WebView2 (30s / 180s auto-release).
    void TickRetention(uint64_t now_ms) noexcept;

    // Post-Frame-0 STA-safe Explorer cursor query.
    static qv::pal::ExplorerCursorState QueryExplorerCursorDeferred(std::string_view dir_utf8);

    // ArchiveVFS helper: opens a ZIP/RAR archive and returns the first image entry bytes if any.
    static bool TryOpenArchiveFirstImage(std::string_view archive_path_utf8,
                                         qv::pal::IPlatform& platform,
                                         std::vector<uint8_t>& out_bytes,
                                         std::string& out_entry_ext,
                                         const qv::core::FormatRegistry* fmt_reg = nullptr);

    void Shutdown() noexcept;

private:
    std::unique_ptr<qv::pal::IWebViewSvgHost>    webview_host_;
    std::unique_ptr<qv::codecs::IDecoder>        svg_roi_decoder_;
    std::unique_ptr<qv::codecs::IAnimationDecoder> anim_decoder_;
    std::unique_ptr<qv::core::IByteSource>       anim_src_;

    std::string active_path_utf8_;
    uint64_t    active_gen_ = 0;
    bool        is_static_svg_ = false;
    bool        is_static_svg_masked_ = false;
    bool        is_webview_svg_ = false;
    bool        webview_allow_roi_ = false;
    bool        webview_surface_ready_ = false;
    qv::pal::WebViewSvgSurfaceInfo webview_surface_{};
    uint32_t    svg_intrinsic_w_ = 0;
    uint32_t    svg_intrinsic_h_ = 0;
    uint32_t    anim_frame_idx_ = 0;
    uint32_t    anim_loops_done_ = 0;
    bool        suppress_next_activation_ = false;
};

} // namespace qv::app
