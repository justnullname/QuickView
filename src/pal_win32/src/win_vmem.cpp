#include "qv_pal/platform.h"
#include <windows.h>

namespace qv::pal {

namespace {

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

} // namespace qv::pal
