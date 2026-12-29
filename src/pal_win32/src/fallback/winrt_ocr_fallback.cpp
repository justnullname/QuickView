#include "fallback_internal.h"
#include "../pal_internal.h"
#include <windows.h>
#include <roapi.h>
#include <robuffer.h>
#include <windows.graphics.imaging.h>
#include <windows.media.ocr.h>
#include <windows.storage.streams.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace qv::pal::fallback {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
namespace OcrAbi = ABI::Windows::Media::Ocr;
namespace ImgAbi = ABI::Windows::Graphics::Imaging;
namespace StreamsAbi = ABI::Windows::Storage::Streams;
namespace FoundAbi = ABI::Windows::Foundation;
namespace GlobAbi = ABI::Windows::Globalization;

constexpr uint32_t kMinOcrDim = 64u;
constexpr uint32_t kTileTriggerDim = 2600u;
constexpr uint32_t kMaxTiles = 12u;
constexpr uint32_t kTileOverlapPx = 120u;
constexpr uint32_t kOcrTimeoutMs = 30000u;

struct OcrDynamicApi {
    bool ready = false;
    HRESULT(WINAPI* CoGetApartmentType)(APTTYPE*, APTTYPEQUALIFIER*) = nullptr;
    HRESULT(WINAPI* RoInitialize)(RO_INIT_TYPE) = nullptr;
    void(WINAPI* RoUninitialize)() = nullptr;
    HRESULT(WINAPI* RoGetActivationFactory)(HSTRING, REFIID, void**) = nullptr;
    HRESULT(WINAPI* WindowsCreateStringReference)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*) = nullptr;
    PCWSTR(WINAPI* WindowsGetStringRawBuffer)(HSTRING, UINT32*) = nullptr;
    HRESULT(WINAPI* WindowsDeleteString)(HSTRING) = nullptr;
};

template <typename Fn>
bool LoadProc(HMODULE m, const char* name, Fn& out) noexcept {
    if (!m) return false;
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(m, name)));
    return out != nullptr;
}

const OcrDynamicApi& GetOcrApi() noexcept {
    static OcrDynamicApi s_api;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE ole = detail::LoadSysDll(L"ole32.dll");
        HMODULE combase = detail::LoadSysDll(L"combase.dll");
        s_api.ready =
            LoadProc(ole, "CoGetApartmentType", s_api.CoGetApartmentType) &&
            LoadProc(combase, "RoInitialize", s_api.RoInitialize) &&
            LoadProc(combase, "RoUninitialize", s_api.RoUninitialize) &&
            LoadProc(combase, "RoGetActivationFactory", s_api.RoGetActivationFactory) &&
            LoadProc(combase, "WindowsCreateStringReference", s_api.WindowsCreateStringReference) &&
            LoadProc(combase, "WindowsGetStringRawBuffer", s_api.WindowsGetStringRawBuffer) &&
            LoadProc(combase, "WindowsDeleteString", s_api.WindowsDeleteString);
    });
    return s_api;
}

class MtaGuard {
public:
    explicit MtaGuard(const OcrDynamicApi& api) noexcept : api_(api) {
        APTTYPE apt = APTTYPE_CURRENT;
        APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
        if (SUCCEEDED(api_.CoGetApartmentType(&apt, &qual))) {
            if (apt == APTTYPE_MAINSTA || apt == APTTYPE_STA) { sta_ = true; return; }
            if (apt == APTTYPE_MTA) { already_ = true; return; }
        }
        hr_ = api_.RoInitialize(RO_INIT_MULTITHREADED);
        if (hr_ == RPC_E_CHANGED_MODE) {
            if (SUCCEEDED(api_.CoGetApartmentType(&apt, &qual)) && (apt == APTTYPE_MTA || apt == APTTYPE_NA)) {
                already_ = true;
            } else {
                sta_ = true;
            }
        }
    }
    ~MtaGuard() { if (!already_ && SUCCEEDED(hr_)) api_.RoUninitialize(); }
    bool Ok() const noexcept { return !sta_ && (already_ || SUCCEEDED(hr_)); }

private:
    const OcrDynamicApi& api_;
    HRESULT hr_ = E_FAIL;
    bool sta_ = false;
    bool already_ = false;
};

