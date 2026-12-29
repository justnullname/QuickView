/*
 * QuickView MuPDF Document & E-Book Decoder Plugin (QVX_IFACE_DECODER)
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
#include <mupdf/fitz.h>
#include <mupdf/ucdn.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef QVX_PLUGIN_VERSION_STR
#error "QVX_PLUGIN_VERSION_STR must be injected by CMake from manifest.json"
#endif

namespace {

constexpr const char* kPluginId = "com.quickview.decoder.mupdf";
constexpr const char* kLoaderName = "MuPDF 1.28";
constexpr uint32_t kDefaultBaseLongEdge = 2400;
constexpr uint32_t kMaxRasterAxis = 8192;

const QVX_HostServices* g_host = nullptr;

// Thread-safety locks for MuPDF global glyph/font/alloc caches across concurrent contexts
CRITICAL_SECTION g_fzLocks[FZ_LOCK_MAX]{};
INIT_ONCE g_fzLocksOnce = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK InitFzLocksOnce(PINIT_ONCE, PVOID, PVOID*) noexcept {
    for (int i = 0; i < FZ_LOCK_MAX; ++i) {
        InitializeCriticalSection(&g_fzLocks[i]);
    }
    return TRUE;
}

void EnsureFzLocksInitialized() noexcept {
    InitOnceExecuteOnce(&g_fzLocksOnce, &InitFzLocksOnce, nullptr, nullptr);
}

void FzLockCallback(void*, int lock) noexcept {
    if (lock >= 0 && lock < FZ_LOCK_MAX) {
        EnterCriticalSection(&g_fzLocks[lock]);
    }
}

void FzUnlockCallback(void*, int lock) noexcept {
    if (lock >= 0 && lock < FZ_LOCK_MAX) {
        LeaveCriticalSection(&g_fzLocks[lock]);
    }
}

const fz_locks_context g_fzLocksCtx = { nullptr, &FzLockCallback, &FzUnlockCallback };

struct ScopedFzCancelCookie {
    fz_cookie cookie{};
    const QVX_CancelToken* cancel = nullptr;
    HANDLE timer = nullptr;

    static void CALLBACK OnTimer(PVOID ctx, BOOLEAN) noexcept {
        auto* self = static_cast<ScopedFzCancelCookie*>(ctx);
        if (self && self->cancel && self->cancel->check_cancel &&
            self->cancel->check_cancel(self->cancel->user_data)) {
            std::atomic_ref<int>(self->cookie.abort).store(1, std::memory_order_relaxed);
        }
    }

    explicit ScopedFzCancelCookie(const QVX_CancelToken* tok) noexcept : cancel(tok) {
        if (cancel && cancel->check_cancel) {
            CreateTimerQueueTimer(&timer, nullptr, &OnTimer, this, 25, 25, WT_EXECUTEINTIMERTHREAD);
        }
    }

    ~ScopedFzCancelCookie() {
        if (timer) {
            DeleteTimerQueueTimer(nullptr, timer, INVALID_HANDLE_VALUE);
            timer = nullptr;
        }
    }

    bool IsAborted() const noexcept {
        if (std::atomic_ref<const int>(cookie.abort).load(std::memory_order_relaxed) != 0) {
            return true;
        }
        return cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data);
    }
};

// Runtime parameters (atomic for lock-free reads)
std::atomic<float> g_fontSizePt{14.0f};
std::atomic<float> g_pageWidthPt{600.0f};
std::atomic<int32_t> g_themeMode{0};      // 0 = Paper Light, 1 = Warm Sepia, 2 = Dark Mode
std::atomic<int32_t> g_fontFamily{0};     // 0 = Default, 1 = Sans-serif, 2 = Serif, 3 = Monospace
std::atomic<int32_t> g_layoutDensity{1};  // 0 = Compact, 1 = Standard, 2 = Relaxed
std::atomic<bool> g_ignoreDocCss{false};
std::atomic<bool> g_takeoverPdf{true};
std::atomic<bool> g_isZh{true};

struct ThemeBgBgra {
    uint8_t b;
    uint8_t g;
    uint8_t r;
    uint8_t a;
};

ThemeBgBgra GetActiveThemeBg(int32_t theme) noexcept {
    switch (theme) {
        case 1:  return { 226, 239, 246, 255 }; // Warm Sepia (#F6EFE2)
        case 2:  return {  34,  30,  28, 255 }; // Dark Mode  (#1C1E22)
        default: return { 255, 255, 255, 255 }; // Paper Light (#FFFFFF)
    }
}

// Curated multilingual reading fonts covering QuickView's 8 supported locales
// (en-US, zh-CN, zh-TW, ja-JP, ru-RU, de-DE, es-ES, fr-FR). Only fonts actually
// installed in Windows\Fonts are exposed in the runtime dropdown.
struct CuratedFontEntry {
    int32_t     id;          // Stable enum value (>= 100)
    const char* cssName;     // ASCII CSS font-family name
    const char* labelEn;     // English UI label
    const char* labelZh;     // Chinese UI label
    const char* regularFile; // Primary font file in Windows\Fonts
    const char* boldFile;    // Optional bold variant
    const char* italicFile;  // Optional italic variant
    const char* boldItFile;  // Optional bold-italic variant
    const char* genericFallback;
};

static constexpr CuratedFontEntry kCuratedFonts[] = {
    // Western / Latin / Cyrillic (EN, DE, ES, FR, RU)
    { 101, "Georgia",           "Georgia (Serif)",          "Georgia (\xE8\xA1\xAC\xE7\xBA\xBF)",           "georgia.ttf", "georgiab.ttf", "georgiai.ttf", "georgiaz.ttf", "serif" },
    { 102, "Segoe UI",          "Segoe UI (Sans)",          "Segoe UI (\xE6\x97\xA0\xE8\xA1\xAC\xE7\xBA\xBF)", "segoeui.ttf", "segoeuib.ttf", "segoeuii.ttf", "segoeuiz.ttf", "sans-serif" },
    { 103, "Cambria",           "Cambria (Serif)",          "Cambria (\xE8\xA1\xAC\xE7\xBA\xBF)",           "cambria.ttc", "cambriab.ttf", "cambriai.ttf", "cambriaz.ttf", "serif" },
    { 104, "Palatino Linotype", "Palatino (Serif)",         "Palatino (\xE8\xA1\xAC\xE7\xBA\xBF)",          "pala.ttf",    "palab.ttf",    "palai.ttf",    "palabi.ttf",   "serif" },
    { 105, "Times New Roman",   "Times New Roman (Serif)",  "Times New Roman (\xE8\xA1\xAC\xE7\xBA\xBF)",   "times.ttf",   "timesbd.ttf",  "timesi.ttf",   "timesbi.ttf",  "serif" },
    { 106, "Consolas",          "Consolas (Mono)",          "Consolas (\xE7\xAD\x89\xE5\xAE\xBD)",          "consola.ttf", "consolab.ttf", "consolai.ttf", "consolaz.ttf", "monospace" },
    // Simplified Chinese (zh-CN)
    { 201, "Microsoft YaHei",   "Microsoft YaHei (zh-CN)",  "\xE5\xBE\xAE\xE8\xBD\xAF\xE9\x9B\x85\xE9\xBB\x91 (Microsoft YaHei)", "msyh.ttc", "msyhbd.ttc", nullptr, nullptr, "sans-serif" },
    { 202, "SimSun",            "SimSun (zh-CN)",           "\xE5\xAE\x8B\xE4\xBD\x93 (SimSun)",          "simsun.ttc",  nullptr,        nullptr,        nullptr,        "serif" },
    { 203, "KaiTi",             "KaiTi (zh-CN)",            "\xE6\xA5\xB7\xE4\xBD\x93 (KaiTi)",           "simkai.ttf",  nullptr,        nullptr,        nullptr,        "serif" },
    { 204, "FangSong",          "FangSong (zh-CN)",         "\xE4\xBB\xBF\xE5\xAE\x8B (FangSong)",        "simfang.ttf", nullptr,        nullptr,        nullptr,        "serif" },
    { 205, "SimHei",            "SimHei (zh-CN)",           "\xE9\xBB\x91\xE4\xBD\x93 (SimHei)",          "simhei.ttf",  nullptr,        nullptr,        nullptr,        "sans-serif" },
    // Traditional Chinese (zh-TW)
    { 211, "Microsoft JhengHei","Microsoft JhengHei (zh-TW)","\xE5\xBE\xAE\xE8\xBD\xAF\xE6\xAD\xA3\xE9\xBB\x91 (JhengHei)", "msjh.ttc", "msjhbd.ttc", nullptr, nullptr, "sans-serif" },
    { 212, "MingLiU",           "MingLiU (zh-TW)",          "\xE7\xBB\x86\xE6\x98\x8E\xE4\xBD\x93 (MingLiU)", "mingliu.ttc", nullptr,      nullptr,        nullptr,        "serif" },
    // Japanese (ja-JP)
    { 221, "Yu Gothic",         "Yu Gothic (ja-JP)",        "Yu Gothic (\xE6\x97\xA5\xE6\x96\x87\xE9\xBB\x91\xE4\xBD\x93)", "yugothm.ttc", "yugothb.ttc", nullptr, nullptr, "sans-serif" },
    { 222, "Yu Mincho",         "Yu Mincho (ja-JP)",        "Yu Mincho (\xE6\x97\xA5\xE6\x96\x87\xE6\x98\x8E\xE6\x9C\x9D)", "yumin.ttf",   "yumindb.ttf", nullptr, nullptr, "serif" },
    { 223, "Meiryo",            "Meiryo (ja-JP)",           "Meiryo (\xE6\x97\xA5\xE6\x96\x87\xE9\x9B\x85\xE9\xBB\x91)",    "meiryo.ttc",  "meiryob.ttc", nullptr, nullptr, "sans-serif" }
};

const CuratedFontEntry* FindCuratedFontById(int32_t id) noexcept {
    for (const auto& entry : kCuratedFonts) {
        if (entry.id == id) return &entry;
    }
    return nullptr;
}

void BuildActiveUserCss(char* buf, size_t cap, int32_t theme, int32_t fontFamily, int32_t density) noexcept {
    const char* lineHeight = (density == 0) ? "1.4" : (density == 2 ? "1.9" : "1.65");
    const char* padding    = (density == 0) ? "0.6em" : (density == 2 ? "1.8em" : "1.2em");
    char fontRule[128]{};
    if (const CuratedFontEntry* entry = FindCuratedFontById(fontFamily)) {
        std::snprintf(fontRule, sizeof(fontRule), "font-family: \"%s\", %s !important; ",
                      entry->cssName, entry->genericFallback);
    } else {
        switch (fontFamily) {
            case 1: std::snprintf(fontRule, sizeof(fontRule), "font-family: sans-serif !important; "); break;
            case 2: std::snprintf(fontRule, sizeof(fontRule), "font-family: serif !important; "); break;
            case 3: std::snprintf(fontRule, sizeof(fontRule), "font-family: monospace !important; "); break;
            default: break;
        }
    }

    switch (theme) {
        case 1:
            std::snprintf(buf, cap,
                "html, body { background-color: #f6efe2 !important; color: #2f261b !important; "
                "%sline-height: %s; margin: 0; padding: %s; } "
                "p, div, span, li, a, em, strong, blockquote, section, td, th, h1, h2, h3, h4, h5, h6 { %sline-height: %s; } "
                "a { color: #8c4a1c !important; }",
                fontRule, lineHeight, padding, fontRule, lineHeight);
            break;
        case 2:
            std::snprintf(buf, cap,
                "html, body, p, div, span, li, a, em, strong, blockquote, section, td, th, h1, h2, h3, h4, h5, h6 { "
                "background-color: #1c1e22 !important; color: #dcdde0 !important; "
                "%sline-height: %s; } "
                "body { margin: 0; padding: %s; } "
                "a { color: #7db4ff !important; }",
                fontRule, lineHeight, padding);
            break;
        default:
            std::snprintf(buf, cap,
                "html, body { background-color: #ffffff !important; color: #1b1d21 !important; "
                "%sline-height: %s; margin: 0; padding: %s; } "
                "p, div, span, li, a, em, strong, blockquote, section, td, th, h1, h2, h3, h4, h5, h6 { %sline-height: %s; }",
                fontRule, lineHeight, padding, fontRule, lineHeight);
            break;
    }
}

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
        if (*p == '/' || *p == '\\' || *p == '|') {
            lastDot = nullptr;
        } else if (*p == '.') {
            lastDot = p;
        }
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

const char* FormatNameFromExt(const char* ext) noexcept {
    if (StrEqIgnoreCaseAscii(ext, ".epub")) return "EPUB";
    if (StrEqIgnoreCaseAscii(ext, ".pdf"))  return "PDF";
    if (StrEqIgnoreCaseAscii(ext, ".xps"))  return "XPS";
    if (StrEqIgnoreCaseAscii(ext, ".mobi")) return "MOBI";
    if (StrEqIgnoreCaseAscii(ext, ".fb2"))  return "FB2";
    return "DOC";
}

bool IsSupportedExtensionAscii(const char* ext) noexcept {
    return StrEqIgnoreCaseAscii(ext, ".epub") ||
           StrEqIgnoreCaseAscii(ext, ".pdf")  ||
           StrEqIgnoreCaseAscii(ext, ".xps")  ||
           StrEqIgnoreCaseAscii(ext, ".mobi") ||
           StrEqIgnoreCaseAscii(ext, ".fb2");
}

void FillPixmapBackground(fz_pixmap* pix, ThemeBgBgra bg) noexcept {
    if (!pix || !pix->samples || pix->w <= 0 || pix->h <= 0 || pix->n != 4) return;
    const uint32_t packed =
        static_cast<uint32_t>(bg.b) |
        (static_cast<uint32_t>(bg.g) << 8) |
        (static_cast<uint32_t>(bg.r) << 16) |
        (static_cast<uint32_t>(bg.a) << 24);
    uint8_t* row = pix->samples;
    for (int y = 0; y < pix->h; ++y) {
        uint32_t* px = reinterpret_cast<uint32_t*>(row);
        for (int x = 0; x < pix->w; ++x) {
            px[x] = packed;
        }
        row += pix->stride;
    }
}

// ============================================================================
// Windows System Font Loader Callbacks (replaces ~40MB bundled Noto/CJK fonts)
// ============================================================================

struct WindowsFontsDirCache {
    char    utf8[MAX_PATH * 3]{};
    wchar_t wide[MAX_PATH]{};
};

const WindowsFontsDirCache& GetWindowsFontsDirCache() noexcept {
    static const WindowsFontsDirCache s_cache = []() noexcept {
        WindowsFontsDirCache c{};
        wchar_t winDir[MAX_PATH]{};
        const UINT len = GetWindowsDirectoryW(winDir, MAX_PATH);
        if (len > 0 && len < MAX_PATH - 8) {
            std::memcpy(c.wide, winDir, len * sizeof(wchar_t));
            const wchar_t kSuffix[] = L"\\Fonts";
            std::memcpy(c.wide + len, kSuffix, sizeof(kSuffix));
            WideCharToMultiByte(CP_UTF8, 0, c.wide, -1, c.utf8, static_cast<int>(sizeof(c.utf8)), nullptr, nullptr);
        } else {
            const wchar_t kFallbackW[] = L"C:\\Windows\\Fonts";
            std::memcpy(c.wide, kFallbackW, sizeof(kFallbackW));
            CopyAsciiStr(c.utf8, sizeof(c.utf8), "C:\\Windows\\Fonts");
        }
        return c;
    }();
    return s_cache;
}

const char* GetWindowsFontsDirUtf8() noexcept {
    return GetWindowsFontsDirCache().utf8;
}

bool DoesWinFontFileExist(const char* asciiFileName) noexcept {
    if (!asciiFileName || asciiFileName[0] == '\0') return false;
    const wchar_t* fontsDirW = GetWindowsFontsDirCache().wide;
    wchar_t fullW[MAX_PATH * 2]{};
    size_t pos = 0;
    while (fontsDirW[pos] != L'\0' && pos + 2 < std::size(fullW)) {
        fullW[pos] = fontsDirW[pos];
        ++pos;
    }
    if (pos + 2 >= std::size(fullW)) return false;
    fullW[pos++] = L'\\';
    for (const char* p = asciiFileName; *p != '\0' && pos + 1 < std::size(fullW); ++p) {
        fullW[pos++] = static_cast<wchar_t>(static_cast<unsigned char>(*p));
    }
    fullW[pos] = L'\0';
    const DWORD attrs = GetFileAttributesW(fullW);
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

bool ContainsIgnoreCaseAscii(const char* haystack, const char* needle) noexcept {
    if (!haystack || !needle || needle[0] == '\0') return false;
    const size_t nLen = std::strlen(needle);
    for (const char* p = haystack; *p != '\0'; ++p) {
        size_t i = 0;
        while (i < nLen && p[i] != '\0') {
            char ca = p[i];
            char cb = needle[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + ('a' - 'A'));
            if (ca != cb) break;
            ++i;
        }
        if (i == nLen) return true;
    }
    return false;
}

fz_font* TryLoadWinFontFile(fz_context* ctx, const char* fileName, int ttcIndex = 0) {
    if (!ctx || !fileName || fileName[0] == '\0') return nullptr;
    if (!DoesWinFontFileExist(fileName)) return nullptr;
    char fullPath[MAX_PATH * 4]{};
    std::snprintf(fullPath, sizeof(fullPath), "%s\\%s", GetWindowsFontsDirUtf8(), fileName);
    fz_font* font = nullptr;
    fz_var(font);
    fz_try(ctx) {
        font = fz_new_font_from_file(ctx, nullptr, fullPath, ttcIndex, 0);
    }
    fz_catch(ctx) {
        font = nullptr;
    }
    return font;
}

fz_font* TryLoadFirstWinFont(fz_context* ctx, const char* const* candidates, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (fz_font* f = TryLoadWinFontFile(ctx, candidates[i], 0)) {
            return f;
        }
    }
    return nullptr;
}

fz_font* WinLoadSystemCjkFont(fz_context* ctx, const char* /*name*/, int ros, int serif) {
    // Respect explicit user-selected CJK font only when its script matches the requested ROS,
    // so Hangul/Japanese fallback is never hijacked by a GB-only font.
    const int32_t pref = g_fontFamily.load(std::memory_order_acquire);
    if (pref >= 200) {
        const bool rosMatchesPref =
            (pref >= 201 && pref <= 209 && ros == FZ_ADOBE_GB) ||
            (pref >= 211 && pref <= 219 && ros == FZ_ADOBE_CNS) ||
            (pref >= 221 && pref <= 229 && ros == FZ_ADOBE_JAPAN);
        if (rosMatchesPref) {
            if (const CuratedFontEntry* entry = FindCuratedFontById(pref)) {
                if (fz_font* f = TryLoadWinFontFile(ctx, entry->regularFile, 0)) return f;
            }
        }
    } else if (pref == 1) {
        serif = 0;
    } else if (pref == 2) {
        serif = 1;
    }

    if (ros == FZ_ADOBE_CNS) {
        static constexpr const char* kCnsSerif[] = { "mingliu.ttc", "pmingliu.ttf", "simsun.ttc", "msjh.ttc" };
        static constexpr const char* kCnsSans[]  = { "msjh.ttc", "msyh.ttc", "mingliu.ttc" };
        return serif ? TryLoadFirstWinFont(ctx, kCnsSerif, 4) : TryLoadFirstWinFont(ctx, kCnsSans, 3);
    }
    if (ros == FZ_ADOBE_JAPAN) {
        static constexpr const char* kJpSerif[] = { "yumin.ttf", "msmincho.ttc", "meiryo.ttc", "msyh.ttc" };
        static constexpr const char* kJpSans[]  = { "meiryo.ttc", "yugothm.ttc", "msgothic.ttc", "msyh.ttc" };
        return serif ? TryLoadFirstWinFont(ctx, kJpSerif, 4) : TryLoadFirstWinFont(ctx, kJpSans, 4);
    }
    if (ros == FZ_ADOBE_KOREA) {
        static constexpr const char* kKrSerif[] = { "batang.ttc", "malgun.ttf", "msyh.ttc" };
        static constexpr const char* kKrSans[]  = { "malgun.ttf", "gulim.ttc", "msyh.ttc" };
        return serif ? TryLoadFirstWinFont(ctx, kKrSerif, 3) : TryLoadFirstWinFont(ctx, kKrSans, 3);
    }
    // Default: FZ_ADOBE_GB (Simplified Chinese)
    static constexpr const char* kGbSerif[] = { "simsun.ttc", "simsunb.ttf", "msyh.ttc", "simhei.ttf" };
    static constexpr const char* kGbSans[]  = { "msyh.ttc", "simhei.ttf", "simsun.ttc" };
    return serif ? TryLoadFirstWinFont(ctx, kGbSerif, 4) : TryLoadFirstWinFont(ctx, kGbSans, 3);
}

