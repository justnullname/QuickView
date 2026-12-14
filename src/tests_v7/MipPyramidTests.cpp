#include "viewer_titan_bridge.h"
#include "qv_codecs/decoder.h"
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_core/tile_scheduler.h"
#include "qv_core/titan_policy.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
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

TEST(MipPyramidTests, DynamicTileAtlasCapacityAnd128SlotLruZeroMissing) {
    auto gov = CreateMemoryBudgetGovernor();
    // iGPU budget (<= 384 MiB) -> 128 slots (128 MiB).
    gov->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 256ull * 1024ull * 1024ull);
    auto rhi_igpu = qv::rhi::CreateD3D11RhiDevice(gov.get());
    ASSERT_NE(rhi_igpu, nullptr);
    const uint32_t igpu_cap = rhi_igpu->TileAtlasCapacity();
    EXPECT_EQ(igpu_cap, 128u);

    // dGPU budget (> 384 MiB) -> 256 slots (256 MiB).
    gov->UpdateGpuVramBudget(8ull * 1024ull * 1024ull * 1024ull, 8ull * 1024ull * 1024ull * 1024ull);
    EXPECT_EQ(rhi_igpu->TileAtlasCapacity(), 256u);

    // Bind MipPyramid capacity dynamically to 128 slots and cycle 300 tiles with simulated slot pool.
    auto pyr = CreateMipPyramid(nullptr, 64u);
    pyr->SetMaxResidentTiles(igpu_cap);
    EXPECT_EQ(pyr->MaxResidentTiles(), 128u);
    pyr->Reset(16384u, 16384u, 1u);

    std::vector<bool> slot_used(igpu_cap, false);
    auto alloc_slot = [&]() -> TileAtlasSlot {
        for (uint32_t i = 0; i < igpu_cap; ++i) {
            if (!slot_used[i]) {
                slot_used[i] = true;
                return TileAtlasSlot{
                    static_cast<uint16_t>(i / 16u),
                    static_cast<uint16_t>((i % 16u) % 4u),
                    static_cast<uint16_t>((i % 16u) / 4u),
                    true};
            }
        }
        return TileAtlasSlot{};
    };
    auto drain_evictions = [&]() {
        TileEvictionRecord recs[64]{};
        for (;;) {
            const uint32_t n = pyr->PopEvictedGpuTiles(recs);
            if (n == 0u) break;
            for (uint32_t i = 0; i < n; ++i) {
                if (recs[i].was_gpu_resident && recs[i].atlas_slot.valid) {
                    const uint32_t idx = static_cast<uint32_t>(recs[i].atlas_slot.atlas_slice) * 16u +
                                         static_cast<uint32_t>(recs[i].atlas_slot.tile_y) * 4u +
                                         static_cast<uint32_t>(recs[i].atlas_slot.tile_x);
                    ASSERT_LT(idx, igpu_cap);
                    slot_used[idx] = false;
                }
            }
        }
    };

    for (uint32_t i = 0; i < 300u; ++i) {
        drain_evictions();
        const TileAtlasSlot slot = alloc_slot();
        ASSERT_TRUE(slot.valid) << "Slot exhaustion at tile " << i;
        const TileKey k{i % 32u, i / 32u, 0};
        pyr->MarkTileGpuResident(k, 1u, slot);
        drain_evictions();
    }

    EXPECT_LE(pyr->ResidentTileCount(), igpu_cap);
    std::vector<ResidentTileSnapshot> snap;
    pyr->SnapshotGpuResidentTiles(snap);
    EXPECT_EQ(snap.size(), pyr->ResidentTileCount());

    // The most recently uploaded 64 tiles must be 100% resident (zero missing).
    for (uint32_t i = 236u; i < 300u; ++i) {
        const TileKey k{i % 32u, i / 32u, 0};
        EXPECT_EQ(pyr->GetTileState(k), TileState::GpuResident);
    }
}

TEST(MipPyramidTests, Over32VisibleTilesZeroQueuedLeakAndMultiBatchRepump100Percent) {
    auto pyr = CreateMipPyramid(nullptr, 256u);
    // 16384x16384 -> 32x32 tiles at LOD 0.
    pyr->Reset(16384u, 16384u, 1u);
    pyr->SetBasePreviewRatio(0.0625f);

    // Viewport covers tiles [4..11] x [4..11] = 64 visible tiles (> 32).
    ViewportRectNorm vp{};
    vp.left = 0.125f;
    vp.top = 0.125f;
    vp.right = 0.375f;
    vp.bottom = 0.375f;
    vp.scale_x = 1.0f;
    vp.scale_y = 1.0f;

    const auto st0 = pyr->QueryVisibleTileStats(vp);
    EXPECT_EQ(st0.total_visible, 64u);
    EXPECT_EQ(st0.resident_visible, 0u);
    EXPECT_EQ(st0.empty_visible, 64u);

    // First batch capped at 32 requests: remaining 32 visible tiles MUST stay Empty (zero Queued leak!).
    TileRequest reqs[32]{};
    const uint32_t n1 = pyr->PlanVisibleRequests(vp, reqs);
    ASSERT_EQ(n1, 32u);

    uint32_t queued_vis = 0u, empty_vis = 0u;
    for (uint32_t ty = 4u; ty < 12u; ++ty) {
        for (uint32_t tx = 4u; tx < 12u; ++tx) {
            const TileState s = pyr->GetTileState(TileKey{tx, ty, 0});
            if (s == TileState::Queued) ++queued_vis;
            else if (s == TileState::Empty) ++empty_vis;
        }
    }
    EXPECT_EQ(queued_vis, 32u);
    EXPECT_EQ(empty_vis, 32u);

    // Multi-batch repump until all 64 visible tiles are GpuResident.
    uint32_t slot_seq = 0u;
    for (uint32_t i = 0; i < n1; ++i) {
        pyr->MarkTileGpuResident(reqs[i].key, 1u, TileAtlasSlot{static_cast<uint16_t>(slot_seq / 16u),
                                                               static_cast<uint16_t>((slot_seq % 16u) % 4u),
                                                               static_cast<uint16_t>((slot_seq % 16u) / 4u), true});
        ++slot_seq;
    }

    for (int round = 0; round < 8; ++round) {
        const auto cur = pyr->QueryVisibleTileStats(vp);
        if (cur.resident_visible >= cur.total_visible) break;
        const uint32_t n = pyr->PlanVisibleRequests(vp, reqs);
        ASSERT_GT(n, 0u);
        for (uint32_t i = 0; i < n; ++i) {
            pyr->MarkTileGpuResident(reqs[i].key, 1u, TileAtlasSlot{static_cast<uint16_t>(slot_seq / 16u),
                                                                   static_cast<uint16_t>((slot_seq % 16u) % 4u),
                                                                   static_cast<uint16_t>((slot_seq % 16u) / 4u), true});
            ++slot_seq;
        }
    }

    const auto st_final = pyr->QueryVisibleTileStats(vp);
    EXPECT_EQ(st_final.total_visible, 64u);
    EXPECT_EQ(st_final.resident_visible, 64u);
    EXPECT_EQ(st_final.empty_visible, 0u);
}

