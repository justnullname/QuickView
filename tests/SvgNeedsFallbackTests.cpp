#include "pch.h"
#include "gtest/gtest.h"
#include "OffscreenWebView2.h"
#include "WebContentKinds.h"
#include "WebContentHost.h"

#include <d3d11.h>
#include <dxgi.h>
#include <dcomp.h>
#include <wincodec.h>
#include <vector>

using QuickView::OffscreenWebView2;

TEST(SvgNeedsFallback, StaticCircleStaysOnD2D) {
    constexpr std::string_view svg =
        "<svg xmlns='http://www.w3.org/2000/svg'><circle cx='10' cy='10' r='5'/></svg>";
    EXPECT_FALSE(OffscreenWebView2::NeedsFallback(svg));
}

TEST(SvgNeedsFallback, AnimateTransformRoutesToWebView) {
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><animateTransform attributeName='transform' type='rotate'/></svg>"));
}

TEST(SvgNeedsFallback, AnimateAndSetAndCssAndScript) {
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><animate attributeName='r'/></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><set attributeName='opacity' to='0'/></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><style>@keyframes spin { to { transform: rotate(360deg); } }</style></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><style>.x { animation: spin 1s; }</style></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><script>document.querySelector('circle')</script></svg>"));
}

TEST(SvgNeedsFallback, ExistingComplexTagsStillRoute) {
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><foreignObject></foreignObject></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><FILTER></FILTER></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback("<svg><Mask></Mask></svg>"));
}

TEST(SvgNeedsFallback, SettingsWordIsNotSetTag) {
    EXPECT_FALSE(OffscreenWebView2::NeedsFallback(
        "<svg><desc>settings</desc><title>set</title></svg>"));
}

TEST(SvgNeedsFallback, TextElementsRouteToWebView) {
    // Issue #326: Direct2D ID2D1SvgDocument silently drops <text>, <tspan>, <textPath>.
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><rect width='100' height='100'/><text x='10' y='20'>Hello</text></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><TEXT x='10' y='20'>UPPER</TEXT></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><tspan dx='5'>span</tspan></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><defs><path id='p' d='M0,0 L100,0'/></defs><textPath href='#p'>curve</textPath></svg>"));
    // Non-text tags sharing prefix should NOT trigger <text>
    EXPECT_FALSE(OffscreenWebView2::NeedsFallback(
        "<svg><rect id='texture_1'/><desc>text-label</desc></svg>"));
    // <text> alone is not D2D-breaking (allows graceful static fallback if WebView2 fails)
    EXPECT_FALSE(OffscreenWebView2::HasD2dBreakingFeatures(
        "<svg><rect width='100' height='100'/><text x='10' y='20'>Hello</text></svg>"));
}

TEST(SvgNeedsFallback, TextContentAndCommentsDoNotFalsePositive) {
    // Issue #325 secondary defect: trigger substrings in text nodes, comments, or data attributes
    // must not force static SVGs onto WebView2.
    EXPECT_FALSE(OffscreenWebView2::NeedsFallback(
        "<svg><desc>animation: spin 1s; animation-name: foo; @keyframes x {}</desc>"
        "<title>begin=0s repeatCount=indefinite repeatDur=1s</title>"
        "<!-- <filter/><mask/><pattern/><script/><text>hi</text> -->"
        "<rect id='animation:1' data-info='begin=0s' style='my-animation: none' width='10' height='10'/></svg>"));
    EXPECT_FALSE(OffscreenWebView2::NeedsFallback(
        "<svg><style>/* @keyframes fake { } animation: none; */ .a { fill: #fff; }</style>"
        "<circle cx='5' cy='5' r='3'/></svg>"));
    EXPECT_FALSE(OffscreenWebView2::HasD2dBreakingFeatures(
        "<svg><!-- <filter/><mask/><pattern/> --><desc>filter mask pattern</desc><circle r='5'/></svg>"));
}

TEST(SvgNeedsFallback, InlineStyleAndSmilAttributesStillRoute) {
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><rect style='fill: red; animation: pulse 2s infinite'/></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><rect style=\"animation-name: slide\"/></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><rect begin='0s' repeatCount='indefinite'/></svg>"));
}