// Zero-copy IBuffer wrapper exposing raw BGRA8 memory to WinRT SoftwareBitmap (no WRL RuntimeClass / RoOriginateError).
class MemoryIBuffer final : public StreamsAbi::IBuffer, public Windows::Storage::Streams::IBufferByteAccess {
public:
    MemoryIBuffer(uint8_t* ptr, UINT32 size) noexcept : ptr_(ptr), size_(size) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IInspectable) || riid == __uuidof(StreamsAbi::IBuffer)) {
            *ppv = static_cast<StreamsAbi::IBuffer*>(this);
        } else if (riid == __uuidof(Windows::Storage::Streams::IBufferByteAccess)) {
            *ppv = static_cast<Windows::Storage::Streams::IBufferByteAccess*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG* iidCount, IID** iids) override {
        if (iidCount) *iidCount = 0u;
        if (iids) *iids = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* className) override {
        if (className) *className = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* trustLevel) override {
        if (trustLevel) *trustLevel = BaseTrust;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Capacity(UINT32* value) override {
        if (!value) return E_POINTER;
        *value = size_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Length(UINT32* value) override {
        if (!value) return E_POINTER;
        *value = size_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Length(UINT32) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Buffer(byte** value) override {
        if (!value) return E_POINTER;
        *value = ptr_;
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1u};
    uint8_t*           ptr_ = nullptr;
    UINT32             size_ = 0u;
};

struct WaitState {
    std::atomic<uint32_t> refs{1u};
    HANDLE                evt = nullptr;
    std::atomic<HRESULT>  hr{E_FAIL};
    void AddRef() noexcept { refs.fetch_add(1u, std::memory_order_relaxed); }
    void Release() noexcept {
        if (refs.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
            if (evt) ::CloseHandle(evt);
            delete this;
        }
    }
};

struct WaitPtr {
    WaitState* p = nullptr;
    explicit WaitPtr(WaitState* s) noexcept : p(s) {}
    WaitPtr(const WaitPtr& o) noexcept : p(o.p) { if (p) p->AddRef(); }
    WaitPtr(WaitPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
    WaitPtr& operator=(const WaitPtr&) = delete;
    ~WaitPtr() { if (p) p->Release(); }
};

HRESULT AwaitOcrOp(__FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult* op,
                   OcrAbi::IOcrResult** out_res) {
    if (!op || !out_res) return E_INVALIDARG;
    *out_res = nullptr;
    HANDLE evt = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!evt) return E_OUTOFMEMORY;
    auto* raw = new (std::nothrow) WaitState{};
    if (!raw) { ::CloseHandle(evt); return E_OUTOFMEMORY; }
    raw->evt = evt;
    WaitPtr st(raw);
    auto h = Callback<__FIAsyncOperationCompletedHandler_1_Windows__CMedia__COcr__COcrResult>(
        [st](__FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult*, AsyncStatus status) -> HRESULT {
            st.p->hr.store(status == Completed ? S_OK : (status == Canceled ? E_ABORT : E_FAIL),
                           std::memory_order_release);
            if (st.p->evt) ::SetEvent(st.p->evt);
            return S_OK;
        });
    if (!h) return E_OUTOFMEMORY;
    HRESULT hr = op->put_Completed(h.Get());
    if (FAILED(hr)) return hr;
    if (::WaitForSingleObject(raw->evt, kOcrTimeoutMs) != WAIT_OBJECT_0) {
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    if (FAILED(raw->hr.load(std::memory_order_acquire))) return raw->hr.load(std::memory_order_acquire);
    return op->GetResults(out_res);
}

std::string HStringToUtf8(const OcrDynamicApi& api, HSTRING hs) {
    if (!hs) return {};
    UINT32 len = 0u;
    PCWSTR raw = api.WindowsGetStringRawBuffer(hs, &len);
    std::string out = (raw && len > 0u) ? Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(raw), len)) : std::string{};
    (void)api.WindowsDeleteString(hs);
    return out;
}

bool ContainsCjk(std::string_view s) noexcept {
    for (size_t i = 0; i + 2u < s.size(); ++i) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        if (b0 >= 0xE3u && b0 <= 0xE9u) return true;
    }
    return false;
}

