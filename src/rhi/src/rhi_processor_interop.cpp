#include "rhi_internal.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::rhi::detail {

namespace {

struct ScopedVram {
    qv::core::MemoryBudgetGovernor* gov = nullptr;
    size_t bytes = 0u;
    void Commit() noexcept { gov = nullptr; bytes = 0u; }
    ~ScopedVram() {
        if (gov && bytes > 0u) gov->Release(qv::core::BudgetDomain::GpuVramPool, bytes);
    }
};

bool RenderEntryToRt(ID3D11Device* dev,
                     ID3D11DeviceContext* ctx,
                     UberCanvasPass& canvas_pass,
                     const TextureEntry& entry,
                     uint32_t dst_w,
                     uint32_t dst_h,
                     DXGI_FORMAT fmt,
                     UINT bind_flags,
                     uint32_t bg_mode,
                     const float clear_col[4],
                     ComRef<ID3D11Texture2D>& out_tex) noexcept {
    if (!dev || !ctx || dst_w == 0u || dst_h == 0u) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = dst_w;
    td.Height = dst_h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind_flags;

    ComRef<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, out_tex.Put())) ||
        FAILED(dev->CreateRenderTargetView(out_tex.Get(), nullptr, rtv.Put()))) {
        out_tex.Reset();
        return false;
    }

    ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
    ctx->OMSetRenderTargets(1u, rtvs, nullptr);
    ctx->ClearRenderTargetView(rtv.Get(), clear_col);
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dst_w), static_cast<float>(dst_h), 0.0f, 1.0f};
    ctx->RSSetViewports(1u, &vp);

    UberCanvasUniforms u{};
    u.viewport_size[0] = static_cast<float>(dst_w);
    u.viewport_size[1] = static_cast<float>(dst_h);
    u.image_size[0] = static_cast<float>(entry.logical_width);
    u.image_size[1] = static_cast<float>(entry.logical_height);
    u.zoom_scale = static_cast<float>(dst_w) / static_cast<float>(std::max(1u, entry.logical_width));
    const bool exact = (dst_w == entry.logical_width && dst_h == entry.logical_height);
    u.filter_mode = static_cast<uint32_t>(exact ? SampleFilterMode::Point : SampleFilterMode::Bilinear);
    u.input_pix_fmt = static_cast<uint32_t>(entry.src_format);
    u.yuv_matrix = entry.yuv_matrix_packed;
    u.bg_mode = bg_mode;
    u.bg_color_rgba8 = (bg_mode == static_cast<uint32_t>(CanvasBgMode::TransparentMica)) ? 0x00000000u : 0xFF141414u;
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        u.flags |= UBER_FLAG_HDR_OUTPUT;
    }

    canvas_pass.Draw(ctx, &entry, nullptr, nullptr, nullptr, nullptr, u);
    ctx->OMSetRenderTargets(0u, nullptr, nullptr);
    return true;
}

bool NeedsSinglePlaneBlit(const TextureEntry& e, bool hdr_fp16) noexcept {
    if (e.plane_count != 1u || !e.textures[0]) return true;
    D3D11_TEXTURE2D_DESC d{};
    e.textures[0]->GetDesc(&d);
    const DXGI_FORMAT want = hdr_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    return d.Format != want || (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u;
}

} // namespace