TEST(SvgNeedsFallback, PatternTagRoutesToWebView) {
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><defs><pattern id='p' width='10' height='10'><rect width='10' height='10'/></pattern></defs></svg>"));
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg><defs><PATTERN id='p'/></defs></svg>"));
    // MasterGo / Figma pattern+image wrapper (like 222.svg)
    EXPECT_TRUE(OffscreenWebView2::NeedsFallback(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' "
        "width='1080' height='1300' viewBox='0 0 1080 1300'>"
        "<defs><pattern x='0' y='0' width='1080' height='1300' patternUnits='userSpaceOnUse' id='master_svg0__0'>"
        "<image x='0' y='0' width='1080' height='1300' xlink:href='data:image/png;base64,AAAA'/>"
        "</pattern></defs>"
        "<g><rect x='0' y='0' width='1080' height='1300' fill='url(#master_svg0__0)'/></g></svg>"));
}

TEST(SvgNeedsFallback, PatternWordNotTagDoesNotRoute) {
    EXPECT_FALSE(OffscreenWebView2::NeedsFallback(
        "<svg><rect id='pattern_1'/><desc>patternUnits</desc></svg>"));
}

TEST(SvgNeedsFallback, HasD2dBreakingFeaturesMatchesMaskFilterPattern) {
    EXPECT_TRUE(OffscreenWebView2::HasD2dBreakingFeatures("<svg><mask id='m'/></svg>"));
    EXPECT_TRUE(OffscreenWebView2::HasD2dBreakingFeatures("<svg><FILTER id='f'></FILTER></svg>"));
    EXPECT_TRUE(OffscreenWebView2::HasD2dBreakingFeatures("<svg><defs><Pattern id='p'/></defs></svg>"));

    EXPECT_FALSE(OffscreenWebView2::HasD2dBreakingFeatures("<svg><circle cx='1' cy='1' r='1'/></svg>"));
    EXPECT_FALSE(OffscreenWebView2::HasD2dBreakingFeatures("<svg><animate attributeName='r'/></svg>"));
    EXPECT_FALSE(OffscreenWebView2::HasD2dBreakingFeatures("<svg><foreignObject/></svg>"));
    EXPECT_FALSE(OffscreenWebView2::HasD2dBreakingFeatures("<svg><text>pattern filter mask</text></svg>"));
}

TEST(SvgNeedsFallback, UnwrapSimplePatternImageSucceedsFor222Skeleton) {
    constexpr std::string_view kSvg =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" "
        "fill=\"none\" version=\"1.1\" width=\"1080\" height=\"1300\" viewBox=\"0 0 1080 1300\">"
        "<defs><pattern x=\"0\" y=\"0\" width=\"1080\" height=\"1300\" patternUnits=\"userSpaceOnUse\" id=\"master_svg0__0\">"
        "<image x=\"0\" y=\"0\" width=\"1080\" height=\"1300\" xlink:href=\"data:image/png;base64,iVBORw0KGgo=\"/>"
        "</pattern></defs>"
        "<g><rect x=\"0\" y=\"0\" width=\"1080\" height=\"1300\" rx=\"0\" fill=\"url(#master_svg0__0)\" fill-opacity=\"1\"/></g>"
        "</svg>";
    auto unwrapped = OffscreenWebView2::TryUnwrapSimplePatternImageSvg(kSvg);
    ASSERT_TRUE(unwrapped.has_value());
    EXPECT_FALSE(OffscreenWebView2::NeedsFallback(*unwrapped));
    EXPECT_EQ(unwrapped->find("<pattern"), std::string::npos);
    EXPECT_NE(unwrapped->find("<image"), std::string::npos);
    EXPECT_NE(unwrapped->find("data:image/png;base64,iVBORw0KGgo="), std::string::npos);
}

