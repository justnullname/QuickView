#include "rhi_internal.h"
#include <algorithm>

namespace qv::rhi::detail {

const RhiDynamicApi& GetRhiDynamicApi() noexcept {
    static RhiDynamicApi s_api{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE dxgi = ::LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE d3d11 = ::LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE dcomp = ::LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dxgi) {
            s_api.CreateDxgiFactory1 = reinterpret_cast<RhiDynamicApi::PFN_CreateDXGIFactory1>(
                reinterpret_cast<void*>(::GetProcAddress(dxgi, "CreateDXGIFactory1")));
        }
        if (d3d11) {
            s_api.CreateD3D11Device = reinterpret_cast<RhiDynamicApi::PFN_D3D11CreateDevice>(
                reinterpret_cast<void*>(::GetProcAddress(d3d11, "D3D11CreateDevice")));
        }
        if (dcomp) {
            s_api.CreateDCompDevice2 = reinterpret_cast<RhiDynamicApi::PFN_DCompositionCreateDevice2>(
                reinterpret_cast<void*>(::GetProcAddress(dcomp, "DCompositionCreateDevice2")));
            s_api.CreateDCompDevice = reinterpret_cast<RhiDynamicApi::PFN_DCompositionCreateDevice>(
                reinterpret_cast<void*>(::GetProcAddress(dcomp, "DCompositionCreateDevice")));
        }
        s_api.loaded = (s_api.CreateDxgiFactory1 && s_api.CreateD3D11Device &&
                        (s_api.CreateDCompDevice2 || s_api.CreateDCompDevice));
    });
    return s_api;
}

DCompPresenter::~DCompPresenter() {
    for (auto& s : slots_) {
        DestroyFrame0Gdi(s);
    }
}

DCompPresenter::WindowSlot* DCompPresenter::GetOrCreateSlot(HWND hwnd) noexcept {
    if (!hwnd) return nullptr;
    for (auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    WindowSlot ns{};
    ns.hwnd = hwnd;
    slots_.push_back(std::move(ns));
    return &slots_.back();
}

const DCompPresenter::WindowSlot* DCompPresenter::FindSlot(HWND hwnd) const noexcept {
    if (!hwnd) return nullptr;
    for (const auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    return nullptr;
}

void DCompPresenter::OnWindowPaint(HWND hwnd) noexcept {
    if (!hwnd) return;
    PAINTSTRUCT ps{};
    HDC hdc = ::BeginPaint(hwnd, &ps);
    const WindowSlot* slot = FindSlot(hwnd);
    if (hdc && slot) {
        if (!slot->takeover_committed) {
            if (slot->f0_valid && slot->f0_mem_dc) {
                ::BitBlt(hdc, 0, 0, static_cast<int>(slot->f0_w), static_cast<int>(slot->f0_h),
                         slot->f0_mem_dc, 0, 0, SRCCOPY);
            }
        } else if (slot->transparent_backdrop) {
            // Safeguard #2: Keep GDI redirection surface scrubbed to 0x00000000 on every WM_PAINT!
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            ::PatBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, BLACKNESS);
        } else if (slot->webview_visible) {
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            const uint32_t c = slot->webview_bg_rgba8;
            HBRUSH br = ::CreateSolidBrush(RGB((c >> 16u) & 0xFFu, (c >> 8u) & 0xFFu, c & 0xFFu));
            if (br) { ::FillRect(hdc, &rc, br); ::DeleteObject(br); }
        }
    }
    ::EndPaint(hwnd, &ps);
}

void DCompPresenter::FillRedirectionSolid(HWND hwnd, uint32_t rgba8) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) return;
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;
    if (HDC hdc = ::GetDC(hwnd)) {
        HBRUSH br = ::CreateSolidBrush(RGB((rgba8 >> 16u) & 0xFFu, (rgba8 >> 8u) & 0xFFu, rgba8 & 0xFFu));
        if (br) { ::FillRect(hdc, &rc, br); ::DeleteObject(br); }
        ::ReleaseDC(hwnd, hdc);
    }
}

void DCompPresenter::ScrubRedirectionBitmap(HWND hwnd) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) return;
    if ((::GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0) return;
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w > 0 && h > 0) {
        if (HDC hdc = ::GetDC(hwnd)) {
            ::PatBlt(hdc, 0, 0, w, h, BLACKNESS);
            ::ReleaseDC(hwnd, hdc);
        }
    }
}

