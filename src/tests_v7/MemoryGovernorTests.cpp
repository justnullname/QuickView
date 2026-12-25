#include "qv_core/frame_cache.h"
#include "qv_core/memory_governor.h"
#include "qv_pal/platform.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr size_t kMiB = 1024ull * 1024ull;
constexpr size_t kGiB = 1024ull * kMiB;

struct MockCacheOwner {
    qv::core::MemoryBudgetGovernor* gov = nullptr;
    qv::core::BudgetDomain          domain = qv::core::BudgetDomain::CpuFrameCache;
    std::vector<size_t>             entries;
    int                             evict_calls = 0;
};

size_t MockEvict(void* ctx, size_t bytes_needed) {
    auto* owner = static_cast<MockCacheOwner*>(ctx);
    ++owner->evict_calls;
    size_t freed = 0;
    while (!owner->entries.empty() && freed < bytes_needed) {
        const size_t sz = owner->entries.front();
        owner->entries.erase(owner->entries.begin());
        owner->gov->Release(owner->domain, sz);
        freed += sz;
    }
    return freed;
}

TEST(MemoryGovernorTests, SyncEvictionDropsTo85PercentWatermark) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(16ull * kGiB, 4ull * kGiB);

    const auto initial = gov->GetStats(qv::core::BudgetDomain::CpuFrameCache);
    EXPECT_EQ(initial.hard_cap_bytes, 256ull * kMiB);

    MockCacheOwner owner{gov.get(), qv::core::BudgetDomain::CpuFrameCache, {}, 0};
    gov->RegisterEvictor(qv::core::BudgetDomain::CpuFrameCache, &MockEvict, &owner);

    // Fill 240 MiB (15 blocks x 16 MiB).
    for (int i = 0; i < 15; ++i) {
        ASSERT_TRUE(gov->TryAcquire(qv::core::BudgetDomain::CpuFrameCache, 16ull * kMiB));
        owner.entries.push_back(16ull * kMiB);
    }
    EXPECT_EQ(owner.evict_calls, 0);

    // Request 32 MiB -> 240 + 32 = 272 MiB > 256 MiB -> triggers eviction down to <= 85% (217.6 MiB).
    ASSERT_TRUE(gov->TryAcquire(qv::core::BudgetDomain::CpuFrameCache, 32ull * kMiB));
    owner.entries.push_back(32ull * kMiB);
    EXPECT_EQ(owner.evict_calls, 1);

    const auto after = gov->GetStats(qv::core::BudgetDomain::CpuFrameCache);
    EXPECT_LE(after.current_bytes, (256ull * kMiB * 85ull) / 100ull);

    gov->TrimAllForStandby();
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::CpuFrameCache).current_bytes, 0u);
}

struct MockVmemState {
    std::vector<uint8_t> backing;
    size_t               commit_calls = 0;
    size_t               decommit_calls = 0;
    size_t               last_decommit_bytes = 0;
};

void* MockReserve(void* ctx, size_t bytes) noexcept {
    auto* st = static_cast<MockVmemState*>(ctx);
    st->backing.resize(bytes);
    return st->backing.data();
}

bool MockCommit(void* ctx, void* addr, size_t bytes) noexcept {
    (void)addr;
    (void)bytes;
    auto* st = static_cast<MockVmemState*>(ctx);
    ++st->commit_calls;
    return true;
}

bool MockDecommit(void* ctx, void* addr, size_t bytes) noexcept {
    (void)addr;
    auto* st = static_cast<MockVmemState*>(ctx);
    ++st->decommit_calls;
    st->last_decommit_bytes = bytes;
    return true;
}

void MockRelease(void* ctx, void* addr, size_t bytes) noexcept {
    (void)addr;
    (void)bytes;
    auto* st = static_cast<MockVmemState*>(ctx);
    st->backing.clear();
}