fz_font* WinLoadSystemFont(fz_context* ctx, const char* name, int bold, int italic, int /*needs_exact_metrics*/) {
    if (name && name[0] != '\0') {
        // Exact/substring match against curated installed system fonts first
        for (const auto& entry : kCuratedFonts) {
            if (ContainsIgnoreCaseAscii(name, entry.cssName)) {
                const char* target = entry.regularFile;
                if (bold && italic && entry.boldItFile) target = entry.boldItFile;
                else if (bold && entry.boldFile) target = entry.boldFile;
                else if (italic && entry.italicFile) target = entry.italicFile;
                if (fz_font* loaded = TryLoadWinFontFile(ctx, target, 0)) return loaded;
                if (target != entry.regularFile) {
                    if (fz_font* loaded = TryLoadWinFontFile(ctx, entry.regularFile, 0)) return loaded;
                }
            }
        }
        if (ContainsIgnoreCaseAscii(name, "yahei") || ContainsIgnoreCaseAscii(name, "msyh")) {
            return TryLoadWinFontFile(ctx, bold ? "msyhbd.ttc" : "msyh.ttc", 0);
        }
        if (ContainsIgnoreCaseAscii(name, "simsun") || ContainsIgnoreCaseAscii(name, "song") ||
            ContainsIgnoreCaseAscii(name, "ming")) {
            return TryLoadWinFontFile(ctx, "simsun.ttc", 0);
        }
        if (ContainsIgnoreCaseAscii(name, "simhei") || ContainsIgnoreCaseAscii(name, "heiti")) {
            return TryLoadWinFontFile(ctx, "simhei.ttf", 0);
        }
        if (ContainsIgnoreCaseAscii(name, "kaiti") || ContainsIgnoreCaseAscii(name, "simkai")) {
            return TryLoadWinFontFile(ctx, "simkai.ttf", 0);
        }
        if (ContainsIgnoreCaseAscii(name, "fangsong") || ContainsIgnoreCaseAscii(name, "simfang")) {
            return TryLoadWinFontFile(ctx, "simfang.ttf", 0);
        }
        if (ContainsIgnoreCaseAscii(name, "consola") || ContainsIgnoreCaseAscii(name, "mono") ||
            ContainsIgnoreCaseAscii(name, "courier")) {
            const char* f = (bold && italic) ? "consolaz.ttf" : bold ? "consolab.ttf" : italic ? "consolai.ttf" : "consola.ttf";
            if (fz_font* loaded = TryLoadWinFontFile(ctx, f, 0)) return loaded;
        }
        if (ContainsIgnoreCaseAscii(name, "times") || ContainsIgnoreCaseAscii(name, "serif") ||
            ContainsIgnoreCaseAscii(name, "georgia") || ContainsIgnoreCaseAscii(name, "cambria")) {
            const char* f = (bold && italic) ? "timesbi.ttf" : bold ? "timesbd.ttf" : italic ? "timesi.ttf" : "times.ttf";
            if (fz_font* loaded = TryLoadWinFontFile(ctx, f, 0)) return loaded;
        }
        if (ContainsIgnoreCaseAscii(name, "segoe")) {
            const char* f = (bold && italic) ? "segoeuiz.ttf" : bold ? "segoeuib.ttf" : italic ? "segoeuii.ttf" : "segoeui.ttf";
            if (fz_font* loaded = TryLoadWinFontFile(ctx, f, 0)) return loaded;
        }
    }
    const char* fallback = (bold && italic) ? "arialbi.ttf" : bold ? "arialbd.ttf" : italic ? "ariali.ttf" : "arial.ttf";
    if (fz_font* loaded = TryLoadWinFontFile(ctx, fallback, 0)) return loaded;
    return TryLoadWinFontFile(ctx, "segoeui.ttf", 0);
}

