#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace qv::core {

enum class PixelFormat : uint8_t {
    Unknown = 0,
    BGRA8,       // DXGI_FORMAT_B8G8R8A8_UNORM
    BGRX8,       // Opaque BGRA8
    RGBA8,       // DXGI_FORMAT_R8G8B8A8_UNORM
    RGBA16U,     // DXGI_FORMAT_R16G16B16A16_UNORM (10/12/16-bit)
    RGBA16F,     // DXGI_FORMAT_R16G16B16A16_FLOAT (scRGB / linear HDR)
    RGBA32F,     // DXGI_FORMAT_R32G32B32A32_FLOAT
    GRAY8,       // R8_UNORM (GainMap / masks)
    NV12,        // Y plane (R8) + interleaved UV plane (R8G8)
    P010,        // Y plane (R16) + interleaved UV plane (R16G16), 10-bit MSB
    YUV420P8,    // Planar Y + U + V (8-bit)
    YUV444P8,    // Planar Y + U + V (8-bit, 4:4:4)
    YUV444P10,   // Planar Y + U + V (10/12-bit in uint16)
};

enum class ColorPrimaries : uint8_t { Unknown = 0, SRGB, DisplayP3, Rec2020, AdobeRGB, ProPhoto, ACES };
enum class TransferFn : uint8_t { Unknown = 0, SRGB, Linear, PQ, HLG, Gamma22, Gamma28, Rec709 };
enum class YuvMatrix : uint8_t { Identity = 0, BT601, BT709, BT2020 };

struct ColorMeta {
    ColorPrimaries primaries = ColorPrimaries::Unknown;
    TransferFn     transfer = TransferFn::Unknown;
    YuvMatrix      yuv_matrix = YuvMatrix::Identity;
    bool           yuv_full_range = true;
    uint8_t        nominal_bits = 8;
    bool           has_alpha = false;
    bool           is_premultiplied = false;
    float          max_cll_nits = 0.0f;
    float          max_fall_nits = 0.0f;
    float          scanned_peak_scrgb = 0.0f; // Cached on worker thread by EstimateFramePeakScRgb
    uint64_t       icc_hash64 = 0;
    const uint8_t* icc_bytes = nullptr;
    uint32_t       icc_size = 0;
};

struct GainMapData {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint8_t  channels = 1; // 1 = GRAY8, 3/4 = RGB/RGBA
    float    gain_map_min[3] = {0.0f, 0.0f, 0.0f};
    float    gain_map_max[3] = {1.0f, 1.0f, 1.0f};
    float    gamma[3] = {1.0f, 1.0f, 1.0f};
    float    offset_sdr[3] = {0.015625f, 0.015625f, 0.015625f};
    float    offset_hdr[3] = {0.015625f, 0.015625f, 0.015625f};
    float    hdr_capacity_min = 0.0f;
    float    hdr_capacity_max = 1.5f;
    bool     base_is_hdr = false;
    uint8_t* pixels = nullptr;
    size_t   byte_size = 0;
};

struct PlaneDesc {
    uint8_t* ptr = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
};

using BufferFreeFn = void (*)(void* alloc_ctx, void* ptr);

struct FrameAllocHooks {
    void* ctx = nullptr;
    void* (*alloc_fn)(void* ctx, size_t bytes) noexcept = nullptr;
    void  (*free_fn)(void* ctx, void* ptr) noexcept = nullptr;
};

// Optional OS-backed allocator hooks (e.g. Win32 VirtualAlloc/MEM_RELEASE for >=256 KiB buffers)
// to prevent UCRT heap commit retention during rapid multi-megabyte image flipping.
void SetFrameAllocHooks(const FrameAllocHooks& hooks) noexcept;
uint8_t* AllocFrameBytes(size_t bytes) noexcept;
void FreeFrameBytes(void* alloc_ctx, void* ptr) noexcept;

// Ownership invariant: any PixelFrame inserted into CpuFrameCache MUST own independent
// heap/pool memory (via free_fn) and MUST NEVER point into volatile ScratchArena memory.
struct PixelFrame {
    uint32_t                     width = 0;
    uint32_t                     height = 0;
    uint32_t                     source_width = 0;
    uint32_t                     source_height = 0;
    uint8_t                      exif_orientation = 1; // 1..8
    bool                         is_partial_preview = false;
    PixelFormat                  format = PixelFormat::Unknown;
    PlaneDesc                    planes[3]{};
    ColorMeta                    color{};
    std::unique_ptr<GainMapData> gain_map;
    uint8_t*                     owned_icc_buf = nullptr;
    void*                        alloc_ctx = nullptr;
    BufferFreeFn                 free_fn = nullptr;
    size_t                       total_cpu_bytes = 0;

    PixelFrame() = default;
    ~PixelFrame();
    PixelFrame(PixelFrame&& other) noexcept;
    PixelFrame& operator=(PixelFrame&& other) noexcept;
    PixelFrame(const PixelFrame&) = delete;
    PixelFrame& operator=(const PixelFrame&) = delete;

    void Release() noexcept;

    bool IsValid() const noexcept { return width > 0 && height > 0 && planes[0].ptr != nullptr; }
    bool IsYuv() const noexcept {
        return format == PixelFormat::NV12 || format == PixelFormat::P010 ||
               format == PixelFormat::YUV420P8 || format == PixelFormat::YUV444P8 ||
               format == PixelFormat::YUV444P10;
    }
};

// Allocates a 64-byte-aligned Straight BGRA8 PixelFrame owned via AllocFrameBytes / FreeFrameBytes.
PixelFrame AllocateBgra8Frame(uint32_t width, uint32_t height) noexcept;
// Allocates a 64-byte-aligned RGBA16F (linear scRGB HDR) PixelFrame owned via AllocFrameBytes / FreeFrameBytes.
PixelFrame AllocateRgba16fFrame(uint32_t width, uint32_t height) noexcept;

} // namespace qv::core