TEST(MipPyramidTests, Tier3JxlMasterAtomicCancelRespondsUnder200Ms) {
    auto plat = qv::pal::CreateWin32Platform();
    ASSERT_NE(plat, nullptr);
    const std::string jxl_path = std::string(QV_TEST_IMG_DIR) + "/tile/noirlab2424a.jxl";
    auto src = plat->OpenByteSource(jxl_path, true);
    if (!src) {
        GTEST_SKIP() << "377MP JXL test asset not present: " << jxl_path;
    }

    bool cancel_flag = false;
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    qv::codecs::DecodeError err = qv::codecs::DecodeError::CorruptData;

    std::thread worker([&]() {
        started.store(true, std::memory_order_release);
        auto dec = qv::codecs::CreateJxlDecoder();
        qv::codecs::DecodeRequest req{};
        req.target_max_edge = 0u;
        req.fast_first_frame_preview = false;
        req.allow_yuv_output = false;
        req.cancel_flag = &cancel_flag;
        auto res = dec->Decode(*src, req);
        if (!res.has_value()) err = res.error();
        finished.store(true, std::memory_order_release);
    });

    while (!started.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // Let the 377MP JXL full decode enter the streaming loop, then trigger atomic cancel.
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const auto t0 = std::chrono::steady_clock::now();
    std::atomic_ref<bool>(cancel_flag).store(true, std::memory_order_release);

    worker.join();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_TRUE(finished.load(std::memory_order_acquire));
    EXPECT_EQ(err, qv::codecs::DecodeError::Cancelled);
    EXPECT_LT(elapsed_ms, 200) << "JXL Master atomic cancel took " << elapsed_ms << " ms";
}

TEST(MipPyramidTests, TitanPolicyEarlyTriggerThresholdsAndSchedulerAlignment) {
    const float base_ratio = 4096.0f / 21057.0f; // ~0.1945
    // Tier 1 (TIFF/WebP) & Tier 2 (JPEG): trigger at 0.80x base resolution.
    EXPECT_FLOAT_EQ(TitanTriggerScaleMultiplier(1u), 0.80f);
    EXPECT_FLOAT_EQ(TitanTriggerScaleMultiplier(2u), 0.80f);
    EXPECT_FALSE(ShouldTriggerTitanTiles(base_ratio * 0.79f, base_ratio, 1u));
    EXPECT_TRUE(ShouldTriggerTitanTiles(base_ratio * 0.81f, base_ratio, 1u));
    EXPECT_FALSE(ShouldTriggerTitanTiles(base_ratio * 0.79f, base_ratio, 2u));
    EXPECT_TRUE(ShouldTriggerTitanTiles(base_ratio * 0.81f, base_ratio, 2u));

    // Tier 3 (JXL/PNG): trigger at 0.90x base resolution; cold-boot fit (~0.30x) never triggers.
    EXPECT_FLOAT_EQ(TitanTriggerScaleMultiplier(3u), 0.90f);
    EXPECT_FALSE(ShouldTriggerTitanTiles(base_ratio * 0.30f, base_ratio, 3u));
    EXPECT_FALSE(ShouldTriggerTitanTiles(base_ratio * 0.89f, base_ratio, 3u));
    EXPECT_TRUE(ShouldTriggerTitanTiles(base_ratio * 0.91f, base_ratio, 3u));

    // Verify TileScheduler actually produces requests at 0.85x base_ratio when reset with 0.80x multiplier.
    auto sched = CreateTileScheduler(CreateMipPyramid(nullptr, 128u));
    sched->Reset(21057u, 17915u, 1u, base_ratio * TitanTriggerScaleMultiplier(1u));
    ViewportRectNorm vp{0.25f, 0.25f, 0.75f, 0.75f, base_ratio * 0.85f, base_ratio * 0.85f, 0.0f, 0.0f};
    TileRequest reqs[32]{};
    const auto step = sched->UpdateViewport(vp, reqs);
    EXPECT_GT(step.planned_count, 0u);
}

TEST(MipPyramidTests, TitanPolicyMemoryReserveSurvivalCircuitBreakerAndJpegMaster) {
    constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;
    const uint64_t master_377mp = 21057ull * 17915ull * 4ull; // ~1.41 GiB

    // Survival floor = 1.5 GiB.
    EXPECT_FALSE(IsSystemMemorySurvivalOk(kTitanSurvivalFloorBytes - 1ull));
    EXPECT_TRUE(IsSystemMemorySurvivalOk(kTitanSurvivalFloorBytes));

    // 2.5 GiB OS reserve: 5.0 GiB avail passes (leaves ~3.59 GiB); 3.5 GiB avail rejects (leaves < 2.5 GiB).
    EXPECT_TRUE(CheckTitanMasterMemoryBudget(master_377mp, 5ull * kGiB, 10ull * kGiB));
    EXPECT_FALSE(CheckTitanMasterMemoryBudget(master_377mp, 3584ull * kTitanMiB, 10ull * kGiB));
    EXPECT_FALSE(CheckTitanMasterMemoryBudget(master_377mp, 1400ull * kTitanMiB, 10ull * kGiB));
    EXPECT_FALSE(CheckTitanMasterMemoryBudget(master_377mp, 8ull * kGiB, 1ull * kGiB));

    // Giant (>100MP) JPEG routes 1:1 (LOD 0) to Master, keeps coarse LODs (>=1) on Tier 2 with bounded concurrency.
    const uint64_t px_377mp = 21057ull * 17915ull;
    EXPECT_TRUE(ShouldUseJpegMasterForLod(px_377mp, 0u, false));
    EXPECT_FALSE(ShouldUseJpegMasterForLod(px_377mp, 1u, false));
    EXPECT_TRUE(ShouldUseJpegMasterForLod(12'000'000ull, 2u, true));
    EXPECT_LE(ComputeTier2JpegConcurrency(10528u, 8958u, 6ull * kGiB, 16u), 4u);
    EXPECT_EQ(ComputeTier2JpegConcurrency(10528u, 8958u, 2ull * kGiB, 16u), 1u);

    // Verify memory_guard_fn circuit-breaker immediately aborts PNG decode with BudgetExceeded.
    auto plat = qv::pal::CreateWin32Platform();
    ASSERT_NE(plat, nullptr);
    const std::string png_path = std::string(QV_TEST_IMG_DIR) + "/tile/ss-20260901-164733.png";
    if (auto src = plat->OpenByteSource(png_path, true)) {
        auto dec = qv::codecs::CreateWuffsDecoder();
        qv::codecs::DecodeRequest req{};
        req.allow_giant_master = true;
        req.memory_guard_fn = [](void*) noexcept -> bool { return false; };
        auto res = dec->Decode(*src, req);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::BudgetExceeded);
    }
}

} // namespace

