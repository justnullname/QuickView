#include "fallback_internal.h"
#include "../pal_internal.h"
#include <windows.h>
#include <objidl.h>
#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace qv::pal::fallback {

namespace {

constexpr uint32_t kAldusKey = 0x9AC6CDD7u;
constexpr uint32_t kEmfSignature = 0x464D4520u;
constexpr int kHimetricPerInch = 2540;
constexpr uint32_t kMaxMetafileEdge = 8192u;
constexpr size_t kMaxGzipMetafileBytes = 64u * 1024u * 1024u;

// Minimal GDI+ Flat C API declarations (ZERO <gdiplus.h>, ZERO gdiplus.lib static import).
using GpStatus = int;
using GpBitmap = void;
using GpImage = void;
using GpMetafile = void;
using GpGraphics = void;
using ARGB = uint32_t;
constexpr GpStatus kGpOk = 0;
constexpr int kPixelFormat32bppPARGB = 0x000E200B;
constexpr uint32_t kImageLockModeRead = 1u;

struct GpStartupInput {
    uint32_t GdiplusVersion = 1;
    void*    DebugEventCallback = nullptr;
    BOOL     SuppressBackgroundThread = FALSE;
    BOOL     SuppressExternalCodecs = FALSE;
};

struct GpRect {
    int X = 0;
    int Y = 0;
    int Width = 0;
    int Height = 0;
};

struct GpBitmapData {
    uint32_t Width = 0;
    uint32_t Height = 0;
    int      Stride = 0;
    int      PixelFormat = 0;
    void*    Scan0 = nullptr;
    UINT_PTR Reserved = 0;
};

struct GdiplusFlatApi {
    HMODULE mod = nullptr;
    ULONG_PTR token = 0;
    bool ready = false;

    GpStatus(WINAPI* Startup)(ULONG_PTR*, const GpStartupInput*, void*) = nullptr;
    void(WINAPI* Shutdown)(ULONG_PTR) = nullptr;
    GpStatus(WINAPI* CreateMetafileFromStream)(IStream*, GpMetafile**) = nullptr;
    GpStatus(WINAPI* CreateMetafileFromEmf)(HENHMETAFILE, BOOL, GpMetafile**) = nullptr;
    GpStatus(WINAPI* DisposeImage)(GpImage*) = nullptr;
    GpStatus(WINAPI* GetImageWidth)(GpImage*, uint32_t*) = nullptr;
    GpStatus(WINAPI* GetImageHeight)(GpImage*, uint32_t*) = nullptr;
    GpStatus(WINAPI* CreateBitmapFromScan0)(int, int, int, int, uint8_t*, GpBitmap**) = nullptr;
    GpStatus(WINAPI* GetImageGraphicsContext)(GpImage*, GpGraphics**) = nullptr;
    GpStatus(WINAPI* DeleteGraphics)(GpGraphics*) = nullptr;
    GpStatus(WINAPI* GraphicsClear)(GpGraphics*, ARGB) = nullptr;
    GpStatus(WINAPI* SetSmoothingMode)(GpGraphics*, int) = nullptr;
    GpStatus(WINAPI* SetInterpolationMode)(GpGraphics*, int) = nullptr;
    GpStatus(WINAPI* SetPixelOffsetMode)(GpGraphics*, int) = nullptr;
    GpStatus(WINAPI* SetTextRenderingHint)(GpGraphics*, int) = nullptr;
    GpStatus(WINAPI* SetCompositingQuality)(GpGraphics*, int) = nullptr;
    GpStatus(WINAPI* DrawImageRectI)(GpGraphics*, GpImage*, int, int, int, int) = nullptr;
    GpStatus(WINAPI* BitmapLockBits)(GpBitmap*, const GpRect*, uint32_t, int, GpBitmapData*) = nullptr;
    GpStatus(WINAPI* BitmapUnlockBits)(GpBitmap*, GpBitmapData*) = nullptr;

    ~GdiplusFlatApi() {
        if (ready && token && Shutdown) {
            Shutdown(token);
        }
    }
};

template <typename Fn>
bool LoadGpProc(HMODULE m, const char* name, Fn& out) noexcept {
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(m, name)));
    return out != nullptr;
}

