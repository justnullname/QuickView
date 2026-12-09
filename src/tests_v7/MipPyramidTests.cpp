#include "qv_codecs/decoder.h"
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_core/tile_scheduler.h"
#include "qv_pal/platform.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

namespace {

using namespace qv::core;

TEST(MipPyramidTests, MonotonicStateMachineNeverDowngradesReadyOrResident) {
    auto pyr = CreateMipPyramid(nullptr, 64);
    pyr->Reset(21057, 17915, 1u);
    pyr->SetBasePreviewRatio(0.125f);

    const TileKey k{2, 3, 0};
    EXPECT_EQ(pyr->GetTileState(k), TileState::Empty);

    // Queue via PlanVisibleRequests or direct transitions.
    pyr->MarkTileDecoding(k, 1u);
    EXPECT_EQ(pyr->GetTileState(k), TileState::Decoding);

    // Cancel during Decoding safely returns to Empty.
    pyr->MarkTileCancelSafe(k, 1u);
    EXPECT_EQ(pyr->GetTileState(k), TileState::Empty);

    // Advance to CpuReady; cancel MUST NOT downgrade it back to Empty.
    pyr->MarkTileDecoding(k, 1u);
    pyr->MarkTileCpuReady(k, 1u, reinterpret_cast<void*>(0x1000));
    EXPECT_EQ(pyr->GetTileState(k), TileState::CpuReady);
    pyr->MarkTileCancelSafe(k, 1u);
    EXPECT_EQ(pyr->GetTileState(k), TileState::CpuReady);

    // Advance to GpuResident; cancel MUST NOT downgrade it back to Empty.
    const TileAtlasSlot slot{0, 1, 2, true};
    pyr->MarkTileGpuResident(k, 1u, slot);
    EXPECT_EQ(pyr->GetTileState(k), TileState::GpuResident);
    pyr->MarkTileCancelSafe(k, 1u);
    EXPECT_EQ(pyr->GetTileState(k), TileState::GpuResident);

    // Stale generation updates are ignored.
    pyr->MarkTileDecoding(TileKey{4, 5, 0}, 99u);
    EXPECT_EQ(pyr->GetTileState(TileKey{4, 5, 0}), TileState::Empty);
}

TEST(MipPyramidTests, SpiralPriorityAndPrefetchPenaltyOrdering) {
    auto pyr = CreateMipPyramid(nullptr, 512);
    // 8192x8192 -> 16x16 tiles at LOD 0.
    pyr->Reset(8192, 8192, 1u);
    pyr->SetBasePreviewRatio(0.125f);

    ViewportRectNorm vp{};
    vp.left = 0.25f;
    vp.top = 0.25f;
    vp.right = 0.75f;
    vp.bottom = 0.75f;
    vp.scale_x = 1.0f;
    vp.scale_y = 1.0f;

    std::vector<TileRequest> reqs(256);
    const uint32_t count = pyr->PlanVisibleRequests(vp, reqs);
    ASSERT_GT(count, 16u);
    reqs.resize(count);

    // Verify monotonically non-increasing priority scores (highest priority first).
    for (size_t i = 1; i < reqs.size(); ++i) {
        EXPECT_GE(reqs[i - 1].priority_score, reqs[i].priority_score);
    }

    // Visible tiles must have positive priority; off-screen prefetch ring must have <= kPrefetchRingPenalty + margin.
    bool saw_visible = false;
    bool saw_prefetch = false;
    int32_t min_visible_score = INT32_MAX;
    int32_t max_prefetch_score = INT32_MIN;
    for (const auto& r : reqs) {
        if (r.priority_score > kPrefetchRingPenalty / 2) {
            saw_visible = true;
            min_visible_score = std::min(min_visible_score, r.priority_score);
        } else {
            saw_prefetch = true;
            max_prefetch_score = std::max(max_prefetch_score, r.priority_score);
        }
    }
    EXPECT_TRUE(saw_visible);
    EXPECT_TRUE(saw_prefetch);
    EXPECT_GT(min_visible_score, max_prefetch_score);

    // First tile should be near the viewport center (tile ~7..8, ~7..8).
    EXPECT_GE(reqs[0].key.x, 6u);
    EXPECT_LE(reqs[0].key.x, 9u);
    EXPECT_GE(reqs[0].key.y, 6u);
    EXPECT_LE(reqs[0].key.y, 9u);
}

TEST(MipPyramidTests, ParentFallbackResolvesUpPyramid) {
    auto pyr = CreateMipPyramid(nullptr, 64);
    pyr->Reset(4096, 4096, 1u);

    const TileKey parent{1, 1, 2};
    const TileAtlasSlot expected{3, 4, 5, true};
    pyr->MarkTileGpuResident(parent, 1u, expected);

    // Child at LOD 0 (x=4..7, y=4..7) maps to (1,1,2) after 2 right shifts.
    uint8_t resolved_lod = 0xFF;
    const TileAtlasSlot got = pyr->ResolveWithFallback(TileKey{5, 6, 0}, &resolved_lod);
    EXPECT_TRUE(got.valid);
    EXPECT_EQ(resolved_lod, 2u);
    EXPECT_EQ(got.atlas_slice, expected.atlas_slice);
    EXPECT_EQ(got.tile_x, expected.tile_x);
    EXPECT_EQ(got.tile_y, expected.tile_y);
}

TEST(MipPyramidTests, EvictionToNinetyPercentWithGovernorNoDeadlock) {
    auto gov = CreateMemoryBudgetGovernor();
    // 16 GiB RAM -> CpuTilePool cap is 128 MiB, GpuVramPool cap is min(25% VRAM, 512 MiB).
    // Use small VRAM (40 MiB -> 25% = 10 MiB = 10 tiles) to force synchronous eviction via Governor.
    gov->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 40ull * 1024ull * 1024ull);

