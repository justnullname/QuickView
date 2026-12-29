#include "fallback_internal.h"
#include "../pal_internal.h"
#include <windows.h>
#include <d2d1_1.h>
#include <d3d10.h>
#include <d3d11.h>
#include <dxgi.h>
#include <roapi.h>
#include <shcore.h>
#include <windows.data.pdf.h>
#include <windows.data.pdf.interop.h>
#include <windows.storage.streams.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

namespace qv::pal::fallback {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
namespace PdfAbi = ABI::Windows::Data::Pdf;
namespace StreamsAbi = ABI::Windows::Storage::Streams;
namespace FoundAbi = ABI::Windows::Foundation;

constexpr uint32_t kDefaultPdfLongEdge = 2400u;
constexpr uint32_t kMaxPdfLongEdge = 4096u;
constexpr uint64_t kMaxPdfInputBytes = 128ull * 1024ull * 1024ull;

struct PdfDynamicApi {
    bool ready = false;
    HRESULT(WINAPI* CoGetApartmentType)(APTTYPE*, APTTYPEQUALIFIER*) = nullptr;
    HRESULT(WINAPI* CoIncrementMTAUsage)(CO_MTA_USAGE_COOKIE*) = nullptr;
    HRESULT(WINAPI* CoDecrementMTAUsage)(CO_MTA_USAGE_COOKIE) = nullptr;
    HRESULT(WINAPI* RoInitialize)(RO_INIT_TYPE) = nullptr;
    void(WINAPI* RoUninitialize)() = nullptr;
    HRESULT(WINAPI* RoGetActivationFactory)(HSTRING, REFIID, void**) = nullptr;
    HRESULT(WINAPI* WindowsCreateStringReference)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*) = nullptr;
    HRESULT(WINAPI* CreateRandomAccessStreamOverStream)(IStream*, BSOS_OPTIONS, REFIID, void**) = nullptr;
    IStream*(WINAPI* SHCreateMemStream)(const BYTE*, UINT) = nullptr;
    HRESULT(WINAPI* D3D11CreateDevice)(
        IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT,
        UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**) = nullptr;
    HRESULT(WINAPI* D2D1CreateFactory)(
        D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*, void**) = nullptr;
    PFN_PDF_CREATE_RENDERER PdfCreateRenderer = nullptr;
};

template <typename Fn>
bool LoadProc(HMODULE m, const char* name, Fn& out) noexcept {
    if (!m) return false;
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(m, name)));
    return out != nullptr;
}

const PdfDynamicApi& GetPdfApi() noexcept {
    static PdfDynamicApi s_api;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE ole = detail::LoadSysDll(L"ole32.dll");
        HMODULE combase = detail::LoadSysDll(L"combase.dll");
        HMODULE shcore = detail::LoadSysDll(L"shcore.dll");
        HMODULE shlwapi = detail::LoadSysDll(L"shlwapi.dll");
        HMODULE d3d11 = detail::LoadSysDll(L"d3d11.dll");
        HMODULE d2d1 = detail::LoadSysDll(L"d2d1.dll");
        HMODULE pdf = detail::LoadSysDll(L"windows.data.pdf.dll");

        s_api.ready =
            LoadProc(ole, "CoGetApartmentType", s_api.CoGetApartmentType) &&
            LoadProc(ole, "CoIncrementMTAUsage", s_api.CoIncrementMTAUsage) &&
            LoadProc(ole, "CoDecrementMTAUsage", s_api.CoDecrementMTAUsage) &&
            LoadProc(combase, "RoInitialize", s_api.RoInitialize) &&
            LoadProc(combase, "RoUninitialize", s_api.RoUninitialize) &&
            LoadProc(combase, "RoGetActivationFactory", s_api.RoGetActivationFactory) &&
            LoadProc(combase, "WindowsCreateStringReference", s_api.WindowsCreateStringReference) &&
            LoadProc(shcore, "CreateRandomAccessStreamOverStream", s_api.CreateRandomAccessStreamOverStream) &&
            LoadProc(shlwapi, "SHCreateMemStream", s_api.SHCreateMemStream) &&
            LoadProc(d3d11, "D3D11CreateDevice", s_api.D3D11CreateDevice) &&
            LoadProc(d2d1, "D2D1CreateFactory", s_api.D2D1CreateFactory) &&
            LoadProc(pdf, "PdfCreateRenderer", s_api.PdfCreateRenderer);
    });
    return s_api;
}

