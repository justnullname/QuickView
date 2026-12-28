#include "qv_core/file_navigator.h"
#include "qv_core/frame_cache.h"
#include "qv_core/memory_governor.h"
#include <gtest/gtest.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace qv::core;

constexpr size_t kMiB = 1024ull * 1024ull;
constexpr size_t kGiB = 1024ull * kMiB;

void FreeTestBuffer(void* ctx, void* ptr) {
    (void)ctx;
    std::free(ptr);
}

PixelFrame MakeOwnedFrame(uint32_t w, uint32_t h, size_t byte_size) {
    PixelFrame f{};
    f.width = w;
    f.height = h;
    f.format = PixelFormat::BGRA8;
    f.planes[0].ptr = static_cast<uint8_t*>(std::malloc(byte_size));
    f.planes[0].width = w;
    f.planes[0].height = h;
    f.planes[0].stride = w * 4u;
    f.free_fn = &FreeTestBuffer;
    f.total_cpu_bytes = byte_size;
    return f;
}

class MockFileSystem final : public IFileSystem {
public:
    std::vector<DirEntry> entries;
    std::vector<std::string> existing_paths;
    std::vector<std::string> dir_paths;
    mutable int enum_calls = 0;
    mutable int exif_calls = 0;

    bool Exists(std::string_view path_utf8) const noexcept override {
        for (const auto& p : existing_paths) {
            if (p == path_utf8) return true;
        }
        for (const auto& e : entries) {
            if (e.full_path_utf8 == path_utf8) return true;
        }
        return false;
    }

    bool IsDirectory(std::string_view path_utf8) const noexcept override {
        for (const auto& d : dir_paths) {
            if (d == path_utf8) return true;
        }
        return false;
    }

    bool EnumerateDirectory(std::string_view dir_utf8, std::vector<DirEntry>& out_entries) const override {
        (void)dir_utf8;
        ++enum_calls;
        out_entries = entries;
        return true;
    }

    uint64_t ReadExifTimestamp(std::string_view path_utf8) const noexcept override {
        ++exif_calls;
        for (const auto& e : entries) {
            if (e.full_path_utf8 == path_utf8) {
                return e.mtime_100ns + 1000000ull;
            }
        }
        return 0;
    }
};

TEST(NavigatorAndCacheTests, ColdStartSeedHydratesOnNavigation) {
    // Audit #2: cold-start single-file seed performs zero directory enumeration until hydrated or stepped.
    MockFileSystem fs;
    fs.dir_paths.push_back("C:/photos");
    fs.entries = {
        {"img1.jpg", "C:/photos/img1.jpg", 1024, 100, false, false},
        {"img2.jpg", "C:/photos/img2.jpg", 2048, 200, false, false},
        {"img10.jpg", "C:/photos/img10.jpg", 4096, 300, false, false},
        {"readme.txt", "C:/photos/readme.txt", 512, 400, false, false},
    };

    auto nav = CreateFileNavigator(&fs);
    ASSERT_TRUE(nav->SeedSingleFile("C:/photos/img2.jpg"));
    EXPECT_TRUE(nav->IsSeedOnly());
    EXPECT_EQ(fs.enum_calls, 0);
    EXPECT_EQ(nav->Count(), 1u);
    ASSERT_NE(nav->CurrentItem(), nullptr);
    EXPECT_EQ(nav->CurrentItem()->name_utf8, "img2.jpg");

    // Next() on seed-only state automatically hydrates synchronously and steps to img10.jpg (natural sort).
    ASSERT_TRUE(nav->Next());
    EXPECT_FALSE(nav->IsSeedOnly());
    EXPECT_EQ(fs.enum_calls, 1);
    EXPECT_EQ(nav->Count(), 3u);
    ASSERT_NE(nav->CurrentItem(), nullptr);
    EXPECT_EQ(nav->CurrentItem()->name_utf8, "img10.jpg");
}