fz_font* WinLoadSystemFallbackFont(fz_context* ctx, int script, int language, int serif, int bold, int italic) {
    if (script == UCDN_SCRIPT_HAN || script == UCDN_SCRIPT_HIRAGANA ||
        script == UCDN_SCRIPT_KATAKANA || script == UCDN_SCRIPT_BOPOMOFO ||
        script == UCDN_SCRIPT_HANGUL) {
        // When Han text lacks explicit xml:lang (common in EPUB/PDF), honor explicit user CJK font choice first
        if (script == UCDN_SCRIPT_HAN && language == FZ_LANG_UNSET) {
            const int32_t pref = g_fontFamily.load(std::memory_order_acquire);
            if (pref >= 200) {
                if (const CuratedFontEntry* entry = FindCuratedFontById(pref)) {
                    if (fz_font* f = TryLoadWinFontFile(ctx, entry->regularFile, 0)) return f;
                }
            }
        }
        int ros = FZ_ADOBE_GB;
        if (language == FZ_LANG_zh_Hant) ros = FZ_ADOBE_CNS;
        else if (language == FZ_LANG_ja || script == UCDN_SCRIPT_HIRAGANA || script == UCDN_SCRIPT_KATAKANA) ros = FZ_ADOBE_JAPAN;
        else if (language == FZ_LANG_ko || script == UCDN_SCRIPT_HANGUL) ros = FZ_ADOBE_KOREA;
        if (fz_font* cjk = WinLoadSystemCjkFont(ctx, nullptr, ros, serif)) return cjk;
    }
    if (script == UCDN_SCRIPT_COMMON || script == UCDN_SCRIPT_INHERITED) {
        if (fz_font* sym = TryLoadWinFontFile(ctx, "seguisym.ttf", 0)) return sym;
    }
    if (fz_font* sys = WinLoadSystemFont(ctx, nullptr, bold, italic, 0)) {
        return sys;
    }
    return TryLoadWinFontFile(ctx, serif ? "simsun.ttc" : "msyh.ttc", 0);
}

bool IsValidPageBounds(const fz_rect& r) noexcept {
    if (fz_is_empty_rect(r) || fz_is_infinite_rect(r)) return false;
    return std::isfinite(r.x0) && std::isfinite(r.y0) &&
           std::isfinite(r.x1) && std::isfinite(r.y1) &&
           std::isfinite(r.x1 - r.x0) && std::isfinite(r.y1 - r.y0) &&
           (r.x1 > r.x0) && (r.y1 > r.y0);
}

struct MuPdfDocument {
    fz_context*  ctx = nullptr;
    fz_document* doc = nullptr;
    fz_stream*   memStream = nullptr;
    uint8_t*     memCopy = nullptr;
    uint32_t     pageCount = 0;
    int32_t      themeMode = 0;
    bool         isReflowable = false;
    char         formatName[32]{};
};

bool CopyPixmapToFrame(
    fz_pixmap* pix,
    uint32_t pageCount,
    uint32_t pageIndex,
    float pageWidthDip,
    float pageHeightDip,
    const char* formatName,
    const char* formatDetails,
    QVX_DecoderFrame* outFrame
) noexcept {
    if (!g_host || !g_host->alloc_buffer || !pix || !pix->samples ||
        pix->w <= 0 || pix->h <= 0 || pix->n != 4 || !outFrame) {
        return false;
    }
    const uint32_t w = static_cast<uint32_t>(pix->w);
    const uint32_t h = static_cast<uint32_t>(pix->h);
    const uint32_t dstStride = (w * 4u + 63u) & ~63u;
    const size_t totalBytes = static_cast<size_t>(dstStride) * h;

    uint8_t* dst = g_host->alloc_buffer(g_host->host_ctx, totalBytes, 64);
    if (!dst) return false;

    const size_t rowCopyBytes = static_cast<size_t>(w) * 4u;
    const uint8_t* srcRow = pix->samples;
    uint8_t* dstRow = dst;
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(dstRow, srcRow, rowCopyBytes);
        srcRow += pix->stride;
        dstRow += dstStride;
    }

    const size_t clearBytes = std::min<size_t>(outFrame->struct_size, sizeof(*outFrame));
    std::memset(outFrame, 0, clearBytes);
    outFrame->struct_size = static_cast<uint32_t>(clearBytes);
    outFrame->pixels = dst;
    outFrame->width = w;
    outFrame->height = h;
    outFrame->stride = dstStride;
    outFrame->format = QVX_PIXFMT_BGRX8888;
    outFrame->has_alpha = false;
    outFrame->is_premultiplied = true;
    outFrame->page_count = pageCount > 0 ? pageCount : 1u;
    outFrame->page_index = pageIndex;
    outFrame->page_width_dip = pageWidthDip;
    outFrame->page_height_dip = pageHeightDip;
    outFrame->color_primaries = QVX_PRIMARIES_SRGB;
    outFrame->transfer_fn = QVX_TRANSFER_SRGB;
    outFrame->nominal_bit_depth = 8;
    outFrame->icc_data = nullptr;
    outFrame->icc_size = 0;
    CopyAsciiStr(outFrame->format_name, sizeof(outFrame->format_name), formatName);
    CopyAsciiStr(outFrame->format_details, sizeof(outFrame->format_details), formatDetails);
    CopyAsciiStr(outFrame->loader_name, sizeof(outFrame->loader_name), kLoaderName);
    return true;
}