bool DCompPresenter::EnsureSwapChain(IDXGIFactory2* factory, ID3D11Device* device,
                                     HWND hwnd, uint32_t width, uint32_t height,
                                     bool hdr_scrgb) noexcept {
    if (!factory || !device || !hwnd) return false;
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return false;

    const uint32_t w = std::max<uint32_t>(1u, width);
    const uint32_t h = std::max<uint32_t>(1u, height);
    const DXGI_FORMAT fmt = hdr_scrgb ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;

    if (slot->swap_chain) {
        if (slot->sc_w == w && slot->sc_h == h && slot->hdr_scrgb == hdr_scrgb && slot->rtv) {
            return true;
        }
        slot->rtv.Reset();
        slot->back_buf.Reset();
        if (FAILED(slot->swap_chain->ResizeBuffers(2, w, h, fmt, 0))) {
            slot->swap_chain.Reset();
            slot->has_presented_frame = false;
        }
    }
    if (!slot->swap_chain) {
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = w;
        scd.Height = h;
        scd.Format = fmt;
        scd.Stereo = FALSE;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        if (FAILED(factory->CreateSwapChainForComposition(device, &scd, nullptr, slot->swap_chain.Put()))) {
            return false;
        }
        if (slot->swapchain_visual) {
            (void)slot->swapchain_visual->SetContent(slot->swap_chain.Get());
            dcomp_dirty_ = true;
        }
    }

    ComRef<IDXGISwapChain3> sc3;
    if (SUCCEEDED(slot->swap_chain->QueryInterface(__uuidof(IDXGISwapChain3),
                                                   reinterpret_cast<void**>(sc3.Put()))) && sc3) {
        const DXGI_COLOR_SPACE_TYPE cs = hdr_scrgb ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                   : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        UINT support = 0;
        if (SUCCEEDED(sc3->CheckColorSpaceSupport(cs, &support)) &&
            (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0) {
            (void)sc3->SetColorSpace1(cs);
        }
    }

    if (FAILED(slot->swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                           reinterpret_cast<void**>(slot->back_buf.Put())))) {
        return false;
    }
    if (FAILED(device->CreateRenderTargetView(slot->back_buf.Get(), nullptr, slot->rtv.Put()))) {
        return false;
    }

    slot->sc_w = w;
    slot->sc_h = h;
    slot->hdr_scrgb = hdr_scrgb;

    if (slot->backdrop_attached) {
        UpdateBackdropBounds(*slot);
        dcomp_dirty_ = true;
    }

    if (slot->takeover_committed) {
        if (slot->transparent_backdrop) ScrubRedirectionBitmap(hwnd);
        else if (slot->webview_visible) FillRedirectionSolid(hwnd, slot->webview_bg_rgba8);
    }
    return true;
}

bool DCompPresenter::BeginFrame(IDXGIFactory2* factory, ID3D11Device* device,
                                ID3D11DeviceContext* ctx, HWND hwnd,
                                uint32_t clear_rgba8) noexcept {
    if (!factory || !device || !ctx || !hwnd) return false;
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    const uint32_t w = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
    const uint32_t h = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));

    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return false;
    if (!EnsureSwapChain(factory, device, hwnd, w, h, slot->hdr_scrgb)) return false;

    const float a = static_cast<float>((clear_rgba8 >> 24u) & 0xFFu) / 255.0f;
    const float r = (static_cast<float>((clear_rgba8 >> 16u) & 0xFFu) / 255.0f) * a;
    const float g = (static_cast<float>((clear_rgba8 >> 8u) & 0xFFu) / 255.0f) * a;
    const float b = (static_cast<float>(clear_rgba8 & 0xFFu) / 255.0f) * a;
    const float clear_col[4] = {r, g, b, a};

    ID3D11RenderTargetView* rtv = slot->rtv.Get();
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->ClearRenderTargetView(rtv, clear_col);

    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(slot->sc_w), static_cast<float>(slot->sc_h), 0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    return true;
}

bool DCompPresenter::EndFrameAndPresent(ID3D11DeviceContext* ctx, HWND hwnd, bool vsync) noexcept {
    if (ctx) ctx->OMSetRenderTargets(0, nullptr, nullptr);
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot || !slot->swap_chain) return false;

    const HRESULT hr = slot->swap_chain->Present(vsync ? 1u : 0u, 0u);
    if (FAILED(hr)) return false;
    slot->has_presented_frame = true;
    return true;
}

