#include "rhi_internal.h"
#include "image_analysis_bytecode.h"
#include <algorithm>
#include <cstring>

namespace qv::rhi::detail {

namespace {

constexpr uint32_t kCountBufferElems = 1025u; // 4 * 256 histogram bins + 1 total_pixels

struct alignas(16) AnalysisParams {
    uint32_t src_width = 0;
    uint32_t src_height = 0;
    uint32_t grid_width = 0;
    uint32_t grid_height = 0;
    uint32_t input_pix_fmt = 0;
    uint32_t yuv_matrix = 0;
    uint32_t is_premultiplied = 0;
    uint32_t _pad = 0;
};
static_assert(sizeof(AnalysisParams) == 32,
              "AnalysisParams must match 2 x float4 HLSL cbuffer layout");

} // namespace

bool ImageAnalysisPass::Initialize(ID3D11Device* device) noexcept {
    Shutdown();
    if (!device) return false;

    if (FAILED(device->CreateComputeShader(
            shaders::kHistogram256CsBytecode, sizeof(shaders::kHistogram256CsBytecode),
            nullptr, cs_hist_.Put())) ||
        FAILED(device->CreateComputeShader(
            shaders::kGamutCoarseCsBytecode, sizeof(shaders::kGamutCoarseCsBytecode),
            nullptr, cs_gamut_coarse_.Put())) ||
        FAILED(device->CreateComputeShader(
            shaders::kGamutFineCsBytecode, sizeof(shaders::kGamutFineCsBytecode),
            nullptr, cs_gamut_fine_.Put()))) {
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(AnalysisParams);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, cbuffer_.Put()))) {
        return false;
    }

    D3D11_BUFFER_DESC sbd{};
    sbd.ByteWidth = kCountBufferElems * sizeof(uint32_t);
    sbd.Usage = D3D11_USAGE_DEFAULT;
    sbd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbd.StructureByteStride = sizeof(uint32_t);
    if (FAILED(device->CreateBuffer(&sbd, nullptr, counts_buf_.Put()))) {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = DXGI_FORMAT_UNKNOWN;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavd.Buffer.FirstElement = 0;
    uavd.Buffer.NumElements = kCountBufferElems;
    if (FAILED(device->CreateUnorderedAccessView(counts_buf_.Get(), &uavd, counts_uav_.Put()))) {
        return false;
    }

    D3D11_BUFFER_DESC stg{};
    stg.ByteWidth = kCountBufferElems * sizeof(uint32_t);
    stg.Usage = D3D11_USAGE_STAGING;
    stg.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateBuffer(&stg, nullptr, counts_staging_.Put()))) {
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sd, samp_linear_.Put()))) {
        return false;
    }

    return true;
}

void ImageAnalysisPass::Shutdown() noexcept {
    fine_mask_uav_.Reset();
    fine_mask_tex_.Reset();
    fine_w_ = 0;
    fine_h_ = 0;
    samp_linear_.Reset();
    counts_staging_.Reset();
    counts_uav_.Reset();
    counts_buf_.Reset();
    cbuffer_.Reset();
    cs_gamut_fine_.Reset();
    cs_gamut_coarse_.Reset();
    cs_hist_.Reset();
}

bool ImageAnalysisPass::EnsureFineMask(ID3D11Device* device, uint32_t w, uint32_t h) noexcept {
    if (fine_mask_tex_ && fine_mask_uav_ && fine_w_ == w && fine_h_ == h) return true;
    fine_mask_uav_.Reset();
    fine_mask_tex_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device->CreateTexture2D(&td, nullptr, fine_mask_tex_.Put()))) return false;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = td.Format;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    uavd.Texture2D.MipSlice = 0;
    if (FAILED(device->CreateUnorderedAccessView(fine_mask_tex_.Get(), &uavd, fine_mask_uav_.Put()))) {
        fine_mask_tex_.Reset();
        return false;
    }
    fine_w_ = w;
    fine_h_ = h;
    return true;
}