// ============================================================================
// QVX_Decoder_VTable Implementation
// ============================================================================

int32_t Dec_Probe(
    const char* file_path_utf8,
    const uint8_t* /*header_bytes*/,
    size_t /*header_size*/,
    QVX_DecoderProbeInfo* out_probe
) {
    if (!out_probe || out_probe->struct_size < sizeof(QVX_DecoderProbeInfo)) {
        return QVX_E_INVALIDARG;
    }
    out_probe->can_decode = false;
    out_probe->page_count = 0;
    out_probe->format_name[0] = '\0';

    const char* ext = ExtractExtensionAscii(file_path_utf8);
    if (!IsSupportedExtensionAscii(ext)) {
        return QVX_S_FALSE;
    }
    if (StrEqIgnoreCaseAscii(ext, ".pdf") && !g_takeoverPdf.load(std::memory_order_acquire)) {
        return QVX_E_DECLINED;
    }
    out_probe->can_decode = true;
    CopyAsciiStr(out_probe->format_name, sizeof(out_probe->format_name), FormatNameFromExt(ext));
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

    const char* ext = ExtractExtensionAscii(file_path_utf8);
    if (StrEqIgnoreCaseAscii(ext, ".pdf") && !g_takeoverPdf.load(std::memory_order_acquire)) {
        return QVX_E_DECLINED;
    }

    const bool fromMem = (mem_buf != nullptr && mem_len > 0);
    if (!fromMem && (!file_path_utf8 || file_path_utf8[0] == '\0')) {
        return QVX_E_INVALIDARG;
    }

    MuPdfDocument* handle = static_cast<MuPdfDocument*>(std::calloc(1, sizeof(MuPdfDocument)));
    if (!handle) return QVX_E_OUTOFMEMORY;

    handle->themeMode = g_themeMode.load(std::memory_order_acquire);
    CopyAsciiStr(handle->formatName, sizeof(handle->formatName), FormatNameFromExt(ext));

    EnsureFzLocksInitialized();
    fz_context* ctx = fz_new_context(nullptr, &g_fzLocksCtx, 128 * 1024 * 1024);
    if (!ctx) {
        std::free(handle);
        return QVX_E_OUTOFMEMORY;
    }
    handle->ctx = ctx;

    const float fontSizePt = std::clamp(g_fontSizePt.load(std::memory_order_acquire), 8.0f, 32.0f);
    const float pageWidthPt = std::clamp(g_pageWidthPt.load(std::memory_order_acquire), 360.0f, 1200.0f);
    const float pageHeightPt = pageWidthPt * 1.41421356f;
    const int32_t fontFamily = g_fontFamily.load(std::memory_order_acquire);
    const int32_t density = g_layoutDensity.load(std::memory_order_acquire);
    const bool ignoreDocCss = g_ignoreDocCss.load(std::memory_order_acquire);
    char cssBuf[768]{};
    BuildActiveUserCss(cssBuf, sizeof(cssBuf), handle->themeMode, fontFamily, density);

    bool ok = false;
    bool needsPassword = false;
    fz_try(ctx) {
        fz_install_load_system_font_funcs(ctx, &WinLoadSystemFont, &WinLoadSystemCjkFont, &WinLoadSystemFallbackFont);
        fz_register_document_handlers(ctx);
        fz_set_user_css(ctx, cssBuf);
        fz_set_use_document_css(ctx, ignoreDocCss ? 0 : 1);

        if (fromMem) {
            handle->memCopy = static_cast<uint8_t*>(std::malloc(mem_len));
            if (!handle->memCopy) {
                fz_throw(ctx, FZ_ERROR_GENERIC, "Out of memory copying document buffer");
            }
            std::memcpy(handle->memCopy, mem_buf, mem_len);
            handle->memStream = fz_open_memory(ctx, handle->memCopy, mem_len);
            const char* magic = (file_path_utf8 && file_path_utf8[0] != '\0') ? file_path_utf8 : ".pdf";
            handle->doc = fz_open_document_with_stream(ctx, magic, handle->memStream);
        } else {
            handle->doc = fz_open_document(ctx, file_path_utf8);
        }

        if (handle->doc) {
            if (fz_needs_password(ctx, handle->doc)) {
                needsPassword = true;
            } else {
                handle->isReflowable = fz_is_document_reflowable(ctx, handle->doc) != 0;
                if (handle->isReflowable) {
                    fz_layout_document(ctx, handle->doc, pageWidthPt, pageHeightPt, fontSizePt);
                }
                const int cnt = fz_count_pages(ctx, handle->doc);
                if (cnt > 0) {
                    handle->pageCount = static_cast<uint32_t>(cnt);
                    ok = true;
                }
            }
        }
    }
    fz_catch(ctx) {
        if (g_host && g_host->log) {
            g_host->log(g_host->host_ctx, QVX_LOG_ERROR, fz_caught_message(ctx));
        }
        ok = false;
    }

    if (!ok) {
        if (handle->doc) fz_drop_document(ctx, handle->doc);
        if (handle->memStream) fz_drop_stream(ctx, handle->memStream);
        if (handle->memCopy) std::free(handle->memCopy);
        fz_drop_context(ctx);
        std::free(handle);
        return needsPassword ? QVX_E_PASSWORD : QVX_E_FAIL;
    }

    *out_doc = static_cast<QVX_DecoderDoc>(handle);
    return QVX_OK;
}

void Dec_CloseDocument(QVX_DecoderDoc doc) {
    if (!doc) return;
    MuPdfDocument* handle = static_cast<MuPdfDocument*>(doc);
    if (handle->ctx) {
        if (handle->doc) fz_drop_document(handle->ctx, handle->doc);
        if (handle->memStream) fz_drop_stream(handle->ctx, handle->memStream);
        fz_drop_context(handle->ctx);
    }
    if (handle->memCopy) std::free(handle->memCopy);
    std::free(handle);
}

int32_t Dec_GetPageInfo(
    QVX_DecoderDoc doc,
    uint32_t page_index,
    QVX_DecoderPageInfo* out_info
) {
    if (!doc || !out_info || out_info->struct_size < sizeof(QVX_DecoderPageInfo)) {
        return QVX_E_INVALIDARG;
    }
    MuPdfDocument* handle = static_cast<MuPdfDocument*>(doc);
    fz_context* ctx = handle->ctx;
    if (!ctx || !handle->doc || handle->pageCount == 0) return QVX_E_FAIL;

    const uint32_t clampedIdx = (page_index < handle->pageCount) ? page_index : (handle->pageCount - 1u);
    fz_page* page = nullptr;
    fz_rect bounds = fz_empty_rect;
    bool ok = false;

    fz_var(page);
    fz_try(ctx) {
        page = fz_load_page(ctx, handle->doc, static_cast<int>(clampedIdx));
        bounds = fz_bound_page(ctx, page);
        ok = true;
    }
    fz_always(ctx) {
        if (page) fz_drop_page(ctx, page);
    }
    fz_catch(ctx) {
        ok = false;
    }
    if (!ok || !IsValidPageBounds(bounds)) return QVX_E_FAIL;

    const float pwPt = std::max(1.0f, bounds.x1 - bounds.x0);
    const float phPt = std::max(1.0f, bounds.y1 - bounds.y0);
    const float ptToDip = 96.0f / 72.0f;

    std::memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = sizeof(QVX_DecoderPageInfo);
    out_info->page_count = handle->pageCount;
    out_info->page_index = clampedIdx;
    out_info->page_width_dip = pwPt * ptToDip;
    out_info->page_height_dip = phPt * ptToDip;
    out_info->native_width_px = 0;
    out_info->native_height_px = 0;
    CopyAsciiStr(out_info->format_name, sizeof(out_info->format_name), handle->formatName);
    std::snprintf(out_info->format_details, sizeof(out_info->format_details),
                  "%s %u pages (%.0fx%.0f pt)", handle->formatName, handle->pageCount, pwPt, phPt);
    return QVX_OK;
}

