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

uint64_t HashFontFacePtr(IDWriteFontFace* face) noexcept {
    const uintptr_t p = reinterpret_cast<uintptr_t>(face);
    uint64_t h = static_cast<uint64_t>(p) ^ 14695981039346656037ull;
    h ^= (h >> 33u);
    h *= 0xff51afd7ed558ccdull;
    h ^= (h >> 33u);
    return h;
}

class GlyphCollectorRenderer final : public IDWriteTextRenderer {
public:
    using EmitFn = void (*)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                            float x_px, float y_px, const qv::rhi::GlyphBitmapOut& bmp);

    GlyphCollectorRenderer(IDWriteFactory* factory, EmitFn fn, void* ctx,
                           std::vector<uint8_t>& rgb_scratch,
                           std::vector<uint8_t>& alpha_scratch) noexcept
        : factory_(factory), fn_(fn), ctx_(ctx),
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

        const uint64_t font_hash = HashFontFacePtr(run->fontFace);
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
    EmitFn                fn_ = nullptr;
    void*                 ctx_ = nullptr;
    std::vector<uint8_t>& rgb_scratch_;
    std::vector<uint8_t>& alpha_scratch_;
};

class Win32DWriteRasterizer final : public qv::rhi::IGlyphRasterizer {
public:
    ~Win32DWriteRasterizer() override {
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
        if (utf8_text.empty() || !on_glyph || font_size_dip <= 0.0f) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!EnsureFactoryLocked()) return false;

        const bool is_mono = (locale_bcp47 == "mono" ||
                              (locale_bcp47.size() >= 5 && locale_bcp47.substr(0, 5) == "mono;"));
        IDWriteTextFormat* fmt = GetOrCreateFormatLocked(font_size_dip, bold, is_mono);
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

        GlyphCollectorRenderer renderer(factory_, on_glyph, ctx, rgb_scratch_, alpha_scratch_);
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
        IDWriteTextFormat* fmt = GetOrCreateFormatLocked(font_size_dip, bold, is_mono);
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
        bool               bold = false;
        bool               mono = false;
        IDWriteTextFormat* fmt = nullptr;
    };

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

    IDWriteTextFormat* GetOrCreateFormatLocked(float font_size_dip, bool bold, bool mono) {
        const uint16_t sz_x4 = static_cast<uint16_t>(
            std::clamp<int>(static_cast<int>(std::lround(font_size_dip * 4.0f)), 4, 4096));
        for (const auto& c : format_cache_) {
            if (c.size_x4 == sz_x4 && c.bold == bold && c.mono == mono) {
                return c.fmt;
            }
        }

        const wchar_t* family = mono ? L"Consolas" : L"Segoe UI";
        const DWRITE_FONT_WEIGHT weight = bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        IDWriteTextFormat* fmt = nullptr;
        if (FAILED(factory_->CreateTextFormat(
                family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(sz_x4) * 0.25f, L"en-US", &fmt)) || !fmt) {
            return nullptr;
        }
        (void)fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        format_cache_.push_back(CachedFormat{sz_x4, bold, mono, fmt});
        return fmt;
    }

    std::mutex                mtx_;
    bool                      init_attempted_ = false;
    IDWriteFactory*           factory_ = nullptr;
    std::vector<CachedFormat> format_cache_;
    std::vector<uint8_t>      rgb_scratch_;
    std::vector<uint8_t>      alpha_scratch_;
};

} // namespace

std::unique_ptr<qv::rhi::IGlyphRasterizer> CreateWin32DWriteRasterizer() {
    return std::make_unique<Win32DWriteRasterizer>();
}

} // namespace qv::pal::detail
