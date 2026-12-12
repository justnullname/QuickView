#include "rhi_internal.h"
#include <cstring>

namespace qv::rhi {

bool RenderSdfUiOffscreenWarpForTesting(uint32_t width,
                                        uint32_t height,
                                        const uint8_t* bg_rgba8,
                                        std::span<const SdfPrimitive> prims,
                                        float dpi_scale,
                                        bool blur_enabled,
                                        std::vector<uint8_t>& out_rgba8,
                                        bool* out_blur_ran) {
    out_rgba8.clear();
    if (out_blur_ran) *out_blur_ran = false;
    if (width == 0 || height == 0 || !bg_rgba8) return false;

    const auto& api = detail::GetRhiDynamicApi();
    if (!api.loaded || !api.CreateD3D11Device) return false;

    detail::ComRef<ID3D11Device> dev;
    detail::ComRef<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL out_level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(api.CreateD3D11Device(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                                     D3D11_SDK_VERSION, dev.Put(), &out_level, ctx.Put()))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bg_rgba8;
    init.SysMemPitch = width * 4u;

    detail::ComRef<ID3D11Texture2D> rt_tex;
    if (FAILED(dev->CreateTexture2D(&td, &init, rt_tex.Put()))) return false;

    detail::ComRef<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateRenderTargetView(rt_tex.Get(), nullptr, rtv.Put()))) return false;

    detail::SdfUiBatcher batcher;
    if (!batcher.Initialize(dev.Get())) return false;
    batcher.ResetFrame();
    batcher.SetDpiScale(dpi_scale);
    batcher.SetGlassBlurEnabled(blur_enabled, 12.0f);
    for (const auto& p : prims) {
        batcher.PushPrimitive(p);
    }

    batcher.ExecutePasses(nullptr, dev.Get(), ctx.Get(), rt_tex.Get(), rtv.Get(),
                          width, height, false, 1u, nullptr);
    if (out_blur_ran) *out_blur_ran = batcher.LastBlurRan();

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    detail::ComRef<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, staging.Put()))) return false;
    ctx->CopyResource(staging.Get(), rt_tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    out_rgba8.resize(static_cast<size_t>(width) * height * 4u);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(out_rgba8.data() + static_cast<size_t>(y) * width * 4u,
                    src + static_cast<size_t>(y) * mapped.RowPitch,
                    static_cast<size_t>(width) * 4u);
    }
    ctx->Unmap(staging.Get(), 0);
    batcher.Shutdown();
    return true;
}

bool RenderSdfUiWithIconOffscreenWarpForTesting(uint32_t width,
                                                uint32_t height,
                                                const uint8_t* bg_rgba8,
                                                std::span<const SdfPrimitive> prims,
                                                const IconPathDesc& icon,
                                                const float icon_rect_px[4],
                                                uint32_t icon_color_rgba8,
                                                bool adaptive_luma,
                                                const float* container_rect_px,
                                                float dpi_scale,
                                                bool blur_enabled,
                                                std::vector<uint8_t>& out_rgba8) {
    out_rgba8.clear();
    if (width == 0 || height == 0 || !bg_rgba8 || !icon_rect_px) return false;

    const auto& api = detail::GetRhiDynamicApi();
    if (!api.loaded || !api.CreateD3D11Device) return false;

    detail::ComRef<ID3D11Device> dev;
    detail::ComRef<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL out_level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(api.CreateD3D11Device(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                                     D3D11_SDK_VERSION, dev.Put(), &out_level, ctx.Put()))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{bg_rgba8, width * 4u, 0u};

    detail::ComRef<ID3D11Texture2D> rt_tex;
    detail::ComRef<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, &init, rt_tex.Put())) ||
        FAILED(dev->CreateRenderTargetView(rt_tex.Get(), nullptr, rtv.Put()))) {
        return false;
    }

    detail::SdfUiBatcher batcher;
    if (!batcher.Initialize(dev.Get())) return false;
    batcher.ResetFrame();
    batcher.SetDpiScale(dpi_scale);
    batcher.SetGlassBlurEnabled(blur_enabled, 12.0f);
    for (const auto& p : prims) batcher.PushPrimitive(p);

    (void)batcher.RegisterVectorIcon(icon);
    batcher.SetAdaptiveGlyphLuma(adaptive_luma, container_rect_px);
    (void)batcher.PushVectorIcon(icon.icon_id, icon_rect_px[0], icon_rect_px[1], icon_rect_px[2], icon_color_rgba8);
    batcher.SetAdaptiveGlyphLuma(false);

    batcher.ExecutePasses(nullptr, dev.Get(), ctx.Get(), rt_tex.Get(), rtv.Get(), width, height, false, 1u, nullptr);

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    detail::ComRef<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, staging.Put()))) return false;
    ctx->CopyResource(staging.Get(), rt_tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    out_rgba8.resize(static_cast<size_t>(width) * height * 4u);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(out_rgba8.data() + static_cast<size_t>(y) * width * 4u,
                    src + static_cast<size_t>(y) * mapped.RowPitch,
                    static_cast<size_t>(width) * 4u);
    }
    ctx->Unmap(staging.Get(), 0);
    batcher.Shutdown();
    return true;
}