namespace qv::app {
struct ViewerTitanBridgeTestAccessor {
    static void SetDec(ViewerTitanBridge& b, uint32_t v) noexcept { b.decoding_count_.store(v, std::memory_order_release); }
    static uint32_t DecVal(const ViewerTitanBridge& b) noexcept { return b.decoding_count_.load(std::memory_order_acquire); }
    static void Dec(ViewerTitanBridge& b) noexcept { b.DecrementDecodingCount(); }
    static void SetTier(ViewerTitanBridge& b, TitanTier t) noexcept { b.tier_.store(t, std::memory_order_release); }
    static void Start(ViewerTitanBridge& b, uint64_t g, qv::pal::IPlatform& p, qv::codecs::CodecRegistry& c) { b.path_utf8_ = "m.png"; b.logical_w_ = 64u; b.logical_h_ = 64u; b.generation_ = g; b.StartMasterBuildAsync(p, c, nullptr, 0u); }
    static void Release(ViewerTitanBridge& b) noexcept { b.ReleaseMasterBuffer(); b.ReapFinishedMasters(true); }
    static bool Failed(const ViewerTitanBridge& b) noexcept { return b.master_state_ && b.master_state_->failed.load(std::memory_order_acquire); }
    static void SetFailed(ViewerTitanBridge& b, bool v) noexcept { if (b.master_state_) b.master_state_->failed.store(v, std::memory_order_release); }
    static void SetMemGuard(ViewerTitanBridge& b, bool (*fn)(void*), void* ctx) noexcept { b.master_mem_guard_fn_ = fn; b.master_mem_guard_ctx_ = ctx; }
    static bool FrameValid(const ViewerTitanBridge& b) noexcept { std::lock_guard<std::mutex> lk(b.master_state_->mtx); return b.master_state_->frame.IsValid(); }
    static uint8_t BaseMinLod(const ViewerTitanBridge& b) noexcept { return b.base_min_lod_; }
};
} // namespace qv::app