class MtaRoGuard {
public:
    explicit MtaRoGuard(const PdfDynamicApi& api) noexcept : api_(api) {
        APTTYPE apt = APTTYPE_CURRENT;
        APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
        if (SUCCEEDED(api_.CoGetApartmentType(&apt, &qual))) {
            if (apt == APTTYPE_MAINSTA || apt == APTTYPE_STA) {
                is_sta_ = true;
                return;
            }
            if (apt == APTTYPE_MTA) {
                already_mta_ = true;
                return;
            }
        }
        hr_ = api_.RoInitialize(RO_INIT_MULTITHREADED);
        if (hr_ == RPC_E_CHANGED_MODE) {
            if (SUCCEEDED(api_.CoGetApartmentType(&apt, &qual)) &&
                (apt == APTTYPE_MTA || apt == APTTYPE_NA)) {
                already_mta_ = true;
            } else {
                is_sta_ = true;
            }
        }
    }
    ~MtaRoGuard() {
        if (!already_mta_ && SUCCEEDED(hr_)) {
            api_.RoUninitialize();
        }
    }
    bool IsReady() const noexcept { return !is_sta_ && (already_mta_ || SUCCEEDED(hr_)); }

private:
    const PdfDynamicApi& api_;
    HRESULT hr_ = E_FAIL;
    bool is_sta_ = false;
    bool already_mta_ = false;
};

struct AsyncWaitState {
    std::atomic<uint32_t> ref_count{1};
    HANDLE                evt = nullptr;
    std::atomic<HRESULT>  cb_hr{E_FAIL};

    void AddRef() noexcept { ref_count.fetch_add(1, std::memory_order_relaxed); }
    void Release() noexcept {
        if (ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (evt) ::CloseHandle(evt);
            delete this;
        }
    }
};

struct WaitStatePtr {
    AsyncWaitState* ptr = nullptr;
    explicit WaitStatePtr(AsyncWaitState* p) noexcept : ptr(p) {}
    WaitStatePtr(const WaitStatePtr& o) noexcept : ptr(o.ptr) { if (ptr) ptr->AddRef(); }
    WaitStatePtr(WaitStatePtr&& o) noexcept : ptr(o.ptr) { o.ptr = nullptr; }
    WaitStatePtr& operator=(const WaitStatePtr&) = delete;
    ~WaitStatePtr() { if (ptr) ptr->Release(); }
};

HRESULT AwaitPdfDoc(__FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument* op,
                    PdfAbi::IPdfDocument** out_doc) {
    if (!op || !out_doc) return E_INVALIDARG;
    *out_doc = nullptr;
    HANDLE evt = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!evt) return E_OUTOFMEMORY;
    auto* raw = new (std::nothrow) AsyncWaitState{};
    if (!raw) {
        ::CloseHandle(evt);
        return E_OUTOFMEMORY;
    }
    raw->evt = evt;
    WaitStatePtr state(raw);

    auto handler = Callback<__FIAsyncOperationCompletedHandler_1_Windows__CData__CPdf__CPdfDocument>(
        [st = state](__FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument*, AsyncStatus status) -> HRESULT {
            if (st.ptr) {
                HRESULT hr = (status == Completed) ? S_OK : (status == Canceled ? E_ABORT : E_FAIL);
                st.ptr->cb_hr.store(hr, std::memory_order_release);
                if (st.ptr->evt) ::SetEvent(st.ptr->evt);
            }
            return S_OK;
        });
    if (!handler) return E_OUTOFMEMORY;
    HRESULT hr = op->put_Completed(handler.Get());
    if (FAILED(hr)) return hr;
    if (::WaitForSingleObject(raw->evt, 30000u) != WAIT_OBJECT_0) {
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    const HRESULT cb = raw->cb_hr.load(std::memory_order_acquire);
    if (FAILED(cb)) return cb;
    return op->GetResults(out_doc);
}