TEST(MemoryGovernorTests, ScratchArenaDecommitsWhenExceeding64MiBCeiling) {
    MockVmemState st{};
    qv::core::VirtualMemOps ops{&MockReserve, &MockCommit, &MockDecommit, &MockRelease, &st};

    qv::core::ScratchArena arena(ops, 128ull * kMiB, 64ull * kMiB);
    ASSERT_EQ(arena.ReservedBytes(), 128ull * kMiB);

    // Allocate 32 MiB (<= 64 MiB soft ceiling): Reset() keeps committed pages warm.
    void* p1 = arena.Allocate(32ull * kMiB, 64);
    ASSERT_NE(p1, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p1) % 64u, 0u);
    const size_t committed_32 = arena.CommittedBytes();
    EXPECT_GE(committed_32, 32ull * kMiB);
    EXPECT_LE(committed_32, 33ull * kMiB);

    arena.Reset();
    EXPECT_EQ(st.decommit_calls, 0u);
    EXPECT_EQ(arena.CommittedBytes(), committed_32);

    // Allocate 70 MiB (> 64 MiB soft ceiling): Reset() unconditionally triggers MEM_DECOMMIT.
    void* p2 = arena.Allocate(70ull * kMiB, 64);
    ASSERT_NE(p2, nullptr);
    const size_t committed_70 = arena.CommittedBytes();
    EXPECT_GE(committed_70, 70ull * kMiB);
    EXPECT_LE(committed_70, 71ull * kMiB);

    arena.Reset();
    EXPECT_EQ(st.decommit_calls, 1u);
    EXPECT_EQ(st.last_decommit_bytes, committed_70);
    EXPECT_EQ(arena.CommittedBytes(), 0u);
}

TEST(MemoryGovernorTests, Win32VirtualMemScratchArenaRoundTrip) {
    qv::core::ScratchArena arena(qv::pal::GetWin32VirtualMemOps(), 80ull * kMiB, 64ull * kMiB);
    auto* buf = static_cast<uint8_t*>(arena.Allocate(65ull * kMiB, 64));
    ASSERT_NE(buf, nullptr);
    buf[0] = 0xABu;
    buf[65ull * kMiB - 1] = 0xCDu;
    EXPECT_EQ(buf[0], 0xABu);
    EXPECT_EQ(buf[65ull * kMiB - 1], 0xCDu);

    arena.Reset();
    EXPECT_EQ(arena.CommittedBytes(), 0u);
}

struct JobCounterCtx {
    std::atomic<int>* ran = nullptr;
    std::atomic<int>* cleaned = nullptr;
};

void TestJobRun(void* ctx, const bool* cancel_flag) {
    (void)cancel_flag;
    auto* c = static_cast<JobCounterCtx*>(ctx);
    c->ran->fetch_add(1, std::memory_order_relaxed);
}

void TestJobCleanup(void* ctx) {
    auto* c = static_cast<JobCounterCtx*>(ctx);
    c->cleaned->fetch_add(1, std::memory_order_relaxed);
    delete c;
}

TEST(MemoryGovernorTests, FourLaneJobSchedulerExecutesAndCancelsCleanly) {
    auto sched = qv::core::CreateJobScheduler(2);
    std::atomic<int> ran{0};
    std::atomic<int> cleaned{0};

    const uint64_t g0 = sched->BumpGeneration(qv::core::JobLane::InteractiveDecode);
    for (int i = 0; i < 4; ++i) {
        qv::core::JobDesc job{};
        job.lane = qv::core::JobLane::ThumbnailAndIo;
        job.generation_id = 0;
        job.priority = i;
        job.run_fn = &TestJobRun;
        job.cleanup_fn = &TestJobCleanup;
        job.ctx = new JobCounterCtx{&ran, &cleaned};
        ASSERT_TRUE(sched->Submit(job));
    }

    // Submit a stale generation job to Lane 0 -> must be dropped without running, but cleaned up!
    qv::core::JobDesc stale{};
    stale.lane = qv::core::JobLane::InteractiveDecode;
    stale.generation_id = g0 - 1;
    stale.run_fn = &TestJobRun;
    stale.cleanup_fn = &TestJobCleanup;
    stale.ctx = new JobCounterCtx{&ran, &cleaned};
    EXPECT_FALSE(sched->Submit(stale));

    sched->WaitAllIdle();
    EXPECT_EQ(ran.load(), 4);
    EXPECT_EQ(cleaned.load(), 5);
    EXPECT_TRUE(sched->IsLaneIdle(qv::core::JobLane::ThumbnailAndIo));
}

