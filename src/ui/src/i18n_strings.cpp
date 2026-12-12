// Localized UTF-8 string lookup backed by auto-generated per-language .rdata blobs.
#include "qv_ui/i18n_strings.h"
#include <array>
#include <cstddef>

namespace qv::ui {
namespace detail {
extern const char kI18nBlob_en[]; extern const size_t kI18nBlobLen_en;
extern const char kI18nBlob_zh_cn[]; extern const size_t kI18nBlobLen_zh_cn;
extern const char kI18nBlob_zh_tw[]; extern const size_t kI18nBlobLen_zh_tw;
extern const char kI18nBlob_ja[]; extern const size_t kI18nBlobLen_ja;
extern const char kI18nBlob_ru[]; extern const size_t kI18nBlobLen_ru;
extern const char kI18nBlob_de[]; extern const size_t kI18nBlobLen_de;
extern const char kI18nBlob_es[]; extern const size_t kI18nBlobLen_es;
extern const char kI18nBlob_fr[]; extern const size_t kI18nBlobLen_fr;
} // namespace detail
namespace {
struct BlobRef { const char* data; size_t len; };

// Single-language lazy cache (UI thread only): zero-initialized in .bss.
// Each std::string_view points directly into an immutable static kI18nBlob_*
// .rdata array, so previously returned views remain valid across language switches.
struct ActiveLanguageCache {
    std::array<std::string_view, kStringCount> entries{};
    uint32_t loaded_lang_plus_one = 0u; // 0 = unloaded; otherwise (lang_index + 1)
};
ActiveLanguageCache g_active_cache{};

void LoadLanguageCache(ActiveLanguageCache& cache, uint32_t li) noexcept {
    const BlobRef blobs[kLanguageCount] = {
        {detail::kI18nBlob_en, detail::kI18nBlobLen_en},
        {detail::kI18nBlob_zh_cn, detail::kI18nBlobLen_zh_cn},
        {detail::kI18nBlob_zh_tw, detail::kI18nBlobLen_zh_tw},
        {detail::kI18nBlob_ja, detail::kI18nBlobLen_ja},
        {detail::kI18nBlob_ru, detail::kI18nBlobLen_ru},
        {detail::kI18nBlob_de, detail::kI18nBlobLen_de},
        {detail::kI18nBlob_es, detail::kI18nBlobLen_es},
        {detail::kI18nBlob_fr, detail::kI18nBlobLen_fr},
    };
    const char* p = blobs[li].data;
    const size_t total = blobs[li].len;
    uint32_t si = 0u;
    size_t off = 0u;
    for (; si < kStringCount && off < total; ++si) {
        size_t end = off;
        while (end < total && p[end] != '\0') ++end;
        cache.entries[si] = std::string_view(p + off, end - off);
        off = (end < total) ? (end + 1u) : total;
    }
    for (; si < kStringCount; ++si) {
        cache.entries[si] = {};
    }
    cache.loaded_lang_plus_one = li + 1u;
}
char AsciiLower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
bool StartsWithI(std::string_view s, std::string_view pfx) noexcept {
    if (s.size() < pfx.size()) return false;
    for (size_t i = 0u; i < pfx.size(); ++i) if (AsciiLower(s[i]) != AsciiLower(pfx[i])) return false;
    return true;
}
bool HasTokenI(std::string_view s, std::string_view tok) noexcept {
    if (tok.empty() || s.size() < tok.size()) return false;
    for (size_t i = 0u; i + tok.size() <= s.size(); ++i) {
        bool ok = true;
        for (size_t j = 0u; j < tok.size(); ++j) if (AsciiLower(s[i + j]) != AsciiLower(tok[j])) { ok = false; break; }
        if (!ok) continue;
        const size_t r = i + tok.size();
        if ((i == 0u || s[i - 1u] == '-' || s[i - 1u] == '_') && (r == s.size() || s[r] == '-' || s[r] == '_')) return true;
    }
    return false;
}
} // namespace
std::string_view GetString(Language lang, StringId id) noexcept {
    const uint32_t sid = static_cast<uint32_t>(id);
    if (sid >= kStringCount) return {};
    const uint8_t raw = static_cast<uint8_t>(lang);
    const uint32_t li = (raw >= 1u && raw <= kLanguageCount) ? static_cast<uint32_t>(raw - 1u) : 0u;
    if (g_active_cache.loaded_lang_plus_one != li + 1u) {
        LoadLanguageCache(g_active_cache, li);
    }
    return g_active_cache.entries[sid];
}
Language ResolveAutoLanguage(std::string_view bcp47) noexcept {
    if (bcp47.empty()) return Language::EnUs;
    if (StartsWithI(bcp47, "zh")) {
        if (HasTokenI(bcp47, "tw") || HasTokenI(bcp47, "hk") || HasTokenI(bcp47, "mo") || HasTokenI(bcp47, "hant"))
            return Language::ZhTw;
        return Language::ZhCn;
    }
    if (StartsWithI(bcp47, "ja")) return Language::JaJp;
    if (StartsWithI(bcp47, "ru")) return Language::RuRu;
    if (StartsWithI(bcp47, "de")) return Language::DeDe;
    if (StartsWithI(bcp47, "es")) return Language::EsEs;
    if (StartsWithI(bcp47, "fr")) return Language::FrFr;
    return Language::EnUs;
}
bool IsCjkLanguage(Language lang) noexcept {
    return lang == Language::ZhCn || lang == Language::ZhTw || lang == Language::JaJp;
}
std::string_view LanguageBcp47(Language lang) noexcept {
    switch (lang) {
        case Language::EnUs: return "en-US"; case Language::ZhCn: return "zh-CN";
        case Language::ZhTw: return "zh-TW"; case Language::JaJp: return "ja-JP";
        case Language::RuRu: return "ru-RU"; case Language::DeDe: return "de-DE";
        case Language::EsEs: return "es-ES"; case Language::FrFr: return "fr-FR";
        default:             return "en-US";
    }
}
} // namespace qv::ui
