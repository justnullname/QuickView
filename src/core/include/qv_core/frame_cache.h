#pragma once
#include "qv_core/memory_governor.h"
#include "qv_core/pixel_frame.h"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace qv::core {

// Compact CPU PixelFrame LRU cache governed by MemoryBudgetGovernor (BudgetDomain::CpuFrameCache).
// Enforces:
//   - Hard cap via MemoryBudgetGovernor with synchronous eviction down to 85% watermark.
//   - Strict protection zone for |entry.nav_index - current_index| <= 1.
//   - Ownership gate: rejects PixelFrames without free_fn or backed by volatile ScratchArena memory.
class CpuFrameCache {
public:
    virtual ~CpuFrameCache() = default;

    // Optional volatile arena address range; any PixelFrame pointing into [base, base+size) is rejected.
    virtual void SetVolatileRangeGuard(const void* arena_base, size_t arena_size) noexcept = 0;

    virtual void SetCurrentIndex(int64_t current_index) noexcept = 0;
    virtual int64_t CurrentIndex() const noexcept = 0;

    // Inserts frame into cache. Returns false if rejected (invalid, unowned, volatile, or over cap).
    // IMPORTANT: Never holds internal mutex while calling MemoryBudgetGovernor::TryAcquire().
    virtual bool Insert(int64_t nav_index, uint64_t key_hash, PixelFrame&& frame) noexcept = 0;

    // Finds cached entry and updates its LRU recency. Returns empty shared_ptr on miss.
    // Returned shared handle keeps the PixelFrame alive across concurrent cache mutations/evictions.
    virtual std::shared_ptr<const PixelFrame> Find(uint64_t key_hash) noexcept = 0;

    virtual bool Contains(uint64_t key_hash) const noexcept = 0;
    virtual bool Remove(uint64_t key_hash) noexcept = 0;

    // Evicts entries with |nav_index - current_index| > max_distance (always preserves +/-1).
    virtual size_t EvictFarFrom(int64_t current_index, int64_t max_distance) noexcept = 0;

    virtual void Clear() noexcept = 0;
    virtual size_t EntryCount() const noexcept = 0;
    virtual size_t CurrentBytes() const noexcept = 0;
};

std::unique_ptr<CpuFrameCache> CreateCpuFrameCache(MemoryBudgetGovernor* governor);

} // namespace qv::core
