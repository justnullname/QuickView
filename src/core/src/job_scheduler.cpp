#include "qv_core/memory_governor.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace qv::core {

namespace {

constexpr size_t kLaneCount = 4;

struct QueuedJob {
    JobDesc  job{};
    uint64_t seq = 0;
};

struct QueuedJobLess {
    bool operator()(const QueuedJob& a, const QueuedJob& b) const noexcept {
        if (a.job.priority != b.job.priority) {
            return a.job.priority < b.job.priority;
        }
        return a.seq > b.seq;
    }
};

// 1 + N lane-isolated JobScheduler:
// - 1 dedicated Fast interactive thread: executes standard InteractiveDecode jobs exclusively,
//   guaranteeing < 50 ms responsiveness even when Heavy/WIC/Titan jobs block all Heavy threads.
// - N Heavy pool threads (clamp(hw_cores - 1, 2, 8)): execute heavy/WIC/Titan interactive jobs,
//   PrefetchAndMip, ThumbnailAndIo, and ComputeAndPlugin.
class JobSchedulerImpl final : public JobScheduler {
public:
    explicit JobSchedulerImpl(uint32_t heavy_threads) {
        if (heavy_threads == 0) {
            const uint32_t hw = std::thread::hardware_concurrency();
            heavy_threads = std::clamp<uint32_t>(hw > 1u ? (hw - 1u) : 2u, 2u, 8u);
        } else {
            heavy_threads = std::clamp<uint32_t>(heavy_threads, 1u, 8u);
        }
        heavy_thread_count_ = heavy_threads;

        for (size_t i = 0; i < kLaneCount; ++i) {
            lane_gen_[i].store(1, std::memory_order_relaxed);
            lane_inflight_[i].store(0, std::memory_order_relaxed);
        }
        for (auto& flag : drive_is_ssd_) {
            flag.store(true, std::memory_order_relaxed);
        }

        fast_worker_ = std::thread([this]() { FastWorkerLoop(); });
        heavy_workers_.reserve(heavy_threads);
        for (uint32_t i = 0; i < heavy_threads; ++i) {
            heavy_workers_.emplace_back([this]() { HeavyWorkerLoop(); });
        }
    }

