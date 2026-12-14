#include "rhi_internal.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace qv::rhi::detail {

namespace {

struct ScopedFrameBuf {
    uint8_t* ptr = nullptr;
    ~ScopedFrameBuf() { qv::core::FreeFrameBytes(nullptr, ptr); }
};

struct ScopedVramLease {
    qv::core::MemoryBudgetGovernor* gov = nullptr;
    size_t bytes = 0;
    void Commit() noexcept {
        gov = nullptr;
        bytes = 0;
    }
    ~ScopedVramLease() {
        if (gov && bytes > 0) {
            gov->Release(qv::core::BudgetDomain::GpuVramPool, bytes);
        }
    }
};

uint8_t* DownsamplePacked(const uint8_t* src, uint32_t src_w, uint32_t src_h,
                          uint32_t src_stride, uint32_t dst_w, uint32_t dst_h, size_t bpp) noexcept {
    uint8_t* out = qv::core::AllocFrameBytes(static_cast<size_t>(dst_w) * dst_h * bpp);
    if (!out) return nullptr;
    for (uint32_t y = 0; y < dst_h; ++y) {
        const uint32_t sy = std::min<uint32_t>(src_h - 1u,
            static_cast<uint32_t>((static_cast<uint64_t>(y) * src_h) / dst_h));
        const uint8_t* srow = src + static_cast<size_t>(sy) * src_stride;
        uint8_t* drow = out + static_cast<size_t>(y) * dst_w * bpp;
        for (uint32_t x = 0; x < dst_w; ++x) {
            const uint32_t sx = std::min<uint32_t>(src_w - 1u,
                static_cast<uint32_t>((static_cast<uint64_t>(x) * src_w) / dst_w));
            std::memcpy(drow + static_cast<size_t>(x) * bpp, srow + static_cast<size_t>(sx) * bpp, bpp);
        }
    }
    return out;
}

uint8_t* PremultiplyRgbaOrBgra8(const uint8_t* src, uint32_t w, uint32_t h, uint32_t src_stride) noexcept {
    const size_t dst_stride = static_cast<size_t>(w) * 4u;
    uint8_t* out = qv::core::AllocFrameBytes(dst_stride * h);
    if (!out) return nullptr;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = src + static_cast<size_t>(y) * src_stride;
        uint8_t* d = out + static_cast<size_t>(y) * dst_stride;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t a = s[x * 4u + 3u];
            if (a == 255u) {
                std::memcpy(d + x * 4u, s + x * 4u, 4u);
            } else if (a == 0u) {
                std::memset(d + x * 4u, 0, 4u);
            } else {
                d[x * 4u + 0u] = static_cast<uint8_t>((s[x * 4u + 0u] * a + 127u) / 255u);
                d[x * 4u + 1u] = static_cast<uint8_t>((s[x * 4u + 1u] * a + 127u) / 255u);
                d[x * 4u + 2u] = static_cast<uint8_t>((s[x * 4u + 2u] * a + 127u) / 255u);
                d[x * 4u + 3u] = static_cast<uint8_t>(a);
            }
        }
    }
    return out;
}

float HalfToFloatSafe(uint16_t h) noexcept {
    const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16u;
    const uint32_t exp = (static_cast<uint32_t>(h) >> 10u) & 0x1Fu;
    const uint32_t mant = static_cast<uint32_t>(h) & 0x03FFu;
    uint32_t fbits = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            fbits = sign;
        } else {
            const float v = static_cast<float>(mant) / 1024.0f * (1.0f / 16384.0f);
            return sign ? -v : v;
        }
    } else if (exp == 31u) {
        return 0.0f;
    } else {
        fbits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float f = 0.0f;
    std::memcpy(&f, &fbits, sizeof(f));
    return f;
}