TEST(NavigatorAndCacheTests, ExplicitDocumentSeedSurvivesHydrateDirectoryIsolated) {
    // Regression guard: opening .pdf/.epub/.xps/.fb2 via drag-drop, Ctrl+O, or CLI must NEVER
    // be wiped to empty (or hijacked to another image) when HydrateDirectory() runs!
    MockFileSystem fs;
    fs.dir_paths.push_back("C:/docs");
    fs.entries = {
        {"book.pdf",  "C:/docs/book.pdf",  987654u, 111u, false, false},
        {"novel.epub","C:/docs/novel.epub",456789u, 222u, false, false},
        {"photo.jpg", "C:/docs/photo.jpg", 12345u,  333u, false, false},
    };
    auto nav = CreateFileNavigator(&fs);
    ASSERT_TRUE(nav->SeedSingleFile("C:/docs/book.pdf"));
    ASSERT_TRUE(nav->HydrateDirectory());
    EXPECT_FALSE(nav->IsSeedOnly());
    ASSERT_EQ(nav->Count(), 1u);
    ASSERT_NE(nav->CurrentItem(), nullptr);
    EXPECT_EQ(nav->CurrentItem()->name_utf8, "book.pdf");
    EXPECT_EQ(nav->CurrentItem()->size_bytes, 987654u);

    // Pure document folder (zero regular images) also preserves explicit .epub/.xps/.fb2.
    fs.entries.pop_back();
    ASSERT_TRUE(nav->SeedSingleFile("C:/docs/novel.epub"));
    ASSERT_TRUE(nav->HydrateDirectory());
    ASSERT_EQ(nav->Count(), 1u);
    ASSERT_NE(nav->CurrentItem(), nullptr);
    EXPECT_EQ(nav->CurrentItem()->name_utf8, "novel.epub");
    EXPECT_EQ(nav->CurrentItem()->size_bytes, 456789u);
}

TEST(NavigatorAndCacheTests, SkipsCloudPlaceholdersDuringDirectoryScan) {
    // Audit #3: offline cloud placeholders are skipped during scan; active opened file is allowed.
    MockFileSystem fs;
    fs.dir_paths.push_back("C:/onedrive");
    fs.entries = {
        {"local1.png", "C:/onedrive/local1.png", 1000, 10, false, false},
        {"cloud_only.jpg", "C:/onedrive/cloud_only.jpg", 5000, 20, false, true},
        {"local2.png", "C:/onedrive/local2.png", 2000, 30, false, false},
    };

    auto nav = CreateFileNavigator(&fs);
    ASSERT_TRUE(nav->OpenDirectory("C:/onedrive"));
    EXPECT_EQ(nav->Count(), 2u);
    EXPECT_EQ(nav->ItemAt(0)->name_utf8, "local1.png");
    EXPECT_EQ(nav->ItemAt(1)->name_utf8, "local2.png");
}

TEST(NavigatorAndCacheTests, ExifSortFuseTripsAbove64Files) {
    // Audit #18: synchronous EXIF sort strictly trips fuse above 64 files and falls back to mtime.
    MockFileSystem fs;
    fs.dir_paths.push_back("C:/bigdir");
    for (int i = 0; i < 80; ++i) {
        std::string name = "pic_" + std::to_string(i) + ".jpg";
        fs.entries.push_back(DirEntry{
            name,
            "C:/bigdir/" + name,
            1000,
            static_cast<uint64_t>(1000 - i), // Reverse mtime order
            false,
            false
        });
    }

    auto nav = CreateFileNavigator(&fs);
    NavigatorConfig cfg = nav->GetConfig();
    cfg.sort_order = SortOrder::ExifDateTaken;
    nav->SetConfig(cfg);

    ASSERT_TRUE(nav->OpenDirectory("C:/bigdir"));
    EXPECT_TRUE(nav->DidExifSortFuseTrip());
    EXPECT_EQ(fs.exif_calls, 0); // Fuse tripped before reading EXIF on 80 files
    ASSERT_EQ(nav->Count(), 80u);
    // Fell back to ascending mtime: pic_79 has smallest mtime (921).
    EXPECT_EQ(nav->ItemAt(0)->name_utf8, "pic_79.jpg");
}