TEST(MemoryGovernorTests, UpdateGpuVramBudgetHandlesIntegratedAndDiscreteGpus) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    // Integrated GPU: 128 MiB dedicated + 8 GiB shared -> max(32 MiB, 1024 MiB) clamped to 1024 MiB.
    gov->UpdateGpuVramBudget(128ull * kMiB, 8ull * kGiB);
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::GpuVramPool).hard_cap_bytes, 1024ull * kMiB);

    // Low-RAM iGPU: 128 MiB dedicated + 2 GiB shared -> max(32 MiB, 256 MiB) clamped to floor 384 MiB.
    gov->UpdateGpuVramBudget(128ull * kMiB, 2ull * kGiB);
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::GpuVramPool).hard_cap_bytes, 384ull * kMiB);

    // Mid-range dGPU: 2 GiB dedicated + 4 GiB shared -> max(512 MiB, 512 MiB) = 512 MiB.
    gov->UpdateGpuVramBudget(2ull * kGiB, 4ull * kGiB);
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::GpuVramPool).hard_cap_bytes, 512ull * kMiB);

    // High-end dGPU: 12 GiB dedicated + 16 GiB shared -> clamped to ceiling 1024 MiB.
    gov->UpdateGpuVramBudget(12ull * kGiB, 16ull * kGiB);
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::GpuVramPool).hard_cap_bytes, 1024ull * kMiB);
}

TEST(MemoryGovernorTests, OnePlusNLaneIsolationKeepsFastLaneUnder50MsWhileHeavyBlocked) {
    // 1 dedicated Fast thread + N Heavy threads (auto-sized clamp(hw-1, 2, 8)).
    auto sched = qv::core::CreateJobScheduler(0);
    const auto init_stats = sched->GetStats();
    EXPECT_EQ(init_stats.fast_thread_count, 1u);
    EXPECT_GE(init_stats.heavy_thread_count, 2u);
    EXPECT_LE(init_stats.heavy_thread_count, 8u);

    struct Gate {
        std::mutex              mtx;
        std::condition_variable cv;
        std::atomic<uint32_t>   entered{0};
        bool                    release = false;
    };
    Gate gate{};

    // Saturate every Heavy pool thread with blocking Compute/WIC-like jobs.
    const uint32_t heavy_n = init_stats.heavy_thread_count;
    for (uint32_t i = 0; i < heavy_n; ++i) {
        qv::core::JobDesc heavy{};
        heavy.lane = qv::core::JobLane::ComputeAndPlugin;
        heavy.is_heavy_format = true;
        heavy.ctx = &gate;
        heavy.run_fn = [](void* p, const bool* cancel_flag) {
            auto* g = static_cast<Gate*>(p);
            g->entered.fetch_add(1, std::memory_order_acq_rel);
            std::unique_lock<std::mutex> lk(g->mtx);
            g->cv.wait(lk, [&]() {
                return g->release || (cancel_flag && *cancel_flag);
            });
        };
        ASSERT_TRUE(sched->Submit(heavy));
    }

    // Wait until all Heavy threads are genuinely blocked inside the gate.
    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (gate.entered.load(std::memory_order_acquire) < heavy_n &&
           std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(gate.entered.load(std::memory_order_acquire), heavy_n);

    // While all Heavy threads are blocked, execute 5 consecutive Fast interactive jobs;
    // every single job must complete in < 50 ms!
    for (int i = 0; i < 5; ++i) {
        struct FastPing {
            std::mutex              mtx;
            std::condition_variable cv;
            bool                    done = false;
        };
        FastPing ping{};
        const uint64_t gen = sched->BumpGeneration(qv::core::JobLane::InteractiveDecode);
        qv::core::JobDesc fast{};
        fast.lane = qv::core::JobLane::InteractiveDecode;
        fast.generation_id = gen;
        fast.is_heavy_format = false;
        fast.ctx = &ping;
        fast.run_fn = [](void* p, const bool*) {
            auto* fp = static_cast<FastPing*>(p);
            {
                std::lock_guard<std::mutex> lk(fp->mtx);
                fp->done = true;
            }
            fp->cv.notify_one();
        };

        const auto t0 = std::chrono::steady_clock::now();
        ASSERT_TRUE(sched->Submit(fast));
        {
            std::unique_lock<std::mutex> lk(ping.mtx);
            ASSERT_TRUE(ping.cv.wait_for(lk, std::chrono::milliseconds(200), [&]() { return ping.done; }));
        }
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        EXPECT_LT(elapsed_ms, 50) << "Fast lane job #" << i << " took " << elapsed_ms << " ms";
    }

    // Cancel and release blocked Heavy jobs, verify atomic_cancels telemetry increments.
    sched->CancelLane(qv::core::JobLane::ComputeAndPlugin);
    {
        std::lock_guard<std::mutex> lk(gate.mtx);
        gate.release = true;
    }
    gate.cv.notify_all();
    sched->WaitAllIdle();

    const auto end_stats = sched->GetStats();
    EXPECT_GE(end_stats.atomic_cancels, 1u);
}

TEST(MemoryGovernorTests, TeardownCancelAndDrainPreventsSessionUafAndFallbackRace) {
    auto sched = qv::core::CreateJobScheduler(0);
    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);

    // 1. Concurrent lazy initialization of FallbackRasterizer() across 4 threads (0 data race).
    std::atomic<qv::pal::IFallbackRasterizer*> first_ptr{nullptr};
    std::vector<std::thread> racers;
    for (int i = 0; i < 4; ++i) {
        racers.emplace_back([&]() {
            auto* p = &platform->FallbackRasterizer();
            qv::pal::IFallbackRasterizer* expected = nullptr;
            if (!first_ptr.compare_exchange_strong(expected, p, std::memory_order_acq_rel)) {
                EXPECT_EQ(expected, p);
            }
        });
    }
    for (auto& t : racers) t.join();
    EXPECT_NE(first_ptr.load(), nullptr);

    // 2. High-frequency rapid switch + immediate session teardown stress (0 ASan UAF).
    struct MockSession {
        qv::core::JobScheduler* sched = nullptr;
        std::vector<uint64_t>   owned_buffer;
        std::atomic<uint64_t>   touches{0};

        explicit MockSession(qv::core::JobScheduler* s) : sched(s), owned_buffer(256, 0xCAFEBABEull) {}
        ~MockSession() {
            // Exact same cancel + drain contract as ViewerSession::~ViewerSession().
            sched->CancelLane(qv::core::JobLane::InteractiveDecode);
            sched->CancelLane(qv::core::JobLane::PrefetchAndMip);
            sched->CancelLane(qv::core::JobLane::ComputeAndPlugin);
            sched->WaitAllIdle();
            owned_buffer.clear();
        }
    };

    for (int round = 0; round < 32; ++round) {
        auto sess = std::make_unique<MockSession>(sched.get());
        for (int burst = 0; burst < 12; ++burst) {
            const uint64_t gen = sched->BumpGeneration(qv::core::JobLane::InteractiveDecode);
            qv::core::JobDesc job{};
            job.lane = qv::core::JobLane::InteractiveDecode;
            job.generation_id = gen;
            job.is_heavy_format = ((burst % 3) == 0);
            job.ctx = sess.get();
            job.run_fn = [](void* p, const bool* cancel_flag) {
                auto* s = static_cast<MockSession*>(p);
                for (int rep = 0; rep < 4; ++rep) {
                    for (int k = 0; k < 256; ++k) {
                        if (cancel_flag && std::atomic_ref<const bool>(*cancel_flag).load(std::memory_order_acquire)) {
                            return;
                        }
                        s->touches.fetch_add(s->owned_buffer[static_cast<size_t>(k)], std::memory_order_relaxed);
                    }
                }
            };
            (void)sched->Submit(job);
            if (gen > 1u) {
                qv::core::JobDesc stale_job = job;
                stale_job.generation_id = gen - 1u;
                (void)sched->Submit(stale_job);
            }

            qv::core::JobDesc pref{};
            pref.lane = qv::core::JobLane::PrefetchAndMip;
            pref.ctx = sess.get();
            pref.run_fn = [](void* p, const bool* cancel_flag) {
                auto* s = static_cast<MockSession*>(p);
                if (cancel_flag && std::atomic_ref<const bool>(*cancel_flag).load(std::memory_order_acquire)) return;
                s->touches.fetch_add(s->owned_buffer[0], std::memory_order_relaxed);
            };
            (void)sched->Submit(pref);
        }
        // Destroy immediately while workers are actively churning on raw MockSession*.
        sess.reset();
    }

    const auto stats = sched->GetStats();
    EXPECT_GT(stats.dropped_stale_jobs, 0u);
}