bool RenderInterleavedSdfTexGlyphOffscreenWarpForTesting(uint32_t width,
                                                         uint32_t height,
                                                         const uint8_t* bg_rgba8,
                                                         const SdfPrimitive& first_sdf,
                                                         const uint8_t* tex_rgba8,
                                                         uint32_t tex_w,
                                                         uint32_t tex_h,
                                                         const float tex_dst_rect[4],
                                                         const float tex_clip_rect[4],
                                                         const IconPathDesc& icon,
                                                         const float icon0_rect_px[4],
                                                         const SdfPrimitive& second_sdf,
                                                         const float icon1_rect_px[4],
                                                         std::vector<uint8_t>& out_rgba8) {
    out_rgba8.clear();
    if (width == 0 || height == 0 || !bg_rgba8 || !tex_rgba8 || tex_w == 0 || tex_h == 0) return false;
    if (!tex_dst_rect || !icon0_rect_px || !icon1_rect_px) return false;

    const auto& api = detail::GetRhiDynamicApi();
    if (!api.loaded || !api.CreateD3D11Device) return false;

    detail::ComRef<ID3D11Device> dev;
    detail::ComRef<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL out_level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(api.CreateD3D11Device(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                                     D3D11_SDK_VERSION, dev.Put(), &out_level, ctx.Put()))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{bg_rgba8, width * 4u, 0u};

    detail::ComRef<ID3D11Texture2D> rt_tex;
    detail::ComRef<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, &init, rt_tex.Put())) ||
        FAILED(dev->CreateRenderTargetView(rt_tex.Get(), nullptr, rtv.Put()))) {
        return false;
    }

    detail::TexturePool tex_pool(nullptr);
    qv::core::PixelFrame frame{};
    frame.width = tex_w;
    frame.height = tex_h;
    frame.format = qv::core::PixelFormat::RGBA8;
    frame.color.is_premultiplied = false;
    frame.planes[0].ptr = const_cast<uint8_t*>(tex_rgba8);
    frame.planes[0].width = tex_w;
    frame.planes[0].height = tex_h;
    frame.planes[0].stride = tex_w * 4u;
    const RhiTextureHandle tex_handle = tex_pool.UploadFrame(dev.Get(), 4096u, frame, false);
    if (tex_handle == kInvalidTexture) return false;

    detail::SdfUiBatcher batcher;
    if (!batcher.Initialize(dev.Get())) return false;
    batcher.ResetFrame();
    batcher.SetDpiScale(1.0f);
    batcher.SetGlassBlurEnabled(true, 12.0f);
    (void)batcher.RegisterVectorIcon(icon);

    // Interleaved order: SDF #0 -> TexturedQuad(with clip_rect) -> Icon #0 -> SDF #1 -> Icon #1
    batcher.PushPrimitive(first_sdf);

    UiTexturedQuad tq{};
    tq.texture_handle = tex_handle;
    for (int i = 0; i < 4; ++i) tq.dst_rect[i] = tex_dst_rect[i];
    if (tex_clip_rect) {
        for (int i = 0; i < 4; ++i) tq.clip_rect[i] = tex_clip_rect[i];
    }
    tq.opacity = 1.0f;
    batcher.PushTexturedQuad(tq);

    (void)batcher.PushVectorIcon(icon.icon_id, icon0_rect_px[0], icon0_rect_px[1], icon0_rect_px[2], 0xFFFFFFFFu);
    batcher.PushPrimitive(second_sdf);
    (void)batcher.PushVectorIcon(icon.icon_id, icon1_rect_px[0], icon1_rect_px[1], icon1_rect_px[2], 0xFFFFFFFFu);

    batcher.ExecutePasses(nullptr, dev.Get(), ctx.Get(), rt_tex.Get(), rtv.Get(),
                          width, height, false, 1u, nullptr, &tex_pool);

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    detail::ComRef<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, staging.Put()))) return false;
    ctx->CopyResource(staging.Get(), rt_tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    out_rgba8.resize(static_cast<size_t>(width) * height * 4u);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(out_rgba8.data() + static_cast<size_t>(y) * width * 4u,
                    src + static_cast<size_t>(y) * mapped.RowPitch,
                    static_cast<size_t>(width) * 4u);
    }
    ctx->Unmap(staging.Get(), 0);
    batcher.Shutdown();
    tex_pool.ReleaseAll();
    return true;
}