uint8_t* DownconvertRgba16ToBgra8(const uint8_t* src, uint32_t w, uint32_t h,
                                  uint32_t src_stride, bool is_fp16) noexcept {
    const size_t dst_stride = static_cast<size_t>(w) * 4u;
    uint8_t* out = qv::core::AllocFrameBytes(dst_stride * h);
    if (!out) return nullptr;
    for (uint32_t y = 0; y < h; ++y) {
        const auto* s = reinterpret_cast<const uint16_t*>(src + static_cast<size_t>(y) * src_stride);
        uint8_t* d = out + static_cast<size_t>(y) * dst_stride;
        if (is_fp16) {
            for (uint32_t x = 0; x < w; ++x) {
                const auto to_u8 = [](float v) noexcept -> uint8_t {
                    if (!(v > 0.0f)) return 0u;
                    if (v >= 1.0f) return 255u;
                    return static_cast<uint8_t>(v * 255.0f + 0.5f);
                };
                d[x * 4u + 0u] = to_u8(HalfToFloatSafe(s[x * 4u + 2u]));
                d[x * 4u + 1u] = to_u8(HalfToFloatSafe(s[x * 4u + 1u]));
                d[x * 4u + 2u] = to_u8(HalfToFloatSafe(s[x * 4u + 0u]));
                d[x * 4u + 3u] = to_u8(HalfToFloatSafe(s[x * 4u + 3u]));
            }
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                d[x * 4u + 0u] = static_cast<uint8_t>(s[x * 4u + 2u] >> 8u);
                d[x * 4u + 1u] = static_cast<uint8_t>(s[x * 4u + 1u] >> 8u);
                d[x * 4u + 2u] = static_cast<uint8_t>(s[x * 4u + 0u] >> 8u);
                d[x * 4u + 3u] = static_cast<uint8_t>(s[x * 4u + 3u] >> 8u);
            }
        }
    }
    return out;
}

uint8_t* DownconvertRgba32fToBgra8(const uint8_t* src, uint32_t w, uint32_t h,
                                   uint32_t src_stride) noexcept {
    const size_t dst_stride = static_cast<size_t>(w) * 4u;
    uint8_t* out = qv::core::AllocFrameBytes(dst_stride * h);
    if (!out) return nullptr;
    auto to_u8 = [](float v) noexcept -> uint8_t {
        if (!(v > 0.0f)) return 0u;
        if (v >= 1.0f) return 255u;
        return static_cast<uint8_t>(v * 255.0f + 0.5f);
    };
    for (uint32_t y = 0; y < h; ++y) {
        const auto* s = reinterpret_cast<const float*>(src + static_cast<size_t>(y) * src_stride);
        uint8_t* d = out + static_cast<size_t>(y) * dst_stride;
        for (uint32_t x = 0; x < w; ++x) {
            d[x * 4u + 0u] = to_u8(s[x * 4u + 2u]);
            d[x * 4u + 1u] = to_u8(s[x * 4u + 1u]);
            d[x * 4u + 2u] = to_u8(s[x * 4u + 0u]);
            d[x * 4u + 3u] = to_u8(s[x * 4u + 3u]);
        }
    }
    return out;
}

bool SupportsTex2DFormat(ID3D11Device* dev, DXGI_FORMAT fmt) noexcept {
    UINT support = 0;
    if (!dev || FAILED(dev->CheckFormatSupport(fmt, &support))) return false;
    return (support & D3D11_FORMAT_SUPPORT_TEXTURE2D) != 0 &&
           (support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) != 0;
}

bool CreateImmutableTex2D(ID3D11Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                          const void* pixels, uint32_t stride,
                          ComRef<ID3D11Texture2D>& out_tex,
                          ComRef<ID3D11ShaderResourceView>& out_srv) noexcept {
    if (!dev || !pixels || w == 0 || h == 0 || stride == 0) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = pixels;
    init.SysMemPitch = stride;

    if (FAILED(dev->CreateTexture2D(&td, &init, out_tex.Put()))) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(dev->CreateShaderResourceView(out_tex.Get(), &sd, out_srv.Put()))) {
        out_tex.Reset();
        return false;
    }
    return true;
}

