#pragma once
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qv::rhi::detail {

// Minimal RAII COM smart pointer (avoids WRL/ATL headers and exceptions).
template <typename T>
class ComRef {
public:
    ComRef() noexcept = default;
    ~ComRef() { Reset(); }

    ComRef(const ComRef& o) noexcept : ptr_(o.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    ComRef& operator=(const ComRef& o) noexcept {
        if (this != &o) {
            Reset();
            ptr_ = o.ptr_;
            if (ptr_) ptr_->AddRef();
        }
        return *this;
    }
    ComRef(ComRef&& o) noexcept : ptr_(o.ptr_) { o.ptr_ = nullptr; }
    ComRef& operator=(ComRef&& o) noexcept {
        if (this != &o) {
            Reset();
            ptr_ = o.ptr_;
            o.ptr_ = nullptr;
        }
        return *this;
    }

    void Reset() noexcept {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

    T* Get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    T** Put() noexcept {
        Reset();
        return &ptr_;
    }

private:
    T* ptr_ = nullptr;
};

struct RhiDynamicApi {
    using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    using PFN_D3D11CreateDevice = HRESULT(WINAPI*)(
        IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
        const D3D_FEATURE_LEVEL*, UINT, UINT,
        ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    using PFN_DCompositionCreateDevice2 = HRESULT(WINAPI*)(IUnknown*, REFIID, void**);
    using PFN_DCompositionCreateDevice = HRESULT(WINAPI*)(IDXGIDevice*, REFIID, void**);

    PFN_CreateDXGIFactory1        CreateDxgiFactory1 = nullptr;
    PFN_D3D11CreateDevice         CreateD3D11Device = nullptr;
    PFN_DCompositionCreateDevice2 CreateDCompDevice2 = nullptr;
    PFN_DCompositionCreateDevice  CreateDCompDevice = nullptr;
    bool                          loaded = false;
};

const RhiDynamicApi& GetRhiDynamicApi() noexcept;

struct TextureEntry {
    RhiTextureHandle                 handle = kInvalidTexture;
    qv::core::PixelFormat            src_format = qv::core::PixelFormat::Unknown;
    uint32_t                         logical_width = 0;
    uint32_t                         logical_height = 0;
    uint32_t                         tex_width = 0;
    uint32_t                         tex_height = 0;
    uint32_t                         plane_count = 0;
    bool                             is_lut3d = false;
    bool                             has_gain_map = false;
    bool                             is_premultiplied = false;
    uint32_t                         yuv_matrix_packed = 0;
    GainMapUniforms                  gain_map_uniforms{};
    ComRef<ID3D11Texture2D>          textures[3]{};
    ComRef<ID3D11ShaderResourceView> srvs[3]{};
    ComRef<ID3D11Texture2D>          gain_map_tex;
    ComRef<ID3D11ShaderResourceView> gain_map_srv;
    ComRef<ID3D11Texture3D>          lut3d_tex;
    ComRef<ID3D11ShaderResourceView> lut3d_srv;
    size_t                           vram_bytes = 0;
};

class TexturePool {
public:
    explicit TexturePool(qv::core::MemoryBudgetGovernor* governor) noexcept;
    ~TexturePool();

    RhiTextureHandle UploadFrame(ID3D11Device* device, uint32_t max_tex_extent,
                                 const qv::core::PixelFrame& frame, bool gen_mips);
    RhiTextureHandle CreateOrUpdateLut3D(ID3D11Device* device, uint32_t dim, const uint16_t* rgba16f);
    const TextureEntry* Find(RhiTextureHandle handle) const noexcept;
    void Release(RhiTextureHandle handle) noexcept;
    void ReleaseAll() noexcept;

private:
    qv::core::MemoryBudgetGovernor* governor_ = nullptr;
    uint64_t                        next_handle_ = 1;
    std::vector<TextureEntry>       entries_;
};

class TileAtlasPool {
public:
    explicit TileAtlasPool(qv::core::MemoryBudgetGovernor* governor) noexcept;
    ~TileAtlasPool();

    qv::core::TileAtlasSlot UploadTile(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                       const qv::core::PixelFrame& tile_frame, qv::core::TileKey key);
    void EvictSlot(qv::core::TileAtlasSlot slot) noexcept;
    TileIndirectionView UpdateIndirection(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                          uint32_t logical_w, uint32_t logical_h,
                                          uint8_t base_min_lod, const qv::core::MipPyramid& pyramid);
    ID3D11ShaderResourceView* AtlasSrv() const noexcept { return atlas_srv_.Get(); }
    ID3D11ShaderResourceView* IndirectionSrv() const noexcept { return indir_srv_.Get(); }
    uint32_t Capacity() const noexcept;
    void ReleaseAll() noexcept;

private:
    uint32_t ComputeTargetSlices() const noexcept;
    bool EnsureAtlasCreated(ID3D11Device* device) noexcept;
    bool EnsureIndirectionCreated(ID3D11Device* device, uint32_t grid_w, uint32_t grid_h) noexcept;

    static constexpr uint32_t kAtlasTilesX = 4u;
    static constexpr uint32_t kAtlasTilesY = 4u;
    static constexpr uint32_t kTilesPerSlice = kAtlasTilesX * kAtlasTilesY;
    static constexpr uint32_t kMinAtlasSlices = 8u;  // 128 slots = 128 MiB VRAM (iGPU <= 384 MiB)
    static constexpr uint32_t kMaxAtlasSlices = 16u; // 256 slots = 256 MiB VRAM (dGPU > 384 MiB)
    static constexpr uint32_t kMaxPossibleSlots = kTilesPerSlice * kMaxAtlasSlices;
    static constexpr uint32_t kIndirLevels = 9u;
    static constexpr RhiTextureHandle kAtlasSyntheticHandle = 0x7000000000000001ull;
    static constexpr RhiTextureHandle kIndirSyntheticHandle = 0x7000000000000002ull;

    qv::core::MemoryBudgetGovernor*   governor_ = nullptr;
    ComRef<ID3D11Texture2D>           atlas_tex_;
    ComRef<ID3D11ShaderResourceView>  atlas_srv_;
    ComRef<ID3D11Texture2D>           indir_tex_;
    ComRef<ID3D11ShaderResourceView>  indir_srv_;
    uint32_t                          indir_w_ = 0;
    uint32_t                          indir_h_ = 0;
    uint32_t                          active_slices_ = 0;
    uint32_t                          active_capacity_ = 0;
    uint16_t                          prev_nonempty_lod_mask_ = 0;
    size_t                            atlas_vram_bytes_ = 0;
    bool                              slot_used_[kMaxPossibleSlots]{};
    std::vector<TileIndirectionEntry> indir_cpu_buf_;
    std::vector<qv::core::ResidentTileSnapshot> snapshot_buf_;
};

class UberCanvasPass {
public:
    bool Initialize(ID3D11Device* device) noexcept;
    void Shutdown() noexcept;

    void Draw(ID3D11DeviceContext* ctx,
              const TextureEntry* primary,
              const TextureEntry* secondary,
              const TextureEntry* lut3d,
              const TileIndirectionView* tile_view,
              const TileAtlasPool* tile_atlas,
              const UberCanvasUniforms& u) noexcept;

private:
    ComRef<ID3D11VertexShader>    vs_;
    ComRef<ID3D11PixelShader>     ps_;
    ComRef<ID3D11Buffer>          cbuffer_main_;
    ComRef<ID3D11Buffer>          cbuffer_gain_;
    ComRef<ID3D11Buffer>          cbuffer_tile_;
    ComRef<ID3D11SamplerState>    samp_point_;
    ComRef<ID3D11SamplerState>    samp_linear_;
    ComRef<ID3D11BlendState>      blend_copy_;
    ComRef<ID3D11RasterizerState> rast_no_cull_;
};

class ImageAnalysisPass {
public:
    bool Initialize(ID3D11Device* device) noexcept;
    void Shutdown() noexcept;

    ImageAnalysisResult Run(ID3D11Device* device, ID3D11DeviceContext* ctx,
                            const TextureEntry* primary,
                            const TextureEntry* lut3d,
                            bool run_gamut_check) noexcept;

private:
    bool EnsureFineMask(ID3D11Device* device, uint32_t w, uint32_t h) noexcept;

    ComRef<ID3D11ComputeShader>       cs_hist_;
    ComRef<ID3D11ComputeShader>       cs_gamut_coarse_;
    ComRef<ID3D11ComputeShader>       cs_gamut_fine_;
    ComRef<ID3D11Buffer>              cbuffer_;
    ComRef<ID3D11Buffer>              counts_buf_;
    ComRef<ID3D11UnorderedAccessView> counts_uav_;
    ComRef<ID3D11Buffer>              counts_staging_;
    ComRef<ID3D11Texture2D>           fine_mask_tex_;
    ComRef<ID3D11UnorderedAccessView> fine_mask_uav_;
    ComRef<ID3D11SamplerState>        samp_linear_;
    uint32_t                          fine_w_ = 0;
    uint32_t                          fine_h_ = 0;
};

class DCompPresenter {
public:
    ~DCompPresenter();

    bool PrepareFrame0Dib(const Frame0BlitDesc& desc) noexcept;
    void OnWindowPaint(HWND hwnd) noexcept;
    void ScrubRedirectionBitmap(HWND hwnd) noexcept;

    bool EnsureSwapChain(IDXGIFactory2* factory, ID3D11Device* device,
                         HWND hwnd, uint32_t width, uint32_t height, bool hdr_scrgb) noexcept;
    bool BeginFrame(IDXGIFactory2* factory, ID3D11Device* device, ID3D11DeviceContext* ctx,
                    HWND hwnd, uint32_t clear_rgba8) noexcept;
    bool EndFrameAndPresent(ID3D11DeviceContext* ctx, HWND hwnd, bool vsync) noexcept;
    bool CommitAtomicTakeover(IDCompositionDevice* dcomp_dev, HWND hwnd) noexcept;

    void SetTransparentBackdrop(HWND hwnd, bool transparent) noexcept;
    void SetRootOpacity(IDCompositionDevice* dcomp_dev, HWND hwnd, float opacity) noexcept;
    IDCompositionVisual* GetOrCreateWebViewVisual(IDCompositionDevice* dcomp_dev, HWND hwnd) noexcept;
    void SetWebViewVisualTransform(IDCompositionDevice* dcomp_dev, ID3D11DeviceContext* ctx,
                                   HWND hwnd, bool visible,
                                   float offset_x, float offset_y, float scale_x, float scale_y,
                                   float clip_w, float clip_h, uint32_t backdrop_rgba8) noexcept;
    bool IsTakeoverCommitted(HWND hwnd) const noexcept;
    bool IsSwapChainHdrScRgb(HWND hwnd) const noexcept;
    ID3D11Texture2D* GetBackBufferTex(HWND hwnd) const noexcept;
    ID3D11RenderTargetView* GetRtv(HWND hwnd) const noexcept;
    bool GetSwapChainInfo(HWND hwnd, uint32_t& out_w, uint32_t& out_h, bool& out_hdr) const noexcept;
    void RemoveWindow(IDCompositionDevice* dcomp_dev, ID3D11DeviceContext* ctx, HWND hwnd) noexcept;
    void ResetGpuResources() noexcept;

private:
    struct WindowSlot {
        HWND                           hwnd = nullptr;
        HDC                            f0_mem_dc = nullptr;
        HBITMAP                        f0_dib = nullptr;
        HGDIOBJ                        f0_old_bmp = nullptr;
        uint32_t*                      f0_bits = nullptr;
        uint32_t                       f0_w = 0;
        uint32_t                       f0_h = 0;
        bool                           f0_valid = false;

        ComRef<IDXGISwapChain1>        swap_chain;
        ComRef<ID3D11Texture2D>        back_buf;
        ComRef<ID3D11RenderTargetView> rtv;
        ComRef<IDCompositionTarget>    dcomp_target;
        ComRef<IDCompositionVisual>    root_visual;
        ComRef<IDCompositionVisual>    swapchain_visual;
        ComRef<IDCompositionVisual>    backdrop_visual;
        ComRef<IDCompositionSurface>   backdrop_surface;
        ComRef<IDCompositionMatrixTransform> backdrop_transform;
        ComRef<IDCompositionVisual>    webview_visual;
        ComRef<IDCompositionMatrixTransform> webview_transform;
        uint32_t                       sc_w = 0;
        uint32_t                       sc_h = 0;
        uint32_t                       webview_bg_rgba8 = 0xFF141414u;
        uint32_t                       backdrop_surface_rgba8 = 0u;
        bool                           hdr_scrgb = false;
        bool                           has_presented_frame = false;
        bool                           takeover_committed = false;
        bool                           transparent_backdrop = false;
        bool                           backdrop_attached = false;
        bool                           webview_attached = false;
        bool                           webview_visible = false;
        float                          root_opacity = 1.0f;
    };

    WindowSlot* GetOrCreateSlot(HWND hwnd) noexcept;
    const WindowSlot* FindSlot(HWND hwnd) const noexcept;
    static void DestroyFrame0Gdi(WindowSlot& slot) noexcept;
    static void FillRedirectionSolid(HWND hwnd, uint32_t rgba8) noexcept;
    static void SyncBackdropVisual(IDCompositionDevice* dcomp_dev, ID3D11DeviceContext* ctx,
                                   WindowSlot& slot, uint32_t rgba8) noexcept;
    static void UpdateBackdropBounds(WindowSlot& slot) noexcept;

    std::vector<WindowSlot> slots_;
};

class GlyphIconAtlas final : public IGlyphAtlas {
public:
    GlyphIconAtlas(uint32_t width = 1024u, uint32_t height = 1024u) noexcept;
    ~GlyphIconAtlas() override;

    bool InitializeGpu(ID3D11Device* device) noexcept;
    void ReleaseGpuResources() noexcept;
    void SyncToGpu(ID3D11DeviceContext* ctx) noexcept;
    ID3D11ShaderResourceView* Srv() const noexcept { return gpu_srv_.Get(); }

    void BeginFrame() noexcept override;
    bool RegisterVectorIcon(const IconPathDesc& desc) override;
    bool AcquireIconQuad(std::string_view icon_id, float x, float y, float size_px,
                         uint32_t color_rgba8, GlyphQuad& out_quad) override;
    bool AcquireGlyphQuad(const GlyphKey& key, const uint8_t* alpha_pixels,
                          uint32_t w, uint32_t h, uint32_t stride,
                          float bearing_x, float bearing_y,
                          uint32_t color_rgba8, GlyphQuad& out_quad) override;
    GlyphAtlasStats GetStats() const noexcept override;

private:
    static constexpr uint32_t kGutterPx = 1u;

    struct Shelf {
        uint32_t y = 0;
        uint32_t height = 0;
        uint32_t cursor_x = 0;
    };

    struct Entry {
        GlyphKey key{};
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t w = 0;
        uint32_t h = 0;
        uint64_t last_used_frame = 0;
    };

    struct DirtyRect {
        uint32_t x = 0, y = 0, w = 0, h = 0;
    };

    struct RegisteredIcon {
        std::string icon_id;
        std::string svg_path_d;
        float       viewbox_size = 24.0f;
    };

    const Entry* FindAndTouch(const GlyphKey& key) noexcept;
    bool AllocateShelfRect(uint32_t req_w, uint32_t req_h, uint32_t& out_x, uint32_t& out_y) noexcept;
    void EvictLruAndCompact(uint32_t needed_w, uint32_t needed_h);
    void FillQuad(const Entry& e, float dst_x, float dst_y,
                  uint32_t color_rgba8, GlyphQuad& out) const noexcept;

    uint32_t                         width_ = 1024u;
    uint32_t                         height_ = 1024u;
    uint32_t                         next_shelf_y_ = 0u;
    uint64_t                         frame_tick_ = 1u;
    uint64_t                         eviction_count_ = 0u;
    uint64_t                         hit_count_ = 0u;
    uint64_t                         miss_count_ = 0u;
    bool                             dirty_full_upload_ = true;
    std::vector<uint8_t>             cpu_pixels_;
    std::vector<Shelf>               shelves_;
    std::vector<Entry>               entries_;
    std::vector<DirtyRect>           dirty_rects_;
    std::vector<RegisteredIcon>      icons_;
    ComRef<ID3D11Texture2D>          gpu_tex_;
    ComRef<ID3D11ShaderResourceView> gpu_srv_;
};

class GpuFrameTimer {
public:
    bool Initialize(ID3D11Device* device) noexcept;
    void Shutdown() noexcept;

    void BeginFrame(ID3D11DeviceContext* ctx) noexcept;
    void MarkCanvasEnd(ID3D11DeviceContext* ctx) noexcept;
    void MarkBlurEnd(ID3D11DeviceContext* ctx, bool blur_ran, bool blur_reused) noexcept;
    void MarkUiEnd(ID3D11DeviceContext* ctx, bool ui_ran) noexcept;
    void EndFrameAndPoll(ID3D11DeviceContext* ctx, GpuFrameTimings& io_timings) noexcept;

private:
    static constexpr uint32_t kRingSize = 3u;
    struct Slot {
        ComRef<ID3D11Query> disjoint;
        ComRef<ID3D11Query> ts_start;
        ComRef<ID3D11Query> ts_canvas_end;
        ComRef<ID3D11Query> ts_blur_end;
        ComRef<ID3D11Query> ts_ui_end;
        bool                in_flight = false;
        bool                blur_ran = false;
        bool                blur_reused = false;
        bool                ui_ran = false;
    };

    Slot     slots_[kRingSize]{};
    uint32_t write_idx_ = 0u;
    bool     frame_open_ = false;
};

class UiTexturedQuadPass {
public:
    bool Initialize(ID3D11Device* device) noexcept;
    void Shutdown() noexcept;
    void DrawRange(ID3D11DeviceContext* ctx,
                   const TexturePool* tex_pool,
                   const UiTexturedQuad* quads,
                   uint32_t count,
                   uint32_t vp_w,
                   uint32_t vp_h,
                   bool is_hdr_scrgb) noexcept;

private:
    ComRef<ID3D11VertexShader> vs_;
    ComRef<ID3D11PixelShader>  ps_;
    ComRef<ID3D11Buffer>       cb_;
};

class SdfUiBatcher final : public ISdfUiBatcher {
public:
    bool Initialize(ID3D11Device* device) noexcept;
    void Shutdown() noexcept;

    void SetGlyphRasterizer(IGlyphRasterizer* rasterizer) noexcept { rasterizer_ = rasterizer; }
    void ResetFrame() noexcept;
    void InvalidateBlurSnapshot() noexcept {
        blur_snapshot_valid_ = false;
        blur_snapshot_full_viewport_ = false;
        covered_rect_count_ = 0u;
        last_blur_k_scale_ = 0.0f;
    }
    bool LastBlurRan() const noexcept override { return last_blur_ran_; }
    bool LastBlurReused() const noexcept override { return last_blur_reused_; }

    void SetGlassBlurEnabled(bool enabled, float blur_radius_px) noexcept override;
    void SetDpiScale(float dpi_scale) noexcept override {
        const float clamped = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
        if (clamped - dpi_scale_ > 1e-4f || dpi_scale_ - clamped > 1e-4f) {
            InvalidateBlurSnapshot();
        }
        dpi_scale_ = clamped;
    }
    void SetAdaptiveGlyphLuma(bool enabled, const float* container_rect_px = nullptr) noexcept override {
        adaptive_glyph_luma_ = enabled;
        if (enabled && container_rect_px) {
            adaptive_container_rect_[0] = container_rect_px[0];
            adaptive_container_rect_[1] = container_rect_px[1];
            adaptive_container_rect_[2] = container_rect_px[2];
            adaptive_container_rect_[3] = container_rect_px[3];
            has_adaptive_container_ = true;
        } else {
            has_adaptive_container_ = false;
        }
    }
    void PushPrimitive(const SdfPrimitive& prim) override;
    void PushTexturedQuad(const UiTexturedQuad& quad) override;
    void PushGlyphQuad(const GlyphQuad& quad) override;
    void PushTextRun(std::string_view utf8_text, float x, float y, float max_w,
                     float font_size_dip, uint32_t color_rgba8,
                     std::string_view locale_bcp47, bool bold = false) override;
    float MeasureTextWidthPx(std::string_view utf8_text, float font_size_dip,
                             std::string_view locale_bcp47 = "en-US",
                             bool bold = false) const noexcept override;
    bool RegisterVectorIcon(const IconPathDesc& desc) override;
    bool PushVectorIcon(std::string_view icon_id, float x, float y, float size_px,
                        uint32_t color_rgba8) override;
    uint32_t ActiveGlassCount() const noexcept override { return active_glass_count_; }
    uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims_.size()); }
    uint32_t ActiveGlyphCount() const noexcept override { return static_cast<uint32_t>(quads_.size()); }
    void FlushUiPasses(void* native_hwnd) override;

    void ExecutePasses(ID3D11Device* device,
                       ID3D11DeviceContext* ctx,
                       ID3D11Texture2D* back_buf,
                       ID3D11RenderTargetView* back_rtv,
                       uint32_t vp_w,
                       uint32_t vp_h,
                       bool is_hdr_scrgb,
                       uint64_t canvas_epoch,
                       GpuFrameTimer* timer,
                       const TexturePool* tex_pool = nullptr) noexcept;

private:
    struct PyramidLevel {
        ComRef<ID3D11Texture2D>          tex;
        ComRef<ID3D11RenderTargetView>   rtv;
        ComRef<ID3D11ShaderResourceView> srv;
        uint32_t                         w = 0;
        uint32_t                         h = 0;
    };

    bool InitializeKawaseShaders(ID3D11Device* device) noexcept;
    bool EnsureBlurPyramid(ID3D11Device* device, uint32_t w, uint32_t h, DXGI_FORMAT scene_fmt) noexcept;
    void ReleaseBlurPyramid() noexcept;
    void RunKawasePass(ID3D11DeviceContext* ctx, ID3D11PixelShader* ps,
                       ID3D11ShaderResourceView* src_srv, uint32_t src_w, uint32_t src_h,
                       ID3D11RenderTargetView* dst_rtv, uint32_t dst_w, uint32_t dst_h,
                       float offset_px, bool is_first_pass,
                       const D3D11_RECT* scissor_rects = nullptr,
                       uint32_t scissor_count = 0u) noexcept;
    void ExecuteKawasePassIfNeeded(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                   ID3D11Texture2D* back_buf, uint32_t vp_w, uint32_t vp_h,
                                   uint64_t canvas_epoch, bool& out_blur_ran, bool& out_blur_reused) noexcept;
    bool EnsurePrimBuffer(ID3D11Device* device, uint32_t count) noexcept;
    bool EnsureQuadBuffer(ID3D11Device* device, uint32_t count) noexcept;

    struct QueuedQuad {
        GlyphQuad quad{};
        float     container_rect[4] = {};
        bool      has_container = false;
    };

    enum class DrawOpKind : uint8_t { Sdf = 0, Tex = 1, Glyph = 2 };
    struct DrawOp {
        DrawOpKind kind = DrawOpKind::Sdf;
        uint32_t   start = 0u;
        uint32_t   count = 0u;
    };
    void RecordDrawOp(DrawOpKind kind, uint32_t index);

    IGlyphRasterizer*             rasterizer_ = nullptr;
    GlyphIconAtlas                atlas_{1024u, 1024u};
    bool                          glass_blur_enabled_ = true;
    bool                          adaptive_glyph_luma_ = false;
    bool                          has_adaptive_container_ = false;
    float                         adaptive_container_rect_[4] = {};
    float                         blur_radius_px_ = 18.0f;
    float                         dpi_scale_ = 1.0f;
    uint32_t                      active_glass_count_ = 0u;
    struct BlurCoverageRect {
        LONG x0 = 0;
        LONG y0 = 0;
        LONG x1 = 0;
        LONG y1 = 0;
    };

    uint64_t                      last_blurred_epoch_ = 0u;
    float                         last_blur_k_scale_ = 0.0f;
    bool                          blur_snapshot_valid_ = false;
    bool                          blur_snapshot_full_viewport_ = false;
    bool                          last_blur_ran_ = false;
    bool                          last_blur_reused_ = false;
    BlurCoverageRect              covered_rects_[4]{};
    uint32_t                      covered_rect_count_ = 0u;
    uint32_t                      blur_vp_w_ = 0u;
    uint32_t                      blur_vp_h_ = 0u;
    DXGI_FORMAT                   blur_scene_fmt_ = DXGI_FORMAT_UNKNOWN;

    std::vector<SdfPrimitive>     prims_;
    std::vector<UiTexturedQuad>   tex_quads_;
    std::vector<QueuedQuad>       quads_;
    std::vector<DrawOp>           draw_ops_;
    UiTexturedQuadPass            tex_pass_{};

    ComRef<ID3D11VertexShader>    vs_kawase_;
    ComRef<ID3D11PixelShader>     ps_kawase_down_;
    ComRef<ID3D11PixelShader>     ps_kawase_up_;
    ComRef<ID3D11PixelShader>     ps_kawase_luma_;
    ComRef<ID3D11VertexShader>    vs_sdf_;
    ComRef<ID3D11PixelShader>     ps_sdf_;
    ComRef<ID3D11VertexShader>    vs_glyph_;
    ComRef<ID3D11PixelShader>     ps_glyph_;

    ComRef<ID3D11Buffer>          cb_kawase_;
    ComRef<ID3D11Buffer>          cb_sdf_;
    ComRef<ID3D11Buffer>          cb_glyph_;
    ComRef<ID3D11SamplerState>    samp_linear_;
    ComRef<ID3D11BlendState>      blend_opaque_;
    ComRef<ID3D11BlendState>      blend_premul_;
    ComRef<ID3D11RasterizerState> rast_no_cull_;
    ComRef<ID3D11RasterizerState> rast_scissor_;

    ComRef<ID3D11Texture2D>          scene_tex_;
    ComRef<ID3D11ShaderResourceView> scene_srv_;
    PyramidLevel                     down_levels_[3]{}; // 1/2, 1/4, 1/8
    PyramidLevel                     up_levels_[1]{};   // 1/4 (BgBlurTex)
    PyramidLevel                     luma_grid_{};      // 1/16 (RG8: luma, alpha)

    ComRef<ID3D11Buffer>             prim_buf_;
    ComRef<ID3D11ShaderResourceView> prim_srv_;
    uint32_t                         prim_cap_ = 0u;

    ComRef<ID3D11Buffer>             quad_buf_;
    ComRef<ID3D11ShaderResourceView> quad_srv_;
    uint32_t                         quad_cap_ = 0u;
};

} // namespace qv::rhi::detail