namespace {
TEST(MipPyramidTests, TitanBridgeDecodingCountAndMasterCompletionRaceSafety) {
    using Acc = qv::app::ViewerTitanBridgeTestAccessor;
    qv::app::ViewerTitanBridge bridge(nullptr);
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&, i]() { while (!stop.load(std::memory_order_acquire)) { Acc::Dec(bridge); Acc::SetTier(bridge, (i & 1) ? qv::app::TitanTier::Tier2_FreqCrop : qv::app::TitanTier::Tier3_FullStream); (void)bridge.ActiveTier(); } });
    }
    for (int iter = 0; iter < 2000; ++iter) { Acc::SetDec(bridge, 3u); EXPECT_LE(Acc::DecVal(bridge), 3u); Acc::SetDec(bridge, 0u); EXPECT_LE(Acc::DecVal(bridge), 3u); }
    stop.store(true, std::memory_order_release);
    for (auto& w : workers) { w.join(); }
    Acc::SetDec(bridge, 0u); Acc::Dec(bridge); EXPECT_EQ(Acc::DecVal(bridge), 0u);
    struct DummySrc final : qv::core::IByteSource {
        uint64_t Size() const noexcept override { return 16u; } bool IsMapped() const noexcept override { return false; }
        std::span<const uint8_t> MappedView() const noexcept override { return {}; } size_t ReadAt(uint64_t, std::span<uint8_t>) noexcept override { return 0u; }
    };
    struct MockPlat final : qv::pal::IPlatform {
        bool IsPackagedMsix() const noexcept override { return false; } bool IsPortableMode() const noexcept override { return true; }
        std::string ExeDirUtf8() const override { return {}; } std::string ConfigPathUtf8() const override { return {}; }
        std::unique_ptr<qv::core::IByteSource> OpenByteSource(std::string_view, bool) override { return std::make_unique<DummySrc>(); }
        bool IsCloudPlaceholder(std::string_view) const noexcept override { return false; } void UpdateImeAnchor(void*, const qv::pal::ImeAnchor&) noexcept override {}
        qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override { return *reinterpret_cast<qv::rhi::IGlyphRasterizer*>(1); }
        qv::pal::IFallbackRasterizer& FallbackRasterizer() noexcept override { return *reinterpret_cast<qv::pal::IFallbackRasterizer*>(1); }
    } plat;
    struct MockCodecs final : qv::codecs::CodecRegistry {
        std::atomic<bool> ok{true};
        void RegisterDecoder(std::unique_ptr<qv::codecs::IDecoder>, int) override {} qv::codecs::ProbeInfo DetectAndProbe(qv::core::IByteSource&, std::string_view) override { return {}; }
        std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> DecodeAuto(qv::core::IByteSource&, std::string_view, const qv::codecs::DecodeRequest&) override { return ok.load(std::memory_order_acquire) ? std::expected<qv::core::PixelFrame, qv::codecs::DecodeError>(qv::core::AllocateBgra8Frame(64u, 64u)) : std::unexpected(qv::codecs::DecodeError::CorruptData); }
        std::expected<std::unique_ptr<qv::codecs::IAnimationDecoder>, qv::codecs::DecodeError> CreateAnimationDecoder(qv::core::IByteSource&, std::string_view) override { return std::unexpected(qv::codecs::DecodeError::UnsupportedFormat); }
    } codecs;
    for (uint64_t r = 1u; r <= 40u; ++r) {
        codecs.ok.store((r & 1u) == 0u, std::memory_order_release); Acc::Start(bridge, r, plat, codecs);
        if ((r % 3u) == 0u) { std::this_thread::yield(); }
        Acc::Release(bridge);
        EXPECT_FALSE(bridge.IsMasterReady()); EXPECT_FALSE(bridge.IsMasterBuilding()); EXPECT_FALSE(Acc::Failed(bridge)); EXPECT_FALSE(Acc::FrameValid(bridge));
    }
}

TEST(MipPyramidTests, SparseTempMmfAllocFreeFallbackAndZeroResidue) {
    const uint64_t free_bytes = qv::pal::QueryTempDirFreeBytes();
    EXPECT_GT(free_bytes, 0ull);

    auto count_qv_temp_files = []() -> size_t {
        size_t cnt = 0;
        std::error_code ec;
        const auto tmp = std::filesystem::temp_directory_path(ec);
        if (ec) return 0;
        for (const auto& ent : std::filesystem::directory_iterator(tmp, ec)) {
            if (ec) break;
            const auto name = ent.path().filename().string();
            if (name.rfind("QuickView_v7_", 0) == 0 && name.size() > 5 &&
                name.compare(name.size() - 5, 5, ".bgra") == 0) {
                ++cnt;
            }
        }
        return cnt;
    };

    const size_t before_cnt = count_qv_temp_files();

    // 1. Normal Sparse Temp-MMF allocation & read/write/free -> 0 temp file residue.
    bool used_mmf = false;
    constexpr size_t kAllocBytes = 4u * 1024u * 1024u;
    void* ptr = qv::pal::AllocSparseTempMmfBytes(kAllocBytes, 64ull * 1024ull * 1024ull, &used_mmf);
    ASSERT_NE(ptr, nullptr);
    EXPECT_TRUE(used_mmf);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % 64u, 0u);
    auto* bytes = static_cast<uint8_t*>(ptr);
    bytes[0] = 0x5Au;
    bytes[kAllocBytes / 2u] = 0xA5u;
    bytes[kAllocBytes - 1u] = 0x3Cu;
    EXPECT_EQ(bytes[0], 0x5Au);
    EXPECT_EQ(bytes[kAllocBytes / 2u], 0xA5u);
    EXPECT_EQ(bytes[kAllocBytes - 1u], 0x3Cu);
    qv::pal::FreeSparseTempMmfBytes(ptr);
    EXPECT_EQ(count_qv_temp_files(), before_cnt);

    // 2. Disk-insufficient reserve forces clean fallback to VirtualAlloc (used_mmf == false).
    bool fallback_mmf = true;
    void* fb = qv::pal::AllocSparseTempMmfBytes(64u * 1024u, UINT64_MAX, &fallback_mmf);
    ASSERT_NE(fb, nullptr);
    EXPECT_FALSE(fallback_mmf);
    std::memset(fb, 0x77, 64u * 1024u);
    EXPECT_EQ(static_cast<uint8_t*>(fb)[65535], 0x77u);
    qv::pal::FreeSparseTempMmfBytes(fb);
    EXPECT_EQ(count_qv_temp_files(), before_cnt);

    // 3. File-backed MMF budget policy: 377MP (1.41 GiB) passes at 3.2 GiB AvailPhys when %TEMP% has space,
    // rejects at 2.0 GiB AvailPhys, and falls back to strict anonymous budget when %TEMP% lacks space.
    constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;
    const uint64_t master_377mp = 21057ull * 17915ull * 4ull;
    EXPECT_TRUE(CheckTitanMasterMmfBudget(master_377mp, 3276ull * kTitanMiB, 4ull * kGiB, 10ull * kGiB));
    EXPECT_FALSE(CheckTitanMasterMmfBudget(master_377mp, 2048ull * kTitanMiB, 10ull * kGiB, 10ull * kGiB));
    EXPECT_FALSE(CheckTitanMasterMmfBudget(master_377mp, 3584ull * kTitanMiB, 10ull * kGiB, 1ull * kGiB));
}

