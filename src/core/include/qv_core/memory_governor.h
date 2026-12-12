#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace qv::core {

enum class BudgetDomain : uint8_t {
    CpuFrameCache = 0,
    ScratchArena,
    CpuThumbCache,
    CpuTilePool,
    GpuVramPool,
    Count
};

struct DomainBudget {
    size_t hard_cap_bytes = 0;
    size_t current_bytes = 0;
    size_t peak_bytes = 0;
};

using EvictCallbackFn = size_t (*)(void* owner_ctx, size_t bytes_needed);
using PressureTrimFn = void (*)(void* owner_ctx) noexcept;
using EvictorHandle = uint64_t;
inline constexpr EvictorHandle kInvalidEvictorHandle = 0;

class MemoryBudgetGovernor {
public:
    virtual ~MemoryBudgetGovernor() = default;
    virtual void ConfigureForHardware(uint64_t total_ram_bytes, uint64_t dedicated_vram_bytes) noexcept = 0;
    virtual void UpdateGpuVramBudget(uint64_t dedicated_vram_bytes, uint64_t shared_sys_bytes) noexcept = 0;
    // Legacy single-slot registration API retained for source compatibility; passing fn == nullptr
    // drains active callbacks and unregisters matching legacy slot(s) for the domain.
    virtual void RegisterEvictor(BudgetDomain domain, EvictCallbackFn fn, void* owner_ctx) noexcept = 0;
    // Handle-based multi-evictor registration per BudgetDomain.
    // Deadlock invariant: callers must never hold their own cache mutex when calling UnregisterEvictor(),
    // and EvictCallbackFn implementations must never call UnregisterEvictor().
    virtual EvictorHandle RegisterEvictorHandle(BudgetDomain domain, EvictCallbackFn fn, void* owner_ctx) noexcept = 0;
    virtual void UnregisterEvictor(EvictorHandle handle) noexcept = 0;
    // Optional OS-level pressure trimmer (e.g. Win32 hot virtual-memory slots) invoked on eviction & standby.
    virtual void RegisterPressureTrimmer(PressureTrimFn fn, void* owner_ctx) noexcept = 0;
    // Requests budget; triggers synchronous eviction down to 85% watermark if exceeded.
    virtual bool TryAcquire(BudgetDomain domain, size_t bytes) noexcept = 0;
    virtual void Release(BudgetDomain domain, size_t bytes) noexcept = 0;
    virtual void TrimAllForStandby() noexcept = 0;
    virtual DomainBudget GetStats(BudgetDomain domain) const noexcept = 0;
};

std::unique_ptr<MemoryBudgetGovernor> CreateMemoryBudgetGovernor();

// Platform-injected virtual memory hooks (no <windows.h> in qv_core).
struct VirtualMemOps {
    void* (*reserve_fn)(void* ctx, size_t bytes) = nullptr;
    bool  (*commit_fn)(void* ctx, void* addr, size_t bytes) = nullptr;
    bool  (*decommit_fn)(void* ctx, void* addr, size_t bytes) = nullptr;
    void  (*release_fn)(void* ctx, void* addr, size_t bytes) = nullptr;
    void* ctx = nullptr;
};

// 64-byte aligned bump allocator with 1 MiB commit granularity and hard 64 MiB decommit ceiling.
class ScratchArena {
public:
    static constexpr size_t kDefaultReserveBytes = 512ull * 1024ull * 1024ull;
    static constexpr size_t kDefaultSoftCeilingBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kCommitGranularityBytes = 1ull * 1024ull * 1024ull;

    ScratchArena(VirtualMemOps ops,
                 size_t reserve_bytes = kDefaultReserveBytes,
                 size_t soft_ceiling_bytes = kDefaultSoftCeilingBytes) noexcept;
    ~ScratchArena();

    ScratchArena(const ScratchArena&) = delete;
    ScratchArena& operator=(const ScratchArena&) = delete;

    void* Allocate(size_t bytes, size_t alignment = 64) noexcept;
    // Resets bump offset; unconditionally decommits pages if committed > soft_ceiling or force_decommit.
    void Reset(bool force_decommit = false) noexcept;

    size_t UsedBytes() const noexcept { return offset_bytes_; }
    size_t CommittedBytes() const noexcept { return committed_bytes_; }
    size_t ReservedBytes() const noexcept { return reserved_bytes_; }

private:
    VirtualMemOps ops_{};
    uint8_t*      base_ = nullptr;
    size_t        reserved_bytes_ = 0;
    size_t        committed_bytes_ = 0;
    size_t        offset_bytes_ = 0;
    size_t        soft_ceiling_bytes_ = 0;
};

enum class JobLane : uint8_t {
    InteractiveDecode = 0, // Lane 0: Highest priority
    PrefetchAndMip    = 1, // Lane 1: Serial pump when Lane 0 idle
    ThumbnailAndIo    = 2, // Lane 2: Volume-bucketed + Archive serial + HDD limit
    ComputeAndPlugin  = 3  // Lane 3: SR / OCR / AI / Gamut CS
};

struct JobDesc {
    JobLane  lane = JobLane::InteractiveDecode;
    uint64_t generation_id = 0;
    int32_t  priority = 0;
    bool     requires_disk_io = false;
    bool     is_heavy_format = false;
    bool     is_titan_format = false;
    void     (*run_fn)(void* ctx, const bool* cancel_flag) = nullptr;
    void     (*cleanup_fn)(void* ctx) = nullptr;
    void*    ctx = nullptr;
};

struct JobSchedulerStats {
    uint32_t fast_thread_count = 0;
    uint32_t heavy_thread_count = 0;
    uint32_t fast_queue_depth = 0;
    uint32_t heavy_busy_count = 0;
    uint64_t dropped_stale_jobs = 0;
    uint64_t atomic_cancels = 0;
};

class JobScheduler {
public:
    virtual ~JobScheduler() = default;
    virtual uint64_t BumpGeneration(JobLane lane) noexcept = 0;
    // Always takes ownership of job.ctx and invokes job.cleanup_fn, even when returning false.
    virtual bool Submit(const JobDesc& job) = 0;
    virtual void CancelLane(JobLane lane) noexcept = 0;
    virtual void SetStorageIsSsd(char drive_letter_ascii, bool is_ssd) noexcept = 0;
    virtual bool IsLaneIdle(JobLane lane) const noexcept = 0;
    virtual void WaitAllIdle() noexcept = 0;
    virtual JobSchedulerStats GetStats() const noexcept = 0;
};

std::unique_ptr<JobScheduler> CreateJobScheduler(uint32_t worker_threads = 0);

} // namespace qv::core
