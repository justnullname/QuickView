#include "qv_core/pixel_frame.h"
#include <cstdlib>
#include <utility>

namespace qv::core {

namespace {

FrameAllocHooks g_frame_alloc_hooks{};

} // namespace

void SetFrameAllocHooks(const FrameAllocHooks& hooks) noexcept {
    g_frame_alloc_hooks = hooks;
}

uint8_t* AllocFrameBytes(size_t bytes) noexcept {
    if (bytes == 0) return nullptr;
    if (g_frame_alloc_hooks.alloc_fn) {
        return static_cast<uint8_t*>(g_frame_alloc_hooks.alloc_fn(g_frame_alloc_hooks.ctx, bytes));
    }
    return static_cast<uint8_t*>(std::malloc(bytes));
}

void FreeFrameBytes(void* alloc_ctx, void* ptr) noexcept {
    (void)alloc_ctx;
    if (!ptr) return;
    if (g_frame_alloc_hooks.free_fn) {
        g_frame_alloc_hooks.free_fn(g_frame_alloc_hooks.ctx, ptr);
        return;
    }
    std::free(ptr);
}

PixelFrame AllocateBgra8Frame(uint32_t width, uint32_t height) noexcept {
    PixelFrame f{};
    if (width == 0 || height == 0) return f;
    const uint64_t raw_stride = static_cast<uint64_t>(width) * 4ull;
    const uint64_t aligned_stride = (raw_stride + 63ull) & ~63ull;
    const uint64_t total = aligned_stride * static_cast<uint64_t>(height);
    if (aligned_stride > 0xFFFFFFFFull || total == 0 || total > 512ull * 1024ull * 1024ull) {
        return f;
    }
    uint8_t* ptr = AllocFrameBytes(static_cast<size_t>(total));
    if (!ptr) return f;
    f.width = width;
    f.height = height;
    f.format = PixelFormat::BGRA8;
    f.planes[0].ptr = ptr;
    f.planes[0].width = width;
    f.planes[0].height = height;
    f.planes[0].stride = static_cast<uint32_t>(aligned_stride);
    f.free_fn = &FreeFrameBytes;
    f.total_cpu_bytes = static_cast<size_t>(total);
    return f;
}

PixelFrame AllocateRgba16fFrame(uint32_t width, uint32_t height) noexcept {
    PixelFrame f{};
    if (width == 0 || height == 0) return f;
    const uint64_t raw_stride = static_cast<uint64_t>(width) * 8ull;
    const uint64_t aligned_stride = (raw_stride + 63ull) & ~63ull;
    const uint64_t total = aligned_stride * static_cast<uint64_t>(height);
    if (aligned_stride > 0xFFFFFFFFull || total == 0 || total > 512ull * 1024ull * 1024ull) {
        return f;
    }
    uint8_t* ptr = AllocFrameBytes(static_cast<size_t>(total));
    if (!ptr) return f;
    f.width = width;
    f.height = height;
    f.format = PixelFormat::RGBA16F;
    f.planes[0].ptr = ptr;
    f.planes[0].width = width;
    f.planes[0].height = height;
    f.planes[0].stride = static_cast<uint32_t>(aligned_stride);
    f.free_fn = &FreeFrameBytes;
    f.total_cpu_bytes = static_cast<size_t>(total);
    return f;
}

PixelFrame::~PixelFrame() {
    Release();
}

PixelFrame::PixelFrame(PixelFrame&& other) noexcept
    : width(other.width),
      height(other.height),
      source_width(other.source_width),
      source_height(other.source_height),
      exif_orientation(other.exif_orientation),
      is_partial_preview(other.is_partial_preview),
      format(other.format),
      planes{other.planes[0], other.planes[1], other.planes[2]},
      color(other.color),
      gain_map(std::move(other.gain_map)),
      owned_icc_buf(other.owned_icc_buf),
      alloc_ctx(other.alloc_ctx),
      free_fn(other.free_fn),
      total_cpu_bytes(other.total_cpu_bytes) {
    other.width = 0;
    other.height = 0;
    other.source_width = 0;
    other.source_height = 0;
    other.format = PixelFormat::Unknown;
    other.planes[0] = {};
    other.planes[1] = {};
    other.planes[2] = {};
    other.color = {};
    other.owned_icc_buf = nullptr;
    other.alloc_ctx = nullptr;
    other.free_fn = nullptr;
    other.total_cpu_bytes = 0;
}

PixelFrame& PixelFrame::operator=(PixelFrame&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    Release();
    width = other.width;
    height = other.height;
    source_width = other.source_width;
    source_height = other.source_height;
    exif_orientation = other.exif_orientation;
    is_partial_preview = other.is_partial_preview;
    format = other.format;
    planes[0] = other.planes[0];
    planes[1] = other.planes[1];
    planes[2] = other.planes[2];
    color = other.color;
    gain_map = std::move(other.gain_map);
    owned_icc_buf = other.owned_icc_buf;
    alloc_ctx = other.alloc_ctx;
    free_fn = other.free_fn;
    total_cpu_bytes = other.total_cpu_bytes;

    other.width = 0;
    other.height = 0;
    other.source_width = 0;
    other.source_height = 0;
    other.format = PixelFormat::Unknown;
    other.planes[0] = {};
    other.planes[1] = {};
    other.planes[2] = {};
    other.color = {};
    other.owned_icc_buf = nullptr;
    other.alloc_ctx = nullptr;
    other.free_fn = nullptr;
    other.total_cpu_bytes = 0;
    return *this;
}

void PixelFrame::Release() noexcept {
    if (free_fn) {
        // Deduplicate plane pointers in case packed or contiguous multi-plane buffers share one allocation.
        uint8_t* freed[3] = {nullptr, nullptr, nullptr};
        for (int i = 0; i < 3; ++i) {
            uint8_t* p = planes[i].ptr;
            if (!p) continue;
            bool already = false;
            for (int j = 0; j < i; ++j) {
                if (freed[j] == p) {
                    already = true;
                    break;
                }
            }
            if (!already) {
                free_fn(alloc_ctx, p);
                freed[i] = p;
            }
        }
        if (owned_icc_buf) {
            free_fn(alloc_ctx, owned_icc_buf);
        }
        if (gain_map && gain_map->pixels) {
            free_fn(alloc_ctx, gain_map->pixels);
            gain_map->pixels = nullptr;
        }
    }
    planes[0] = {};
    planes[1] = {};
    planes[2] = {};
    owned_icc_buf = nullptr;
    color.icc_bytes = nullptr;
    color.icc_size = 0;
    gain_map.reset();
    alloc_ctx = nullptr;
    free_fn = nullptr;
    width = 0;
    height = 0;
    total_cpu_bytes = 0;
}

} // namespace qv::core
