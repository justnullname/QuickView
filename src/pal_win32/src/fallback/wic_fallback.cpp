#include "fallback_internal.h"
#include "../pal_internal.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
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
    });
    return s_api;
}

bool IsCancelled(const bool* cancel_flag) noexcept {
    return cancel_flag &&
           std::atomic_ref<bool>(*const_cast<bool*>(cancel_flag)).load(std::memory_order_acquire);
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

// Detect extended-range / FP16 / FP32 / FixedPoint / 16-bit WIC formats (e.g. HDR JXR).
// These must bypass slow software IWICBitmapScaler and preserve linear scRGB HDR via RGBA16F.
bool IsWicHighDynamicOrWideFormat(const WICPixelFormatGUID& fmt) noexcept {
    return fmt == GUID_WICPixelFormat64bppRGBAHalf ||
           fmt == GUID_WICPixelFormat64bppPRGBAHalf ||
           fmt == GUID_WICPixelFormat64bppRGBHalf ||
           fmt == GUID_WICPixelFormat48bppRGBHalf ||
           fmt == GUID_WICPixelFormat128bppRGBAFloat ||
           fmt == GUID_WICPixelFormat128bppPRGBAFloat ||
           fmt == GUID_WICPixelFormat128bppRGBFloat ||
           fmt == GUID_WICPixelFormat96bppRGBFloat ||
           fmt == GUID_WICPixelFormat32bppGrayFloat ||
           fmt == GUID_WICPixelFormat16bppGrayHalf ||
           fmt == GUID_WICPixelFormat32bppRGBE ||
           fmt == GUID_WICPixelFormat64bppRGBAFixedPoint ||
           fmt == GUID_WICPixelFormat64bppRGBFixedPoint ||
           fmt == GUID_WICPixelFormat48bppRGBFixedPoint ||
           fmt == GUID_WICPixelFormat96bppRGBFixedPoint ||
           fmt == GUID_WICPixelFormat128bppRGBAFixedPoint ||
           fmt == GUID_WICPixelFormat16bppGrayFixedPoint ||
           fmt == GUID_WICPixelFormat32bppGrayFixedPoint ||
           fmt == GUID_WICPixelFormat32bppRGBA1010102XR ||
           fmt == GUID_WICPixelFormat32bppRGBA1010102 ||
           fmt == GUID_WICPixelFormat32bppBGR101010 ||
           fmt == GUID_WICPixelFormat64bppRGBA ||
           fmt == GUID_WICPixelFormat64bppPRGBA ||
           fmt == GUID_WICPixelFormat64bppRGB ||
           fmt == GUID_WICPixelFormat48bppRGB ||
           fmt == GUID_WICPixelFormat48bppBGR;
}

// Extract embedded ICC color profile (or EXIF color space hint) from a WIC frame so
// wide-gamut WIC-decoded images (e.g. Display P3 HEIC) enter the 3D LUT CMS pipeline.
uint64_t Fnv1a64Icc(const uint8_t* data, size_t size) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

void AttachWicColorContext(IWICImagingFactory* factory,
                           IWICBitmapFrameDecode* frame,
                           qv::core::PixelFrame& pf) noexcept {
    if (!factory || !frame) return;
    UINT count = 0;
    if (FAILED(frame->GetColorContexts(0, nullptr, &count)) || count == 0u) return;
    const UINT capped = std::min<UINT>(count, 8u);
    ComPtr<IWICColorContext> ctx_holders[8]{};
    IWICColorContext* raw_ctxs[8]{};
    for (UINT i = 0; i < capped; ++i) {
        if (FAILED(factory->CreateColorContext(&ctx_holders[i])) || !ctx_holders[i]) return;
        raw_ctxs[i] = ctx_holders[i].Get();
    }
    UINT actual = 0;
    if (FAILED(frame->GetColorContexts(capped, raw_ctxs, &actual)) || actual == 0u) return;

    for (UINT i = 0; i < std::min<UINT>(actual, capped); ++i) {
        WICColorContextType ctype = WICColorContextUninitialized;
        if (FAILED(raw_ctxs[i]->GetType(&ctype))) continue;
        if (ctype == WICColorContextProfile) {
            UINT cb = 0;
            if (FAILED(raw_ctxs[i]->GetProfileBytes(0, nullptr, &cb))) continue;
            if (cb < 128u || cb > 16u * 1024u * 1024u) continue;
            uint8_t* buf = qv::core::AllocFrameBytes(cb);
            if (!buf) continue;
            UINT got = 0;
            if (SUCCEEDED(raw_ctxs[i]->GetProfileBytes(cb, buf, &got)) &&
                got >= 128u && std::memcmp(buf + 36u, "acsp", 4u) == 0) {
                pf.owned_icc_buf = buf;
                pf.color.icc_bytes = buf;
                pf.color.icc_size = got;
                pf.color.icc_hash64 = Fnv1a64Icc(buf, got);
                return;
            }
            qv::core::FreeFrameBytes(nullptr, buf);
        } else if (ctype == WICColorContextExifColorSpace &&
                   pf.color.primaries == qv::core::ColorPrimaries::Unknown) {
            UINT cs = 0;
            if (SUCCEEDED(raw_ctxs[i]->GetExifColorSpace(&cs))) {
                if (cs == 1u) {
                    pf.color.primaries = qv::core::ColorPrimaries::SRGB;
                    pf.color.transfer = qv::core::TransferFn::SRGB;
                } else if (cs == 2u) {
                    pf.color.primaries = qv::core::ColorPrimaries::AdobeRGB;
                    pf.color.transfer = qv::core::TransferFn::Gamma22;
                }
            }
        }
    }
}

bool DecodeWicFrame(IWICImagingFactory* factory,
                    IWICBitmapDecoder* decoder,
                    uint32_t target_max_edge,
                    const bool* cancel_flag,
                    qv::core::PixelFrame& out_frame) {
    if (!factory || !decoder || IsCancelled(cancel_flag)) return false;

    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame || IsCancelled(cancel_flag)) return false;

    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) return false;

    WICPixelFormatGUID src_fmt{};
    hr = frame->GetPixelFormat(&src_fmt);
    if (FAILED(hr)) return false;

    const bool is_hdr_or_wide = IsWicHighDynamicOrWideFormat(src_fmt);
    if (is_hdr_or_wide) {
        // Skip IWICBitmapScaler entirely for HDR/wide formats (avoids multi-second software scaling)
        // and convert directly to linear scRGB RGBA16F.
        const uint64_t fp16_bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 8ull;
        if (fp16_bytes > kWicMaxPixelBytes) return false;

        ComPtr<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter) return false;
        hr = converter->Initialize(
            frame.Get(), GUID_WICPixelFormat64bppRGBAHalf,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
        if (FAILED(hr) || IsCancelled(cancel_flag)) return false;

        auto pf = qv::core::AllocateRgba16fFrame(w, h);
        if (!pf.IsValid()) return false;

        const UINT buf_size = static_cast<UINT>(static_cast<size_t>(pf.planes[0].stride) * h);
        hr = converter->CopyPixels(nullptr, pf.planes[0].stride, buf_size, pf.planes[0].ptr);
        PinStoreCodecModulesIfLoaded();
        if (FAILED(hr) || IsCancelled(cancel_flag)) return false;

        pf.source_width = w;
        pf.source_height = h;
        pf.color.primaries = qv::core::ColorPrimaries::SRGB;
        pf.color.transfer = qv::core::TransferFn::Linear;
        pf.color.nominal_bits = 16;
        pf.color.is_premultiplied = false;
        pf.color.has_alpha = true;
        out_frame = std::move(pf);
        return true;
    }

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
    if (FAILED(hr) || IsCancelled(cancel_flag)) return false;

    auto pf = qv::core::AllocateBgra8Frame(dst_w, dst_h);
    if (!pf.IsValid()) return false;

    const UINT buf_size = static_cast<UINT>(static_cast<size_t>(pf.planes[0].stride) * dst_h);
    hr = converter->CopyPixels(nullptr, pf.planes[0].stride, buf_size, pf.planes[0].ptr);
    PinStoreCodecModulesIfLoaded();
    if (FAILED(hr) || IsCancelled(cancel_flag)) return false;

    pf.source_width = w;
    pf.source_height = h;
    pf.color.is_premultiplied = false;
    pf.color.has_alpha = true;
    AttachWicColorContext(factory, frame.Get(), pf);
    out_frame = std::move(pf);
    return true;
}