RhiTextureHandle RunGpuImageProcessorImpl(std::unique_lock<std::mutex>& rhi_lock,
                                          ID3D11Device* device,
                                          ID3D11DeviceContext* ctx,
                                          TexturePool& tex_pool,
                                          UberCanvasPass& canvas_pass,
                                          RhiTextureHandle in_tex,
                                          uint32_t out_w,
                                          uint32_t out_h,
                                          bool hdr_fp16,
                                          IRhiDevice::GpuProcessInvokeFn invoke_fn,
                                          void* user_ctx) noexcept {
    if (!device || !ctx || !invoke_fn || out_w == 0u || out_h == 0u) return kInvalidTexture;
    const TextureEntry* in_entry = tex_pool.Find(in_tex);
    if (!in_entry || in_entry->plane_count == 0u || !in_entry->textures[0]) return kInvalidTexture;

    const DXGI_FORMAT fmt = hdr_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    const size_t bpp = hdr_fp16 ? 8u : 4u;
    if (static_cast<uint64_t>(out_w) * out_h > (256ull * 1024ull * 1024ull) / bpp) {
        return kInvalidTexture;
    }

    auto* gov = tex_pool.Governor();
    ComRef<ID3D11Device> dev_ref;
    device->AddRef();
    *dev_ref.Put() = device;
    ComRef<ID3D11DeviceContext> ctx_ref;
    ctx->AddRef();
    *ctx_ref.Put() = ctx;

    ComRef<ID3D11Texture2D> proc_in_ref;
    ScopedVram temp_vram{};

    if (NeedsSinglePlaneBlit(*in_entry, hdr_fp16)) {
        const uint32_t tw = in_entry->logical_width;
        const uint32_t th = in_entry->logical_height;
        const size_t tv = static_cast<size_t>(tw) * th * bpp;
        if (gov && !gov->TryAcquire(qv::core::BudgetDomain::GpuVramPool, tv)) {
            return kInvalidTexture;
        }
        temp_vram = {gov, tv};
        const float clear_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!RenderEntryToRt(device, ctx, canvas_pass, *in_entry, tw, th, fmt,
                             D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                             static_cast<uint32_t>(CanvasBgMode::TransparentMica),
                             clear_zero, proc_in_ref)) {
            return kInvalidTexture;
        }
        ctx->Flush();
    } else {
        // Hold strong COM ref so switching/releasing primary_tex_ mid-inference can never UAF in_tex!
        proc_in_ref = in_entry->textures[0];
    }

    const size_t out_vram = static_cast<size_t>(out_w) * out_h * bpp;
    if (gov && !gov->TryAcquire(qv::core::BudgetDomain::GpuVramPool, out_vram)) {
        return kInvalidTexture;
    }
    ScopedVram out_vram_lease{gov, out_vram};

    D3D11_TEXTURE2D_DESC td{};
    td.Width = out_w;
    td.Height = out_h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;

    ComRef<ID3D11Texture2D> out_tex;
    if (FAILED(device->CreateTexture2D(&td, nullptr, out_tex.Put()))) {
        return kInvalidTexture;
    }

    // Unlock D3D11RhiDevice::mtx_ across multi-second GPU plugin inference so UI main thread
    // stays 100% responsive for 60fps progress OSD and instant Esc/switch cancellation!
    // D3D11 device & immediate context remain protected by ID3D10Multithread::SetMultithreadProtected(TRUE).
    rhi_lock.unlock();
    const bool ok = invoke_fn(user_ctx, dev_ref.Get(), proc_in_ref.Get(), out_tex.Get());
    if (ok) ctx_ref->Flush();
    rhi_lock.lock();

    if (!ok) {
        return kInvalidTexture;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0u;
    sd.Texture2D.MipLevels = 1u;

    ComRef<ID3D11ShaderResourceView> out_srv;
    if (FAILED(dev_ref->CreateShaderResourceView(out_tex.Get(), &sd, out_srv.Put()))) {
        return kInvalidTexture;
    }

    TextureEntry entry{};
    entry.src_format = hdr_fp16 ? qv::core::PixelFormat::RGBA16F : qv::core::PixelFormat::BGRA8;
    entry.logical_width = out_w;
    entry.logical_height = out_h;
    entry.tex_width = out_w;
    entry.tex_height = out_h;
    entry.plane_count = 1u;
    entry.is_premultiplied = false;
    entry.textures[0] = std::move(out_tex);
    entry.srvs[0] = std::move(out_srv);
    entry.vram_bytes = out_vram;

    const RhiTextureHandle handle = tex_pool.InsertEntry(std::move(entry));
    if (handle != kInvalidTexture) out_vram_lease.Commit();
    return handle;
}

bool ReadbackTextureToBgra8Impl(ID3D11Device* device,
                                ID3D11DeviceContext* ctx,
                                TexturePool& tex_pool,
                                UberCanvasPass& canvas_pass,
                                RhiTextureHandle tex,
                                uint32_t max_edge,
                                qv::core::PixelFrame& out_bgra) noexcept {
    out_bgra = {};
    if (!device || !ctx) return false;
    const TextureEntry* entry = tex_pool.Find(tex);
    if (!entry || entry->plane_count == 0u || entry->logical_width == 0u || entry->logical_height == 0u) {
        return false;
    }

    const uint32_t cap = (max_edge > 0u) ? std::min<uint32_t>(max_edge, 8192u) : 3840u;
    const uint32_t long_edge = std::max(entry->logical_width, entry->logical_height);
    uint32_t dst_w = entry->logical_width;
    uint32_t dst_h = entry->logical_height;
    if (long_edge > cap) {
        const float scale = static_cast<float>(cap) / static_cast<float>(long_edge);
        dst_w = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_w) * scale)));
        dst_h = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_h) * scale)));
    }

    ComRef<ID3D11Texture2D> rt_tex;
    const float clear_bg[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (!RenderEntryToRt(device, ctx, canvas_pass, *entry, dst_w, dst_h,
                         DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET,
                         static_cast<uint32_t>(CanvasBgMode::DarkSolid),
                         clear_bg, rt_tex)) {
        return false;
    }

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = dst_w;
    sd.Height = dst_h;
    sd.MipLevels = 1u;
    sd.ArraySize = 1u;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1u;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComRef<ID3D11Texture2D> stg_tex;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, stg_tex.Put()))) {
        return false;
    }

    ctx->CopyResource(stg_tex.Get(), rt_tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(stg_tex.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)) || !mapped.pData) {
        return false;
    }

    auto frame = qv::core::AllocateBgra8Frame(dst_w, dst_h);
    if (!frame.IsValid()) {
        ctx->Unmap(stg_tex.Get(), 0u);
        return false;
    }
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    const size_t row_bytes = static_cast<size_t>(dst_w) * 4u;
    for (uint32_t y = 0u; y < dst_h; ++y) {
        std::memcpy(frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride,
                    src + static_cast<size_t>(y) * mapped.RowPitch, row_bytes);
    }
    ctx->Unmap(stg_tex.Get(), 0u);

    frame.color.has_alpha = false;
    frame.color.is_premultiplied = false;
    out_bgra = std::move(frame);
    return true;
}

} // namespace qv::rhi::detail