ImageAnalysisResult ImageAnalysisPass::Run(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                           const TextureEntry* primary,
                                           const TextureEntry* lut3d,
                                           bool run_gamut_check) noexcept {
    ImageAnalysisResult res{};
    if (!device || !ctx || !primary || primary->plane_count == 0 || !cs_hist_ || !counts_uav_) {
        return res;
    }

    auto write_cb = [&](uint32_t gw, uint32_t gh) noexcept {
        AnalysisParams p{};
        p.src_width = primary->tex_width;
        p.src_height = primary->tex_height;
        p.grid_width = gw;
        p.grid_height = gh;
        p.input_pix_fmt = static_cast<uint32_t>(primary->src_format);
        p.yuv_matrix = primary->yuv_matrix_packed;
        p.is_premultiplied = primary->is_premultiplied ? 1u : 0u;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(cbuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, &p, sizeof(p));
            ctx->Unmap(cbuffer_.Get(), 0);
        }
    };

    const UINT zero4[4] = {0u, 0u, 0u, 0u};
    ID3D11ShaderResourceView* srvs[4] = {
        primary->srvs[0].Get(),
        primary->srvs[1].Get(),
        primary->srvs[2].Get(),
        (lut3d && lut3d->is_lut3d) ? lut3d->lut3d_srv.Get() : nullptr,
    };
    ID3D11Buffer* cbs[1] = {cbuffer_.Get()};
    ID3D11SamplerState* samps[1] = {samp_linear_.Get()};

    // 1. 256-bucket R/G/B/Luma histogram (capped at 512x512 grid for < 0.2 ms latency)
    const uint32_t hist_w = std::min<uint32_t>(std::max<uint32_t>(1u, primary->tex_width), 512u);
    const uint32_t hist_h = std::min<uint32_t>(std::max<uint32_t>(1u, primary->tex_height), 512u);
    write_cb(hist_w, hist_h);
    ctx->ClearUnorderedAccessViewUint(counts_uav_.Get(), zero4);
    ctx->CSSetShader(cs_hist_.Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, cbs);
    ctx->CSSetSamplers(0, 1, samps);
    ctx->CSSetShaderResources(0, 4, srvs);
    ID3D11UnorderedAccessView* uavs1[2] = {counts_uav_.Get(), nullptr};
    ctx->CSSetUnorderedAccessViews(0, 2, uavs1, nullptr);
    ctx->Dispatch((hist_w + 15u) / 16u, (hist_h + 15u) / 16u, 1u);

    ctx->CopyResource(counts_staging_.Get(), counts_buf_.Get());
    D3D11_MAPPED_SUBRESOURCE read_m{};
    if (SUCCEEDED(ctx->Map(counts_staging_.Get(), 0, D3D11_MAP_READ, 0, &read_m))) {
        const auto* u32 = static_cast<const uint32_t*>(read_m.pData);
        std::memcpy(res.hist_r, u32 + 0u, sizeof(res.hist_r));
        std::memcpy(res.hist_g, u32 + 256u, sizeof(res.hist_g));
        std::memcpy(res.hist_b, u32 + 512u, sizeof(res.hist_b));
        std::memcpy(res.hist_luma, u32 + 768u, sizeof(res.hist_luma));
        res.total_pixels = u32[1024u];
        ctx->Unmap(counts_staging_.Get(), 0);
        res.succeeded = true;
    }

    // 2. Gamut overflow coarse (<= 256px) -> fine (<= 1024px + 3x3 dilation) check
    if (run_gamut_check && lut3d && lut3d->is_lut3d && lut3d->lut3d_srv) {
        const uint32_t cw = std::min<uint32_t>(std::max<uint32_t>(1u, primary->tex_width), 256u);
        const uint32_t ch = std::min<uint32_t>(std::max<uint32_t>(1u, primary->tex_height), 256u);
        write_cb(cw, ch);
        ctx->ClearUnorderedAccessViewUint(counts_uav_.Get(), zero4);
        ctx->CSSetShader(cs_gamut_coarse_.Get(), nullptr, 0);
        ctx->Dispatch((cw + 15u) / 16u, (ch + 15u) / 16u, 1u);

        ctx->CopyResource(counts_staging_.Get(), counts_buf_.Get());
        if (SUCCEEDED(ctx->Map(counts_staging_.Get(), 0, D3D11_MAP_READ, 0, &read_m))) {
            res.gamut_coarse_oob_pixels = *static_cast<const uint32_t*>(read_m.pData);
            ctx->Unmap(counts_staging_.Get(), 0);
        }

        if (res.gamut_coarse_oob_pixels > 0u) {
            const uint32_t fw = std::min<uint32_t>(std::max<uint32_t>(1u, primary->tex_width), 1024u);
            const uint32_t fh = std::min<uint32_t>(std::max<uint32_t>(1u, primary->tex_height), 1024u);
            if (EnsureFineMask(device, fw, fh)) {
                write_cb(fw, fh);
                ctx->ClearUnorderedAccessViewUint(counts_uav_.Get(), zero4);
                ID3D11UnorderedAccessView* uavs2[2] = {counts_uav_.Get(), fine_mask_uav_.Get()};
                ctx->CSSetUnorderedAccessViews(0, 2, uavs2, nullptr);
                ctx->CSSetShader(cs_gamut_fine_.Get(), nullptr, 0);
                ctx->Dispatch((fw + 15u) / 16u, (fh + 15u) / 16u, 1u);

                ctx->CopyResource(counts_staging_.Get(), counts_buf_.Get());
                if (SUCCEEDED(ctx->Map(counts_staging_.Get(), 0, D3D11_MAP_READ, 0, &read_m))) {
                    res.gamut_fine_oob_pixels = *static_cast<const uint32_t*>(read_m.pData);
                    ctx->Unmap(counts_staging_.Get(), 0);
                    res.ran_fine_pass = true;
                }
            }
        }
    }

    ID3D11UnorderedAccessView* null_uavs[2] = {nullptr, nullptr};
    ID3D11ShaderResourceView* null_srvs[4] = {};
    ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 4, null_srvs);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return res;
}

} // namespace qv::rhi::detail