TEST(SvgNeedsFallback, UnwrapSimplePatternImageRejectsTilingAndRoundedRect) {
    // Tiled pattern (pattern 100x100 vs rect 1080x1300)
    EXPECT_FALSE(OffscreenWebView2::TryUnwrapSimplePatternImageSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>"
        "<defs><pattern id='p' width='100' height='100' patternUnits='userSpaceOnUse'>"
        "<image width='100' height='100' xlink:href='data:image/png;base64,AA=='/></pattern></defs>"
        "<rect width='1080' height='1300' fill='url(#p)'/></svg>").has_value());

    // Rounded rect (rx=16)
    EXPECT_FALSE(OffscreenWebView2::TryUnwrapSimplePatternImageSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>"
        "<defs><pattern id='p' width='100' height='100' patternUnits='userSpaceOnUse'>"
        "<image width='100' height='100' xlink:href='data:image/png;base64,AA=='/></pattern></defs>"
        "<rect width='100' height='100' rx='16' fill='url(#p)'/></svg>").has_value());

    // patternTransform / objectBoundingBox / multiple patterns / filter
    EXPECT_FALSE(OffscreenWebView2::TryUnwrapSimplePatternImageSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>"
        "<defs><pattern id='p' width='100' height='100' patternTransform='rotate(45)'>"
        "<image width='100' height='100' xlink:href='data:image/png;base64,AA=='/></pattern></defs>"
        "<rect width='100' height='100' fill='url(#p)'/></svg>").has_value());

    EXPECT_FALSE(OffscreenWebView2::TryUnwrapSimplePatternImageSvg(
        "<svg xmlns='http://www.w3.org/2000/svg'>"
        "<defs><pattern id='p' width='100' height='100'><rect width='100' height='100' fill='red'/></pattern></defs>"
        "<rect width='100' height='100' fill='url(#p)'/></svg>").has_value());
}

TEST(WebViewRoiProjection, UnifiedFullDocAndWideBannerRoiBehavior) {
    uint32_t outW = 0, outH = 0;

    // Small icon (65x65) opens with crisp 2K full-document floor (2048x2048) to avoid
    // SwapChain churn during initial window-resize zoom.
    QuickView::ComputeFullDocBounds(65.0f, 65.0f, 8.0f, 16384u, true, outW, outH);
    EXPECT_EQ(outW, 2048u);
    EXPECT_EQ(outH, 2048u);

    // Ultra-wide 8000x400 banner at 1:1 zoom (displayZoom = 1.0) in 4K viewport:
    // Automatically enters ROI so width stays 100% 1:1 crisp instead of downscaling to 4096px!
    const auto wideBannerRoi = QuickView::ComputeSvgRoiProjection(
        8000.0f, 400.0f, 1.0f, 0.0f, 0.0f, 0.0f, 3840.0f, 2160.0f,
        0.0f, 1.0f, 1.0f, 16384u, false);
    EXPECT_TRUE(wideBannerRoi.useRoi);
    EXPECT_NEAR(wideBannerRoi.renderScale, 1.0, 1e-6);
    EXPECT_NEAR(wideBannerRoi.vbW, static_cast<double>(wideBannerRoi.boundsW), 1e-4);
}

TEST(WebViewRoiProjection, SafeTileDimsDeliver1To1Native4KAndCap8K) {
    float tileW = 0.0f, tileH = 0.0f, capScale = 0.0f;
    // 4K (3840x2160) * 1.30 overscan = 4992x2808 (14.02MP <= 15MP): 100% native 1:1 capScale == 1.0!
    QuickView::ComputeSafeWebViewTileDims(3840.0f, 2160.0f, 16384u, tileW, tileH, capScale);
    EXPECT_FLOAT_EQ(capScale, 1.0f);
    EXPECT_NEAR(tileW, 4992.0f, 1.0f);
    EXPECT_NEAR(tileH, 2808.0f, 1.0f);

    // 8K (7680x4320) stays safely capped within 4992px / 15MP SwapChain budget.
    QuickView::ComputeSafeWebViewTileDims(7680.0f, 4320.0f, 16384u, tileW, tileH, capScale);
    EXPECT_LT(capScale, 1.0f);
    EXPECT_LE(tileW, static_cast<float>(QuickView::kMaxWebViewTileAxis) + 1.0f);
    EXPECT_LE(tileH, static_cast<float>(QuickView::kMaxWebViewTileAxis) + 1.0f);
    EXPECT_LE(static_cast<double>(tileW) * static_cast<double>(tileH),
              static_cast<double>(QuickView::kMaxWebViewSurfacePixels) * 1.001);
}