void FreeGovTestBuf(void* ctx, void* ptr) {
    (void)ctx;
    std::free(ptr);
}

qv::core::PixelFrame MakeGovTestFrame(size_t bytes) {
    qv::core::PixelFrame f{};
    f.width = 64;
    f.height = 64;
    f.format = qv::core::PixelFormat::BGRA8;
    f.planes[0].ptr = static_cast<uint8_t*>(std::malloc(bytes));
    f.planes[0].width = 64;
    f.planes[0].height = 64;
    f.planes[0].stride = 256;
    f.free_fn = &FreeGovTestBuf;
    f.total_cpu_bytes = bytes;
    return f;
}

TEST(MemoryGovernorTests, MultiWindowFrameCachesEvictRoundRobinWithoutClobbering) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(8ull * kGiB, 2ull * kGiB); // CpuFrameCache cap = 128 MiB

    auto cache1 = qv::core::CreateCpuFrameCache(gov.get());
    auto cache2 = qv::core::CreateCpuFrameCache(gov.get());
    cache1->SetCurrentIndex(100);
    cache2->SetCurrentIndex(100);

    // Populate 60 MiB in cache1 (3 x 20 MiB) and 60 MiB in cache2 (3 x 20 MiB) -> 120 MiB total.
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(cache1->Insert(i, static_cast<uint64_t>(10 + i), MakeGovTestFrame(20ull * kMiB)));
        ASSERT_TRUE(cache2->Insert(i, static_cast<uint64_t>(20 + i), MakeGovTestFrame(20ull * kMiB)));
    }
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::CpuFrameCache).current_bytes, 120ull * kMiB);

    // Insert 20 MiB into cache2 -> exceeds 128 MiB -> evicts down to <= 85% (108.8 MiB).
    // Round-robin starts at cache1 first (freeing 40 MiB), so cache2 is not clobbered.
    ASSERT_TRUE(cache2->Insert(3, 23, MakeGovTestFrame(20ull * kMiB)));
    EXPECT_LE(gov->GetStats(qv::core::BudgetDomain::CpuFrameCache).current_bytes,
              (128ull * kMiB * 85ull) / 100ull);
    EXPECT_LT(cache1->CurrentBytes(), 60ull * kMiB);

    // Destroy cache1; cache2 must still be registered and evict cleanly under subsequent pressure.
    cache1.reset();
    ASSERT_TRUE(cache2->Insert(4, 24, MakeGovTestFrame(20ull * kMiB)));
    ASSERT_TRUE(cache2->Insert(5, 25, MakeGovTestFrame(20ull * kMiB)));
    ASSERT_TRUE(cache2->Insert(6, 26, MakeGovTestFrame(20ull * kMiB)));
    EXPECT_LE(gov->GetStats(qv::core::BudgetDomain::CpuFrameCache).current_bytes, 128ull * kMiB);
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::CpuFrameCache).current_bytes, cache2->CurrentBytes());
}