bool DCompPresenter::CommitAtomicTakeover(IDCompositionDevice* dcomp_dev, HWND hwnd) noexcept {
    if (!dcomp_dev || !hwnd) return false;
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot || !slot->swap_chain) return false;

    if (!slot->has_presented_frame) {
        if (FAILED(slot->swap_chain->Present(0, 0))) return false;
        slot->has_presented_frame = true;
    }

    if (!slot->dcomp_target) {
        if (FAILED(dcomp_dev->CreateTargetForHwnd(hwnd, TRUE, slot->dcomp_target.Put()))) return false;
    }
    if (!slot->root_visual) {
        if (FAILED(dcomp_dev->CreateVisual(slot->root_visual.Put()))) return false;
    }
    if (!slot->swapchain_visual) {
        if (FAILED(dcomp_dev->CreateVisual(slot->swapchain_visual.Put()))) return false;
        if (FAILED(slot->root_visual->AddVisual(slot->swapchain_visual.Get(), TRUE, nullptr))) return false;
    }

    if (FAILED(slot->swapchain_visual->SetContent(slot->swap_chain.Get()))) return false;
    if (FAILED(slot->dcomp_target->SetRoot(slot->root_visual.Get()))) return false;
    if (FAILED(dcomp_dev->Commit())) return false;

    slot->takeover_committed = true;
    dcomp_dirty_ = false;
    DestroyFrame0Gdi(*slot);

    if (slot->transparent_backdrop) {
        ScrubRedirectionBitmap(hwnd);
    }
    return true;
}

void DCompPresenter::SetTransparentBackdrop(HWND hwnd, bool transparent) noexcept {
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return;
    if (slot->transparent_backdrop != transparent) {
        slot->transparent_backdrop = transparent;
        dcomp_dirty_ = true;
    }
    if (transparent && slot->takeover_committed) {
        ScrubRedirectionBitmap(hwnd);
    }
}

void DCompPresenter::SetRootOpacity(IDCompositionDevice* dcomp_dev, HWND hwnd, float opacity) noexcept {
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return;
    slot->root_opacity = std::clamp(opacity, 0.05f, 1.0f);
    if (slot->root_visual && dcomp_dev) {
        ComRef<IDCompositionEffectGroup> fx;
        if (SUCCEEDED(dcomp_dev->CreateEffectGroup(fx.Put()))) {
            (void)fx->SetOpacity(slot->root_opacity);
            (void)slot->root_visual->SetEffect(fx.Get());
            dcomp_dirty_ = true;
            if (SUCCEEDED(dcomp_dev->Commit())) dcomp_dirty_ = false;
        }
    }
}

IDCompositionVisual* DCompPresenter::GetOrCreateWebViewVisual(
    IDCompositionDevice* dcomp_dev, HWND hwnd) noexcept {
    if (!dcomp_dev || !hwnd) return nullptr;
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return nullptr;
    if (!slot->webview_visual) {
        if (FAILED(dcomp_dev->CreateVisual(slot->webview_visual.Put()))) return nullptr;
        dcomp_dirty_ = true;
    }
    return slot->webview_visual.Get();
}

void DCompPresenter::UpdateBackdropBounds(WindowSlot& slot) noexcept {
    if (!slot.backdrop_transform || !slot.backdrop_visual) return;
    uint32_t w = slot.sc_w;
    uint32_t h = slot.sc_h;
    if ((w == 0u || h == 0u) && slot.hwnd) {
        RECT rc{};
        ::GetClientRect(slot.hwnd, &rc);
        w = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
        h = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));
    }
    D2D_MATRIX_3X2_F m{};
    m._11 = static_cast<float>(std::max<uint32_t>(1u, w));
    m._22 = static_cast<float>(std::max<uint32_t>(1u, h));
    (void)slot.backdrop_transform->SetMatrix(m);
    (void)slot.backdrop_visual->SetTransform(slot.backdrop_transform.Get());
}