bool RenderSdfUiSequenceOffscreenWarpForTesting(uint32_t width,
                                                uint32_t height,
                                                std::span<const WarpSdfUiFrameSpec> frames,
                                                std::vector<WarpSdfUiFrameResult>& out_results) {
    out_results.clear();
    if (width == 0 || height == 0 || frames.empty() || !frames[0].bg_rgba8) return false;

    const auto& api = detail::GetRhiDynamicApi();
    if (!api.loaded || !api.CreateD3D11Device) return false;

    detail::ComRef<ID3D11Device> dev;
    detail::ComRef<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL out_level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(api.CreateD3D11Device(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                                     D3D11_SDK_VERSION, dev.Put(), &out_level, ctx.Put()))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    detail::ComRef<ID3D11Texture2D> rt_tex;
    detail::ComRef<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, rt_tex.Put())) ||
        FAILED(dev->CreateRenderTargetView(rt_tex.Get(), nullptr, rtv.Put()))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    detail::ComRef<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, staging.Put()))) return false;

    detail::SdfUiBatcher batcher;
    if (!batcher.Initialize(dev.Get())) return false;

    out_results.reserve(frames.size());
    for (const auto& f : frames) {
        if (f.bg_rgba8) {
            ctx->UpdateSubresource(rt_tex.Get(), 0u, nullptr, f.bg_rgba8, width * 4u, 0u);
        }

        batcher.ResetFrame();
        batcher.SetDpiScale(f.dpi_scale);
        batcher.SetGlassBlurEnabled(f.blur_enabled, f.blur_radius_px);
        for (const auto& p : f.prims) {
            batcher.PushPrimitive(p);
        }

        batcher.ExecutePasses(nullptr, dev.Get(), ctx.Get(), rt_tex.Get(), rtv.Get(),
                              width, height, false, f.canvas_epoch, nullptr);

        WarpSdfUiFrameResult res{};
        res.blur_ran = batcher.LastBlurRan();
        res.blur_reused = batcher.LastBlurReused();

        ctx->CopyResource(staging.Get(), rt_tex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            batcher.Shutdown();
            return false;
        }
        res.rgba8.resize(static_cast<size_t>(width) * height * 4u);
        const auto* src = static_cast<const uint8_t*>(mapped.pData);
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(res.rgba8.data() + static_cast<size_t>(y) * width * 4u,
                        src + static_cast<size_t>(y) * mapped.RowPitch,
                        static_cast<size_t>(width) * 4u);
        }
        ctx->Unmap(staging.Get(), 0);
        out_results.push_back(std::move(res));
    }

    batcher.Shutdown();
    return true;
}

} // namespace qv::rhi