const GdiplusFlatApi& GetGdiplusApi() noexcept {
    static GdiplusFlatApi s_api;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE m = detail::LoadSysDll(L"gdiplus.dll");
        if (!m) return;
        s_api.mod = m;
        bool ok =
            LoadGpProc(m, "GdiplusStartup", s_api.Startup) &&
            LoadGpProc(m, "GdiplusShutdown", s_api.Shutdown) &&
            LoadGpProc(m, "GdipCreateMetafileFromStream", s_api.CreateMetafileFromStream) &&
            LoadGpProc(m, "GdipCreateMetafileFromEmf", s_api.CreateMetafileFromEmf) &&
            LoadGpProc(m, "GdipDisposeImage", s_api.DisposeImage) &&
            LoadGpProc(m, "GdipGetImageWidth", s_api.GetImageWidth) &&
            LoadGpProc(m, "GdipGetImageHeight", s_api.GetImageHeight) &&
            LoadGpProc(m, "GdipCreateBitmapFromScan0", s_api.CreateBitmapFromScan0) &&
            LoadGpProc(m, "GdipGetImageGraphicsContext", s_api.GetImageGraphicsContext) &&
            LoadGpProc(m, "GdipDeleteGraphics", s_api.DeleteGraphics) &&
            LoadGpProc(m, "GdipGraphicsClear", s_api.GraphicsClear) &&
            LoadGpProc(m, "GdipSetSmoothingMode", s_api.SetSmoothingMode) &&
            LoadGpProc(m, "GdipSetInterpolationMode", s_api.SetInterpolationMode) &&
            LoadGpProc(m, "GdipSetPixelOffsetMode", s_api.SetPixelOffsetMode) &&
            LoadGpProc(m, "GdipSetTextRenderingHint", s_api.SetTextRenderingHint) &&
            LoadGpProc(m, "GdipSetCompositingQuality", s_api.SetCompositingQuality) &&
            LoadGpProc(m, "GdipDrawImageRectI", s_api.DrawImageRectI) &&
            LoadGpProc(m, "GdipBitmapLockBits", s_api.BitmapLockBits) &&
            LoadGpProc(m, "GdipBitmapUnlockBits", s_api.BitmapUnlockBits);
        if (!ok) return;
        GpStartupInput input{};
        if (s_api.Startup(&s_api.token, &input, nullptr) == kGpOk) {
            s_api.ready = true;
        }
    });
    return s_api;
}

IStream* CreateMemStreamDynamic(const uint8_t* data, size_t size) noexcept {
    using PFN_SHCreateMemStream = IStream*(WINAPI*)(const BYTE*, UINT);
    static PFN_SHCreateMemStream s_fn = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE m = detail::LoadSysDll(L"shlwapi.dll");
        if (m) {
            s_fn = reinterpret_cast<PFN_SHCreateMemStream>(
                reinterpret_cast<void*>(::GetProcAddress(m, "SHCreateMemStream")));
        }
    });
    if (!s_fn || !data || size == 0 || size > 0xFFFFFFFFu) return nullptr;
    return s_fn(data, static_cast<UINT>(size));
}

uint16_t ReadLE16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8u));
}

uint32_t ReadLE32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
}

bool InflateGzipMetafile(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    out.clear();
    if (size < 2u || data[0] != 0x1Fu || data[1] != 0x8Bu) return false;
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 16) != Z_OK) return false;
    size_t off = 0;
    uint8_t buf[32768];
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        if (zs.avail_in == 0 && off < size) {
            const size_t feed = std::min<size_t>(size - off, 1u << 20);
            zs.next_in = const_cast<Bytef*>(data + off);
            zs.avail_in = static_cast<uInt>(feed);
            off += feed;
        }
        zs.next_out = buf;
        zs.avail_out = sizeof(buf);
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            inflateEnd(&zs);
            out.clear();
            return false;
        }
        const size_t got = sizeof(buf) - zs.avail_out;
        if (got > 0) {
            if (out.size() + got > kMaxGzipMetafileBytes) {
                inflateEnd(&zs);
                out.clear();
                return false;
            }
            out.insert(out.end(), buf, buf + got);
        } else if (zs.avail_in == 0 && off >= size && rc != Z_STREAM_END) {
            inflateEnd(&zs);
            out.clear();
            return false;
        }
    }
    inflateEnd(&zs);
    return !out.empty();
}

enum class MetaKind { None, Emf, Wmf };

MetaKind DetectMetafile(const uint8_t* data, size_t size) noexcept {
    if (!data) return MetaKind::None;
    if (size >= 44 && ReadLE32(data) == 1 && ReadLE32(data + 40) == kEmfSignature) {
        return MetaKind::Emf;
    }
    if (size >= 22 && ReadLE32(data) == kAldusKey) return MetaKind::Wmf;
    if (size >= 18) {
        const uint16_t type = ReadLE16(data);
        const uint16_t hdr = ReadLE16(data + 2);
        const uint16_t ver = ReadLE16(data + 4);
        if ((type == 1 || type == 2) && hdr >= 9 && (ver == 0x0100 || ver == 0x0300)) {
            return MetaKind::Wmf;
        }
    }
    return MetaKind::None;
}