TEST(MemoryGovernorTests, LegacyRegisterEvictorNullDrainsWithoutClobberingHandleEvictors) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(8ull * kGiB, 2ull * kGiB); // CpuTilePool cap = 128 MiB

    MockCacheOwner handle_owner{gov.get(), qv::core::BudgetDomain::CpuTilePool, {}, 0};
    MockCacheOwner legacy_owner{gov.get(), qv::core::BudgetDomain::CpuTilePool, {}, 0};

    const auto h = gov->RegisterEvictorHandle(qv::core::BudgetDomain::CpuTilePool, &MockEvict, &handle_owner);
    ASSERT_NE(h, qv::core::kInvalidEvictorHandle);
    gov->RegisterEvictor(qv::core::BudgetDomain::CpuTilePool, &MockEvict, &legacy_owner);

    // Unregister legacy slot (exact call pattern of frozen ~MipPyramidImpl).
    gov->RegisterEvictor(qv::core::BudgetDomain::CpuTilePool, nullptr, nullptr);

    // Fill 120 MiB attributed to handle_owner, then acquire 20 MiB to trigger eviction.
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(gov->TryAcquire(qv::core::BudgetDomain::CpuTilePool, 20ull * kMiB));
        handle_owner.entries.push_back(20ull * kMiB);
    }
    ASSERT_TRUE(gov->TryAcquire(qv::core::BudgetDomain::CpuTilePool, 20ull * kMiB));
    EXPECT_GE(handle_owner.evict_calls, 1);
    EXPECT_EQ(legacy_owner.evict_calls, 0);

    gov->UnregisterEvictor(h);
}

