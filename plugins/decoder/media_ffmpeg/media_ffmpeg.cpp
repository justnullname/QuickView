/*
 * QuickView FFmpeg Media & HEIF Decoder Plugin (QVX_IFACE_DECODER)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "qvx_core.h"
#include "qvx_decoder.h"

#include <windows.h>

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

#include <libheif/heif.h>
#include <libheif/heif_plugin.h>
#include <libheif/heif_tiling.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#ifndef QVX_PLUGIN_VERSION_STR
#error "QVX_PLUGIN_VERSION_STR must be injected by CMake from manifest.json"
#endif

namespace {

constexpr const char* kPluginId = "com.quickview.decoder.media_ffmpeg";
constexpr uint32_t kMaxRasterAxis = 16384u;
constexpr uint64_t kMaxCoalescedRoiPixels = 16000000ULL;    // 16 MP cap for zero-seam coalesced ROI buffer
constexpr uint64_t kMaxSingleFrameThumbPixels = 67108864ULL; // 64 MiPx (256 MiB BGRA) — matches host thumb pixel budget ceiling
constexpr size_t   kCodecPoolCapacity = 8;

const QVX_HostServices* g_host = nullptr;

inline void SafeHostFreeBuffer(uint8_t* ptr) noexcept {
    if (ptr && g_host && g_host->free_buffer) {
        g_host->free_buffer(g_host->host_ctx, ptr);
    }
}

// Runtime settings
// hw_accel:
//   0 = Auto (Fast CPU SIMD — zero GPU/driver init overhead)
//   1 = CPU SIMD (Multi-thread)
//   2 = D3D11VA Hardware (single-frame non-tiled stills only, with automatic SW fallback)
std::atomic<int32_t> g_hwAccelMode{0};
std::atomic<bool>    g_takeoverBuiltin{true};
std::atomic<bool>    g_isZh{true};
std::atomic<bool>    g_heifInitialized{false};

// Lightweight POD thread-local flags (trivial types only -> zero DLL-unload TLS destructor risk)
thread_local bool tl_allowSingleFrameHw = false;
thread_local bool tl_isGridTileDecode = false;
thread_local bool tl_lastUsedHwAccel = false;

// ============================================================================
// Win32 System Threadpool Cleanup Group (Zero OS thread creation overhead)
// ============================================================================

std::mutex            g_tpMutex;
std::condition_variable g_tpCv;
PTP_CLEANUP_GROUP     g_tpCleanupGroup = nullptr;
TP_CALLBACK_ENVIRON   g_tpEnv{};
bool                  g_tpInitialized = false;
bool                  g_tpShuttingDown = false;
uint32_t              g_tpActiveCalls = 0;

bool BeginThreadpoolCall() noexcept {
    std::lock_guard<std::mutex> lock(g_tpMutex);
    if (g_tpShuttingDown) return false;
    if (!g_tpInitialized) {
        InitializeThreadpoolEnvironment(&g_tpEnv);
        g_tpCleanupGroup = CreateThreadpoolCleanupGroup();
        if (!g_tpCleanupGroup) {
            DestroyThreadpoolEnvironment(&g_tpEnv);
            return false;
        }
        SetThreadpoolCallbackCleanupGroup(&g_tpEnv, g_tpCleanupGroup, nullptr);
        g_tpInitialized = true;
    }
    ++g_tpActiveCalls;
    return true;
}

void EndThreadpoolCall() noexcept {
    std::lock_guard<std::mutex> lock(g_tpMutex);
    if (g_tpActiveCalls > 0) --g_tpActiveCalls;
    g_tpCv.notify_all();
}

void ShutdownThreadpool() noexcept {
    PTP_CLEANUP_GROUP group = nullptr;
    {
        std::unique_lock<std::mutex> lock(g_tpMutex);
        g_tpShuttingDown = true;
        g_tpCv.wait(lock, []() { return g_tpActiveCalls == 0; });
        if (!g_tpInitialized) return;
        g_tpInitialized = false;
        group = g_tpCleanupGroup;
        g_tpCleanupGroup = nullptr;
    }
    if (group) {
        CloseThreadpoolCleanupGroupMembers(group, FALSE, nullptr);
        CloseThreadpoolCleanupGroup(group);
        DestroyThreadpoolEnvironment(&g_tpEnv);
    }
}

// Run [0, taskCount) in parallel using Win32 system threadpool (up to maxConcurrency workers).
template <typename Fn>
void ParallelForWin32(uint32_t taskCount, uint32_t maxConcurrency, Fn&& fn) noexcept {
    if (taskCount == 0) return;
    const uint32_t workers = (std::min)(taskCount, (std::max)(1u, maxConcurrency));
    if (workers <= 1u || !BeginThreadpoolCall()) {
        for (uint32_t i = 0; i < taskCount; ++i) fn(i);
        return;
    }
    struct TpCallGuard {
        ~TpCallGuard() { EndThreadpoolCall(); }
    } tpGuard;

    struct SharedState {
        std::atomic<uint32_t> nextIdx{0};
        uint32_t total = 0;
        Fn* func = nullptr;
    } state;
    state.total = taskCount;
    state.func = &fn;

    auto workerLoop = [](SharedState* st) noexcept {
        for (;;) {
            const uint32_t idx = st->nextIdx.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= st->total) break;
            (*st->func)(idx);
        }
    };

    const uint32_t bgWorkers = workers - 1u;
    std::array<PTP_WORK, 16> works{};
    const uint32_t cappedBg = (std::min<uint32_t>)(bgWorkers, static_cast<uint32_t>(works.size()));

    auto tpCallback = [](PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_WORK) noexcept {
        auto* st = static_cast<SharedState*>(ctx);
        for (;;) {
            const uint32_t idx = st->nextIdx.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= st->total) break;
            (*st->func)(idx);
        }
    };

    uint32_t created = 0;
    for (uint32_t i = 0; i < cappedBg; ++i) {
        PTP_WORK w = CreateThreadpoolWork(tpCallback, &state, &g_tpEnv);
        if (!w) break;
        works[created++] = w;
        SubmitThreadpoolWork(w);
    }

    // Participate on caller thread as well
    workerLoop(&state);

    for (uint32_t i = 0; i < created; ++i) {
        WaitForThreadpoolWorkCallbacks(works[i], FALSE);
        CloseThreadpoolWork(works[i]);
    }
}

// ============================================================================
// Lazily-Initialized Shared D3D11VA Context (Only touched if user picks mode 2)
// ============================================================================

std::mutex   g_hwDevMutex;
AVBufferRef* g_d3d11DeviceCtx = nullptr;
bool         g_d3d11InitAttempted = false;

AVBufferRef* RefOrCreateD3D11DeviceCtx() noexcept {
    std::lock_guard<std::mutex> lock(g_hwDevMutex);
    if (!g_d3d11InitAttempted) {
        g_d3d11InitAttempted = true;
        AVBufferRef* dev = nullptr;
        if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) == 0) {
            g_d3d11DeviceCtx = dev;
        }
    }
    return g_d3d11DeviceCtx ? av_buffer_ref(g_d3d11DeviceCtx) : nullptr;
}

bool HasD3D11DeviceCtx() noexcept {
    if (AVBufferRef* ref = RefOrCreateD3D11DeviceCtx()) {
        av_buffer_unref(&ref);
        return true;
    }
    return false;
}

void ReleaseD3D11DeviceCtx() noexcept {
    std::lock_guard<std::mutex> lock(g_hwDevMutex);
    if (g_d3d11DeviceCtx) {
        av_buffer_unref(&g_d3d11DeviceCtx);
        g_d3d11DeviceCtx = nullptr;
    }
    g_d3d11InitAttempted = false;
}

// ============================================================================
// Managed FFmpeg Codec Pool (Replaces thread_local -> zero DLL-unload crashes,
// supports concurrent multi-tile decoding across Win32 threadpool workers)
// ============================================================================

struct FfmpegCodecSlot {
    AVCodecContext* avctx = nullptr;
    AVPacket*       pkt = nullptr;
    AVFrame*        rawFrame = nullptr;
    AVCodecID       codecId = AV_CODEC_ID_NONE;
    int             threads = 0;
    bool            hwConfigured = false;
    bool            inUse = false;

    void Destroy() noexcept {
        if (rawFrame) av_frame_free(&rawFrame);
        if (pkt) av_packet_free(&pkt);
        if (avctx) avcodec_free_context(&avctx);
        codecId = AV_CODEC_ID_NONE;
        threads = 0;
        hwConfigured = false;
    }
};

std::mutex g_codecPoolMutex;
std::array<FfmpegCodecSlot, kCodecPoolCapacity> g_codecPool{};

static enum AVPixelFormat PickD3D11Format(AVCodecContext*, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_D3D11) return *p;
    }
    // Never silently fall back to single-threaded (thread_count=1) SW decode inside the HW context;
    // return AV_PIX_FMT_NONE to abort HW attempt immediately so the caller falls back to multi-core SIMD.
    return AV_PIX_FMT_NONE;
}

bool InitCodecSlot(FfmpegCodecSlot& slot, AVCodecID reqCodecId, int reqThreads, bool tryHwAccel) noexcept {
    if (slot.avctx && slot.codecId == reqCodecId && slot.threads == reqThreads && slot.hwConfigured == tryHwAccel) {
        avcodec_flush_buffers(slot.avctx);
        av_frame_unref(slot.rawFrame);
        av_packet_unref(slot.pkt);
        return true;
    }

    slot.Destroy();
    const AVCodec* codec = avcodec_find_decoder(reqCodecId);
    if (!codec) return false;

    slot.avctx = avcodec_alloc_context3(codec);
    slot.pkt = av_packet_alloc();
    slot.rawFrame = av_frame_alloc();
    if (!slot.avctx || !slot.pkt || !slot.rawFrame) {
        slot.Destroy();
        return false;
    }

    bool useHw = false;
    if (tryHwAccel) {
        if (AVBufferRef* hwDev = RefOrCreateD3D11DeviceCtx()) {
            slot.avctx->hw_device_ctx = hwDev;
            slot.avctx->get_format = &PickD3D11Format;
            slot.avctx->thread_count = 1;
            useHw = true;
        }
    }
    if (!useHw) {
        slot.avctx->thread_count = reqThreads;
        // Single still HEIF frames benefit from slice/WPP threading without multi-frame DPB bloat.
        slot.avctx->thread_type = FF_THREAD_SLICE;
    }

    if (avcodec_open2(slot.avctx, codec, nullptr) < 0) {
        slot.Destroy();
        return false;
    }

    slot.codecId = reqCodecId;
    slot.threads = reqThreads;
    slot.hwConfigured = useHw;
    return true;
}

FfmpegCodecSlot* AcquireCodecSlot(AVCodecID codecId, int threads, bool tryHw, FfmpegCodecSlot& stackFallback) noexcept {
    {
        std::lock_guard<std::mutex> lock(g_codecPoolMutex);
        // Prefer an idle slot already matching (codecId, threads, tryHw)
        for (auto& s : g_codecPool) {
            if (!s.inUse && s.avctx && s.codecId == codecId && s.threads == threads && s.hwConfigured == tryHw) {
                s.inUse = true;
                return &s;
            }
        }
        // Otherwise take any idle slot
        for (auto& s : g_codecPool) {
            if (!s.inUse) {
                s.inUse = true;
                return &s;
            }
        }
    }
    stackFallback = {};
    return &stackFallback;
}

void ReleaseCodecSlot(FfmpegCodecSlot* slot, bool keepCached) noexcept {
    if (!slot) return;
    const bool isPooled = (slot >= g_codecPool.data() && slot < g_codecPool.data() + g_codecPool.size());
    if (!keepCached) {
        slot->Destroy();
    } else if (slot->rawFrame) {
        av_frame_unref(slot->rawFrame);
    }
    if (isPooled) {
        std::lock_guard<std::mutex> lock(g_codecPoolMutex);
        slot->inUse = false;
    } else {
        slot->Destroy();
    }
}

void DrainCodecPool() noexcept {
    std::lock_guard<std::mutex> lock(g_codecPoolMutex);
    for (auto& s : g_codecPool) {
        if (!s.inUse) s.Destroy();
    }
}

// ============================================================================
// String / Path / Read-Only Win32 Memory-Mapped File Utilities
// ============================================================================

void CopyAsciiStr(char* dst, size_t dstCap, const char* src) noexcept {
    if (!dst || dstCap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t len = std::strlen(src);
    const size_t n = (len < dstCap - 1) ? len : (dstCap - 1);
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

const char* ExtractExtensionAscii(const char* path) noexcept {
    if (!path) return "";
    const char* lastDot = nullptr;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\' || *p == '|') lastDot = nullptr;
        else if (*p == '.') lastDot = p;
    }
    return lastDot ? lastDot : "";
}

bool StrEqIgnoreCaseAscii(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return (*a == '\0' && *b == '\0');
}

bool IsSupportedHeifExt(const char* ext) noexcept {
    return StrEqIgnoreCaseAscii(ext, ".heic") ||
           StrEqIgnoreCaseAscii(ext, ".heif") ||
           StrEqIgnoreCaseAscii(ext, ".hif");
}

// Win32 read-only memory-mapped file: supports full Unicode paths cleanly AND allows
// zero-copy thread-isolated heif_context instances to read tiles in parallel.
struct ReadOnlyMappedFile {
    HANDLE         hFile = INVALID_HANDLE_VALUE;
    HANDLE         hMap = nullptr;
    const uint8_t* view = nullptr;
    size_t         size = 0;

    ~ReadOnlyMappedFile() { Close(); }

    bool OpenUtf8(const char* utf8Path) noexcept {
        Close();
        if (!utf8Path || utf8Path[0] == '\0') return false;
        const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path, -1, nullptr, 0);
        if (wlen <= 1) return false;
        wchar_t* wpathBuf = new (std::nothrow) wchar_t[static_cast<size_t>(wlen)]{};
        if (!wpathBuf) return false;
        struct WPathGuard {
            wchar_t* ptr;
            ~WPathGuard() { delete[] ptr; }
        } wpathGuard{ wpathBuf };

        if (MultiByteToWideChar(CP_UTF8, 0, utf8Path, -1, wpathBuf, wlen) <= 0) return false;

        // Avoid memory-mapping UNC/network paths or removable media (disconnect/eject faults Windows page-in).
        const bool isExtendedLocal = (wcsncmp(wpathBuf, L"\\\\?\\", 4) == 0) &&
                                     (_wcsnicmp(wpathBuf + 4, L"UNC\\", 4) != 0);
        if ((wpathBuf[0] == L'\\' && wpathBuf[1] == L'\\' && !isExtendedLocal) ||
            _wcsnicmp(wpathBuf, L"\\\\?\\UNC\\", 8) == 0) {
            return false;
        }
        wchar_t volRoot[MAX_PATH]{};
        if (GetVolumePathNameW(wpathBuf, volRoot, static_cast<DWORD>(std::size(volRoot)))) {
            const UINT dtype = GetDriveTypeW(volRoot);
            if (dtype != DRIVE_FIXED && dtype != DRIVE_RAMDISK) {
                return false;
            }
        }

        hFile = CreateFileW(wpathBuf, GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER li{};
        if (!GetFileSizeEx(hFile, &li) || li.QuadPart <= 0 ||
            static_cast<uint64_t>(li.QuadPart) > (std::numeric_limits<size_t>::max)()) {
            Close();
            return false;
        }
        size = static_cast<size_t>(li.QuadPart);
        hMap = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!hMap) {
            Close();
            return false;
        }
        view = static_cast<const uint8_t*>(MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0));
        if (!view) {
            Close();
            return false;
        }
        return true;
    }

    void Close() noexcept {
        if (view) { UnmapViewOfFile(view); view = nullptr; }
        if (hMap) { CloseHandle(hMap); hMap = nullptr; }
        if (hFile != INVALID_HANDLE_VALUE) { CloseHandle(hFile); hFile = INVALID_HANDLE_VALUE; }
        size = 0;
    }
};

// ============================================================================
// SIMD-Accelerated AVFrame -> heif_image Planar Packing
// ============================================================================

void ShiftRight6Row16(const uint16_t* src, uint16_t* dst, int count) noexcept {
    int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
    for (; x + 8 <= count; x += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), _mm_srli_epi16(v, 6));
    }
#endif
    for (; x < count; ++x) {
        dst[x] = static_cast<uint16_t>(src[x] >> 6);
    }
}

void ShiftLeft6Row16(const uint16_t* src, uint16_t* dst, int count) noexcept {
    int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
    for (; x + 8 <= count; x += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), _mm_slli_epi16(v, 6));
    }
#endif
    for (; x < count; ++x) {
        dst[x] = static_cast<uint16_t>(src[x] << 6);
    }
}

void InterleaveNv12Row8(const uint8_t* cb, const uint8_t* cr, uint8_t* uv, int chromaW) noexcept {
    int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
    for (; x + 16 <= chromaW; x += 16) {
        const __m128i u = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cb + x));
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cr + x));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(uv + x * 2), _mm_unpacklo_epi8(u, v));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(uv + x * 2 + 16), _mm_unpackhi_epi8(u, v));
    }
#endif
    for (; x < chromaW; ++x) {
        uv[x * 2] = cb[x];
        uv[x * 2 + 1] = cr[x];
    }
}

void InterleaveP010Row16(const uint16_t* cb, const uint16_t* cr, uint16_t* uv, int chromaW) noexcept {
    int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
    for (; x + 8 <= chromaW; x += 8) {
        const __m128i u = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cb + x)), 6);
        const __m128i v = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cr + x)), 6);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(uv + x * 2), _mm_unpacklo_epi16(u, v));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(uv + x * 2 + 8), _mm_unpackhi_epi16(u, v));
    }
#endif
    for (; x < chromaW; ++x) {
        uv[x * 2] = static_cast<uint16_t>(cb[x] << 6);
        uv[x * 2 + 1] = static_cast<uint16_t>(cr[x] << 6);
    }
}

uint8_t ResolveQvxYuvMatrix(int nclxMatrix, int bitDepth, bool isHdrTransfer) noexcept {
    if (nclxMatrix == 1) return 2u;                      // BT.709
    if (nclxMatrix == 9 || nclxMatrix == 10) return 3u;  // BT.2020
    if (nclxMatrix == 5 || nclxMatrix == 6) return 1u;   // BT.601
    return (isHdrTransfer || bitDepth > 8) ? 3u : 1u;
}

bool PackHeifImageToSemiPlanarYuv(
    const heif_image* img,
    uint32_t w, uint32_t h,
    bool isP010,
    uint8_t** outY, uint32_t* outYStride,
    uint8_t** outUv, uint32_t* outUvStride
) noexcept {
    if (!img || !outY || !outYStride || !outUv || !outUvStride || !g_host || !g_host->alloc_buffer) return false;
    *outY = nullptr; *outUv = nullptr; *outYStride = 0; *outUvStride = 0;
    int sY = 0, sCb = 0, sCr = 0;
    const uint8_t* pY = heif_image_get_plane_readonly(img, heif_channel_Y, &sY);
    const uint8_t* pCb = heif_image_get_plane_readonly(img, heif_channel_Cb, &sCb);
    const uint8_t* pCr = heif_image_get_plane_readonly(img, heif_channel_Cr, &sCr);
    const uint32_t uvW = (w + 1u) / 2u;
    const uint32_t uvH = (h + 1u) / 2u;
    if (!pY || !pCb || !pCr || sY <= 0 || sCb <= 0 || sCr <= 0) return false;
    if (static_cast<uint32_t>(heif_image_get_width(img, heif_channel_Cb)) < uvW ||
        static_cast<uint32_t>(heif_image_get_height(img, heif_channel_Cb)) < uvH ||
        static_cast<uint32_t>(heif_image_get_width(img, heif_channel_Cr)) < uvW ||
        static_cast<uint32_t>(heif_image_get_height(img, heif_channel_Cr)) < uvH) return false;
    const uint64_t yRowMin = static_cast<uint64_t>(w) * (isP010 ? 2u : 1u);
    const uint64_t uvRowMin = static_cast<uint64_t>(uvW) * (isP010 ? 4u : 2u);
    const uint64_t yStride64 = (yRowMin + 63ULL) & ~63ULL;
    const uint64_t uvStride64 = (uvRowMin + 63ULL) & ~63ULL;
    const uint64_t yBytes64 = yStride64 * h;
    const uint64_t uvBytes64 = uvStride64 * uvH;
    if (yBytes64 + uvBytes64 > 1024ULL * 1024ULL * 1024ULL) return false;
    uint8_t* yBuf = g_host->alloc_buffer(g_host->host_ctx, static_cast<size_t>(yBytes64), 64);
    if (!yBuf) return false;
    uint8_t* uvBuf = g_host->alloc_buffer(g_host->host_ctx, static_cast<size_t>(uvBytes64), 64);
    if (!uvBuf) { SafeHostFreeBuffer(yBuf); return false; }
    const uint32_t hwThreads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    const uint32_t stripes = (static_cast<uint64_t>(w) * h >= 2000000ULL && hwThreads > 1u) ? hwThreads : 1u;
    ParallelForWin32(stripes, stripes, [&](uint32_t si) noexcept {
        const uint32_t y0 = static_cast<uint32_t>((static_cast<uint64_t>(h) * si) / stripes);
        const uint32_t y1 = static_cast<uint32_t>((static_cast<uint64_t>(h) * (si + 1u)) / stripes);
        const uint32_t uy0 = static_cast<uint32_t>((static_cast<uint64_t>(uvH) * si) / stripes);
        const uint32_t uy1 = static_cast<uint32_t>((static_cast<uint64_t>(uvH) * (si + 1u)) / stripes);
        if (isP010) {
            for (uint32_t y = y0; y < y1; ++y) {
                ShiftLeft6Row16(reinterpret_cast<const uint16_t*>(pY + static_cast<size_t>(y) * sY),
                                reinterpret_cast<uint16_t*>(yBuf + static_cast<size_t>(y) * yStride64), static_cast<int>(w));
            }
            for (uint32_t y = uy0; y < uy1; ++y) {
                InterleaveP010Row16(reinterpret_cast<const uint16_t*>(pCb + static_cast<size_t>(y) * sCb),
                                    reinterpret_cast<const uint16_t*>(pCr + static_cast<size_t>(y) * sCr),
                                    reinterpret_cast<uint16_t*>(uvBuf + static_cast<size_t>(y) * uvStride64), static_cast<int>(uvW));
            }
        } else {
            for (uint32_t y = y0; y < y1; ++y) {
                std::memcpy(yBuf + static_cast<size_t>(y) * yStride64, pY + static_cast<size_t>(y) * sY, w);
            }
            for (uint32_t y = uy0; y < uy1; ++y) {
                InterleaveNv12Row8(pCb + static_cast<size_t>(y) * sCb, pCr + static_cast<size_t>(y) * sCr,
                                   uvBuf + static_cast<size_t>(y) * uvStride64, static_cast<int>(uvW));
            }
        }
    });
    *outY = yBuf; *outYStride = static_cast<uint32_t>(yStride64);
    *outUv = uvBuf; *outUvStride = static_cast<uint32_t>(uvStride64);
    return true;
}

void DeinterleaveNv12Row8(const uint8_t* uv, uint8_t* cb, uint8_t* cr, int chromaW) noexcept {
    int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
    const __m128i maskLow = _mm_set1_epi16(0x00FF);
    for (; x + 16 <= chromaW; x += 16) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + x * 2));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + x * 2 + 16));
        const __m128i u0 = _mm_and_si128(v0, maskLow);
        const __m128i u1 = _mm_and_si128(v1, maskLow);
        const __m128i c0 = _mm_srli_epi16(v0, 8);
        const __m128i c1 = _mm_srli_epi16(v1, 8);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(cb + x), _mm_packus_epi16(u0, u1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(cr + x), _mm_packus_epi16(c0, c1));
    }
#endif
    for (; x < chromaW; ++x) {
        cb[x] = uv[x * 2];
        cr[x] = uv[x * 2 + 1];
    }
}

void DeinterleaveP010Row16(const uint16_t* uv, uint16_t* cb, uint16_t* cr, int chromaW) noexcept {
    int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
    for (; x + 4 <= chromaW; x += 4) {
        const __m128i v = _mm_srli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + x * 2)), 6);
        const __m128i lo = _mm_shufflelo_epi16(v, _MM_SHUFFLE(3, 1, 2, 0));
        const __m128i hi = _mm_shufflehi_epi16(lo, _MM_SHUFFLE(3, 1, 2, 0));
        const __m128i packed = _mm_shuffle_epi32(hi, _MM_SHUFFLE(3, 1, 2, 0));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cb + x), packed);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cr + x), _mm_srli_si128(packed, 8));
    }
#endif
    for (; x < chromaW; ++x) {
        cb[x] = static_cast<uint16_t>(uv[x * 2] >> 6);
        cr[x] = static_cast<uint16_t>(uv[x * 2 + 1] >> 6);
    }
}

// ============================================================================
// Custom FFmpeg HEVC/AVC Decoder Plugin Registered into libheif
// ============================================================================

struct FfmpegHeifDecoder {
    heif_compression_format format = heif_compression_HEVC;
    int numThreads = 0;
    std::vector<uint8_t> annexB;
    bool decoded = false;
};

void AppendLengthPrefixedAsAnnexB(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    if (!data || size == 0) return;
    static constexpr uint8_t kStartCode[4] = { 0, 0, 0, 1 };

    if (size >= 4 && data[0] == 0 && data[1] == 0 &&
        ((data[2] == 0 && data[3] == 1) || data[2] == 1)) {
        out.insert(out.end(), data, data + size);
        return;
    }

    size_t pos = 0;
    while (pos + 4 <= size) {
        const uint32_t nalLen =
            (static_cast<uint32_t>(data[pos]) << 24) |
            (static_cast<uint32_t>(data[pos + 1]) << 16) |
            (static_cast<uint32_t>(data[pos + 2]) << 8) |
            static_cast<uint32_t>(data[pos + 3]);
        pos += 4;
        if (nalLen == 0 || pos + nalLen > size) {
            out.insert(out.end(), kStartCode, kStartCode + 4);
            out.insert(out.end(), data + pos, data + size);
            break;
        }
        out.insert(out.end(), kStartCode, kStartCode + 4);
        out.insert(out.end(), data + pos, data + pos + nalLen);
        pos += nalLen;
    }
}

bool DecodeAnnexBWithFfmpeg(
    heif_compression_format fmt,
    const uint8_t* data,
    size_t size,
    int requestedThreads,
    bool tryHwAccel,
    AVFrame* outSwFrame,
    bool& outUsedHw
) noexcept {
    outUsedHw = false;
    if (!data || size == 0 ||
        size > static_cast<size_t>((std::numeric_limits<int>::max)() - AV_INPUT_BUFFER_PADDING_SIZE) ||
        !outSwFrame) {
        return false;
    }
    const AVCodecID codecId = (fmt == heif_compression_AVC) ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
    // Avoid invalidating the codec pool on every frame when D3D11VA is unavailable
    if (tryHwAccel && !HasD3D11DeviceCtx()) {
        tryHwAccel = false;
    }
    const unsigned hwCores = std::thread::hardware_concurrency();
    const int threads = tl_isGridTileDecode
        ? 1
        : ((requestedThreads > 0)
            ? requestedThreads
            : static_cast<int>(std::clamp<unsigned>(hwCores > 0 ? hwCores : 4u, 2u, 8u)));

    FfmpegCodecSlot stackFallback{};
    FfmpegCodecSlot* slot = AcquireCodecSlot(codecId, threads, tryHwAccel, stackFallback);
    if (!InitCodecSlot(*slot, codecId, threads, tryHwAccel)) {
        ReleaseCodecSlot(slot, false);
        return false;
    }

    slot->pkt->data = const_cast<uint8_t*>(data);
    slot->pkt->size = static_cast<int>(size);

    bool ok = false;
    int ret = avcodec_send_packet(slot->avctx, slot->pkt);
    if (ret == 0) {
        avcodec_send_packet(slot->avctx, nullptr);
        ret = avcodec_receive_frame(slot->avctx, slot->rawFrame);
        if (ret == 0 && slot->rawFrame->width > 0 && slot->rawFrame->height > 0) {
            if (slot->rawFrame->format == AV_PIX_FMT_D3D11) {
                if (av_hwframe_transfer_data(outSwFrame, slot->rawFrame, 0) == 0) {
                    av_frame_copy_props(outSwFrame, slot->rawFrame);
                    outUsedHw = true;
                    ok = true;
                }
            } else {
                av_frame_move_ref(outSwFrame, slot->rawFrame);
                ok = true;
            }
        }
    }

    slot->pkt->data = nullptr;
    slot->pkt->size = 0;
    const uint64_t decodedPixels = ok ? (static_cast<uint64_t>(outSwFrame->width) * outSwFrame->height) : 0ULL;
    // Evict large (>16MP) contexts immediately so decoder DPB memory never stays pinned in pool.
    ReleaseCodecSlot(slot, ok && decodedPixels <= 16000000ULL);
    return ok;
}

heif_error ConvertAvFrameToHeifImage(const AVFrame* frame, heif_image** outImg) noexcept {
    static constexpr heif_error kOk = { heif_error_Ok, heif_suberror_Unspecified, "Success" };
    static constexpr heif_error kErr = { heif_error_Decoder_plugin_error, heif_suberror_Unspecified, "FFmpeg frame conversion failed" };

    if (!frame || !outImg || frame->width <= 0 || frame->height <= 0) return kErr;
    const int w = frame->width;
    const int h = frame->height;
    const AVPixelFormat pf = static_cast<AVPixelFormat>(frame->format);

    heif_colorspace cs = heif_colorspace_YCbCr;
    heif_chroma chroma = heif_chroma_420;
    int bitDepth = 8;
    int chromaW = (w + 1) / 2;
    int chromaH = (h + 1) / 2;
    bool isSemiPlanar = false;

    switch (pf) {
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUVJ420P:  chroma = heif_chroma_420; bitDepth = 8;  break;
        case AV_PIX_FMT_YUV420P10LE: chroma = heif_chroma_420; bitDepth = 10; break;
        case AV_PIX_FMT_YUV420P12LE: chroma = heif_chroma_420; bitDepth = 12; break;
        case AV_PIX_FMT_YUV422P:
        case AV_PIX_FMT_YUVJ422P:  chroma = heif_chroma_422; bitDepth = 8;  chromaW = (w + 1) / 2; chromaH = h; break;
        case AV_PIX_FMT_YUV422P10LE: chroma = heif_chroma_422; bitDepth = 10; chromaW = (w + 1) / 2; chromaH = h; break;
        case AV_PIX_FMT_YUV422P12LE: chroma = heif_chroma_422; bitDepth = 12; chromaW = (w + 1) / 2; chromaH = h; break;
        case AV_PIX_FMT_YUV444P:
        case AV_PIX_FMT_YUVJ444P:  chroma = heif_chroma_444; bitDepth = 8;  chromaW = w; chromaH = h; break;
        case AV_PIX_FMT_YUV444P10LE: chroma = heif_chroma_444; bitDepth = 10; chromaW = w; chromaH = h; break;
        case AV_PIX_FMT_YUV444P12LE: chroma = heif_chroma_444; bitDepth = 12; chromaW = w; chromaH = h; break;
        case AV_PIX_FMT_GRAY8:     cs = heif_colorspace_monochrome; chroma = heif_chroma_monochrome; bitDepth = 8;  break;
        case AV_PIX_FMT_GRAY10LE:  cs = heif_colorspace_monochrome; chroma = heif_chroma_monochrome; bitDepth = 10; break;
        case AV_PIX_FMT_NV12:      chroma = heif_chroma_420; bitDepth = 8;  isSemiPlanar = true; break;
        case AV_PIX_FMT_P010LE:    chroma = heif_chroma_420; bitDepth = 10; isSemiPlanar = true; break;
        default: return kErr;
    }

    heif_image* img = nullptr;
    heif_error err = heif_image_create(w, h, cs, chroma, &img);
    if (err.code != heif_error_Ok || !img) return err;

    const int bytesPerSample = (bitDepth > 8) ? 2 : 1;
    err = heif_image_add_plane(img, heif_channel_Y, w, h, bitDepth);
    if (err.code != heif_error_Ok) {
        heif_image_release(img);
        return err;
    }
    int dstYStride = 0;
    uint8_t* dstY = heif_image_get_plane(img, heif_channel_Y, &dstYStride);
    if (!dstY || !frame->data[0]) {
        heif_image_release(img);
        return kErr;
    }
    const size_t yRowBytes = static_cast<size_t>(w) * bytesPerSample;
    if (pf == AV_PIX_FMT_P010LE) {
        for (int y = 0; y < h; ++y) {
            ShiftRight6Row16(
                reinterpret_cast<const uint16_t*>(frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0]),
                reinterpret_cast<uint16_t*>(dstY + static_cast<ptrdiff_t>(y) * dstYStride), w);
        }
    } else {
        for (int y = 0; y < h; ++y) {
            std::memcpy(dstY + static_cast<ptrdiff_t>(y) * dstYStride,
                        frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0], yRowBytes);
        }
    }

    if (cs == heif_colorspace_YCbCr) {
        err = heif_image_add_plane(img, heif_channel_Cb, chromaW, chromaH, bitDepth);
        if (err.code == heif_error_Ok) {
            err = heif_image_add_plane(img, heif_channel_Cr, chromaW, chromaH, bitDepth);
        }
        if (err.code != heif_error_Ok) {
            heif_image_release(img);
            return err;
        }
        int dstCbStride = 0, dstCrStride = 0;
        uint8_t* dstCb = heif_image_get_plane(img, heif_channel_Cb, &dstCbStride);
        uint8_t* dstCr = heif_image_get_plane(img, heif_channel_Cr, &dstCrStride);
        if (!dstCb || !dstCr || !frame->data[1] || (!isSemiPlanar && !frame->data[2])) {
            heif_image_release(img);
            return kErr;
        }

        if (isSemiPlanar) {
            if (pf == AV_PIX_FMT_NV12) {
                for (int y = 0; y < chromaH; ++y) {
                    DeinterleaveNv12Row8(
                        frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1],
                        dstCb + static_cast<ptrdiff_t>(y) * dstCbStride,
                        dstCr + static_cast<ptrdiff_t>(y) * dstCrStride, chromaW);
                }
            } else { // P010LE
                for (int y = 0; y < chromaH; ++y) {
                    DeinterleaveP010Row16(
                        reinterpret_cast<const uint16_t*>(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1]),
                        reinterpret_cast<uint16_t*>(dstCb + static_cast<ptrdiff_t>(y) * dstCbStride),
                        reinterpret_cast<uint16_t*>(dstCr + static_cast<ptrdiff_t>(y) * dstCrStride), chromaW);
                }
            }
        } else {
            const size_t cRowBytes = static_cast<size_t>(chromaW) * bytesPerSample;
            for (int y = 0; y < chromaH; ++y) {
                std::memcpy(dstCb + static_cast<ptrdiff_t>(y) * dstCbStride,
                            frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], cRowBytes);
                std::memcpy(dstCr + static_cast<ptrdiff_t>(y) * dstCrStride,
                            frame->data[2] + static_cast<ptrdiff_t>(y) * frame->linesize[2], cRowBytes);
            }
        }
    }

    *outImg = img;
    return kOk;
}

const char* FfPlug_GetName(void) { return "QuickView FFmpeg HEVC/AVC"; }

int FfPlug_DoesSupportFormat(heif_compression_format format) {
    return (format == heif_compression_HEVC || format == heif_compression_AVC) ? 100 : 0;
}

int FfPlug_DoesSupportFormat2(const heif_decoder_plugin_compressed_format_description* desc) {
    return desc ? FfPlug_DoesSupportFormat(desc->format) : 0;
}

heif_error FfPlug_NewDecoder2(void** decoder, const heif_decoder_plugin_options* opts) {
    static constexpr heif_error kOk = { heif_error_Ok, heif_suberror_Unspecified, "Success" };
    static constexpr heif_error kOom = { heif_error_Memory_allocation_error, heif_suberror_Unspecified, "OOM" };
    auto* dec = new (std::nothrow) FfmpegHeifDecoder();
    if (!dec) return kOom;
    if (opts) {
        dec->format = opts->format;
        dec->numThreads = opts->num_threads;
    }
    *decoder = dec;
    return kOk;
}

heif_error FfPlug_NewDecoder(void** decoder) { return FfPlug_NewDecoder2(decoder, nullptr); }
void FfPlug_FreeDecoder(void* decoder) { delete static_cast<FfmpegHeifDecoder*>(decoder); }

heif_error FfPlug_PushData2(void* decoder, const void* data, size_t size, uintptr_t) {
    static constexpr heif_error kOk = { heif_error_Ok, heif_suberror_Unspecified, "Success" };
    auto* dec = static_cast<FfmpegHeifDecoder*>(decoder);
    if (dec && data && size > 0) {
        AppendLengthPrefixedAsAnnexB(static_cast<const uint8_t*>(data), size, dec->annexB);
    }
    return kOk;
}

heif_error FfPlug_PushData(void* decoder, const void* data, size_t size) {
    return FfPlug_PushData2(decoder, data, size, 0);
}

heif_error FfPlug_FlushData(void*) {
    static constexpr heif_error kOk = { heif_error_Ok, heif_suberror_Unspecified, "Success" };
    return kOk;
}

heif_error FfPlug_DecodeNextImage2(
    void* decoder,
    heif_image** out_img,
    uintptr_t* out_user_data,
    const heif_security_limits*
) {
    static constexpr heif_error kErr = { heif_error_Decoder_plugin_error, heif_suberror_Unspecified, "FFmpeg HEVC decode failed" };
    if (out_user_data) *out_user_data = 0;
    if (out_img) *out_img = nullptr;

    auto* dec = static_cast<FfmpegHeifDecoder*>(decoder);
    if (!dec || dec->annexB.empty() || dec->decoded) return kErr;
    dec->decoded = true;

    AVFrame* swFrame = av_frame_alloc();
    if (!swFrame) return kErr;

    const size_t payloadSize = dec->annexB.size();
    // FFmpeg SIMD bitstream readers require AV_INPUT_BUFFER_PADDING_SIZE zeroed trailing bytes.
    dec->annexB.resize(payloadSize + AV_INPUT_BUFFER_PADDING_SIZE, 0);

    // D3D11VA is strictly opt-in (mode 2) and restricted to single-frame non-tiled stills;
    // tiles, thumbnails, and default Auto/SIMD modes run pure CPU SIMD with zero GPU overhead.
    const bool wantHw = tl_allowSingleFrameHw && (g_hwAccelMode.load(std::memory_order_acquire) == 2);
    bool usedHw = false;
    bool ok = false;

    if (wantHw) {
        ok = DecodeAnnexBWithFfmpeg(dec->format, dec->annexB.data(), payloadSize,
                                    dec->numThreads, /*tryHwAccel=*/true, swFrame, usedHw);
    }
    if (!ok) {
        ok = DecodeAnnexBWithFfmpeg(dec->format, dec->annexB.data(), payloadSize,
                                    dec->numThreads, /*tryHwAccel=*/false, swFrame, usedHw);
    }

    heif_error err = kErr;
    if (ok) {
        tl_lastUsedHwAccel = usedHw;
        err = ConvertAvFrameToHeifImage(swFrame, out_img);
    }
    av_frame_free(&swFrame);
    return err;
}