void UploadOptionalGainMap(ID3D11Device* dev, const qv::core::GainMapData& gm,
                           TextureEntry& entry, size_t& io_vram_bytes) noexcept {
    if (!gm.pixels || gm.width == 0 || gm.height == 0 || gm.stride == 0) return;

    DXGI_FORMAT gm_fmt = DXGI_FORMAT_R8_UNORM;
    const uint8_t* gm_ptr = gm.pixels;
    uint32_t gm_stride = gm.stride;
    size_t gm_bpp = 1u;
    ScopedFrameBuf rgba_expanded{};

    if (gm.channels == 4u) {
        gm_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        gm_bpp = 4u;
    } else if (gm.channels == 3u) {
        rgba_expanded.ptr = qv::core::AllocFrameBytes(static_cast<size_t>(gm.width) * gm.height * 4u);
        if (!rgba_expanded.ptr) return;
        for (uint32_t y = 0; y < gm.height; ++y) {
            const uint8_t* s = gm.pixels + static_cast<size_t>(y) * gm.stride;
            uint8_t* d = rgba_expanded.ptr + static_cast<size_t>(y) * gm.width * 4u;
            for (uint32_t x = 0; x < gm.width; ++x) {
                d[x * 4u + 0u] = s[x * 3u + 0u];
                d[x * 4u + 1u] = s[x * 3u + 1u];
                d[x * 4u + 2u] = s[x * 3u + 2u];
                d[x * 4u + 3u] = 255u;
            }
        }
        gm_ptr = rgba_expanded.ptr;
        gm_stride = gm.width * 4u;
        gm_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        gm_bpp = 4u;
    }

    if (!CreateImmutableTex2D(dev, gm.width, gm.height, gm_fmt, gm_ptr, gm_stride,
                              entry.gain_map_tex, entry.gain_map_srv)) {
        return;
    }
    entry.has_gain_map = true;
    for (int c = 0; c < 3; ++c) {
        entry.gain_map_uniforms.gain_map_min[c] = gm.gain_map_min[c];
        entry.gain_map_uniforms.gain_map_max[c] = gm.gain_map_max[c];
        entry.gain_map_uniforms.gamma[c] = std::max(gm.gamma[c], 0.001f); // Audit 02#12 clamp
        entry.gain_map_uniforms.offset_sdr[c] = gm.offset_sdr[c];
        entry.gain_map_uniforms.offset_hdr[c] = gm.offset_hdr[c];
    }
    entry.gain_map_uniforms.hdr_capacity_min = gm.hdr_capacity_min;
    entry.gain_map_uniforms.hdr_capacity_max = gm.hdr_capacity_max;
    entry.gain_map_uniforms.base_is_hdr = gm.base_is_hdr ? 1.0f : 0.0f;
    entry.gain_map_uniforms.channels = (gm.channels >= 3u) ? 3u : 1u;
    io_vram_bytes += static_cast<size_t>(gm.width) * gm.height * gm_bpp;
}

} // namespace

TexturePool::TexturePool(qv::core::MemoryBudgetGovernor* governor) noexcept
    : governor_(governor) {}

TexturePool::~TexturePool() {
    ReleaseAll();
}