TEST(WebViewRoiProjection, HysteresisSwitchesBetweenFullDocAndRoiCleanly) {
    // 1000x800 image in 1920x1080 viewport -> 1.30x limit is 2496x1404.
    // At displayZoom = 1.70 -> 1700x1360 (< 1404): stays in Full-Document mode.
    auto pLow = QuickView::ComputeSvgRoiProjection(
        1000.0f, 800.0f, 1.70f, 0.0f, 0.0f, 0.0f, 1920.0f, 1080.0f,
        0.0f, 1.0f, 1.0f, 16384u, false);
    EXPECT_FALSE(pLow.useRoi);

    // At displayZoom = 1.90 -> 1900x1520 (> 1.05 * 1404 = 1474.2): enters ROI mode.
    auto pHigh = QuickView::ComputeSvgRoiProjection(
        1000.0f, 800.0f, 1.90f, 0.0f, 0.0f, 0.0f, 1920.0f, 1080.0f,
        0.0f, 1.0f, 1.0f, 16384u, false);
    EXPECT_TRUE(pHigh.useRoi);

    // Inside hysteresis band (1360 vs 0.90*1404=1263.6) stays in previous mode.
    auto pStayInRoi = QuickView::ComputeSvgRoiProjection(
        1000.0f, 800.0f, 1.70f, 0.0f, 0.0f, 0.0f, 1920.0f, 1080.0f,
        0.0f, 1.0f, 1.0f, 16384u, true);
    EXPECT_TRUE(pStayInRoi.useRoi);
}

TEST(WebViewRoiProjection, UnboundedExtremeZoomMatchesPanRotateFlipExactly) {
    // 1000x zoom (1,000,000 x 800,000 virtual pixels = 260x 4K width!) on 1000x800 SVG in 4K (3840x2160)
    // with pinned gallery (height 160 -> effH=2000)
    const float displayZoom = 1000.0f;
    const float panX = 500.0f;
    const float galleryH = 160.0f;
    const float panY = -200.0f + galleryH * 0.5f;
    auto proj = QuickView::ComputeSvgRoiProjection(
        1000.0f, 800.0f, displayZoom, panX, panY, galleryH, 3840.0f, 2000.0f,
        0.0f, 1.0f, 1.0f, 16384u, false);
    ASSERT_TRUE(proj.useRoi);
    EXPECT_EQ(proj.boundsW, 4992u);
    EXPECT_EQ(proj.boundsH, 2600u);
    EXPECT_FLOAT_EQ(proj.capScale, 1.0f);
    EXPECT_DOUBLE_EQ(proj.renderScale, 1000.0);
    EXPECT_NEAR(proj.cxOffset, -0.5f, 1e-4f);
    EXPECT_NEAR(proj.cyOffset, 0.2f, 1e-4f);
    EXPECT_NEAR(proj.vbW, 4.992, 1e-6);
    EXPECT_NEAR(proj.vbH, 2.600, 1e-6);
    EXPECT_NEAR(proj.vbX + proj.vbW * 0.5, 499.5, 1e-6);
    EXPECT_NEAR(proj.vbY + proj.vbH * 0.5, 400.2, 1e-6);

    // 90 deg CW + FlipX = -1: bounds swap to (2600, 4992), M^-1 maps screen (-0.5, 0) -> (0, 0.5).
    auto projRotFlip = QuickView::ComputeSvgRoiProjection(
        1000.0f, 800.0f, displayZoom, 500.0f, galleryH * 0.5f, galleryH, 3840.0f, 2000.0f,
        90.0f, -1.0f, 1.0f, 16384u, true);
    ASSERT_TRUE(projRotFlip.useRoi);
    EXPECT_EQ(projRotFlip.boundsW, 2600u);
    EXPECT_EQ(projRotFlip.boundsH, 4992u);
    EXPECT_NEAR(projRotFlip.cxOffset, 0.0f, 1e-4f);
    EXPECT_NEAR(projRotFlip.cyOffset, 0.5f, 1e-4f);
}