    // Also test pyramid's own 90% watermark with max_resident_tiles = 20.
    auto pyr = CreateMipPyramid(gov.get(), 20);
    pyr->Reset(16384, 16384, 1u);

    std::atomic<uint32_t> cpu_releases{0};
    pyr->SetCpuTileReleaseCallback(
        [](void* ctx, void* slot) {
            (void)slot;
            static_cast<std::atomic<uint32_t>*>(ctx)->fetch_add(1u, std::memory_order_relaxed);
        },
        &cpu_releases);

    // Push 25 GPU-resident tiles -> triggers eviction both via Governor and 90% watermark without deadlock.
    for (uint32_t i = 0; i < 25u; ++i) {
        const TileKey k{i % 16u, i / 16u, 0};
        pyr->MarkTileCpuReady(k, 1u, reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000u + i * 16u)));
        pyr->MarkTileGpuResident(k, 1u, TileAtlasSlot{0, static_cast<uint16_t>(i % 8u), static_cast<uint16_t>(i / 8u), true});
    }

    EXPECT_LE(pyr->ResidentTileCount(), 20u);
    EXPECT_EQ(cpu_releases.load(), 25u);

    std::vector<TileEvictionRecord> evicted(32);
    const uint32_t ev_count = pyr->PopEvictedGpuTiles(evicted);
    EXPECT_GT(ev_count, 0u);
    for (uint32_t i = 0; i < ev_count; ++i) {
        EXPECT_TRUE(evicted[i].was_gpu_resident);
    }

    // Governor stats must remain bounded (no leak/underflow).
    const DomainBudget gpu_stats = gov->GetStats(BudgetDomain::GpuVramPool);
    EXPECT_LE(gpu_stats.current_bytes, gpu_stats.hard_cap_bytes);
}

TEST(MipPyramidTests, TileSchedulerCapsEightUploadsPerFrameAndHandlesPauseAndRetry) {
    auto pyr = CreateMipPyramid(nullptr, 64);
    auto sched = CreateTileScheduler(std::move(pyr));
    sched->Reset(8192, 8192, 1u, 0.125f);

    // Mark 15 tiles CpuReady.
    for (uint32_t i = 0; i < 15u; ++i) {
        sched->Pyramid().MarkTileCpuReady(TileKey{i, 0, 0}, 1u, reinterpret_cast<void*>(static_cast<uintptr_t>(0x2000u + i)));
    }

    // When paused (e.g. context menu open), zero uploads occur.
    sched->SetUploadPaused(true);
    uint32_t call_count = 0;
    auto ok_upload = [](void* ctx, const CpuReadyTile& t) -> TileUploadResult {
        auto* cnt = static_cast<uint32_t*>(ctx);
        (*cnt)++;
        return TileUploadResult{true, TileAtlasSlot{0, static_cast<uint16_t>(t.key.x), 0, true}};
    };
    EXPECT_EQ(sched->PumpGpuUploads(ok_upload, &call_count), 0u);
    EXPECT_EQ(call_count, 0u);

    // Unpause: first frame uploads strictly <= 8 tiles (even if caller asks for 16).
    sched->SetUploadPaused(false);
    const uint32_t batch1 = sched->PumpGpuUploads(ok_upload, &call_count, 16u);
    EXPECT_EQ(batch1, kMaxTileUploadsPerFrame);
    EXPECT_EQ(call_count, kMaxTileUploadsPerFrame);

    // Simulate upload failure on next frame -> tiles are re-queued, not lost or downgraded.
    auto fail_upload = [](void* ctx, const CpuReadyTile& t) -> TileUploadResult {
        (void)ctx; (void)t;
        return TileUploadResult{false, {}};
    };
    EXPECT_EQ(sched->PumpGpuUploads(fail_upload, nullptr), 0u);

    // Retry succeeds for remaining 7 tiles.
    const uint32_t batch2 = sched->PumpGpuUploads(ok_upload, &call_count);
    EXPECT_EQ(batch2, 7u);
    EXPECT_EQ(call_count, 15u);
}

