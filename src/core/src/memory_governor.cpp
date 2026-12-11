#include "qv_core/memory_governor.h"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <vector>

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
        std::unique_lock<std::mutex> lock(mu_);
        if (fn == nullptr) {
            DrainAndRemoveLegacyLocked(lock, idx, owner_ctx);
            return;
        }
        DrainAndRemoveLegacyLocked(lock, idx, nullptr);
        const EvictorHandle id = next_handle_id_++;
        evictors_[idx].push_back(EvictorSlot{id, fn, owner_ctx, 0u, false, true});
    }

    EvictorHandle RegisterEvictorHandle(BudgetDomain domain, EvictCallbackFn fn, void* owner_ctx) noexcept override {
        const size_t idx = static_cast<size_t>(domain);
        if (idx >= static_cast<size_t>(BudgetDomain::Count) || fn == nullptr) {
            return kInvalidEvictorHandle;
        }
        std::lock_guard<std::mutex> lock(mu_);
        const EvictorHandle id = next_handle_id_++;
        evictors_[idx].push_back(EvictorSlot{id, fn, owner_ctx, 0u, false, false});
        return id;
    }

    void UnregisterEvictor(EvictorHandle handle) noexcept override {
        if (handle == kInvalidEvictorHandle) return;
        std::unique_lock<std::mutex> lock(mu_);
        size_t domain_idx = static_cast<size_t>(BudgetDomain::Count);
        for (size_t d = 0; d < evictors_.size(); ++d) {
            if (FindSlotLocked(d, handle) != nullptr) {
                domain_idx = d;
                break;
            }
        }
        if (domain_idx >= evictors_.size()) return;
        DrainAndEraseHandleLocked(lock, domain_idx, handle);
    }

    void RegisterPressureTrimmer(PressureTrimFn fn, void* owner_ctx) noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        trimmer_fn_ = fn;
        trimmer_ctx_ = owner_ctx;
    }

    bool TryAcquire(BudgetDomain domain, size_t bytes) noexcept override {
        const size_t idx = static_cast<size_t>(domain);
        if (idx >= static_cast<size_t>(BudgetDomain::Count)) return false;

        std::unique_lock<std::mutex> lock(mu_);
        {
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
        }

        const PressureTrimFn trimmer_fn = trimmer_fn_;
        void* const trimmer_ctx = trimmer_ctx_;

        // Exceeds hard cap: invoke registered evictors in round-robin order outside mu_
        // until the 85% target watermark is satisfied or all evictors return zero bytes.
        size_t consecutive_zero = 0;
        size_t iterations = 0;
        for (;;) {
            const DomainBudget& b = domains_[idx];
            const size_t target_watermark = (b.hard_cap_bytes * 85ull) / 100ull;
            const size_t desired_after_acquire = std::min(target_watermark, b.hard_cap_bytes);
            const size_t max_remaining_before = (desired_after_acquire > bytes)
                                                    ? (desired_after_acquire - bytes)
                                                    : 0;
            if (b.current_bytes <= max_remaining_before) {
                break;
            }
            const size_t bytes_to_evict = b.current_bytes - max_remaining_before;

            auto& slots = evictors_[idx];
            const size_t count = slots.size();
            size_t eligible_count = 0;
            for (const auto& s : slots) {
                if (!s.removing && s.fn != nullptr) {
                    ++eligible_count;
                }
            }
            if (eligible_count == 0 || consecutive_zero >= eligible_count) {
                break;
            }
            const size_t max_iterations = std::max<size_t>(64u, eligible_count * 4u);
            if (iterations >= max_iterations) {
                break;
            }

            const size_t start = rr_cursor_[idx] % count;
            EvictorSlot* chosen = nullptr;
            size_t chosen_idx = 0;
            for (size_t offset = 0; offset < count; ++offset) {
                const size_t pos = (start + offset) % count;
                if (!slots[pos].removing && slots[pos].fn != nullptr) {
                    chosen = &slots[pos];
                    chosen_idx = pos;
                    break;
                }
            }
            if (!chosen) {
                break;
            }

            rr_cursor_[idx] = (chosen_idx + 1u) % count;
            chosen->active_calls += 1u;
            const EvictorHandle chosen_id = chosen->id;
            const EvictCallbackFn chosen_fn = chosen->fn;
            void* const chosen_ctx = chosen->owner_ctx;

            // Invoke evictor outside mu_ to prevent deadlocks when evictor calls Release().
            lock.unlock();
            const size_t evicted = chosen_fn(chosen_ctx, bytes_to_evict);
            lock.lock();

            // Re-locate slot by stable handle ID after re-acquiring mu_.
            DecrementActiveCallLocked(idx, chosen_id);
            ++iterations;
            if (evicted == 0) {
                ++consecutive_zero;
            } else {
                consecutive_zero = 0;
            }
        }

        if (trimmer_fn) {
            lock.unlock();
            trimmer_fn(trimmer_ctx);
            lock.lock();
        }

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
        struct SnapshotCall {
            size_t          domain_idx = 0;
            EvictorHandle   id = kInvalidEvictorHandle;
            EvictCallbackFn fn = nullptr;
            void*           owner_ctx = nullptr;
            size_t          bytes_to_trim = 0;
        };

        std::vector<SnapshotCall> calls;
        PressureTrimFn trimmer_fn = nullptr;
        void* trimmer_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (size_t d = 0; d < evictors_.size(); ++d) {
                const size_t cur_bytes = domains_[d].current_bytes;
                if (cur_bytes == 0) continue;
                for (auto& slot : evictors_[d]) {
                    if (!slot.removing && slot.fn != nullptr) {
                        slot.active_calls += 1u;
                        calls.push_back(SnapshotCall{d, slot.id, slot.fn, slot.owner_ctx, cur_bytes});
                    }
                }
            }
            trimmer_fn = trimmer_fn_;
            trimmer_ctx = trimmer_ctx_;
        }

        for (const auto& c : calls) {
            c.fn(c.owner_ctx, c.bytes_to_trim);
            std::lock_guard<std::mutex> lock(mu_);
            DecrementActiveCallLocked(c.domain_idx, c.id);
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
    struct EvictorSlot {
        EvictorHandle   id = kInvalidEvictorHandle;
        EvictCallbackFn fn = nullptr;
        void*           owner_ctx = nullptr;
        uint32_t        active_calls = 0;
        bool            removing = false;
        bool            is_legacy = false;
    };

    EvictorSlot* FindSlotLocked(size_t domain_idx, EvictorHandle handle) noexcept {
        for (auto& slot : evictors_[domain_idx]) {
            if (slot.id == handle) {
                return &slot;
            }
        }
        return nullptr;
    }

    void DecrementActiveCallLocked(size_t domain_idx, EvictorHandle handle) noexcept {
        if (EvictorSlot* slot = FindSlotLocked(domain_idx, handle)) {
            if (slot->active_calls > 0u) {
                --slot->active_calls;
            }
            if (slot->active_calls == 0u && slot->removing) {
                drain_cv_.notify_all();
            }
        }
    }

    void DrainAndEraseHandleLocked(std::unique_lock<std::mutex>& lock,
                                   size_t domain_idx,
                                   EvictorHandle handle) noexcept {
        EvictorSlot* slot = FindSlotLocked(domain_idx, handle);
        if (!slot) return;
        slot->removing = true;
        drain_cv_.wait(lock, [&]() {
            EvictorSlot* cur = FindSlotLocked(domain_idx, handle);
            return cur == nullptr || cur->active_calls == 0u;
        });
        auto& slots = evictors_[domain_idx];
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].id == handle) {
                slots.erase(slots.begin() + static_cast<ptrdiff_t>(i));
                if (rr_cursor_[domain_idx] > i) {
                    --rr_cursor_[domain_idx];
                } else if (rr_cursor_[domain_idx] >= slots.size()) {
                    rr_cursor_[domain_idx] = 0;
                }
                break;
            }
        }
    }

    void DrainAndRemoveLegacyLocked(std::unique_lock<std::mutex>& lock,
                                    size_t domain_idx,
                                    void* owner_ctx) noexcept {
        std::vector<EvictorHandle> targets;
        for (auto& slot : evictors_[domain_idx]) {
            if (slot.is_legacy && (owner_ctx == nullptr || slot.owner_ctx == owner_ctx)) {
                slot.removing = true;
                targets.push_back(slot.id);
            }
        }
        for (EvictorHandle h : targets) {
            DrainAndEraseHandleLocked(lock, domain_idx, h);
        }
    }

    mutable std::mutex                                                             mu_;
    std::condition_variable                                                        drain_cv_;
    EvictorHandle                                                                  next_handle_id_ = 1u;
    std::array<DomainBudget, static_cast<size_t>(BudgetDomain::Count)>             domains_{};
    std::array<std::vector<EvictorSlot>, static_cast<size_t>(BudgetDomain::Count)> evictors_{};
    std::array<size_t, static_cast<size_t>(BudgetDomain::Count)>                   rr_cursor_{};
    PressureTrimFn                                                                 trimmer_fn_ = nullptr;
    void*                                                                          trimmer_ctx_ = nullptr;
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
