#include "qv_core/memory_governor.h"
#include <algorithm>
#include <array>
#include <mutex>

namespace qv::core {

namespace {

constexpr size_t kMiB = 1024ull * 1024ull;
constexpr size_t kGiB = 1024ull * kMiB;

constexpr size_t AlignUp(size_t value, size_t alignment) noexcept {
    if (alignment <= 1) return value;
    const size_t mask = alignment - 1;
    return (value + mask) & ~mask;
}

class MemoryBudgetGovernorImpl final : public MemoryBudgetGovernor {
public:
    MemoryBudgetGovernorImpl() {
        // Sensible default for a 16 GiB RAM / 2 GiB VRAM host.
        ConfigureForHardware(16ull * kGiB, 2ull * kGiB);
    }

    void ConfigureForHardware(uint64_t total_ram_bytes, uint64_t dedicated_vram_bytes) noexcept override {
        std::lock_guard<std::mutex> lock(mu_);

        // CpuFrameCache: 128 MiB (<=8GB), 256 MiB (16GB), 512 MiB (>=32GB)
        size_t frame_cap = 256ull * kMiB;
        if (total_ram_bytes <= 8ull * kGiB) {
            frame_cap = 128ull * kMiB;
        } else if (total_ram_bytes >= 32ull * kGiB) {
            frame_cap = 512ull * kMiB;
        }

        // GpuVramPool: min(25% dedicated VRAM, 512 MiB), fallback 384 MiB for iGPU/shared
        size_t vram_cap = 384ull * kMiB;
        if (dedicated_vram_bytes >= 512ull * kMiB) {
            const size_t quarter = static_cast<size_t>(dedicated_vram_bytes / 4ull);
            vram_cap = std::min<size_t>(quarter, 512ull * kMiB);
            vram_cap = std::max<size_t>(vram_cap, 128ull * kMiB);
        }

        domains_[static_cast<size_t>(BudgetDomain::CpuFrameCache)].hard_cap_bytes = frame_cap;
        domains_[static_cast<size_t>(BudgetDomain::ScratchArena)].hard_cap_bytes = 64ull * kMiB;
        domains_[static_cast<size_t>(BudgetDomain::CpuThumbCache)].hard_cap_bytes = 192ull * kMiB;
        domains_[static_cast<size_t>(BudgetDomain::CpuTilePool)].hard_cap_bytes = 128ull * kMiB;
        domains_[static_cast<size_t>(BudgetDomain::GpuVramPool)].hard_cap_bytes = vram_cap;
    }

    void UpdateGpuVramBudget(uint64_t dedicated_vram_bytes, uint64_t shared_sys_bytes) noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        // Hybrid/iGPU-safe VRAM pool budget: clamp(max(Dedicated/4, Shared/8), 384 MiB, 1024 MiB).
        const uint64_t ded_q = dedicated_vram_bytes / 4ull;
        const uint64_t shr_e = shared_sys_bytes / 8ull;
        const uint64_t raw = std::max(ded_q, shr_e);
        const size_t clamped = static_cast<size_t>(
            std::clamp<uint64_t>(raw, 384ull * kMiB, 1024ull * kMiB));
        domains_[static_cast<size_t>(BudgetDomain::GpuVramPool)].hard_cap_bytes = clamped;
    }

    void RegisterEvictor(BudgetDomain domain, EvictCallbackFn fn, void* owner_ctx) noexcept override {
        const size_t idx = static_cast<size_t>(domain);
        if (idx >= static_cast<size_t>(BudgetDomain::Count)) return;
        std::lock_guard<std::mutex> lock(mu_);
        evictors_[idx] = EvictorEntry{fn, owner_ctx};
    }

    void RegisterPressureTrimmer(PressureTrimFn fn, void* owner_ctx) noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        trimmer_fn_ = fn;
        trimmer_ctx_ = owner_ctx;
    }

    bool TryAcquire(BudgetDomain domain, size_t bytes) noexcept override {
        const size_t idx = static_cast<size_t>(domain);
        if (idx >= static_cast<size_t>(BudgetDomain::Count)) return false;

        EvictorEntry evictor{};
        PressureTrimFn trimmer_fn = nullptr;
        void* trimmer_ctx = nullptr;
        size_t bytes_to_evict = 0;

        {
            std::lock_guard<std::mutex> lock(mu_);
            DomainBudget& b = domains_[idx];
            if (bytes > b.hard_cap_bytes) {
                return false;
            }
            if (b.current_bytes + bytes <= b.hard_cap_bytes) {
                b.current_bytes += bytes;
                if (b.current_bytes > b.peak_bytes) {
                    b.peak_bytes = b.current_bytes;
                }
                return true;
            }
            // Exceeds hard cap: compute eviction target down to 85% watermark.
            const size_t target_watermark = (b.hard_cap_bytes * 85ull) / 100ull;
            const size_t desired_after_acquire = std::min(target_watermark, b.hard_cap_bytes);
            const size_t max_remaining_before = (desired_after_acquire > bytes)
                                                    ? (desired_after_acquire - bytes)
                                                    : 0;
            if (b.current_bytes > max_remaining_before) {
                bytes_to_evict = b.current_bytes - max_remaining_before;
            }
            evictor = evictors_[idx];
            trimmer_fn = trimmer_fn_;
            trimmer_ctx = trimmer_ctx_;
        }

        // Invoke evictor & OS trimmer outside lock to prevent deadlocks when evictor calls Release().
        if (evictor.fn && bytes_to_evict > 0) {
            const size_t evicted = evictor.fn(evictor.owner_ctx, bytes_to_evict);
            (void)evicted;
        }
        if (trimmer_fn) {
            trimmer_fn(trimmer_ctx);
        }

        std::lock_guard<std::mutex> lock(mu_);
        DomainBudget& b = domains_[idx];
        if (b.current_bytes + bytes <= b.hard_cap_bytes) {
            b.current_bytes += bytes;
            if (b.current_bytes > b.peak_bytes) {
                b.peak_bytes = b.current_bytes;
            }
            return true;
        }
        return false;
    }