TEST(MipPyramidTests, TitanMasterWatchdogTripClearsBuildingWithoutDeadlock) {
    using Acc = qv::app::ViewerTitanBridgeTestAccessor;
    qv::app::ViewerTitanBridge bridge(nullptr);
    bridge.BindImage("giant.jxl", qv::codecs::FormatKind::Jxl, 21057u, 17915u, 2632u, 2239u, nullptr);

    struct DummySrc final : qv::core::IByteSource {
        uint64_t Size() const noexcept override { return 32u; }
        bool IsMapped() const noexcept override { return false; }
        std::span<const uint8_t> MappedView() const noexcept override { return {}; }
        size_t ReadAt(uint64_t, std::span<uint8_t>) noexcept override { return 0u; }
    };
    struct MockPlat final : qv::pal::IPlatform {
        bool IsPackagedMsix() const noexcept override { return false; }
        bool IsPortableMode() const noexcept override { return true; }
        std::string ExeDirUtf8() const override { return {}; }
        std::string ConfigPathUtf8() const override { return {}; }
        std::unique_ptr<qv::core::IByteSource> OpenByteSource(std::string_view, bool) override {
            return std::make_unique<DummySrc>();
        }
        bool IsCloudPlaceholder(std::string_view) const noexcept override { return false; }
        void UpdateImeAnchor(void*, const qv::pal::ImeAnchor&) noexcept override {}
        qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override { return *reinterpret_cast<qv::rhi::IGlyphRasterizer*>(1); }
        qv::pal::IFallbackRasterizer& FallbackRasterizer() noexcept override { return *reinterpret_cast<qv::pal::IFallbackRasterizer*>(1); }
    } plat;
    struct BlockingCodecs final : qv::codecs::CodecRegistry {
        std::atomic<bool> entered{false};
        void RegisterDecoder(std::unique_ptr<qv::codecs::IDecoder>, int) override {}
        qv::codecs::ProbeInfo DetectAndProbe(qv::core::IByteSource&, std::string_view) override { return {}; }
        std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> DecodeAuto(
            qv::core::IByteSource&, std::string_view, const qv::codecs::DecodeRequest& req) override {
            entered.store(true, std::memory_order_release);
            for (int i = 0; i < 400; ++i) {
                if (req.cancel_flag &&
                    std::atomic_ref<bool>(*const_cast<bool*>(req.cancel_flag)).load(std::memory_order_acquire)) {
                    return std::unexpected(qv::codecs::DecodeError::Cancelled);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return std::unexpected(qv::codecs::DecodeError::CorruptData);
        }
        std::expected<std::unique_ptr<qv::codecs::IAnimationDecoder>, qv::codecs::DecodeError> CreateAnimationDecoder(
            qv::core::IByteSource&, std::string_view) override {
            return std::unexpected(qv::codecs::DecodeError::UnsupportedFormat);
        }
    } codecs;

    // Watchdog trips immediately via deterministic memory guard callback.
    std::atomic<bool> allow_mem{true};
    Acc::SetMemGuard(bridge, [](void* ctx) noexcept -> bool {
        return static_cast<std::atomic<bool>*>(ctx)->load(std::memory_order_acquire);
    }, &allow_mem);

    Acc::Start(bridge, 1u, plat, codecs);
    for (int i = 0; i < 200 && !codecs.entered.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(codecs.entered.load(std::memory_order_acquire));
    allow_mem.store(false, std::memory_order_release);

    for (int i = 0; i < 200 && bridge.IsMasterBuilding(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_FALSE(bridge.IsMasterBuilding());
    EXPECT_TRUE(bridge.IsMasterFailed());
    EXPECT_TRUE(bridge.IsMasterRamGuardTripped());
    EXPECT_TRUE(bridge.ConsumeUiStateDirty());
    EXPECT_FALSE(bridge.ConsumeUiStateDirty());
    bridge.ResetMasterFailureIfIdle();
    EXPECT_FALSE(bridge.IsMasterFailed());
    EXPECT_FALSE(bridge.IsMasterRamGuardTripped());

    Acc::Release(bridge);
}

TEST(MipPyramidTests, HardwareAdaptiveTitanPolicyCovers8Gb16GbAndHighRamHosts) {
    constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;
    const uint64_t master_377mp = 21057ull * 17915ull * 4ull; // ~1.41 GiB

    // Survival floor adapts to host RAM class: 8 GB -> 384 MiB, 16 GB -> 768 MiB, 32+ GB -> 1536 MiB.
    EXPECT_EQ(ComputeTitanSurvivalFloorBytes(8ull * kGiB), 384ull * kTitanMiB);
    EXPECT_EQ(ComputeTitanSurvivalFloorBytes(16ull * kGiB), 768ull * kTitanMiB);
    EXPECT_EQ(ComputeTitanSurvivalFloorBytes(32ull * kGiB), 1536ull * kTitanMiB);

    // 8 GB host with tight 1.2 GiB AvailPhys + 6 GiB PageFile + 10 GiB %TEMP%:
    // selects LowRam (1 thread + stripe MMF) and STILL allows opening giant image!
    EXPECT_EQ(SelectTitanMemoryProfile(master_377mp, 8ull * kGiB, 1200ull * kTitanMiB),
              TitanMemoryProfile::LowRam);
    EXPECT_EQ(SelectTitanJxlThreads(TitanMemoryProfile::LowRam, 1200ull * kTitanMiB, 8u), 1u);
    EXPECT_EQ(SelectTitanJxlThreads(TitanMemoryProfile::LowRam, 1800ull * kTitanMiB, 8u), 2u);
    EXPECT_TRUE(CheckTitanMasterAdaptiveBudget(
        master_377mp, 8ull * kGiB, 1200ull * kTitanMiB, 6ull * kGiB, 10ull * kGiB));
    EXPECT_TRUE(CheckTitanPreviewAdaptiveBudget(
        256ull * kTitanMiB, 8ull * kGiB, 1200ull * kTitanMiB, 6ull * kGiB));
    EXPECT_FALSE(CheckTitanMasterAdaptiveBudget(
        master_377mp, 8ull * kGiB, 300ull * kTitanMiB, 6ull * kGiB, 10ull * kGiB));

    // 16 GB host with 3.5 GiB AvailPhys: BalancedRam (<=8 threads + stripe MMF).
    EXPECT_EQ(SelectTitanMemoryProfile(master_377mp, 16ull * kGiB, 3584ull * kTitanMiB),
              TitanMemoryProfile::BalancedRam);
    EXPECT_EQ(SelectTitanJxlThreads(TitanMemoryProfile::BalancedRam, 3584ull * kTitanMiB, 16u), 8u);
    EXPECT_TRUE(CheckTitanMasterAdaptiveBudget(
        master_377mp, 16ull * kGiB, 2560ull * kTitanMiB, 8ull * kGiB, 10ull * kGiB));

    // 32/64 GB host with abundant RAM: HighRam (full threads <=16, pure RAM fast path).
    EXPECT_EQ(SelectTitanMemoryProfile(master_377mp, 32ull * kGiB, 20ull * kGiB),
              TitanMemoryProfile::HighRam);
    EXPECT_EQ(SelectTitanJxlThreads(TitanMemoryProfile::HighRam, 20ull * kGiB, 16u), 16u);
    EXPECT_TRUE(CheckTitanMasterAdaptiveBudget(
        master_377mp, 32ull * kGiB, 20ull * kGiB, 20ull * kGiB, 0ull));

    // Verify FlushAndTrimMmfRange + GuardedJxlDecoder band flush callback invokes cleanly on real JXL.
    bool used_mmf = false;
    void* mmf_ptr = qv::pal::AllocSparseTempMmfBytes(1024u * 1024u, 64ull * kTitanMiB, &used_mmf);
    ASSERT_NE(mmf_ptr, nullptr);
    std::memset(mmf_ptr, 0x33, 1024u * 1024u);
    qv::pal::FlushAndTrimMmfRange(mmf_ptr, 1024u * 1024u);
    EXPECT_EQ(static_cast<uint8_t*>(mmf_ptr)[512u * 1024u], 0x33u);
    qv::pal::FreeSparseTempMmfBytes(mmf_ptr);

    auto plat_real = qv::pal::CreateWin32Platform();
    const std::string small_jxl = std::string(QV_TEST_IMG_DIR) + "/jxl/2022-11-jxl.jxl";
    if (plat_real) {
        if (auto src = plat_real->OpenByteSource(small_jxl, true)) {
            std::atomic<uint32_t> flush_calls{0};
            std::atomic<uint32_t> progress_calls{0};
            std::atomic<float> max_progress{-1.0f};
            struct ProgRec {
                std::atomic<uint32_t>* calls;
                std::atomic<float>* max_p;
            } prec{&progress_calls, &max_progress};
            auto guarded = qv::codecs::CreateGuardedJxlDecoder(qv::codecs::CreateJxlDecoder());
            qv::codecs::DecodeRequest req{};
            req.allow_giant_master = true;
            req.prefer_hdr_fp16 = false;
            req.max_decode_threads = 2u;
            req.flush_range_ctx = &flush_calls;
            req.flush_range_fn = [](void* ctx, void* addr, size_t bytes) noexcept {
                if (addr && bytes > 0u) {
                    static_cast<std::atomic<uint32_t>*>(ctx)->fetch_add(1u, std::memory_order_relaxed);
                }
            };
            req.progress_ctx = &prec;
            req.progress_fn = [](void* ctx, float r) noexcept {
                auto* pr = static_cast<ProgRec*>(ctx);
                pr->calls->fetch_add(1u, std::memory_order_relaxed);
                float cur = pr->max_p->load(std::memory_order_relaxed);
                while (r > cur && !pr->max_p->compare_exchange_weak(cur, r, std::memory_order_relaxed)) {}
            };
            auto res = guarded->Decode(*src, req);
            ASSERT_TRUE(res.has_value());
            EXPECT_GE(flush_calls.load(std::memory_order_acquire), 1u);
            EXPECT_GE(progress_calls.load(std::memory_order_acquire), 2u);
            EXPECT_GE(max_progress.load(std::memory_order_acquire), 0.99f);
        }
    }
}

TEST(MipPyramidTests, Tier3MasterFailureNeverFallsThroughToPerTileDecodeRegion) {
    using Acc = qv::app::ViewerTitanBridgeTestAccessor;
    qv::app::ViewerTitanBridge bridge(nullptr);
    bridge.BindImage("noirlab2424a.jxl", qv::codecs::FormatKind::Jxl, 21057u, 17915u, 2632u, 2239u, nullptr);
    ASSERT_TRUE(bridge.IsActive());
    ASSERT_EQ(bridge.ActiveTier(), qv::app::TitanTier::Tier3_FullStream);
    Acc::SetFailed(bridge, true);

    struct CountingPlat final : qv::pal::IPlatform {
        std::atomic<uint32_t> open_calls{0};
        bool IsPackagedMsix() const noexcept override { return false; }
        bool IsPortableMode() const noexcept override { return true; }
        std::string ExeDirUtf8() const override { return {}; }
        std::string ConfigPathUtf8() const override { return {}; }
        std::unique_ptr<qv::core::IByteSource> OpenByteSource(std::string_view, bool) override {
            open_calls.fetch_add(1u, std::memory_order_relaxed);
            return nullptr;
        }
        bool IsCloudPlaceholder(std::string_view) const noexcept override { return false; }
        void UpdateImeAnchor(void*, const qv::pal::ImeAnchor&) noexcept override {}
        qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override { return *reinterpret_cast<qv::rhi::IGlyphRasterizer*>(1); }
        qv::pal::IFallbackRasterizer& FallbackRasterizer() noexcept override { return *reinterpret_cast<qv::pal::IFallbackRasterizer*>(1); }
    } plat;
    struct UnusedCodecs final : qv::codecs::CodecRegistry {
        std::atomic<uint32_t> decode_calls{0};
        void RegisterDecoder(std::unique_ptr<qv::codecs::IDecoder>, int) override {}
        qv::codecs::ProbeInfo DetectAndProbe(qv::core::IByteSource&, std::string_view) override { return {}; }
        std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> DecodeAuto(
            qv::core::IByteSource&, std::string_view, const qv::codecs::DecodeRequest&) override {
            decode_calls.fetch_add(1u, std::memory_order_relaxed);
            return std::unexpected(qv::codecs::DecodeError::CorruptData);
        }
        std::expected<std::unique_ptr<qv::codecs::IAnimationDecoder>, qv::codecs::DecodeError> CreateAnimationDecoder(
            qv::core::IByteSource&, std::string_view) override {
            return std::unexpected(qv::codecs::DecodeError::UnsupportedFormat);
        }
    } codecs;

    auto sched = CreateJobScheduler(2);
    ViewState view{};
    view.scale = 0.5f; // LOD 1 (< base_min_lod_ == 3)
    bridge.OnViewportSettled(view, 1280u, 720u, plat, codecs, *sched, nullptr, 0u, false);
    sched->WaitAllIdle();

    EXPECT_EQ(plat.open_calls.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(codecs.decode_calls.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(Acc::DecVal(bridge), 0u);
}

TEST(MipPyramidTests, Tier3MasterSkipsBaseResolutionLodAndTriggersSharperLod) {
    using Acc = qv::app::ViewerTitanBridgeTestAccessor;
    qv::app::ViewerTitanBridge bridge(nullptr);
    // 1:8 DC base (2632x2239 for 21057x17915) -> base_min_lod_ == 3.
    bridge.BindImage("noirlab2424a.jxl", qv::codecs::FormatKind::Jxl, 21057u, 17915u, 2632u, 2239u, nullptr);
    ASSERT_EQ(Acc::BaseMinLod(bridge), 3u);

    struct DummySrc final : qv::core::IByteSource {
        uint64_t Size() const noexcept override { return 32u; }
        bool IsMapped() const noexcept override { return false; }
        std::span<const uint8_t> MappedView() const noexcept override { return {}; }
        size_t ReadAt(uint64_t, std::span<uint8_t>) noexcept override { return 0u; }
    };
    struct MockPlat final : qv::pal::IPlatform {
        std::atomic<uint32_t> open_calls{0};
        bool IsPackagedMsix() const noexcept override { return false; }
        bool IsPortableMode() const noexcept override { return true; }
        std::string ExeDirUtf8() const override { return {}; }
        std::string ConfigPathUtf8() const override { return {}; }
        std::unique_ptr<qv::core::IByteSource> OpenByteSource(std::string_view, bool) override {
            open_calls.fetch_add(1u, std::memory_order_relaxed);
            return std::make_unique<DummySrc>();
        }
        bool IsCloudPlaceholder(std::string_view) const noexcept override { return false; }
        void UpdateImeAnchor(void*, const qv::pal::ImeAnchor&) noexcept override {}
        qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override { return *reinterpret_cast<qv::rhi::IGlyphRasterizer*>(1); }
        qv::pal::IFallbackRasterizer& FallbackRasterizer() noexcept override { return *reinterpret_cast<qv::pal::IFallbackRasterizer*>(1); }
    } plat;
    struct CountingCodecs final : qv::codecs::CodecRegistry {
        std::atomic<uint32_t> decode_calls{0};
        void RegisterDecoder(std::unique_ptr<qv::codecs::IDecoder>, int) override {}
        qv::codecs::ProbeInfo DetectAndProbe(qv::core::IByteSource&, std::string_view) override { return {}; }
        std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> DecodeAuto(
            qv::core::IByteSource&, std::string_view, const qv::codecs::DecodeRequest&) override {
            decode_calls.fetch_add(1u, std::memory_order_relaxed);
            return std::unexpected(qv::codecs::DecodeError::CorruptData);
        }
        std::expected<std::unique_ptr<qv::codecs::IAnimationDecoder>, qv::codecs::DecodeError> CreateAnimationDecoder(
            qv::core::IByteSource&, std::string_view) override {
            return std::unexpected(qv::codecs::DecodeError::UnsupportedFormat);
        }
    } codecs;

    auto sched = CreateJobScheduler(2);
    // 12% zoom: > 0.90x * 0.125 (0.1125), but active_lod == 3 == base_min_lod_ -> MUST NOT trigger Master!
    ViewState view_lod3{};
    view_lod3.scale = 0.12f;
    bridge.OnViewportSettled(view_lod3, 1280u, 720u, plat, codecs, *sched, nullptr, 0u, false);
    sched->WaitAllIdle();
    EXPECT_FALSE(bridge.IsMasterBuilding());
    EXPECT_FALSE(bridge.IsMasterFailed());
    EXPECT_EQ(plat.open_calls.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(codecs.decode_calls.load(std::memory_order_acquire), 0u);

    // 28% zoom: active_lod == 2 < base_min_lod_ (3) -> MUST trigger Master (or fail preflight on low-RAM host).
    ViewState view_lod2{};
    view_lod2.scale = 0.28f;
    bridge.OnViewportSettled(view_lod2, 1280u, 720u, plat, codecs, *sched, nullptr, 0u, false);
    for (int i = 0; i < 200 && bridge.IsMasterBuilding(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(bridge.IsMasterFailed() || codecs.decode_calls.load(std::memory_order_acquire) >= 1u);
    Acc::Release(bridge);
}

TEST(MipPyramidTests, GuardedJxlGiantMasterSinglePassBgra8ExactPixelsAndAtomicCancel) {
    auto plat = qv::pal::CreateWin32Platform();
    ASSERT_NE(plat, nullptr);

    // 1. Pixel-exact BGRA8 verification against inner JxlDecoder on a real JXL sample.
    const std::string small_jxl = std::string(QV_TEST_IMG_DIR) + "/jxl/2022-11-jxl.jxl";
    if (auto src = plat->OpenByteSource(small_jxl, true)) {
        auto raw_dec = qv::codecs::CreateJxlDecoder();
        auto guarded = qv::codecs::CreateGuardedJxlDecoder(qv::codecs::CreateJxlDecoder());
        qv::codecs::DecodeRequest req_ref{};
        req_ref.allow_giant_master = false;
        req_ref.prefer_hdr_fp16 = false;
        auto ref_res = raw_dec->Decode(*src, req_ref);
        ASSERT_TRUE(ref_res.has_value());

        qv::codecs::DecodeRequest req_master{};
        req_master.allow_giant_master = true;
        req_master.prefer_hdr_fp16 = false;
        auto master_res = guarded->Decode(*src, req_master);
        ASSERT_TRUE(master_res.has_value());
        EXPECT_EQ(master_res->format, qv::core::PixelFormat::BGRA8);
        EXPECT_EQ(master_res->width, ref_res->width);
        EXPECT_EQ(master_res->height, ref_res->height);
        EXPECT_EQ(master_res->color.primaries, ref_res->color.primaries);
        EXPECT_EQ(master_res->color.transfer, ref_res->color.transfer);
        ASSERT_EQ(master_res->planes[0].stride, ref_res->planes[0].stride);
        const size_t total_bytes = static_cast<size_t>(ref_res->planes[0].stride) * ref_res->height;
        EXPECT_EQ(std::memcmp(master_res->planes[0].ptr, ref_res->planes[0].ptr, total_bytes), 0);
    }

    // 2. Atomic cancel < 200 ms on 377MP noirlab2424a.jxl via GuardedJxlDecoder giant master path.
    const std::string giant_jxl = std::string(QV_TEST_IMG_DIR) + "/tile/noirlab2424a.jxl";
    auto giant_src = plat->OpenByteSource(giant_jxl, false);
    if (!giant_src) {
        GTEST_SKIP() << "377MP JXL test asset not present: " << giant_jxl;
    }

    bool cancel_flag = false;
    std::atomic<bool> started{false};
    qv::codecs::DecodeError err = qv::codecs::DecodeError::CorruptData;
    std::thread worker([&]() {
        started.store(true, std::memory_order_release);
        auto guarded = qv::codecs::CreateGuardedJxlDecoder(qv::codecs::CreateJxlDecoder());
        qv::codecs::DecodeRequest req{};
        req.allow_giant_master = true;
        req.prefer_hdr_fp16 = false;
        req.cancel_flag = &cancel_flag;
        auto res = guarded->Decode(*giant_src, req);
        if (!res.has_value()) err = res.error();
    });
    while (!started.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const auto t0 = std::chrono::steady_clock::now();
    std::atomic_ref<bool>(cancel_flag).store(true, std::memory_order_release);
    worker.join();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_EQ(err, qv::codecs::DecodeError::Cancelled);
    EXPECT_LT(elapsed_ms, 200) << "GuardedJxlDecoder giant master cancel took " << elapsed_ms << " ms";
}
} // namespace
