#include "qv_core/memory_governor.h"
#include "qv_pal/platform.h"
#include <gtest/gtest.h>
#include <atomic>
#include <cstdint>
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

} // namespace