struct TileRect { uint32_t x, y, w, h; };

std::vector<TileRect> BuildAdaptiveTiles(uint32_t w, uint32_t h) {
    if (w <= kTileTriggerDim && h <= kTileTriggerDim) return {{0u, 0u, w, h}};
    uint32_t cols = std::max(1u, (w + kTileTriggerDim - 1u) / kTileTriggerDim);
    uint32_t rows = std::max(1u, (h + kTileTriggerDim - 1u) / kTileTriggerDim);
    while (cols * rows > kMaxTiles && (cols > 1u || rows > 1u)) {
        if (cols >= rows && cols > 1u) --cols;
        else if (rows > 1u) --rows;
    }
    const uint32_t step_x = (w + cols - 1u) / cols;
    const uint32_t step_y = (h + rows - 1u) / rows;
    std::vector<TileRect> tiles;
    for (uint32_t r = 0u; r < rows; ++r) {
        for (uint32_t c = 0u; c < cols; ++c) {
            const uint32_t x0 = (c * step_x > kTileOverlapPx) ? (c * step_x - kTileOverlapPx) : 0u;
            const uint32_t y0 = (r * step_y > kTileOverlapPx) ? (r * step_y - kTileOverlapPx) : 0u;
            const uint32_t x1 = std::min(w, (c + 1u) * step_x + kTileOverlapPx);
            const uint32_t y1 = std::min(h, (r + 1u) * step_y + kTileOverlapPx);
            tiles.push_back({x0, y0, x1 - x0, y1 - y0});
        }
    }
    return tiles;
}

bool CreateOcrEngine(const OcrDynamicApi& api, std::string_view lang_hint, ComPtr<OcrAbi::IOcrEngine>& out_eng) {
    HSTRING_HEADER hdr{};
    HSTRING cls = nullptr;
    constexpr wchar_t kCls[] = L"Windows.Media.Ocr.OcrEngine";
    if (FAILED(api.WindowsCreateStringReference(kCls, static_cast<UINT32>(std::size(kCls) - 1), &hdr, &cls))) {
        return false;
    }
    ComPtr<OcrAbi::IOcrEngineStatics> statics;
    if (FAILED(api.RoGetActivationFactory(cls, IID_PPV_ARGS(&statics))) || !statics) return false;
    if (!lang_hint.empty() && lang_hint != "auto") {
        const std::u16string l16 = Utf8ToUtf16(lang_hint);
        HSTRING_HEADER lhdr{}, ghdr{};
        HSTRING lhs = nullptr, gcls = nullptr;
        constexpr wchar_t kLangCls[] = L"Windows.Globalization.Language";
        if (SUCCEEDED(api.WindowsCreateStringReference(reinterpret_cast<PCWSTR>(l16.c_str()), static_cast<UINT32>(l16.size()), &lhdr, &lhs)) &&
            SUCCEEDED(api.WindowsCreateStringReference(kLangCls, static_cast<UINT32>(std::size(kLangCls) - 1), &ghdr, &gcls))) {
            ComPtr<GlobAbi::ILanguageFactory> lfac;
            ComPtr<GlobAbi::ILanguage> lang;
            if (SUCCEEDED(api.RoGetActivationFactory(gcls, IID_PPV_ARGS(&lfac))) && lfac &&
                SUCCEEDED(lfac->CreateLanguage(lhs, &lang)) && lang) {
                (void)statics->TryCreateFromLanguage(lang.Get(), &out_eng);
            }
        }
    }
    if (!out_eng) (void)statics->TryCreateFromUserProfileLanguages(&out_eng);
    return out_eng != nullptr;
}