heif_error FfPlug_DecodeNextImage(void* decoder, heif_image** out_img, const heif_security_limits* limits) {
    return FfPlug_DecodeNextImage2(decoder, out_img, nullptr, limits);
}

heif_error FfPlug_DecodeImage(void* decoder, heif_image** out_img) {
    return FfPlug_DecodeNextImage2(decoder, out_img, nullptr, nullptr);
}

void FfPlug_SetStrictDecoding(void*, int) {}

const heif_decoder_plugin g_qvFfmpegHeifPlugin = {
    heif_decoder_plugin_latest_version,
    &FfPlug_GetName,
    nullptr,
    nullptr,
    &FfPlug_DoesSupportFormat,
    &FfPlug_NewDecoder,
    &FfPlug_FreeDecoder,
    &FfPlug_PushData,
    &FfPlug_DecodeImage,
    &FfPlug_SetStrictDecoding,
    "qv_ffmpeg_hevc",
    &FfPlug_DecodeNextImage,
    LIBHEIF_NUMERIC_VERSION,
    &FfPlug_DoesSupportFormat2,
    &FfPlug_NewDecoder2,
    &FfPlug_PushData2,
    &FfPlug_FlushData,
    &FfPlug_DecodeNextImage2
};

// ============================================================================
// Unified Conversion Engine (BGRA8 & RGBA16U + Full Alpha Scaling + Correct Matrix)
// ============================================================================

