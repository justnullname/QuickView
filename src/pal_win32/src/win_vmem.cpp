#include "qv_pal/platform.h"
#include <windows.h>
#include <cstdlib>

#if defined(__SANITIZE_ADDRESS__)
#define QV7_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define QV7_HAS_ASAN 1
#endif
#endif

namespace qv::pal {

namespace {

#if !defined(QV7_HAS_ASAN)
constexpr size_t   kLargeVmemThresholdBytes = 256u * 1024u;
constexpr size_t   kHeaderStrideBytes = 64u;
constexpr uint64_t kMagicVmem = 0x5156375F564D454Dull; // "QV7_VMEM"
constexpr uint64_t kMagicHeap = 0x5156375F48454150ull; // "QV7_HEAP"

struct AllocBlockHeader {
    uint64_t magic;
    void*    raw_base;
};
#endif

void* WinFrameAlloc(void* ctx, size_t bytes) noexcept {
    (void)ctx;
    if (bytes == 0) return nullptr;
#if defined(QV7_HAS_ASAN)
    return std::malloc(bytes);
#else
    if (bytes > (SIZE_MAX - kHeaderStrideBytes)) return nullptr;
    const size_t total = bytes + kHeaderStrideBytes;

    if (bytes >= kLargeVmemThresholdBytes) {
        void* raw = ::VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!raw) return nullptr;
        auto* user_ptr = static_cast<uint8_t*>(raw) + kHeaderStrideBytes;
        auto* hdr = reinterpret_cast<AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
        hdr->magic = kMagicVmem;
        hdr->raw_base = raw;
        return user_ptr;
    }

    void* raw = std::malloc(total);
    if (!raw) return nullptr;
    auto* user_ptr = static_cast<uint8_t*>(raw) + kHeaderStrideBytes;
    auto* hdr = reinterpret_cast<AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
    hdr->magic = kMagicHeap;
    hdr->raw_base = raw;
    return user_ptr;
#endif
}

void WinFrameFree(void* ctx, void* ptr) noexcept {
    (void)ctx;
    if (!ptr) return;
#if defined(QV7_HAS_ASAN)
    std::free(ptr);
#else
    auto* user_ptr = static_cast<uint8_t*>(ptr);
    const auto* hdr = reinterpret_cast<const AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
    if (hdr->magic == kMagicVmem) {
        ::VirtualFree(hdr->raw_base, 0, MEM_RELEASE);
    } else if (hdr->magic == kMagicHeap) {
        std::free(hdr->raw_base);
    }
#endif
}

void* WinReserve(void* ctx, size_t bytes) noexcept {
    (void)ctx;
    if (bytes == 0) return nullptr;
    return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
}

bool WinCommit(void* ctx, void* addr, size_t bytes) noexcept {
    (void)ctx;
    if (!addr || bytes == 0) return false;
    return ::VirtualAlloc(addr, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

bool WinDecommit(void* ctx, void* addr, size_t bytes) noexcept {
    (void)ctx;
    if (!addr || bytes == 0) return false;
    return ::VirtualFree(addr, bytes, MEM_DECOMMIT) != 0;
}

void WinRelease(void* ctx, void* addr, size_t bytes) noexcept {
    (void)ctx;
    (void)bytes;
    if (addr) {
        ::VirtualFree(addr, 0, MEM_RELEASE);
    }
}

} // namespace

qv::core::VirtualMemOps GetWin32VirtualMemOps() noexcept {
    qv::core::VirtualMemOps ops{};
    ops.reserve_fn = &WinReserve;
    ops.commit_fn = &WinCommit;
    ops.decommit_fn = &WinDecommit;
    ops.release_fn = &WinRelease;
    ops.ctx = nullptr;
    return ops;
}

qv::core::FrameAllocHooks GetWin32FrameAllocHooks() noexcept {
    qv::core::FrameAllocHooks hooks{};
    hooks.alloc_fn = &WinFrameAlloc;
    hooks.free_fn = &WinFrameFree;
    hooks.ctx = nullptr;
    return hooks;
}

} // namespace qv::pal
