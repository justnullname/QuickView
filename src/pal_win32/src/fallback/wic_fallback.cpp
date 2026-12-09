#include "fallback_internal.h"
#include "../pal_internal.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace qv::pal::fallback {

namespace {

using Microsoft::WRL::ComPtr;

// 256 MiB pixel buffer budget fuse (audit 02#1).
constexpr uint64_t kWicMaxPixelBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kWicMaxInputBytes = 256ull * 1024ull * 1024ull;

struct Ole32Api {
    HRESULT(WINAPI* CoInitializeEx)(LPVOID, DWORD) = nullptr;
    void(WINAPI* CoUninitialize)() = nullptr;
    HRESULT(WINAPI* CoCreateInstance)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*) = nullptr;
    HRESULT(WINAPI* CreateStreamOnHGlobal)(HGLOBAL, BOOL, LPSTREAM*) = nullptr;
};

const Ole32Api& GetOle32Api() noexcept {
    static Ole32Api s_api;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE m = detail::LoadSysDll(L"ole32.dll");
        if (!m) return;
        s_api.CoInitializeEx = reinterpret_cast<HRESULT(WINAPI*)(LPVOID, DWORD)>(
            reinterpret_cast<void*>(::GetProcAddress(m, "CoInitializeEx")));
        s_api.CoUninitialize = reinterpret_cast<void(WINAPI*)()>(
            reinterpret_cast<void*>(::GetProcAddress(m, "CoUninitialize")));
        s_api.CoCreateInstance = reinterpret_cast<HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*)>(
            reinterpret_cast<void*>(::GetProcAddress(m, "CoCreateInstance")));
        s_api.CreateStreamOnHGlobal = reinterpret_cast<HRESULT(WINAPI*)(HGLOBAL, BOOL, LPSTREAM*)>(
            reinterpret_cast<void*>(::GetProcAddress(m, "CreateStreamOnHGlobal")));
    });
    return s_api;
}

// Pin Store HEIF/HEVC codec DLLs once loaded so RTWorkQ background threads never race LdrUnloadDll.
void PinStoreCodecModulesIfLoaded() noexcept {
    static constexpr const wchar_t* kStoreDlls[] = {
        L"msheif_store.dll",
        L"HEVCDECODER_STORE.dll",
    };
    for (const wchar_t* name : kStoreDlls) {
        HMODULE h = nullptr;
        (void)::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            name, &h);
        if (!h) {
            (void)::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, name, &h);
        }
    }
}

bool RasterizeWicOnWorker(IWICImagingFactory* factory,
                          const Ole32Api& ole,
                          qv::core::IByteSource& src,
                          uint32_t target_max_edge,
                          qv::core::PixelFrame& out_frame) {
    if (!factory || !ole.CreateStreamOnHGlobal) return false;
    const uint64_t total = src.Size();
    if (total == 0 || total > kWicMaxInputBytes) return false;

    const size_t len = static_cast<size_t>(total);
    HGLOBAL hglob = ::GlobalAlloc(GMEM_MOVEABLE, len + 64u);
    if (!hglob) return false;
    void* dst_mem = ::GlobalLock(hglob);
    if (!dst_mem) {
        ::GlobalFree(hglob);
        return false;
    }
    bool copy_ok = false;
    if (src.IsMapped()) {
        const auto view = src.MappedView();
        if (view.size() >= len) {
            std::memcpy(dst_mem, view.data(), len);
            copy_ok = true;
        }
    } else {
        copy_ok = (src.ReadAt(0, std::span<uint8_t>(static_cast<uint8_t*>(dst_mem), len)) == len);
    }
    if (copy_ok) {
        std::memset(static_cast<uint8_t*>(dst_mem) + len, 0, 64u);
    }
    ::GlobalUnlock(hglob);
    if (!copy_ok) {
        ::GlobalFree(hglob);
        return false;
    }

    ComPtr<IStream> stream;
    HRESULT hr = ole.CreateStreamOnHGlobal(hglob, TRUE, &stream);
    if (FAILED(hr) || !stream) {
        ::GlobalFree(hglob);
        return false;
    }
    ULARGE_INTEGER ulen{};
    ulen.QuadPart = len;
    (void)stream->SetSize(ulen);

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(
        stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    PinStoreCodecModulesIfLoaded();
    if (FAILED(hr) || !decoder) return false;

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) return false;

    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) return false;

    const uint64_t raw_bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ull;
    uint32_t dst_w = w;
    uint32_t dst_h = h;
    if (target_max_edge > 0u && (w > target_max_edge || h > target_max_edge)) {
        const double s = std::min(static_cast<double>(target_max_edge) / w,
                                  static_cast<double>(target_max_edge) / h);
        dst_w = std::max(1u, static_cast<uint32_t>(std::lround(w * s)));
        dst_h = std::max(1u, static_cast<uint32_t>(std::lround(h * s)));
    } else if (raw_bytes > kWicMaxPixelBytes) {
        return false;
    }

    ComPtr<IWICBitmapSource> source = frame;
    if (dst_w != w || dst_h != h) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(source.Get(), dst_w, dst_h, WICBitmapInterpolationModeFant))) {
            source = scaler;
        } else {
            return false;
        }
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter) return false;
    hr = converter->Initialize(
        source.Get(), GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return false;

    auto pf = qv::core::AllocateBgra8Frame(dst_w, dst_h);
    if (!pf.IsValid()) return false;

    const UINT buf_size = static_cast<UINT>(static_cast<size_t>(pf.planes[0].stride) * dst_h);
    hr = converter->CopyPixels(nullptr, pf.planes[0].stride, buf_size, pf.planes[0].ptr);
    PinStoreCodecModulesIfLoaded();
    if (FAILED(hr)) return false;

    pf.source_width = w;
    pf.source_height = h;
    pf.color.is_premultiplied = false;
    pf.color.has_alpha = true;
    out_frame = std::move(pf);
    return true;
}