AVPixelFormat HeifImageToAvPixFmt(const heif_image* img) noexcept {
    const heif_colorspace cs = heif_image_get_colorspace(img);
    const heif_chroma ch = heif_image_get_chroma_format(img);
    if (cs == heif_colorspace_RGB) {
        if (ch == heif_chroma_interleaved_RGBA) return AV_PIX_FMT_RGBA;
        if (ch == heif_chroma_interleaved_RGB)  return AV_PIX_FMT_RGB24;
        return AV_PIX_FMT_NONE;
    }
    const int bpp = heif_image_get_bits_per_pixel_range(img, heif_channel_Y);
    if (cs == heif_colorspace_monochrome) {
        return (bpp > 8) ? AV_PIX_FMT_GRAY10LE : AV_PIX_FMT_GRAY8;
    }
    if (cs == heif_colorspace_YCbCr) {
        if (ch == heif_chroma_420) return (bpp <= 8) ? AV_PIX_FMT_YUV420P : (bpp <= 10 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P12LE);
        if (ch == heif_chroma_422) return (bpp <= 8) ? AV_PIX_FMT_YUV422P : (bpp <= 10 ? AV_PIX_FMT_YUV422P10LE : AV_PIX_FMT_YUV422P12LE);
        if (ch == heif_chroma_444) return (bpp <= 8) ? AV_PIX_FMT_YUV444P : (bpp <= 10 ? AV_PIX_FMT_YUV444P10LE : AV_PIX_FMT_YUV444P12LE);
    }
    return AV_PIX_FMT_NONE;
}

int ResolveSwsColorspace(int nclxMatrix, bool isHdrTransfer) noexcept {
    if (nclxMatrix == 1) return SWS_CS_ITU709;
    if (nclxMatrix == 9 || nclxMatrix == 10) return SWS_CS_BT2020;
    if (nclxMatrix == 5 || nclxMatrix == 6) return SWS_CS_ITU601;
    // Unspecified (0/2): use BT.2020 only for PQ/HLG HDR transfers, never mis-color 10-bit SDR.
    return isHdrTransfer ? SWS_CS_BT2020 : SWS_CS_ITU601;
}

