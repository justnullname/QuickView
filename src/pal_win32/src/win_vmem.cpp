#include "qv_pal/platform.h"
#include <windows.h>
#include <winioctl.h>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cwchar>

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
constexpr size_t   kMmfGiantThresholdBytes = 256u * 1024u * 1024u; // >= 256 MiB routes to Sparse Temp-MMF
constexpr uint64_t kHighRamPureVmemTotalBytes = 24ull * 1024ull * 1024ull * 1024ull; // >= 24 GiB host (32/64 GB)
constexpr uint64_t kHighRamPureVmemHeadroomBytes = 4ull * 1024ull * 1024ull * 1024ull; // >= 4 GiB extra AvailPhys
constexpr uint64_t kMagicHeap = 0x5156375F48454150ull; // "QV7_HEAP"
#endif
constexpr uint64_t kMmfTempAttrPhysThresholdBytes = 5632ull * 1024ull * 1024ull; // 5.5 GiB AvailPhys
constexpr size_t   kHotSlotMaxBytes = 96u * 1024u * 1024u; // Single slot & total pool cap <= 96 MiB
constexpr size_t   kHotSlotCount = 2u;
constexpr uint64_t kHotSlotIdleTtlMs = 2000u;
constexpr size_t   kHeaderStrideBytes = 64u;
constexpr uint64_t kMagicVmem = 0x5156375F564D454Dull; // "QV7_VMEM"
constexpr uint64_t kMagicMmf  = 0x5156375F4D4D4630ull; // "QV7_MMF0"

struct AllocBlockHeader {
    uint64_t magic;
    void*    raw_base;
    size_t   raw_capacity;
    HANDLE   h_file;
    HANDLE   h_map;
};
static_assert(sizeof(AllocBlockHeader) <= kHeaderStrideBytes, "AllocBlockHeader must fit in 64-byte stride");

std::atomic<uint64_t> g_mmf_temp_seq{1u};

struct HotSlot {
    void*    raw_base = nullptr;
    size_t   capacity = 0;
    uint64_t freed_ms = 0;
};

// Bounded hot-page reuse pool protected by SRWLOCK; VirtualAlloc / VirtualFree always run outside lock.
class HotVmemPool {
public:
    void* Alloc(size_t bytes) noexcept {
        if (bytes == 0 || bytes > (SIZE_MAX - kHeaderStrideBytes)) return nullptr;
        const size_t total = bytes + kHeaderStrideBytes;
        const uint64_t now_ms = SteadyClockMs();

        void* raw = nullptr;
        size_t cap = total;
        std::array<void*, kHotSlotCount> to_release{};
        size_t release_n = 0;

        if (total <= kHotSlotMaxBytes) {
            ::AcquireSRWLockExclusive(&lock_);
            size_t best_idx = kHotSlotCount;
            size_t best_cap = SIZE_MAX;
            for (size_t i = 0; i < kHotSlotCount; ++i) {
                if (!slots_[i].raw_base) continue;
                if (now_ms >= slots_[i].freed_ms && (now_ms - slots_[i].freed_ms) > kHotSlotIdleTtlMs) {
                    to_release[release_n++] = slots_[i].raw_base;
                    total_cached_bytes_ -= slots_[i].capacity;
                    slots_[i] = {};
                    continue;
                }
                if (slots_[i].capacity >= total && slots_[i].capacity <= total * 2u &&
                    slots_[i].capacity < best_cap) {
                    best_cap = slots_[i].capacity;
                    best_idx = i;
                }
            }
            if (best_idx < kHotSlotCount) {
                raw = slots_[best_idx].raw_base;
                cap = slots_[best_idx].capacity;
                total_cached_bytes_ -= cap;
                slots_[best_idx] = {};
                ++hit_count_;
            } else {
                ++miss_count_;
            }
            ::ReleaseSRWLockExclusive(&lock_);
        }

        // Release expired slots outside lock.
        for (size_t i = 0; i < release_n; ++i) {
            ::VirtualFree(to_release[i], 0, MEM_RELEASE);
        }
        if (release_n > 0) {
            ::AcquireSRWLockExclusive(&lock_);
            release_count_ += release_n;
            ::ReleaseSRWLockExclusive(&lock_);
        }

        if (!raw) {
            raw = ::VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!raw) return nullptr;
            cap = total;
        }