// Lazy-started resident MTA WIC worker: zero cold-boot cost, persistent IWICImagingFactory,
// explicit Shutdown() from Win32Platform destructor (never blocks during static teardown).
class WicResidentWorker {
public:
    bool Execute(qv::core::IByteSource& src, uint32_t target_max_edge, qv::core::PixelFrame& out_frame) {
        std::lock_guard<std::mutex> call_lk(call_mtx_);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (shutting_down_) return false;
            if (!started_) {
                started_ = true;
                worker_ = std::thread([this]() { ThreadMain(); });
            }
            req_src_ = &src;
            req_max_edge_ = target_max_edge;
            req_out_ = &out_frame;
            req_ok_ = false;
            has_job_ = true;
            job_done_ = false;
        }
        cv_req_.notify_one();

        std::unique_lock<std::mutex> lk(mtx_);
        cv_done_.wait(lk, [this]() { return job_done_ || shutting_down_; });
        return req_ok_;
    }

    void Shutdown() noexcept {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!started_ || shutting_down_) return;
            shutting_down_ = true;
            to_join = std::move(worker_);
        }
        cv_req_.notify_one();
        cv_done_.notify_all();
        if (to_join.joinable()) {
            to_join.join();
        }
        std::lock_guard<std::mutex> lk(mtx_);
        started_ = false;
        shutting_down_ = false;
    }

private:
    void ThreadMain() {
        const auto& ole = GetOle32Api();
        bool need_uninit = false;
        if (ole.CoInitializeEx) {
            const HRESULT hr = ole.CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            need_uninit = (hr == S_OK || hr == S_FALSE);
        }

        ComPtr<IWICImagingFactory> factory;
        if (ole.CoCreateInstance) {
            (void)ole.CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&factory));
        }

        for (;;) {
            qv::core::IByteSource* src = nullptr;
            uint32_t max_edge = 0;
            qv::core::PixelFrame* out = nullptr;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_req_.wait(lk, [this]() { return has_job_ || shutting_down_; });
                if (shutting_down_) break;
                src = req_src_;
                max_edge = req_max_edge_;
                out = req_out_;
                has_job_ = false;
            }
            const bool ok = (factory && src && out)
                                ? RasterizeWicOnWorker(factory.Get(), ole, *src, max_edge, *out)
                                : false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                req_ok_ = ok;
                job_done_ = true;
            }
            cv_done_.notify_one();
        }

        factory.Reset();
        if (need_uninit && ole.CoUninitialize) {
            ole.CoUninitialize();
        }
    }

    std::mutex              call_mtx_;
    std::mutex              mtx_;
    std::condition_variable cv_req_;
    std::condition_variable cv_done_;
    std::thread             worker_;
    bool                    started_ = false;
    bool                    shutting_down_ = false;
    bool                    has_job_ = false;
    bool                    job_done_ = false;
    qv::core::IByteSource*  req_src_ = nullptr;
    uint32_t                req_max_edge_ = 0;
    qv::core::PixelFrame*   req_out_ = nullptr;
    bool                    req_ok_ = false;
};

WicResidentWorker& GetWicWorker() noexcept {
    static WicResidentWorker s_worker;
    return s_worker;
}

} // namespace

bool RasterizeWic(qv::core::IByteSource& src, uint32_t target_max_edge,
                  qv::core::PixelFrame& out_frame) {
    return GetWicWorker().Execute(src, target_max_edge, out_frame);
}

void ShutdownWicWorker() noexcept {
    GetWicWorker().Shutdown();
}

} // namespace qv::pal::fallback
