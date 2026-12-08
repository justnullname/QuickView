#include "rhi_internal.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace qv::rhi::detail {

namespace {

struct ScopedFrameBuf {
    uint8_t* ptr = nullptr;
    ~ScopedFrameBuf() { qv::core::FreeFrameBytes(nullptr, ptr); }
};

// Downsamples packed 4-byte-per-pixel plane when source exceeds GPU max texture extent (audit 02#13).
uint8_t* DownsamplePacked4(const uint8_t* src, uint32_t src_w, uint32_t src_h,
                           uint32_t src_stride, uint32_t dst_w, uint32_t dst_h) noexcept {
    uint8_t* out = qv::core::AllocFrameBytes(static_cast<size_t>(dst_w) * dst_h * 4u);
    if (!out) return nullptr;
    for (uint32_t y = 0; y < dst_h; ++y) {
        const uint32_t sy = std::min<uint32_t>(src_h - 1u,
            static_cast<uint32_t>((static_cast<uint64_t>(y) * src_h) / dst_h));
        const uint8_t* srow = src + static_cast<size_t>(sy) * src_stride;
        uint8_t* drow = out + static_cast<size_t>(y) * dst_w * 4u;
        for (uint32_t x = 0; x < dst_w; ++x) {
            const uint32_t sx = std::min<uint32_t>(src_w - 1u,
                static_cast<uint32_t>((static_cast<uint64_t>(x) * src_w) / dst_w));
            std::memcpy(drow + x * 4u, srow + sx * 4u, 4u);
        }
    }
    return out;
}

// Converts Straight Alpha 8-bit 4-channel pixels to Premultiplied Alpha so hardware bilinear
// filtering never bleeds dark fringes on transparent edges (Safeguard #3).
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

// Downconverts RGBA16U or RGBA16F to Straight BGRA8 as a safe fallback until M2-C HDR RHI arrives.
float HalfToFloatSafe(uint16_t h) noexcept {
    const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16u;
    const uint32_t exp = (static_cast<uint32_t>(h) >> 10u) & 0x1Fu;
    const uint32_t mant = static_cast<uint32_t>(h) & 0x03FFu;
    uint32_t fbits = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            fbits = sign;
        } else {
            float v = static_cast<float>(mant) / 1024.0f * (1.0f / 16384.0f);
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

    if (frame.format == qv::core::PixelFormat::YUV420P8 ||
        frame.format == qv::core::PixelFormat::YUV444P8) {
        size_t total_vram = 0;
        for (int p = 0; p < 3; ++p) {
            const auto& pl = frame.planes[p];
            if (!pl.ptr || pl.width == 0 || pl.height == 0 || pl.width > limit || pl.height > limit) {
                return kInvalidTexture;
            }
            total_vram += static_cast<size_t>(pl.width) * pl.height;
        }
        if (governor_ && !governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, total_vram)) {
            return kInvalidTexture;
        }
        for (int p = 0; p < 3; ++p) {
            const auto& pl = frame.planes[p];
            if (!CreateImmutableTex2D(device, pl.width, pl.height, DXGI_FORMAT_R8_UNORM,
                                      pl.ptr, pl.stride, entry.textures[p], entry.srvs[p])) {
                if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, total_vram);
                return kInvalidTexture;
            }
        }
        entry.plane_count = 3;
        entry.vram_bytes = total_vram;
        entry.is_premultiplied = true;
    } else if (frame.format == qv::core::PixelFormat::BGRA8 ||
               frame.format == qv::core::PixelFormat::BGRX8 ||
               frame.format == qv::core::PixelFormat::RGBA8 ||
               frame.format == qv::core::PixelFormat::RGBA16U ||
               frame.format == qv::core::PixelFormat::RGBA16F ||
               frame.format == qv::core::PixelFormat::GRAY8) {
        const auto& p0 = frame.planes[0];
        uint32_t up_w = p0.width ? p0.width : frame.width;
        uint32_t up_h = p0.height ? p0.height : frame.height;
        uint32_t up_stride = p0.stride;
        const uint8_t* up_ptr = p0.ptr;

        ScopedFrameBuf conv16_buf{};
        qv::core::PixelFormat eff_fmt = frame.format;
        if (frame.format == qv::core::PixelFormat::RGBA16U ||
            frame.format == qv::core::PixelFormat::RGBA16F) {
            conv16_buf.ptr = DownconvertRgba16ToBgra8(
                up_ptr, up_w, up_h, up_stride, frame.format == qv::core::PixelFormat::RGBA16F);
            if (!conv16_buf.ptr) return kInvalidTexture;
            up_ptr = conv16_buf.ptr;
            up_stride = up_w * 4u;
            eff_fmt = qv::core::PixelFormat::BGRA8;
            entry.src_format = eff_fmt;
        }

        ScopedFrameBuf scaled_buf{};
        if ((up_w > limit || up_h > limit) && eff_fmt != qv::core::PixelFormat::GRAY8) {
            const double ratio = std::min(static_cast<double>(limit) / up_w,
                                          static_cast<double>(limit) / up_h);
            const uint32_t dw = std::max<uint32_t>(1u, static_cast<uint32_t>(up_w * ratio));
            const uint32_t dh = std::max<uint32_t>(1u, static_cast<uint32_t>(up_h * ratio));
            scaled_buf.ptr = DownsamplePacked4(up_ptr, up_w, up_h, up_stride, dw, dh);
            if (!scaled_buf.ptr) return kInvalidTexture;
            up_w = dw;
            up_h = dh;
            up_stride = dw * 4u;
            up_ptr = scaled_buf.ptr;
        }

        ScopedFrameBuf premul_buf{};
        bool premul = frame.color.is_premultiplied;
        if (eff_fmt != qv::core::PixelFormat::BGRX8 &&
            eff_fmt != qv::core::PixelFormat::GRAY8 &&
            frame.color.has_alpha && !frame.color.is_premultiplied) {
            premul_buf.ptr = PremultiplyRgbaOrBgra8(up_ptr, up_w, up_h, up_stride);
            if (!premul_buf.ptr) return kInvalidTexture;
            up_ptr = premul_buf.ptr;
            up_stride = up_w * 4u;
            premul = true;
        }

        DXGI_FORMAT dxgi_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        size_t bpp = 4u;
        if (eff_fmt == qv::core::PixelFormat::RGBA8) {
            dxgi_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (eff_fmt == qv::core::PixelFormat::GRAY8) {
            dxgi_fmt = DXGI_FORMAT_R8_UNORM;
            bpp = 1u;
        }

        const size_t vram = static_cast<size_t>(up_w) * up_h * bpp;
        if (governor_ && !governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, vram)) {
            return kInvalidTexture;
        }
        if (!CreateImmutableTex2D(device, up_w, up_h, dxgi_fmt, up_ptr, up_stride,
                                  entry.textures[0], entry.srvs[0])) {
            if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, vram);
            return kInvalidTexture;
        }
        entry.plane_count = 1;
        entry.vram_bytes = vram;
        entry.is_premultiplied = premul;
    } else {
        return kInvalidTexture;
    }

    entry.handle = next_handle_++;
    entries_.push_back(std::move(entry));
    return entries_.back().handle;
}

const TextureEntry* TexturePool::Find(RhiTextureHandle handle) const noexcept {
    if (handle == kInvalidTexture) return nullptr;
    for (const auto& e : entries_) {
        if (e.handle == handle) return &e;
    }
    return nullptr;
}

void TexturePool::Release(RhiTextureHandle handle) noexcept {
    if (handle == kInvalidTexture) return;
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].handle == handle) {
            if (governor_ && entries_[i].vram_bytes > 0) {
                governor_->Release(qv::core::BudgetDomain::GpuVramPool, entries_[i].vram_bytes);
            }
            entries_[i] = std::move(entries_.back());
            entries_.pop_back();
            return;
        }
    }
}

void TexturePool::ReleaseAll() noexcept {
    if (governor_) {
        for (const auto& e : entries_) {
            if (e.vram_bytes > 0) {
                governor_->Release(qv::core::BudgetDomain::GpuVramPool, e.vram_bytes);
            }
        }
    }
    entries_.clear();
}

} // namespace qv::rhi::detail
