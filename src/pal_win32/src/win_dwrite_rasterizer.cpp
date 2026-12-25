#include "qv_pal/platform.h"
#include "pal_internal.h"
#include <windows.h>
#include <dwrite.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace qv::pal::detail {

namespace {

using PFN_DWriteCreateFactory = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

// Option B (zero-hash): 1-slot MRU + 64-slot SoA AddRef pin table + monotonic non-reusable ID.
// Prevents DirectWrite internal LRU eviction and heap address reuse from aliasing different fonts
// inside GlyphIconAtlas (low 32-bit IDs also keep bit 63 = 0, disjoint from vector icon hashes).
struct FontPinCache {
    static constexpr uint32_t kMaxSlots = 64u;
    IDWriteFontFace* faces[kMaxSlots]{};
    uint32_t         ids[kMaxSlots]{};
    uint32_t         count = 0u;
    uint32_t         next_id = 1u;
    uint32_t         evict_cursor = 0u;
    IDWriteFontFace* last_face = nullptr;
    uint32_t         last_id = 0u;

    void Clear() noexcept {
        for (uint32_t i = 0u; i < count; ++i) {
            if (faces[i]) {
                faces[i]->Release();
                faces[i] = nullptr;
            }
            ids[i] = 0u;
        }
        count = 0u;
        evict_cursor = 0u;
        last_face = nullptr;
        last_id = 0u;
    }

    uint64_t ResolveId(IDWriteFontFace* face) noexcept {
        if (!face) return 0u;
        if (face == last_face) return static_cast<uint64_t>(last_id);
        for (uint32_t i = 0u; i < count; ++i) {
            if (faces[i] == face) {
                last_face = face;
                last_id = ids[i];
                return static_cast<uint64_t>(last_id);
            }
        }
        face->AddRef();
        const uint32_t id = next_id++;
        if (next_id == 0u) next_id = 1u;
        if (count < kMaxSlots) {
            faces[count] = face;
            ids[count] = id;
            ++count;
        } else {
            const uint32_t slot = evict_cursor;
            evict_cursor = (evict_cursor + 1u) % kMaxSlots;
            if (faces[slot]) {
                if (faces[slot] == last_face) {
                    last_face = nullptr;
                    last_id = 0u;
                }
                faces[slot]->Release();
            }
            faces[slot] = face;
            ids[slot] = id;
        }
        last_face = face;
        last_id = id;
        return static_cast<uint64_t>(id);
    }
};

// Small ring cache of invisible/empty-bounds glyphs (e.g. spaces) so steady-state frames skip
// CreateGlyphRunAnalysis without polluting GlyphIconAtlas entries.
struct EmptyGlyphCache {
    static constexpr uint32_t kMaxSlots = 32u;
    uint64_t keys[kMaxSlots]{};
    uint32_t count = 0u;
    uint32_t cursor = 0u;

    static uint64_t Pack(uint64_t font_id, uint32_t glyph_id) noexcept {
        return (static_cast<uint64_t>(static_cast<uint32_t>(font_id)) << 32u) |
               static_cast<uint64_t>(glyph_id);
    }

    bool Contains(uint64_t font_id, uint32_t glyph_id) const noexcept {
        const uint64_t k = Pack(font_id, glyph_id);
        for (uint32_t i = 0u; i < count; ++i) {
            if (keys[i] == k) return true;
        }
        return false;
    }

    void Insert(uint64_t font_id, uint32_t glyph_id) noexcept {
        const uint64_t k = Pack(font_id, glyph_id);
        for (uint32_t i = 0u; i < count; ++i) {
            if (keys[i] == k) return;
        }
        if (count < kMaxSlots) {
            keys[count++] = k;
        } else {
            keys[cursor] = k;
            cursor = (cursor + 1u) % kMaxSlots;
        }
    }
};

class GlyphCollectorRenderer final : public IDWriteTextRenderer {
public:
    using TryHitFn = qv::rhi::IGlyphRasterizer::TryHitCachedGlyphFn;
    using EmitFn = void (*)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                            float x_px, float y_px, const qv::rhi::GlyphBitmapOut& bmp);