void DCompPresenter::SyncBackdropVisual(IDCompositionDevice* dcomp_dev, ID3D11DeviceContext* ctx,
                                        WindowSlot& slot, uint32_t rgba8) noexcept {
    if (!dcomp_dev || !slot.root_visual) return;
    const bool want_solid = !slot.transparent_backdrop && (((rgba8 >> 24u) & 0xFFu) != 0u);
    if (!want_solid) {
        if (slot.backdrop_attached && slot.backdrop_visual) {
            (void)slot.root_visual->RemoveVisual(slot.backdrop_visual.Get());
            slot.backdrop_attached = false;
        }
        return;
    }

    if (!slot.backdrop_visual && FAILED(dcomp_dev->CreateVisual(slot.backdrop_visual.Put()))) return;
    if (!slot.backdrop_transform) {
        (void)dcomp_dev->CreateMatrixTransform(slot.backdrop_transform.Put());
    }
    if (!slot.backdrop_surface) {
        (void)dcomp_dev->CreateSurface(
            1u, 1u, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED,
            slot.backdrop_surface.Put());
        slot.backdrop_surface_rgba8 = 0u;
    }
    if (slot.backdrop_surface && ctx && slot.backdrop_surface_rgba8 != rgba8) {
        ComRef<IDXGISurface> dxgi_surf;
        POINT offset{};
        if (SUCCEEDED(slot.backdrop_surface->BeginDraw(
                nullptr, __uuidof(IDXGISurface),
                reinterpret_cast<void**>(dxgi_surf.Put()), &offset)) && dxgi_surf) {
            ComRef<ID3D11Texture2D> tex;
            if (SUCCEEDED(dxgi_surf->QueryInterface(
                    __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.Put()))) && tex) {
                const uint32_t a = (rgba8 >> 24u) & 0xFFu;
                const uint32_t r = (((rgba8 >> 16u) & 0xFFu) * a + 127u) / 255u;
                const uint32_t g = (((rgba8 >> 8u) & 0xFFu) * a + 127u) / 255u;
                const uint32_t b = ((rgba8 & 0xFFu) * a + 127u) / 255u;
                const uint8_t bgra[4] = {
                    static_cast<uint8_t>(b), static_cast<uint8_t>(g),
                    static_cast<uint8_t>(r), static_cast<uint8_t>(a)
                };
                D3D11_BOX box{};
                box.left = static_cast<UINT>(offset.x);
                box.top = static_cast<UINT>(offset.y);
                box.front = 0u;
                box.right = box.left + 1u;
                box.bottom = box.top + 1u;
                box.back = 1u;
                ctx->UpdateSubresource(tex.Get(), 0u, &box, bgra, 4u, 4u);
                slot.backdrop_surface_rgba8 = rgba8;
            }
            (void)slot.backdrop_surface->EndDraw();
            if (slot.backdrop_surface_rgba8 == rgba8) {
                (void)slot.backdrop_visual->SetContent(slot.backdrop_surface.Get());
            }
        }
    }
    (void)slot.backdrop_visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    (void)slot.backdrop_visual->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD);
    UpdateBackdropBounds(slot);
    if (!slot.backdrop_attached) {
        // Place opaque backdrop strictly BELOW webview_visual (Z-order: backdrop < webview < swapchain).
        IDCompositionVisual* ref = slot.webview_attached ? slot.webview_visual.Get() : slot.swapchain_visual.Get();
        if (SUCCEEDED(slot.root_visual->AddVisual(slot.backdrop_visual.Get(), FALSE, ref))) {
            slot.backdrop_attached = true;
        }
    }
}

void DCompPresenter::SetWebViewVisualTransform(
    IDCompositionDevice* dcomp_dev, ID3D11DeviceContext* ctx, HWND hwnd, bool visible,
    float offset_x, float offset_y, float scale_x, float scale_y,
    float clip_w, float clip_h, uint32_t backdrop_rgba8) noexcept {
    if (!dcomp_dev || !hwnd) return;
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return;

    if (!visible) {
        bool changed = false;
        if (slot->backdrop_attached && slot->root_visual && slot->backdrop_visual) {
            (void)slot->root_visual->RemoveVisual(slot->backdrop_visual.Get());
            slot->backdrop_attached = false;
            changed = true;
        }
        if (slot->webview_attached && slot->root_visual && slot->webview_visual) {
            (void)slot->root_visual->RemoveVisual(slot->webview_visual.Get());
            slot->webview_attached = false;
            changed = true;
        }
        if (slot->webview_visible) {
            slot->webview_visible = false;
            changed = true;
        }
        if (!changed) return;
        dcomp_dirty_ = true;
        if (SUCCEEDED(dcomp_dev->Commit())) dcomp_dirty_ = false;
        return;
    }

    if (!slot->webview_visual && FAILED(dcomp_dev->CreateVisual(slot->webview_visual.Put()))) return;
    if (!slot->webview_attached && slot->root_visual) {
        // Place WebView2 visual strictly BELOW top swapchain_visual (reserves top Z-layer for M3 GPU UI).
        (void)slot->root_visual->AddVisual(slot->webview_visual.Get(), FALSE, slot->swapchain_visual.Get());
        slot->webview_attached = true;
    }
    if (!slot->webview_transform) {
        (void)dcomp_dev->CreateMatrixTransform(slot->webview_transform.Put());
    }
    if (slot->webview_transform) {
        D2D_MATRIX_3X2_F m{};
        m._11 = scale_x;
        m._22 = scale_y;
        m._31 = offset_x;
        m._32 = offset_y;
        (void)slot->webview_transform->SetMatrix(m);
        (void)slot->webview_visual->SetTransform(slot->webview_transform.Get());
    }
    if (clip_w > 0.0f && clip_h > 0.0f) {
        const D2D_RECT_F clip{0.0f, 0.0f, clip_w, clip_h};
        (void)slot->webview_visual->SetClip(clip);
    }
    (void)slot->webview_visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    (void)slot->webview_visual->SetBorderMode(DCOMPOSITION_BORDER_MODE_SOFT);

    SyncBackdropVisual(dcomp_dev, ctx, *slot, backdrop_rgba8);

    const bool bg_changed = (!slot->webview_visible || slot->webview_bg_rgba8 != backdrop_rgba8);
    slot->webview_visible = true;
    slot->webview_bg_rgba8 = backdrop_rgba8;
    if (bg_changed && slot->takeover_committed && slot->transparent_backdrop) {
        ScrubRedirectionBitmap(hwnd);
    }
    dcomp_dirty_ = true;
    if (SUCCEEDED(dcomp_dev->Commit())) dcomp_dirty_ = false;
}

