#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "../rhi/src/rhi_internal.h"
#include <gtest/gtest.h>
#include <windows.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

void FreeTestPixels(void* ctx, void* ptr) {
    (void)ctx;
    std::free(ptr);
}

void PumpPendingMessages() {
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
}

uint32_t ReadClientPixelBgra(HWND hwnd, int x, int y) {
    HDC wnd_dc = ::GetDC(hwnd);
    HDC mem_dc = ::CreateCompatibleDC(wnd_dc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = 1;
    bmi.bmiHeader.biHeight = -1;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = ::CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = ::SelectObject(mem_dc, dib);
    ::BitBlt(mem_dc, 0, 0, 1, 1, wnd_dc, x, y, SRCCOPY);
    const uint32_t px = bits ? *static_cast<const uint32_t*>(bits) : 0u;
    ::SelectObject(mem_dc, old);
    ::DeleteObject(dib);
    ::DeleteDC(mem_dc);
    ::ReleaseDC(hwnd, wnd_dc);
    return px;
}

LRESULT CALLBACK GreenBackdropWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd, &ps);
        HBRUSH br = ::CreateSolidBrush(RGB(0, 255, 0));
        ::FillRect(hdc, &ps.rcPaint, br);
        ::DeleteObject(br);
        ::EndPaint(hwnd, &ps);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

TEST(RhiTakeoverTests, Frame0GdiExifAndCheckerboardParity) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = rhi.get();
    cb.on_paint = [](void* ctx, void* native_hwnd) {
        static_cast<qv::rhi::IRhiDevice*>(ctx)->OnWindowPaint(native_hwnd);
    };

    qv::pal::WindowCreateDesc wdesc{};
    wdesc.title_utf8 = "QV7_Frame0Test";
    wdesc.x = 80;
    wdesc.y = 80;
    wdesc.width = 200;
    wdesc.height = 160;

    auto wnd = qv::pal::CreateWin32Window(wdesc, cb);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    ASSERT_NE(hwnd, nullptr);

    // Must NOT carry WS_EX_NOREDIRECTIONBITMAP and must remain hidden before Frame 0!
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    EXPECT_EQ(ex_style & WS_EX_NOREDIRECTIONBITMAP, 0);
    EXPECT_FALSE(wnd->IsVisible());

    // Build a 4x2 Straight-Alpha BGRA8 image:
    // Source (0,0) = Opaque Pure Red (0xFFFF0000). With EXIF=6 (90 CW), visual size becomes 2x4,
    // and source (0,0) maps to visual top-right quadrant!
    uint32_t src_px[8] = {
        0xFFFF0000u, 0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu,
        0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u, 0x800000FFu,
    };

    qv::rhi::Frame0BlitDesc f0{};
    f0.native_hwnd = hwnd;
    f0.bgra_pixels = reinterpret_cast<const uint8_t*>(src_px);
    f0.img_w = 4;
    f0.img_h = 2;
    f0.stride = 16;
    f0.exif_orientation = 6; // 90 deg CW -> visual 2:4 aspect placed at (60, 20, 40, 80)
    f0.has_alpha = true;
    f0.use_nearest = true;
    f0.bg_mode = qv::rhi::CanvasBgMode::Checkerboard;
    f0.bg_rgba8 = 0xFF202020u;
    f0.dst_rect[0] = 60.0f;
    f0.dst_rect[1] = 20.0f;
    f0.dst_rect[2] = 40.0f;
    f0.dst_rect[3] = 80.0f;

    ASSERT_TRUE(rhi->PresentFrame0Gdi(f0));
    wnd->ShowAndPresentInitial(false);
    PumpPendingMessages();
    EXPECT_TRUE(wnd->IsVisible());

    // 1. Verify 16x16 checkerboard cells outside image dst_rect: (4,4) vs (20,4) must differ!
    const uint32_t cell_0 = ReadClientPixelBgra(hwnd, 4, 4) & 0x00FFFFFFu;
    const uint32_t cell_1 = ReadClientPixelBgra(hwnd, 20, 4) & 0x00FFFFFFu;
    EXPECT_NE(cell_0, cell_1);

    // 2. Verify EXIF=6 (90 CW): source (0,0) Red moves to visual top-right [80..99, 20..39].
    const uint32_t top_right = ReadClientPixelBgra(hwnd, 90, 25) & 0x00FFFFFFu;
    EXPECT_EQ(top_right, 0x00FF0000u);
}