    ~JobSchedulerImpl() override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopping_ = true;
            for (size_t i = 0; i < kLaneCount; ++i) {
                lane_gen_[i].fetch_add(1, std::memory_order_release);
                for (bool* tok : active_cancels_[i]) {
                    if (tok && !std::atomic_ref<bool>(*tok).exchange(true, std::memory_order_acq_rel)) {
                        atomic_cancels_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
        fast_cv_.notify_all();
        heavy_cv_.notify_all();
        if (fast_worker_.joinable()) fast_worker_.join();
        for (auto& t : heavy_workers_) {
            if (t.joinable()) t.join();
        }
        std::deque<QueuedJob> drained_fast;
        std::array<std::deque<QueuedJob>, 2> drained_fifo;
        std::array<std::vector<QueuedJob>, 2> drained_heaps;
        bool notify_idle = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            drained_fast.swap(fast_queue_);
            for (size_t i = 0; i < 2; ++i) {
                drained_fifo[i].swap(fifo_queues_[i]);
                drained_heaps[i].swap(priority_heaps_[i]);
            }
            notify_idle = (idle_waiters_ > 0 && IsAllIdleLocked());
        }
        for (const auto& qj : drained_fast) {
            CleanupJob(qj.job);
        }
        for (const auto& dq : drained_fifo) {
            for (const auto& qj : dq) {
                CleanupJob(qj.job);
            }
        }
        for (const auto& heap : drained_heaps) {
            for (const auto& qj : heap) {
                CleanupJob(qj.job);
            }
        }
        if (notify_idle) {
            idle_cv_.notify_all();
        }
    }

    uint64_t BumpGeneration(JobLane lane) noexcept override {
        const size_t idx = static_cast<size_t>(lane);
        if (idx >= kLaneCount) return 0;
        uint64_t next = 0;
        std::deque<QueuedJob> drained_fast;
        std::deque<QueuedJob> drained_fifo;
        std::vector<QueuedJob> drained_heap;
        bool notify_heavy = false;
        bool notify_idle = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            next = lane_gen_[idx].fetch_add(1, std::memory_order_acq_rel) + 1;
            for (bool* tok : active_cancels_[idx]) {
                if (tok && !std::atomic_ref<bool>(*tok).exchange(true, std::memory_order_acq_rel)) {
                    atomic_cancels_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (idx == 0) {
                drained_fast.swap(fast_queue_);
            }
            if (idx < 2) {
                drained_fifo.swap(fifo_queues_[idx]);
            } else {
                drained_heap.swap(priority_heaps_[idx - 2]);
            }
            if (idx == 0 && IsPrefetchUnblockedLocked()) {
                notify_heavy = true;
            }
            if (idle_waiters_ > 0 && IsAllIdleLocked()) {
                notify_idle = true;
            }
        }
        const uint64_t dropped_count = static_cast<uint64_t>(
            drained_fast.size() + drained_fifo.size() + drained_heap.size());
        if (dropped_count > 0) {
            dropped_stale_jobs_.fetch_add(dropped_count, std::memory_order_relaxed);
            for (const auto& qj : drained_fast) {
                CleanupJob(qj.job);
            }
            for (const auto& qj : drained_fifo) {
                CleanupJob(qj.job);
            }
            for (const auto& qj : drained_heap) {
                CleanupJob(qj.job);
            }
        }
        if (notify_heavy) {
            heavy_cv_.notify_one();
        }
        if (notify_idle && dropped_count > 0) {
            idle_cv_.notify_all();
        }
        return next;
    }

    bool Submit(const JobDesc& job) override {
        const size_t idx = static_cast<size_t>(job.lane);
        if (idx >= kLaneCount || !job.run_fn) {
            CleanupJob(job);
            return false;
        }
        const bool route_fast = (job.lane == JobLane::InteractiveDecode) &&
                                !job.is_heavy_format && !job.is_titan_format;
        std::deque<QueuedJob> drained_fast;
        std::deque<QueuedJob> drained_heavy0;
        bool dropped_submitted = false;
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_) {
                dropped_submitted = true;
            } else {
                const uint64_t cur_gen = lane_gen_[idx].load(std::memory_order_acquire);
                if (job.generation_id != 0 && job.generation_id < cur_gen) {
                    dropped_submitted = true;
                } else {
                    if (job.lane == JobLane::InteractiveDecode) {
                        // Latest-generation wins on InteractiveDecode: discard older queued fast & heavy slots.
                        drained_fast.swap(fast_queue_);
                        drained_heavy0.swap(fifo_queues_[0]);
                    }
                    if (route_fast) {
                        fast_queue_.push_back(QueuedJob{job, ++seq_counter_});
                    } else if (idx < 2) {
                        fifo_queues_[idx].push_back(QueuedJob{job, ++seq_counter_});
                    } else {
                        auto& heap = priority_heaps_[idx - 2];
                        heap.push_back(QueuedJob{job, ++seq_counter_});
                        std::push_heap(heap.begin(), heap.end(), QueuedJobLess{});
                    }
                    accepted = true;
                }
            }
        }
        const uint64_t dropped_count = static_cast<uint64_t>(
            (dropped_submitted ? 1u : 0u) + drained_fast.size() + drained_heavy0.size());
        if (dropped_count > 0) {
            dropped_stale_jobs_.fetch_add(dropped_count, std::memory_order_relaxed);
            if (dropped_submitted) {
                CleanupJob(job);
            }
            for (const auto& qj : drained_fast) {
                CleanupJob(qj.job);
            }
            for (const auto& qj : drained_heavy0) {
                CleanupJob(qj.job);
            }
        }
        if (accepted) {
            if (route_fast) {
                fast_cv_.notify_one();
            } else {
                heavy_cv_.notify_one();
            }
            return true;
        }
        return false;
    }

    void CancelLane(JobLane lane) noexcept override {
        (void)BumpGeneration(lane);
    }

    void SetStorageIsSsd(char drive_letter_ascii, bool is_ssd) noexcept override {
        if (drive_letter_ascii >= 'a' && drive_letter_ascii <= 'z') {
            drive_letter_ascii = static_cast<char>(drive_letter_ascii - 'a' + 'A');
        }
        if (drive_letter_ascii >= 'A' && drive_letter_ascii <= 'Z') {
            drive_is_ssd_[static_cast<size_t>(drive_letter_ascii - 'A')].store(
                is_ssd, std::memory_order_relaxed);
        }
    }