bool ApplyScaledAlphaPlane(
    const heif_image* img,
    int cropX, int cropY, int cropW, int cropH,
    uint8_t* dstPixels,
    uint32_t dstW, uint32_t dstH, uint32_t dstStride,
    bool dstIsRgba16U
) noexcept {
    if (!heif_image_has_channel(img, heif_channel_Alpha)) return true;
    int aStride = 0;
    const uint8_t* aPlane = heif_image_get_plane_readonly(img, heif_channel_Alpha, &aStride);
    const int aFullW = heif_image_get_width(img, heif_channel_Alpha);
    const int aFullH = heif_image_get_height(img, heif_channel_Alpha);
    const int aBpp = heif_image_get_bits_per_pixel_range(img, heif_channel_Alpha);
    if (!aPlane || aFullW <= 0 || aFullH <= 0 || cropX >= aFullW || cropY >= aFullH) return true;

    const int aCropW = std::clamp(cropW, 1, aFullW - cropX);
    const int aCropH = std::clamp(cropH, 1, aFullH - cropY);
    const bool is16Src = (aBpp > 8);
    const size_t srcSampleBytes = is16Src ? 2u : 1u;

    // Fast 1:1 path without intermediate allocation
    if (aCropW == static_cast<int>(dstW) && aCropH == static_cast<int>(dstH)) {
        const int shiftUp16 = (aBpp > 8 && aBpp < 16) ? (16 - aBpp) : 0;
        const int shiftDown8 = (aBpp > 8) ? (aBpp - 8) : 0;
        for (uint32_t y = 0; y < dstH; ++y) {
            const uint8_t* aRow = aPlane + static_cast<size_t>(cropY + y) * aStride + static_cast<size_t>(cropX) * srcSampleBytes;
            if (dstIsRgba16U) {
                uint16_t* px = reinterpret_cast<uint16_t*>(dstPixels + static_cast<size_t>(y) * dstStride);
                if (!is16Src) {
                    for (uint32_t x = 0; x < dstW; ++x) px[x * 4 + 3] = static_cast<uint16_t>(static_cast<uint32_t>(aRow[x]) * 257u);
                } else {
                    const uint16_t* a16 = reinterpret_cast<const uint16_t*>(aRow);
                    const int repShift = (shiftUp16 > 0 && aBpp > shiftUp16) ? (aBpp - shiftUp16) : 16;
                    for (uint32_t x = 0; x < dstW; ++x) {
                        const uint32_t v = a16[x];
                        px[x * 4 + 3] = (shiftUp16 > 0)
                            ? static_cast<uint16_t>((v << shiftUp16) | (repShift < 16 ? (v >> repShift) : 0u))
                            : static_cast<uint16_t>(v);
                    }
                }
            } else {
                uint8_t* px = dstPixels + static_cast<size_t>(y) * dstStride;
                if (!is16Src) {
                    for (uint32_t x = 0; x < dstW; ++x) px[x * 4 + 3] = aRow[x];
                } else {
                    const uint16_t* a16 = reinterpret_cast<const uint16_t*>(aRow);
                    for (uint32_t x = 0; x < dstW; ++x) px[x * 4 + 3] = static_cast<uint8_t>(std::min<uint32_t>(255u, a16[x] >> shiftDown8));
                }
            }
        }
        return true;
    }

    // Scaled alpha path via libswscale (preserves transparency cleanly on downscales & tile ROIs)
    const AVPixelFormat srcAlphaFmt = is16Src ? (aBpp <= 10 ? AV_PIX_FMT_GRAY10LE : AV_PIX_FMT_GRAY16LE) : AV_PIX_FMT_GRAY8;
    const AVPixelFormat dstAlphaFmt = dstIsRgba16U ? AV_PIX_FMT_GRAY16LE : AV_PIX_FMT_GRAY8;
    SwsContext* sws = sws_getContext(aCropW, aCropH, srcAlphaFmt,
                                     static_cast<int>(dstW), static_cast<int>(dstH), dstAlphaFmt,
                                     SWS_AREA, nullptr, nullptr, nullptr);
    if (!sws) return false;

    const size_t tmpRowBytes = static_cast<size_t>(dstW) * (dstIsRgba16U ? 2u : 1u);
    if (tmpRowBytes == 0 || static_cast<uint64_t>(tmpRowBytes) * dstH > 256ULL * 1024 * 1024) {
        sws_freeContext(sws);
        return false;
    }
    uint8_t* tmpAlphaBuf = static_cast<uint8_t*>(std::malloc(tmpRowBytes * dstH));
    if (!tmpAlphaBuf) {
        sws_freeContext(sws);
        return false;
    }
    struct AlphaBufGuard {
        uint8_t* ptr;
        ~AlphaBufGuard() { std::free(ptr); }
    } alphaGuard{ tmpAlphaBuf };

    const uint8_t* sData[4] = { aPlane + static_cast<size_t>(cropY) * aStride + static_cast<size_t>(cropX) * srcSampleBytes };
    int sLines[4] = { aStride, 0, 0, 0 };
    uint8_t* dData[4] = { tmpAlphaBuf, nullptr, nullptr, nullptr };
    int dLines[4] = { static_cast<int>(tmpRowBytes), 0, 0, 0 };
    const int resH = sws_scale(sws, sData, sLines, 0, aCropH, dData, dLines);
    sws_freeContext(sws);
    if (resH <= 0) return false;

    for (uint32_t y = 0; y < dstH; ++y) {
        if (dstIsRgba16U) {
            const uint16_t* aRow = reinterpret_cast<const uint16_t*>(tmpAlphaBuf + static_cast<size_t>(y) * tmpRowBytes);
            uint16_t* px = reinterpret_cast<uint16_t*>(dstPixels + static_cast<size_t>(y) * dstStride);
            for (uint32_t x = 0; x < dstW; ++x) px[x * 4 + 3] = aRow[x];
        } else {
            const uint8_t* aRow = tmpAlphaBuf + static_cast<size_t>(y) * tmpRowBytes;
            uint8_t* px = dstPixels + static_cast<size_t>(y) * dstStride;
            for (uint32_t x = 0; x < dstW; ++x) px[x * 4 + 3] = aRow[x];
        }
    }
    return true;
}

bool ConvertHeifImageRect(
    const heif_image* img,
    int cropX, int cropY, int cropW, int cropH,
    uint8_t* dstPixels,
    uint32_t dstW, uint32_t dstH, uint32_t dstStride,
    bool dstIsRgba16U,
    int nclxMatrix,
    bool fullRange,
    bool isHdrTransfer,
    bool allowInternalParallel
) noexcept {
    if (!img || !dstPixels || dstW == 0 || dstH == 0 || cropW <= 0 || cropH <= 0) return false;

    const AVPixelFormat srcFmt = HeifImageToAvPixFmt(img);
    if (srcFmt == AV_PIX_FMT_NONE) return false;

    const heif_colorspace cs = heif_image_get_colorspace(img);
    const heif_channel primaryCh = (cs == heif_colorspace_RGB) ? heif_channel_interleaved : heif_channel_Y;
    const int fullW = heif_image_get_width(img, primaryCh);
    const int fullH = heif_image_get_height(img, primaryCh);
    if (fullW <= 0 || fullH <= 0) return false;

    cropX = std::clamp(cropX, 0, fullW - 1);
    cropY = std::clamp(cropY, 0, fullH - 1);
    cropW = std::clamp(cropW, 1, fullW - cropX);
    cropH = std::clamp(cropH, 1, fullH - cropY);

    const heif_chroma ch = heif_image_get_chroma_format(img);
    const int subX = (cs == heif_colorspace_YCbCr && (ch == heif_chroma_420 || ch == heif_chroma_422)) ? 1 : 0;
    const int subY = (cs == heif_colorspace_YCbCr && ch == heif_chroma_420) ? 1 : 0;
    if (subX && fullW >= 2) {
        const int origEnd = cropX + cropW;
        cropX &= ~1;
        int alignedEnd = (origEnd + 1) & ~1;
        if (alignedEnd > fullW) alignedEnd = fullW & ~1;
        if (alignedEnd <= cropX) {
            cropX = std::max(0, (fullW & ~1) - 2);
            alignedEnd = cropX + 2;
        }
        cropW = std::max(2, alignedEnd - cropX);
    }
    if (subY && fullH >= 2) {
        const int origEnd = cropY + cropH;
        cropY &= ~1;
        int alignedEnd = (origEnd + 1) & ~1;
        if (alignedEnd > fullH) alignedEnd = fullH & ~1;
        if (alignedEnd <= cropY) {
            cropY = std::max(0, (fullH & ~1) - 2);
            alignedEnd = cropY + 2;
        }
        cropH = std::max(2, alignedEnd - cropY);
    }

    const int bpp = (cs == heif_colorspace_RGB) ? 8 : heif_image_get_bits_per_pixel_range(img, heif_channel_Y);
    const int sampleBytes = (bpp > 8) ? 2 : 1;

    const uint8_t* baseData[4]{};
    int srcLinesize[4]{};
    if (cs == heif_colorspace_RGB) {
        baseData[0] = heif_image_get_plane_readonly(img, heif_channel_interleaved, &srcLinesize[0]);
    } else if (cs == heif_colorspace_monochrome) {
        baseData[0] = heif_image_get_plane_readonly(img, heif_channel_Y, &srcLinesize[0]);
    } else {
        baseData[0] = heif_image_get_plane_readonly(img, heif_channel_Y, &srcLinesize[0]);
        baseData[1] = heif_image_get_plane_readonly(img, heif_channel_Cb, &srcLinesize[1]);
        baseData[2] = heif_image_get_plane_readonly(img, heif_channel_Cr, &srcLinesize[2]);
    }
    if (!baseData[0] || srcLinesize[0] <= 0) return false;
    if (cs == heif_colorspace_YCbCr && (!baseData[1] || !baseData[2] || srcLinesize[1] <= 0 || srcLinesize[2] <= 0)) {
        return false;
    }

    const AVPixelFormat dstFmt = dstIsRgba16U ? AV_PIX_FMT_RGBA64LE : AV_PIX_FMT_BGRA;
    const bool is1to1Y = (cropH == static_cast<int>(dstH));
    const int flags = (cropW == static_cast<int>(dstW) && is1to1Y) ? SWS_BILINEAR : SWS_AREA;
    const int swsCs = ResolveSwsColorspace(nclxMatrix, isHdrTransfer);

    auto runSlice = [&](uint32_t dY0, uint32_t dY1) -> bool {
        const uint32_t sliceDstH = dY1 - dY0;
        if (sliceDstH == 0) return true;

        const int sY0 = is1to1Y ? (cropY + static_cast<int>(dY0)) : cropY;
        const int sliceSrcH = is1to1Y ? static_cast<int>(sliceDstH) : cropH;
        if (sY0 < cropY || sY0 >= fullH || sliceSrcH <= 0 || sY0 + sliceSrcH > fullH) return false;

        SwsContext* sws = sws_getContext(
            cropW, sliceSrcH, srcFmt,
            static_cast<int>(dstW), static_cast<int>(sliceDstH), dstFmt,
            flags, nullptr, nullptr, nullptr);
        if (!sws) return false;

        if (cs == heif_colorspace_YCbCr) {
            const int* coeffs = sws_getCoefficients(swsCs);
            sws_setColorspaceDetails(sws, coeffs, fullRange ? 1 : 0, coeffs, 1, 0, 1 << 16, 1 << 16);
        }

        const uint8_t* sData[4]{};
        if (cs == heif_colorspace_RGB) {
            const int rgbBpp = (srcFmt == AV_PIX_FMT_RGBA) ? 4 : 3;
            sData[0] = baseData[0] + static_cast<size_t>(sY0) * srcLinesize[0] + static_cast<size_t>(cropX) * rgbBpp;
        } else {
            sData[0] = baseData[0] + static_cast<size_t>(sY0) * srcLinesize[0] + static_cast<size_t>(cropX) * sampleBytes;
            if (cs == heif_colorspace_YCbCr) {
                const int cx = cropX >> subX;
                const int cy = sY0 >> subY;
                sData[1] = baseData[1] + static_cast<size_t>(cy) * srcLinesize[1] + static_cast<size_t>(cx) * sampleBytes;
                sData[2] = baseData[2] + static_cast<size_t>(cy) * srcLinesize[2] + static_cast<size_t>(cx) * sampleBytes;
            }
        }

        uint8_t* dData[4] = { dstPixels + static_cast<size_t>(dY0) * dstStride, nullptr, nullptr, nullptr };
        int dLines[4] = { static_cast<int>(dstStride), 0, 0, 0 };
        const int scaledH = sws_scale(sws, sData, srcLinesize, 0, sliceSrcH, dData, dLines);
        sws_freeContext(sws);
        return scaledH > 0;
    };

    const uint64_t workPixels = static_cast<uint64_t>(cropW) * cropH;
    const unsigned hwCores = std::thread::hardware_concurrency();
    const uint32_t numSlices = (allowInternalParallel && is1to1Y && workPixels >= 1500000ULL && dstH >= 256u && hwCores > 1)
        ? std::clamp<uint32_t>(hwCores, 2u, 8u)
        : 1u;

    std::atomic<bool> allOk{true};
    if (numSlices == 1u) {
        allOk.store(runSlice(0, dstH), std::memory_order_relaxed);
    } else {
        ParallelForWin32(numSlices, numSlices, [&](uint32_t t) noexcept {
            uint32_t y0 = (dstH * t) / numSlices;
            uint32_t y1 = (dstH * (t + 1u)) / numSlices;
            if (subY) {
                if (t > 0) y0 &= ~1u;
                if (t + 1u < numSlices) y1 &= ~1u;
            }
            if (!runSlice(y0, y1)) allOk.store(false, std::memory_order_relaxed);
        });
    }

    if (!allOk.load(std::memory_order_relaxed)) return false;
    return ApplyScaledAlphaPlane(img, cropX, cropY, cropW, cropH, dstPixels, dstW, dstH, dstStride, dstIsRgba16U);
}

bool ConvertHeifImageFull(
    const heif_image* img,
    uint8_t* dstPixels,
    uint32_t dstW, uint32_t dstH, uint32_t dstStride,
    bool dstIsRgba16U,
    int nclxMatrix, bool fullRange, bool isHdrTransfer,
    bool allowInternalParallel
) noexcept {
    if (!img) return false;
    const heif_colorspace cs = heif_image_get_colorspace(img);
    const heif_channel primaryCh = (cs == heif_colorspace_RGB) ? heif_channel_interleaved : heif_channel_Y;
    const int srcW = heif_image_get_width(img, primaryCh);
    const int srcH = heif_image_get_height(img, primaryCh);
    return ConvertHeifImageRect(img, 0, 0, srcW, srcH, dstPixels, dstW, dstH, dstStride,
                                dstIsRgba16U, nclxMatrix, fullRange, isHdrTransfer, allowInternalParallel);
}

