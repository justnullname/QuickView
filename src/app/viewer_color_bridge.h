#pragma once
#include "qv_codecs/color_pipeline.h"
#include "qv_core/config_store.h"
#include "qv_core/pixel_frame.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <cstdint>
#include <memory>
#include <vector>

namespace qv::app {

// Encapsulates DisplayColorMonitor, LcmsColorPipeline, embedded fallback ICCs (RCDATA 101..103),
// scRGB FP16 SwapChain switching, and UberCanvas 3D LUT / GainMap / ToneMap uniforms.
// Strictly lazy-initialized AFTER Frame 0 to preserve < 12 ms in-app cold-start overhead.
class ViewerColorBridge {
public:
    ViewerColorBridge() = default;
    ~ViewerColorBridge();

    ViewerColorBridge(const ViewerColorBridge&) = delete;
    ViewerColorBridge& operator=(const ViewerColorBridge&) = delete;

    void ReleaseGpuResources(qv::rhi::IRhiDevice* rhi) noexcept;

    // Called on Post-Frame-0 hydration or WM_DISPLAYCHANGE / monitor move.
    void RefreshDisplayState(void* native_hwnd, uint64_t now_ms, bool* out_headroom_changed = nullptr);

    // Captures current frame color metadata (and optional GainMap presence).
    void BindFrameColor(const qv::core::PixelFrame& frame, bool has_gain_map);

    // Populates UberCanvasUniforms color/HDR/LUT fields and switches SwapChain scRGB if needed.
    // Returns the active 3D LUT texture handle (or kInvalidTexture for identity bypass).
    qv::rhi::RhiTextureHandle PrepareCanvasColor(
        void* native_hwnd,
        uint32_t client_w,
        uint32_t client_h,
        const qv::core::AppConfig& cfg,
        qv::rhi::IRhiDevice& rhi,
        qv::rhi::UberCanvasUniforms& io_uniforms);

    float DisplayHeadroomStops() const noexcept;
    bool IsHdrOutputActive() const noexcept { return last_hdr_active_; }
    bool HasLut3D() const noexcept { return lut3d_tex_ != qv::rhi::kInvalidTexture; }
    float EffectivePeakNits() const noexcept { return display_state_.EffectivePeakNits(); }
    bool HasGainMap() const noexcept { return frame_has_gain_map_; }
    const qv::core::GainMapData& FrameGainMapMeta() const noexcept { return frame_gain_map_meta_; }
    float FramePeakScRgb() const noexcept { return frame_peak_scrgb_; }
    const qv::pal::DisplayColorState& DisplayState() const noexcept { return display_state_; }
    std::span<const uint8_t> FrameIccBytes() const noexcept { return frame_icc_copy_; }
    const qv::core::ColorMeta& FrameColorMeta() const noexcept { return frame_color_; }
    bool HasFrameColor() const noexcept { return has_frame_color_; }
    double LastColorScanMs() const noexcept { return last_color_scan_ms_; }
    double LastLutBakeMs() const noexcept { return last_lut_bake_ms_; }

private:
    void EnsureInitialized();
    static bool LoadEmbeddedIccResource(uint16_t rcdata_id, std::vector<uint8_t>& out_bytes);

    std::unique_ptr<qv::pal::IDisplayColorMonitor> display_monitor_;
    std::unique_ptr<qv::codecs::ColorPipeline>     color_pipeline_;
    qv::pal::DisplayColorState                     display_state_{};
    qv::pal::CrossMonitorReloadDebouncer           reload_debouncer_{};

    qv::core::ColorMeta                            frame_color_{};
    qv::core::GainMapData                          frame_gain_map_meta_{};
    std::vector<uint8_t>                           frame_icc_copy_;
    float                                          frame_peak_scrgb_ = 1.0f;
    bool                                           frame_has_gain_map_ = false;
    bool                                           has_frame_color_ = false;
    bool                                           last_hdr_active_ = false;

    qv::codecs::Lut3DKey                           uploaded_lut_key_{};
    bool                                           has_uploaded_lut_ = false;
    qv::rhi::RhiTextureHandle                      lut3d_tex_ = qv::rhi::kInvalidTexture;
    double                                         last_color_scan_ms_ = 0.0;
    double                                         last_lut_bake_ms_ = 0.0;
};

} // namespace qv::app