TEST(MipPyramidTests, ConcurrentCancelAndStateTransitionsAreThreadSafe) {
    auto pyr = CreateMipPyramid(nullptr, 256);
    pyr->Reset(16384, 16384, 1u);
    pyr->SetBasePreviewRatio(0.0625f);

    std::thread worker([&]() {
        for (uint32_t iter = 0; iter < 128u; ++iter) {
            const TileKey k{iter % 16u, (iter / 16u) % 16u, 0};
            pyr->MarkTileDecoding(k, 1u);
            if ((iter & 1u) == 0u) {
                pyr->MarkTileCpuReady(k, 1u, nullptr);
                pyr->MarkTileGpuResident(k, 1u, TileAtlasSlot{0, static_cast<uint16_t>(k.x), static_cast<uint16_t>(k.y), true});
            } else {
                pyr->MarkTileCancelSafe(k, 1u);
            }
        }
    });

    for (uint32_t i = 0; i < 128u; ++i) {
        const TileKey k{i % 16u, (i / 16u) % 16u, 0};
        pyr->MarkTileCancelSafe(k, 1u);
        uint8_t lod = 0;
        (void)pyr->ResolveWithFallback(k, &lod);
    }
    worker.join();

    // Every even tile that reached GpuResident must remain GpuResident (monotonic guarantee).
    EXPECT_EQ(pyr->GetTileState(TileKey{0, 0, 0}), TileState::GpuResident);
    EXPECT_EQ(pyr->GetTileState(TileKey{2, 0, 0}), TileState::GpuResident);
}

TEST(MipPyramidTests, JobSchedulerLaneCancelFiresOnBumpGeneration) {
    auto sched = CreateJobScheduler(2);
    ASSERT_NE(sched, nullptr);
    struct Ctx {
        std::atomic<bool> started{false};
        std::atomic<bool> saw_cancel{false};
    } ctx;

    const uint64_t g1 = sched->BumpGeneration(JobLane::PrefetchAndMip);
    JobDesc j{};
    j.lane = JobLane::PrefetchAndMip;
    j.generation_id = g1;
    j.ctx = &ctx;
    j.run_fn = [](void* p, const bool* cancel) {
        auto* c = static_cast<Ctx*>(p);
        c->started.store(true, std::memory_order_release);
        for (int i = 0; i < 400; ++i) {
            if (cancel && *cancel) {
                c->saw_cancel.store(true, std::memory_order_release);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    ASSERT_TRUE(sched->Submit(j));
    for (int i = 0; i < 200 && !ctx.started.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(ctx.started.load(std::memory_order_acquire));
    (void)sched->BumpGeneration(JobLane::PrefetchAndMip);
    sched->WaitAllIdle();
    EXPECT_TRUE(ctx.saw_cancel.load(std::memory_order_acquire));
}

TEST(MipPyramidTests, Tier1WebpAndTier2JpegDecodeRegionAndDedicatedVmem) {
    auto plat = qv::pal::CreateWin32Platform();
    ASSERT_NE(plat, nullptr);
    const auto mem = qv::pal::QueryHardwareMemory();
    EXPECT_GT(mem.avail_ram_bytes, 0ull);
    EXPECT_GT(mem.avail_pagefile_bytes, 0ull);

    void* vbuf = qv::pal::AllocDedicatedVirtualBytes(64u * 1024u);
    ASSERT_NE(vbuf, nullptr);
    qv::pal::FreeDedicatedVirtualBytes(vbuf);

    const std::string jpg_path = std::string(QV_TEST_IMG_DIR) + "/tile/noirlab2424a.jpg";
    if (auto src = plat->OpenByteSource(jpg_path, true)) {
        auto jdec = qv::codecs::CreateJpegDecoder();
        qv::codecs::RegionRequest rr{};
        rr.norm_rect[0] = 0.25f; rr.norm_rect[1] = 0.25f;
        rr.norm_rect[2] = 0.50f; rr.norm_rect[3] = 0.50f;
        rr.dst_width = 512; rr.dst_height = 512;
        auto res = jdec->DecodeRegion(*src, rr);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->width, 512u);
        EXPECT_EQ(res->height, 512u);
    }

    const std::string webp_path = std::string(QV_TEST_IMG_DIR) + "/zoltan-tasi-CLJeQCr2F_A-unsplash.webp";
    if (auto src = plat->OpenByteSource(webp_path, true)) {
        auto wdec = qv::codecs::CreateWebPDecoder();
        qv::codecs::RegionRequest rr{};
        rr.norm_rect[0] = 0.1f; rr.norm_rect[1] = 0.1f;
        rr.norm_rect[2] = 0.6f; rr.norm_rect[3] = 0.6f;
        rr.dst_width = 256; rr.dst_height = 256;
        auto res = wdec->DecodeRegion(*src, rr);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->width, 256u);
        EXPECT_EQ(res->height, 256u);
    }
}

} // namespace