void TryExtractAppleGainMap(
    const heif_image_handle* primaryHandle,
    QVX_DecoderFrame* outFrame
) noexcept {
    if (!primaryHandle || !outFrame || outFrame->struct_size < QVX_DECODER_FRAME_V3_1_SIZE ||
        !g_host || !g_host->alloc_buffer) {
        return;
    }
    const int auxCount = heif_image_handle_get_number_of_auxiliary_images(
        primaryHandle, LIBHEIF_AUX_IMAGE_FILTER_OMIT_ALPHA | LIBHEIF_AUX_IMAGE_FILTER_OMIT_DEPTH);
    if (auxCount <= 0) return;

    const bool savedHwFlag = tl_lastUsedHwAccel;
    const bool savedAllowHw = tl_allowSingleFrameHw;
    tl_allowSingleFrameHw = false; // Gain map is small grayscale -> always CPU SIMD

    std::vector<heif_item_id> auxIds(static_cast<size_t>(auxCount));
    const int got = heif_image_handle_get_list_of_auxiliary_image_IDs(
        primaryHandle, LIBHEIF_AUX_IMAGE_FILTER_OMIT_ALPHA | LIBHEIF_AUX_IMAGE_FILTER_OMIT_DEPTH,
        auxIds.data(), auxCount);

    for (int i = 0; i < got; ++i) {
        heif_image_handle* auxHandle = nullptr;
        if (heif_image_handle_get_auxiliary_image_handle(primaryHandle, auxIds[i], &auxHandle).code != heif_error_Ok || !auxHandle) {
            continue;
        }
        const char* auxType = nullptr;
        bool isGainMap = false;
        if (heif_image_handle_get_auxiliary_type(auxHandle, &auxType).code == heif_error_Ok && auxType) {
            isGainMap = (std::strstr(auxType, "hdrgainmap") != nullptr || std::strstr(auxType, "gainmap") != nullptr);
            heif_image_handle_release_auxiliary_type(auxHandle, &auxType);
        }
        if (!isGainMap) {
            heif_image_handle_release(auxHandle);
            continue;
        }

        heif_image* gmImg = nullptr;
        heif_error err = heif_decode_image(auxHandle, &gmImg, heif_colorspace_monochrome, heif_chroma_monochrome, nullptr);
        if (err.code == heif_error_Ok && gmImg) {
            int gmSrcStride = 0;
            const uint8_t* gmSrc = heif_image_get_plane_readonly(gmImg, heif_channel_Y, &gmSrcStride);
            const uint32_t gmW = static_cast<uint32_t>(std::max(0, heif_image_get_width(gmImg, heif_channel_Y)));
            const uint32_t gmH = static_cast<uint32_t>(std::max(0, heif_image_get_height(gmImg, heif_channel_Y)));
            const int gmBpp = heif_image_get_bits_per_pixel_range(gmImg, heif_channel_Y);
            const uint64_t minSrcRowBytes = static_cast<uint64_t>(gmW) * (gmBpp > 8 ? 2u : 1u);
            if (gmSrc && gmW > 0 && gmH > 0 && gmW <= kMaxRasterAxis && gmH <= kMaxRasterAxis &&
                gmSrcStride > 0 && static_cast<uint64_t>(gmSrcStride) >= minSrcRowBytes) {
                const uint64_t gmDstStride64 = (static_cast<uint64_t>(gmW) + 63u) & ~63ULL;
                const uint64_t gmBytes64 = gmDstStride64 * gmH;
                if (gmDstStride64 <= kMaxRasterAxis + 64u && gmBytes64 <= 64ULL * 1024 * 1024) {
                    const uint32_t gmDstStride = static_cast<uint32_t>(gmDstStride64);
                    if (uint8_t* gmDst = g_host->alloc_buffer(g_host->host_ctx, static_cast<size_t>(gmBytes64), 64)) {
                        if (gmBpp <= 8) {
                            for (uint32_t y = 0; y < gmH; ++y) {
                                std::memcpy(gmDst + static_cast<size_t>(y) * gmDstStride, gmSrc + static_cast<size_t>(y) * gmSrcStride, gmW);
                            }
                        } else {
                            const int shift = gmBpp - 8;
                            for (uint32_t y = 0; y < gmH; ++y) {
                                const uint16_t* s = reinterpret_cast<const uint16_t*>(gmSrc + static_cast<size_t>(y) * gmSrcStride);
                                uint8_t* dstRow = gmDst + static_cast<size_t>(y) * gmDstStride;
                                for (uint32_t x = 0; x < gmW; ++x) {
                                    dstRow[x] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[x] >> shift));
                                }
                            }
                        }
                        outFrame->gainmap_pixels = gmDst;
                        outFrame->gainmap_width = gmW;
                        outFrame->gainmap_height = gmH;
                        outFrame->gainmap_stride = gmDstStride;
                        outFrame->gainmap_headroom = 0.0f; // Host probes exact Apple/ISO headroom on demand
                    }
                }
            }
            heif_image_release(gmImg);
        }
        heif_image_handle_release(auxHandle);
        if (outFrame->gainmap_pixels) break;
    }
    tl_allowSingleFrameHw = savedAllowHw;
    tl_lastUsedHwAccel = savedHwFlag;
}

// ============================================================================
// Opened HEIF Document & Thread-Isolated Reader Context Helper
// ============================================================================

void ConfigureHeifLimits(heif_context* ctx) noexcept {
    if (heif_security_limits* limits = heif_context_get_security_limits(ctx)) {
        limits->max_image_size_pixels = 2000000000ULL;
        limits->max_number_of_tiles = 65536u;
        limits->max_total_memory = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    }
}

struct HeifDocument {
    ReadOnlyMappedFile    mappedFile;
    uint8_t*              memCopy = nullptr;
    const uint8_t*        dataPtr = nullptr;
    size_t                dataSize = 0;

    ~HeifDocument() {
        if (memCopy) {
            std::free(memCopy);
            memCopy = nullptr;
        }
    }

    heif_context*         ctx = nullptr;
    heif_image_handle*    primaryHandle = nullptr;
    uint32_t              origWidth = 0;
    uint32_t              origHeight = 0;
    int                   bitDepth = 8;
    bool                  hasAlpha = false;
    bool                  hasTiling = false;
    heif_image_tiling     tiling{};
    QVX_ColorPrimaries    colorPrimaries = QVX_PRIMARIES_SRGB;
    QVX_TransferFn        transferFn = QVX_TRANSFER_SRGB;
    int                   nclxMatrix = 2; // Unspecified until populated from nclx
    bool                  fullRange = true;
    std::vector<uint8_t>  iccProfile;
    char                  formatName[32]{};

    bool IsHdrTransfer() const noexcept {
        return transferFn == QVX_TRANSFER_PQ || transferFn == QVX_TRANSFER_HLG;
    }
};

// Creates a lightweight thread-isolated heif_context + primary handle over the shared
// read-only memory view (zero file I/O, zero buffer copy, zero stream-cursor contention).
struct ScopedIsolatedHeifReader {
    heif_context*      ctx = nullptr;
    heif_image_handle* handle = nullptr;
    heif_decoding_options* opts = nullptr;

    ~ScopedIsolatedHeifReader() {
        if (opts) heif_decoding_options_free(opts);
        if (handle) heif_image_handle_release(handle);
        if (ctx) heif_context_free(ctx);
    }

    bool Open(const HeifDocument* doc) noexcept {
        if (!doc || !doc->dataPtr || doc->dataSize == 0) return false;
        ctx = heif_context_alloc();
        if (!ctx) return false;
        ConfigureHeifLimits(ctx);
        if (heif_context_read_from_memory_without_copy(ctx, doc->dataPtr, doc->dataSize, nullptr).code != heif_error_Ok) {
            return false;
        }
        if (heif_context_get_primary_image_handle(ctx, &handle).code != heif_error_Ok || !handle) {
            return false;
        }
        opts = heif_decoding_options_alloc();
        if (opts) opts->ignore_transformations = 0;
        return true;
    }
};

void PopulateColorMetadata(HeifDocument* doc) noexcept {
    if (!doc || !doc->primaryHandle) return;

    const size_t iccSize = heif_image_handle_get_raw_color_profile_size(doc->primaryHandle);
    if (iccSize > 0 && iccSize < 16 * 1024 * 1024) {
        doc->iccProfile.resize(iccSize);
        if (heif_image_handle_get_raw_color_profile(doc->primaryHandle, doc->iccProfile.data()).code != heif_error_Ok) {
            doc->iccProfile.clear();
        }
    }

    heif_color_profile_nclx* nclx = nullptr;
    if (heif_image_handle_get_nclx_color_profile(doc->primaryHandle, &nclx).code == heif_error_Ok && nclx) {
        doc->nclxMatrix = static_cast<int>(nclx->matrix_coefficients);
        doc->fullRange = (nclx->full_range_flag != 0);
        switch (nclx->color_primaries) {
            case 12: doc->colorPrimaries = QVX_PRIMARIES_DISPLAY_P3; break;
            case 9:  doc->colorPrimaries = QVX_PRIMARIES_REC2020; break;
            default: doc->colorPrimaries = QVX_PRIMARIES_SRGB; break;
        }
        switch (nclx->transfer_characteristics) {
            case 16: doc->transferFn = QVX_TRANSFER_PQ; break;
            case 18: doc->transferFn = QVX_TRANSFER_HLG; break;
            case 8:  doc->transferFn = QVX_TRANSFER_LINEAR; break;
            default: doc->transferFn = QVX_TRANSFER_SRGB; break;
        }
        heif_nclx_color_profile_free(nclx);
    }
}

void FinalizeDecoderFrame(
    const HeifDocument* doc,
    uint8_t* pixels,
    uint32_t w, uint32_t h, uint32_t stride,
    QVX_PixelFormat pixFmt,
    QVX_DecoderFrame* outFrame
) noexcept {
    const uint32_t callerSize = outFrame->struct_size;
    const size_t clearBytes = (std::min<size_t>)(callerSize, sizeof(*outFrame));
    std::memset(outFrame, 0, clearBytes);
    outFrame->struct_size = static_cast<uint32_t>(clearBytes);

    outFrame->pixels = pixels;
    outFrame->width = w;
    outFrame->height = h;
    outFrame->stride = stride;
    outFrame->format = pixFmt;
    outFrame->has_alpha = doc->hasAlpha;
    outFrame->is_premultiplied = false;
    outFrame->page_count = 1;
    outFrame->page_index = 0;
    outFrame->page_width_dip = static_cast<float>(doc->origWidth);
    outFrame->page_height_dip = static_cast<float>(doc->origHeight);
    outFrame->color_primaries = doc->colorPrimaries;
    outFrame->transfer_fn = doc->transferFn;
    outFrame->nominal_bit_depth = static_cast<uint32_t>(doc->bitDepth > 0 ? doc->bitDepth : 8);

    if (clearBytes >= QVX_DECODER_FRAME_V3_1_SIZE) {
        outFrame->source_width = doc->origWidth;
        outFrame->source_height = doc->origHeight;
    }

    if (!doc->iccProfile.empty() && g_host && g_host->alloc_buffer) {
        if (uint8_t* iccBuf = g_host->alloc_buffer(g_host->host_ctx, doc->iccProfile.size(), 64)) {
            std::memcpy(iccBuf, doc->iccProfile.data(), doc->iccProfile.size());
            outFrame->icc_data = iccBuf;
            outFrame->icc_size = static_cast<uint32_t>(doc->iccProfile.size());
        }
    }

    CopyAsciiStr(outFrame->format_name, sizeof(outFrame->format_name), doc->formatName);
    if (pixFmt == QVX_PIXFMT_P010 && doc->IsHdrTransfer()) {
        std::snprintf(outFrame->format_details, sizeof(outFrame->format_details),
                      "%s %d-bit HDR P010 (%s)", doc->formatName, doc->bitDepth,
                      (doc->transferFn == QVX_TRANSFER_PQ) ? "PQ" : "HLG");
    } else if (pixFmt == QVX_PIXFMT_P010) {
        std::snprintf(outFrame->format_details, sizeof(outFrame->format_details),
                      "%s %d-bit P010", doc->formatName, doc->bitDepth);
    } else if (pixFmt == QVX_PIXFMT_NV12) {
        std::snprintf(outFrame->format_details, sizeof(outFrame->format_details),
                      "%s 8-bit NV12", doc->formatName);
    } else if (pixFmt == QVX_PIXFMT_RGBA16U && doc->IsHdrTransfer()) {
        std::snprintf(outFrame->format_details, sizeof(outFrame->format_details),
                      "%s %d-bit HDR (%s)", doc->formatName, doc->bitDepth,
                      (doc->transferFn == QVX_TRANSFER_PQ) ? "PQ" : "HLG");
    } else if (doc->hasTiling) {
        std::snprintf(outFrame->format_details, sizeof(outFrame->format_details),
                      "%s %u-bit (%ux%u tiles)", doc->formatName, outFrame->nominal_bit_depth,
                      doc->tiling.num_columns, doc->tiling.num_rows);
    } else {
        std::snprintf(outFrame->format_details, sizeof(outFrame->format_details),
                      "%s %u-bit", doc->formatName, outFrame->nominal_bit_depth);
    }
    CopyAsciiStr(outFrame->loader_name, sizeof(outFrame->loader_name),
                 tl_lastUsedHwAccel ? "FFmpeg D3D11VA + libheif" : "FFmpeg SIMD + libheif");
}

// ============================================================================
// Seamless Parallel Grid-Tile Assembly (Coalesced <= 16MP, Streaming > 16MP)
// ============================================================================

struct TileTask {
    uint32_t col = 0;
    uint32_t row = 0;
    int64_t  tileX0 = 0;
    int64_t  tileY0 = 0;
    int64_t  ix0 = 0;
    int64_t  iy0 = 0;
    int64_t  ix1 = 0;
    int64_t  iy1 = 0;
    uint32_t dX0 = 0;
    uint32_t dY0 = 0;
    uint32_t dX1 = 0;
    uint32_t dY1 = 0;
};

// Shared border rounding guarantees dX1(col) == dX0(col+1) -> zero 1px gaps and zero 1px overlaps.
inline uint32_t MapCoordToDstEdge(int64_t srcCoord, int64_t roiStart, double scale, uint32_t dstLimit) noexcept {
    const double v = static_cast<double>(srcCoord - roiStart) * scale;
    const int64_t rounded = static_cast<int64_t>(std::llround(v));
    return static_cast<uint32_t>(std::clamp<int64_t>(rounded, 0, static_cast<int64_t>(dstLimit)));
}