TEST(MemoryGovernorTests, UnregisterDrainBarrierBlocksUntilActiveCallbackCompletesAndSurvivesTeardownRace) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(8ull * kGiB, 2ull * kGiB); // CpuFrameCache cap = 128 MiB

    // 1. Deterministic drain-barrier check: UnregisterEvictor must block until in-flight callback exits.
    struct BlockingEvictor {
        qv::core::MemoryBudgetGovernor* gov = nullptr;
        std::mutex                      mu;
        std::condition_variable         cv;
        bool                            entered = false;
        bool                            release = false;
        std::atomic<bool>               exited{false};
        uint64_t                        sentinel = 0xDEADBEEFCAFEBABEull;
    };
    auto* blk = new BlockingEvictor();
    blk->gov = gov.get();
    const auto handle = gov->RegisterEvictorHandle(
        qv::core::BudgetDomain::CpuFrameCache,
        [](void* ctx, size_t bytes_needed) -> size_t {
            auto* b = static_cast<BlockingEvictor*>(ctx);
            {
                std::lock_guard<std::mutex> lk(b->mu);
                b->entered = true;
            }
            b->cv.notify_all();
            {
                std::unique_lock<std::mutex> lk(b->mu);
                b->cv.wait(lk, [&]() { return b->release; });
            }
            EXPECT_EQ(b->sentinel, 0xDEADBEEFCAFEBABEull);
            b->gov->Release(qv::core::BudgetDomain::CpuFrameCache, bytes_needed);
            b->exited.store(true, std::memory_order_release);
            return bytes_needed;
        },
        blk);

    ASSERT_TRUE(gov->TryAcquire(qv::core::BudgetDomain::CpuFrameCache, 120ull * kMiB));

    std::thread acquirer([&]() {
        (void)gov->TryAcquire(qv::core::BudgetDomain::CpuFrameCache, 20ull * kMiB);
    });

    {
        std::unique_lock<std::mutex> lk(blk->mu);
        ASSERT_TRUE(blk->cv.wait_for(lk, std::chrono::seconds(2), [&]() { return blk->entered; }));
    }

    std::atomic<bool> unregistered{false};
    std::thread unreg([&]() {
        gov->UnregisterEvictor(handle);
        unregistered.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    EXPECT_FALSE(unregistered.load(std::memory_order_acquire));

    {
        std::lock_guard<std::mutex> lk(blk->mu);
        blk->release = true;
    }
    blk->cv.notify_all();

    unreg.join();
    EXPECT_TRUE(blk->exited.load(std::memory_order_acquire));
    // Safe to delete immediately after UnregisterEvictor() returns (zero ASan UAF).
    delete blk;
    acquirer.join();
    gov->Release(qv::core::BudgetDomain::CpuFrameCache, 128ull * kMiB);

    // 2. Concurrent TryAcquire() + TrimAllForStandby() racing ~CpuFrameCacheImpl() teardown.
    std::atomic<bool> stop{false};
    std::thread churner([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            if (gov->TryAcquire(qv::core::BudgetDomain::CpuFrameCache, 32ull * kMiB)) {
                gov->Release(qv::core::BudgetDomain::CpuFrameCache, 32ull * kMiB);
            }
            gov->TrimAllForStandby();
        }
    });

    for (int round = 0; round < 64; ++round) {
        auto cache = qv::core::CreateCpuFrameCache(gov.get());
        cache->SetCurrentIndex(100);
        for (int i = 0; i < 4; ++i) {
            (void)cache->Insert(i, static_cast<uint64_t>(round * 10 + i), MakeGovTestFrame(24ull * kMiB));
        }
        // Destroy cache while churner concurrently drives TryAcquire() and TrimAllForStandby().
        cache.reset();
    }

    stop.store(true, std::memory_order_release);
    churner.join();
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::CpuFrameCache).current_bytes, 0u);
}

TEST(MemoryGovernorTests, BumpGenerationAndSubmitPreserveNewGenerationOrdering) {
    auto sched = qv::core::CreateJobScheduler(2);
    struct GenCtx { uint64_t gen; std::atomic<uint64_t>* max_ran; std::atomic<int>* cleaned; };
    auto update_max = [](std::atomic<uint64_t>& dst, uint64_t v) noexcept {
        uint64_t cur = dst.load(std::memory_order_acquire);
        while (v > cur && !dst.compare_exchange_weak(cur, v, std::memory_order_acq_rel, std::memory_order_acquire)) {}
    };
    for (int round = 0; round < 32; ++round) {
        std::atomic<uint64_t> max_gen{0}, max_ran{0};
        std::atomic<int> submitted{0}, cleaned{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < 32; ++i) {
                    const uint64_t g = sched->BumpGeneration(qv::core::JobLane::ComputeAndPlugin);
                    update_max(max_gen, g);
                    qv::core::JobDesc job{};
                    job.lane = qv::core::JobLane::ComputeAndPlugin;
                    job.generation_id = g;
                    job.ctx = new GenCtx{g, &max_ran, &cleaned};
                    job.run_fn = [](void* p, const bool*) {
                        auto* c = static_cast<GenCtx*>(p);
                        uint64_t cur = c->max_ran->load(std::memory_order_acquire);
                        while (c->gen > cur && !c->max_ran->compare_exchange_weak(
                            cur, c->gen, std::memory_order_acq_rel, std::memory_order_acquire)) {}
                    };
                    job.cleanup_fn = [](void* p) {
                        auto* c = static_cast<GenCtx*>(p);
                        c->cleaned->fetch_add(1, std::memory_order_relaxed);
                        delete c;
                    };
                    submitted.fetch_add(1, std::memory_order_relaxed);
                    (void)sched->Submit(job);
                }
            });
        }
        for (auto& th : threads) th.join();
        sched->WaitAllIdle();
        EXPECT_EQ(cleaned.load(std::memory_order_acquire), submitted.load(std::memory_order_acquire));
        EXPECT_EQ(max_ran.load(std::memory_order_acquire), max_gen.load(std::memory_order_acquire));
    }
}