HENHMETAFILE OpenHemfFromBuffer(const uint8_t* data, size_t size) noexcept {
    const MetaKind k = DetectMetafile(data, size);
    if (k == MetaKind::Emf) {
        return ::SetEnhMetaFileBits(static_cast<UINT>(size), data);
    }
    if (k == MetaKind::Wmf && size >= 22 && ReadLE32(data) == kAldusKey) {
        const int16_t l = static_cast<int16_t>(ReadLE16(data + 6));
        const int16_t t = static_cast<int16_t>(ReadLE16(data + 8));
        const int16_t r = static_cast<int16_t>(ReadLE16(data + 10));
        const int16_t b = static_cast<int16_t>(ReadLE16(data + 12));
        uint16_t inch = ReadLE16(data + 14);
        if (inch == 0) inch = 1440;
        METAFILEPICT mfp{};
        mfp.mm = MM_ANISOTROPIC;
        mfp.xExt = ::MulDiv(std::abs(r - l), kHimetricPerInch, inch);
        mfp.yExt = ::MulDiv(std::abs(b - t), kHimetricPerInch, inch);
        if (mfp.xExt <= 0) mfp.xExt = kHimetricPerInch;
        if (mfp.yExt <= 0) mfp.yExt = kHimetricPerInch;
        return ::SetWinMetaFileBits(static_cast<UINT>(size - 22), data + 22, nullptr, &mfp);
    }
    if (k == MetaKind::Wmf) {
        return ::SetWinMetaFileBits(static_cast<UINT>(size), data, nullptr, nullptr);
    }
    return nullptr;
}

void ChooseRasterDims(uint32_t logical_w, uint32_t logical_h, uint32_t max_edge,
                      uint32_t& out_w, uint32_t& out_h) noexcept {
    const uint32_t lw = std::max(1u, logical_w);
    const uint32_t lh = std::max(1u, logical_h);
    const uint32_t long_edge = std::max(lw, lh);
    float scale = 2.0f;
    if (long_edge < 2048u) scale = 2048.0f / static_cast<float>(long_edge);
    else if (long_edge >= 4096u) scale = 1.0f;
    else scale = 1.5f;
    scale = std::clamp(scale, 1.0f, 16.0f);

    uint32_t w = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(lw) * scale)));
    uint32_t h = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(lh) * scale)));
    const uint32_t cap = (max_edge > 0u) ? std::min(max_edge, kMaxMetafileEdge) : kMaxMetafileEdge;
    if (w > cap || h > cap) {
        const float s = std::min(static_cast<float>(cap) / static_cast<float>(w),
                                 static_cast<float>(cap) / static_cast<float>(h));
        w = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(w) * s)));
        h = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(h) * s)));
    }
    out_w = w;
    out_h = h;
}