RhiTextureHandle TexturePool::UploadFrame(ID3D11Device* device, uint32_t max_tex_extent,
                                          const qv::core::PixelFrame& frame, bool gen_mips) {
    (void)gen_mips;
    if (!device || !frame.IsValid()) return kInvalidTexture;
    const uint32_t limit = (max_tex_extent > 0) ? max_tex_extent : 8192u;

    TextureEntry entry{};
    entry.src_format = frame.format;
    entry.logical_width = frame.source_width ? frame.source_width : frame.width;
    entry.logical_height = frame.source_height ? frame.source_height : frame.height;
    entry.yuv_matrix_packed = PackYuvMatrixUniform(frame.color.yuv_matrix, frame.color.yuv_full_range);

    if (frame.format == qv::core::PixelFormat::NV12 || frame.format == qv::core::PixelFormat::P010) {
        const bool is16 = (frame.format == qv::core::PixelFormat::P010);
        const DXGI_FORMAT y_fmt = is16 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        const DXGI_FORMAT uv_fmt = is16 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
        const auto& py = frame.planes[0];
        const auto& puv = frame.planes[1];
        if (!py.ptr || !puv.ptr || py.width == 0 || py.height == 0 || puv.width == 0 || puv.height == 0 ||
            py.width > limit || py.height > limit || puv.width > limit || puv.height > limit) {
            return kInvalidTexture;
        }
        const size_t vram = static_cast<size_t>(py.width) * py.height * (is16 ? 2u : 1u) +
                            static_cast<size_t>(puv.width) * puv.height * (is16 ? 4u : 2u);
        if (governor_ && !governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, vram)) {
            return kInvalidTexture;
        }
        if (!CreateImmutableTex2D(device, py.width, py.height, y_fmt, py.ptr, py.stride,
                                  entry.textures[0], entry.srvs[0]) ||
            !CreateImmutableTex2D(device, puv.width, puv.height, uv_fmt, puv.ptr, puv.stride,
                                  entry.textures[1], entry.srvs[1])) {
            if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, vram);
            return kInvalidTexture;
        }
        entry.tex_width = py.width;
        entry.tex_height = py.height;
        entry.plane_count = 2;
        entry.vram_bytes = vram;
        entry.is_premultiplied = true;
    } else if (frame.format == qv::core::PixelFormat::YUV420P8 ||
               frame.format == qv::core::PixelFormat::YUV444P8 ||
               frame.format == qv::core::PixelFormat::YUV444P10) {
        const bool is16 = (frame.format == qv::core::PixelFormat::YUV444P10);
        const DXGI_FORMAT p_fmt = is16 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        const size_t bpc = is16 ? 2u : 1u;
        size_t total_vram = 0;
        for (int p = 0; p < 3; ++p) {
            const auto& pl = frame.planes[p];
            if (!pl.ptr || pl.width == 0 || pl.height == 0 || pl.width > limit || pl.height > limit) {
                return kInvalidTexture;
            }
            total_vram += static_cast<size_t>(pl.width) * pl.height * bpc;
        }
        if (governor_ && !governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, total_vram)) {
            return kInvalidTexture;
        }
        for (int p = 0; p < 3; ++p) {
            const auto& pl = frame.planes[p];
            if (!CreateImmutableTex2D(device, pl.width, pl.height, p_fmt,
                                      pl.ptr, pl.stride, entry.textures[p], entry.srvs[p])) {
                if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, total_vram);
                return kInvalidTexture;
            }
        }
        entry.tex_width = frame.planes[0].width;
        entry.tex_height = frame.planes[0].height;
        entry.plane_count = 3;
        entry.vram_bytes = total_vram;
        entry.is_premultiplied = true;
    } else if (frame.format == qv::core::PixelFormat::BGRA8 ||
               frame.format == qv::core::PixelFormat::BGRX8 ||
               frame.format == qv::core::PixelFormat::RGBA8 ||
               frame.format == qv::core::PixelFormat::RGBA16U ||
               frame.format == qv::core::PixelFormat::RGBA16F ||
               frame.format == qv::core::PixelFormat::RGBA32F ||
               frame.format == qv::core::PixelFormat::GRAY8) {
        const auto& p0 = frame.planes[0];
        uint32_t up_w = p0.width ? p0.width : frame.width;
        uint32_t up_h = p0.height ? p0.height : frame.height;
        uint32_t up_stride = p0.stride;
        const uint8_t* up_ptr = p0.ptr;

        qv::core::PixelFormat eff_fmt = frame.format;
        DXGI_FORMAT dxgi_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        size_t bpp = 4u;
        enum class DownconvertKind : uint8_t { None = 0, Rgba32f, Rgba16f, Rgba16u };
        DownconvertKind downconvert = DownconvertKind::None;

        if (frame.format == qv::core::PixelFormat::RGBA32F) {
            if (SupportsTex2DFormat(device, DXGI_FORMAT_R32G32B32A32_FLOAT)) {
                dxgi_fmt = DXGI_FORMAT_R32G32B32A32_FLOAT;
                bpp = 16u;
            } else {
                downconvert = DownconvertKind::Rgba32f;
                eff_fmt = qv::core::PixelFormat::BGRA8;
            }
        } else if (frame.format == qv::core::PixelFormat::RGBA16F) {
            if (SupportsTex2DFormat(device, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                dxgi_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
                bpp = 8u;
            } else {
                // Hardware fallback to 8-bit when 16-bit float is unsupported (audit 02#13)
                downconvert = DownconvertKind::Rgba16f;
                eff_fmt = qv::core::PixelFormat::BGRA8;
            }
        } else if (frame.format == qv::core::PixelFormat::RGBA16U) {
            if (SupportsTex2DFormat(device, DXGI_FORMAT_R16G16B16A16_UNORM)) {
                dxgi_fmt = DXGI_FORMAT_R16G16B16A16_UNORM;
                bpp = 8u;
            } else {
                downconvert = DownconvertKind::Rgba16u;
                eff_fmt = qv::core::PixelFormat::BGRA8;
            }
        } else if (eff_fmt == qv::core::PixelFormat::RGBA8) {
            dxgi_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (eff_fmt == qv::core::PixelFormat::GRAY8) {
            dxgi_fmt = DXGI_FORMAT_R8_UNORM;
            bpp = 1u;
        }
        entry.src_format = eff_fmt;

        const bool need_downsample =
            (up_w > limit || up_h > limit) && eff_fmt != qv::core::PixelFormat::GRAY8;
        uint32_t target_w = up_w;
        uint32_t target_h = up_h;
        if (need_downsample) {
            const double ratio = std::min(static_cast<double>(limit) / up_w,
                                          static_cast<double>(limit) / up_h);
            target_w = std::max<uint32_t>(1u, static_cast<uint32_t>(up_w * ratio));
            target_h = std::max<uint32_t>(1u, static_cast<uint32_t>(up_h * ratio));
        }

        const size_t vram = static_cast<size_t>(target_w) * target_h * bpp;
        if (governor_ && !governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, vram)) {
            return kInvalidTexture;
        }
        ScopedVramLease vram_lease{governor_, vram};

        ScopedFrameBuf conv16_buf{};
        if (downconvert == DownconvertKind::Rgba32f) {
            conv16_buf.ptr = DownconvertRgba32fToBgra8(up_ptr, up_w, up_h, up_stride);
        } else if (downconvert == DownconvertKind::Rgba16f) {
            conv16_buf.ptr = DownconvertRgba16ToBgra8(up_ptr, up_w, up_h, up_stride, true);
        } else if (downconvert == DownconvertKind::Rgba16u) {
            conv16_buf.ptr = DownconvertRgba16ToBgra8(up_ptr, up_w, up_h, up_stride, false);
        }
        if (downconvert != DownconvertKind::None) {
            if (!conv16_buf.ptr) return kInvalidTexture;
            up_ptr = conv16_buf.ptr;
            up_stride = up_w * 4u;
        }

        ScopedFrameBuf scaled_buf{};
        if (need_downsample) {
            scaled_buf.ptr = DownsamplePacked(up_ptr, up_w, up_h, up_stride, target_w, target_h, bpp);
            if (!scaled_buf.ptr) return kInvalidTexture;
            up_w = target_w;
            up_h = target_h;
            up_stride = static_cast<uint32_t>(target_w * bpp);
            up_ptr = scaled_buf.ptr;
        }

        ScopedFrameBuf premul_buf{};
        bool premul = frame.color.is_premultiplied;
        if ((eff_fmt == qv::core::PixelFormat::BGRA8 || eff_fmt == qv::core::PixelFormat::RGBA8) &&
            frame.color.has_alpha && !frame.color.is_premultiplied) {
            premul_buf.ptr = PremultiplyRgbaOrBgra8(up_ptr, up_w, up_h, up_stride);
            if (!premul_buf.ptr) return kInvalidTexture;
            up_ptr = premul_buf.ptr;
            up_stride = up_w * 4u;
            premul = true;
        }

        if (!CreateImmutableTex2D(device, up_w, up_h, dxgi_fmt, up_ptr, up_stride,
                                  entry.textures[0], entry.srvs[0])) {
            return kInvalidTexture;
        }
        vram_lease.Commit();
        entry.tex_width = up_w;
        entry.tex_height = up_h;
        entry.plane_count = 1;
        entry.vram_bytes = vram;
        entry.is_premultiplied = premul;
    } else {
        return kInvalidTexture;
    }

    // Upload optional ISO 21496-1 GainMap secondary texture onto the same bundle handle.
    if (frame.gain_map && frame.gain_map->pixels) {
        size_t gm_vram = 0;
        UploadOptionalGainMap(device, *frame.gain_map, entry, gm_vram);
        if (gm_vram > 0) {
            if (!governor_ || governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, gm_vram)) {
                entry.vram_bytes += gm_vram;
            }
        }
    }

    return InsertEntry(std::move(entry));
}