TEST(MemoryGovernorTests, PriorityLanesOrderByPriorityAndFifoTieBreak) {
    // 1 heavy thread guarantees deterministic sequential pop order from priority heaps.
    auto sched = qv::core::CreateJobScheduler(1);

    const qv::core::JobLane lanes[2] = {
        qv::core::JobLane::ThumbnailAndIo,
        qv::core::JobLane::ComputeAndPlugin,
    };

    for (const qv::core::JobLane lane : lanes) {
        // Bump generation on ThumbnailAndIo to verify generation_id == 0u is never rejected as stale.
        sched->CancelLane(lane);

        struct Gate {
            std::mutex              mu;
            std::condition_variable cv;
            bool                    entered = false;
            bool                    release = false;
        };
        Gate gate{};

        qv::core::JobDesc blocker{};
        blocker.lane = qv::core::JobLane::InteractiveDecode;
        blocker.is_heavy_format = true;
        blocker.ctx = &gate;
        blocker.run_fn = [](void* p, const bool*) {
            auto* g = static_cast<Gate*>(p);
            {
                std::lock_guard<std::mutex> lk(g->mu);
                g->entered = true;
            }
            g->cv.notify_one();
            std::unique_lock<std::mutex> lk(g->mu);
            g->cv.wait(lk, [&]() { return g->release; });
        };
        ASSERT_TRUE(sched->Submit(blocker));
        {
            std::unique_lock<std::mutex> lk(gate.mu);
            ASSERT_TRUE(gate.cv.wait_for(lk, std::chrono::seconds(2), [&]() { return gate.entered; }));
        }

        struct OrderCtx {
            int               id = 0;
            std::vector<int>* order = nullptr;
            std::atomic<int>* cleaned = nullptr;
        };
        std::vector<int> order;
        std::atomic<int> cleaned{0};

        struct Spec { int id; int32_t priority; };
        const Spec specs[] = {
            {1, 5}, {2, 10}, {3, 5}, {4, 10}, {5, 1}, {6, 5}, {7, 10}
        };
        for (const auto& sp : specs) {
            qv::core::JobDesc job{};
            job.lane = lane;
            job.generation_id = 0;
            job.priority = sp.priority;
            job.ctx = new OrderCtx{sp.id, &order, &cleaned};
            job.run_fn = [](void* p, const bool*) {
                auto* c = static_cast<OrderCtx*>(p);
                c->order->push_back(c->id);
            };
            job.cleanup_fn = [](void* p) {
                auto* c = static_cast<OrderCtx*>(p);
                c->cleaned->fetch_add(1, std::memory_order_relaxed);
                delete c;
            };
            ASSERT_TRUE(sched->Submit(job));
        }

        {
            std::lock_guard<std::mutex> lk(gate.mu);
            gate.release = true;
        }
        gate.cv.notify_one();
        sched->WaitAllIdle();

        const std::vector<int> expected = {2, 4, 7, 1, 3, 6, 5};
        EXPECT_EQ(order, expected);
        EXPECT_EQ(cleaned.load(std::memory_order_acquire), 7);
    }
}