struct PdfEngine {
    std::mutex mutex;
    CO_MTA_USAGE_COOKIE mta_cookie = nullptr;
    ComPtr<ID3D11Device> d3d_dev;
    ComPtr<ID3D11DeviceContext> d3d_ctx;
    ComPtr<IDXGIDevice> dxgi_dev;
    ComPtr<ID2D1Factory1> d2d_factory;
    ComPtr<ID2D1Device> d2d_dev;
    ComPtr<ID2D1DeviceContext> d2d_ctx;
    ComPtr<IPdfRendererNative> renderer;

    void ResetDevice() noexcept {
        if (d2d_ctx) d2d_ctx->SetTarget(nullptr);
        renderer.Reset();
        d2d_ctx.Reset();
        d2d_dev.Reset();
        d2d_factory.Reset();
        dxgi_dev.Reset();
        d3d_ctx.Reset();
        d3d_dev.Reset();
    }

    ~PdfEngine() {
        ResetDevice();
        const auto& api = GetPdfApi();
        if (mta_cookie && api.CoDecrementMTAUsage) {
            api.CoDecrementMTAUsage(mta_cookie);
        }
    }

    HRESULT EnsureDevice(const PdfDynamicApi& api) noexcept {
        if (d3d_dev && d3d_ctx && d2d_ctx && renderer) return S_OK;
        ResetDevice();
        if (!mta_cookie && api.CoIncrementMTAUsage) {
            (void)api.CoIncrementMTAUsage(&mta_cookie);
        }
        static constexpr D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = api.D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            kLevels, 4u, D3D11_SDK_VERSION, &d3d_dev, nullptr, &d3d_ctx);
        if (FAILED(hr)) {
            hr = api.D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                kLevels, 4u, D3D11_SDK_VERSION, &d3d_dev, nullptr, &d3d_ctx);
        }
        if (FAILED(hr) || !d3d_dev || !d3d_ctx) return FAILED(hr) ? hr : E_FAIL;

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3d_dev.As(&mt)) && mt) mt->SetMultithreadProtected(TRUE);

        hr = d3d_dev.As(&dxgi_dev);
        if (FAILED(hr) || !dxgi_dev) return hr;

        D2D1_FACTORY_OPTIONS opts{};
        hr = api.D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1),
                                   &opts, reinterpret_cast<void**>(d2d_factory.GetAddressOf()));
        if (FAILED(hr) || !d2d_factory) return hr;
        hr = d2d_factory->CreateDevice(dxgi_dev.Get(), &d2d_dev);
        if (FAILED(hr) || !d2d_dev) return hr;
        hr = d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_ctx);
        if (FAILED(hr) || !d2d_ctx) return hr;
        return api.PdfCreateRenderer(dxgi_dev.Get(), &renderer);
    }
};

PdfEngine& GetPdfEngine() {
    static PdfEngine s_engine;
    return s_engine;
}

class Win32FallbackRasterizer final : public IFallbackRasterizer {
public:
    bool RasterizePdfPageFallback(qv::core::IByteSource& src, uint32_t page_index,
                                  uint32_t target_max_edge, qv::core::PixelFrame& out_frame,
                                  uint32_t* out_page_count = nullptr) override {
        return RasterizePdfPage(src, page_index, nullptr, target_max_edge, 0u, out_frame, out_page_count);
    }
    bool RasterizePdfPageRoiFallback(qv::core::IByteSource& src, uint32_t page_index,
                                     const float norm_rect[4],
                                     uint32_t dst_w, uint32_t dst_h,
                                     qv::core::PixelFrame& out_frame) override {
        return RasterizePdfPage(src, page_index, norm_rect, dst_w, dst_h, out_frame);
    }
    bool RasterizeMetafileFallback(qv::core::IByteSource& src, uint32_t max_edge,
                                   qv::core::PixelFrame& out_frame) override {
        return RasterizeMetafile(src, max_edge, out_frame);
    }
    bool RasterizeWicFallback(qv::core::IByteSource& src, uint32_t target_max_edge,
                              qv::core::PixelFrame& out_frame,
                              const bool* cancel_flag = nullptr) override {
        return RasterizeWic(src, target_max_edge, out_frame, cancel_flag);
    }
    bool RecognizeOcrFallback(const qv::core::PixelFrame& bgra,
                              std::string_view lang_hint,
                              const bool* cancel_flag,
                              qv::core::OcrDocument& out_doc) override {
        return RecognizeOcrWinRt(bgra, lang_hint, cancel_flag, out_doc);
    }
};

} // namespace