bool DCompPresenter::IsTakeoverCommitted(HWND hwnd) const noexcept {
    const WindowSlot* slot = FindSlot(hwnd);
    return slot ? slot->takeover_committed : false;
}

bool DCompPresenter::IsSwapChainHdrScRgb(HWND hwnd) const noexcept {
    const WindowSlot* slot = FindSlot(hwnd);
    return (slot && slot->swap_chain) ? slot->hdr_scrgb : false;
}

ID3D11Texture2D* DCompPresenter::GetBackBufferTex(HWND hwnd) const noexcept {
    const WindowSlot* slot = FindSlot(hwnd);
    return slot ? slot->back_buf.Get() : nullptr;
}

ID3D11RenderTargetView* DCompPresenter::GetRtv(HWND hwnd) const noexcept {
    const WindowSlot* slot = FindSlot(hwnd);
    return slot ? slot->rtv.Get() : nullptr;
}

bool DCompPresenter::GetSwapChainInfo(HWND hwnd, uint32_t& out_w, uint32_t& out_h, bool& out_hdr) const noexcept {
    const WindowSlot* slot = FindSlot(hwnd);
    if (!slot || !slot->swap_chain) return false;
    out_w = slot->sc_w;
    out_h = slot->sc_h;
    out_hdr = slot->hdr_scrgb;
    return true;
}

void DCompPresenter::RemoveWindow(IDCompositionDevice* dcomp_dev, ID3D11DeviceContext* ctx,
                                  HWND hwnd) noexcept {
    if (!hwnd) return;
    auto it = std::find_if(slots_.begin(), slots_.end(),
                           [hwnd](const WindowSlot& s) { return s.hwnd == hwnd; });
    if (it == slots_.end()) return;

    if (ctx) {
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    DestroyFrame0Gdi(*it);
    if (it->dcomp_target) {
        (void)it->dcomp_target->SetRoot(nullptr);
    }
    if (it->swapchain_visual) {
        (void)it->swapchain_visual->SetContent(nullptr);
    }
    slots_.erase(it);
    if (ctx) {
        ctx->Flush();
    }
    dcomp_dirty_ = true;
    if (dcomp_dev && SUCCEEDED(dcomp_dev->Commit())) {
        dcomp_dirty_ = false;
    }
}

void DCompPresenter::ResetGpuResources() noexcept {
    for (auto& s : slots_) {
        s.rtv.Reset();
        s.back_buf.Reset();
        s.swap_chain.Reset();
        s.webview_transform.Reset();
        s.webview_visual.Reset();
        s.backdrop_transform.Reset();
        s.backdrop_surface.Reset();
        s.backdrop_visual.Reset();
        s.swapchain_visual.Reset();
        s.root_visual.Reset();
        s.dcomp_target.Reset();
        s.sc_w = 0;
        s.sc_h = 0;
        s.backdrop_surface_rgba8 = 0u;
        s.has_presented_frame = false;
        s.takeover_committed = false;
        s.backdrop_attached = false;
        s.webview_attached = false;
        s.webview_visible = false;
    }
    dcomp_dirty_ = true;
}

} // namespace qv::rhi::detail
