#pragma once
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_core/pixel_frame.h"
#include <cstdint>
#include <memory>

namespace qv::rhi {

// Logical texture bundle handle (0 = invalid).
// A single handle may own multi-plane YUV SRVs (planes 0..2) plus an optional GainMap SRV.
using RhiTextureHandle = uint64_t;
inline constexpr RhiTextureHandle kInvalidTexture = 0;

enum class RhiTextureFormat : uint8_t {
    BGRA8_UNORM, RGBA8_UNORM, RGBA16_UNORM, RGBA16_FLOAT,
    R8_UNORM, RG8_UNORM, R16_UNORM, RG16_UNORM,
    LUT3D_RGBA16_FLOAT
};

enum class SampleFilterMode : uint8_t { Point = 0, Bilinear = 1, Bicubic = 2, Fsr1Easu = 3 };
enum class CanvasBgMode : uint8_t {
    DarkSolid = 0,
    LightSolid = 1,
    CustomSolid = 2,
    Checkerboard = 3,
    TransparentMica = 4
};

struct RhiTextureDesc {
    uint32_t         width = 0;
    uint32_t         height = 0;
    uint32_t         depth = 1;
    uint32_t         mip_levels = 1;
    RhiTextureFormat format = RhiTextureFormat::BGRA8_UNORM;
};

struct Frame0BlitDesc {
    void*          native_hwnd = nullptr;
    const uint8_t* bgra_pixels = nullptr;
    uint32_t       img_w = 0;
    uint32_t       img_h = 0;
    uint32_t       stride = 0;
    uint8_t        exif_orientation = 1; // 1..8 applied during Frame 0 blit to prevent takeover jump
    bool           has_alpha = false;
    bool           use_nearest = false;
    CanvasBgMode   bg_mode = CanvasBgMode::DarkSolid;
    float          dst_rect[4] = {};     // x, y, w, h in physical client pixels
    uint32_t       bg_rgba8 = 0xFF141414u;
};

enum UberCanvasFlags : uint32_t {
    UBER_FLAG_NONE                 = 0,
    UBER_FLAG_USE_LUT3D            = 1u << 0,
    UBER_FLAG_ENABLE_GAMUT_WARNING = 1u << 1,
    UBER_FLAG_HAS_GAIN_MAP         = 1u << 2,
    UBER_FLAG_USE_TILE_ATLAS       = 1u << 3,
    UBER_FLAG_INPUT_PREMULTIPLIED  = 1u << 4,
};

// Explicitly 16-byte aligned and free of C++ bool to match HLSL cbuffer packing 1:1 (144 bytes).
struct alignas(16) UberCanvasUniforms {
    float    viewport_size[2] = {};
    float    image_size[2] = {};
    float    pan_offset[2] = {};
    float    zoom_scale = 1.0f;
    uint32_t ortho_rot_flip = 0;
    uint32_t filter_mode = 0;
    uint32_t input_pix_fmt = 0;
    uint32_t yuv_matrix = 0;
    uint32_t transfer_fn = 0;
    float    exposure_gain = 1.0f;
    float    paper_white_scrgb = 1.0f;
    float    display_peak_scrgb = 1.0f;
    float    split_ratio = -1.0f;
    uint32_t bg_mode = 0;
    uint32_t bg_color_rgba8 = 0xFF141414u;
    uint32_t flags = UBER_FLAG_NONE;
    float    gain_map_weight = 0.0f;
    float    tone_map_params[16] = {};
};
static_assert(sizeof(UberCanvasUniforms) == 144,
              "UberCanvasUniforms must match 9 x float4 HLSL cbuffer layout");

constexpr uint32_t PackOrthoRotFlipD4(uint8_t total_rot_cw_steps, bool phys_flip_h) noexcept {
    return (static_cast<uint32_t>(total_rot_cw_steps) & 3u) | (phys_flip_h ? 4u : 0u);
}

constexpr uint32_t PackYuvMatrixUniform(qv::core::YuvMatrix mat, bool full_range) noexcept {
    return static_cast<uint32_t>(mat) | (full_range ? 0x100u : 0u);
}

struct TileIndirectionView {
    RhiTextureHandle tile_atlas_tex = kInvalidTexture;
    RhiTextureHandle indirection_lut_tex = kInvalidTexture;
    uint32_t         atlas_tiles_x = 0;
    uint32_t         atlas_tiles_y = 0;
    uint8_t          base_min_lod = 0;
};

class IRhiDevice {
public:
    virtual ~IRhiDevice() = default;

    // Prepares cached Frame 0 DIB for synchronous WM_PAINT unveiling (< 1.5 ms, zero D3D11).
    virtual bool PresentFrame0Gdi(const Frame0BlitDesc& desc) noexcept = 0;
    // Services WM_PAINT: blits cached Frame 0 before takeover; scrubs GDI redirection surface
    // to 0x00000000 after takeover when transparent/Mica mode is active.
    virtual void OnWindowPaint(void* native_hwnd) noexcept = 0;

    // Async GPU readiness & zero-flicker atomic DComp takeover.
    virtual bool BeginAsyncInit(void* native_hwnd, bool prefer_low_power_gpu) = 0;
    virtual bool IsGpuReady() const noexcept = 0;
    virtual bool IsTakeoverCommitted(void* native_hwnd) const noexcept = 0;
    virtual bool CommitAtomicTakeover(void* native_hwnd) noexcept = 0;
    virtual void ResizeWindow(void* native_hwnd, uint32_t width, uint32_t height, bool hdr_scrgb) = 0;
    virtual void SetTransparentBackdrop(void* native_hwnd, bool transparent) noexcept = 0;
    virtual void SetRootOpacity(void* native_hwnd, float opacity) noexcept = 0;
    virtual uint32_t MaxTextureExtent() const noexcept = 0;
    virtual bool IsTexturePremultiplied(RhiTextureHandle handle) const noexcept = 0;

    virtual RhiTextureHandle UploadPixelFrame(const qv::core::PixelFrame& frame, bool gen_mips) = 0;
    virtual RhiTextureHandle CreateOrUpdateLut3D(uint32_t dim, const uint16_t* rgba16f) = 0;
    virtual qv::core::TileAtlasSlot UploadTileToAtlas(
        const qv::core::PixelFrame& tile_frame, qv::core::TileKey key) = 0;
    virtual void EvictTileSlot(qv::core::TileAtlasSlot slot) noexcept = 0;
    virtual void ReleaseTexture(RhiTextureHandle handle) noexcept = 0;

    virtual void BeginFrame(void* native_hwnd, uint32_t clear_rgba8) = 0;
    virtual void DrawCanvas(RhiTextureHandle primary_tex, RhiTextureHandle secondary_tex,
                            RhiTextureHandle lut3d_tex,
                            const TileIndirectionView* tile_view,
                            const UberCanvasUniforms& u) = 0;
    virtual void EndFrameAndPresent(void* native_hwnd, bool vsync) = 0;

    // Simulates device loss & exercises clean D3D11 + SwapChain + DComp recovery in tests.
    virtual bool SimulateDeviceLostForTesting(void* native_hwnd) = 0;
};

std::unique_ptr<IRhiDevice> CreateD3D11RhiDevice(qv::core::MemoryBudgetGovernor* governor = nullptr);
uint32_t GetRhiLayerVersion() noexcept;

} // namespace qv::rhi