RhiTextureHandle TexturePool::CreateOrUpdateLut3D(ID3D11Device* device, uint32_t dim,
                                                  const uint16_t* rgba16f) {
    if (!device || !rgba16f || (dim != 17u && dim != 33u && dim != 65u)) {
        return kInvalidTexture;
    }

    const size_t row_pitch = static_cast<size_t>(dim) * 8u;
    const size_t slice_pitch = row_pitch * dim;
    const size_t vram = slice_pitch * dim;
    if (governor_ && !governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, vram)) {
        return kInvalidTexture;
    }

    D3D11_TEXTURE3D_DESC td{};
    td.Width = dim;
    td.Height = dim;
    td.Depth = dim;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = rgba16f;
    init.SysMemPitch = static_cast<UINT>(row_pitch);
    init.SysMemSlicePitch = static_cast<UINT>(slice_pitch);

    TextureEntry entry{};
    entry.is_lut3d = true;
    entry.tex_width = dim;
    entry.tex_height = dim;
    entry.vram_bytes = vram;

    if (FAILED(device->CreateTexture3D(&td, &init, entry.lut3d_tex.Put()))) {
        if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, vram);
        return kInvalidTexture;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
    sd.Texture3D.MostDetailedMip = 0;
    sd.Texture3D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(entry.lut3d_tex.Get(), &sd, entry.lut3d_srv.Put()))) {
        if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, vram);
        return kInvalidTexture;
    }

    return InsertEntry(std::move(entry));
}