namespace {

LRESULT CALLBACK TestWebHostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void PumpTestMessages(DWORD durationMs) {
    const ULONGLONG start = GetTickCount64();
    MSG msg{};
    while (GetTickCount64() - start < durationMs) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(5);
    }
}

struct LiveCaptureCtx {
    bool done = false;
    HRESULT hr = E_FAIL;
    static void OnDone(HRESULT code, void* ud) {
        auto* self = static_cast<LiveCaptureCtx*>(ud);
        self->hr = code;
        self->done = true;
    }
};

} // namespace

TEST(WebViewRoiProjection, LiveWebView2RendersRazorSharpDiagonalEdgeAtMulti4KZoom) {
    // Match QuickView.exe PerMonitorV2 DPI awareness so WebView2 renders exact 1:1 physical pixels.
    const DPI_AWARENESS_CONTEXT prevDpiCtx =
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    struct DpiGuard {
        DPI_AWARENESS_CONTEXT prev;
        ~DpiGuard() { if (prev) SetThreadDpiAwarenessContext(prev); }
    } dpiGuard{prevDpiCtx};

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct CoGuard {
        HRESULT hr;
        ~CoGuard() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } coGuard{coHr};

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TestWebHostWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"QuickView.TestWebContentHostWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"QVWebTest", WS_POPUP,
        -2000, -2000, 640, 480,
        nullptr, nullptr, wc.hInstance, nullptr);
    ASSERT_NE(hwnd, nullptr);
    struct HwndGuard {
        HWND h;
        ~HwndGuard() { if (h) DestroyWindow(h); }
    } hwndGuard{hwnd};

    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION,
        &d3dDevice, nullptr, nullptr);
    if (FAILED(hr)) {
        GTEST_SKIP() << "Hardware D3D11 device unavailable for DirectComposition test.";
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    ASSERT_HRESULT_SUCCEEDED(d3dDevice.As(&dxgiDevice));
    Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> dcompDevice;
    hr = DCompositionCreateDevice2(dxgiDevice.Get(), IID_PPV_ARGS(&dcompDevice));
    if (FAILED(hr) || !dcompDevice) {
        GTEST_SKIP() << "DirectComposition desktop device unavailable.";
    }

    QuickView::WebContentHost host;

    // 100x100 complex SVG containing BOTH <filter><feDropShadow/></filter> and <foreignObject>,
    // with a crisp 45-degree black/white diagonal boundary (y = x) passing right through (50, 50)!
    static constexpr std::string_view kDiagFilterSvg =
        "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='100' viewBox='0 0 100 100'>"
        "<defs><filter id='ds' x='-10%' y='-10%' width='120%' height='120%'>"
        "<feDropShadow dx='0.2' dy='0.2' stdDeviation='0.3' flood-opacity='0.2'/>"
        "</filter></defs>"
        "<rect x='0' y='0' width='100' height='100' fill='#000000'/>"
        "<polygon points='100,0 100,100 0,100' fill='#ffffff'/>"
        "<g filter='url(#ds)'><circle cx='10' cy='10' r='4' fill='#ff0000'/></g>"
        "<foreignObject x='2' y='80' width='30' height='15'><div>ok</div></foreignObject>"
        "</svg>";

    QuickView::WebContentPayload payload{};
    payload.kind = QuickView::WebContentKind::ComplexSvg;
    payload.intrinsicW = 100.0f;
    payload.intrinsicH = 100.0f;
    payload.utf8Document.assign(kDiagFilterSvg.data(), kDiagFilterSvg.size());

    hr = host.PresentOrQueue(hwnd, dcompDevice.Get(), std::move(payload), 4.0f, 16384u);
    if (FAILED(hr)) {
        GTEST_SKIP() << "WebView2 runtime unavailable in test environment.";
    }
    host.ApplyOpenLayout(4.0f, 16384u);

    const ULONGLONG initStart = GetTickCount64();
    while (!host.IsSurfaceRevealed() && !host.IsFailed() && GetTickCount64() - initStart < 10000ull) {
        PumpTestMessages(15);
    }
    if (host.IsFailed() || !host.IsReady()) {
        GTEST_SKIP() << "WebView2 controller initialization skipped/unavailable.";
    }
    ASSERT_TRUE(host.IsSurfaceRevealed());

    // Zoom to 500x (50,000 x 50,000 virtual pixels = 13x 4K width!) centered on (50, 50)!
    ASSERT_HRESULT_SUCCEEDED(host.SyncViewToViewport(
        500.0f, 0.0f, 0.0f, 0.0f, 640.0f, 480.0f,
        0.0f, 1.0f, 1.0f, /*isInteracting=*/false, /*isDragging=*/false, 16384u));

    const ULONGLONG roiStart = GetTickCount64();
    while (!host.IsReprojectionActive() && GetTickCount64() - roiStart < 5000ull) {
        PumpTestMessages(15);
    }
    PumpTestMessages(60);
    ASSERT_TRUE(host.IsReprojectionActive());

    Microsoft::WRL::ComPtr<IStream> pngStream;
    ASSERT_HRESULT_SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &pngStream));
    LiveCaptureCtx capCtx{};
    ASSERT_HRESULT_SUCCEEDED(host.CaptureLiveTilePng(pngStream.Get(), &LiveCaptureCtx::OnDone, &capCtx));
    const ULONGLONG capStart = GetTickCount64();
    while (!capCtx.done && GetTickCount64() - capStart < 5000ull) {
        PumpTestMessages(10);
    }
    ASSERT_TRUE(capCtx.done);
    ASSERT_HRESULT_SUCCEEDED(capCtx.hr);

    LARGE_INTEGER zero{};
    pngStream->Seek(zero, STREAM_SEEK_SET, nullptr);
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    ASSERT_HRESULT_SUCCEEDED(CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    ASSERT_HRESULT_SUCCEEDED(wic->CreateDecoderFromStream(
        pngStream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder));
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    ASSERT_HRESULT_SUCCEEDED(decoder->GetFrame(0, &frame));

    UINT w = 0, h = 0;
    ASSERT_HRESULT_SUCCEEDED(frame->GetSize(&w, &h));
    EXPECT_EQ(w, 832u); // 640 * 1.30 overscan
    EXPECT_EQ(h, 624u); // 480 * 1.30 overscan

    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    ASSERT_HRESULT_SUCCEEDED(wic->CreateFormatConverter(&conv));
    ASSERT_HRESULT_SUCCEEDED(conv->Initialize(
        frame.Get(), GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeCustom));

    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4u, 0);
    ASSERT_HRESULT_SUCCEEDED(conv->CopyPixels(
        nullptr, w * 4u, static_cast<UINT>(pixels.size()), pixels.data()));

    // Scan horizontal centerline y = h / 2 across the 45-degree diagonal at x = w / 2:
    // At 500x (50,000x50,000 virtual pixels), true root-viewBox vector rasterization keeps
    // the anti-aliased edge strictly <= 3 physical pixels wide!
    const UINT midY = h / 2u;
    const uint8_t* row = pixels.data() + static_cast<size_t>(midY) * w * 4u;
    UINT transitionPixels = 0;
    for (UINT x = w / 2u - 40u; x <= w / 2u + 40u; ++x) {
        const uint8_t lum = row[x * 4u + 1u];
        if (lum >= 16u && lum <= 239u) {
            ++transitionPixels;
        }
    }
    EXPECT_LT(row[(w / 2u - 8u) * 4u + 1u], 10u);  // Pure black 8px left of diagonal
    EXPECT_GT(row[(w / 2u + 8u) * 4u + 1u], 245u); // Pure white 8px right of diagonal
    EXPECT_LE(transitionPixels, 3u);               // Razor-sharp 1:1 physical-pixel vector edge!

    host.Shutdown();
}
