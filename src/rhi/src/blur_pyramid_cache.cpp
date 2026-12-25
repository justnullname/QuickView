#include "rhi_internal.h"
#include <algorithm>

namespace qv::rhi::detail {

namespace {

bool CreateRtTex(ID3D11Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                 ComRef<ID3D11Texture2D>& tex,
                 ComRef<ID3D11RenderTargetView>& rtv,
                 ComRef<ID3D11ShaderResourceView>& srv) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = std::max<uint32_t>(1u, w);
    td.Height = std::max<uint32_t>(1u, h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, tex.Put()))) return false;
    if (FAILED(dev->CreateRenderTargetView(tex.Get(), nullptr, rtv.Put()))) return false;
    if (FAILED(dev->CreateShaderResourceView(tex.Get(), nullptr, srv.Put()))) return false;
    return true;
}

} // namespace

WindowBlurCache* BlurPyramidCache::GetOrCreate(HWND hwnd) noexcept {
    for (auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    WindowBlurCache ns{};
    ns.hwnd = hwnd;
    slots_.push_back(std::move(ns));
    return &slots_.back();
}

const WindowBlurCache* BlurPyramidCache::Find(HWND hwnd) const noexcept {
    for (const auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    return nullptr;
}

void BlurPyramidCache::InvalidateSlotSnapshot(WindowBlurCache& slot) noexcept {
    slot.snapshot_valid = false;
    slot.snapshot_full_viewport = false;
    slot.cloud_valid = false;
    slot.covered_rect_count = 0u;
    slot.last_blur_k_scale = 0.0f;
    slot.last_blur_dpi_scale = 0.0f;
}

void BlurPyramidCache::ReleaseSlotResources(WindowBlurCache& slot) noexcept {
    slot.scene_srv.Reset();
    slot.scene_tex.Reset();
    for (auto& l : slot.down_levels) {
        l.srv.Reset();
        l.rtv.Reset();
        l.tex.Reset();
        l.w = 0u;
        l.h = 0u;
    }
    for (auto& l : slot.cloud_levels) {
        l.srv.Reset();
        l.rtv.Reset();
        l.tex.Reset();
        l.w = 0u;
        l.h = 0u;
    }
    slot.luma_grid.srv.Reset();
    slot.luma_grid.rtv.Reset();
    slot.luma_grid.tex.Reset();
    slot.luma_grid.w = 0u;
    slot.luma_grid.h = 0u;
    slot.vp_w = 0u;
    slot.vp_h = 0u;
    slot.scene_fmt = DXGI_FORMAT_UNKNOWN;
    InvalidateSlotSnapshot(slot);
}

bool BlurPyramidCache::EnsurePyramid(WindowBlurCache& slot, ID3D11Device* device,
                                     uint32_t w, uint32_t h, DXGI_FORMAT scene_fmt) noexcept {
    if (slot.vp_w == w && slot.vp_h == h && slot.scene_fmt == scene_fmt &&
        slot.scene_tex && slot.down_levels[0].tex && slot.down_levels[1].tex &&
        slot.down_levels[2].tex && slot.cloud_levels[0].tex && slot.cloud_levels[1].tex &&
        slot.luma_grid.tex) {
        return true;
    }
    ReleaseSlotResources(slot);
    if (!device || w == 0u || h == 0u) return false;

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = scene_fmt;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_DEFAULT;
    sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, slot.scene_tex.Put())) ||
        FAILED(device->CreateShaderResourceView(slot.scene_tex.Get(), nullptr, slot.scene_srv.Put()))) {
        ReleaseSlotResources(slot);
        return false;
    }

    // Use 32bpp RGBA8 for SDR swapchains (halves GPU memory bandwidth) and FP16 only for HDR scRGB.
    const DXGI_FORMAT pyr_fmt = (scene_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
                                    ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                    : DXGI_FORMAT_R8G8B8A8_UNORM;
    // Proper 2x decimation chain (1/2 -> 1/4 -> 1/8 -> 1/4) eliminates high-frequency Nyquist shimmer
    // while ROI-scissoring keeps dynamic Blur GPU time far below 0.5ms.
    uint32_t lw = w;
    uint32_t lh = h;
    for (int i = 0; i < 3; ++i) {
        lw = std::max<uint32_t>(1u, (lw + 1u) / 2u);
        lh = std::max<uint32_t>(1u, (lh + 1u) / 2u);
        slot.down_levels[i].w = lw;
        slot.down_levels[i].h = lh;
        if (!CreateRtTex(device, lw, lh, pyr_fmt,
                         slot.down_levels[i].tex, slot.down_levels[i].rtv, slot.down_levels[i].srv)) {
            ReleaseSlotResources(slot);
            return false;
        }
    }

    // Dual-scale cloud chain: 1/16 (BgCloudTex) <-> 1/32 (~40KB @ 1080p), replacing redundant 1/4 up_levels (~518KB).
    uint32_t cw = slot.down_levels[2].w;
    uint32_t ch = slot.down_levels[2].h;
    for (int i = 0; i < 2; ++i) {
        cw = std::max<uint32_t>(1u, (cw + 1u) / 2u);
        ch = std::max<uint32_t>(1u, (ch + 1u) / 2u);
        slot.cloud_levels[i].w = cw;
        slot.cloud_levels[i].h = ch;
        if (!CreateRtTex(device, cw, ch, pyr_fmt,
                         slot.cloud_levels[i].tex, slot.cloud_levels[i].rtv, slot.cloud_levels[i].srv)) {
            ReleaseSlotResources(slot);
            return false;
        }
    }

    slot.luma_grid.w = std::max<uint32_t>(1u, (slot.down_levels[2].w + 1u) / 2u);
    slot.luma_grid.h = std::max<uint32_t>(1u, (slot.down_levels[2].h + 1u) / 2u);
    if (!CreateRtTex(device, slot.luma_grid.w, slot.luma_grid.h, DXGI_FORMAT_R8G8_UNORM,
                     slot.luma_grid.tex, slot.luma_grid.rtv, slot.luma_grid.srv)) {
        ReleaseSlotResources(slot);
        return false;
    }

    slot.vp_w = w;
    slot.vp_h = h;
    slot.scene_fmt = scene_fmt;
    InvalidateSlotSnapshot(slot);
    ++slot.alloc_count;
    ++total_alloc_count_;
    return true;
}

void BlurPyramidCache::InvalidateAllSnapshots() noexcept {
    for (auto& s : slots_) {
        InvalidateSlotSnapshot(s);
    }
}

void BlurPyramidCache::RemoveWindow(HWND hwnd) noexcept {
    for (auto it = slots_.begin(); it != slots_.end(); ++it) {
        if (it->hwnd == hwnd) {
            ReleaseSlotResources(*it);
            slots_.erase(it);
            return;
        }
    }
}

void BlurPyramidCache::ReleaseAll() noexcept {
    for (auto& s : slots_) {
        ReleaseSlotResources(s);
    }
    slots_.clear();
}

} // namespace qv::rhi::detail