bool RasterizePdfPage(qv::core::IByteSource& src, uint32_t page_index,
                      const float* norm_rect, uint32_t target_max_edge_or_w,
                      uint32_t explicit_h, qv::core::PixelFrame& out_frame,
                      uint32_t* out_page_count) {
    const uint64_t total = src.Size();
    if (total < 5u || total > kMaxPdfInputBytes) return false;

    const auto& api = GetPdfApi();
    if (!api.ready) return false;

    MtaRoGuard ro(api);
    if (!ro.IsReady()) return false; // Never call WinRT PDF from UI STA thread!

    std::vector<uint8_t> storage;
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (src.IsMapped()) {
        const auto view = src.MappedView();
        data = view.data();
        len = view.size();
    } else {
        storage.resize(static_cast<size_t>(total));
        if (src.ReadAt(0, storage) != storage.size()) return false;
        data = storage.data();
        len = storage.size();
    }
    if (std::memcmp(data, "%PDF-", 5) != 0) return false;

    auto& eng = GetPdfEngine();
    std::lock_guard<std::mutex> lock(eng.mutex);

    ComPtr<IStream> com_strm;
    com_strm.Attach(api.SHCreateMemStream(data, static_cast<UINT>(len)));
    if (!com_strm) return false;

    ComPtr<StreamsAbi::IRandomAccessStream> ras;
    if (FAILED(api.CreateRandomAccessStreamOverStream(com_strm.Get(), BSOS_DEFAULT, IID_PPV_ARGS(&ras))) || !ras) {
        return false;
    }

    HSTRING_HEADER hs_hdr{};
    HSTRING hs_cls = nullptr;
    constexpr wchar_t kPdfClass[] = L"Windows.Data.Pdf.PdfDocument";
    if (FAILED(api.WindowsCreateStringReference(kPdfClass, static_cast<UINT32>(std::size(kPdfClass) - 1), &hs_hdr, &hs_cls))) {
        return false;
    }

    ComPtr<PdfAbi::IPdfDocumentStatics> statics;
    if (FAILED(api.RoGetActivationFactory(hs_cls, IID_PPV_ARGS(&statics))) || !statics) return false;

    ComPtr<__FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument> load_op;
    if (FAILED(statics->LoadFromStreamAsync(ras.Get(), &load_op)) || !load_op) return false;

    ComPtr<PdfAbi::IPdfDocument> doc;
    if (FAILED(AwaitPdfDoc(load_op.Get(), &doc)) || !doc) return false;

    boolean is_pwd = FALSE;
    if (SUCCEEDED(doc->get_IsPasswordProtected(&is_pwd)) && is_pwd) return false;

    UINT32 page_count = 0;
    if (FAILED(doc->get_PageCount(&page_count)) || page_count == 0) return false;
    if (out_page_count) *out_page_count = page_count;

    ComPtr<PdfAbi::IPdfPage> page;
    if (FAILED(doc->GetPage((page_index < page_count) ? page_index : 0u, &page)) || !page) return false;

    FoundAbi::Size sz{};
    if (FAILED(page->get_Size(&sz)) || sz.Width <= 0.0f || sz.Height <= 0.0f) return false;

    PDF_RENDER_PARAMS params = PdfRenderParams();
    params.BackgroundColor = D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 1.0f};
    params.IgnoreHighContrast = TRUE;

    UINT dst_w = 1u, dst_h = 1u;
    if (norm_rect) {
        const float nL = std::clamp(norm_rect[0], 0.0f, 0.999f);
        const float nT = std::clamp(norm_rect[1], 0.0f, 0.999f);
        const float nR = std::clamp(norm_rect[2], nL + 0.001f, 1.0f);
        const float nB = std::clamp(norm_rect[3], nT + 0.001f, 1.0f);
        params.SourceRect = D2D1_RECT_F{nL * sz.Width, nT * sz.Height, nR * sz.Width, nB * sz.Height};
        dst_w = std::clamp(target_max_edge_or_w, 1u, kMaxPdfLongEdge);
        dst_h = std::clamp(explicit_h, 1u, kMaxPdfLongEdge);
    } else {
        const uint32_t target_long = std::clamp(
            target_max_edge_or_w ? target_max_edge_or_w : kDefaultPdfLongEdge, 1u, kMaxPdfLongEdge);
        const float scale = static_cast<float>(target_long) / std::max(sz.Width, sz.Height);
        dst_w = std::max(1u, static_cast<UINT>(std::lround(sz.Width * scale)));
        dst_h = std::max(1u, static_cast<UINT>(std::lround(sz.Height * scale)));
    }
    params.DestinationWidth = dst_w;
    params.DestinationHeight = dst_h;

    ComPtr<ID3D11Texture2D> rt_tex;
    ComPtr<ID3D11Texture2D> st_tex;

    auto render_once = [&]() -> HRESULT {
        HRESULT rhr = eng.EnsureDevice(api);
        if (FAILED(rhr)) return rhr;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = dst_w;
        td.Height = dst_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        rhr = eng.d3d_dev->CreateTexture2D(&td, nullptr, &rt_tex);
        if (FAILED(rhr)) return rhr;

        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        rhr = eng.d3d_dev->CreateTexture2D(&sd, nullptr, &st_tex);
        if (FAILED(rhr)) return rhr;

        ComPtr<IDXGISurface> surf;
        rhr = rt_tex.As(&surf);
        if (FAILED(rhr)) return rhr;

        D2D1_BITMAP_PROPERTIES1 bp{};
        bp.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
        bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        ComPtr<ID2D1Bitmap1> target_bmp;
        rhr = eng.d2d_ctx->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &target_bmp);
        if (FAILED(rhr)) return rhr;

        eng.d2d_ctx->SetTarget(target_bmp.Get());
        eng.d2d_ctx->BeginDraw();
        D2D1_MATRIX_3X2_F ident{};
        ident._11 = 1.0f;
        ident._22 = 1.0f;
        eng.d2d_ctx->SetTransform(ident);
        eng.d2d_ctx->Clear(D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 1.0f});
        rhr = eng.renderer->RenderPageToDeviceContext(page.Get(), eng.d2d_ctx.Get(), &params);
        const HRESULT end_hr = eng.d2d_ctx->EndDraw();
        eng.d2d_ctx->SetTarget(nullptr);
        return FAILED(rhr) ? rhr : end_hr;
    };

    HRESULT hr = render_once();
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        eng.ResetDevice();
        hr = render_once();
    }
    if (FAILED(hr) || !st_tex || !rt_tex) return false;

    eng.d3d_ctx->CopyResource(st_tex.Get(), rt_tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(eng.d3d_ctx->Map(st_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
        return false;
    }

    auto frame = qv::core::AllocateBgra8Frame(dst_w, dst_h);
    if (!frame.IsValid()) {
        eng.d3d_ctx->Unmap(st_tex.Get(), 0);
        return false;
    }
    const auto* src_px = static_cast<const uint8_t*>(mapped.pData);
    const size_t row_bytes = static_cast<size_t>(dst_w) * 4u;
    for (UINT y = 0; y < dst_h; ++y) {
        std::memcpy(frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride,
                    src_px + static_cast<size_t>(y) * mapped.RowPitch,
                    row_bytes);
    }
    eng.d3d_ctx->Unmap(st_tex.Get(), 0);

    frame.color.has_alpha = false;
    frame.color.is_premultiplied = false;
    out_frame = std::move(frame);
    return true;
}

std::unique_ptr<IFallbackRasterizer> CreateWin32FallbackRasterizer() {
    return std::make_unique<Win32FallbackRasterizer>();
}

} // namespace qv::pal::fallback