        auto* user_ptr = static_cast<uint8_t*>(raw) + kHeaderStrideBytes;
        auto* hdr = reinterpret_cast<AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
        hdr->magic = kMagicVmem;
        hdr->raw_base = raw;
        hdr->raw_capacity = cap;
        hdr->h_file = INVALID_HANDLE_VALUE;
        hdr->h_map = nullptr;
        return user_ptr;
    }

    void Free(void* user_ptr) noexcept {
        if (!user_ptr) return;
        const auto* hdr = reinterpret_cast<const AllocBlockHeader*>(
            static_cast<const uint8_t*>(user_ptr) - sizeof(AllocBlockHeader));
        if (hdr->magic != kMagicVmem) return;

        void* raw = hdr->raw_base;
        const size_t cap = hdr->raw_capacity;
        if (!raw) return;

        // Oversized (> 96 MiB) bypasses hot slots and releases immediately to OS.
        if (cap == 0 || cap > kHotSlotMaxBytes) {
            ::VirtualFree(raw, 0, MEM_RELEASE);
            ::AcquireSRWLockExclusive(&lock_);
            ++release_count_;
            ::ReleaseSRWLockExclusive(&lock_);
            return;
        }

        const uint64_t now_ms = SteadyClockMs();
        std::array<void*, kHotSlotCount + 1u> to_release{};
        size_t release_n = 0;

        ::AcquireSRWLockExclusive(&lock_);
        // Evict any expired slots first.
        for (size_t i = 0; i < kHotSlotCount; ++i) {
            if (slots_[i].raw_base && now_ms >= slots_[i].freed_ms &&
                (now_ms - slots_[i].freed_ms) > kHotSlotIdleTtlMs) {
                to_release[release_n++] = slots_[i].raw_base;
                total_cached_bytes_ -= slots_[i].capacity;
                slots_[i] = {};
            }
        }
        // Evict oldest slots until total_cached_bytes_ + cap <= kHotSlotMaxBytes.
        while (total_cached_bytes_ + cap > kHotSlotMaxBytes) {
            size_t oldest = kHotSlotCount;
            uint64_t oldest_t = UINT64_MAX;
            for (size_t i = 0; i < kHotSlotCount; ++i) {
                if (slots_[i].raw_base && slots_[i].freed_ms < oldest_t) {
                    oldest_t = slots_[i].freed_ms;
                    oldest = i;
                }
            }
            if (oldest >= kHotSlotCount) break;
            to_release[release_n++] = slots_[oldest].raw_base;
            total_cached_bytes_ -= slots_[oldest].capacity;
            slots_[oldest] = {};
        }

        size_t target = kHotSlotCount;
        uint64_t oldest_t = UINT64_MAX;
        for (size_t i = 0; i < kHotSlotCount; ++i) {
            if (!slots_[i].raw_base) {
                target = i;
                break;
            }
            if (slots_[i].freed_ms < oldest_t) {
                oldest_t = slots_[i].freed_ms;
                target = i;
            }
        }
        if (target < kHotSlotCount) {
            if (slots_[target].raw_base) {
                to_release[release_n++] = slots_[target].raw_base;
                total_cached_bytes_ -= slots_[target].capacity;
            }
            slots_[target] = HotSlot{raw, cap, now_ms};
            total_cached_bytes_ += cap;
        } else {
            to_release[release_n++] = raw;
        }
        ::ReleaseSRWLockExclusive(&lock_);

        for (size_t i = 0; i < release_n; ++i) {
            ::VirtualFree(to_release[i], 0, MEM_RELEASE);
        }
        if (release_n > 0) {
            ::AcquireSRWLockExclusive(&lock_);
            release_count_ += release_n;
            ::ReleaseSRWLockExclusive(&lock_);
        }
    }

    void TrimExpired(uint64_t now_ms, uint64_t ttl_ms) noexcept {
        std::array<void*, kHotSlotCount> to_release{};
        size_t release_n = 0;

        ::AcquireSRWLockExclusive(&lock_);
        for (size_t i = 0; i < kHotSlotCount; ++i) {
            if (!slots_[i].raw_base) continue;
            if (ttl_ms == 0 || (now_ms >= slots_[i].freed_ms && (now_ms - slots_[i].freed_ms) >= ttl_ms)) {
                to_release[release_n++] = slots_[i].raw_base;
                total_cached_bytes_ -= slots_[i].capacity;
                slots_[i] = {};
            }
        }
        ::ReleaseSRWLockExclusive(&lock_);

        for (size_t i = 0; i < release_n; ++i) {
            ::VirtualFree(to_release[i], 0, MEM_RELEASE);
        }
        if (release_n > 0) {
            ::AcquireSRWLockExclusive(&lock_);
            release_count_ += release_n;
            ::ReleaseSRWLockExclusive(&lock_);
        }
    }

    HotVmemStats Stats() noexcept {
        HotVmemStats s{};
        ::AcquireSRWLockShared(&lock_);
        for (size_t i = 0; i < kHotSlotCount; ++i) {
            if (slots_[i].raw_base) ++s.cached_slot_count;
        }
        s.cached_bytes = total_cached_bytes_;
        s.hit_count = hit_count_;
        s.miss_count = miss_count_;
        s.release_count = release_count_;
        ::ReleaseSRWLockShared(&lock_);
        return s;
    }

    void ResetForTesting() noexcept {
        TrimExpired(UINT64_MAX, 0);
        ::AcquireSRWLockExclusive(&lock_);
        hit_count_ = 0;
        miss_count_ = 0;
        release_count_ = 0;
        ::ReleaseSRWLockExclusive(&lock_);
    }