int32_t DecodeGridRoiParallel(
    HeifDocument* d,
    int64_t roiX0, int64_t roiY0, int64_t roiX1, int64_t roiY1,
    uint32_t outW, uint32_t outH,
    bool emitRgba16U,
    const QVX_CancelToken* cancel,
    QVX_DecoderFrame* outFrame
) noexcept {
    if (!d || roiX1 <= roiX0 || roiY1 <= roiY0 || outW == 0 || outH == 0 ||
        d->tiling.tile_width == 0 || d->tiling.tile_height == 0 ||
        d->tiling.num_columns == 0 || d->tiling.num_rows == 0) {
        return QVX_E_FAIL;
    }
    outW = std::min(outW, kMaxRasterAxis);
    outH = std::min(outH, kMaxRasterAxis);

    const uint64_t roiW64 = static_cast<uint64_t>(roiX1 - roiX0);
    const uint64_t roiH64 = static_cast<uint64_t>(roiY1 - roiY0);
    if (roiW64 == 0 || roiH64 == 0) return QVX_E_FAIL;
    const uint32_t bpp = emitRgba16U ? 8u : 4u;

    const int64_t leftOff = static_cast<int64_t>(d->tiling.left_offset);
    const int64_t topOff  = static_cast<int64_t>(d->tiling.top_offset);
    const int64_t tileW   = static_cast<int64_t>(d->tiling.tile_width);
    const int64_t tileH   = static_cast<int64_t>(d->tiling.tile_height);

    const uint32_t colStart = static_cast<uint32_t>(std::clamp<int64_t>((roiX0 + leftOff) / tileW, 0, d->tiling.num_columns - 1));
    const uint32_t colEnd   = static_cast<uint32_t>(std::clamp<int64_t>((roiX1 - 1 + leftOff) / tileW, 0, d->tiling.num_columns - 1));
    const uint32_t rowStart = static_cast<uint32_t>(std::clamp<int64_t>((roiY0 + topOff) / tileH, 0, d->tiling.num_rows - 1));
    const uint32_t rowEnd   = static_cast<uint32_t>(std::clamp<int64_t>((roiY1 - 1 + topOff) / tileH, 0, d->tiling.num_rows - 1));

    const uint64_t tileColsCount = static_cast<uint64_t>(colEnd - colStart) + 1u;
    const uint64_t tileRowsCount = static_cast<uint64_t>(rowEnd - rowStart) + 1u;
    if (tileColsCount * tileRowsCount > 65536ULL) return QVX_E_FAIL;

    const bool is1to1 = (roiW64 == outW && roiH64 == outH);
    const uint64_t roiPixels = (roiW64 <= kMaxRasterAxis && roiH64 <= kMaxRasterAxis)
        ? (roiW64 * roiH64)
        : (kMaxCoalescedRoiPixels + 1ULL);
    // Coalesce into a contiguous full-res ROI buffer only when scaled AND <= 16MP (prevents OOM on full-frame ROIs).
    const bool useCoalescedScale = (!is1to1) && (roiPixels <= kMaxCoalescedRoiPixels);

    const uint32_t canvasW = useCoalescedScale ? static_cast<uint32_t>(roiW64) : outW;
    const uint32_t canvasH = useCoalescedScale ? static_cast<uint32_t>(roiH64) : outH;
    const uint64_t canvasStride64 = (static_cast<uint64_t>(canvasW) * bpp + 63ULL) & ~63ULL;
    const uint64_t canvasBytes64  = canvasStride64 * canvasH;
    if (canvasStride64 == 0 ||
        canvasStride64 > static_cast<uint64_t>((std::numeric_limits<int>::max)()) ||
        canvasBytes64 > 2ULL * 1024ULL * 1024ULL * 1024ULL) {
        return QVX_E_OUTOFMEMORY;
    }
    const uint32_t canvasStride = static_cast<uint32_t>(canvasStride64);
    const size_t   canvasBytes  = static_cast<size_t>(canvasBytes64);

    uint8_t* canvasBuf = useCoalescedScale
        ? static_cast<uint8_t*>(_aligned_malloc(canvasBytes, 64))
        : g_host->alloc_buffer(g_host->host_ctx, canvasBytes, 64);
    if (!canvasBuf) return QVX_E_OUTOFMEMORY;
    std::memset(canvasBuf, 0, canvasBytes);

    const double scaleX = static_cast<double>(canvasW) / static_cast<double>(roiW64);
    const double scaleY = static_cast<double>(canvasH) / static_cast<double>(roiH64);

    std::vector<TileTask> tasks;
    tasks.reserve(static_cast<size_t>(colEnd - colStart + 1u) * (rowEnd - rowStart + 1u));
    for (uint32_t row = rowStart; row <= rowEnd; ++row) {
        const int64_t tileY0 = static_cast<int64_t>(row) * tileH - topOff;
        const int64_t iy0 = std::max(roiY0, tileY0);
        const int64_t iy1 = std::min(roiY1, tileY0 + tileH);
        if (iy1 <= iy0) continue;
        const uint32_t dY0 = MapCoordToDstEdge(iy0, roiY0, scaleY, canvasH);
        const uint32_t dY1 = MapCoordToDstEdge(iy1, roiY0, scaleY, canvasH);
        if (dY1 <= dY0) continue;

        for (uint32_t col = colStart; col <= colEnd; ++col) {
            const int64_t tileX0 = static_cast<int64_t>(col) * tileW - leftOff;
            const int64_t ix0 = std::max(roiX0, tileX0);
            const int64_t ix1 = std::min(roiX1, tileX0 + tileW);
            if (ix1 <= ix0) continue;
            const uint32_t dX0 = MapCoordToDstEdge(ix0, roiX0, scaleX, canvasW);
            const uint32_t dX1 = MapCoordToDstEdge(ix1, roiX0, scaleX, canvasW);
            if (dX1 <= dX0) continue;
            tasks.push_back({ col, row, tileX0, tileY0, ix0, iy0, ix1, iy1, dX0, dY0, dX1, dY1 });
        }
    }

    auto freeCanvas = [&]() noexcept {
        if (!canvasBuf) return;
        if (useCoalescedScale) _aligned_free(canvasBuf);
        else SafeHostFreeBuffer(canvasBuf);
        canvasBuf = nullptr;
    };

    if (tasks.empty()) {
        freeCanvas();
        return QVX_E_FAIL;
    }

    const unsigned hwCores = std::thread::hardware_concurrency();
    const uint32_t numWorkers = (tasks.size() >= 2u && hwCores > 1u && d->dataPtr && d->dataSize > 0)
        ? std::min<uint32_t>(static_cast<uint32_t>(tasks.size()), std::clamp<uint32_t>(hwCores, 2u, 6u))
        : 1u;

    std::atomic<uint32_t> nextTask{0};
    std::atomic<uint32_t> decodedTiles{0};
    std::atomic<bool>     cancelled{false};
    const bool            isHdr = d->IsHdrTransfer();

    auto processTile = [&](const heif_image_handle* handle, const heif_decoding_options* opts, const TileTask& tk) noexcept {
        heif_image* tileImg = nullptr;
        if (heif_image_handle_decode_image_tile(handle, &tileImg,
                                                heif_colorspace_undefined, heif_chroma_undefined,
                                                opts, tk.col, tk.row).code != heif_error_Ok || !tileImg) {
            return;
        }
        const heif_colorspace tCs = heif_image_get_colorspace(tileImg);
        const heif_channel tCh = (tCs == heif_colorspace_RGB) ? heif_channel_interleaved : heif_channel_Y;
        const int tw = heif_image_get_width(tileImg, tCh);
        const int th = heif_image_get_height(tileImg, tCh);
        if (tw > 0 && th > 0) {
            const int cropX = static_cast<int>(std::clamp<int64_t>(tk.ix0 - tk.tileX0, 0, tw - 1));
            const int cropY = static_cast<int>(std::clamp<int64_t>(tk.iy0 - tk.tileY0, 0, th - 1));
            const int cropW = static_cast<int>(std::clamp<int64_t>(tk.ix1 - tk.ix0, 1, tw - cropX));
            const int cropH = static_cast<int>(std::clamp<int64_t>(tk.iy1 - tk.iy0, 1, th - cropY));
            uint8_t* patchPtr = canvasBuf + static_cast<size_t>(tk.dY0) * canvasStride + static_cast<size_t>(tk.dX0) * bpp;
            if (ConvertHeifImageRect(tileImg, cropX, cropY, cropW, cropH,
                                     patchPtr, tk.dX1 - tk.dX0, tk.dY1 - tk.dY0, canvasStride,
                                     emitRgba16U, d->nclxMatrix, d->fullRange, isHdr,
                                     /*allowInternalParallel=*/false)) {
                decodedTiles.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        heif_image_release(tileImg);
    };

    if (numWorkers == 1u) {
        heif_decoding_options* opts = heif_decoding_options_alloc();
        if (opts) opts->ignore_transformations = 0;
        const bool savedAllow = tl_allowSingleFrameHw;
        tl_allowSingleFrameHw = false;
        for (const auto& tk : tasks) {
            if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
                cancelled.store(true, std::memory_order_relaxed);
                break;
            }
            processTile(d->primaryHandle, opts, tk);
        }
        tl_allowSingleFrameHw = savedAllow;
        if (opts) heif_decoding_options_free(opts);
    } else {
        // Each Win32 threadpool worker owns a strictly thread-isolated heif_context over the
        // shared read-only memory view -> zero cursor races, full irot/imir/clap fidelity.
        ParallelForWin32(numWorkers, numWorkers, [&](uint32_t) noexcept {
            const bool savedAllow = tl_allowSingleFrameHw;
            const bool savedGrid = tl_isGridTileDecode;
            tl_allowSingleFrameHw = false;
            tl_isGridTileDecode = true;
            ScopedIsolatedHeifReader reader;
            if (reader.Open(d)) {
                for (;;) {
                    if (cancelled.load(std::memory_order_relaxed)) break;
                    if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
                        cancelled.store(true, std::memory_order_relaxed);
                        break;
                    }
                    const uint32_t idx = nextTask.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= tasks.size()) break;
                    processTile(reader.handle, reader.opts, tasks[idx]);
                }
            }
            tl_isGridTileDecode = savedGrid;
            tl_allowSingleFrameHw = savedAllow;
        });
    }

    if (cancelled.load(std::memory_order_relaxed) || decodedTiles.load(std::memory_order_relaxed) == 0u) {
        freeCanvas();
        return cancelled.load(std::memory_order_relaxed) ? QVX_E_ABORT : QVX_E_FAIL;
    }

    uint8_t* finalBuf = canvasBuf;
    uint32_t finalStride = canvasStride;
    if (useCoalescedScale) {
        const uint64_t finalStride64 = (static_cast<uint64_t>(outW) * bpp + 63ULL) & ~63ULL;
        const uint64_t finalBytes64 = finalStride64 * outH;
        if (finalStride64 == 0 ||
            finalStride64 > static_cast<uint64_t>((std::numeric_limits<int>::max)()) ||
            finalBytes64 > 2ULL * 1024ULL * 1024ULL * 1024ULL) {
            freeCanvas();
            return QVX_E_OUTOFMEMORY;
        }
        finalStride = static_cast<uint32_t>(finalStride64);
        finalBuf = g_host->alloc_buffer(g_host->host_ctx, static_cast<size_t>(finalBytes64), 64);
        if (!finalBuf) {
            freeCanvas();
            return QVX_E_OUTOFMEMORY;
        }
        const AVPixelFormat pixFmt = emitRgba16U ? AV_PIX_FMT_RGBA64LE : AV_PIX_FMT_BGRA;
        SwsContext* sws = sws_getContext(static_cast<int>(roiW64), static_cast<int>(roiH64), pixFmt,
                                         static_cast<int>(outW), static_cast<int>(outH), pixFmt,
                                         SWS_AREA, nullptr, nullptr, nullptr);
        bool scaleOk = false;
        if (sws) {
            const uint8_t* sData[4] = { canvasBuf, nullptr, nullptr, nullptr };
            int sLines[4] = { static_cast<int>(canvasStride), 0, 0, 0 };
            uint8_t* dData[4] = { finalBuf, nullptr, nullptr, nullptr };
            int dLines[4] = { static_cast<int>(finalStride), 0, 0, 0 };
            scaleOk = (sws_scale(sws, sData, sLines, 0, static_cast<int>(roiH64), dData, dLines) > 0);
            sws_freeContext(sws);
        }
        freeCanvas();
        if (!scaleOk) {
            SafeHostFreeBuffer(finalBuf);
            return QVX_E_FAIL;
        }
    }

    tl_lastUsedHwAccel = false;
    FinalizeDecoderFrame(d, finalBuf, outW, outH, finalStride,
                         emitRgba16U ? QVX_PIXFMT_RGBA16U : QVX_PIXFMT_BGRA8888, outFrame);
    return QVX_OK;
}

// ============================================================================
// QVX_Decoder_VTable Implementation
// ============================================================================

int32_t Dec_Probe(
    const char* file_path_utf8,
    const uint8_t*,
    size_t,
    QVX_DecoderProbeInfo* out_probe
) {
    if (!out_probe || out_probe->struct_size < sizeof(QVX_DecoderProbeInfo)) {
        return QVX_E_INVALIDARG;
    }
    out_probe->can_decode = false;
    out_probe->page_count = 0;
    out_probe->format_name[0] = '\0';

    const char* ext = ExtractExtensionAscii(file_path_utf8);
    if (!IsSupportedHeifExt(ext)) return QVX_S_FALSE;

    out_probe->can_decode = true;
    out_probe->page_count = 1;
    CopyAsciiStr(out_probe->format_name, sizeof(out_probe->format_name),
                 StrEqIgnoreCaseAscii(ext, ".hif") ? "HIF" : "HEIC");
    return QVX_OK;
}

