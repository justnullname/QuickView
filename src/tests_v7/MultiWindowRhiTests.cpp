#include "viewer_titan_bridge.h"
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <gtest/gtest.h>
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

constexpr UINT kWmAppGpuReadyTest = WM_APP + 1u;

void FreeMultiWinTestPixels(void* ctx, void* ptr) {
    (void)ctx;
    std::free(ptr);
}

qv::core::PixelFrame MakeSolidBgraFrame(uint32_t w, uint32_t h,
                                        uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    qv::core::PixelFrame f{};
    f.width = w;
    f.height = h;
    f.format = qv::core::PixelFormat::BGRA8;
    f.free_fn = &FreeMultiWinTestPixels;
    const uint32_t stride = w * 4u;
    auto* buf = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(stride) * h));
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = buf + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < w; ++x) {
            row[x * 4u + 0u] = b;
            row[x * 4u + 1u] = g;
            row[x * 4u + 2u] = r;
            row[x * 4u + 3u] = a;
        }
    }
    f.planes[0] = {buf, w, h, stride};
    f.total_cpu_bytes = static_cast<size_t>(stride) * h;
    return f;
}

bool WaitForGpuReady(qv::rhi::IRhiDevice& rhi) {
    for (int i = 0; i < 300 && !rhi.IsGpuReady(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return rhi.IsGpuReady();
}

TEST(MultiWindowRhiTests, UiOverlayCallbackIsolationAndWindowClose) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    qv::pal::WindowCreateDesc d1{};
    d1.title_utf8 = "QV7_MultiUi1";
    d1.x = 60; d1.y = 60; d1.width = 160; d1.height = 120;
    auto wnd1 = qv::pal::CreateWin32Window(d1, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd1, nullptr);
    HWND hwnd1 = static_cast<HWND>(wnd1->NativeHandle());

    qv::pal::WindowCreateDesc d2 = d1;
    d2.title_utf8 = "QV7_MultiUi2";
    d2.x = 240;
    auto wnd2 = qv::pal::CreateWin32Window(d2, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd2, nullptr);
    HWND hwnd2 = static_cast<HWND>(wnd2->NativeHandle());

    ASSERT_TRUE(rhi->BeginAsyncInit(hwnd1, true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    struct OverlayTrack {
        uint32_t calls = 0;
        void*    last_hwnd = nullptr;
    };
    OverlayTrack t1{}, t2{};
    auto track_cb = [](void* ctx, void* native_hwnd, qv::rhi::ISdfUiBatcher&) {
        auto* tr = static_cast<OverlayTrack*>(ctx);
        ++tr->calls;
        tr->last_hwnd = native_hwnd;
    };

    rhi->SetUiOverlayCallback(hwnd1, track_cb, &t1);
    rhi->SetUiOverlayCallback(hwnd2, track_cb, &t2);

    rhi->BeginFrame(hwnd1, 0xFF141414u);
    rhi->EndFrameAndPresent(hwnd1, false);
    EXPECT_EQ(t1.calls, 1u);
    EXPECT_EQ(t1.last_hwnd, static_cast<void*>(hwnd1));
    EXPECT_EQ(t2.calls, 0u);

    rhi->BeginFrame(hwnd2, 0xFF141414u);
    rhi->EndFrameAndPresent(hwnd2, false);
    EXPECT_EQ(t1.calls, 1u);
    EXPECT_EQ(t2.calls, 1u);
    EXPECT_EQ(t2.last_hwnd, static_cast<void*>(hwnd2));

    // Closing Window 2 must unregister only Window 2 and leave Window 1's overlay callback intact.
    rhi->SetUiOverlayCallback(hwnd2, nullptr, nullptr);
    wnd2.reset();
    rhi->OnWindowDestroyed(hwnd2);

    rhi->BeginFrame(hwnd1, 0xFF141414u);
    rhi->EndFrameAndPresent(hwnd1, false);
    EXPECT_EQ(t1.calls, 2u);
    EXPECT_EQ(t1.last_hwnd, static_cast<void*>(hwnd1));
    EXPECT_EQ(t2.calls, 1u);

    rhi->SetUiOverlayCallback(hwnd1, nullptr, nullptr);
    wnd1.reset();
    rhi->OnWindowDestroyed(hwnd1);
}

TEST(MultiWindowRhiTests, ConcurrentBeginAsyncInitBroadcastsToAllWindows) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    qv::pal::WindowCreateDesc d1{};
    d1.title_utf8 = "QV7_BootReady1";
    d1.x = 60; d1.y = 60; d1.width = 160; d1.height = 120;
    auto wnd1 = qv::pal::CreateWin32Window(d1, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd1, nullptr);
    HWND hwnd1 = static_cast<HWND>(wnd1->NativeHandle());

    qv::pal::WindowCreateDesc d2 = d1;
    d2.title_utf8 = "QV7_BootReady2";
    d2.x = 240;
    auto wnd2 = qv::pal::CreateWin32Window(d2, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd2, nullptr);
    HWND hwnd2 = static_cast<HWND>(wnd2->NativeHandle());

    ASSERT_TRUE(rhi->BeginAsyncInit(hwnd1, true));
    ASSERT_TRUE(rhi->BeginAsyncInit(hwnd2, true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    bool got1 = false;
    bool got2 = false;
    for (int i = 0; i < 100 && (!got1 || !got2); ++i) {
        MSG msg{};
        if (::PeekMessageW(&msg, hwnd1, kWmAppGpuReadyTest, kWmAppGpuReadyTest, PM_REMOVE)) got1 = true;
        if (::PeekMessageW(&msg, hwnd2, kWmAppGpuReadyTest, kWmAppGpuReadyTest, PM_REMOVE)) got2 = true;
        if (!got1 || !got2) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(got1);
    EXPECT_TRUE(got2);

    wnd2.reset();
    rhi->OnWindowDestroyed(hwnd2);
    wnd1.reset();
    rhi->OnWindowDestroyed(hwnd1);
}

TEST(MultiWindowRhiTests, BlurPyramidIsolationSameSizeAndAlternatingDifferentSizes) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    qv::pal::WindowCreateDesc d1{};
    d1.title_utf8 = "QV7_BlurWin1";
    d1.x = 60; d1.y = 60; d1.width = 160; d1.height = 120;
    auto wnd1 = qv::pal::CreateWin32Window(d1, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd1, nullptr);
    HWND hwnd1 = static_cast<HWND>(wnd1->NativeHandle());

    qv::pal::WindowCreateDesc d2 = d1;
    d2.title_utf8 = "QV7_BlurWin2_SameSize";
    d2.x = 240;
    auto wnd2 = qv::pal::CreateWin32Window(d2, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd2, nullptr);
    HWND hwnd2 = static_cast<HWND>(wnd2->NativeHandle());

    qv::pal::WindowCreateDesc d3 = d1;
    d3.title_utf8 = "QV7_BlurWin3_DiffSize";
    d3.x = 420; d3.width = 240; d3.height = 180;
    auto wnd3 = qv::pal::CreateWin32Window(d3, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd3, nullptr);
    HWND hwnd3 = static_cast<HWND>(wnd3->NativeHandle());

    ASSERT_TRUE(rhi->BeginAsyncInit(hwnd1, true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    struct GlassCfg { float dpi = 1.0f; };
    GlassCfg cfg1{1.0f}, cfg2{1.0f}, cfg3{1.5f};
    auto glass_cb = [](void* ctx, void*, qv::rhi::ISdfUiBatcher& b) {
        const auto* c = static_cast<const GlassCfg*>(ctx);
        qv::rhi::SdfPrimitive p{};
        p.rect[0] = 20.0f; p.rect[1] = 20.0f; p.rect[2] = 80.0f; p.rect[3] = 40.0f;
        p.fill_rgba8 = 0x40202020u;
        p.glass_strength = 1.0f;
        b.SetDpiScale(c->dpi);
        b.SetGlassBlurEnabled(true, 12.0f);
        b.PushPrimitive(p);
    };

    rhi->SetUiOverlayCallback(hwnd1, glass_cb, &cfg1);
    rhi->SetUiOverlayCallback(hwnd2, glass_cb, &cfg2);
    rhi->SetUiOverlayCallback(hwnd3, glass_cb, &cfg3);

    auto red_pf = MakeSolidBgraFrame(8, 8, 220, 30, 30, 255);
    auto blue_pf = MakeSolidBgraFrame(8, 8, 30, 30, 220, 255);
    const auto red_tex = rhi->UploadPixelFrame(red_pf, false);
    const auto blue_tex = rhi->UploadPixelFrame(blue_pf, false);
    ASSERT_NE(red_tex, qv::rhi::kInvalidTexture);
    ASSERT_NE(blue_tex, qv::rhi::kInvalidTexture);

    auto draw_win = [&](HWND hwnd, qv::rhi::RhiTextureHandle tex, float w, float h) {
        qv::rhi::UberCanvasUniforms u{};
        u.viewport_size[0] = w; u.viewport_size[1] = h;
        u.image_size[0] = 8.0f; u.image_size[1] = 8.0f;
        u.zoom_scale = 1.0f;
        rhi->BeginFrame(hwnd, 0xFF141414u);
        rhi->DrawCanvas(tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u);
        rhi->EndFrameAndPresent(hwnd, false);
    };

    // Part A: Two same-sized windows with different canvases must not reuse each other's blur snapshot.
    draw_win(hwnd1, red_tex, 160.0f, 120.0f);
    EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    EXPECT_FALSE(rhi->UiBatcher()->LastBlurReused());

    draw_win(hwnd2, blue_tex, 160.0f, 120.0f);
    EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    EXPECT_FALSE(rhi->UiBatcher()->LastBlurReused());

    draw_win(hwnd1, red_tex, 160.0f, 120.0f);
    EXPECT_FALSE(rhi->UiBatcher()->LastBlurRan());
    EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());

    draw_win(hwnd2, blue_tex, 160.0f, 120.0f);
    EXPECT_FALSE(rhi->UiBatcher()->LastBlurRan());
    EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());

    // Part B: Two different-sized / different-DPI windows alternating frames reuse their own
    // blur pyramids with zero blur texture reallocations after warmup.
    draw_win(hwnd3, blue_tex, 240.0f, 180.0f);
    EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    const uint32_t allocs_after_warmup = rhi->UiBatcher()->BlurPyramidAllocCount();

    for (int i = 0; i < 4; ++i) {
        draw_win(hwnd1, red_tex, 160.0f, 120.0f);
        EXPECT_FALSE(rhi->UiBatcher()->LastBlurRan());
        EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());

        draw_win(hwnd3, blue_tex, 240.0f, 180.0f);
        EXPECT_FALSE(rhi->UiBatcher()->LastBlurRan());
        EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());
    }
    EXPECT_EQ(rhi->UiBatcher()->BlurPyramidAllocCount(), allocs_after_warmup);

    // Closing Window 3 must preserve Window 1's blur reuse without reallocation.
    wnd3.reset();
    rhi->OnWindowDestroyed(hwnd3);
    draw_win(hwnd1, red_tex, 160.0f, 120.0f);
    EXPECT_FALSE(rhi->UiBatcher()->LastBlurRan());
    EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());
    EXPECT_EQ(rhi->UiBatcher()->BlurPyramidAllocCount(), allocs_after_warmup);

    rhi->ReleaseTexture(red_tex);
    rhi->ReleaseTexture(blue_tex);
    wnd2.reset();
    rhi->OnWindowDestroyed(hwnd2);
    wnd1.reset();
    rhi->OnWindowDestroyed(hwnd1);
}

TEST(MultiWindowRhiTests, TitanTileIsolationAndConcurrentIndirectionOwners) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 512ull * 1024ull * 1024ull);
    auto rhi = qv::rhi::CreateD3D11RhiDevice(gov.get());
    ASSERT_NE(rhi, nullptr);

    ASSERT_TRUE(rhi->BeginAsyncInit(nullptr, true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    auto green_base = MakeSolidBgraFrame(16, 16, 0, 220, 0, 255);
    const auto h_base = rhi->UploadPixelFrame(green_base, false);
    ASSERT_NE(h_base, qv::rhi::kInvalidTexture);

    constexpr uint64_t kOwner1 = 101u;
    constexpr uint64_t kOwner2 = 202u;

    auto pyr1 = qv::core::CreateMipPyramid();
    pyr1->Reset(1024, 1024, 1u);
    auto red_tile = MakeSolidBgraFrame(512, 512, 230, 30, 30, 255);
    const qv::core::TileKey key1{0, 0, 1};
    const auto slot1 = rhi->UploadTileToAtlas(red_tile, key1, kOwner1);
    ASSERT_TRUE(slot1.valid);
    pyr1->MarkTileGpuResident(key1, 1u, slot1);
    const auto view1 = rhi->UpdateTileIndirection(1024, 1024, 1, *pyr1, kOwner1);
    ASSERT_NE(view1.tile_atlas_tex, qv::rhi::kInvalidTexture);
    ASSERT_NE(view1.indirection_lut_tex, qv::rhi::kInvalidTexture);

    // Opening a normal (non-Titan) image in Window 2 via ViewerTitanBridge::BindImage -> Clear
    // must NOT evict Window 1's TileAtlasPool slots or destroy its indirection LUT.
    qv::app::ViewerTitanBridge bridge2(gov.get());
    bridge2.BindImage("small.png", qv::codecs::FormatKind::Png, 64, 64, 64, 64, rhi.get());

    qv::rhi::UberCanvasUniforms tu{};
    tu.viewport_size[0] = 64.0f; tu.viewport_size[1] = 64.0f;
    tu.image_size[0] = 1024.0f;  tu.image_size[1] = 1024.0f;
    tu.zoom_scale = 1.0f;
    tu.input_pix_fmt = static_cast<uint32_t>(qv::core::PixelFormat::BGRA8);
    tu.flags = qv::rhi::UBER_FLAG_USE_TILE_ATLAS;

    std::vector<uint8_t> out1(64u * 64u * 4u, 0u);
    ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(
        64, 64, h_base, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, &view1, tu, out1.data()));
    const size_t mid = (32u * 64u + 32u) * 4u;
    EXPECT_GT(out1[mid + 0u], 180u); // Red tile from Owner 1 survived Window 2 non-Titan BindImage!
    EXPECT_LT(out1[mid + 1u], 80u);

    // Concurrent second Titan owner must receive a distinct indirection handle and render its own blue tile.
    auto pyr2 = qv::core::CreateMipPyramid();
    pyr2->Reset(1024, 1024, 1u);
    auto blue_tile = MakeSolidBgraFrame(512, 512, 30, 30, 230, 255);
    const qv::core::TileKey key2{0, 0, 1};
    const auto slot2 = rhi->UploadTileToAtlas(blue_tile, key2, kOwner2);
    ASSERT_TRUE(slot2.valid);
    pyr2->MarkTileGpuResident(key2, 1u, slot2);
    const auto view2 = rhi->UpdateTileIndirection(1024, 1024, 1, *pyr2, kOwner2);
    ASSERT_NE(view2.indirection_lut_tex, qv::rhi::kInvalidTexture);
    EXPECT_NE(view1.indirection_lut_tex, view2.indirection_lut_tex);

    std::vector<uint8_t> out2(64u * 64u * 4u, 0u);
    ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(
        64, 64, h_base, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, &view2, tu, out2.data()));
    EXPECT_LT(out2[mid + 0u], 80u);
    EXPECT_GT(out2[mid + 2u], 180u); // Blue tile from Owner 2

    // Releasing Owner 2 preserves Owner 1's resident tile and shared atlas.
    rhi->EvictTileSlot(slot2);
    rhi->ReleaseTileIndirection(kOwner2);
    std::fill(out1.begin(), out1.end(), 0u);
    ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(
        64, 64, h_base, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, &view1, tu, out1.data()));
    EXPECT_GT(out1[mid + 0u], 180u);
    EXPECT_LT(out1[mid + 1u], 80u);

    const size_t vram_with_owner1 = gov->GetStats(qv::core::BudgetDomain::GpuVramPool).current_bytes;
    EXPECT_GT(vram_with_owner1, static_cast<size_t>(0));

    // Releasing Owner 1 drops total active tile slots to zero and frees the shared atlas VRAM.
    rhi->EvictTileSlot(slot1);
    rhi->ReleaseTileIndirection(kOwner1);
    rhi->ReleaseTexture(h_base);
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::GpuVramPool).current_bytes, static_cast<size_t>(0));
}

} // namespace