TEST(RhiTakeoverTests, OddAnd1x1YuvPlusPremultipliedUploadAndDeviceLostRecovery) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    gov->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 512ull * 1024ull * 1024ull);
    auto rhi = qv::rhi::CreateD3D11RhiDevice(gov.get());
    ASSERT_NE(rhi, nullptr);

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = rhi.get();
    cb.on_paint = [](void* ctx, void* h) {
        static_cast<qv::rhi::IRhiDevice*>(ctx)->OnWindowPaint(h);
    };

    qv::pal::WindowCreateDesc wdesc{};
    wdesc.title_utf8 = "QV7_YuvAndRecoveryTest";
    wdesc.x = 90;
    wdesc.y = 90;
    wdesc.width = 160;
    wdesc.height = 120;
    auto wnd = qv::pal::CreateWin32Window(wdesc, cb);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());

    ASSERT_TRUE(rhi->BeginAsyncInit(hwnd, true));
    for (int i = 0; i < 300 && !rhi->IsGpuReady(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(rhi->IsGpuReady());
    EXPECT_GE(rhi->MaxTextureExtent(), 8192u);

    // 1. Straight-alpha BGRA8 & RGBA8 -> GPU premultiply pass with a=0/128/255 & padded stride.
    auto verify_straight_alpha_upload = [&](qv::core::PixelFormat fmt) {
        constexpr uint32_t kW = 4u;
        constexpr uint32_t kH = 2u;
        constexpr uint32_t kStride = 32u; // 16B pixel row + 16B sentinel padding
        const bool is_bgra = (fmt == qv::core::PixelFormat::BGRA8);

        struct PixelCase {
            uint8_t r, g, b, a;
            uint8_t exp_r, exp_g, exp_b, exp_a;
            int tol;
        };
        const PixelCase cases[kH][kW] = {
            {
                {200u, 100u,  50u,   0u,   0u,   0u,   0u,   0u, 0},
                {200u, 100u,  50u, 128u, 100u,  50u,  25u, 128u, 2},
                {200u, 100u,  50u, 255u, 200u, 100u,  50u, 255u, 0},
                { 60u, 180u, 240u, 128u,  30u,  90u, 120u, 128u, 2},
            },
            {
                {255u,   0u, 128u,   0u,   0u,   0u,   0u,   0u, 0},
                {240u, 120u,  60u, 128u, 120u,  60u,  30u, 128u, 2},
                { 40u, 160u, 220u, 255u,  40u, 160u, 220u, 255u, 0},
                {  0u, 255u,   0u, 255u,   0u, 255u,   0u, 255u, 0},
            },
        };

        auto* abuf = static_cast<uint8_t*>(std::malloc(kStride * kH));
        ASSERT_NE(abuf, nullptr);
        std::memset(abuf, 0xA5, kStride * kH);
        for (uint32_t y = 0; y < kH; ++y) {
            uint8_t* row = abuf + y * kStride;
            for (uint32_t x = 0; x < kW; ++x) {
                const auto& c = cases[y][x];
                row[x * 4u + 0u] = is_bgra ? c.b : c.r;
                row[x * 4u + 1u] = c.g;
                row[x * 4u + 2u] = is_bgra ? c.r : c.b;
                row[x * 4u + 3u] = c.a;
            }
        }
        std::vector<uint8_t> before(abuf, abuf + kStride * kH);

        qv::core::PixelFrame alpha_frame{};
        alpha_frame.width = kW;
        alpha_frame.height = kH;
        alpha_frame.format = fmt;
        alpha_frame.color.has_alpha = true;
        alpha_frame.color.is_premultiplied = false;
        alpha_frame.free_fn = &FreeTestPixels;
        alpha_frame.planes[0] = {abuf, kW, kH, kStride};
        alpha_frame.total_cpu_bytes = kStride * kH;

        const auto alpha_tex = rhi->UploadPixelFrame(alpha_frame, false);
        ASSERT_NE(alpha_tex, qv::rhi::kInvalidTexture);
        EXPECT_TRUE(rhi->IsTexturePremultiplied(alpha_tex));
        EXPECT_EQ(std::memcmp(abuf, before.data(), before.size()), 0);

        qv::rhi::UberCanvasUniforms pu{};
        pu.viewport_size[0] = static_cast<float>(kW);
        pu.viewport_size[1] = static_cast<float>(kH);
        pu.image_size[0] = static_cast<float>(kW);
        pu.image_size[1] = static_cast<float>(kH);
        pu.zoom_scale = 1.0f;
        pu.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Point);
        pu.input_pix_fmt = static_cast<uint32_t>(fmt);
        pu.bg_mode = static_cast<uint32_t>(qv::rhi::CanvasBgMode::TransparentMica);

        std::vector<uint8_t> out_rgba(kW * kH * 4u, 0xCCu);
        ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(
            kW, kH, alpha_tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture,
            nullptr, pu, out_rgba.data()));
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                const auto& c = cases[y][x];
                const size_t idx = (y * kW + x) * 4u;
                EXPECT_NEAR(static_cast<int>(out_rgba[idx + 0u]), static_cast<int>(c.exp_r), c.tol);
                EXPECT_NEAR(static_cast<int>(out_rgba[idx + 1u]), static_cast<int>(c.exp_g), c.tol);
                EXPECT_NEAR(static_cast<int>(out_rgba[idx + 2u]), static_cast<int>(c.exp_b), c.tol);
                EXPECT_NEAR(static_cast<int>(out_rgba[idx + 3u]), static_cast<int>(c.exp_a), c.tol);
            }
        }
        rhi->ReleaseTexture(alpha_tex);
    };
    verify_straight_alpha_upload(qv::core::PixelFormat::BGRA8);
    verify_straight_alpha_upload(qv::core::PixelFormat::RGBA8);

    // 2. Odd-dimension YUV420P8 (65x33 with padded 68x34 Y and 36x18 U/V) + 1x1 YUV420P8!
    auto make_yuv420 = [](uint32_t w, uint32_t h) {
        qv::core::PixelFrame f{};
        f.width = w;
        f.height = h;
        f.format = qv::core::PixelFormat::YUV420P8;
        f.color.yuv_matrix = qv::core::YuvMatrix::BT601;
        f.color.yuv_full_range = true;
        f.free_fn = &FreeTestPixels;
        const uint32_t y_pw = (w + 1u) & ~1u;
        const uint32_t y_ph = (h + 1u) & ~1u;
        const uint32_t y_st = (y_pw + 3u) & ~3u;
        const uint32_t c_pw = (w + 1u) / 2u;
        const uint32_t c_ph = (h + 1u) / 2u;
        const uint32_t c_st = (c_pw + 3u) & ~3u;
        f.planes[0] = {static_cast<uint8_t*>(std::malloc(y_st * y_ph)), y_pw, y_ph, y_st};
        f.planes[1] = {static_cast<uint8_t*>(std::malloc(c_st * c_ph)), c_pw, c_ph, c_st};
        f.planes[2] = {static_cast<uint8_t*>(std::malloc(c_st * c_ph)), c_pw, c_ph, c_st};
        std::memset(f.planes[0].ptr, 180, y_st * y_ph);
        std::memset(f.planes[1].ptr, 128, c_st * c_ph);
        std::memset(f.planes[2].ptr, 128, c_st * c_ph);
        f.total_cpu_bytes = y_st * y_ph + 2u * c_st * c_ph;
        return f;
    };

    qv::core::PixelFrame odd_yuv = make_yuv420(65, 33);
    qv::core::PixelFrame tiny_yuv = make_yuv420(1, 1);
    const auto odd_tex = rhi->UploadPixelFrame(odd_yuv, false);
    const auto tiny_tex = rhi->UploadPixelFrame(tiny_yuv, false);
    ASSERT_NE(odd_tex, qv::rhi::kInvalidTexture);
    ASSERT_NE(tiny_tex, qv::rhi::kInvalidTexture);

    wnd->ShowAndPresentInitial(false);
    qv::rhi::UberCanvasUniforms u{};
    u.viewport_size[0] = 160.0f;
    u.viewport_size[1] = 120.0f;
    u.image_size[0] = 65.0f;
    u.image_size[1] = 33.0f;
    u.zoom_scale = 1.0f;
    u.input_pix_fmt = static_cast<uint32_t>(qv::core::PixelFormat::YUV420P8);
    u.yuv_matrix = qv::rhi::PackYuvMatrixUniform(qv::core::YuvMatrix::BT601, true);

    rhi->BeginFrame(hwnd, 0xFF141414u);
    rhi->DrawCanvas(odd_tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u);
    rhi->EndFrameAndPresent(hwnd, false);
    ASSERT_TRUE(rhi->CommitAtomicTakeover(hwnd));
    EXPECT_TRUE(rhi->IsTakeoverCommitted(hwnd));

    // 3. Simulate device lost -> rebuilds D3D11 + SwapChain + DComp cleanly without leaking!
    ASSERT_TRUE(rhi->SimulateDeviceLostForTesting(hwnd));
    EXPECT_TRUE(rhi->IsGpuReady());
    EXPECT_TRUE(rhi->IsTakeoverCommitted(hwnd));

    const auto recovered_tex = rhi->UploadPixelFrame(tiny_yuv, false);
    ASSERT_NE(recovered_tex, qv::rhi::kInvalidTexture);
    u.image_size[0] = 1.0f;
    u.image_size[1] = 1.0f;
    rhi->BeginFrame(hwnd, 0xFF141414u);
    rhi->DrawCanvas(recovered_tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u);
    rhi->EndFrameAndPresent(hwnd, false);
    rhi->ReleaseTexture(recovered_tex);

    // Verify GPU premultiply shader/states are cleanly recreated on the recovered device.
    verify_straight_alpha_upload(qv::core::PixelFormat::BGRA8);
}