int32_t Dec_DecodePage(
    QVX_DecoderDoc doc,
    uint32_t page_index,
    const QVX_DecoderDecodeParams* params,
    const QVX_CancelToken* cancel,
    QVX_DecoderFrame* out_frame
) {
    if (!doc || !out_frame || out_frame->struct_size < QVX_DECODER_FRAME_V3_0_SIZE) {
        return QVX_E_INVALIDARG;
    }
    if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
        return QVX_E_ABORT;
    }

    MuPdfDocument* handle = static_cast<MuPdfDocument*>(doc);
    fz_context* ctx = handle->ctx;
    if (!ctx || !handle->doc || handle->pageCount == 0) return QVX_E_FAIL;

    const uint32_t clampedIdx = (page_index < handle->pageCount) ? page_index : (handle->pageCount - 1u);
    uint32_t targetLong = (params && params->target_max_edge > 0)
        ? params->target_max_edge
        : kDefaultBaseLongEdge;
    targetLong = std::clamp(targetLong, 64u, kMaxRasterAxis);

    fz_page* page = nullptr;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_rect bounds = fz_empty_rect;
    bool ok = false;
    ScopedFzCancelCookie cancelCookie(cancel);

    fz_var(page);
    fz_var(pix);
    fz_var(dev);
    fz_try(ctx) {
        page = fz_load_page(ctx, handle->doc, static_cast<int>(clampedIdx));
        bounds = fz_bound_page(ctx, page);
        if (!IsValidPageBounds(bounds)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "Invalid page bounds");
        }
        const float pwPt = std::max(1.0f, bounds.x1 - bounds.x0);
        const float phPt = std::max(1.0f, bounds.y1 - bounds.y0);
        const float maxPt = std::max(pwPt, phPt);
        const float scale = static_cast<float>(targetLong) / maxPt;

        const int dstW = std::clamp(static_cast<int>(std::lround(pwPt * scale)), 1, static_cast<int>(kMaxRasterAxis));
        const int dstH = std::clamp(static_cast<int>(std::lround(phPt * scale)), 1, static_cast<int>(kMaxRasterAxis));

        // Translate page origin to (0, 0) FIRST, then scale into destination pixel space:
        // x' = (x - bounds.x0) * (dstW / pwPt)
        fz_matrix ctm = fz_concat(fz_translate(-bounds.x0, -bounds.y0),
                                  fz_scale(static_cast<float>(dstW) / pwPt,
                                           static_cast<float>(dstH) / phPt));
        fz_irect bbox = fz_make_irect(0, 0, dstW, dstH);

        pix = fz_new_pixmap_with_bbox(ctx, fz_device_bgr(ctx), bbox, nullptr, 1);
        FillPixmapBackground(pix, GetActiveThemeBg(handle->themeMode));

        dev = fz_new_draw_device(ctx, fz_identity, pix);
        fz_run_page(ctx, page, dev, ctm, &cancelCookie.cookie);
        fz_close_device(ctx, dev);
        ok = !cancelCookie.IsAborted();
    }
    fz_always(ctx) {
        if (dev) fz_drop_device(ctx, dev);
        if (page) fz_drop_page(ctx, page);
    }
    fz_catch(ctx) {
        if (g_host && g_host->log) {
            g_host->log(g_host->host_ctx, QVX_LOG_ERROR, fz_caught_message(ctx));
        }
        ok = false;
    }

    if (cancelCookie.IsAborted()) {
        if (pix) fz_drop_pixmap(ctx, pix);
        return QVX_E_ABORT;
    }

    int32_t ret = QVX_E_FAIL;
    if (ok && pix) {
        const float pwPt = std::max(1.0f, bounds.x1 - bounds.x0);
        const float phPt = std::max(1.0f, bounds.y1 - bounds.y0);
        const float ptToDip = 96.0f / 72.0f;
        char details[96]{};
        std::snprintf(details, sizeof(details), "%s %u pages (%.0fx%.0f pt)",
                      handle->formatName, handle->pageCount, pwPt, phPt);
        if (CopyPixmapToFrame(pix, handle->pageCount, clampedIdx,
                              pwPt * ptToDip, phPt * ptToDip,
                              handle->formatName, details, out_frame)) {
            ret = QVX_OK;
        } else {
            ret = QVX_E_OUTOFMEMORY;
        }
    }
    if (pix) fz_drop_pixmap(ctx, pix);
    return ret;
}

int32_t Dec_DecodeRegion(
    QVX_DecoderDoc doc,
    uint32_t page_index,
    const float norm_rect[4],
    uint32_t dst_width,
    uint32_t dst_height,
    const QVX_CancelToken* cancel,
    QVX_DecoderFrame* out_frame
) {
    if (!doc || !norm_rect || dst_width == 0 || dst_height == 0 ||
        !out_frame || out_frame->struct_size < QVX_DECODER_FRAME_V3_0_SIZE) {
        return QVX_E_INVALIDARG;
    }
    if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
        return QVX_E_ABORT;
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

    MuPdfDocument* handle = static_cast<MuPdfDocument*>(doc);
    fz_context* ctx = handle->ctx;
    if (!ctx || !handle->doc || handle->pageCount == 0) return QVX_E_FAIL;

    const uint32_t clampedIdx = (page_index < handle->pageCount) ? page_index : (handle->pageCount - 1u);

    fz_page* page = nullptr;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_rect bounds = fz_empty_rect;
    bool ok = false;
    ScopedFzCancelCookie cancelCookie(cancel);

    fz_var(page);
    fz_var(pix);
    fz_var(dev);
    fz_try(ctx) {
        page = fz_load_page(ctx, handle->doc, static_cast<int>(clampedIdx));
        bounds = fz_bound_page(ctx, page);
        if (!IsValidPageBounds(bounds)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "Invalid page bounds");
        }
        const float pwPt = std::max(1.0f, bounds.x1 - bounds.x0);
        const float phPt = std::max(1.0f, bounds.y1 - bounds.y0);

        const float subX0 = bounds.x0 + nL * pwPt;
        const float subY0 = bounds.y0 + nT * phPt;
        const float subW  = std::max(0.5f, (nR - nL) * pwPt);
        const float subH  = std::max(0.5f, (nB - nT) * phPt);

        const float scaleX = static_cast<float>(outW) / subW;
        const float scaleY = static_cast<float>(outH) / subH;
        if (!std::isfinite(subX0) || !std::isfinite(subY0) ||
            !std::isfinite(scaleX) || !std::isfinite(scaleY)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "Non-finite ROI transform");
        }
        // Translate ROI top-left to (0, 0) FIRST, then scale to [0, outW] x [0, outH]:
        // x' = (x - subX0) * scaleX
        fz_matrix ctm = fz_concat(fz_translate(-subX0, -subY0), fz_scale(scaleX, scaleY));
        fz_irect bbox = fz_make_irect(0, 0, static_cast<int>(outW), static_cast<int>(outH));

        pix = fz_new_pixmap_with_bbox(ctx, fz_device_bgr(ctx), bbox, nullptr, 1);
        FillPixmapBackground(pix, GetActiveThemeBg(handle->themeMode));

        dev = fz_new_draw_device(ctx, fz_identity, pix);
        fz_run_page(ctx, page, dev, ctm, &cancelCookie.cookie);
        fz_close_device(ctx, dev);
        ok = !cancelCookie.IsAborted();
    }
    fz_always(ctx) {
        if (dev) fz_drop_device(ctx, dev);
        if (page) fz_drop_page(ctx, page);
    }
    fz_catch(ctx) {
        if (g_host && g_host->log) {
            g_host->log(g_host->host_ctx, QVX_LOG_ERROR, fz_caught_message(ctx));
        }
        ok = false;
    }

    if (cancelCookie.IsAborted()) {
        if (pix) fz_drop_pixmap(ctx, pix);
        return QVX_E_ABORT;
    }

    int32_t ret = QVX_E_FAIL;
    if (ok && pix) {
        const float pwPt = std::max(1.0f, bounds.x1 - bounds.x0);
        const float phPt = std::max(1.0f, bounds.y1 - bounds.y0);
        const float ptToDip = 96.0f / 72.0f;
        if (CopyPixmapToFrame(pix, handle->pageCount, clampedIdx,
                              pwPt * ptToDip, phPt * ptToDip,
                              handle->formatName, "", out_frame)) {
            ret = QVX_OK;
        } else {
            ret = QVX_E_OUTOFMEMORY;
        }
    }
    if (pix) fz_drop_pixmap(ctx, pix);
    return ret;
}

// ============================================================================
// Structured Native Text Extraction (QVX_DECODER_CAP_TEXT_EXTRACT)
// ============================================================================

template <typename T>
struct PodArray {
    T*       data = nullptr;
    uint32_t count = 0;
    uint32_t capacity = 0;

    bool Reserve(uint32_t minCap) noexcept {
        if (minCap <= capacity) return true;
        uint32_t newCap = (capacity == 0) ? 64u : capacity;
        while (newCap < minCap) {
            if (newCap > (UINT32_MAX / 2u)) {
                newCap = minCap;
                break;
            }
            newCap *= 2u;
        }
        if (static_cast<size_t>(newCap) > SIZE_MAX / sizeof(T)) return false;
        T* next = static_cast<T*>(std::realloc(data, static_cast<size_t>(newCap) * sizeof(T)));
        if (!next) return false;
        data = next;
        capacity = newCap;
        return true;
    }

    bool Push(const T& item) noexcept {
        if (!Reserve(count + 1u)) return false;
        data[count++] = item;
        return true;
    }

    bool AppendBytes(const char* src, uint32_t len) noexcept {
        if (len == 0) return true;
        if (count > UINT32_MAX - len) return false;
        if (!Reserve(count + len)) return false;
        std::memcpy(data + count, src, len);
        count += len;
        return true;
    }

    void Free() noexcept {
        if (data) {
            std::free(data);
            data = nullptr;
        }
        count = 0;
        capacity = 0;
    }
};

struct MuPdfTextBuffer {
    PodArray<QVX_TextLine>  lines;
    PodArray<QVX_TextToken> tokens;
    PodArray<char>          utf8Pool;

    void FreeAll() noexcept {
        lines.Free();
        tokens.Free();
        utf8Pool.Free();
    }
};

bool IsTextWhitespaceCp(int cp) noexcept {
    return cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' ||
           cp == 0x00A0 || cp == 0x200B || cp == 0x3000;
}