bool RunSingleTile(const OcrDynamicApi& api, OcrAbi::IOcrEngine* eng,
                   ImgAbi::ISoftwareBitmapFactory* bmp_fac,
                   const qv::core::PixelFrame& bgra, const TileRect& tr,
                   qv::core::OcrDocument& io_doc) {
    const uint32_t pad_w = std::max(kMinOcrDim, tr.w);
    const uint32_t pad_h = std::max(kMinOcrDim, tr.h);
    std::vector<uint8_t> tight(static_cast<size_t>(pad_w) * pad_h * 4u, 0u);
    const uint32_t row_bytes = tr.w * 4u;
    for (uint32_t y = 0u; y < tr.h; ++y) {
        std::memcpy(tight.data() + static_cast<size_t>(y) * pad_w * 4u,
                    bgra.planes[0].ptr + static_cast<size_t>(tr.y + y) * bgra.planes[0].stride + static_cast<size_t>(tr.x) * 4u,
                    row_bytes);
    }
    ComPtr<StreamsAbi::IBuffer> buf;
    buf.Attach(new (std::nothrow) MemoryIBuffer(tight.data(), static_cast<UINT32>(tight.size())));
    if (!buf) return false;
    ComPtr<ImgAbi::ISoftwareBitmap> bmp;
    if (FAILED(bmp_fac->CreateWithAlpha(ImgAbi::BitmapPixelFormat_Bgra8, static_cast<INT32>(pad_w),
                                        static_cast<INT32>(pad_h), ImgAbi::BitmapAlphaMode_Ignore, &bmp)) || !bmp) {
        return false;
    }
    if (FAILED(bmp->CopyFromBuffer(buf.Get()))) return false;
    ComPtr<__FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult> op;
    if (FAILED(eng->RecognizeAsync(bmp.Get(), &op)) || !op) return false;
    ComPtr<OcrAbi::IOcrResult> res;
    if (FAILED(AwaitOcrOp(op.Get(), &res)) || !res) return false;

    ComPtr<__FIVectorView_1_Windows__CMedia__COcr__COcrLine> lines;
    if (FAILED(res->get_Lines(&lines)) || !lines) return false;
    UINT32 lcount = 0u;
    (void)lines->get_Size(&lcount);
    const float inv_w = 1.0f / static_cast<float>(std::max(1u, bgra.width));
    const float inv_h = 1.0f / static_cast<float>(std::max(1u, bgra.height));

    for (UINT32 li = 0u; li < lcount; ++li) {
        ComPtr<OcrAbi::IOcrLine> line;
        if (FAILED(lines->GetAt(li, &line)) || !line) continue;
        ComPtr<__FIVectorView_1_Windows__CMedia__COcr__COcrWord> words;
        if (FAILED(line->get_Words(&words)) || !words) continue;
        UINT32 wcount = 0u;
        (void)words->get_Size(&wcount);
        if (wcount == 0u) continue;

        qv::core::OcrLine ol{};
        ol.token_start = static_cast<uint32_t>(io_doc.tokens.size());
        ol.utf8_offset = static_cast<uint32_t>(io_doc.utf8_pool.size());
        float lminx = 1.0f, lminy = 1.0f, lmaxx = 0.0f, lmaxy = 0.0f;
        std::string line_text;

        for (UINT32 wi = 0u; wi < wcount; ++wi) {
            ComPtr<OcrAbi::IOcrWord> word;
            if (FAILED(words->GetAt(wi, &word)) || !word) continue;
            HSTRING wtxt = nullptr;
            if (FAILED(word->get_Text(&wtxt))) continue;
            const std::string u8 = HStringToUtf8(api, wtxt);
            FoundAbi::Rect rc{};
            (void)word->get_BoundingRect(&rc);
            if (u8.empty()) continue;

            qv::core::OcrToken ot{};
            const float x0 = std::clamp((static_cast<float>(tr.x) + rc.X) * inv_w, 0.0f, 1.0f);
            const float y0 = std::clamp((static_cast<float>(tr.y) + rc.Y) * inv_h, 0.0f, 1.0f);
            const float x1 = std::clamp((static_cast<float>(tr.x) + rc.X + rc.Width) * inv_w, 0.0f, 1.0f);
            const float y1 = std::clamp((static_cast<float>(tr.y) + rc.Y + rc.Height) * inv_h, 0.0f, 1.0f);
            ot.quad.x[0] = x0; ot.quad.x[1] = x1; ot.quad.x[2] = x1; ot.quad.x[3] = x0;
            ot.quad.y[0] = y0; ot.quad.y[1] = y0; ot.quad.y[2] = y1; ot.quad.y[3] = y1;
            ot.quad.RecomputeBounds();
            lminx = std::min(lminx, x0); lminy = std::min(lminy, y0);
            lmaxx = std::max(lmaxx, x1); lmaxy = std::max(lmaxy, y1);
            ot.utf8_offset = static_cast<uint32_t>(io_doc.utf8_pool.size());
            ot.utf8_len = static_cast<uint32_t>(u8.size());
            ot.space_after = (wi + 1u < wcount && !ContainsCjk(u8)) ? 1u : 0u;
            io_doc.utf8_pool.append(u8);
            if (!line_text.empty() && !ContainsCjk(u8)) line_text.push_back(' ');
            line_text.append(u8);
            io_doc.tokens.push_back(ot);
            ++ol.token_count;
        }
        if (ol.token_count == 0u) continue;
        // Deduplicate lines heavily overlapping an already emitted tile line.
        const float cx = (lminx + lmaxx) * 0.5f, cy = (lminy + lmaxy) * 0.5f;
        bool dup = false;
        for (const auto& prev : io_doc.lines) {
            if (prev.quad.ContainsPoint(cx, cy) && io_doc.LineText(static_cast<size_t>(&prev - io_doc.lines.data())) == line_text) {
                dup = true; break;
            }
        }
        if (dup) {
            io_doc.tokens.resize(ol.token_start);
            io_doc.utf8_pool.resize(ol.utf8_offset);
            continue;
        }
        ol.utf8_len = static_cast<uint32_t>(io_doc.utf8_pool.size()) - ol.utf8_offset;
        ol.quad.x[0] = lminx; ol.quad.x[1] = lmaxx; ol.quad.x[2] = lmaxx; ol.quad.x[3] = lminx;
        ol.quad.y[0] = lminy; ol.quad.y[1] = lminy; ol.quad.y[2] = lmaxy; ol.quad.y[3] = lmaxy;
        ol.quad.RecomputeBounds();
        ol.flags = qv::core::IsSafeHttpUrl(line_text) ? QVX_TEXT_FLAG_URL : QVX_TEXT_FLAG_NONE;
        io_doc.lines.push_back(ol);
    }
    return true;
}

} // namespace