RhiTextureHandle TexturePool::InsertEntry(TextureEntry&& entry) {
    if (!free_slots_.empty()) {
        const uint32_t idx = free_slots_.back();
        free_slots_.pop_back();
        Slot& slot = slots_[idx];
        if (slot.generation == 0u) slot.generation = 1u;
        const RhiTextureHandle handle = MakeHandle(idx, slot.generation);
        entry.handle = handle;
        slot.entry = std::move(entry);
        slot.occupied = true;
        return handle;
    }

    const uint32_t idx = static_cast<uint32_t>(slots_.size());
    Slot slot{};
    slot.generation = 1u;
    slot.occupied = true;
    const RhiTextureHandle handle = MakeHandle(idx, slot.generation);
    entry.handle = handle;
    slot.entry = std::move(entry);
    slots_.push_back(std::move(slot));
    return handle;
}

const TextureEntry* TexturePool::Find(RhiTextureHandle handle) const noexcept {
    if (handle == kInvalidTexture) return nullptr;
    const uint32_t idx = static_cast<uint32_t>(handle & 0xFFFFFFFFull);
    const uint32_t gen = static_cast<uint32_t>(handle >> 32u);
    if (gen == 0u || idx >= slots_.size()) return nullptr;
    const Slot& slot = slots_[idx];
    if (!slot.occupied || slot.generation != gen) return nullptr;
    return &slot.entry;
}

bool TexturePool::Release(RhiTextureHandle handle) noexcept {
    if (handle == kInvalidTexture) return false;
    const uint32_t idx = static_cast<uint32_t>(handle & 0xFFFFFFFFull);
    const uint32_t gen = static_cast<uint32_t>(handle >> 32u);
    if (gen == 0u || idx >= slots_.size()) return false;
    Slot& slot = slots_[idx];
    if (!slot.occupied || slot.generation != gen) return false;

    if (governor_ && slot.entry.vram_bytes > 0) {
        governor_->Release(qv::core::BudgetDomain::GpuVramPool, slot.entry.vram_bytes);
    }
    slot.entry = TextureEntry{};
    slot.occupied = false;
    ++slot.generation;
    if (slot.generation == 0u) slot.generation = 1u;
    free_slots_.push_back(idx);
    return true;
}

void TexturePool::ReleaseAll() noexcept {
    for (auto& slot : slots_) {
        if (slot.occupied) {
            if (governor_ && slot.entry.vram_bytes > 0) {
                governor_->Release(qv::core::BudgetDomain::GpuVramPool, slot.entry.vram_bytes);
            }
            slot.entry = TextureEntry{};
            slot.occupied = false;
        }
    }
    slots_.clear();
    free_slots_.clear();
}

} // namespace qv::rhi::detail
