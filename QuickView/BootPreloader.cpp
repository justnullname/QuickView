#include "BootPreloader.h"
#include "OffscreenWebView2.h"
#include "SupportedExtensions.h"
#include "DisplayColorInfo.h"
#include "EditState.h"
#include "MappedFile.h"
#include "TileTypes.h"
#include <algorithm>
#include <chrono>

extern AppConfig g_config;

namespace QuickView {

BootPreloader::~BootPreloader() {
    Cancel();
}

void BootPreloader::Cancel() {
    m_active.store(false, std::memory_order_release);
    m_hwnd.store(nullptr, std::memory_order_release);
    if (m_thread.joinable()) {
        m_thread.request_stop();
        m_thread.join();
    }
    std::lock_guard lock(m_mutex);
    m_data.reset();
}

void BootPreloader::SetNotifyHwnd(HWND hwnd) {
    m_hwnd.store(hwnd, std::memory_order_release);
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    if (data && data->frameReady.load(std::memory_order_acquire) && hwnd &&
        !data->notified.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(hwnd, WM_BOOT_FRAME_READY, 0, 0);
    }
}

void BootPreloader::Start(const std::wstring& imagePath) {
    Cancel();

    if (imagePath.empty()) return;

    auto data = std::make_shared<BootPreloadData>();
    data->path = imagePath;
    {
        std::lock_guard lock(m_mutex);
        m_data = data;
        m_active.store(true, std::memory_order_release);
    }

    m_thread = std::jthread([this, data](std::stop_token st) {
        if (st.stop_requested()) return;

        // Initialize COM for background codecs (WIC for HEIC/TIFF etc.)
        struct ComInitScope {
            bool succeeded = false;
            ComInitScope() {
                succeeded = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
            }
            ~ComInitScope() {
                if (succeeded) CoUninitialize();
            }
        } comScope;

        Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory));

        CImageLoader loader;
        if (wicFactory) {
            loader.Initialize(wicFactory.Get());
        }

        // 1. Establish single-pass MappedFile memory buffer
        data->mmf = std::make_shared<MappedFile>(data->path);
        if (st.stop_requested()) return;

        // Early non-blocking WebView2 prewarm signal for uncompressed SVGs (<1ms on MMF)
        if (data->mmf && data->mmf->IsValid() && data->mmf->size() > 0 &&
            QuickView::ExtEqualsIgnoreCase(QuickView::ExtensionOf(data->path), L".svg")) {
            const uint8_t* raw = data->mmf->data();
            const size_t rawSz = data->mmf->size();
            if (!(rawSz >= 2 && raw[0] == 0x1F && raw[1] == 0x8B)) {
                const std::string_view sv(reinterpret_cast<const char*>(raw), rawSz);
                if (QuickView::OffscreenWebView2::NeedsFallback(sv) &&
                    !QuickView::OffscreenWebView2::TryUnwrapSimplePatternImageSvg(sv).has_value()) {
                    data->isWebViewSvg.store(true, std::memory_order_release);
                }
            }
        }

        // 2. Peek Header & Orientation (First try Zero-Copy memory peek from MMF)
        bool peekedFromMem = false;
        if (data->mmf && data->mmf->IsValid() && data->mmf->size() >= 12) {
            CImageLoader::ImageInfo memInfo{};
            if (SUCCEEDED(loader.GetImageInfoFastFromMemory(data->mmf->data(), data->mmf->size(), &memInfo, data->path.c_str()))) {
                data->headerInfo.width = static_cast<int>(memInfo.width);
                data->headerInfo.height = static_cast<int>(memInfo.height);
                data->headerInfo.exifOrientation = memInfo.exifOrientation;
                data->headerInfo.format = memInfo.format;
                data->headerInfo.fileSize = data->mmf->size();
                if (data->headerInfo.width > 0 && data->headerInfo.height > 0) {
                    peekedFromMem = true;
                }
            }
        }

        if (!peekedFromMem) {
            data->headerInfo = loader.PeekHeader(data->path.c_str());
            if (data->headerInfo.width <= 0 || data->headerInfo.height <= 0 || data->headerInfo.format == L"Unknown") {
                CImageLoader::ImageInfo fastInfo{};
                if (SUCCEEDED(loader.GetImageInfoFast(data->path.c_str(), &fastInfo))) {
                    if (data->headerInfo.width <= 0 && fastInfo.width > 0)
                        data->headerInfo.width = static_cast<int>(fastInfo.width);
                    if (data->headerInfo.height <= 0 && fastInfo.height > 0)
                        data->headerInfo.height = static_cast<int>(fastInfo.height);
                    if (data->headerInfo.exifOrientation <= 1 && fastInfo.exifOrientation > 1)
                        data->headerInfo.exifOrientation = fastInfo.exifOrientation;
                    if (data->headerInfo.format == L"Unknown" && !fastInfo.format.empty())
                        data->headerInfo.format = fastInfo.format;
                }
                if (data->headerInfo.width <= 0 || data->headerInfo.height <= 0) {
                    UINT w = 0, h = 0;
                    if (SUCCEEDED(loader.GetImageSize(data->path.c_str(), &w, &h))) {
                        data->headerInfo.width = static_cast<int>(w);
                        data->headerInfo.height = static_cast<int>(h);
                    }
                }
            }
        }

        // Notify that header info is ready for window metrics calculation
        {
            std::lock_guard lock(m_mutex);
            data->headerReady.store(true, std::memory_order_release);
        }
        m_cvHeader.notify_all();

        auto notifyFrameCompletion = [this, &data]() {
            {
                std::lock_guard lock(m_mutex);
                data->frameReady.store(true, std::memory_order_release);
            }
            m_cvFrame.notify_all();

            HWND hNotify = m_hwnd.load(std::memory_order_acquire);
            if (hNotify && !data->notified.exchange(true, std::memory_order_acq_rel)) {
                PostMessageW(hNotify, WM_BOOT_FRAME_READY, 0, 0);
            }
        };

        if (st.stop_requested()) return;

        // 3. Evaluate Titan candidate criteria (defer if exceeding max possible standard surface or >16.77MP/>50MP)
        const int w = data->headerInfo.width;
        const int h = data->headerInfo.height;
        const bool shouldDeferToTitan =
            (w > 0 && h > 0) &&
            QuickView::ShouldTriggerTitanByDimensions(
                static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                QuickView::kMaxProbeStandardAxisLimit);

        if (shouldDeferToTitan) {
            // Leave Titan images to the multi-threaded pyramid tile scheduler, still
            // notifying UI so cold-start presentation never hangs waiting for WM_BOOT_FRAME_READY.
            data->isTitan.store(true, std::memory_order_release);
            notifyFrameCompletion();
            return;
        }

        // 4. Overlapped Decoding Pipeline (Execute in parallel with main thread window/DX initialization)
        auto frame = std::make_shared<RawImageFrame>();
        HRESULT hr = E_FAIL;
        std::wstring ldr;
        CImageLoader::ImageMetadata meta;

        QuickView::SimplePredicate checkCancel = {
            [](void* ctx) -> bool {
                auto* token = static_cast<std::stop_token*>(ctx);
                return token ? token->stop_requested() : false;
            },
            &st
        };

        // Resolve HDR target headroom selectively only for HDR/gain-map candidates
        // so normal SDR cold starts pay zero monitor-query latency.
        float targetHdrHeadroomStops = -1.0f;
        if (g_config.AdvancedColorMode == 0) {
            targetHdrHeadroomStops = 0.0f;
        } else {
            const auto& fmt = data->headerInfo.format;
            const bool isHdrGainMapCandidate =
                (fmt == L"AVIF" || fmt == L"HEIC" || fmt == L"HEIF" || fmt == L"JXL") ||
                (data->mmf && data->mmf->data() && data->mmf->size() > 0 &&
                 CImageLoader::HasJpegGainMapMarkers(data->mmf->data(), data->mmf->size()));
            if (isHdrGainMapCandidate) {
                POINT pt{};
                GetCursorPos(&pt);
                HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
                DisplayColorState dispState{};
                DisplayColorInfo::QueryMonitorState(hMon, &dispState);
                if (g_config.IsAdvancedColorEnabled(dispState.advancedColorActive)) {
                    targetHdrHeadroomStops = dispState.GetHdrHeadroomStops(g_config.HdrPeakNitsOverride);
                    if (g_config.AdvancedColorMode == 1 && targetHdrHeadroomStops <= 0.01f) {
                        const float fallbackPeak =
                            (g_config.HdrPeakNitsOverride > 0.0f) ? g_config.HdrPeakNitsOverride : 1000.0f;
                        targetHdrHeadroomStops = dispState.GetHdrHeadroomStops(fallbackPeak);
                    }
                } else {
                    targetHdrHeadroomStops = 0.0f;
                }
            }
        }

        // Prefer LoadToFrame with existing MMF so GainMap HDR, HDR headroom, and
        // cooperative cancellation all stay intact during boot decode.
        {
            LARGE_INTEGER liStart{};
            QueryPerformanceCounter(&liStart);
            data->decodeStartQpc.store(static_cast<uint64_t>(liStart.QuadPart), std::memory_order_release);
        }
        hr = loader.LoadToFrame(data->path.c_str(), frame.get(), nullptr, 0, 0, &ldr,
                                checkCancel, &meta, true, false, targetHdrHeadroomStops,
                                QuickView::ColorPrimaries::SRGB, data->mmf);
        {
            LARGE_INTEGER liEnd{};
            QueryPerformanceCounter(&liEnd);
            data->decodeEndQpc.store(static_cast<uint64_t>(liEnd.QuadPart), std::memory_order_release);
        }

        if (SUCCEEDED(hr) && frame->IsValid() && !st.stop_requested()) {
            if (frame->IsWebView()) {
                data->isWebViewSvg.store(true, std::memory_order_release);
            }
            if (frame->exifOrientation <= 1 && data->headerInfo.exifOrientation > 1) {
                frame->exifOrientation = data->headerInfo.exifOrientation;
            }
            if (meta.ExifOrientation <= 1 && frame->exifOrientation > 1) {
                meta.ExifOrientation = frame->exifOrientation;
            }
            if (meta.FileSize == 0) {
                meta.FileSize = data->headerInfo.fileSize;
            }
            if (meta.Format.empty() && !data->headerInfo.format.empty()) {
                meta.Format = data->headerInfo.format;
            }
            if (meta.FormatDetails.empty() && !frame->formatDetails.empty()) {
                meta.FormatDetails = frame->formatDetails;
            }
            if (meta.iccProfileData.empty() && !frame->iccProfile.empty()) {
                meta.iccProfileData.assign(frame->iccProfile.begin(), frame->iccProfile.end());
            }
            if (!meta.HasEmbeddedColorProfile.has_value()) {
                meta.HasEmbeddedColorProfile = !frame->iccProfile.empty();
            }
            if (meta.ColorSpace.empty() && !frame->iccProfile.empty()) {
                meta.ColorSpace = CImageLoader::ParseICCProfileName(
                    frame->iccProfile.data(), frame->iccProfile.size());
            }
            QuickView::MergeColorInfo(meta.colorInfo, frame->colorInfo);
            if (!meta.hdrMetadata.isValid && frame->hdrMetadata.isValid) {
                meta.hdrMetadata = frame->hdrMetadata;
            }
            frame->sourceFileSize = meta.FileSize;
            frame->sourceFormat = meta.Format;
            if (meta.LoaderName.empty() && !ldr.empty()) {
                meta.LoaderName = ldr;
            }
            data->rawFrame = std::move(frame);
            data->metadata = std::move(meta);
            data->loaderName = std::move(ldr);
            data->decodeSuccess = true;
        }

        notifyFrameCompletion();
    });
}