bool RenderDualBgAlpha(const GdiplusFlatApi& gp, GpMetafile* mf, uint32_t w, uint32_t h,
                       qv::core::PixelFrame& out_frame) {
    GpBitmap* bmp_black = nullptr;
    GpBitmap* bmp_white = nullptr;
    if (gp.CreateBitmapFromScan0(static_cast<int>(w), static_cast<int>(h), 0,
                                 kPixelFormat32bppPARGB, nullptr, &bmp_black) != kGpOk || !bmp_black) {
        return false;
    }
    if (gp.CreateBitmapFromScan0(static_cast<int>(w), static_cast<int>(h), 0,
                                 kPixelFormat32bppPARGB, nullptr, &bmp_white) != kGpOk || !bmp_white) {
        gp.DisposeImage(bmp_black);
        return false;
    }

    auto draw_on_bg = [&](GpBitmap* bmp, ARGB bg) -> bool {
        GpGraphics* g = nullptr;
        if (gp.GetImageGraphicsContext(bmp, &g) != kGpOk || !g) return false;
        gp.GraphicsClear(g, bg);
        gp.SetSmoothingMode(g, 2);        // SmoothingModeHighQuality
        gp.SetInterpolationMode(g, 7);    // InterpolationModeHighQualityBicubic
        gp.SetPixelOffsetMode(g, 4);      // PixelOffsetModeHalf
        gp.SetTextRenderingHint(g, 3);    // TextRenderingHintAntiAliasGridFit
        gp.SetCompositingQuality(g, 2);   // CompositingQualityHighQuality
        const GpStatus st = gp.DrawImageRectI(g, mf, 0, 0, static_cast<int>(w), static_cast<int>(h));
        gp.DeleteGraphics(g);
        return st == kGpOk;
    };

    const bool ok_b = draw_on_bg(bmp_black, 0xFF000000u);
    const bool ok_w = ok_b && draw_on_bg(bmp_white, 0xFFFFFFFFu);
    if (!ok_w) {
        gp.DisposeImage(bmp_white);
        gp.DisposeImage(bmp_black);
        return false;
    }

    const GpRect rc{0, 0, static_cast<int>(w), static_cast<int>(h)};
    GpBitmapData db{}, dw{};
    if (gp.BitmapLockBits(bmp_black, &rc, kImageLockModeRead, kPixelFormat32bppPARGB, &db) != kGpOk) {
        gp.DisposeImage(bmp_white);
        gp.DisposeImage(bmp_black);
        return false;
    }
    if (gp.BitmapLockBits(bmp_white, &rc, kImageLockModeRead, kPixelFormat32bppPARGB, &dw) != kGpOk) {
        gp.BitmapUnlockBits(bmp_black, &db);
        gp.DisposeImage(bmp_white);
        gp.DisposeImage(bmp_black);
        return false;
    }

    auto frame = qv::core::AllocateBgra8Frame(w, h);
    if (!frame.IsValid()) {
        gp.BitmapUnlockBits(bmp_white, &dw);
        gp.BitmapUnlockBits(bmp_black, &db);
        gp.DisposeImage(bmp_white);
        gp.DisposeImage(bmp_black);
        return false;
    }

    bool has_alpha = false;
    const auto* sb = static_cast<const uint8_t*>(db.Scan0);
    const auto* sw = static_cast<const uint8_t*>(dw.Scan0);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* rb = sb + static_cast<size_t>(y) * static_cast<size_t>(db.Stride);
        const uint8_t* rw = sw + static_cast<size_t>(y) * static_cast<size_t>(dw.Stride);
        uint8_t* dst = frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride;
        for (uint32_t x = 0; x < w; ++x) {
            const int b0 = rb[x * 4u + 0u];
            const int g0 = rb[x * 4u + 1u];
            const int r0 = rb[x * 4u + 2u];
            const int max_diff = std::max({rw[x * 4u + 0u] - b0, rw[x * 4u + 1u] - g0, rw[x * 4u + 2u] - r0, 0});
            const int alpha = std::clamp(255 - max_diff, 0, 255);
            if (alpha == 0) {
                dst[x * 4u + 0u] = 0;
                dst[x * 4u + 1u] = 0;
                dst[x * 4u + 2u] = 0;
                dst[x * 4u + 3u] = 0;
                has_alpha = true;
            } else if (alpha == 255) {
                dst[x * 4u + 0u] = static_cast<uint8_t>(b0);
                dst[x * 4u + 1u] = static_cast<uint8_t>(g0);
                dst[x * 4u + 2u] = static_cast<uint8_t>(r0);
                dst[x * 4u + 3u] = 255u;
            } else {
                // Convert premultiplied black-matte RGB back to Straight BGRA8 (v7 invariant #1).
                dst[x * 4u + 0u] = static_cast<uint8_t>(std::min(255, (b0 * 255 + alpha / 2) / alpha));
                dst[x * 4u + 1u] = static_cast<uint8_t>(std::min(255, (g0 * 255 + alpha / 2) / alpha));
                dst[x * 4u + 2u] = static_cast<uint8_t>(std::min(255, (r0 * 255 + alpha / 2) / alpha));
                dst[x * 4u + 3u] = static_cast<uint8_t>(alpha);
                has_alpha = true;
            }
        }
    }

    gp.BitmapUnlockBits(bmp_white, &dw);
    gp.BitmapUnlockBits(bmp_black, &db);
    gp.DisposeImage(bmp_white);
    gp.DisposeImage(bmp_black);

    frame.color.has_alpha = has_alpha;
    frame.color.is_premultiplied = false;
    out_frame = std::move(frame);
    return true;
}