private:
    SRWLOCK                       lock_ = SRWLOCK_INIT;
    std::array<HotSlot, kHotSlotCount> slots_{};
    size_t                        total_cached_bytes_ = 0;
    uint64_t                      hit_count_ = 0;
    uint64_t                      miss_count_ = 0;
    uint64_t                      release_count_ = 0;
};

HotVmemPool& GetHotPool() noexcept {
    static HotVmemPool s_pool;
    return s_pool;
}

void* WinFrameAlloc(void* ctx, size_t bytes) noexcept {
    (void)ctx;
    if (bytes == 0) return nullptr;
#if defined(QV7_HAS_ASAN)
    return std::malloc(bytes);
#else
    if (bytes > (SIZE_MAX - kHeaderStrideBytes)) return nullptr;
    if (bytes >= kMmfGiantThresholdBytes) {
        // High-RAM hosts (32/64 GB with ample free physical RAM) stay in pure RAM for maximum speed.
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (::GlobalMemoryStatusEx(&ms) &&
            ms.ullTotalPhys >= kHighRamPureVmemTotalBytes &&
            ms.ullAvailPhys >= bytes + kHighRamPureVmemHeadroomBytes) {
            return GetHotPool().Alloc(bytes);
        }
        return AllocSparseTempMmfBytes(bytes);
    }
    if (bytes >= kLargeVmemThresholdBytes) {
        return GetHotPool().Alloc(bytes);
    }

    const size_t total = bytes + kHeaderStrideBytes;
    void* raw = std::malloc(total);
    if (!raw) return nullptr;
    auto* user_ptr = static_cast<uint8_t*>(raw) + kHeaderStrideBytes;
    auto* hdr = reinterpret_cast<AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
    hdr->magic = kMagicHeap;
    hdr->raw_base = raw;
    hdr->raw_capacity = total;
    hdr->h_file = INVALID_HANDLE_VALUE;
    hdr->h_map = nullptr;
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
    if (hdr->magic == kMagicMmf) {
        FreeSparseTempMmfBytes(user_ptr);
    } else if (hdr->magic == kMagicVmem) {
        GetHotPool().Free(user_ptr);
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

void TrimWin32HotVmemSlots(void* unused_ctx) noexcept {
    (void)unused_ctx;
    GetHotPool().TrimExpired(UINT64_MAX, 0);
}

void* AllocHotVmemBytes(size_t bytes) noexcept {
    return GetHotPool().Alloc(bytes);
}

void FreeHotVmemBytes(void* ptr) noexcept {
    GetHotPool().Free(ptr);
}

void TrimExpiredHotVmemSlots(uint64_t now_ms, uint64_t idle_ttl_ms) noexcept {
    GetHotPool().TrimExpired(now_ms, idle_ttl_ms);
}

HotVmemStats GetHotVmemStats() noexcept {
    return GetHotPool().Stats();
}

void ResetHotVmemForTesting() noexcept {
    GetHotPool().ResetForTesting();
}

uint64_t QueryTempDirFreeBytes() noexcept {
    wchar_t temp_dir[MAX_PATH]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, temp_dir);
    if (len == 0u || len >= MAX_PATH) return 0ull;
    ULARGE_INTEGER avail{};
    if (!::GetDiskFreeSpaceExW(temp_dir, &avail, nullptr, nullptr)) return 0ull;
    return static_cast<uint64_t>(avail.QuadPart);
}

void* AllocSparseTempMmfBytes(size_t bytes,
                              uint64_t min_free_reserve_bytes,
                              bool* out_used_mmf) noexcept {
    if (out_used_mmf) *out_used_mmf = false;
    if (bytes == 0u || bytes > (SIZE_MAX - kHeaderStrideBytes)) return nullptr;
    const size_t total = bytes + kHeaderStrideBytes;

    wchar_t temp_dir[MAX_PATH]{};
    const DWORD temp_len = ::GetTempPathW(MAX_PATH, temp_dir);
    if (temp_len > 0u && temp_len < MAX_PATH) {
        ULARGE_INTEGER avail{};
        const bool has_space =
            ::GetDiskFreeSpaceExW(temp_dir, &avail, nullptr, nullptr) &&
            avail.QuadPart >= total &&
            (avail.QuadPart - total) >= min_free_reserve_bytes;
        if (has_space) {
            LARGE_INTEGER qpc{};
            (void)::QueryPerformanceCounter(&qpc);
            const uint64_t seq = g_mmf_temp_seq.fetch_add(1u, std::memory_order_relaxed);
            wchar_t temp_path[MAX_PATH]{};
            const int n = std::swprintf(
                temp_path, MAX_PATH, L"%lsQuickView_v7_%lu_%llu_%llu.bgra",
                temp_dir,
                static_cast<unsigned long>(::GetCurrentProcessId()),
                static_cast<unsigned long long>(qpc.QuadPart),
                static_cast<unsigned long long>(seq));
            if (n > 0 && n < MAX_PATH) {
                DWORD flags = FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_DELETE_ON_CLOSE;
                MEMORYSTATUSEX ms{};
                ms.dwLength = sizeof(ms);
                if (::GlobalMemoryStatusEx(&ms) && ms.ullAvailPhys >= kMmfTempAttrPhysThresholdBytes) {
                    flags |= FILE_ATTRIBUTE_TEMPORARY;
                }
                HANDLE h_file = ::CreateFileW(
                    temp_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                    nullptr, CREATE_ALWAYS, flags, nullptr);
                if (h_file != INVALID_HANDLE_VALUE) {
                    DWORD dummy = 0;
                    (void)::DeviceIoControl(h_file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &dummy, nullptr);
                    LARGE_INTEGER li_size{};
                    li_size.QuadPart = static_cast<LONGLONG>(total);
                    if (::SetFilePointerEx(h_file, li_size, nullptr, FILE_BEGIN) && ::SetEndOfFile(h_file)) {
                        HANDLE h_map = ::CreateFileMappingW(h_file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
                        if (h_map) {
                            void* raw = ::MapViewOfFile(h_map, FILE_MAP_ALL_ACCESS, 0, 0, total);
                            if (raw) {
                                auto* user_ptr = static_cast<uint8_t*>(raw) + kHeaderStrideBytes;
                                auto* hdr = reinterpret_cast<AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
                                hdr->magic = kMagicMmf;
                                hdr->raw_base = raw;
                                hdr->raw_capacity = total;
                                hdr->h_file = h_file;
                                hdr->h_map = h_map;
                                if (out_used_mmf) *out_used_mmf = true;
                                return user_ptr;
                            }
                            ::CloseHandle(h_map);
                        }
                    }
                    ::CloseHandle(h_file);
                }
            }
        }
    }

    // Safe fallback to anonymous VirtualAlloc when %TEMP% lacks space or mapping fails.
    void* raw = ::VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!raw) return nullptr;
    auto* user_ptr = static_cast<uint8_t*>(raw) + kHeaderStrideBytes;
    auto* hdr = reinterpret_cast<AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
    hdr->magic = kMagicVmem;
    hdr->raw_base = raw;
    hdr->raw_capacity = total;
    hdr->h_file = INVALID_HANDLE_VALUE;
    hdr->h_map = nullptr;
    return user_ptr;
}

void FreeSparseTempMmfBytes(void* ptr) noexcept {
    if (!ptr) return;
    auto* user_ptr = static_cast<uint8_t*>(ptr);
    const auto* hdr = reinterpret_cast<const AllocBlockHeader*>(user_ptr - sizeof(AllocBlockHeader));
    if (hdr->magic == kMagicMmf) {
        void* raw = hdr->raw_base;
        HANDLE h_map = hdr->h_map;
        HANDLE h_file = hdr->h_file;
        if (raw) ::UnmapViewOfFile(raw);
        if (h_map) ::CloseHandle(h_map);
        if (h_file != INVALID_HANDLE_VALUE && h_file != nullptr) ::CloseHandle(h_file);
    } else if (hdr->magic == kMagicVmem) {
        void* raw = hdr->raw_base;
        if (raw) ::VirtualFree(raw, 0, MEM_RELEASE);
    }
}

void FlushAndTrimMmfRange(void* addr, size_t bytes) noexcept {
    if (!addr || bytes < 4096u) return;
    constexpr uintptr_t kPageMask = 4095u;
    const uintptr_t raw_start = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t raw_end = raw_start + bytes;
    const uintptr_t aligned_start = (raw_start + kPageMask) & ~kPageMask;
    const uintptr_t aligned_end = raw_end & ~kPageMask;
    if (aligned_end <= aligned_start) return;
    void* p = reinterpret_cast<void*>(aligned_start);
    const size_t len = static_cast<size_t>(aligned_end - aligned_start);
    (void)::FlushViewOfFile(p, len);
    (void)::VirtualUnlock(p, len);
}

} // namespace qv::pal