    bool IsLaneIdle(JobLane lane) const noexcept override {
        const size_t idx = static_cast<size_t>(lane);
        if (idx >= kLaneCount) return true;
        std::lock_guard<std::mutex> lock(mu_);
        const bool fast_empty = (idx != 0) || fast_queue_.empty();
        const bool lane_empty = (idx < 2) ? fifo_queues_[idx].empty()
                                          : priority_heaps_[idx - 2].empty();
        return fast_empty && lane_empty &&
               lane_inflight_[idx].load(std::memory_order_acquire) == 0;
    }

    void WaitAllIdle() noexcept override {
        std::unique_lock<std::mutex> lock(mu_);
        if (IsAllIdleLocked()) return;
        ++idle_waiters_;
        idle_cv_.wait(lock, [this]() { return IsAllIdleLocked(); });
        --idle_waiters_;
    }

    JobSchedulerStats GetStats() const noexcept override {
        JobSchedulerStats s{};
        s.fast_thread_count = 1u;
        s.heavy_thread_count = heavy_thread_count_;
        {
            std::lock_guard<std::mutex> lock(mu_);
            s.fast_queue_depth = static_cast<uint32_t>(fast_queue_.size());
        }
        uint32_t busy = 0u;
        for (size_t i = 0; i < kLaneCount; ++i) {
            busy += lane_inflight_[i].load(std::memory_order_relaxed);
        }
        s.heavy_busy_count = busy;
        s.dropped_stale_jobs = dropped_stale_jobs_.load(std::memory_order_relaxed);
        s.atomic_cancels = atomic_cancels_.load(std::memory_order_relaxed);
        return s;
    }

private:
    static void CleanupJob(const JobDesc& job) noexcept {
        if (job.cleanup_fn) {
            job.cleanup_fn(job.ctx);
        }
    }

    bool IsAllIdleLocked() const noexcept {
        if (!fast_queue_.empty()) return false;
        if (!fifo_queues_[0].empty() || !fifo_queues_[1].empty()) return false;
        if (!priority_heaps_[0].empty() || !priority_heaps_[1].empty()) return false;
        for (size_t i = 0; i < kLaneCount; ++i) {
            if (lane_inflight_[i].load(std::memory_order_acquire) > 0) {
                return false;
            }
        }
        return true;
    }

    bool IsPrefetchUnblockedLocked() const noexcept {
        return fast_queue_.empty() &&
               (lane_inflight_[0].load(std::memory_order_acquire) == 0) &&
               !fifo_queues_[1].empty() &&
               (lane_inflight_[1].load(std::memory_order_acquire) == 0);
    }

    bool HasHeavyRunnableJobLocked() const noexcept {
        if (!fifo_queues_[0].empty()) return true;
        if (IsPrefetchUnblockedLocked()) return true;
        if (!priority_heaps_[0].empty() || !priority_heaps_[1].empty()) return true;
        return false;
    }

