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
        drive_is_ssd_.fill(true);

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
        std::lock_guard<std::mutex> lock(mu_);
        while (!fast_queue_.empty()) {
            CleanupJob(fast_queue_.front().job);
            fast_queue_.pop_front();
        }
        for (auto& q : queues_) {
            while (!q.empty()) {
                CleanupJob(q.front().job);
                q.pop_front();
            }
        }
    }

    uint64_t BumpGeneration(JobLane lane) noexcept override {
        const size_t idx = static_cast<size_t>(lane);
        if (idx >= kLaneCount) return 0;
        uint64_t next = 0;
        std::vector<JobDesc> dropped;
        {
            std::lock_guard<std::mutex> lock(mu_);
            next = lane_gen_[idx].fetch_add(1, std::memory_order_acq_rel) + 1;
            for (bool* tok : active_cancels_[idx]) {
                if (tok && !std::atomic_ref<bool>(*tok).exchange(true, std::memory_order_acq_rel)) {
                    atomic_cancels_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (idx == 0) {
                while (!fast_queue_.empty()) {
                    dropped.push_back(fast_queue_.front().job);
                    fast_queue_.pop_front();
                }
            }
            auto& q = queues_[idx];
            while (!q.empty()) {
                dropped.push_back(q.front().job);
                q.pop_front();
            }
        }
        if (!dropped.empty()) {
            dropped_stale_jobs_.fetch_add(static_cast<uint64_t>(dropped.size()), std::memory_order_relaxed);
            for (const auto& j : dropped) {
                CleanupJob(j);
            }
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
        std::vector<JobDesc> dropped;
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_) {
                dropped.push_back(job);
            } else {
                const uint64_t cur_gen = lane_gen_[idx].load(std::memory_order_acquire);
                if (job.generation_id != 0 && job.generation_id < cur_gen) {
                    dropped.push_back(job);
                } else {
                    if (job.lane == JobLane::InteractiveDecode) {
                        // Latest-generation wins on InteractiveDecode: discard older queued fast & heavy slots.
                        while (!fast_queue_.empty()) {
                            dropped.push_back(fast_queue_.front().job);
                            fast_queue_.pop_front();
                        }
                        while (!queues_[0].empty()) {
                            dropped.push_back(queues_[0].front().job);
                            queues_[0].pop_front();
                        }
                    }
                    if (route_fast) {
                        fast_queue_.push_back(QueuedJob{job, ++seq_counter_});
                    } else {
                        queues_[idx].push_back(QueuedJob{job, ++seq_counter_});
                    }
                    accepted = true;
                }
            }
        }
        if (!dropped.empty()) {
            dropped_stale_jobs_.fetch_add(static_cast<uint64_t>(dropped.size()), std::memory_order_relaxed);
            for (const auto& j : dropped) {
                CleanupJob(j);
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
            std::lock_guard<std::mutex> lock(mu_);
            drive_is_ssd_[static_cast<size_t>(drive_letter_ascii - 'A')] = is_ssd;
        }
    }

    bool IsLaneIdle(JobLane lane) const noexcept override {
        const size_t idx = static_cast<size_t>(lane);
        if (idx >= kLaneCount) return true;
        std::lock_guard<std::mutex> lock(mu_);
        const bool fast_empty = (idx != 0) || fast_queue_.empty();
        return fast_empty && queues_[idx].empty() &&
               lane_inflight_[idx].load(std::memory_order_acquire) == 0;
    }

    void WaitAllIdle() noexcept override {
        std::unique_lock<std::mutex> lock(mu_);
        idle_cv_.wait(lock, [this]() {
            if (!fast_queue_.empty()) return false;
            for (size_t i = 0; i < kLaneCount; ++i) {
                if (!queues_[i].empty() || lane_inflight_[i].load(std::memory_order_acquire) > 0) {
                    return false;
                }
            }
            return true;
        });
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

    bool HasHeavyRunnableJobLocked() const noexcept {
        if (!queues_[0].empty()) return true;
        const bool lane0_idle = fast_queue_.empty() &&
                                (lane_inflight_[0].load(std::memory_order_acquire) == 0);
        if (lane0_idle && !queues_[1].empty() &&
            lane_inflight_[1].load(std::memory_order_acquire) == 0) {
            return true;
        }
        if (!queues_[2].empty() || !queues_[3].empty()) return true;
        return false;
    }

    bool PopNextHeavyJobLocked(JobDesc& out_job) noexcept {
        // Priority 0: Heavy/WIC/Titan InteractiveDecode
        if (!queues_[0].empty()) {
            out_job = queues_[0].front().job;
            queues_[0].pop_front();
            lane_inflight_[0].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        // Priority 1: PrefetchAndMip (strictly serial & only when Lane 0 is completely idle)
        const bool lane0_idle = fast_queue_.empty() &&
                                (lane_inflight_[0].load(std::memory_order_acquire) == 0);
        if (lane0_idle && !queues_[1].empty() &&
            lane_inflight_[1].load(std::memory_order_acquire) == 0) {
            out_job = queues_[1].front().job;
            queues_[1].pop_front();
            lane_inflight_[1].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        // Priority 2: ThumbnailAndIo (highest priority score first)
        if (!queues_[2].empty()) {
            auto best_it = queues_[2].begin();
            for (auto it = queues_[2].begin(); it != queues_[2].end(); ++it) {
                if (it->job.priority > best_it->job.priority) {
                    best_it = it;
                }
            }
            out_job = best_it->job;
            queues_[2].erase(best_it);
            lane_inflight_[2].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        // Priority 3: ComputeAndPlugin (Titan tiles / SR / OCR / Gamut CS, highest priority first)
        if (!queues_[3].empty()) {
            auto best_it = queues_[3].begin();
            for (auto it = queues_[3].begin(); it != queues_[3].end(); ++it) {
                if (it->job.priority > best_it->job.priority) {
                    best_it = it;
                }
            }
            out_job = best_it->job;
            queues_[3].erase(best_it);
            lane_inflight_[3].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        return false;
    }

    void ExecuteJob(const JobDesc& job) {
        const size_t idx = static_cast<size_t>(job.lane);
        const uint64_t cur_gen = lane_gen_[idx].load(std::memory_order_acquire);
        const bool stale = (job.generation_id != 0 && job.generation_id < cur_gen);
        if (stale) {
            dropped_stale_jobs_.fetch_add(1, std::memory_order_relaxed);
        } else if (job.run_fn) {
            bool cancel_flag = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stopping_ || (job.generation_id != 0 &&
                                  job.generation_id < lane_gen_[idx].load(std::memory_order_acquire))) {
                    std::atomic_ref<bool>(cancel_flag).store(true, std::memory_order_release);
                }
                active_cancels_[idx].push_back(&cancel_flag);
            }
            job.run_fn(job.ctx, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(mu_);
                auto& vec = active_cancels_[idx];
                vec.erase(std::remove(vec.begin(), vec.end(), &cancel_flag), vec.end());
            }
        }
        CleanupJob(job);

        {
            std::lock_guard<std::mutex> lock(mu_);
            lane_inflight_[idx].fetch_sub(1, std::memory_order_acq_rel);
        }
        heavy_cv_.notify_all();
        idle_cv_.notify_all();
    }

    void FastWorkerLoop() {
        for (;;) {
            JobDesc job{};
            {
                std::unique_lock<std::mutex> lock(mu_);
                fast_cv_.wait(lock, [this]() { return stopping_ || !fast_queue_.empty(); });
                if (stopping_) return;
                if (fast_queue_.empty()) continue;
                job = fast_queue_.front().job;
                fast_queue_.pop_front();
                lane_inflight_[0].fetch_add(1, std::memory_order_acq_rel);
            }
            ExecuteJob(job);
        }
    }

    void HeavyWorkerLoop() {
        for (;;) {
            JobDesc job{};
            {
                std::unique_lock<std::mutex> lock(mu_);
                heavy_cv_.wait(lock, [this]() { return stopping_ || HasHeavyRunnableJobLocked(); });
                if (stopping_) return;
                if (!PopNextHeavyJobLocked(job)) continue;
            }
            ExecuteJob(job);
        }
    }

    mutable std::mutex                      mu_;
    std::condition_variable                 fast_cv_;
    std::condition_variable                 heavy_cv_;
    std::condition_variable                 idle_cv_;
    std::deque<QueuedJob>                   fast_queue_{};
    std::array<std::deque<QueuedJob>, kLaneCount> queues_{};
    std::array<std::vector<bool*>, kLaneCount> active_cancels_{};
    std::array<std::atomic<uint64_t>, kLaneCount> lane_gen_{};
    std::array<std::atomic<uint32_t>, kLaneCount> lane_inflight_{};
    std::array<bool, 26>                    drive_is_ssd_{};
    std::thread                             fast_worker_;
    std::vector<std::thread>                heavy_workers_;
    uint32_t                                heavy_thread_count_ = 0;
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