bool RasterizeWicOnWorker(IWICImagingFactory* factory,
                          qv::core::IByteSource& src,
                          uint32_t target_max_edge,
                          const bool* cancel_flag,
                          qv::core::PixelFrame& out_frame) {
    if (!factory || IsCancelled(cancel_flag)) return false;
    const uint64_t total = src.Size();
    if (total == 0 || total > kWicMaxInputBytes) return false;

    // 1. Primary path: IWICStream::InitializeFromMemory (zero HGlobal IStream, avoids MF ByteStream hang).
    if (total <= 0xFFFFFFFFull) {
        std::vector<uint8_t> mem_buf;
        const uint8_t* data_ptr = nullptr;
        size_t data_len = 0;
        if (src.IsMapped()) {
            const auto view = src.MappedView();
            if (view.size() >= static_cast<size_t>(total)) {
                data_ptr = view.data();
                data_len = static_cast<size_t>(total);
            }
        } else {
            mem_buf.resize(static_cast<size_t>(total));
            if (src.ReadAt(0, mem_buf) == mem_buf.size()) {
                data_ptr = mem_buf.data();
                data_len = mem_buf.size();
            }
        }

        if (data_ptr && data_len > 0 && !IsCancelled(cancel_flag)) {
            ComPtr<IWICStream> wic_stream;
            if (SUCCEEDED(factory->CreateStream(&wic_stream)) && wic_stream &&
                SUCCEEDED(wic_stream->InitializeFromMemory(
                    const_cast<BYTE*>(data_ptr), static_cast<DWORD>(data_len)))) {
                ComPtr<IWICBitmapDecoder> decoder;
                const HRESULT hr = factory->CreateDecoderFromStream(
                    wic_stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
                PinStoreCodecModulesIfLoaded();
                if (SUCCEEDED(hr) && decoder &&
                    DecodeWicFrame(factory, decoder.Get(), target_max_edge, cancel_flag, out_frame)) {
                    return true;
                }
            }
        }
    }

    // 2. Fallback path: CreateDecoderFromFilename with real disk path for Store HEIF/codec edge cases.
    if (IsCancelled(cancel_flag)) return false;
    const std::string_view disk_path = src.SourcePathUtf8();
    if (!disk_path.empty()) {
        const std::u16string wpath = Utf8ToUtf16(disk_path);
        if (!wpath.empty()) {
            ComPtr<IWICBitmapDecoder> decoder;
            const HRESULT hr = factory->CreateDecoderFromFilename(
                reinterpret_cast<const wchar_t*>(wpath.c_str()), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnDemand, &decoder);
            PinStoreCodecModulesIfLoaded();
            if (SUCCEEDED(hr) && decoder &&
                DecodeWicFrame(factory, decoder.Get(), target_max_edge, cancel_flag, out_frame)) {
                return true;
            }
        }
    }

    return false;
}

// Lazy-started resident MTA WIC worker: zero cold-boot cost, persistent IWICImagingFactory,
// explicit Shutdown() from Win32Platform destructor (never blocks during static teardown).
class WicResidentWorker {
public:
    bool Execute(qv::core::IByteSource& src, uint32_t target_max_edge,
                 qv::core::PixelFrame& out_frame, const bool* cancel_flag) {
        if (IsCancelled(cancel_flag)) return false;
        std::lock_guard<std::mutex> call_lk(call_mtx_);
        if (IsCancelled(cancel_flag)) return false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (shutting_down_) return false;
            if (!started_) {
                started_ = true;
                worker_ = std::thread([this]() { ThreadMain(); });
            }
            req_src_ = &src;
            req_max_edge_ = target_max_edge;
            req_cancel_ = cancel_flag;
            req_out_ = &out_frame;
            req_ok_ = false;
            has_job_ = true;
            job_done_ = false;
        }
        cv_req_.notify_one();

        std::unique_lock<std::mutex> lk(mtx_);
        cv_done_.wait(lk, [this]() { return job_done_; });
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
            const bool* cancel = nullptr;
            qv::core::PixelFrame* out = nullptr;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_req_.wait(lk, [this]() { return has_job_ || shutting_down_; });
                if (shutting_down_) {
                    if (has_job_) {
                        has_job_ = false;
                        req_src_ = nullptr;
                        req_max_edge_ = 0;
                        req_cancel_ = nullptr;
                        req_out_ = nullptr;
                        req_ok_ = false;
                        job_done_ = true;
                        lk.unlock();
                        cv_done_.notify_one();
                    }
                    break;
                }
                src = req_src_;
                max_edge = req_max_edge_;
                cancel = req_cancel_;
                out = req_out_;
                has_job_ = false;
            }
            const bool ok = (factory && src && out)
                                ? RasterizeWicOnWorker(factory.Get(), *src, max_edge, cancel, *out)
                                : false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                req_src_ = nullptr;
                req_max_edge_ = 0;
                req_cancel_ = nullptr;
                req_out_ = nullptr;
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
    const bool*             req_cancel_ = nullptr;
    qv::core::PixelFrame*   req_out_ = nullptr;
    bool                    req_ok_ = false;
};

WicResidentWorker& GetWicWorker() noexcept {
    static WicResidentWorker s_worker;
    return s_worker;
}

} // namespace

bool RasterizeWic(qv::core::IByteSource& src, uint32_t target_max_edge,
                  qv::core::PixelFrame& out_frame, const bool* cancel_flag) {
    return GetWicWorker().Execute(src, target_max_edge, out_frame, cancel_flag);
}

void ShutdownWicWorker() noexcept {
    GetWicWorker().Shutdown();
}

} // namespace qv::pal::fallback
