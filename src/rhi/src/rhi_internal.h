#pragma once
#include "qv_rhi/rhi_device.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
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
    void ResetGpuResources() noexcept;

private:
    struct WindowSlot {
        HWND                           hwnd = nullptr;
        HDC                            f0_mem_dc = nullptr;
        HBITMAP                        f0_dib = nullptr;
        uint32_t*                      f0_bits = nullptr;
        uint32_t                       f0_w = 0;
        uint32_t                       f0_h = 0;
        bool                           f0_valid = false;

        ComRef<IDXGISwapChain1>        swap_chain;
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

} // namespace qv::rhi::detail
