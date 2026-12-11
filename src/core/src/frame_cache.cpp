#include "qv_core/frame_cache.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace qv::core {

namespace {

class CpuFrameCacheImpl final : public CpuFrameCache {
public:
    explicit CpuFrameCacheImpl(MemoryBudgetGovernor* governor)
        : governor_(governor) {
        if (governor_) {
            evictor_handle_ = governor_->RegisterEvictorHandle(
                BudgetDomain::CpuFrameCache, &EvictThunk, this);
        }
    }

    ~CpuFrameCacheImpl() override {
        if (governor_ && evictor_handle_ != kInvalidEvictorHandle) {
            governor_->UnregisterEvictor(evictor_handle_);
            evictor_handle_ = kInvalidEvictorHandle;
        }
        Clear();
    }

    void SetVolatileRangeGuard(const void* arena_base, size_t arena_size) noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        volatile_base_ = reinterpret_cast<uintptr_t>(arena_base);
        volatile_size_ = arena_size;
    }

    void SetCurrentIndex(int64_t current_index) noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        current_index_ = current_index;
    }

    int64_t CurrentIndex() const noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        return current_index_;
    }

    bool Insert(int64_t nav_index, uint64_t key_hash, PixelFrame&& frame) noexcept override {
        // Ownership invariant: must be valid, have a real deallocator, and non-zero byte accounting.
        if (!frame.IsValid() || frame.free_fn == nullptr || frame.total_cpu_bytes == 0) {
            return false;
        }

        // Volatile ScratchArena guard: reject any plane pointing into volatile arena memory.
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (IsInVolatileRangeLocked(frame)) {
                return false;
            }
        }

        const size_t new_bytes = frame.total_cpu_bytes;

        // CRITICAL: Never hold mu_ while calling MemoryBudgetGovernor::TryAcquire(),
        // because TryAcquire() synchronously invokes EvictThunk() on this cache!
        if (governor_) {
            if (!governor_->TryAcquire(BudgetDomain::CpuFrameCache, new_bytes)) {
                return false;
            }
        }

        auto frame_ptr = std::make_shared<PixelFrame>(std::move(frame));

        // Insert under lock; if replacing an existing entry with the same key, release old outside lock.
        std::shared_ptr<PixelFrame> replaced_frame;
        size_t replaced_bytes = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            const uint64_t stamp = ++access_seq_;
            for (auto& e : entries_) {
                if (e.key_hash == key_hash) {
                    replaced_bytes = e.bytes;
                    replaced_frame = std::move(e.frame);
                    e.nav_index = nav_index;
                    e.bytes = new_bytes;
                    e.last_access = stamp;
                    e.frame = std::move(frame_ptr);
                    total_bytes_ = total_bytes_ - replaced_bytes + new_bytes;
                    break;
                }
            }
            if (replaced_bytes == 0) {
                Entry entry{};
                entry.nav_index = nav_index;
                entry.key_hash = key_hash;
                entry.bytes = new_bytes;
                entry.last_access = stamp;
                entry.frame = std::move(frame_ptr);
                entries_.push_back(std::move(entry));
                total_bytes_ += new_bytes;
            }
        }

        // Release replaced handle and return its budget outside lock.
        if (replaced_bytes > 0) {
            replaced_frame.reset();
            if (governor_) {
                governor_->Release(BudgetDomain::CpuFrameCache, replaced_bytes);
            }
        }
        return true;
    }

    std::shared_ptr<const PixelFrame> Find(uint64_t key_hash) noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& e : entries_) {
            if (e.key_hash == key_hash) {
                e.last_access = ++access_seq_;
                return e.frame;
            }
        }
        return {};
    }

    bool Contains(uint64_t key_hash) const noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& e : entries_) {
            if (e.key_hash == key_hash) return true;
        }
        return false;
    }

    bool Remove(uint64_t key_hash) noexcept override {
        std::shared_ptr<PixelFrame> removed_frame;
        size_t removed_bytes = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (size_t i = 0; i < entries_.size(); ++i) {
                if (entries_[i].key_hash == key_hash) {
                    removed_bytes = entries_[i].bytes;
                    removed_frame = std::move(entries_[i].frame);
                    entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
                    total_bytes_ = (removed_bytes >= total_bytes_) ? 0 : (total_bytes_ - removed_bytes);
                    break;
                }
            }
        }
        if (removed_bytes > 0) {
            removed_frame.reset();
            if (governor_) {
                governor_->Release(BudgetDomain::CpuFrameCache, removed_bytes);
            }
            return true;
        }
        return false;
    }

    size_t EvictFarFrom(int64_t current_index, int64_t max_distance) noexcept override {
        const int64_t safe_dist = std::max<int64_t>(max_distance, 1);
        std::vector<std::shared_ptr<PixelFrame>> to_free;
        size_t freed_bytes = 0;

        {
            std::lock_guard<std::mutex> lock(mu_);
            current_index_ = current_index;
            size_t write_idx = 0;
            for (size_t i = 0; i < entries_.size(); ++i) {
                const int64_t dist = std::llabs(entries_[i].nav_index - current_index_);
                if (dist > safe_dist) {
                    freed_bytes += entries_[i].bytes;
                    to_free.push_back(std::move(entries_[i].frame));
                } else {
                    if (write_idx != i) {
                        entries_[write_idx] = std::move(entries_[i]);
                    }
                    ++write_idx;
                }
            }
            entries_.resize(write_idx);
            total_bytes_ = (freed_bytes >= total_bytes_) ? 0 : (total_bytes_ - freed_bytes);
        }

        to_free.clear();
        if (freed_bytes > 0 && governor_) {
            governor_->Release(BudgetDomain::CpuFrameCache, freed_bytes);
        }
        return freed_bytes;
    }

    void Clear() noexcept override {
        std::vector<std::shared_ptr<PixelFrame>> to_free;
        size_t freed_bytes = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            freed_bytes = total_bytes_;
            to_free.reserve(entries_.size());
            for (auto& e : entries_) {
                to_free.push_back(std::move(e.frame));
            }
            entries_.clear();
            total_bytes_ = 0;
        }
        to_free.clear();
        if (freed_bytes > 0 && governor_) {
            governor_->Release(BudgetDomain::CpuFrameCache, freed_bytes);
        }
    }

    size_t EntryCount() const noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        return entries_.size();
    }

    size_t CurrentBytes() const noexcept override {
        std::lock_guard<std::mutex> lock(mu_);
        return total_bytes_;
    }