bool RecognizeOcrWinRt(const qv::core::PixelFrame& bgra,
                       std::string_view lang_hint,
                       const bool* cancel_flag,
                       qv::core::OcrDocument& out_doc) {
    out_doc.Clear();
    if (!bgra.IsValid() || bgra.format != qv::core::PixelFormat::BGRA8 || !bgra.planes[0].ptr) return false;
    if (cancel_flag && *cancel_flag) return false;
    const auto& api = GetOcrApi();
    if (!api.ready) return false;
    MtaGuard mta(api);
    if (!mta.Ok()) return false; // Never call WinRT OCR from UI STA thread!

    ComPtr<OcrAbi::IOcrEngine> eng;
    if (!CreateOcrEngine(api, lang_hint, eng)) return false;

    HSTRING_HEADER bhdr{};
    HSTRING bcls = nullptr;
    constexpr wchar_t kBmpCls[] = L"Windows.Graphics.Imaging.SoftwareBitmap";
    if (FAILED(api.WindowsCreateStringReference(kBmpCls, static_cast<UINT32>(std::size(kBmpCls) - 1), &bhdr, &bcls))) {
        return false;
    }
    ComPtr<ImgAbi::ISoftwareBitmapFactory> bmp_fac;
    if (FAILED(api.RoGetActivationFactory(bcls, IID_PPV_ARGS(&bmp_fac))) || !bmp_fac) return false;

    out_doc.engine_tag = "winrt";
    const auto tiles = BuildAdaptiveTiles(bgra.width, bgra.height);
    for (const auto& t : tiles) {
        if (cancel_flag && *cancel_flag) { out_doc.Clear(); return false; }
        (void)RunSingleTile(api, eng.Get(), bmp_fac.Get(), bgra, t, out_doc);
    }
    return !out_doc.Empty();
}

} // namespace qv::pal::fallback
