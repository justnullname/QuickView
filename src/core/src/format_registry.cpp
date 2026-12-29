#include "qv_core/format_registry.h"
#include "qv_core/plugin_host.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <array>

namespace qv::core {

namespace {

bool ContainsAsciiExt(const std::vector<std::string>& list, std::string_view ext_utf8) noexcept {
    if (ext_utf8.empty()) return false;
    for (const auto& e : list) {
        if (EqualsIgnoreCaseAscii(e, ext_utf8)) return true;
    }
    return false;
}

void AppendUniqueLower(std::vector<std::string>& list, std::string_view ext_utf8) {
    if (ext_utf8.size() < 2u || ext_utf8.front() != '.') return;
    std::string low = ToLowerAscii(ext_utf8);
    if (std::find(list.begin(), list.end(), low) == list.end()) {
        list.push_back(std::move(low));
    }
}

bool IsPluginEnabledInConfig(std::string_view plugin_id, const AppConfig& cfg) noexcept {
    for (const auto& pc : cfg.plugin_configs) {
        if (pc.plugin_id == plugin_id) return pc.enabled;
    }
    return true;
}

bool IsLatencySensitiveMatch(const PluginDescriptor& p,
                             std::string_view ext_lower,
                             const AppConfig& cfg) noexcept {
    if (p.incompatible_abi || !p.has_decoder_meta) return false;
    if ((p.interfaces_mask & (1u << QVX_IFACE_DECODER)) == 0u) return false;
    if (p.decoder.priority != static_cast<uint8_t>(QVX_DECODER_PRIORITY_OVERRIDE)) return false;
    if (!IsPluginEnabledInConfig(p.id, cfg)) return false;
    return FormatRegistry::EffectiveTakeoverEnabled(p, ext_lower, cfg);
}

} // namespace

bool FormatRegistry::EffectiveTakeoverEnabled(const PluginDescriptor& p,
                                              std::string_view ext_lower,
                                              const AppConfig& cfg) noexcept {
    const BuiltInDecodeTier tier = GetBuiltInDecodeTier(ext_lower);
    bool default_on = (tier != BuiltInDecodeTier::FastBuiltIn);
    const PluginConfigEntry* pc = cfg.FindPluginConfig(p.id);
    if (!pc) return default_on;

    std::string ext_key("takeover_");
    ext_key.append(ext_lower.starts_with('.') ? ext_lower.substr(1u) : ext_lower);
    bool has_global = false, global_on = default_on;
    bool has_ext = false, ext_on = default_on;
    for (const auto& pr : pc->params) {
        if (pr.is_string) continue;
        if (pr.key == "takeover_builtin") {
            has_global = true;
            global_on = (pr.num_val >= 0.5f);
        } else if (EqualsIgnoreCaseAscii(pr.key, ext_key)) {
            has_ext = true;
            ext_on = (pr.num_val >= 0.5f);
        }
    }
    if (has_ext) return ext_on;
    if (has_global) return global_on;
    return default_on;
}

bool FormatRegistry::NeedsPreFrame0Plugin(std::string_view ext_utf8,
                                          const AppConfig& cfg) noexcept {
    if (ext_utf8.empty()) return false;
    if (ContainsAsciiExt(cfg.active_override_exts, ext_utf8)) return true;
    if (!IsAssociableExtension(ext_utf8)) return true;
    if (GetBuiltInDecodeTier(ext_utf8) == BuiltInDecodeTier::SlowOsFallback &&
        cfg.active_override_exts.empty()) {
        return true;
    }
    return false;
}

void FormatRegistry::SyncFromPluginHost(const IPluginHost& host, const ConfigStore& cfg_store) {
    const AppConfig& cfg = cfg_store.Config();
    std::vector<std::string> imgs, docs, medias, overrides;
    for (const auto& p : host.Plugins()) {
        if (p.incompatible_abi || !p.has_decoder_meta) continue;
        if ((p.interfaces_mask & (1u << QVX_IFACE_DECODER)) == 0u) continue;
        if (!IsPluginEnabledInConfig(p.id, cfg)) continue;
        const bool is_media = (p.interfaces_mask & (1u << QVX_IFACE_MEDIA_STREAM)) != 0u;
        for (const auto& raw_ext : p.decoder.extensions) {
            const std::string ext = ToLowerAscii(raw_ext);
            if (p.decoder.role == static_cast<uint8_t>(QVX_DECODER_ROLE_DOCUMENT)) {
                if (!IsDocumentExtension(ext)) AppendUniqueLower(docs, ext);
            } else if (is_media && p.decoder.role == static_cast<uint8_t>(QVX_DECODER_ROLE_UNKNOWN)) {
                AppendUniqueLower(medias, ext);
            } else {
                if (!IsSupportedExtension(ext) && !IsArchiveExtension(ext)) AppendUniqueLower(imgs, ext);
            }
            if (IsLatencySensitiveMatch(p, ext, cfg)) {
                AppendUniqueLower(overrides, ext);
            }
        }
    }
    std::sort(overrides.begin(), overrides.end());
    std::lock_guard<std::mutex> lk(mtx_);
    extra_image_exts_ = std::move(imgs);
    extra_doc_exts_ = std::move(docs);
    extra_media_exts_ = std::move(medias);
    active_override_exts_ = std::move(overrides);
    has_plugin_exts_.store(!extra_image_exts_.empty() || !extra_doc_exts_.empty() || !extra_media_exts_.empty(),
                           std::memory_order_release);
    has_override_exts_.store(!active_override_exts_.empty(), std::memory_order_release);
}

bool FormatRegistry::SyncAndPersistOverrides(const IPluginHost& host, ConfigStore& cfg_store) {
    SyncFromPluginHost(host, cfg_store);
    std::vector<std::string> snap = ActiveOverrideExtensions();
    if (cfg_store.Config().active_override_exts != snap) {
        cfg_store.Config().active_override_exts = std::move(snap);
        cfg_store.CommitMutation(kDomLocal);
        return true;
    }
    return false;
}

bool FormatRegistry::IsPlaylistImage(std::string_view ext_utf8) const noexcept {
    if (IsPlaylistImageExtension(ext_utf8)) return true;
    if (!has_plugin_exts_.load(std::memory_order_acquire) || IsArchiveExtension(ext_utf8)) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    return ContainsAsciiExt(extra_image_exts_, ext_utf8);
}

bool FormatRegistry::IsDocument(std::string_view ext_utf8) const noexcept {
    if (IsDocumentExtension(ext_utf8)) return true;
    if (!has_plugin_exts_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    return ContainsAsciiExt(extra_doc_exts_, ext_utf8);
}

bool FormatRegistry::IsArchiveOrSupported(std::string_view ext_utf8) const noexcept {
    if (IsAssociableExtension(ext_utf8)) return true;
    if (!has_plugin_exts_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    return ContainsAsciiExt(extra_image_exts_, ext_utf8) ||
           ContainsAsciiExt(extra_doc_exts_, ext_utf8) ||
           ContainsAsciiExt(extra_media_exts_, ext_utf8);
}

bool FormatRegistry::IsHeavyDecodeExtension(std::string_view ext_utf8) const noexcept {
    if (ext_utf8.empty()) return false;
    const BuiltInDecodeTier tier = GetBuiltInDecodeTier(ext_utf8);
    if (tier == BuiltInDecodeTier::HeavyBuiltIn || tier == BuiltInDecodeTier::SlowOsFallback) {
        return true;
    }
    if (tier == BuiltInDecodeTier::Unknown) return true;
    if (!has_override_exts_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    return ContainsAsciiExt(active_override_exts_, ext_utf8);
}

bool FormatRegistry::IsPluginOverrideActive(std::string_view ext_utf8) const noexcept {
    if (!has_override_exts_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    return ContainsAsciiExt(active_override_exts_, ext_utf8);
}

std::vector<std::string> FormatRegistry::ExtraImageExtensions() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return extra_image_exts_;
}

std::vector<std::string> FormatRegistry::ExtraDocumentExtensions() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return extra_doc_exts_;
}

std::vector<std::string> FormatRegistry::ActiveOverrideExtensions() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return active_override_exts_;
}

void FormatRegistry::BuildOpenDialogFilterGroups(std::span<const std::string_view> cat_labels_utf8,
                                                 std::string_view all_supported_lbl,
                                                 std::vector<OpenFilterGroup>& out_groups) const {
    static constexpr std::array<std::string_view, static_cast<size_t>(AssocExtCategory::Count)> kDefaultLabels = {
        "Standard Raster",
        "Modern & Vector",
        "Pro / HDR / Legacy",
        "Camera RAW",
        "Extended / Cinema RAW",
        "Documents, Comics & Archives",
    };

    out_groups.clear();
    out_groups.reserve(static_cast<size_t>(AssocExtCategory::Count) + 1u);

    std::vector<std::string> extra;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& ex : extra_image_exts_) if (!IsAssociableExtension(ex)) AppendUniqueLower(extra, ex);
        for (const auto& ex : extra_doc_exts_)   if (!IsAssociableExtension(ex)) AppendUniqueLower(extra, ex);
        for (const auto& ex : extra_media_exts_) if (!IsAssociableExtension(ex)) AppendUniqueLower(extra, ex);
    }