int32_t Dec_OpenDocument(
    const char* file_path_utf8,
    const uint8_t* mem_buf,
    size_t mem_len,
    QVX_DecoderDoc* out_doc
) {
    if (!out_doc) return QVX_E_INVALIDARG;
    *out_doc = nullptr;

    const bool fromMem = (mem_buf != nullptr && mem_len > 0);
    if (!fromMem && (!file_path_utf8 || file_path_utf8[0] == '\0')) {
        return QVX_E_INVALIDARG;
    }

    auto* doc = new (std::nothrow) HeifDocument();
    if (!doc) return QVX_E_OUTOFMEMORY;

    const char* ext = ExtractExtensionAscii(file_path_utf8);
    CopyAsciiStr(doc->formatName, sizeof(doc->formatName),
                 StrEqIgnoreCaseAscii(ext, ".hif") ? "HIF" : "HEIC");

    doc->ctx = heif_context_alloc();
    if (!doc->ctx) {
        delete doc;
        return QVX_E_OUTOFMEMORY;
    }
    ConfigureHeifLimits(doc->ctx);
    const unsigned hwCores = std::thread::hardware_concurrency();
    heif_context_set_max_decoding_threads(doc->ctx, static_cast<int>(std::clamp<unsigned>(hwCores > 0 ? hwCores : 4u, 2u, 8u)));

    heif_error err{};
    if (fromMem) {
        doc->memCopy = static_cast<uint8_t*>(std::malloc(mem_len));
        if (!doc->memCopy) {
            heif_context_free(doc->ctx);
            delete doc;
            return QVX_E_OUTOFMEMORY;
        }
        std::memcpy(doc->memCopy, mem_buf, mem_len);
        doc->dataPtr = doc->memCopy;
        doc->dataSize = mem_len;
        err = heif_context_read_from_memory_without_copy(doc->ctx, doc->dataPtr, doc->dataSize, nullptr);
    } else if (doc->mappedFile.OpenUtf8(file_path_utf8)) {
        doc->dataPtr = doc->mappedFile.view;
        doc->dataSize = doc->mappedFile.size;
        err = heif_context_read_from_memory_without_copy(doc->ctx, doc->dataPtr, doc->dataSize, nullptr);
    } else {
        err = heif_context_read_from_file(doc->ctx, file_path_utf8, nullptr);
    }

    if (err.code != heif_error_Ok) {
        heif_context_free(doc->ctx);
        delete doc;
        return QVX_E_FAIL;
    }

    err = heif_context_get_primary_image_handle(doc->ctx, &doc->primaryHandle);
    if (err.code != heif_error_Ok || !doc->primaryHandle) {
        heif_context_free(doc->ctx);
        delete doc;
        return QVX_E_FAIL;
    }

    doc->origWidth = static_cast<uint32_t>(std::max(0, heif_image_handle_get_width(doc->primaryHandle)));
    doc->origHeight = static_cast<uint32_t>(std::max(0, heif_image_handle_get_height(doc->primaryHandle)));
    doc->bitDepth = heif_image_handle_get_luma_bits_per_pixel(doc->primaryHandle);
    if (doc->bitDepth <= 0) doc->bitDepth = 8;
    doc->hasAlpha = heif_image_handle_has_alpha_channel(doc->primaryHandle) != 0;

    if (doc->origWidth == 0 || doc->origHeight == 0) {
        heif_image_handle_release(doc->primaryHandle);
        heif_context_free(doc->ctx);
        delete doc;
        return QVX_E_FAIL;
    }

    doc->tiling = heif_image_tiling{};
    doc->tiling.version = 1;
    if (heif_image_handle_get_image_tiling(doc->primaryHandle, 1, &doc->tiling).code == heif_error_Ok &&
        doc->tiling.num_columns > 0 && doc->tiling.num_rows > 0 &&
        doc->tiling.tile_width > 0 && doc->tiling.tile_height > 0) {
        const uint64_t totalTiles = static_cast<uint64_t>(doc->tiling.num_columns) * doc->tiling.num_rows;
        if (totalTiles > 1 && totalTiles <= 1000000ULL) {
            doc->hasTiling = true;
        }
    }

    PopulateColorMetadata(doc);

    *out_doc = static_cast<QVX_DecoderDoc>(doc);
    return QVX_OK;
}

void Dec_CloseDocument(QVX_DecoderDoc doc) {
    if (!doc) return;
    auto* d = static_cast<HeifDocument*>(doc);
    if (d->primaryHandle) heif_image_handle_release(d->primaryHandle);
    if (d->ctx) heif_context_free(d->ctx);
    delete d;
}

int32_t Dec_GetPageInfo(
    QVX_DecoderDoc doc,
    uint32_t,
    QVX_DecoderPageInfo* out_info
) {
    if (!doc || !out_info || out_info->struct_size < sizeof(QVX_DecoderPageInfo)) {
        return QVX_E_INVALIDARG;
    }
    auto* d = static_cast<HeifDocument*>(doc);
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = sizeof(QVX_DecoderPageInfo);
    out_info->page_count = 1;
    out_info->page_index = 0;
    out_info->page_width_dip = static_cast<float>(d->origWidth);
    out_info->page_height_dip = static_cast<float>(d->origHeight);
    out_info->native_width_px = d->origWidth;
    out_info->native_height_px = d->origHeight;
    CopyAsciiStr(out_info->format_name, sizeof(out_info->format_name), d->formatName);
    return QVX_OK;
}

int32_t Dec_DecodePage(
    QVX_DecoderDoc doc,
    uint32_t,
    const QVX_DecoderDecodeParams* params,
    const QVX_CancelToken* cancel,
    QVX_DecoderFrame* out_frame
) {
    if (!doc || !out_frame || out_frame->struct_size < QVX_DECODER_FRAME_V3_0_SIZE ||
        !g_host || !g_host->alloc_buffer) {
        return QVX_E_INVALIDARG;
    }
    if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
        return QVX_E_ABORT;
    }

    auto* d = static_cast<HeifDocument*>(doc);
    if (!d->primaryHandle) return QVX_E_FAIL;

    const uint32_t reqMaxEdge = params ? params->target_max_edge : 0u;
    const bool isThumb = params ? params->is_thumbnail : false;
    const bool preferHdr = params ? params->prefer_hdr_fp16 : false;

    // 1. Fast path for thumbnails: embedded HEIF thumbnail (~1ms, <2MB RAM)
    if (isThumb && heif_image_handle_get_number_of_thumbnails(d->primaryHandle) > 0) {
        heif_item_id thumbId = 0;
        if (heif_image_handle_get_list_of_thumbnail_IDs(d->primaryHandle, &thumbId, 1) == 1) {
            heif_image_handle* thumbHandle = nullptr;
            if (heif_image_handle_get_thumbnail(d->primaryHandle, thumbId, &thumbHandle).code == heif_error_Ok && thumbHandle) {
                const bool savedAllow = tl_allowSingleFrameHw;
                tl_allowSingleFrameHw = false;
                heif_image* thumbImg = nullptr;
                heif_error terr = heif_decode_image(thumbHandle, &thumbImg, heif_colorspace_undefined, heif_chroma_undefined, nullptr);
                tl_allowSingleFrameHw = savedAllow;
                if (terr.code == heif_error_Ok && thumbImg) {
                    const heif_colorspace tCs = heif_image_get_colorspace(thumbImg);
                    const heif_channel tCh = (tCs == heif_colorspace_RGB) ? heif_channel_interleaved : heif_channel_Y;
                    const uint32_t rawTw = static_cast<uint32_t>(std::max(1, heif_image_get_width(thumbImg, tCh)));
                    const uint32_t rawTh = static_cast<uint32_t>(std::max(1, heif_image_get_height(thumbImg, tCh)));
                    uint32_t tw = rawTw, th = rawTh;
                    if (reqMaxEdge > 0 && std::max(rawTw, rawTh) > reqMaxEdge) {
                        const double s = static_cast<double>(reqMaxEdge) / static_cast<double>(std::max(rawTw, rawTh));
                        tw = std::max(1u, static_cast<uint32_t>(std::lround(rawTw * s)));
                        th = std::max(1u, static_cast<uint32_t>(std::lround(rawTh * s)));
                    }
                    // Query the thumbnail's own color profile instead of inheriting primary HDR/BT.2020 metadata
                    int thumbMatrix = heif_matrix_coefficients_ITU_R_BT_601_6;
                    bool thumbFullRange = true;
                    bool thumbIsHdr = false;
                    QVX_ColorPrimaries thumbPrimaries = QVX_PRIMARIES_SRGB;
                    QVX_TransferFn thumbTransfer = QVX_TRANSFER_SRGB;
                    const int thumbBitDepth = std::max(8, heif_image_handle_get_luma_bits_per_pixel(thumbHandle));
                    heif_color_profile_nclx* tNclx = nullptr;
                    if (heif_image_handle_get_nclx_color_profile(thumbHandle, &tNclx).code == heif_error_Ok && tNclx) {
                        thumbMatrix = static_cast<int>(tNclx->matrix_coefficients);
                        thumbFullRange = (tNclx->full_range_flag != 0);
                        if (tNclx->transfer_characteristics == heif_transfer_characteristic_ITU_R_BT_2100_0_PQ) {
                            thumbTransfer = QVX_TRANSFER_PQ;
                            thumbIsHdr = true;
                        } else if (tNclx->transfer_characteristics == heif_transfer_characteristic_ITU_R_BT_2100_0_HLG) {
                            thumbTransfer = QVX_TRANSFER_HLG;
                            thumbIsHdr = true;
                        }
                        if (tNclx->color_primaries == heif_color_primaries_ITU_R_BT_2020_2_and_2100_0) {
                            thumbPrimaries = QVX_PRIMARIES_REC2020;
                        } else if (tNclx->color_primaries == heif_color_primaries_SMPTE_EG_432_1 ||
                                   tNclx->color_primaries == heif_color_primaries_SMPTE_RP_431_2) {
                            thumbPrimaries = QVX_PRIMARIES_DISPLAY_P3;
                        }
                        heif_nclx_color_profile_free(tNclx);
                    }
                    tw = std::min(tw, kMaxRasterAxis);
                    th = std::min(th, kMaxRasterAxis);
                    const uint64_t stride64 = (static_cast<uint64_t>(tw) * 4u + 63u) & ~63ULL;
                    const uint64_t totalBytes64 = stride64 * th;
                    if (stride64 <= static_cast<uint64_t>((std::numeric_limits<int>::max)()) &&
                        totalBytes64 <= 256ULL * 1024ULL * 1024ULL) {
                        const uint32_t stride = static_cast<uint32_t>(stride64);
                        if (uint8_t* buf = g_host->alloc_buffer(g_host->host_ctx, static_cast<size_t>(totalBytes64), 64)) {
                            if (ConvertHeifImageFull(thumbImg, buf, tw, th, stride, false,
                                                     thumbMatrix, thumbFullRange, thumbIsHdr, false)) {
                                heif_image_release(thumbImg);
                                heif_image_handle_release(thumbHandle);
                                FinalizeDecoderFrame(d, buf, tw, th, stride, QVX_PIXFMT_BGRA8888, out_frame);
                                out_frame->color_primaries = thumbPrimaries;
                                out_frame->transfer_fn = thumbTransfer;
                                out_frame->nominal_bit_depth = static_cast<uint8_t>(std::clamp(thumbBitDepth, 8, 16));
                                return QVX_OK;
                            }
                            SafeHostFreeBuffer(buf);
                        }
                    }
                    heif_image_release(thumbImg);
                }
                heif_image_handle_release(thumbHandle);
            }
        }
    }

    // 2. Memory-bounded parallel grid-tile downscale when target_max_edge < native resolution
    const uint32_t maxOrig = std::max(d->origWidth, d->origHeight);
    if (d->hasTiling && reqMaxEdge > 0 && reqMaxEdge < maxOrig) {
        const uint32_t dstLong = std::clamp(reqMaxEdge, 64u, maxOrig);
        const double scale = static_cast<double>(dstLong) / static_cast<double>(maxOrig);
        const uint32_t dstW = std::max(1u, static_cast<uint32_t>(std::lround(d->origWidth * scale)));
        const uint32_t dstH = std::max(1u, static_cast<uint32_t>(std::lround(d->origHeight * scale)));
        const bool emit16 = !isThumb && d->bitDepth > 8 && (d->IsHdrTransfer() || preferHdr);
        return DecodeGridRoiParallel(d, 0, 0, d->origWidth, d->origHeight, dstW, dstH, emit16, cancel, out_frame);
    }

    // Guard --thumb-worker 1GB Job Object memory ceiling on monstrous single-frame non-tiled stills
    if (isThumb && !d->hasTiling &&
        (static_cast<uint64_t>(d->origWidth) * d->origHeight > kMaxSingleFrameThumbPixels)) {
        return QVX_E_OUTOFMEMORY;
    }

    // 3. Full-frame decode (pure single-frame stills may opt-in to D3D11VA if user selected mode 2)
    heif_image* img = nullptr;
    heif_decoding_options* opts = heif_decoding_options_alloc();
    if (opts) opts->ignore_transformations = 0;

    const bool savedAllow = tl_allowSingleFrameHw;
    // Desktop GPU HEVC decoders top out at 8192x8192; skip doomed D3D11VA probe on giant single frames.
    tl_allowSingleFrameHw = (!isThumb && !d->hasTiling && d->origWidth <= 8192u && d->origHeight <= 8192u);
    tl_lastUsedHwAccel = false;
    heif_error err = heif_decode_image(d->primaryHandle, &img, heif_colorspace_undefined, heif_chroma_undefined, opts);
    tl_allowSingleFrameHw = savedAllow;
    if (opts) heif_decoding_options_free(opts);

    if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
        if (img) heif_image_release(img);
        return QVX_E_ABORT;
    }
    if (err.code != heif_error_Ok || !img) {
        return QVX_E_FAIL;
    }

    const heif_colorspace cs = heif_image_get_colorspace(img);
    const heif_channel ch = (cs == heif_colorspace_RGB) ? heif_channel_interleaved : heif_channel_Y;
    const uint32_t srcW = static_cast<uint32_t>(std::max(0, heif_image_get_width(img, ch)));
    const uint32_t srcH = static_cast<uint32_t>(std::max(0, heif_image_get_height(img, ch)));
    if (srcW == 0 || srcH == 0) {
        heif_image_release(img);
        return QVX_E_FAIL;
    }

    uint32_t dstW = srcW, dstH = srcH;
    const uint32_t maxTargetEdge = (reqMaxEdge > 0) ? std::min(reqMaxEdge, kMaxRasterAxis) : kMaxRasterAxis;
    if (std::max(srcW, srcH) > maxTargetEdge) {
        const double s = static_cast<double>(maxTargetEdge) / static_cast<double>(std::max(srcW, srcH));
        dstW = std::clamp(static_cast<uint32_t>(std::lround(srcW * s)), 1u, kMaxRasterAxis);
        dstH = std::clamp(static_cast<uint32_t>(std::lround(srcH * s)), 1u, kMaxRasterAxis);
    }

    const bool isHdrTransfer = d->IsHdrTransfer();
    const bool preferYuv = params && params->struct_size >= sizeof(QVX_DecoderDecodeParams) && params->prefer_yuv_output;
    const bool canEmitYuv = preferYuv && !isThumb && !d->hasAlpha && dstW == srcW && dstH == srcH &&
                            out_frame->struct_size >= QVX_DECODER_FRAME_V3_3_SIZE &&
                            cs == heif_colorspace_YCbCr &&
                            heif_image_get_chroma_format(img) == heif_chroma_420;
    if (canEmitYuv) {
        const int yBpp = heif_image_get_bits_per_pixel_range(img, heif_channel_Y);
        if (yBpp <= 8 || yBpp == 10) {
            const bool isP010 = (yBpp == 10);
            uint8_t* yBuf = nullptr; uint8_t* uvBuf = nullptr;
            uint32_t yStride = 0; uint32_t uvStride = 0;
            if (PackHeifImageToSemiPlanarYuv(img, dstW, dstH, isP010, &yBuf, &yStride, &uvBuf, &uvStride)) {
                heif_image_release(img);
                const QVX_PixelFormat yuvFmt = isP010 ? QVX_PIXFMT_P010 : QVX_PIXFMT_NV12;
                FinalizeDecoderFrame(d, yBuf, dstW, dstH, yStride, yuvFmt, out_frame);
                out_frame->uv_pixels = uvBuf;
                out_frame->uv_stride = uvStride;
                out_frame->yuv_matrix = ResolveQvxYuvMatrix(d->nclxMatrix, yBpp, isHdrTransfer);
                out_frame->yuv_full_range = d->fullRange ? 1u : 0u;
                if (preferHdr && !isHdrTransfer) {
                    TryExtractAppleGainMap(d->primaryHandle, out_frame);
                    if (out_frame->gainmap_pixels) {
                        std::snprintf(out_frame->format_details, sizeof(out_frame->format_details),
                                      "%s %d-bit %s [GainMap]", d->formatName, d->bitDepth, isP010 ? "P010" : "NV12");
                    }
                }
                return QVX_OK;
            }
        }
    }

    const bool emitRgba16U = !isThumb && d->bitDepth > 8 && (isHdrTransfer || preferHdr);
    const uint64_t bpp = emitRgba16U ? 8u : 4u;
    const uint64_t dstStride64 = (static_cast<uint64_t>(dstW) * bpp + 63u) & ~63ULL;
    const uint64_t totalBytes64 = dstStride64 * static_cast<uint64_t>(dstH);
    if (dstStride64 == 0 ||
        dstStride64 > static_cast<uint64_t>((std::numeric_limits<int>::max)()) ||
        totalBytes64 > 2ULL * 1024ULL * 1024ULL * 1024ULL) {
        heif_image_release(img);
        return QVX_E_OUTOFMEMORY;
    }
    const uint32_t dstStride = static_cast<uint32_t>(dstStride64);
    uint8_t* dstBuf = g_host->alloc_buffer(g_host->host_ctx, static_cast<size_t>(totalBytes64), 64);
    if (!dstBuf) {
        heif_image_release(img);
        return QVX_E_OUTOFMEMORY;
    }

    const bool ok = ConvertHeifImageFull(img, dstBuf, dstW, dstH, dstStride, emitRgba16U,
                                         d->nclxMatrix, d->fullRange, isHdrTransfer,
                                         /*allowInternalParallel=*/true);
    heif_image_release(img);
    if (!ok) {
        SafeHostFreeBuffer(dstBuf);
        return QVX_E_FAIL;
    }

    FinalizeDecoderFrame(d, dstBuf, dstW, dstH, dstStride,
                         emitRgba16U ? QVX_PIXFMT_RGBA16U : QVX_PIXFMT_BGRA8888, out_frame);

    if (!emitRgba16U && preferHdr && !isThumb && !isHdrTransfer) {
        TryExtractAppleGainMap(d->primaryHandle, out_frame);
        if (out_frame->struct_size >= sizeof(QVX_DecoderFrame) && out_frame->gainmap_pixels) {
            std::snprintf(out_frame->format_details, sizeof(out_frame->format_details),
                          "%s %d-bit [GainMap]", d->formatName, d->bitDepth);
        }
    }
    return QVX_OK;
}

