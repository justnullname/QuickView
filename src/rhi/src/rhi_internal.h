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
    RhiTextureHandle              handle = kInvalidTexture;
    qv::core::PixelFormat         src_format = qv::core::PixelFormat::Unknown;
    uint32_t                      plane_count = 0;
    ComRef<ID3D11Texture2D>       textures[3]{};
    ComRef<ID3D11ShaderResourceView> srvs[3]{};
    size_t                        vram_bytes = 0;
    bool                          is_premultiplied = false;
};

class TexturePool {
public:
    explicit TexturePool(qv::core::MemoryBudgetGovernor* governor) noexcept;
    ~TexturePool();

    RhiTextureHandle UploadFrame(ID3D11Device* device, uint32_t max_tex_extent,
                                 const qv::core::PixelFrame& frame, bool gen_mips);
    const TextureEntry* Find(RhiTextureHandle handle) const noexcept;
    void Release(RhiTextureHandle handle) noexcept;
    void ReleaseAll() noexcept;

private:
    qv::core::MemoryBudgetGovernor* governor_ = nullptr;
    uint64_t                        next_handle_ = 1;
    std::vector<TextureEntry>       entries_;
};

class UberCanvasPass {
public:
    bool Initialize(ID3D11Device* device) noexcept;
    void Shutdown() noexcept;

    void Draw(ID3D11DeviceContext* ctx,
              const TextureEntry* primary,
              const UberCanvasUniforms& u) noexcept;

private:
    ComRef<ID3D11VertexShader> vs_;
    ComRef<ID3D11PixelShader>  ps_;
    ComRef<ID3D11Buffer>       cbuffer_;
    ComRef<ID3D11SamplerState> samp_point_;
    ComRef<ID3D11SamplerState> samp_linear_;
    ComRef<ID3D11BlendState>   blend_copy_;
    ComRef<ID3D11RasterizerState> rast_no_cull_;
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
    bool IsTakeoverCommitted(HWND hwnd) const noexcept;
    void ResetGpuResources() noexcept;

private:
    struct WindowSlot {
        HWND                          hwnd = nullptr;
        HDC                           f0_mem_dc = nullptr;
        HBITMAP                       f0_dib = nullptr;
        uint32_t*                     f0_bits = nullptr;
        uint32_t                      f0_w = 0;
        uint32_t                      f0_h = 0;
        bool                          f0_valid = false;

        ComRef<IDXGISwapChain1>       swap_chain;
        ComRef<ID3D11RenderTargetView> rtv;
        ComRef<IDCompositionTarget>   dcomp_target;
        ComRef<IDCompositionVisual>   root_visual;
        uint32_t                      sc_w = 0;
        uint32_t                      sc_h = 0;
        bool                          hdr_scrgb = false;
        bool                          has_presented_frame = false;
        bool                          takeover_committed = false;
        bool                          transparent_backdrop = false;
        float                         root_opacity = 1.0f;
    };

    WindowSlot* GetOrCreateSlot(HWND hwnd) noexcept;
    const WindowSlot* FindSlot(HWND hwnd) const noexcept;
    static void DestroyFrame0Gdi(WindowSlot& slot) noexcept;

    std::vector<WindowSlot> slots_;
};

} // namespace qv::rhi::detail