    OpenFilterGroup all_grp{};
    all_grp.label_utf8 = all_supported_lbl.empty() ? std::string("All Supported Files") : std::string(all_supported_lbl);
    all_grp.extensions.reserve(kAllAssociableExtensions.size() + extra.size());
    for (const auto e : kAllAssociableExtensions) all_grp.extensions.emplace_back(e);
    for (const auto& e : extra) all_grp.extensions.push_back(e);
    out_groups.push_back(std::move(all_grp));

    for (size_t ci = 0; ci < static_cast<size_t>(AssocExtCategory::Count); ++ci) {
        const auto cat = static_cast<AssocExtCategory>(ci);
        OpenFilterGroup grp{};
        const std::string_view lbl = (ci < cat_labels_utf8.size() && !cat_labels_utf8[ci].empty())
                                         ? cat_labels_utf8[ci] : kDefaultLabels[ci];
        grp.label_utf8.assign(lbl);
        const auto built = GetExtensionsByCategory(cat);
        grp.extensions.reserve(built.size() + (cat == AssocExtCategory::Archive ? extra.size() : 0u));
        for (const auto e : built) grp.extensions.emplace_back(e);
        if (cat == AssocExtCategory::Archive) {
            for (const auto& e : extra) grp.extensions.push_back(e);
        }
        out_groups.push_back(std::move(grp));
    }
}

} // namespace qv::core