bool BootPreloader::GetHeader(CImageLoader::ImageHeaderInfo& outInfo, DWORD timeoutMs) {
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    if (!data) return false;

    auto checkInfo = [&]() -> bool {
        if (data->headerReady.load(std::memory_order_acquire) &&
            data->headerInfo.width > 0 && data->headerInfo.height > 0) {
            outInfo = data->headerInfo;
            return true;
        }
        if (data->frameReady.load(std::memory_order_acquire) && data->rawFrame) {
            outInfo = data->headerInfo;
            outInfo.width = data->rawFrame->width;
            outInfo.height = data->rawFrame->height;
            outInfo.exifOrientation = data->rawFrame->exifOrientation;
            return true;
        }
        return false;
    };

    if (checkInfo()) return true;

    if (timeoutMs > 0) {
        std::unique_lock lock(m_mutex);
        m_cvHeader.wait_for(lock, std::chrono::milliseconds(timeoutMs), [data]() {
            return data->headerReady.load(std::memory_order_acquire) || data->frameReady.load(std::memory_order_acquire);
        });
        if (checkInfo()) return true;
    }

    return false;
}

std::shared_ptr<RawImageFrame> BootPreloader::TakeFrame(CImageLoader::ImageMetadata* outMeta,
                                                         std::wstring* outLoaderName,
                                                         std::shared_ptr<MappedFile>* outMmf,
                                                         DWORD timeoutMs) {
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    if (!data) return nullptr;

    if (!data->frameReady.load(std::memory_order_acquire) && timeoutMs > 0) {
        std::unique_lock lock(m_mutex);
        m_cvFrame.wait_for(lock, std::chrono::milliseconds(timeoutMs), [data]() {
            return data->frameReady.load(std::memory_order_acquire);
        });
    }

    if (!data->frameReady.load(std::memory_order_acquire)) {
        return nullptr;
    }

    if (data->decodeSuccess && data->rawFrame) {
        if (outMeta) *outMeta = std::move(data->metadata);
        if (outLoaderName) *outLoaderName = std::move(data->loaderName);
        if (outMmf) *outMmf = std::move(data->mmf);
        return std::move(data->rawFrame);
    }

    return nullptr;
}

bool BootPreloader::GetDecodeTimestamps(uint64_t& outStartQpc, uint64_t& outEndQpc) const {
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    if (!data) return false;
    outStartQpc = data->decodeStartQpc.load(std::memory_order_acquire);
    outEndQpc = data->decodeEndQpc.load(std::memory_order_acquire);
    return outStartQpc > 0 && outEndQpc >= outStartQpc;
}

bool BootPreloader::IsTitan() const {
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    return data ? data->isTitan.load(std::memory_order_acquire) : false;
}

bool BootPreloader::IsWebViewSvg() const {
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    return data ? data->isWebViewSvg.load(std::memory_order_acquire) : false;
}

bool BootPreloader::IsFrameReady() const {
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    return data ? data->frameReady.load(std::memory_order_acquire) : false;
}

bool BootPreloader::IsActive() const {
    return m_active.load(std::memory_order_acquire);
}

std::wstring BootPreloader::GetPath() const {
    std::shared_ptr<BootPreloadData> data;
    {
        std::lock_guard lock(m_mutex);
        data = m_data;
    }
    return data ? data->path : std::wstring();
}

} // namespace QuickView