    GlyphCollectorRenderer(IDWriteFactory* factory, FontPinCache& font_pins,
                           EmptyGlyphCache& empty_glyphs,
                           TryHitFn try_hit_fn, EmitFn fn, void* ctx,
                           std::vector<uint8_t>& rgb_scratch,
                           std::vector<uint8_t>& alpha_scratch) noexcept
        : factory_(factory), font_pins_(font_pins), empty_glyphs_(empty_glyphs),
          try_hit_fn_(try_hit_fn), fn_(fn), ctx_(ctx),
          rgb_scratch_(rgb_scratch), alpha_scratch_(alpha_scratch) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return 1u; }
    ULONG STDMETHODCALLTYPE Release() override { return 1u; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
            riid == __uuidof(IDWriteTextRenderer)) {
            *ppv = static_cast<IDWriteTextRenderer*>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* is_disabled) override {
        if (is_disabled) *is_disabled = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* transform) override {
        if (!transform) return E_POINTER;
        *transform = DWRITE_MATRIX{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixels_per_dip) override {
        if (pixels_per_dip) *pixels_per_dip = 1.0f;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(
        void*,
        FLOAT baseline_x,
        FLOAT baseline_y,
        DWRITE_MEASURING_MODE measuring_mode,
        const DWRITE_GLYPH_RUN* run,
        const DWRITE_GLYPH_RUN_DESCRIPTION*,
        IUnknown*) override {
        if (!factory_ || !fn_ || !run || !run->fontFace || run->glyphCount == 0) {
            return S_OK;
        }

        const uint64_t font_hash = font_pins_.ResolveId(run->fontFace);
        float pen_x = baseline_x;

        for (UINT32 i = 0; i < run->glyphCount; ++i) {
            const UINT16 gid = run->glyphIndices ? run->glyphIndices[i] : 0u;
            const FLOAT adv = run->glyphAdvances ? run->glyphAdvances[i] : 0.0f;
            const DWRITE_GLYPH_OFFSET off = run->glyphOffsets
                                                ? run->glyphOffsets[i]
                                                : DWRITE_GLYPH_OFFSET{0.0f, 0.0f};

            const float gx = pen_x + off.advanceOffset;
            const float gy = baseline_y - off.ascenderOffset;
            pen_x += adv;

            if (empty_glyphs_.Contains(font_hash, gid)) {
                continue;
            }
            if (try_hit_fn_ && try_hit_fn_(ctx_, font_hash, gid, gx, gy)) {
                continue;
            }

            DWRITE_GLYPH_RUN single{};
            single.fontFace = run->fontFace;
            single.fontEmSize = run->fontEmSize;
            single.glyphCount = 1u;
            single.glyphIndices = &gid;
            single.glyphAdvances = &adv;
            single.glyphOffsets = nullptr;
            single.isSideways = run->isSideways;
            single.bidiLevel = run->bidiLevel;

            IDWriteGlyphRunAnalysis* analysis = nullptr;
            const HRESULT hr = factory_->CreateGlyphRunAnalysis(
                &single, 1.0f, nullptr,
                DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                measuring_mode,
                0.0f, 0.0f,
                &analysis);
            if (FAILED(hr) || !analysis) continue;

            RECT bounds{};
            DWRITE_TEXTURE_TYPE tex_type = DWRITE_TEXTURE_CLEARTYPE_3x1;
            if (FAILED(analysis->GetAlphaTextureBounds(tex_type, &bounds)) ||
                bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
                tex_type = DWRITE_TEXTURE_ALIASED_1x1;
                if (FAILED(analysis->GetAlphaTextureBounds(tex_type, &bounds)) ||
                    bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
                    empty_glyphs_.Insert(font_hash, gid);
                    analysis->Release();
                    continue;
                }
            }

            const uint32_t w = static_cast<uint32_t>(bounds.right - bounds.left);
            const uint32_t h = static_cast<uint32_t>(bounds.bottom - bounds.top);
            if (tex_type == DWRITE_TEXTURE_CLEARTYPE_3x1) {
                const size_t rgb_bytes = static_cast<size_t>(w) * h * 3u;
                rgb_scratch_.resize(rgb_bytes);
                if (SUCCEEDED(analysis->CreateAlphaTexture(tex_type, &bounds,
                                                           rgb_scratch_.data(),
                                                           static_cast<UINT32>(rgb_bytes)))) {
                    alpha_scratch_.resize(static_cast<size_t>(w) * h);
                    for (size_t px = 0; px < static_cast<size_t>(w) * h; ++px) {
                        const uint32_t r = rgb_scratch_[px * 3u + 0u];
                        const uint32_t g = rgb_scratch_[px * 3u + 1u];
                        const uint32_t b = rgb_scratch_[px * 3u + 2u];
                        // Weighted subpixel luminance collapse -> smooth grayscale coverage
                        alpha_scratch_[px] = static_cast<uint8_t>((r * 77u + g * 150u + b * 29u + 128u) >> 8u);
                    }
                    qv::rhi::GlyphBitmapOut out{};
                    out.width = w;
                    out.height = h;
                    out.stride = w;
                    out.bearing_x = static_cast<float>(bounds.left);
                    out.bearing_y = static_cast<float>(bounds.top);
                    out.is_cleartype_rgb = false;
                    out.pixels = alpha_scratch_.data();
                    fn_(ctx_, font_hash, gid, gx, gy, out);
                }
            } else {
                const size_t a_bytes = static_cast<size_t>(w) * h;
                alpha_scratch_.resize(a_bytes);
                if (SUCCEEDED(analysis->CreateAlphaTexture(tex_type, &bounds,
                                                           alpha_scratch_.data(),
                                                           static_cast<UINT32>(a_bytes)))) {
                    qv::rhi::GlyphBitmapOut out{};
                    out.width = w;
                    out.height = h;
                    out.stride = w;
                    out.bearing_x = static_cast<float>(bounds.left);
                    out.bearing_y = static_cast<float>(bounds.top);
                    out.is_cleartype_rgb = false;
                    out.pixels = alpha_scratch_.data();
                    fn_(ctx_, font_hash, gid, gx, gy, out);
                }
            }
            analysis->Release();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(
        void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(
        void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(
        void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

private:
    IDWriteFactory*       factory_ = nullptr;
    FontPinCache&         font_pins_;
    EmptyGlyphCache&      empty_glyphs_;
    TryHitFn              try_hit_fn_ = nullptr;
    EmitFn                fn_ = nullptr;
    void*                 ctx_ = nullptr;
    std::vector<uint8_t>& rgb_scratch_;
    std::vector<uint8_t>& alpha_scratch_;
};

class Win32DWriteRasterizer final : public qv::rhi::IGlyphRasterizer {
public:
    ~Win32DWriteRasterizer() override {
        font_pins_.Clear();
        for (auto& c : format_cache_) {
            if (c.fmt) c.fmt->Release();
        }
        format_cache_.clear();
        if (factory_) {
            factory_->Release();
            factory_ = nullptr;
        }
    }

    bool RasterizeTextLayout(
        std::string_view utf8_text, float max_w_dip, float max_h_dip,
        float font_size_dip, std::string_view locale_bcp47, bool bold,
        void (*on_glyph)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                         float x_px, float y_px, const qv::rhi::GlyphBitmapOut& bmp),
        void* ctx) override {
        return RasterizeTextLayoutCached(utf8_text, max_w_dip, max_h_dip,
                                         font_size_dip, locale_bcp47, bold,
                                         nullptr, on_glyph, ctx);
    }

    bool RasterizeTextLayoutCached(
        std::string_view utf8_text, float max_w_dip, float max_h_dip,
        float font_size_dip, std::string_view locale_bcp47, bool bold,
        TryHitCachedGlyphFn try_hit_cached,
        void (*on_glyph)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                         float x_px, float y_px, const qv::rhi::GlyphBitmapOut& bmp),
        void* ctx) override {
        if (utf8_text.empty() || !on_glyph || font_size_dip <= 0.0f) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!EnsureFactoryLocked()) return false;

        const bool is_mono = (locale_bcp47 == "mono" ||
                              (locale_bcp47.size() >= 5 && locale_bcp47.substr(0, 5) == "mono;"));
        IDWriteTextFormat* fmt = GetOrCreateFormatLocked(font_size_dip, bold, is_mono, locale_bcp47);
        if (!fmt) return false;

        const std::u16string wtext = Utf8ToUtf16(utf8_text);
        if (wtext.empty()) return false;

        IDWriteTextLayout* layout = nullptr;
        const float w_lim = (max_w_dip > 1.0f) ? max_w_dip : 4096.0f;
        const float h_lim = (max_h_dip > 1.0f) ? max_h_dip : 1024.0f;
        if (FAILED(factory_->CreateTextLayout(
                reinterpret_cast<const wchar_t*>(wtext.c_str()),
                static_cast<UINT32>(wtext.size()),
                fmt, w_lim, h_lim, &layout)) || !layout) {
            return false;
        }

        GlyphCollectorRenderer renderer(factory_, font_pins_, empty_glyphs_,
                                        try_hit_cached, on_glyph, ctx,
                                        rgb_scratch_, alpha_scratch_);
        const HRESULT hr = layout->Draw(nullptr, &renderer, 0.0f, 0.0f);
        layout->Release();
        return SUCCEEDED(hr);
    }

    float MeasureTextWidthDip(
        std::string_view utf8_text, float font_size_dip,
        std::string_view locale_bcp47, bool bold) override {
        if (utf8_text.empty() || font_size_dip <= 0.0f) return 0.0f;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!EnsureFactoryLocked()) return 0.0f;

        const bool is_mono = (locale_bcp47 == "mono" ||
                              (locale_bcp47.size() >= 5 && locale_bcp47.substr(0, 5) == "mono;"));
        IDWriteTextFormat* fmt = GetOrCreateFormatLocked(font_size_dip, bold, is_mono, locale_bcp47);
        if (!fmt) return 0.0f;

        const std::u16string wtext = Utf8ToUtf16(utf8_text);
        if (wtext.empty()) return 0.0f;

        IDWriteTextLayout* layout = nullptr;
        if (FAILED(factory_->CreateTextLayout(
                reinterpret_cast<const wchar_t*>(wtext.c_str()),
                static_cast<UINT32>(wtext.size()),
                fmt, 4096.0f, font_size_dip * 2.5f, &layout)) || !layout) {
            return 0.0f;
        }
        DWRITE_TEXT_METRICS metrics{};
        float width = 0.0f;
        if (SUCCEEDED(layout->GetMetrics(&metrics))) {
            width = metrics.widthIncludingTrailingWhitespace;
        }
        layout->Release();
        return width;
    }

private:
    struct CachedFormat {
        uint16_t           size_x4 = 0;
        uint8_t            locale_code = 0;
        bool               bold = false;
        bool               mono = false;
        IDWriteTextFormat* fmt = nullptr;
    };

    static uint8_t ClassifyLocale(std::string_view bcp47, const wchar_t*& out_wloc) noexcept {
        if (bcp47.size() >= 5 && bcp47.substr(0, 5) == "mono;") {
            bcp47.remove_prefix(5);
        }
        auto lower_eq2 = [](std::string_view s, char a, char b) noexcept {
            if (s.size() < 2) return false;
            auto lo = [](char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; };
            return lo(s[0]) == a && lo(s[1]) == b;
        };
        if (lower_eq2(bcp47, 'z', 'h')) {
            const bool trad = (bcp47.find("tw") != std::string_view::npos ||
                               bcp47.find("TW") != std::string_view::npos ||
                               bcp47.find("hk") != std::string_view::npos ||
                               bcp47.find("HK") != std::string_view::npos ||
                               bcp47.find("Hant") != std::string_view::npos);
            out_wloc = trad ? L"zh-TW" : L"zh-CN";
            return trad ? 2u : 1u;
        }
        if (lower_eq2(bcp47, 'j', 'a')) { out_wloc = L"ja-JP"; return 3u; }
        if (lower_eq2(bcp47, 'k', 'o')) { out_wloc = L"ko-KR"; return 4u; }
        if (lower_eq2(bcp47, 'r', 'u')) { out_wloc = L"ru-RU"; return 5u; }
        if (lower_eq2(bcp47, 'd', 'e')) { out_wloc = L"de-DE"; return 6u; }
        if (lower_eq2(bcp47, 'e', 's')) { out_wloc = L"es-ES"; return 7u; }
        if (lower_eq2(bcp47, 'f', 'r')) { out_wloc = L"fr-FR"; return 8u; }
        out_wloc = L"en-US";
        return 0u;
    }

    bool EnsureFactoryLocked() noexcept {
        if (factory_) return true;
        if (init_attempted_) return false;
        init_attempted_ = true;

        HMODULE mod = LoadSysDll(L"dwrite.dll");
        if (!mod) return false;
        auto create_fn = reinterpret_cast<PFN_DWriteCreateFactory>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "DWriteCreateFactory")));
        if (!create_fn) return false;

        IUnknown* unk = nullptr;
        if (FAILED(create_fn(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &unk)) || !unk) {
            return false;
        }
        factory_ = static_cast<IDWriteFactory*>(unk);
        return true;
    }

    IDWriteTextFormat* GetOrCreateFormatLocked(float font_size_dip, bool bold, bool mono,
                                               std::string_view locale_bcp47) {
        const uint16_t sz_x4 = static_cast<uint16_t>(
            std::clamp<int>(static_cast<int>(std::lround(font_size_dip * 4.0f)), 4, 4096));
        const wchar_t* wloc = L"en-US";
        const uint8_t loc_code = ClassifyLocale(locale_bcp47, wloc);
        for (const auto& c : format_cache_) {
            if (c.size_x4 == sz_x4 && c.locale_code == loc_code && c.bold == bold && c.mono == mono) {
                return c.fmt;
            }
        }

        const wchar_t* family = mono ? L"Consolas" : L"Segoe UI";
        const DWRITE_FONT_WEIGHT weight = bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        IDWriteTextFormat* fmt = nullptr;
        if (FAILED(factory_->CreateTextFormat(
                family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(sz_x4) * 0.25f, wloc, &fmt)) || !fmt) {
            return nullptr;
        }
        (void)fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        format_cache_.push_back(CachedFormat{sz_x4, loc_code, bold, mono, fmt});
        return fmt;
    }

    std::mutex                mtx_;
    bool                      init_attempted_ = false;
    IDWriteFactory*           factory_ = nullptr;
    FontPinCache              font_pins_{};
    EmptyGlyphCache           empty_glyphs_{};
    std::vector<CachedFormat> format_cache_;
    std::vector<uint8_t>      rgb_scratch_;
    std::vector<uint8_t>      alpha_scratch_;
};

} // namespace

std::unique_ptr<qv::rhi::IGlyphRasterizer> CreateWin32DWriteRasterizer() {
    return std::make_unique<Win32DWriteRasterizer>();
}

} // namespace qv::pal::detail