    bool PopNextHeavyJobLocked(JobDesc& out_job) noexcept {
        // Priority 0: Heavy/WIC/Titan InteractiveDecode
        if (!fifo_queues_[0].empty()) {
            out_job = fifo_queues_[0].front().job;
            fifo_queues_[0].pop_front();
            lane_inflight_[0].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        // Priority 1: PrefetchAndMip (strictly serial & only when Lane 0 is completely idle)
        if (IsPrefetchUnblockedLocked()) {
            out_job = fifo_queues_[1].front().job;
            fifo_queues_[1].pop_front();
            lane_inflight_[1].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        // Priority 2: ThumbnailAndIo (highest priority score first, FIFO tie-break)
        if (!priority_heaps_[0].empty()) {
            auto& heap = priority_heaps_[0];
            std::pop_heap(heap.begin(), heap.end(), QueuedJobLess{});
            out_job = heap.back().job;
            heap.pop_back();
            lane_inflight_[2].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        // Priority 3: ComputeAndPlugin (Titan tiles / SR / OCR / Gamut CS, highest priority first, FIFO tie-break)
        if (!priority_heaps_[1].empty()) {
            auto& heap = priority_heaps_[1];
            std::pop_heap(heap.begin(), heap.end(), QueuedJobLess{});
            out_job = heap.back().job;
            heap.pop_back();
            lane_inflight_[3].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        return false;
    }

    void PrepareJobLocked(const JobDesc& job, size_t idx, bool& cancel_flag,
                          bool& out_stale, bool& out_registered_cancel) noexcept {
        const uint64_t cur_gen = lane_gen_[idx].load(std::memory_order_acquire);
        out_stale = (job.generation_id != 0 && job.generation_id < cur_gen);
        if (!out_stale && job.run_fn) {
            if (stopping_) {
                std::atomic_ref<bool>(cancel_flag).store(true, std::memory_order_release);
            }
            active_cancels_[idx].push_back(&cancel_flag);
            out_registered_cancel = true;
        } else {
            out_registered_cancel = false;
        }
    }

    void ExecuteJob(const JobDesc& job, size_t idx, bool& cancel_flag,
                    bool stale, bool registered_cancel) noexcept {
        if (stale) {
            dropped_stale_jobs_.fetch_add(1, std::memory_order_relaxed);
        } else if (job.run_fn) {
            job.run_fn(job.ctx, &cancel_flag);
        }
        CleanupJob(job);

        bool notify_heavy = false;
        bool notify_idle = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (registered_cancel) {
                auto& vec = active_cancels_[idx];
                for (size_t i = 0; i < vec.size(); ++i) {
                    if (vec[i] == &cancel_flag) {
                        vec[i] = vec.back();
                        vec.pop_back();
                        break;
                    }
                }
            }
            lane_inflight_[idx].fetch_sub(1, std::memory_order_acq_rel);
            if ((idx == 0 || idx == 1) && IsPrefetchUnblockedLocked()) {
                notify_heavy = true;
            }
            if (idle_waiters_ > 0 && IsAllIdleLocked()) {
                notify_idle = true;
            }
        }
        if (notify_heavy) {
            heavy_cv_.notify_one();
        }
        if (notify_idle) {
            idle_cv_.notify_all();
        }
    }

    void FastWorkerLoop() {
        for (;;) {
            JobDesc job{};
            bool cancel_flag = false;
            bool stale = false;
            bool registered_cancel = false;
            {
                std::unique_lock<std::mutex> lock(mu_);
                fast_cv_.wait(lock, [this]() { return stopping_ || !fast_queue_.empty(); });
                if (stopping_) return;
                if (fast_queue_.empty()) continue;
                job = fast_queue_.front().job;
                fast_queue_.pop_front();
                lane_inflight_[0].fetch_add(1, std::memory_order_acq_rel);
                PrepareJobLocked(job, 0, cancel_flag, stale, registered_cancel);
            }
            ExecuteJob(job, 0, cancel_flag, stale, registered_cancel);
        }
    }

    void HeavyWorkerLoop() {
        for (;;) {
            JobDesc job{};
            bool cancel_flag = false;
            bool stale = false;
            bool registered_cancel = false;
            size_t idx = 0;
            {
                std::unique_lock<std::mutex> lock(mu_);
                heavy_cv_.wait(lock, [this]() { return stopping_ || HasHeavyRunnableJobLocked(); });
                if (stopping_) return;
                if (!PopNextHeavyJobLocked(job)) continue;
                idx = static_cast<size_t>(job.lane);
                PrepareJobLocked(job, idx, cancel_flag, stale, registered_cancel);
            }
            ExecuteJob(job, idx, cancel_flag, stale, registered_cancel);
        }
    }

    mutable std::mutex                      mu_;
    std::condition_variable                 fast_cv_;
    std::condition_variable                 heavy_cv_;
    std::condition_variable                 idle_cv_;
    std::deque<QueuedJob>                   fast_queue_{};
    std::array<std::deque<QueuedJob>, 2>    fifo_queues_{};
    std::array<std::vector<QueuedJob>, 2>   priority_heaps_{};
    std::array<std::vector<bool*>, kLaneCount> active_cancels_{};
    std::array<std::atomic<uint64_t>, kLaneCount> lane_gen_{};
    std::array<std::atomic<uint32_t>, kLaneCount> lane_inflight_{};
    std::array<std::atomic<bool>, 26>       drive_is_ssd_{};
    std::thread                             fast_worker_;
    std::vector<std::thread>                heavy_workers_;
    uint32_t                                heavy_thread_count_ = 0;
    uint32_t                                idle_waiters_ = 0;
    std::atomic<uint64_t>                   dropped_stale_jobs_{0};
    std::atomic<uint64_t>                   atomic_cancels_{0};
    uint64_t                                seq_counter_ = 0;
    bool                                    stopping_ = false;
};

} // namespace

std::unique_ptr<JobScheduler> CreateJobScheduler(uint32_t worker_threads) {
    return std::make_unique<JobSchedulerImpl>(worker_threads);
}

} // namespace qv::core