bool IsCjkTokenCodePoint(int cp) noexcept {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x20000 && cp <= 0x2A6DF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x3040 && cp <= 0x309F) ||
           (cp >= 0x30A0 && cp <= 0x30FF) ||
           (cp >= 0x31F0 && cp <= 0x31FF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

bool IsDelimiterSplitCp(int cp) noexcept {
    return cp == '/' || cp == '_' || cp == '-' || cp == '.' ||
           cp == ':' || cp == '?' || cp == '&' || cp == '=' ||
           cp == '(' || cp == ')' || cp == '[' || cp == ']';
}

bool IsGarbledCodePoint(int cp) noexcept {
    if (cp == 0xFFFD) return true;
    if (cp >= 0 && cp < 0x20 && cp != '\t' && cp != '\r' && cp != '\n') return true;
    if (cp >= 0xE000 && cp <= 0xF8FF) return true;
    if (cp >= 0xF0000 && cp <= 0xFFFFD) return true;
    if (cp >= 0x100000 && cp <= 0x10FFFD) return true;
    return false;
}

QVX_NormQuad NormalizeFzQuad(fz_quad q, const fz_rect& bounds, float invPw, float invPh) noexcept {
    auto normX = [&](float x) noexcept -> float {
        if (!std::isfinite(x)) return 0.0f;
        return std::clamp((x - bounds.x0) * invPw, 0.0f, 1.0f);
    };
    auto normY = [&](float y) noexcept -> float {
        if (!std::isfinite(y)) return 0.0f;
        return std::clamp((y - bounds.y0) * invPh, 0.0f, 1.0f);
    };
    QVX_NormQuad out{};
    // Order: TL (ul), TR (ur), BR (lr), BL (ll)
    out.x[0] = normX(q.ul.x); out.y[0] = normY(q.ul.y);
    out.x[1] = normX(q.ur.x); out.y[1] = normY(q.ur.y);
    out.x[2] = normX(q.lr.x); out.y[2] = normY(q.lr.y);
    out.x[3] = normX(q.ll.x); out.y[3] = normY(q.ll.y);

    out.min_x = std::min({ out.x[0], out.x[1], out.x[2], out.x[3] });
    out.min_y = std::min({ out.y[0], out.y[1], out.y[2], out.y[3] });
    out.max_x = std::max({ out.x[0], out.x[1], out.x[2], out.x[3] });
    out.max_y = std::max({ out.y[0], out.y[1], out.y[2], out.y[3] });
    return out;
}

QVX_NormQuad UnionNormQuads(const QVX_NormQuad& a, const QVX_NormQuad& b) noexcept {
    QVX_NormQuad u{};
    u.min_x = std::min(a.min_x, b.min_x);
    u.min_y = std::min(a.min_y, b.min_y);
    u.max_x = std::max(a.max_x, b.max_x);
    u.max_y = std::max(a.max_y, b.max_y);
    u.x[0] = u.min_x; u.y[0] = u.min_y;
    u.x[1] = u.max_x; u.y[1] = u.min_y;
    u.x[2] = u.max_x; u.y[2] = u.max_y;
    u.x[3] = u.min_x; u.y[3] = u.max_y;
    return u;
}

int32_t Dec_ExtractPageText(
    QVX_DecoderDoc doc,
    uint32_t page_index,
    const QVX_CancelToken* cancel,
    QVX_TextResult* out_text
) {
    if (!doc || !out_text || out_text->struct_size < sizeof(QVX_TextResult)) {
        return QVX_E_INVALIDARG;
    }
    std::memset(out_text, 0, sizeof(*out_text));
    out_text->struct_size = sizeof(QVX_TextResult);

    if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
        return QVX_E_ABORT;
    }

    MuPdfDocument* handle = static_cast<MuPdfDocument*>(doc);
    fz_context* ctx = handle->ctx;
    if (!ctx || !handle->doc || handle->pageCount == 0) return QVX_E_FAIL;

    const uint32_t clampedIdx = (page_index < handle->pageCount) ? page_index : (handle->pageCount - 1u);

    fz_page* page = nullptr;
    fz_stext_page* stext = nullptr;
    fz_rect bounds = fz_empty_rect;
    bool ok = false;

    fz_var(page);
    fz_var(stext);
    fz_try(ctx) {
        page = fz_load_page(ctx, handle->doc, static_cast<int>(clampedIdx));
        bounds = fz_bound_page(ctx, page);
        if (!IsValidPageBounds(bounds)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "Invalid page bounds");
        }
        fz_stext_options opts{};
        opts.flags = FZ_STEXT_CLIP | FZ_STEXT_DEHYPHENATE;
        stext = fz_new_stext_page_from_page(ctx, page, &opts);
        ok = (stext != nullptr);
    }
    fz_always(ctx) {
        if (page) fz_drop_page(ctx, page);
    }
    fz_catch(ctx) {
        if (g_host && g_host->log) {
            g_host->log(g_host->host_ctx, QVX_LOG_ERROR, fz_caught_message(ctx));
        }
        ok = false;
    }

    if (!ok || !stext) {
        if (stext) fz_drop_stext_page(ctx, stext);
        return QVX_E_FAIL;
    }

    MuPdfTextBuffer* buf = static_cast<MuPdfTextBuffer*>(std::calloc(1, sizeof(MuPdfTextBuffer)));
    if (!buf) {
        fz_drop_stext_page(ctx, stext);
        return QVX_E_OUTOFMEMORY;
    }

    const float pwPt = std::max(1.0f, bounds.x1 - bounds.x0);
    const float phPt = std::max(1.0f, bounds.y1 - bounds.y0);
    const float invPw = 1.0f / pwPt;
    const float invPh = 1.0f / phPt;

    constexpr uint32_t kMaxCharsPerPage = 100000u;
    uint32_t totalCharsSeen = 0;
    uint32_t totalNonWs = 0;
    uint32_t badChars = 0;
    bool aborted = false;
    bool oom = false;

    auto flushPendingToken = [&](bool& hasTok, uint32_t& tokUtf8Off, uint32_t& tokUtf8Len,
                                 QVX_NormQuad& tokQuad, uint8_t spaceAfter) noexcept -> bool {
        if (!hasTok) return true;
        QVX_TextToken tok{};
        tok.quad = tokQuad;
        tok.utf8_offset = tokUtf8Off;
        tok.utf8_len = tokUtf8Len;
        tok.confidence = 1.0f;
        tok.space_after = spaceAfter;
        if (!buf->tokens.Push(tok)) {
            oom = true;
            return false;
        }
        hasTok = false;
        tokUtf8Off = 0;
        tokUtf8Len = 0;
        return true;
    };

    for (fz_stext_block* blk = stext->first_block; blk != nullptr && !oom && totalCharsSeen < kMaxCharsPerPage; blk = blk->next) {
        if (cancel && cancel->check_cancel && cancel->check_cancel(cancel->user_data)) {
            aborted = true;
            break;
        }
        if (blk->type != FZ_STEXT_BLOCK_TEXT) continue;

        const uint32_t blockFirstLineIdx = buf->lines.count;

        for (fz_stext_line* ln = blk->u.t.first_line; ln != nullptr && !oom && totalCharsSeen < kMaxCharsPerPage; ln = ln->next) {
            const uint32_t lineTokStart = buf->tokens.count;
            bool hasPendingTok = false;
            uint32_t pendingTokOff = 0;
            uint32_t pendingTokLen = 0;
            QVX_NormQuad pendingTokQuad{};
            bool pendingSpaceBeforeNext = false;

            for (fz_stext_char* ch = ln->first_char; ch != nullptr && !oom; ch = ch->next) {
                if (totalCharsSeen >= kMaxCharsPerPage) break;
                ++totalCharsSeen;

                const int cp = ch->c;
                if (cp == 0x00AD || cp == 0xFEFF) continue;
                if (IsTextWhitespaceCp(cp)) {
                    if (hasPendingTok) {
                        if (!flushPendingToken(hasPendingTok, pendingTokOff, pendingTokLen, pendingTokQuad, 1)) break;
                    } else if (buf->tokens.count > lineTokStart) {
                        buf->tokens.data[buf->tokens.count - 1u].space_after = 1;
                    }
                    pendingSpaceBeforeNext = true;
                    continue;
                }

                ++totalNonWs;
                if (IsGarbledCodePoint(cp)) {
                    ++badChars;
                }

                char utf8Char[8]{};
                const int charBytes = (cp >= 0) ? fz_runetochar(utf8Char, cp) : 0;
                if (charBytes <= 0) continue;

                const QVX_NormQuad cq = NormalizeFzQuad(ch->quad, bounds, invPw, invPh);
                const bool isCjk = IsCjkTokenCodePoint(cp);
                const bool isDelim = IsDelimiterSplitCp(cp);

                if (isCjk || isDelim) {
                    if (hasPendingTok) {
                        if (!flushPendingToken(hasPendingTok, pendingTokOff, pendingTokLen, pendingTokQuad, 0)) break;
                    }
                    const uint32_t tokOff = buf->utf8Pool.count;
                    if (!buf->utf8Pool.AppendBytes(utf8Char, static_cast<uint32_t>(charBytes))) {
                        oom = true;
                        break;
                    }
                    QVX_TextToken tok{};
                    tok.quad = cq;
                    tok.utf8_offset = tokOff;
                    tok.utf8_len = static_cast<uint32_t>(charBytes);
                    tok.confidence = 1.0f;
                    tok.space_after = 0;
                    if (!buf->tokens.Push(tok)) {
                        oom = true;
                        break;
                    }
                    pendingSpaceBeforeNext = false;
                } else {
                    if (pendingSpaceBeforeNext && hasPendingTok) {
                        if (!flushPendingToken(hasPendingTok, pendingTokOff, pendingTokLen, pendingTokQuad, 1)) break;
                    }
                    pendingSpaceBeforeNext = false;
                    if (!hasPendingTok) {
                        hasPendingTok = true;
                        pendingTokOff = buf->utf8Pool.count;
                        pendingTokLen = 0;
                        pendingTokQuad = cq;
                    } else {
                        pendingTokQuad = UnionNormQuads(pendingTokQuad, cq);
                    }
                    if (!buf->utf8Pool.AppendBytes(utf8Char, static_cast<uint32_t>(charBytes))) {
                        oom = true;
                        break;
                    }
                    pendingTokLen += static_cast<uint32_t>(charBytes);
                }
            }

            if (!oom && hasPendingTok) {
                flushPendingToken(hasPendingTok, pendingTokOff, pendingTokLen, pendingTokQuad, 0);
            }
            if (oom) break;

            const uint32_t lineTokCount = buf->tokens.count - lineTokStart;
            if (lineTokCount == 0) continue;

            // Clear trailing space_after on the last token of the line
            buf->tokens.data[buf->tokens.count - 1u].space_after = 0;

            // Build contiguous UTF-8 line string from its tokens and compute union line quad
            const uint32_t lineUtf8Start = buf->utf8Pool.count;
            QVX_NormQuad lineQuad = buf->tokens.data[lineTokStart].quad;
            for (uint32_t ti = 0; ti < lineTokCount; ++ti) {
                const QVX_TextToken& tok = buf->tokens.data[lineTokStart + ti];
                if (ti > 0) {
                    lineQuad = UnionNormQuads(lineQuad, tok.quad);
                }
                if (tok.utf8_len > 0) {
                    // Copy bytes (reserve first so source pointer remains valid across realloc)
                    if (!buf->utf8Pool.Reserve(buf->utf8Pool.count + tok.utf8_len + 1u)) {
                        oom = true;
                        break;
                    }
                    std::memcpy(buf->utf8Pool.data + buf->utf8Pool.count,
                                buf->utf8Pool.data + tok.utf8_offset,
                                tok.utf8_len);
                    buf->utf8Pool.count += tok.utf8_len;
                    if (tok.space_after != 0 && (ti + 1u) < lineTokCount) {
                        buf->utf8Pool.data[buf->utf8Pool.count++] = ' ';
                    }
                }
            }
            if (oom) break;

            QVX_TextLine outLine{};
            outLine.quad = lineQuad;
            outLine.utf8_offset = lineUtf8Start;
            outLine.utf8_len = buf->utf8Pool.count - lineUtf8Start;
            outLine.token_start = lineTokStart;
            outLine.token_count = lineTokCount;
            outLine.confidence = 1.0f;
            outLine.flags = (ln->wmode == 1) ? QVX_TEXT_FLAG_VERTICAL : QVX_TEXT_FLAG_NONE;
            if (!buf->lines.Push(outLine)) {
                oom = true;
                break;
            }
        }

        // Mark the last non-empty line of this block as logical paragraph end
        if (!oom && buf->lines.count > blockFirstLineIdx) {
            buf->lines.data[buf->lines.count - 1u].flags |= QVX_TEXT_FLAG_PARA_END;
        }
    }

    fz_drop_stext_page(ctx, stext);

    if (aborted) {
        buf->FreeAll();
        std::free(buf);
        return QVX_E_ABORT;
    }
    if (oom) {
        buf->FreeAll();
        std::free(buf);
        return QVX_E_OUTOFMEMORY;
    }

    // Scanned / image-only PDF or severely garbled ToUnicode CMap -> let host fall back to OCR
    const bool garbled = (totalNonWs >= 8u && (static_cast<uint64_t>(badChars) * 100ull >= static_cast<uint64_t>(totalNonWs) * 45ull));
    if (totalNonWs == 0 || buf->lines.count == 0 || garbled) {
        buf->FreeAll();
        std::free(buf);
        return QVX_S_FALSE;
    }

    out_text->text_angle_deg = 0.0f;
    out_text->line_count = buf->lines.count;
    out_text->lines = buf->lines.data;
    out_text->token_count = buf->tokens.count;
    out_text->tokens = buf->tokens.data;
    out_text->utf8_pool_bytes = buf->utf8Pool.count;
    out_text->utf8_pool = buf->utf8Pool.data;
    out_text->plugin_private = buf;
    return QVX_OK;
}