TEST(RhiTakeoverTests, NonNoRedirectionTransparentAndMicaGreenScreenPassthrough) {
    // Ensure physical pixel coordinates match GetPixel(GetDC(nullptr), ...) on high-DPI (>100%) displays.
    if (HMODULE u32 = ::GetModuleHandleW(L"user32.dll")) {
        using PFN_SetDpiCtx = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        if (auto fn = reinterpret_cast<PFN_SetDpiCtx>(
                reinterpret_cast<void*>(::GetProcAddress(u32, "SetProcessDpiAwarenessContext")))) {
            (void)fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }

    // Register & create a pure #00FF00 Green backdrop reference window at (140, 140, 220, 220).
    WNDCLASSEXW gwc{};
    gwc.cbSize = sizeof(gwc);
    gwc.lpfnWndProc = &GreenBackdropWndProc;
    gwc.hInstance = ::GetModuleHandleW(nullptr);
    gwc.lpszClassName = L"QV7_GreenRefBackdrop";
    ::RegisterClassExW(&gwc);

    HWND green_hwnd = ::CreateWindowExW(
        WS_EX_TOPMOST, L"QV7_GreenRefBackdrop", L"GreenRef",
        WS_POPUP | WS_VISIBLE,
        140, 140, 220, 220,
        nullptr, nullptr, gwc.hInstance, nullptr);
    ASSERT_NE(green_hwnd, nullptr);
    ::UpdateWindow(green_hwnd);
    PumpPendingMessages();

    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    struct PaintBridge {
        qv::rhi::IRhiDevice* rhi = nullptr;
    } bridge{rhi.get()};

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = &bridge;
    cb.on_paint = [](void* ctx, void* h) {
        static_cast<PaintBridge*>(ctx)->rhi->OnWindowPaint(h);
    };
    cb.on_resize = [](void* ctx, void* h, uint32_t w, uint32_t hh, bool is_min, bool) {
        if (!is_min && w > 0 && hh > 0) {
            static_cast<PaintBridge*>(ctx)->rhi->ResizeWindow(h, w, hh, false);
        }
    };

    qv::pal::WindowCreateDesc wdesc{};
    wdesc.title_utf8 = "QV7_TransparentPassthrough";
    wdesc.x = 140;
    wdesc.y = 140;
    wdesc.width = 220;
    wdesc.height = 220;
    wdesc.always_on_top = true;

    auto wnd = qv::pal::CreateWin32Window(wdesc, cb);
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    EXPECT_EQ(::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP, 0);

    // Step 1: Intentionally paint Frame 0 SOLID RED (0xFFFF0000) across the entire GDI redirection bitmap!
    qv::rhi::Frame0BlitDesc f0{};
    f0.native_hwnd = hwnd;
    f0.bg_mode = qv::rhi::CanvasBgMode::CustomSolid;
    f0.bg_rgba8 = 0xFFFF0000u; // Pure Red Frame 0 background
    ASSERT_TRUE(rhi->PresentFrame0Gdi(f0));
    wnd->ShowAndPresentInitial(true);
    ::SetWindowPos(hwnd, HWND_TOPMOST, 140, 140, 220, 220, SWP_SHOWWINDOW);
    PumpPendingMessages();

    // Confirm GDI redirection bitmap currently holds Red before takeover.
    EXPECT_EQ(ReadClientPixelBgra(hwnd, 20, 20) & 0x00FFFFFFu, 0x00FF0000u);

    // Step 2: Async GPU init + upload a 40x40 pure White center square + Atomic DComp Takeover.
    ASSERT_TRUE(rhi->BeginAsyncInit(hwnd, true));
    for (int i = 0; i < 300 && !rhi->IsGpuReady(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(rhi->IsGpuReady());

    qv::core::PixelFrame white_sq{};
    white_sq.width = 40;
    white_sq.height = 40;
    white_sq.format = qv::core::PixelFormat::BGRA8;
    white_sq.free_fn = &FreeTestPixels;
    auto* wpx = static_cast<uint8_t*>(std::malloc(40 * 40 * 4));
    std::memset(wpx, 0xFF, 40 * 40 * 4);
    white_sq.planes[0] = {wpx, 40, 40, 160};
    white_sq.total_cpu_bytes = 40 * 40 * 4;
    const auto white_tex = rhi->UploadPixelFrame(white_sq, false);
    ASSERT_NE(white_tex, qv::rhi::kInvalidTexture);

    // Step 3: Enable TransparentOverlay (MARGINS{-1,-1,-1,-1} + DWMSBT_NONE) + Redirection 0x00000000 scrub!
    ASSERT_TRUE(wnd->SetBackdropStyle(qv::pal::BackdropStyle::TransparentOverlay));
    rhi->SetTransparentBackdrop(hwnd, true);

    qv::rhi::UberCanvasUniforms u{};
    u.viewport_size[0] = 220.0f;
    u.viewport_size[1] = 220.0f;
    u.image_size[0] = 40.0f;
    u.image_size[1] = 40.0f;
    u.zoom_scale = 1.0f;
    u.input_pix_fmt = static_cast<uint32_t>(qv::core::PixelFormat::BGRA8);
    u.bg_mode = static_cast<uint32_t>(qv::rhi::CanvasBgMode::TransparentMica);

    rhi->BeginFrame(hwnd, 0x00000000u);
    rhi->DrawCanvas(white_tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u);
    rhi->EndFrameAndPresent(hwnd, false);
    ASSERT_TRUE(rhi->CommitAtomicTakeover(hwnd));

    // Also exercise WM_SIZE and WM_PAINT after takeover to ensure redirection bitmap stays 0x00000000!
    wnd->SetWindowRectPx(140, 140, 222, 222, false);
    wnd->Invalidate();
    ::UpdateWindow(hwnd);
    PumpPendingMessages();

    u.viewport_size[0] = 222.0f;
    u.viewport_size[1] = 222.0f;
    rhi->BeginFrame(hwnd, 0x00000000u);
    rhi->DrawCanvas(white_tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u);
    rhi->EndFrameAndPresent(hwnd, false);
    qv::pal::DwmFlushSync();
    qv::pal::DwmFlushSync();

    // Assert GDI redirection surface was scrubbed to 0x00000000 (zero Frame 0 Red ghosting!).
    EXPECT_EQ(ReadClientPixelBgra(hwnd, 20, 20), 0x00000000u);

    // Sample live desktop composition via GetDC(nullptr):
    HDC screen_dc = ::GetDC(nullptr);
    const COLORREF margin_cref = ::GetPixel(screen_dc, 160, 160); // Inside transparent margin over green_hwnd
    const COLORREF center_cref = ::GetPixel(screen_dc, 251, 251); // Inside 40x40 white square
    ::ReleaseDC(nullptr, screen_dc);

    if (margin_cref != CLR_INVALID && center_cref != CLR_INVALID) {
        // Center square must be opaque White.
        EXPECT_GT(GetRValue(center_cref), 235);
        EXPECT_GT(GetGValue(center_cref), 235);
        EXPECT_GT(GetBValue(center_cref), 235);

        // Margin must pass pure Green (#00FF00) straight through without Red ghosting or gray blur haze!
        EXPECT_LT(GetRValue(margin_cref), 25);
        EXPECT_GT(GetGValue(margin_cref), 230);
        EXPECT_LT(GetBValue(margin_cref), 25);
    }

    // Also verify System Mica style switch does not fail on Win11 >= 22621 (or cleanly degrades on Win10).
    (void)wnd->SetBackdropStyle(qv::pal::BackdropStyle::Mica);

    rhi->ReleaseTexture(white_tex);
    wnd.reset();
    ::DestroyWindow(green_hwnd);
}

TEST(RhiTakeoverTests, Frame0GdiNoHandleLeakAcrossResizesAndTakeover) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = rhi.get();
    cb.on_paint = [](void* ctx, void* native_hwnd) {
        static_cast<qv::rhi::IRhiDevice*>(ctx)->OnWindowPaint(native_hwnd);
    };

    auto run_cycle = [&](int cycle_idx) {
        qv::pal::WindowCreateDesc wdesc{};
        wdesc.title_utf8 = "QV7_GdiLeakTest";
        wdesc.x = 60 + (cycle_idx % 4) * 10;
        wdesc.y = 60 + (cycle_idx % 4) * 10;
        wdesc.width = 160;
        wdesc.height = 120;

        auto wnd = qv::pal::CreateWin32Window(wdesc, cb);
        ASSERT_NE(wnd, nullptr);
        HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
        ASSERT_NE(hwnd, nullptr);

        if (!rhi->IsGpuReady()) {
            ASSERT_TRUE(rhi->BeginAsyncInit(hwnd, true));
            for (int i = 0; i < 300 && !rhi->IsGpuReady(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ASSERT_TRUE(rhi->IsGpuReady());
        }

        const int sizes[4][2] = {{160, 120}, {240, 180}, {320, 200}, {180, 140}};
        for (const auto& sz : sizes) {
            wnd->SetWindowRectPx(wdesc.x, wdesc.y, sz[0], sz[1], false);
            qv::rhi::Frame0BlitDesc f0{};
            f0.native_hwnd = hwnd;
            f0.bg_mode = qv::rhi::CanvasBgMode::DarkSolid;
            f0.bg_rgba8 = 0xFF141414u;
            ASSERT_TRUE(rhi->PresentFrame0Gdi(f0));
        }

        rhi->BeginFrame(hwnd, 0xFF141414u);
        rhi->EndFrameAndPresent(hwnd, false);
        ASSERT_TRUE(rhi->CommitAtomicTakeover(hwnd));
        EXPECT_TRUE(rhi->IsTakeoverCommitted(hwnd));

        wnd.reset();
        rhi->OnWindowDestroyed(hwnd);
        EXPECT_FALSE(rhi->IsTakeoverCommitted(hwnd));
        PumpPendingMessages();
    };

    // Warm up one-time process/DComp GDI allocations before sampling baseline.
    run_cycle(0);
    const DWORD baseline_gdi = ::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS);
    ASSERT_GT(baseline_gdi, 0u);

    for (int i = 1; i <= 16; ++i) {
        run_cycle(i);
    }

    const DWORD after_gdi = ::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS);
    EXPECT_LE(after_gdi, baseline_gdi);
}

TEST(RhiTakeoverTests, MultiWindowTakeoverAndOnWindowDestroyedCleanup) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    // Null HWND teardown must be a safe no-op.
    rhi->OnWindowDestroyed(nullptr);

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = rhi.get();
    cb.on_paint = [](void* ctx, void* native_hwnd) {
        static_cast<qv::rhi::IRhiDevice*>(ctx)->OnWindowPaint(native_hwnd);
    };

    qv::pal::WindowCreateDesc d1{};
    d1.title_utf8 = "QV7_MultiWin1";
    d1.x = 80;
    d1.y = 80;
    d1.width = 200;
    d1.height = 160;
    auto wnd1 = qv::pal::CreateWin32Window(d1, cb);
    ASSERT_NE(wnd1, nullptr);
    HWND hwnd1 = static_cast<HWND>(wnd1->NativeHandle());
    ASSERT_NE(hwnd1, nullptr);

    qv::pal::WindowCreateDesc d2 = d1;
    d2.title_utf8 = "QV7_MultiWin2";
    d2.x = 300;
    auto wnd2 = qv::pal::CreateWin32Window(d2, cb);
    ASSERT_NE(wnd2, nullptr);
    HWND hwnd2 = static_cast<HWND>(wnd2->NativeHandle());
    ASSERT_NE(hwnd2, nullptr);

    ASSERT_TRUE(rhi->BeginAsyncInit(hwnd1, true));
    for (int i = 0; i < 300 && !rhi->IsGpuReady(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(rhi->IsGpuReady());

    auto present_and_takeover = [&](HWND h) {
        qv::rhi::Frame0BlitDesc f0{};
        f0.native_hwnd = h;
        f0.bg_mode = qv::rhi::CanvasBgMode::DarkSolid;
        f0.bg_rgba8 = 0xFF141414u;
        ASSERT_TRUE(rhi->PresentFrame0Gdi(f0));
        rhi->BeginFrame(h, 0xFF141414u);
        rhi->EndFrameAndPresent(h, false);
        ASSERT_TRUE(rhi->CommitAtomicTakeover(h));
        EXPECT_TRUE(rhi->IsTakeoverCommitted(h));
    };

    present_and_takeover(hwnd1);
    present_and_takeover(hwnd2);

    // Destroy secondary window and verify double OnWindowDestroyed is a safe no-op.
    wnd2.reset();
    rhi->OnWindowDestroyed(hwnd2);
    rhi->OnWindowDestroyed(hwnd2);
    EXPECT_FALSE(rhi->IsTakeoverCommitted(hwnd2));

    // Pre-takeover (Frame-0 only) window must also tear down cleanly without GPU/DComp resources.
    qv::pal::WindowCreateDesc d3 = d1;
    d3.title_utf8 = "QV7_MultiWin3_Frame0Only";
    d3.x = 520;
    auto wnd3 = qv::pal::CreateWin32Window(d3, cb);
    ASSERT_NE(wnd3, nullptr);
    HWND hwnd3 = static_cast<HWND>(wnd3->NativeHandle());
    ASSERT_NE(hwnd3, nullptr);
    qv::rhi::Frame0BlitDesc f0_only{};
    f0_only.native_hwnd = hwnd3;
    f0_only.bg_mode = qv::rhi::CanvasBgMode::DarkSolid;
    f0_only.bg_rgba8 = 0xFF141414u;
    ASSERT_TRUE(rhi->PresentFrame0Gdi(f0_only));
    EXPECT_FALSE(rhi->IsTakeoverCommitted(hwnd3));
    wnd3.reset();
    rhi->OnWindowDestroyed(hwnd3);
    EXPECT_FALSE(rhi->IsTakeoverCommitted(hwnd3));

    // Remaining primary window must continue rendering normally.
    EXPECT_TRUE(rhi->IsTakeoverCommitted(hwnd1));
    rhi->BeginFrame(hwnd1, 0xFF141414u);
    rhi->EndFrameAndPresent(hwnd1, false);

    wnd1.reset();
    rhi->OnWindowDestroyed(hwnd1);
    EXPECT_FALSE(rhi->IsTakeoverCommitted(hwnd1));
}

TEST(RhiTakeoverTests, WarpDpiChangeAndStaleLumaGridGating) {
    constexpr uint32_t kW = 160u, kH = 120u;
    std::vector<uint8_t> white_bg(kW * kH * 4u, 255u), gray_bg(kW * kH * 4u, 200u);
    for (size_t i = 3u; i < gray_bg.size(); i += 4u) gray_bg[i] = 255u;
    qv::rhi::SdfPrimitive glass{};
    glass.rect[0] = 40.0f; glass.rect[1] = 30.0f; glass.rect[2] = 80.0f; glass.rect[3] = 40.0f;
    glass.corner_radius = 8.0f; glass.fill_rgba8 = 0xFF303030u;
    glass.shadow_sigma = 8.0f; glass.shadow_alpha = 0.85f; glass.glass_strength = 1.0f;
    qv::rhi::SdfPrimitive non_glass = glass; non_glass.glass_strength = 0.0f;
    const qv::rhi::SdfPrimitive gp[] = {glass}, np[] = {non_glass};
    const qv::rhi::WarpSdfUiFrameSpec seq[] = {
        {white_bg.data(), gp, 1u, 1.0f, true, 12.0f},  {white_bg.data(), gp, 1u, 1.5f, true, 12.0f},
        {white_bg.data(), gp, 1u, 1.5f, true, 12.0f},  {gray_bg.data(),  np, 1u, 1.5f, true, 12.0f},
        {gray_bg.data(),  np, 2u, 1.5f, true, 12.0f},  {gray_bg.data(),  gp, 2u, 1.5f, false, 12.0f},
    };
    std::vector<qv::rhi::WarpSdfUiFrameResult> res;
    ASSERT_TRUE(qv::rhi::RenderSdfUiSequenceOffscreenWarpForTesting(kW, kH, seq, res));
    ASSERT_EQ(res.size(), 6u);
    EXPECT_TRUE(res[0].blur_ran && !res[0].blur_reused && res[1].blur_ran && !res[1].blur_reused);
    EXPECT_TRUE(!res[2].blur_ran && res[2].blur_reused && !res[5].blur_ran && !res[5].blur_reused);
    EXPECT_EQ(res[4].rgba8[(74u * kW + 80u) * 4u], res[3].rgba8[(74u * kW + 80u) * 4u]);
    EXPECT_EQ(res[5].rgba8[(74u * kW + 80u) * 4u], res[4].rgba8[(74u * kW + 80u) * 4u]);
}

TEST(RhiTakeoverTests, ClearOnlyFramesAndTileMutationsBumpBlurEpoch) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr); ASSERT_NE(rhi, nullptr);
    qv::pal::WindowCreateDesc wd{}; wd.title_utf8 = "QV7_BlurEpochTest"; wd.x = 80; wd.y = 80; wd.width = 160; wd.height = 120;
    auto wnd = qv::pal::CreateWin32Window(wd, qv::pal::WindowCallbacks{}); ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle()); ASSERT_TRUE(rhi->BeginAsyncInit(hwnd, true));
    for (int i = 0; i < 300 && !rhi->IsGpuReady(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_TRUE(rhi->IsGpuReady());
    rhi->SetUiOverlayCallback(hwnd, [](void*, void*, qv::rhi::ISdfUiBatcher& b) {
        qv::rhi::SdfPrimitive p{}; p.rect[0] = 20.0f; p.rect[1] = 20.0f; p.rect[2] = 80.0f; p.rect[3] = 40.0f;
        p.fill_rgba8 = 0x40202020u; p.glass_strength = 1.0f;
        b.SetGlassBlurEnabled(true, 12.0f); b.PushPrimitive(p);
    }, nullptr);
    qv::core::PixelFrame pf{}; pf.width = 4; pf.height = 4; pf.format = qv::core::PixelFormat::BGRA8; pf.free_fn = &FreeTestPixels;
    pf.planes[0] = {static_cast<uint8_t*>(std::calloc(64, 1)), 4, 4, 16}; pf.total_cpu_bytes = 64;
    const auto tex = rhi->UploadPixelFrame(pf, false); ASSERT_NE(tex, qv::rhi::kInvalidTexture);
    qv::rhi::UberCanvasUniforms u{}; u.viewport_size[0] = 160.0f; u.viewport_size[1] = 120.0f; u.image_size[0] = 4.0f; u.image_size[1] = 4.0f;
    auto draw = [&](bool raster) {
        rhi->BeginFrame(hwnd, 0x00000000u);
        if (raster) rhi->DrawCanvas(tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u);
        rhi->EndFrameAndPresent(hwnd, false);
    };
    draw(true);  EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    draw(true);  EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());
    draw(false); EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    draw(false); EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());
    draw(true);  EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    const auto slot = rhi->UploadTileToAtlas(pf, qv::core::TileKey{0, 0, 0}); ASSERT_TRUE(slot.valid);
    draw(true); EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    rhi->EvictTileSlot(qv::core::TileAtlasSlot{}); draw(true); EXPECT_TRUE(rhi->UiBatcher()->LastBlurReused());
    rhi->EvictTileSlot(slot);                      draw(true); EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    auto pyr = qv::core::CreateMipPyramid(); pyr->Reset(256, 256, 1u);
    (void)rhi->UpdateTileIndirection(256, 256, 0, *pyr); draw(true); EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    rhi->ReleaseTileAtlas();                             draw(true); EXPECT_TRUE(rhi->UiBatcher()->LastBlurRan());
    rhi->ReleaseTexture(tex); wnd.reset(); rhi->OnWindowDestroyed(hwnd);
}

