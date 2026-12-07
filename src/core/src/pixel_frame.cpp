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