TEST(NavigatorAndCacheTests, GreedyUnquotedPathReassemblyAndShortNameGuard) {
    // Audit #5: greedy reassembly of unquoted path containing spaces.
    MockFileSystem fs;
    fs.existing_paths.push_back("C:/My Photos/Summer 2026/beach sunset.jpg");

    const std::string_view tokens[] = {"C:/My", "Photos/Summer", "2026/beach", "sunset.jpg", "--extra"};
    const auto matched = ReassembleUnquotedPath(tokens, fs);
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(*matched, "C:/My Photos/Summer 2026/beach sunset.jpg");

    // Audit #19: exact stem match rejects 8.3 short-name prefix collisions.
    EXPECT_TRUE(IsExactStemMatch("C:/dir/IMG_0001.JPG", "C:/dir/img_0001.cr2"));
    EXPECT_FALSE(IsExactStemMatch("C:/dir/IMG_00~1.JPG", "C:/dir/IMG_0001.CR2"));
    EXPECT_FALSE(IsExactStemMatch("C:/dir/photo.jpg", "C:/dir/photo_edit.cr2"));
}

TEST(NavigatorAndCacheTests, DirChange300msDebounceAndSelfWriteEchoSuppression) {
    // Audit #17: 300ms sliding debounce and self-write echo window suppression.
    MockFileSystem fs;
    fs.dir_paths.push_back("C:/watch");
    fs.entries = {{"a.jpg", "C:/watch/a.jpg", 100, 1, false, false}};

    auto nav = CreateFileNavigator(&fs);
    ASSERT_TRUE(nav->OpenDirectory("C:/watch"));
    EXPECT_EQ(fs.enum_calls, 1);

    // Self-write echo within 600ms is ignored.
    nav->NotifySelfWrite(1000);
    nav->NotifyDirectoryChanged(1200);
    EXPECT_FALSE(nav->PollDirectoryRescan(1600));
    EXPECT_EQ(fs.enum_calls, 1);

    // External change after echo window coalesces over 300ms sliding quiet period.
    nav->NotifyDirectoryChanged(2000);
    EXPECT_FALSE(nav->PollDirectoryRescan(2200));
    nav->NotifyDirectoryChanged(2250); // Slides deadline to 2550
    EXPECT_FALSE(nav->PollDirectoryRescan(2500));

    fs.entries.push_back({"b.jpg", "C:/watch/b.jpg", 200, 2, false, false});
    EXPECT_TRUE(nav->PollDirectoryRescan(2560));
    EXPECT_EQ(fs.enum_calls, 2);
    EXPECT_EQ(nav->Count(), 2u);
}

TEST(NavigatorAndCacheTests, GenerationIncrementsOnSeedHydrateOpenAndSortChange) {
    MockFileSystem fs;
    fs.dir_paths.push_back("C:/gen_dir");
    fs.entries = {
        {"a.jpg", "C:/gen_dir/a.jpg", 100, 10, false, false},
        {"b.jpg", "C:/gen_dir/b.jpg", 200, 20, false, false},
    };

    auto nav = CreateFileNavigator(&fs);
    EXPECT_EQ(nav->Generation(), 0u);

    ASSERT_TRUE(nav->SeedSingleFile("C:/gen_dir/a.jpg"));
    const uint64_t g_seed = nav->Generation();
    EXPECT_GT(g_seed, 0u);

    ASSERT_TRUE(nav->HydrateDirectory());
    const uint64_t g_hydrate1 = nav->Generation();
    EXPECT_GT(g_hydrate1, g_seed);

    // Re-hydrating with identical file count and first path must still bump Generation().
    ASSERT_TRUE(nav->HydrateDirectory());
    const uint64_t g_hydrate2 = nav->Generation();
    EXPECT_GT(g_hydrate2, g_hydrate1);

    ASSERT_TRUE(nav->OpenDirectory("C:/gen_dir"));
    const uint64_t g_open = nav->Generation();
    EXPECT_GT(g_open, g_hydrate2);

    // Pure navigation when already hydrated does not mutate items_ or bump Generation().
    ASSERT_TRUE(nav->Next());
    ASSERT_TRUE(nav->JumpToIndex(0));
    EXPECT_EQ(nav->Generation(), g_open);

    // Non-sort config changes do not bump Generation().
    NavigatorConfig cfg = nav->GetConfig();
    cfg.loop_navigation = !cfg.loop_navigation;
    nav->SetConfig(cfg);
    EXPECT_EQ(nav->Generation(), g_open);

    // Sort order change bumps Generation().
    cfg.sort_order = SortOrder::FileSize;
    nav->SetConfig(cfg);
    const uint64_t g_sort = nav->Generation();
    EXPECT_GT(g_sort, g_open);

    // Descending toggle bumps Generation().
    cfg.descending = !cfg.descending;
    nav->SetConfig(cfg);
    EXPECT_GT(nav->Generation(), g_sort);
}