TEST(RhiTakeoverTests, Win32WindowCursorShapeAndWmSetCursor) {
    qv::pal::WindowCreateDesc wd{};
    wd.title_utf8 = "QV7_CursorShapeTest";
    wd.x = 80;
    wd.y = 80;
    wd.width = 200;
    wd.height = 160;
    auto wnd = qv::pal::CreateWin32Window(wd, qv::pal::WindowCallbacks{});
    ASSERT_NE(wnd, nullptr);
    HWND hwnd = static_cast<HWND>(wnd->NativeHandle());
    ASSERT_NE(hwnd, nullptr);

    wnd->SetCursorShape(qv::core::CursorShape::Hand);
    EXPECT_EQ(::SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd),
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE)), TRUE);
    EXPECT_EQ(::GetCursor(), ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));

    wnd->SetCursorShape(qv::core::CursorShape::SizeAll);
    EXPECT_EQ(::SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd),
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE)), TRUE);
    EXPECT_EQ(::GetCursor(), ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32646)));

    wnd->SetCursorShape(qv::core::CursorShape::Default);
    EXPECT_EQ(::SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd),
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE)), TRUE);
    EXPECT_EQ(::GetCursor(), ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
}

TEST(RhiTakeoverTests, DCompPresenterSetWebViewHiddenIsNoOpWhenUnattached) {
    struct CountingDCompDevice final : public IDCompositionDevice {
        uint32_t commit_calls = 0;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) noexcept override { return E_NOINTERFACE; }
        ULONG STDMETHODCALLTYPE AddRef() noexcept override { return 1; }
        ULONG STDMETHODCALLTYPE Release() noexcept override { return 1; }
        HRESULT STDMETHODCALLTYPE Commit() noexcept override { ++commit_calls; return S_OK; }
        HRESULT STDMETHODCALLTYPE WaitForCommitCompletion() noexcept override { return S_OK; }
        HRESULT STDMETHODCALLTYPE GetFrameStatistics(DCOMPOSITION_FRAME_STATISTICS*) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTargetForHwnd(HWND, BOOL, IDCompositionTarget**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateVisual(IDCompositionVisual**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSurface(UINT, UINT, DXGI_FORMAT, DXGI_ALPHA_MODE, IDCompositionSurface**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateVirtualSurface(UINT, UINT, DXGI_FORMAT, DXGI_ALPHA_MODE, IDCompositionVirtualSurface**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSurfaceFromHandle(HANDLE, IUnknown**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSurfaceFromHwnd(HWND, IUnknown**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTranslateTransform(IDCompositionTranslateTransform**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateScaleTransform(IDCompositionScaleTransform**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateRotateTransform(IDCompositionRotateTransform**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSkewTransform(IDCompositionSkewTransform**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateMatrixTransform(IDCompositionMatrixTransform**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTransformGroup(IDCompositionTransform**, UINT, IDCompositionTransform**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTranslateTransform3D(IDCompositionTranslateTransform3D**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateScaleTransform3D(IDCompositionScaleTransform3D**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateRotateTransform3D(IDCompositionRotateTransform3D**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateMatrixTransform3D(IDCompositionMatrixTransform3D**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTransform3DGroup(IDCompositionTransform3D**, UINT, IDCompositionTransform3D**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateEffectGroup(IDCompositionEffectGroup**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateRectangleClip(IDCompositionRectangleClip**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateAnimation(IDCompositionAnimation**) noexcept override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CheckDeviceState(BOOL*) noexcept override { return E_NOTIMPL; }
    };

    qv::rhi::detail::DCompPresenter presenter;
    presenter.ClearDCompDirty();
    CountingDCompDevice mock_dev;
    HWND fake_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x12340001u));

    presenter.SetWebViewVisualTransform(&mock_dev, nullptr, fake_hwnd, false,
                                        0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0u);
    EXPECT_EQ(mock_dev.commit_calls, 0u);
    EXPECT_FALSE(presenter.IsDCompDirty());

    // Calling again stays strictly a no-op.
    presenter.SetWebViewVisualTransform(&mock_dev, nullptr, fake_hwnd, false,
                                        0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0u);
    EXPECT_EQ(mock_dev.commit_calls, 0u);
    EXPECT_FALSE(presenter.IsDCompDirty());
}

} // namespace