bool RenderFallbackGdiOpaque(HENHMETAFILE hemf, uint32_t w, uint32_t h,
                             qv::core::PixelFrame& out_frame) {
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(w);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(h);
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen = ::GetDC(nullptr);
    HDC mem = ::CreateCompatibleDC(screen);
    HBITMAP dib = ::CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem || !dib || !bits) {
        if (dib) ::DeleteObject(dib);
        if (mem) ::DeleteDC(mem);
        if (screen) ::ReleaseDC(nullptr, screen);
        return false;
    }

    HGDIOBJ old = ::SelectObject(mem, dib);
    RECT rc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    ::FillRect(mem, &rc, static_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH)));
    ::SetBkMode(mem, TRANSPARENT);
    const BOOL ok = ::PlayEnhMetaFile(mem, hemf, &rc);
    ::SelectObject(mem, old);
    ::DeleteDC(mem);
    if (screen) ::ReleaseDC(nullptr, screen);

    if (!ok) {
        ::DeleteObject(dib);
        return false;
    }

    auto frame = qv::core::AllocateBgra8Frame(w, h);
    if (!frame.IsValid()) {
        ::DeleteObject(dib);
        return false;
    }
    const auto* src = static_cast<const uint8_t*>(bits);
    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* dst = frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride;
        std::memcpy(dst, src + static_cast<size_t>(y) * row_bytes, row_bytes);
        for (uint32_t x = 0; x < w; ++x) dst[x * 4u + 3u] = 255u;
    }
    ::DeleteObject(dib);
    frame.color.has_alpha = false;
    frame.color.is_premultiplied = false;
    out_frame = std::move(frame);
    return true;
}

} // namespace

bool RasterizeMetafile(qv::core::IByteSource& src, uint32_t max_edge,
                       qv::core::PixelFrame& out_frame) {
    const uint64_t total = src.Size();
    if (total == 0 || total > kMaxGzipMetafileBytes) return false;

    std::vector<uint8_t> raw_storage;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (src.IsMapped()) {
        const auto view = src.MappedView();
        data = view.data();
        size = view.size();
    } else {
        raw_storage.resize(static_cast<size_t>(total));
        if (src.ReadAt(0, raw_storage) != raw_storage.size()) return false;
        data = raw_storage.data();
        size = raw_storage.size();
    }

    std::vector<uint8_t> inflated;
    if (size >= 2u && data[0] == 0x1Fu && data[1] == 0x8Bu) {
        if (!InflateGzipMetafile(data, size, inflated)) return false;
        data = inflated.data();
        size = inflated.size();
    }

    if (DetectMetafile(data, size) == MetaKind::None) return false;

    const auto& gp = GetGdiplusApi();
    if (gp.ready) {
        IStream* strm = CreateMemStreamDynamic(data, size);
        if (strm) {
            GpMetafile* mf = nullptr;
            const GpStatus st = gp.CreateMetafileFromStream(strm, &mf);
            strm->Release();
            if (st == kGpOk && mf) {
                uint32_t lw = 0, lh = 0;
                gp.GetImageWidth(mf, &lw);
                gp.GetImageHeight(mf, &lh);
                uint32_t rw = 0, rh = 0;
                ChooseRasterDims(lw ? lw : 512u, lh ? lh : 512u, max_edge, rw, rh);
                const bool ok = RenderDualBgAlpha(gp, mf, rw, rh, out_frame);
                gp.DisposeImage(mf);
                if (ok) return true;
            }
        }
    }

    HENHMETAFILE hemf = OpenHemfFromBuffer(data, size);
    if (!hemf) return false;
    ENHMETAHEADER hdr{};
    uint32_t lw = 512u, lh = 512u;
    if (::GetEnhMetaFileHeader(hemf, sizeof(hdr), &hdr) >= sizeof(ENHMETAHEADER)) {
        const int fw = hdr.rclFrame.right - hdr.rclFrame.left;
        const int fh = hdr.rclFrame.bottom - hdr.rclFrame.top;
        if (fw > 0 && fh > 0) {
            lw = static_cast<uint32_t>(std::max(1, ::MulDiv(fw, 96, kHimetricPerInch)));
            lh = static_cast<uint32_t>(std::max(1, ::MulDiv(fh, 96, kHimetricPerInch)));
        }
    }
    uint32_t rw = 0, rh = 0;
    ChooseRasterDims(lw, lh, max_edge, rw, rh);

    bool ok = false;
    if (gp.ready) {
        GpMetafile* mf = nullptr;
        if (gp.CreateMetafileFromEmf(hemf, FALSE, &mf) == kGpOk && mf) {
            ok = RenderDualBgAlpha(gp, mf, rw, rh, out_frame);
            gp.DisposeImage(mf);
        }
    }
    if (!ok) {
        ok = RenderFallbackGdiOpaque(hemf, rw, rh, out_frame);
    }
    ::DeleteEnhMetaFile(hemf);
    return ok;
}

} // namespace qv::pal::fallback