    void Release(BudgetDomain domain, size_t bytes) noexcept override {
        const size_t idx = static_cast<size_t>(domain);
        if (idx >= static_cast<size_t>(BudgetDomain::Count)) return;
        std::lock_guard<std::mutex> lock(mu_);
        DomainBudget& b = domains_[idx];
        b.current_bytes = (bytes >= b.current_bytes) ? 0 : (b.current_bytes - bytes);
    }

    void TrimAllForStandby() noexcept override {
        std::array<EvictorEntry, static_cast<size_t>(BudgetDomain::Count)> snapshot_evictors{};
        std::array<size_t, static_cast<size_t>(BudgetDomain::Count)> snapshot_bytes{};
        PressureTrimFn trimmer_fn = nullptr;
        void* trimmer_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            snapshot_evictors = evictors_;
            for (size_t i = 0; i < snapshot_bytes.size(); ++i) {
                snapshot_bytes[i] = domains_[i].current_bytes;
            }
            trimmer_fn = trimmer_fn_;
            trimmer_ctx = trimmer_ctx_;
        }
        for (size_t i = 0; i < snapshot_evictors.size(); ++i) {
            if (snapshot_evictors[i].fn && snapshot_bytes[i] > 0) {
                snapshot_evictors[i].fn(snapshot_evictors[i].owner_ctx, snapshot_bytes[i]);
            }
        }
        if (trimmer_fn) {
            trimmer_fn(trimmer_ctx);
        }
    }

    DomainBudget GetStats(BudgetDomain domain) const noexcept override {
        const size_t idx = static_cast<size_t>(domain);
        if (idx >= static_cast<size_t>(BudgetDomain::Count)) return {};
        std::lock_guard<std::mutex> lock(mu_);
        return domains_[idx];
    }

private:
    struct EvictorEntry {
        EvictCallbackFn fn = nullptr;
        void*           owner_ctx = nullptr;
    };

    mutable std::mutex                                              mu_;
    std::array<DomainBudget, static_cast<size_t>(BudgetDomain::Count)> domains_{};
    std::array<EvictorEntry, static_cast<size_t>(BudgetDomain::Count)> evictors_{};
    PressureTrimFn                                                  trimmer_fn_ = nullptr;
    void*                                                           trimmer_ctx_ = nullptr;
};

} // namespace

std::unique_ptr<MemoryBudgetGovernor> CreateMemoryBudgetGovernor() {
    return std::make_unique<MemoryBudgetGovernorImpl>();
}

ScratchArena::ScratchArena(VirtualMemOps ops, size_t reserve_bytes, size_t soft_ceiling_bytes) noexcept
    : ops_(ops),
      soft_ceiling_bytes_(soft_ceiling_bytes) {
    if (ops_.reserve_fn && reserve_bytes > 0) {
        const size_t aligned_reserve = AlignUp(reserve_bytes, kCommitGranularityBytes);
        void* ptr = ops_.reserve_fn(ops_.ctx, aligned_reserve);
        if (ptr) {
            base_ = static_cast<uint8_t*>(ptr);
            reserved_bytes_ = aligned_reserve;
        }
    }
}

ScratchArena::~ScratchArena() {
    if (base_ && ops_.release_fn) {
        ops_.release_fn(ops_.ctx, base_, reserved_bytes_);
    }
    base_ = nullptr;
    reserved_bytes_ = 0;
    committed_bytes_ = 0;
    offset_bytes_ = 0;
}

void* ScratchArena::Allocate(size_t bytes, size_t alignment) noexcept {
    if (!base_ || bytes == 0) {
        return nullptr;
    }
    const size_t effective_align = (alignment < 8) ? 8 : alignment;
    const uintptr_t base_addr = reinterpret_cast<uintptr_t>(base_);
    const uintptr_t cur_addr = base_addr + offset_bytes_;
    const uintptr_t aligned_addr = AlignUp(cur_addr, effective_align);
    const size_t aligned_offset = static_cast<size_t>(aligned_addr - base_addr);
    if (aligned_offset > reserved_bytes_ || bytes > reserved_bytes_ - aligned_offset) {
        return nullptr;
    }
    const size_t new_end = aligned_offset + bytes;
    if (new_end > committed_bytes_) {
        if (!ops_.commit_fn) {
            return nullptr;
        }
        const size_t target_commit = std::min(
            AlignUp(new_end, kCommitGranularityBytes),
            reserved_bytes_);
        const size_t delta = target_commit - committed_bytes_;
        if (!ops_.commit_fn(ops_.ctx, base_ + committed_bytes_, delta)) {
            return nullptr;
        }
        committed_bytes_ = target_commit;
    }
    offset_bytes_ = new_end;
    return base_ + aligned_offset;
}

void ScratchArena::Reset(bool force_decommit) noexcept {
    offset_bytes_ = 0;
    if (!base_ || !ops_.decommit_fn || committed_bytes_ == 0) {
        return;
    }
    if (force_decommit || committed_bytes_ > soft_ceiling_bytes_) {
        if (ops_.decommit_fn(ops_.ctx, base_, committed_bytes_)) {
            committed_bytes_ = 0;
        }
    }
}

} // namespace qv::core