TEST(NavigatorAndCacheTests, FrameCacheSyncEviction85PercentAndProtectionZone) {
    // Verifies:
    //  1. No deadlock when Insert() triggers MemoryBudgetGovernor::TryAcquire() -> EvictCallback.
    //  2. Synchronous eviction drops usage to <= 85% watermark.
    //  3. Current index +/- 1 protection zone is never evicted.
    //  4. Unowned frames (free_fn == nullptr) and volatile ScratchArena frames are rejected.
    auto gov = CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(8ull * kGiB, 2ull * kGiB); // CpuFrameCache cap = 128 MiB
    const auto stats0 = gov->GetStats(BudgetDomain::CpuFrameCache);
    ASSERT_EQ(stats0.hard_cap_bytes, 128ull * kMiB);

    auto cache = CreateCpuFrameCache(gov.get());

    // Reject unowned frame.
    PixelFrame unowned{};
    unowned.width = 16;
    unowned.height = 16;
    uint8_t stack_buf[64]{};
    unowned.planes[0].ptr = stack_buf;
    unowned.total_cpu_bytes = 64;
    EXPECT_FALSE(cache->Insert(0, 999, std::move(unowned)));

    // Reject volatile ScratchArena-backed frame.
    uint8_t fake_arena[4096]{};
    cache->SetVolatileRangeGuard(fake_arena, sizeof(fake_arena));
    PixelFrame volatile_frame{};
    volatile_frame.width = 16;
    volatile_frame.height = 16;
    volatile_frame.planes[0].ptr = fake_arena + 128;
    volatile_frame.free_fn = &FreeTestBuffer; // Even with free_fn set, volatile range guard blocks it!
    volatile_frame.total_cpu_bytes = 1024;
    EXPECT_FALSE(cache->Insert(0, 998, std::move(volatile_frame)));
    volatile_frame.free_fn = nullptr; // Stack buffer; disarm before destructor runs.

    // Fill 120 MiB (6 frames x 20 MiB) with nav_index 0..5, current_index = 4 (protects 3, 4, 5).
    cache->SetCurrentIndex(4);
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(cache->Insert(i, static_cast<uint64_t>(100 + i), MakeOwnedFrame(100, 100, 20ull * kMiB)));
    }
    EXPECT_EQ(cache->EntryCount(), 6u);
    EXPECT_EQ(cache->CurrentBytes(), 120ull * kMiB);

    // Insert 20 MiB -> 120 + 20 = 140 > 128 MiB -> synchronous eviction to <= 85% (108.8 MiB).
    ASSERT_TRUE(cache->Insert(6, 106, MakeOwnedFrame(100, 100, 20ull * kMiB)));
    const auto after = gov->GetStats(BudgetDomain::CpuFrameCache);
    EXPECT_LE(after.current_bytes, (128ull * kMiB * 85ull) / 100ull);
    EXPECT_EQ(after.current_bytes, cache->CurrentBytes());

    // Protection zone +/- 1 around current_index=4 (indices 3, 4, 5) must still be resident!
    EXPECT_TRUE(cache->Contains(103));
    EXPECT_TRUE(cache->Contains(104));
    EXPECT_TRUE(cache->Contains(105));
    // Old unprotected entries (0, 1) were evicted.
    EXPECT_FALSE(cache->Contains(100));
    EXPECT_FALSE(cache->Contains(101));

    cache->Clear();
    EXPECT_EQ(gov->GetStats(BudgetDomain::CpuFrameCache).current_bytes, 0u);
}

