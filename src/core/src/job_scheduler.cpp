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
    JobDesc job{};
    uint64_t seq = 0;
};

class JobSchedulerImpl final : public JobScheduler {
public:
    explicit JobSchedulerImpl(uint32_t worker_threads) {
        if (worker_threads == 0) {
            const uint32_t hw = std::thread::hardware_concurrency();
            worker_threads = std::clamp<uint32_t>(hw > 2 ? hw / 2 : 2, 2, 6);
        }
        for (size_t i = 0; i < kLaneCount; ++i) {
            lane_gen_[i].store(1, std::memory_order_relaxed);
            lane_inflight_[i].store(0, std::memory_order_relaxed);
        }
        drive_is_ssd_.fill(true);

        workers_.reserve(worker_threads);
        for (uint32_t i = 0; i < worker_threads; ++i) {
            workers_.emplace_back([this]() { WorkerLoop(); });
        }
    }

    ~JobSchedulerImpl() override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopping_ = true;
            for (size_t i = 0; i < kLaneCount; ++i) {
                lane_gen_[i].fetch_add(1, std::memory_order_release);
            }
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
        // Clean up any remaining unexecuted jobs.
        std::lock_guard<std::mutex> lock(mu_);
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
        const uint64_t next = lane_gen_[idx].fetch_add(1, std::memory_order_acq_rel) + 1;
        std::vector<JobDesc> dropped;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (auto& tok : active_cancels_[idx]) {
                if (tok) std::atomic_ref<bool>(*tok).store(true, std::memory_order_release);
            }
            auto& q = queues_[idx];
            while (!q.empty()) {
                dropped.push_back(q.front().job);
                q.pop_front();
            }
        }
        for (const auto& j : dropped) {
            CleanupJob(j);
        }
        return next;
    }

    bool Submit(const JobDesc& job) override {
        const size_t idx = static_cast<size_t>(job.lane);
        if (idx >= kLaneCount || !job.run_fn) {
            CleanupJob(job);
            return false;
        }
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
                    // Lane 0 single-slot latest-generation wins: discard older pending Lane 0 jobs.
                    if (job.lane == JobLane::InteractiveDecode) {
                        while (!queues_[idx].empty()) {
                            dropped.push_back(queues_[idx].front().job);
                            queues_[idx].pop_front();
                        }
                    }
                    queues_[idx].push_back(QueuedJob{job, ++seq_counter_});
                    accepted = true;
                }
            }
        }
        for (const auto& j : dropped) {
            CleanupJob(j);
        }
        if (accepted) {
            cv_.notify_one();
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
        return queues_[idx].empty() && lane_inflight_[idx].load(std::memory_order_acquire) == 0;
    }

    void WaitAllIdle() noexcept override {
        std::unique_lock<std::mutex> lock(mu_);
        idle_cv_.wait(lock, [this]() {
            for (size_t i = 0; i < kLaneCount; ++i) {
                if (!queues_[i].empty() || lane_inflight_[i].load(std::memory_order_acquire) > 0) {
                    return false;
                }
            }
            return true;
        });
    }

private:
    static void CleanupJob(const JobDesc& job) noexcept {
        if (job.cleanup_fn) {
            job.cleanup_fn(job.ctx);
        }
    }

    bool HasRunnableJobLocked() const noexcept {
        if (!queues_[0].empty()) return true;
        const bool lane0_busy = (lane_inflight_[0].load(std::memory_order_acquire) > 0);
        if (!lane0_busy && !queues_[1].empty() &&
            lane_inflight_[1].load(std::memory_order_acquire) == 0) {
            return true;
        }
        if (!queues_[2].empty() || !queues_[3].empty()) return true;
        return false;
    }

    bool PopNextJobLocked(JobDesc& out_job) noexcept {
        // Priority 0: InteractiveDecode (always runs first)
        if (!queues_[0].empty()) {
            out_job = queues_[0].front().job;
            queues_[0].pop_front();
            lane_inflight_[0].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        // Priority 1: PrefetchAndMip (strictly serial & only when Lane 0 is completely idle)
        const bool lane0_idle = (lane_inflight_[0].load(std::memory_order_acquire) == 0);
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
        // Priority 3: ComputeAndPlugin
        if (!queues_[3].empty()) {
            out_job = queues_[3].front().job;
            queues_[3].pop_front();
            lane_inflight_[3].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        return false;
    }

    void WorkerLoop() {
        for (;;) {
            JobDesc job{};
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this]() { return stopping_ || HasRunnableJobLocked(); });
                if (stopping_) {
                    return;
                }
                if (!PopNextJobLocked(job)) {
                    continue;
                }
            }

            const size_t idx = static_cast<size_t>(job.lane);
            const uint64_t cur_gen = lane_gen_[idx].load(std::memory_order_acquire);
            const bool stale = (job.generation_id != 0 && job.generation_id < cur_gen);
            if (!stale && job.run_fn) {
                auto cancel_tok = std::make_shared<bool>(false);
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (stopping_ || (job.generation_id != 0 &&
                                      job.generation_id < lane_gen_[idx].load(std::memory_order_acquire))) {
                        std::atomic_ref<bool>(*cancel_tok).store(true, std::memory_order_release);
                    }
                    active_cancels_[idx].push_back(cancel_tok);
                }
                job.run_fn(job.ctx, cancel_tok.get());
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    auto& vec = active_cancels_[idx];
                    vec.erase(std::remove(vec.begin(), vec.end(), cancel_tok), vec.end());
                }
            }
            CleanupJob(job);

            {
                std::lock_guard<std::mutex> lock(mu_);
                lane_inflight_[idx].fetch_sub(1, std::memory_order_acq_rel);
            }
            // Waking waiting workers (e.g. Lane 1 waiting for Lane 0 to go idle) & WaitAllIdle.
            cv_.notify_all();
            idle_cv_.notify_all();
        }
    }

    mutable std::mutex                      mu_;
    std::condition_variable                 cv_;
    std::condition_variable                 idle_cv_;
    std::array<std::deque<QueuedJob>, kLaneCount> queues_{};
    std::array<std::vector<std::shared_ptr<bool>>, kLaneCount> active_cancels_{};
    std::array<std::atomic<uint64_t>, kLaneCount> lane_gen_{};
    std::array<std::atomic<uint32_t>, kLaneCount> lane_inflight_{};
    std::array<bool, 26>                    drive_is_ssd_{};
    std::vector<std::thread>                workers_;
    uint64_t                                seq_counter_ = 0;
    bool                                    stopping_ = false;
};

} // namespace

std::unique_ptr<JobScheduler> CreateJobScheduler(uint32_t worker_threads) {
    return std::make_unique<JobSchedulerImpl>(worker_threads);
}

} // namespace qv::core