void Dec_FreePageText(QVX_DecoderDoc /*doc*/, QVX_TextResult* text) {
    if (!text) return;
    if (text->plugin_private) {
        MuPdfTextBuffer* buf = static_cast<MuPdfTextBuffer*>(text->plugin_private);
        buf->FreeAll();
        std::free(buf);
    }
    std::memset(text, 0, sizeof(*text));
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
    &Dec_ExtractPageText,
    &Dec_FreePageText
};

// ============================================================================
// Dynamic Settings Parameters (Rendered automatically by QuickView Settings UI)
// ============================================================================

static const QVX_ParamOption kThemeOptionsEn[] = {
    { 0, "Paper Light" },
    { 1, "Warm Sepia" },
    { 2, "Dark Mode" }
};

static const QVX_ParamOption kThemeOptionsZh[] = {
    { 0, "\xE7\xBA\xB8\xE8\xB4\xA8\xE6\xB5\x85\xE8\x89\xB2 (Paper Light)" },
    { 1, "\xE6\x8A\xA4\xE7\x9C\xBC\xE6\x9A\x96\xE9\xBB\x84 (Warm Sepia)" },
    { 2, "\xE6\xB7\xB1\xE8\x89\xB2\xE5\xA4\x9C\xE9\x97\xB4 (Dark Mode)" }
};

static QVX_ParamOption g_fontOptions[4 + (sizeof(kCuratedFonts) / sizeof(kCuratedFonts[0]))]{};
static uint32_t g_fontOptionCount = 0;

void RebuildFontOptions(bool zh) noexcept {
    uint32_t n = 0;
    g_fontOptions[n++] = { 0, zh ? "\xE8\xB7\x9F\xE9\x9A\x8F\xE6\x96\x87\xE6\xA1\xA3" : "Document Default" };
    g_fontOptions[n++] = { 1, zh ? "\xE6\x97\xA0\xE8\xA1\xAC\xE7\xBA\xBF\xE4\xBD\x93 (Sans-serif)" : "Sans-serif (System)" };
    g_fontOptions[n++] = { 2, zh ? "\xE8\xA1\xAC\xE7\xBA\xBF\xE4\xBD\x93 (Serif)" : "Serif (System)" };
    g_fontOptions[n++] = { 3, zh ? "\xE7\xAD\x89\xE5\xAE\xBD\xE5\xAD\x97\xE4\xBD\x93 (Monospace)" : "Monospace (System)" };

    for (const auto& entry : kCuratedFonts) {
        if (DoesWinFontFileExist(entry.regularFile)) {
            g_fontOptions[n++] = { entry.id, zh ? entry.labelZh : entry.labelEn };
        }
    }
    g_fontOptionCount = n;
}

static const QVX_ParamOption kDensityOptionsEn[] = {
    { 0, "Compact" },
    { 1, "Standard" },
    { 2, "Relaxed" }
};

static const QVX_ParamOption kDensityOptionsZh[] = {
    { 0, "\xE7\xB4\xA7\xE5\x87\x91 (Compact)" },
    { 1, "\xE6\xA0\x87\xE5\x87\x86 (Standard)" },
    { 2, "\xE5\xAE\xBD\xE6\x9D\xBE (Relaxed)" }
};

QVX_ParamDesc g_params[7]{};