private:
    struct Entry {
        int64_t                     nav_index = 0;
        uint64_t                    key_hash = 0;
        size_t                      bytes = 0;
        uint64_t                    last_access = 0;
        std::shared_ptr<PixelFrame> frame;
    };

    bool IsInVolatileRangeLocked(const PixelFrame& frame) const noexcept {
        if (volatile_base_ == 0 || volatile_size_ == 0) return false;
        const uintptr_t end = volatile_base_ + volatile_size_;
        for (int i = 0; i < 3; ++i) {
            if (!frame.planes[i].ptr) continue;
            const uintptr_t addr = reinterpret_cast<uintptr_t>(frame.planes[i].ptr);
            if (addr >= volatile_base_ && addr < end) {
                return true;
            }
        }
        return false;
    }

    static size_t EvictThunk(void* ctx, size_t bytes_needed) {
        return static_cast<CpuFrameCacheImpl*>(ctx)->EvictForBudget(bytes_needed);
    }

    size_t EvictForBudget(size_t bytes_needed) noexcept {
        if (bytes_needed == 0) return 0;

        std::vector<std::shared_ptr<PixelFrame>> to_free;
        size_t freed_bytes = 0;

        {
            std::lock_guard<std::mutex> lock(mu_);
            // Evict oldest unprotected entries (|nav_index - current_index_| > 1) first.
            while (freed_bytes < bytes_needed) {
                size_t victim = entries_.size();
                uint64_t oldest_access = UINT64_MAX;
                for (size_t i = 0; i < entries_.size(); ++i) {
                    const int64_t dist = std::llabs(entries_[i].nav_index - current_index_);
                    if (dist <= 1) continue; // Strict +/- 1 protection zone
                    if (entries_[i].last_access < oldest_access) {
                        oldest_access = entries_[i].last_access;
                        victim = i;
                    }
                }
                if (victim == entries_.size()) {
                    break; // Only protected entries remain
                }
                freed_bytes += entries_[victim].bytes;
                to_free.push_back(std::move(entries_[victim].frame));
                entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(victim));
            }
            total_bytes_ = (freed_bytes >= total_bytes_) ? 0 : (total_bytes_ - freed_bytes);
        }

        // Release shared handles and return budget outside lock.
        to_free.clear();
        if (freed_bytes > 0 && governor_) {
            governor_->Release(BudgetDomain::CpuFrameCache, freed_bytes);
        }
        return freed_bytes;
    }

    MemoryBudgetGovernor* governor_ = nullptr;
    EvictorHandle         evictor_handle_ = kInvalidEvictorHandle;
    mutable std::mutex    mu_;
    std::vector<Entry>    entries_;
    size_t                total_bytes_ = 0;
    int64_t               current_index_ = 0;
    uint64_t              access_seq_ = 0;
    uintptr_t             volatile_base_ = 0;
    size_t                volatile_size_ = 0;
};

} // namespace

std::unique_ptr<CpuFrameCache> CreateCpuFrameCache(MemoryBudgetGovernor* governor) {
    return std::make_unique<CpuFrameCacheImpl>(governor);
}

} // namespace qv::core