TEST(NavigatorAndCacheTests, FrameCacheSharedHandleSurvivesConcurrentInsertAndEviction) {
    auto gov = CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(8ull * kGiB, 2ull * kGiB); // CpuFrameCache cap = 128 MiB
    auto cache = CreateCpuFrameCache(gov.get());
    cache->SetCurrentIndex(0);

    // Verify a held shared_ptr<const PixelFrame> stays valid even after Clear().
    {
        auto frame = MakeOwnedFrame(32, 32, 4096);
        std::memset(frame.planes[0].ptr, 0x5A, 4096);
        ASSERT_TRUE(cache->Insert(0, 42, std::move(frame)));

        std::shared_ptr<const PixelFrame> held = cache->Find(42);
        ASSERT_NE(held, nullptr);
        cache->Clear();
        EXPECT_FALSE(cache->Contains(42));
        EXPECT_EQ(held->planes[0].ptr[0], 0x5Au);
        EXPECT_EQ(held->planes[0].ptr[4095], 0x5Au);
    }

    // Concurrent readers holding Find() handles while background writers churn Insert/Evict/Remove.
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> verified_reads{0};
    constexpr size_t kFrameBytes = 16ull * kMiB; // 8 frames = 128 MiB -> forces frequent EvictForBudget

    std::thread writer([&]() {
        for (int iter = 0; iter < 80; ++iter) {
            const int64_t nav_idx = iter % 12;
            const uint64_t key = static_cast<uint64_t>(1000 + (iter % 12));
            const uint8_t tag = static_cast<uint8_t>((iter % 251) + 1);
            auto f = MakeOwnedFrame(64, 64, kFrameBytes);
            std::memset(f.planes[0].ptr, tag, 4096);
            f.planes[0].ptr[kFrameBytes - 1] = tag;
            (void)cache->Insert(nav_idx, key, std::move(f));
            if ((iter % 7) == 0) {
                cache->SetCurrentIndex(nav_idx);
                (void)cache->EvictFarFrom(nav_idx, 1);
            }
            if ((iter % 11) == 0) {
                (void)cache->Remove(static_cast<uint64_t>(1000 + ((iter + 3) % 12)));
            }
        }
        stop.store(true, std::memory_order_release);
    });

    std::vector<std::thread> readers;
    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&, r]() {
            int spin = 0;
            while (!stop.load(std::memory_order_acquire)) {
                const uint64_t key = static_cast<uint64_t>(1000 + ((spin + r * 5) % 12));
                if (auto handle = cache->Find(key)) {
                    ASSERT_TRUE(handle->IsValid());
                    const uint8_t first = handle->planes[0].ptr[0];
                    EXPECT_NE(first, 0u);
                    EXPECT_EQ(handle->planes[0].ptr[4095], first);
                    EXPECT_EQ(handle->planes[0].ptr[handle->total_cpu_bytes - 1], first);
                    verified_reads.fetch_add(1, std::memory_order_relaxed);
                }
                ++spin;
            }
        });
    }

    writer.join();
    for (auto& t : readers) t.join();

    EXPECT_GT(verified_reads.load(), 0u);
    cache->Clear();
    EXPECT_EQ(gov->GetStats(BudgetDomain::CpuFrameCache).current_bytes, 0u);
}

} // namespace