void RebuildParamDescs() noexcept {
    const bool zh = g_isZh.load(std::memory_order_acquire);

    // 0: font_size
    g_params[0] = QVX_ParamDesc{};
    g_params[0].struct_size = sizeof(QVX_ParamDesc);
    g_params[0].id = "font_size";
    g_params[0].label = zh ? "\xE7\x94\xB5\xE5\xAD\x90\xE4\xB9\xA6\xE5\xAD\x97\xE5\x8F\xB7" : "E-Book Font Size";
    g_params[0].tooltip = zh
        ? "\xE6\xB5\x81\xE5\xBC\x8F\xE7\x94\xB5\xE5\xAD\x90\xE4\xB9\xA6 (EPUB/MOBI/FB2) \xE9\xBB\x98\xE8\xAE\xA4\xE5\xAD\x97\xE5\x8F\xB7\xEF\xBC\x8C\xE4\xBF\xAE\xE6\x94\xB9\xE5\x90\x8E\xE8\x87\xAA\xE5\x8A\xA8\xE9\x87\x8D\xE6\x8E\x92\xE9\xA1\xB5\xE6\x95\xB0"
        : "Base font size for reflowable e-books (EPUB/MOBI/FB2); triggers automatic page reflow.";
    g_params[0].group = zh ? "\xE6\x8E\x92\xE7\x89\x88\xE4\xB8\x8E\xE9\x98\x85\xE8\xAF\xBB" : "Typography & Reading";
    g_params[0].type = QVX_PARAM_TYPE_INT;
    g_params[0].int_param = { 8, 32, 1, 14, "%d pt" };

    // 1: page_width
    g_params[1] = QVX_ParamDesc{};
    g_params[1].struct_size = sizeof(QVX_ParamDesc);
    g_params[1].id = "page_width";
    g_params[1].label = zh ? "\xE7\x94\xB5\xE5\xAD\x90\xE4\xB9\xA6\xE7\x89\x88\xE5\xBF\x83\xE5\xAE\xBD\xE5\xBA\xA6" : "E-Book Page Width";
    g_params[1].tooltip = zh
        ? "\xE6\xB5\x81\xE5\xBC\x8F\xE7\x94\xB5\xE5\xAD\x90\xE4\xB9\xA6\xE9\x80\xBB\xE8\xBE\x91\xE7\x89\x88\xE5\xBF\x83\xE5\xAE\xBD\xE5\xBA\xA6\xEF\xBC\x88\xE9\xAB\x98\xE5\xBA\xA6\xE6\x8C\x89 A \xE7\xB3\xBB\xE5\x88\x97\xE6\xAF\x94\xE4\xBE\x8B\xE8\x87\xAA\xE5\x8A\xA8\xE8\xAE\xA1\xE7\xAE\x97\xEF\xBC\x89"
        : "Logical page width for reflowable e-books (height scales automatically with A-series ratio).";
    g_params[1].group = g_params[0].group;
    g_params[1].type = QVX_PARAM_TYPE_INT;
    g_params[1].int_param = { 360, 1200, 40, 600, "%d pt" };

    // 2: theme
    g_params[2] = QVX_ParamDesc{};
    g_params[2].struct_size = sizeof(QVX_ParamDesc);
    g_params[2].id = "theme";
    g_params[2].label = zh ? "\xE9\x98\x85\xE8\xAF\xBB\xE4\xB8\xBB\xE9\xA2\x98" : "Reading Theme";
    g_params[2].tooltip = zh
        ? "\xE6\x8E\xA7\xE5\x88\xB6\xE6\x96\x87\xE6\xA1\xA3\xE7\x94\xBB\xE5\xB8\x83\xE5\xBA\x95\xE8\x89\xB2\xE4\xB8\x8E\xE7\x94\xB5\xE5\xAD\x90\xE4\xB9\xA6\xE6\x96\x87\xE5\xAD\x97\xE9\x85\x8D\xE8\x89\xB2"
        : "Controls opaque canvas fill and e-book typography colors.";
    g_params[2].group = g_params[0].group;
    g_params[2].type = QVX_PARAM_TYPE_ENUM;
    g_params[2].enum_param = { 0, 3, zh ? kThemeOptionsZh : kThemeOptionsEn };

    // 3: font_family (dynamically populated from installed system reading fonts)
    RebuildFontOptions(zh);
    g_params[3] = QVX_ParamDesc{};
    g_params[3].struct_size = sizeof(QVX_ParamDesc);
    g_params[3].id = "font_family";
    g_params[3].label = zh ? "\xE9\x98\x85\xE8\xAF\xBB\xE5\xAD\x97\xE4\xBD\x93" : "Reading Font";
    g_params[3].tooltip = zh
        ? "\xE4\xBB\x8E\xE5\xBD\x93\xE5\x89\x8D\xE7\xB3\xBB\xE7\xBB\x9F\xE5\xB7\xB2\xE5\xAE\x89\xE8\xA3\x85\xE7\x9A\x84\xE9\x98\x85\xE8\xAF\xBB\xE5\xAD\x97\xE4\xBD\x93\xE4\xB8\xAD\xE9\x80\x89\xE6\x8B\xA9\xEF\xBC\x8C\xE6\x88\x96\xE4\xBD\xBF\xE7\x94\xA8\xE9\x80\x9A\xE7\x94\xA8\xE5\xAD\x97\xE6\x97\x8F"
        : "Choose from reading fonts installed on this system, or a generic system font family.";
    g_params[3].group = g_params[0].group;
    g_params[3].type = QVX_PARAM_TYPE_ENUM;
    g_params[3].enum_param = { 0, g_fontOptionCount, g_fontOptions };

    // 4: layout_density
    g_params[4] = QVX_ParamDesc{};
    g_params[4].struct_size = sizeof(QVX_ParamDesc);
    g_params[4].id = "layout_density";
    g_params[4].label = zh ? "\xE8\xA1\x8C\xE8\xB7\x9D\xE4\xB8\x8E\xE9\xA1\xB5\xE8\xBE\xB9\xE8\xB7\x9D" : "Line Spacing & Margins";
    g_params[4].tooltip = zh
        ? "\xE8\xB0\x83\xE8\x8A\x82\xE7\x94\xB5\xE5\xAD\x90\xE4\xB9\xA6\xE6\x8E\x92\xE7\x89\x88\xE5\xAF\x86\xE5\xBA\xA6\xEF\xBC\x88\xE8\xA1\x8C\xE9\xAB\x98\xE4\xB8\x8E\xE9\xA1\xB5\xE9\x9D\xA2\xE7\x95\x99\xE7\x99\xBD\xEF\xBC\x89"
        : "Adjusts e-book line height and page padding density.";
    g_params[4].group = g_params[0].group;
    g_params[4].type = QVX_PARAM_TYPE_ENUM;
    g_params[4].enum_param = { 1, 3, zh ? kDensityOptionsZh : kDensityOptionsEn };

    // 5: ignore_doc_css
    g_params[5] = QVX_ParamDesc{};
    g_params[5].struct_size = sizeof(QVX_ParamDesc);
    g_params[5].id = "ignore_doc_css";
    g_params[5].label = zh ? "\xE5\xBF\xBD\xE7\x95\xA5\xE6\x96\x87\xE6\xA1\xA3\xE5\x86\x85\xE7\xBD\xAE\xE6\xA0\xB7\xE5\xBC\x8F" : "Ignore Document CSS";
    g_params[5].tooltip = zh
        ? "\xE5\xBC\x80\xE5\x90\xAF\xE5\x90\x8E\xE5\xBF\xBD\xE7\x95\xA5 EPUB/FB2 \xE8\x87\xAA\xE5\xB8\xA6 CSS\xEF\xBC\x8C\xE5\xBC\xBA\xE5\x88\xB6\xE4\xBD\xBF\xE7\x94\xA8\xE4\xB8\x8A\xE6\x96\xB9\xE7\xBB\x9F\xE4\xB8\x80\xE6\x8E\x92\xE7\x89\x88\xE4\xB8\x8E\xE4\xB8\xBB\xE9\xA2\x98"
        : "Ignore embedded publisher CSS in EPUB/FB2 and enforce clean unified typography.";
    g_params[5].group = g_params[0].group;
    g_params[5].type = QVX_PARAM_TYPE_BOOL;
    g_params[5].bool_param = { false };

    // 6: takeover_pdf
    g_params[6] = QVX_ParamDesc{};
    g_params[6].struct_size = sizeof(QVX_ParamDesc);
    g_params[6].id = "takeover_pdf";
    g_params[6].label = zh ? "\xE6\x8E\xA5\xE7\xAE\xA1 PDF \xE6\xB8\xB2\xE6\x9F\x93" : "Take Over PDF Rendering";
    g_params[6].tooltip = zh
        ? "\xE5\xBC\x80\xE5\x90\xAF\xE5\x90\x8E\xE4\xBD\xBF\xE7\x94\xA8 MuPDF \xE6\xB8\xB2\xE6\x9F\x93 PDF\xEF\xBC\x88\xE6\x94\xAF\xE6\x8C\x81 CMYK / PDF 2.0\xEF\xBC\x89\xEF\xBC\x9B\xE5\x85\xB3\xE9\x97\xAD\xE5\x88\x99\xE5\x9B\x9E\xE9\x80\x80\xE7\xB3\xBB\xE7\xBB\x9F Windows.Data.Pdf"
        : "Use MuPDF for PDF rendering (CMYK & PDF 2.0 support); disable to fall back to Windows.Data.Pdf.";
    g_params[6].group = zh ? "\xE6\xA0\xBC\xE5\xBC\x8F\xE8\xB7\xAF\xE7\x94\xB1" : "Format Routing";
    g_params[6].type = QVX_PARAM_TYPE_BOOL;
    g_params[6].bool_param = { true };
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

uint32_t Plugin_GetParamCount(void) {
    return static_cast<uint32_t>(sizeof(g_params) / sizeof(g_params[0]));
}

const QVX_ParamDesc* Plugin_GetParamDesc(uint32_t index) {
    if (index >= Plugin_GetParamCount()) return nullptr;
    return &g_params[index];
}

int32_t Plugin_SetParamNumber(const char* param_id, float value) {
    if (!param_id) return QVX_E_INVALIDARG;
    if (std::strcmp(param_id, "font_size") == 0) {
        g_fontSizePt.store(std::clamp(value, 8.0f, 32.0f), std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "page_width") == 0) {
        g_pageWidthPt.store(std::clamp(value, 360.0f, 1200.0f), std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "theme") == 0) {
        g_themeMode.store(std::clamp(static_cast<int32_t>(std::lround(value)), 0, 2), std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "font_family") == 0) {
        const int32_t v = static_cast<int32_t>(std::lround(value));
        if ((v >= 0 && v <= 3) || FindCuratedFontById(v) != nullptr) {
            g_fontFamily.store(v, std::memory_order_release);
        } else {
            g_fontFamily.store(0, std::memory_order_release);
        }
        return QVX_OK;
    }
    if (std::strcmp(param_id, "layout_density") == 0) {
        g_layoutDensity.store(std::clamp(static_cast<int32_t>(std::lround(value)), 0, 2), std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "ignore_doc_css") == 0) {
        g_ignoreDocCss.store(value >= 0.5f, std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "takeover_pdf") == 0) {
        g_takeoverPdf.store(value >= 0.5f, std::memory_order_release);
        return QVX_OK;
    }
    return QVX_S_FALSE;
}

const QVX_PluginHeader g_pluginHeader = {
    sizeof(QVX_PluginHeader),
    QVX_ABI_VERSION_CURRENT,
    kPluginId,
    "MuPDF Document & E-Book Decoder",
    "QuickView Core Team",
    QVX_PLUGIN_VERSION_STR,
    QVX_FLAG_NONE, // fz_document is not thread-safe; Host serializes per-doc via locked 2-slot LRU cache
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
    if (!host || !out_header || host->struct_size < sizeof(QVX_HostServices) || !host->alloc_buffer) {
        return false;
    }
    g_host = host;
    RebuildParamDescs();
    *out_header = &g_pluginHeader;
    return true;
}

QVX_API void qvx_shutdown(void) {
    g_host = nullptr;
}

} // extern "C"