int32_t Dec_DecodeRegion(
    QVX_DecoderDoc doc,
    uint32_t,
    const float norm_rect[4],
    uint32_t dst_width,
    uint32_t dst_height,
    const QVX_CancelToken* cancel,
    QVX_DecoderFrame* out_frame
) {
    if (!doc || !norm_rect || dst_width == 0 || dst_height == 0 ||
        !out_frame || out_frame->struct_size < QVX_DECODER_FRAME_V3_0_SIZE ||
        !g_host || !g_host->alloc_buffer) {
        return QVX_E_INVALIDARG;
    }
    auto* d = static_cast<HeifDocument*>(doc);
    if (!d->primaryHandle) return QVX_E_FAIL;

    // Single-frame images return QVX_E_NOTIMPL so host Titan MasterBackingStore slices uniformly.
    if (!d->hasTiling) {
        return QVX_E_NOTIMPL;
    }

    if (!std::isfinite(norm_rect[0]) || !std::isfinite(norm_rect[1]) ||
        !std::isfinite(norm_rect[2]) || !std::isfinite(norm_rect[3])) {
        return QVX_E_INVALIDARG;
    }

    const float nL = std::clamp(norm_rect[0], 0.0f, 0.999f);
    const float nT = std::clamp(norm_rect[1], 0.0f, 0.999f);
    const float nR = std::clamp(norm_rect[2], nL + 0.0005f, 1.0f);
    const float nB = std::clamp(norm_rect[3], nT + 0.0005f, 1.0f);

    const uint32_t outW = std::clamp(dst_width, 16u, kMaxRasterAxis);
    const uint32_t outH = std::clamp(dst_height, 16u, kMaxRasterAxis);

    const int64_t origW = static_cast<int64_t>(d->origWidth);
    const int64_t origH = static_cast<int64_t>(d->origHeight);
    const int64_t roiX0 = std::clamp(static_cast<int64_t>(std::floor(nL * origW)), int64_t{ 0 }, std::max<int64_t>(0, origW - 1));
    const int64_t roiY0 = std::clamp(static_cast<int64_t>(std::floor(nT * origH)), int64_t{ 0 }, std::max<int64_t>(0, origH - 1));
    const int64_t roiX1 = std::clamp(std::max(roiX0 + 1, static_cast<int64_t>(std::ceil(nR * origW))), roiX0 + 1, origW);
    const int64_t roiY1 = std::clamp(std::max(roiY0 + 1, static_cast<int64_t>(std::ceil(nB * origH))), roiY0 + 1, origH);

    // Keep 10-bit PQ/HLG HDR consistent with full-frame decode to prevent brightness shifts on zoom.
    const bool emitRgba16U = (d->bitDepth > 8) && d->IsHdrTransfer();
    return DecodeGridRoiParallel(d, roiX0, roiY0, roiX1, roiY1, outW, outH, emitRgba16U, cancel, out_frame);
}

const QVX_Decoder_VTable g_decoderVTable = {
    sizeof(QVX_Decoder_VTable),
    QVX_DECODER_INTERFACE_VERSION,
    &Dec_Probe,
    &Dec_OpenDocument,
    &Dec_CloseDocument,
    &Dec_GetPageInfo,
    &Dec_DecodePage,
    &Dec_DecodeRegion,
    nullptr, // extract_page_text
    nullptr  // free_page_text
};

// ============================================================================
// Dynamic Settings Parameters
// ============================================================================

static const QVX_ParamOption kHwAccelOptionsEn[] = {
    { 0, "Auto (Fast CPU SIMD)" },
    { 1, "CPU SIMD (Multi-thread)" },
    { 2, "D3D11VA Hardware (Single-Frame, SW Fallback)" }
};

static const QVX_ParamOption kHwAccelOptionsZh[] = {
    { 0, "\xE8\x87\xAA\xE5\x8A\xA8 (\xE6\x9E\x81\xE9\x80\x9F CPU SIMD)" },
    { 1, "CPU \xE5\xA4\x9A\xE7\xBA\xBF\xE7\xA8\x8B SIMD" },
    { 2, "D3D11VA \xE6\x98\xBE\xE5\x8D\xA1\xE7\xA1\xAC\xE8\xA7\xA3 (\xE4\xBB\x85\xE5\x8D\x95\xE5\xB8\xA7/\xE5\xA4\xB1\xE8\xB4\xA5\xE5\x9B\x9E\xE9\x80\x80)" }
};

QVX_ParamDesc g_params[2]{};

void RebuildParamDescs() noexcept {
    const bool zh = g_isZh.load(std::memory_order_acquire);

    g_params[0] = QVX_ParamDesc{};
    g_params[0].struct_size = sizeof(QVX_ParamDesc);
    g_params[0].id = "hw_accel";
    g_params[0].label = zh ? "\xE9\x9D\x99\xE6\x80\x81\xE5\x9B\xBE\xE8\xA7\xA3\xE7\xA0\x81\xE5\x90\x8E\xE7\xAB\xAF" : "Still Image Backend";
    g_params[0].tooltip = zh
        ? "\xE9\x80\x89\xE6\x8B\xA9\xE9\x9D\x99\xE6\x80\x81 HEIF \xE8\xA7\xA3\xE7\xA0\x81\xE5\xBC\x95\xE6\x93\x8E\xEF\xBC\x88\xE9\xBB\x98\xE8\xAE\xA4\xE5\xA4\x9A\xE7\xBA\xBF\xE7\xA8\x8B CPU SIMD\xEF\xBC\x9B" "D3D11VA \xE4\xBB\x85\xE5\xAF\xB9\xE5\x8D\x95\xE5\xB8\xA7\xE9\x9D\x99\xE6\x80\x81\xE5\x9B\xBE\xE7\x94\x9F\xE6\x95\x88\xEF\xBC\x89"
        : "Select HEIF still-image backend (default multi-threaded CPU SIMD; D3D11VA applies to single-frame stills only).";
    g_params[0].group = zh ? "\xE6\x80\xA7\xE8\x83\xBD\xE4\xB8\x8E\xE8\xB7\xAF\xE7\x94\xB1" : "Performance & Routing";
    g_params[0].type = QVX_PARAM_TYPE_ENUM;
    g_params[0].enum_param = { 0, 3, zh ? kHwAccelOptionsZh : kHwAccelOptionsEn };

    g_params[1] = QVX_ParamDesc{};
    g_params[1].struct_size = sizeof(QVX_ParamDesc);
    g_params[1].id = "takeover_builtin";
    g_params[1].label = zh ? "\xE4\xBC\x98\xE5\x85\x88\xE6\x8E\xA5\xE7\xAE\xA1 HEIC/HEIF/HIF \xE8\xA7\xA3\xE7\xA0\x81" : "Take Over HEIC/HEIF/HIF Decoding";
    g_params[1].tooltip = zh
        ? "\xE5\xBC\x80\xE5\x90\xAF\xE5\x90\x8E\xE4\xBC\x98\xE5\x85\x88\xE4\xBD\xBF\xE7\x94\xA8 FFmpeg \xE8\xA7\xA3\xE7\xA0\x81\xEF\xBC\x88\xE5\x85\x8D\xE7\xB3\xBB\xE7\xBB\x9F HEVC \xE6\x89\xA9\xE5\xB1\x95\xE4\xB8\x94\xE6\x94\xAF\xE6\x8C\x81\xE8\xB6\x85\xE5\xA4\xA7\xE7\x93\xA6\xE7\x89\x87\xE5\x9B\xBE\xEF\xBC\x89\xEF\xBC\x9B\xE5\x85\xB3\xE9\x97\xAD\xE5\x88\x99\xE4\xBC\x98\xE5\x85\x88\xE7\xB3\xBB\xE7\xBB\x9F WIC"
        : "Use FFmpeg ahead of Windows WIC for HEIC/HEIF/HIF; disable to prefer WIC when available.";
    g_params[1].group = g_params[0].group;
    g_params[1].type = QVX_PARAM_TYPE_BOOL;
    g_params[1].bool_param = { true };
}

const void* Plugin_GetInterface(uint32_t interface_id, uint32_t interface_version) {
    if (interface_id == QVX_IFACE_DECODER && interface_version == QVX_DECODER_INTERFACE_VERSION) {
        return &g_decoderVTable;
    }
    return nullptr;
}

int32_t Plugin_SetLanguage(const char* bcp47_lang) {
    const bool isZh = (bcp47_lang && (bcp47_lang[0] == 'z' || bcp47_lang[0] == 'Z') &&
                       (bcp47_lang[1] == 'h' || bcp47_lang[1] == 'H'));
    g_isZh.store(isZh, std::memory_order_release);
    RebuildParamDescs();
    return QVX_OK;
}

uint32_t Plugin_GetParamCount(void) { return 2; }

const QVX_ParamDesc* Plugin_GetParamDesc(uint32_t index) {
    return (index < 2) ? &g_params[index] : nullptr;
}

int32_t Plugin_SetParamNumber(const char* param_id, float value) {
    if (!param_id) return QVX_E_INVALIDARG;
    if (std::strcmp(param_id, "hw_accel") == 0) {
        g_hwAccelMode.store(std::clamp(static_cast<int32_t>(std::lround(value)), 0, 2), std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "takeover_builtin") == 0) {
        g_takeoverBuiltin.store(value >= 0.5f, std::memory_order_release);
        return QVX_OK;
    }
    return QVX_S_FALSE;
}

const QVX_PluginHeader g_pluginHeader = {
    sizeof(QVX_PluginHeader),
    QVX_ABI_VERSION_CURRENT,
    kPluginId,
    "FFmpeg Media & HEIF Decoder",
    "QuickView Core Team",
    QVX_PLUGIN_VERSION_STR,
    QVX_FLAG_NONE,
    (1u << QVX_IFACE_DECODER),
    &Plugin_GetInterface,
    &Plugin_SetLanguage,
    &Plugin_GetParamCount,
    &Plugin_GetParamDesc,
    &Plugin_SetParamNumber,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr
};

} // namespace

extern "C" {

QVX_API bool qvx_init(const QVX_HostServices* host, const QVX_PluginHeader** out_header) {
    if (!host || !out_header || host->struct_size < QVX_HOST_SERVICES_V3_0_SIZE ||
        !host->alloc_buffer || !host->free_buffer) {
        return false;
    }
    g_host = host;
    {
        std::lock_guard<std::mutex> lock(g_tpMutex);
        g_tpShuttingDown = false;
    }
    av_log_set_level(AV_LOG_QUIET);

    if (!g_heifInitialized.exchange(true, std::memory_order_acq_rel)) {
        heif_init(nullptr);
        heif_register_decoder_plugin(&g_qvFfmpegHeifPlugin);
    }

    RebuildParamDescs();
    *out_header = &g_pluginHeader;
    return true;
}

QVX_API void qvx_shutdown(void) {
    ShutdownThreadpool();
    DrainCodecPool();
    ReleaseD3D11DeviceCtx();
    if (g_heifInitialized.exchange(false, std::memory_order_acq_rel)) {
        heif_deinit();
    }
    g_host = nullptr;
}

} // extern "C"
