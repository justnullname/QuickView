#pragma once
#include "qv_core/config_store.h"
#include "qv_core/supported_extensions.h"
#include <atomic>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core {

struct PluginDescriptor;
class IPluginHost;

struct OpenFilterGroup {
    std::string              label_utf8{};
    std::vector<std::string> extensions{};
};

// Single-source runtime format registry combining compile-time built-ins with
// enabled plugin-declared decoder extensions and latency-sensitive overrides.
class FormatRegistry {
public:
    FormatRegistry() = default;

    FormatRegistry(const FormatRegistry&) = delete;
    FormatRegistry& operator=(const FormatRegistry&) = delete;

    // Pure capability formula:
    //   IsLatencySensitive(p, ext) := Has(DECODER) && priority==OVERRIDE && enabled && EffectiveTakeoverEnabled(p, ext, cfg)
    // Anti-hijack default:
    //   FastBuiltIn formats default to takeover OFF unless user explicitly enables takeover_builtin / takeover_<ext>.
    //   SlowOsFallback & plugin-only formats default to takeover ON unless user explicitly disables it.
    static bool EffectiveTakeoverEnabled(const PluginDescriptor& p,
                                         std::string_view ext_lower,
                                         const AppConfig& cfg) noexcept;

    // ~10ns pre-Frame-0 check driven by persisted config.local.active_override_exts.
    static bool NeedsPreFrame0Plugin(std::string_view ext_utf8,
                                     const AppConfig& cfg) noexcept;

    // Merges enabled plugin decoder extensions & computes active_override_exts.
    // Returns true if the active override snapshot changed relative to out_override_exts.
    void SyncFromPluginHost(const IPluginHost& host, const ConfigStore& cfg_store);

    // Syncs host -> FormatRegistry and updates cfg_store.Config().active_override_exts (marking
    // kDomLocal ONLY if the vector actually changed). Returns true if persisted snapshot changed.
    bool SyncAndPersistOverrides(const IPluginHost& host, ConfigStore& cfg_store);

    bool IsPlaylistImage(std::string_view ext_utf8) const noexcept;
    bool IsDocument(std::string_view ext_utf8) const noexcept;
    bool IsArchiveOrSupported(std::string_view ext_utf8) const noexcept;
    bool IsHeavyDecodeExtension(std::string_view ext_utf8) const noexcept;
    bool IsPluginOverrideActive(std::string_view ext_utf8) const noexcept;

    std::vector<std::string> ExtraImageExtensions() const;
    std::vector<std::string> ExtraDocumentExtensions() const;
    std::vector<std::string> ActiveOverrideExtensions() const;

    // Builds localized Open-File dialog filter groups combining built-in categories + active plugin formats.
    void BuildOpenDialogFilterGroups(std::span<const std::string_view> cat_labels_utf8,
                                     std::string_view all_supported_lbl,
                                     std::vector<OpenFilterGroup>& out_groups) const;

private:
    mutable std::mutex       mtx_;
    std::atomic<bool>        has_plugin_exts_{false};
    std::atomic<bool>        has_override_exts_{false};
    std::vector<std::string> extra_image_exts_{};
    std::vector<std::string> extra_doc_exts_{};
    std::vector<std::string> extra_media_exts_{};
    std::vector<std::string> active_override_exts_{};
};

} // namespace qv::core