TEST(MemoryGovernorTests, WaitAllIdleWaitsUntilCleanupJobCompletes) {
    auto sched = qv::core::CreateJobScheduler(2);
    struct CleanupGate {
        std::mutex              mu;
        std::condition_variable cv;
        bool                    cleanup_entered = false;
        bool                    release_cleanup = false;
        std::atomic<bool>       cleanup_finished{false};
    };
    CleanupGate gate{};

    qv::core::JobDesc job{};
    job.lane = qv::core::JobLane::ThumbnailAndIo;
    job.ctx = &gate;
    job.run_fn = [](void*, const bool*) {};
    job.cleanup_fn = [](void* p) {
        auto* g = static_cast<CleanupGate*>(p);
        {
            std::lock_guard<std::mutex> lk(g->mu);
            g->cleanup_entered = true;
        }
        g->cv.notify_one();
        {
            std::unique_lock<std::mutex> lk(g->mu);
            g->cv.wait(lk, [&]() { return g->release_cleanup; });
        }
        g->cleanup_finished.store(true, std::memory_order_release);
    };
    ASSERT_TRUE(sched->Submit(job));

    {
        std::unique_lock<std::mutex> lk(gate.mu);
        ASSERT_TRUE(gate.cv.wait_for(lk, std::chrono::seconds(2), [&]() { return gate.cleanup_entered; }));
    }

    std::atomic<bool> wait_returned{false};
    std::thread waiter([&]() {
        sched->WaitAllIdle();
        wait_returned.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    EXPECT_FALSE(wait_returned.load(std::memory_order_acquire));

    {
        std::lock_guard<std::mutex> lk(gate.mu);
        gate.release_cleanup = true;
    }
    gate.cv.notify_one();

    waiter.join();
    EXPECT_TRUE(gate.cleanup_finished.load(std::memory_order_acquire));
    EXPECT_TRUE(wait_returned.load(std::memory_order_acquire));
}

TEST(MemoryGovernorTests, PrefetchAndMipUnblocksWhenLane0Finishes) {
    auto sched = qv::core::CreateJobScheduler(2);
    sched->SetStorageIsSsd('c', true);
    sched->SetStorageIsSsd('D', false);

    struct Lane0Gate {
        std::mutex              mu;
        std::condition_variable cv;
        bool                    entered = false;
        bool                    release = false;
    };
    Lane0Gate gate{};

    qv::core::JobDesc fast_job{};
    fast_job.lane = qv::core::JobLane::InteractiveDecode;
    fast_job.is_heavy_format = false;
    fast_job.is_titan_format = false;
    fast_job.ctx = &gate;
    fast_job.run_fn = [](void* p, const bool*) {
        auto* g = static_cast<Lane0Gate*>(p);
        {
            std::lock_guard<std::mutex> lk(g->mu);
            g->entered = true;
        }
        g->cv.notify_one();
        std::unique_lock<std::mutex> lk(g->mu);
        g->cv.wait(lk, [&]() { return g->release; });
    };
    ASSERT_TRUE(sched->Submit(fast_job));

    {
        std::unique_lock<std::mutex> lk(gate.mu);
        ASSERT_TRUE(gate.cv.wait_for(lk, std::chrono::seconds(2), [&]() { return gate.entered; }));
    }

    struct PrefetchState {
        std::mutex              mu;
        std::condition_variable cv;
        std::vector<int>        order;
        std::atomic<int>        started{0};
        std::atomic<int>        cleaned{0};
    };
    PrefetchState pref_state{};
    struct PrefetchItem {
        int            id;
        PrefetchState* st;
    };

    for (int id = 1; id <= 2; ++id) {
        qv::core::JobDesc pref{};
        pref.lane = qv::core::JobLane::PrefetchAndMip;
        pref.ctx = new PrefetchItem{id, &pref_state};
        pref.run_fn = [](void* p, const bool*) {
            auto* item = static_cast<PrefetchItem*>(p);
            item->st->started.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard<std::mutex> lk(item->st->mu);
                item->st->order.push_back(item->id);
            }
            item->st->cv.notify_all();
        };
        pref.cleanup_fn = [](void* p) {
            auto* item = static_cast<PrefetchItem*>(p);
            item->st->cleaned.fetch_add(1, std::memory_order_relaxed);
            delete item;
        };
        ASSERT_TRUE(sched->Submit(pref));
    }

    // While Lane 0 is inflight, PrefetchAndMip jobs must remain blocked.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(pref_state.started.load(std::memory_order_acquire), 0);

    {
        std::lock_guard<std::mutex> lk(gate.mu);
        gate.release = true;
    }
    gate.cv.notify_one();

    {
        std::unique_lock<std::mutex> lk(pref_state.mu);
        ASSERT_TRUE(pref_state.cv.wait_for(lk, std::chrono::seconds(2),
                                           [&]() { return pref_state.order.size() == 2u; }));
    }
    sched->WaitAllIdle();

    const std::vector<int> expected = {1, 2};
    EXPECT_EQ(pref_state.order, expected);
    EXPECT_EQ(pref_state.cleaned.load(std::memory_order_acquire), 2);
}

} // namespace
