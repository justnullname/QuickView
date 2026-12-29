#pragma once
#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_core/file_navigator.h"
#include "qvx_core.h"
#include "qvx_decoder.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core {

inline constexpr size_t   kMaxPluginManifestBytes = 1024u * 1024u; // 1 MiB
inline constexpr uint32_t kMaxPluginScanDepth     = 3u;
inline constexpr uint32_t kMaxQvxFrameDim         = 65536u;
inline constexpr uint64_t kMaxQvxFrameBytes       = 1024ull * 1024ull * 1024ull; // 1 GiB
inline constexpr uint64_t kMaxQvxGainmapBytes     = 256ull * 1024ull * 1024ull;  // 256 MiB
inline constexpr size_t   kDecoderLruCacheSlots   = 2u;
inline constexpr uint32_t kPluginsCacheSchemaVer  = 4u;
inline constexpr uint32_t kRequiredAbiMajor       = 3u;
inline constexpr uint32_t kRequiredAbiMinor       = 3u;

struct PluginRootDir {
    std::string path_utf8{};
    bool        is_builtin_msix = false;
    bool        is_app_dir = false;
    bool        writable = false;
};

struct SemVer {
    uint32_t major = 0u;
    uint32_t minor = 0u;
    uint32_t patch = 0u;

    auto operator<=>(const SemVer&) const noexcept = default;
};

inline constexpr SemVer kCurrentHostVersion{7u, 0u, 0u};

struct PluginI18nEntry {
    std::string lang_lower{};
    std::string text_utf8{};
};

struct ContributedCommand {
    std::string                  id{};             // Canonical "ext.<plugin_id>.<id>"
    std::string                  raw_id{};         // Raw manifest id passed to execute_command
    std::string                  title_utf8{};     // Resolved localized title
    std::vector<PluginI18nEntry> title_i18n{};
    std::string                  icon_id{};        // Derived "ext.<plugin_id>.<raw_id>"
    std::string                  icon_svg_path{};  // 24x24 SVG path 'd'
    uint32_t                     required_mask = WHEN_NONE;
    uint32_t                     forbidden_mask = WHEN_NONE;
    bool                         bindable = true;
};

struct ContributedToolbarItem {
    std::string command_id{};      // Canonical "ext.<plugin_id>.<id>"
    uint8_t     mode = 0u;         // 0=standard, 1=animated, 2=ocr, 3=compare
    int32_t     order = 100;
    bool        required = false;
    bool        has_badge = false;
};

struct ContributedMenuItem {
    std::string command_id{};      // Canonical "ext.<plugin_id>.<id>"
    std::string group{};           // "top_bar", "tools", "file", "transform"
    int32_t     order = 100;
};

struct ContributedKeybinding {
    std::string command_id{};      // Canonical "ext.<plugin_id>.<id>"
    uint16_t    vk = 0u;
    uint8_t     modifiers = 0u;    // kHkModCtrl/Shift/Alt
};

struct PluginDecoderMeta {
    uint8_t                  role = 0u;     // QVX_DecoderRole
    uint8_t                  priority = 0u; // QVX_DecoderPriority
    uint32_t                 caps = 0u;     // QVX_DecoderCaps
    std::vector<std::string> extensions{};  // Lowercase with leading dot
};

struct PluginInfoRowHook {
    std::vector<std::string> extensions{};  // Lowercase with leading dot; empty = all files
    int32_t                  order = 100;
};

struct PluginInfoRowCopy {
    std::string key_utf8{};
    std::string value_utf8{};
    std::string copy_utf8{};
};

struct PluginDescriptor {
    std::string                        id{};
    std::string                        display_name_utf8{};
    std::string                        description_utf8{};
    std::vector<PluginI18nEntry>       name_i18n{};
    std::vector<PluginI18nEntry>       desc_i18n{};
    std::string                        author_utf8{};
    std::string                        version_str{};
    SemVer                             version{};
    SemVer                             abi_version{};
    SemVer                             min_host_version{};
    bool                               has_min_host_version = false;
    std::string                        entry_rel{};
    std::string                        entry_abs_path{};
    std::string                        plugin_dir{};
    std::string                        manifest_path{};
    uint64_t                           manifest_size = 0u;
    uint64_t                           manifest_mtime_100ns = 0u;
    uint32_t                           interfaces_mask = 0u; // Bitmask (1u << QVX_InterfaceID)
    bool                               is_builtin_msix = false;
    bool                               is_app_dir = false;
    bool                               incompatible_abi = false;
    std::string                        abi_status_note{};
    bool                               has_decoder_meta = false;
    PluginDecoderMeta                  decoder{};
    std::string                        processor_kind{}; // e.g. "upscaler"
    std::string                        analyzer_kind{};  // e.g. "ocr"
    std::string                        indexer_kind{};   // e.g. "similarity"
    std::vector<ContributedCommand>    commands{};
    std::vector<ContributedToolbarItem> toolbar_items{};
    std::vector<ContributedMenuItem>   menu_items{};
    std::vector<ContributedKeybinding> keybindings{};
    std::vector<PluginInfoRowHook>     info_row_hooks{};
};

struct PluginParamOptionCopy {
    int32_t     value = 0;
    std::string label_utf8{};
};

enum class PluginParamBinding : uint8_t {
    Native = 0,
    ActivePreset = 1
};

struct PluginPresetReflect {
    std::string preset_id{};
    std::string display_name_utf8{};
    std::string description_utf8{};
    std::string required_asset_id{};
    bool        is_installed = true;
    float       scale_factor = 1.0f;
};

struct PluginSlotCaps {
    uint32_t processor_kind = 0u;
    uint32_t processor_caps = 0u;
    uint32_t analyzer_caps = 0u;
    uint32_t indexer_caps = 0u;
};

struct PluginParamReflect {
    std::string                        id{};
    std::string                        label_utf8{};
    std::string                        tooltip_utf8{};
    std::string                        group_utf8{};
    std::string                        visible_for_preset{};
    std::string                        visible_if{};
    QVX_ParamType                      type = QVX_PARAM_TYPE_BOOL;
    PluginParamBinding                 binding = PluginParamBinding::Native;
    bool                               bool_default = false;
    int32_t                            int_min = 0;
    int32_t                            int_max = 100;
    int32_t                            int_step = 1;
    int32_t                            int_default = 0;
    float                              float_min = 0.0f;
    float                              float_max = 1.0f;
    float                              float_step = 0.05f;
    float                              float_default = 0.0f;
    int32_t                            enum_default = 0;
    std::vector<PluginParamOptionCopy> enum_options{};
    std::vector<std::string>           enum_keys{};
    std::string                        str_default{};
    uint32_t                           str_max_len = 256u;
    std::string                        format_str{};
};

// Pure UTF-8 platform abstraction for safe dynamic module loading & isolated I/O.
class IPluginLoader {
public:
    virtual ~IPluginLoader() = default;
    virtual void* LoadPluginModule(std::string_view entry_abs_path_utf8) noexcept = 0;
    virtual void* ResolveSymbol(void* module_handle, std::string_view symbol_name) noexcept = 0;
    // ONLY invoked on failed qvx_init / header validation; NEVER on initialized plugins.
    virtual void  FreePluginModule(void* module_handle) noexcept = 0;
    virtual void  CleanupPendingDeletes(std::string_view root_dir_utf8) noexcept = 0;
    virtual bool  ReadFileLimited(std::string_view path_utf8, size_t max_bytes,
                                  std::vector<uint8_t>& out_bytes) const = 0;
    virtual bool  WriteFileBytesAtomic(std::string_view path_utf8,
                                       std::span<const uint8_t> bytes) noexcept = 0;
    virtual void  ResolvePluginRoots(std::string_view exe_dir_utf8, bool is_msix, bool is_portable,
                                     std::vector<PluginRootDir>& out_scan_roots,
                                     std::string& out_data_root) const = 0;
    virtual bool  EnsureDirUtf8(std::string_view dir_utf8) const noexcept {
        (void)dir_utf8;
        return false;
    }
};

// Immutable reference-counted cache entry for non-thread-safe QVX decoder plugins.
struct CachedDecoderDoc {
    const std::string          plugin_id;
    const std::string          file_path_utf8;
    const uint64_t             file_size;
    const uint64_t             mtime_100ns;
    const QVX_Decoder_VTable*  vtable;
    QVX_DecoderDoc             doc;
    std::atomic<int32_t>*      plugin_active_docs;
    std::mutex                 doc_mtx;
    std::atomic<uint32_t>      ref_count{1u};

    CachedDecoderDoc(std::string pid, std::string path, uint64_t fsz, uint64_t mt,
                     const QVX_Decoder_VTable* vt, QVX_DecoderDoc d,
                     std::atomic<int32_t>* active_ctr) noexcept
        : plugin_id(std::move(pid)), file_path_utf8(std::move(path)),
          file_size(fsz), mtime_100ns(mt), vtable(vt), doc(d),
          plugin_active_docs(active_ctr) {}

    void AddRef() noexcept { ref_count.fetch_add(1u, std::memory_order_relaxed); }
    void Release() noexcept;
};

class DecoderDocLease {
public:
    DecoderDocLease() noexcept = default;
    explicit DecoderDocLease(CachedDecoderDoc* entry) noexcept : entry_(entry) {}
    ~DecoderDocLease() noexcept { Reset(); }

    DecoderDocLease(const DecoderDocLease&) = delete;
    DecoderDocLease& operator=(const DecoderDocLease&) = delete;
    DecoderDocLease(DecoderDocLease&& o) noexcept : entry_(o.entry_) { o.entry_ = nullptr; }
    DecoderDocLease& operator=(DecoderDocLease&& o) noexcept {
        if (this != &o) { Reset(); entry_ = o.entry_; o.entry_ = nullptr; }
        return *this;
    }

    explicit operator bool() const noexcept { return entry_ != nullptr; }
    CachedDecoderDoc* Get() const noexcept { return entry_; }
    CachedDecoderDoc* operator->() const noexcept { return entry_; }

    void Reset() noexcept {
        if (entry_) { entry_->Release(); entry_ = nullptr; }
    }

private:
    CachedDecoderDoc* entry_ = nullptr;
};

struct PluginHostCallbacks {
    void* ctx = nullptr;
    void (*on_osd)(void* ctx, std::string_view utf8_text, uint32_t duration_ms,
                   float progress_01, bool critical) = nullptr;
    int32_t (*get_context_json)(void* ctx, char* out_buf, uint32_t buf_bytes) = nullptr;
    void (*on_file_changed)(void* ctx, std::string_view file_path_utf8) = nullptr;
    int32_t (*on_host_action)(void* ctx, std::string_view plugin_id,
                              std::string_view action_utf8,
                              std::string_view params_json_utf8) = nullptr;
};

// Pure helpers exposed for unit testing & registry reuse.
bool ParseSemVer(std::string_view s, SemVer& out) noexcept;
bool IsSafeRelativePluginPath(std::string_view rel) noexcept;
bool ParseWhenExpression(std::string_view expr, uint32_t& out_req, uint32_t& out_forb) noexcept;
bool ParseKeybindingString(std::string_view key_str, uint16_t& out_vk, uint8_t& out_mods) noexcept;
std::string ResolveLocalizedText(const std::vector<PluginI18nEntry>& entries,
                                 std::string_view lang_bcp47,
                                 std::string_view fallback_utf8);
std::string SanitizePluginDataDirName(std::string_view plugin_id);

// Frees an allocation returned by PluginHost's QVX_HostServices::alloc_buffer.
// Safe to attach to adopted PixelFrame::free_fn regardless of PluginHost lifetime.
void PluginHostFreeBuffer(void* alloc_ctx, void* ptr) noexcept;

// Validates a decoded QVX frame against hard memory/dimension limits (including NV12/P010 dual-plane).
// On rejection, releases pixels, uv_pixels, icc_data, and gainmap_pixels via free_fn (if provided).
bool ValidateQvxDecoderFrame(const QVX_DecoderFrame& frame,
                             void (*free_fn)(void*, uint8_t*),
                             void* host_ctx) noexcept;

// Internal registry implemented in plugin_registry.cpp.
class PluginRegistry {
public:
    PluginRegistry(IPluginLoader* loader, const IFileSystem* fs) noexcept;

    bool ScanManifestsStatic(const std::vector<PluginRootDir>& roots,
                             std::string_view data_root_utf8,
                             std::string_view lang_bcp47);
    void SetLanguage(std::string_view lang_bcp47);

    const std::vector<PluginDescriptor>& Plugins() const noexcept { return plugins_; }
    const PluginDescriptor* Find(std::string_view plugin_id) const noexcept;
    const PluginDescriptor* FindDecoderForExtension(std::string_view ext_lower,
                                                    QVX_DecoderPriority prio,
                                                    const ConfigStore* cfg_store) const noexcept;
    const PluginDescriptor* FindPluginByInterface(uint32_t iface_id,
                                                    std::string_view preferred_id,
                                                    const ConfigStore* cfg_store) const noexcept;
    void CollectDynamicDecoderExtensions(QVX_DecoderRole role,
                                         std::vector<std::string>& out_exts) const;
    std::vector<std::string> CollectMatchingInfoRowPlugins(std::string_view ext_lower,
                                                           const ConfigStore* cfg_store) const;
    std::string DataRootUtf8() const { return data_root_utf8_; }

    bool HasAnyDecoder() const noexcept { return has_any_decoder_.load(std::memory_order_acquire); }
    bool HasOverrideDecoder() const noexcept { return has_override_decoder_.load(std::memory_order_acquire); }
    bool LastScanUsedCache() const noexcept { return last_scan_used_cache_; }

private:
    struct DiscoveredManifest {
        std::string   manifest_path{};
        std::string   plugin_dir{};
        uint64_t      file_size = 0u;
        uint64_t      mtime_100ns = 0u;
        PluginRootDir root{};
    };

    void WalkRoot(const PluginRootDir& root, std::string_view dir, uint32_t depth,
                  std::vector<DiscoveredManifest>& out_found) const;
    bool TryLoadCache(std::string_view cache_path, std::string_view lang_bcp47,
                      const std::vector<DiscoveredManifest>& discovered);
    void SaveCache(std::string_view cache_path, std::string_view lang_bcp47,
                   const std::vector<DiscoveredManifest>& discovered) const;
    bool ParseManifest(const DiscoveredManifest& dm, std::string_view lang_bcp47,
                       PluginDescriptor& out_desc) const;
    void RecomputeFastFlags() noexcept;

    IPluginLoader*                loader_ = nullptr;
    const IFileSystem*            fs_ = nullptr;
    std::string                   data_root_utf8_{};
    std::vector<PluginDescriptor> plugins_{};
    std::atomic<bool>             has_any_decoder_{false};
    std::atomic<bool>             has_override_decoder_{false};
    bool                          last_scan_used_cache_ = false;
};

class IPluginHost {
public:
    virtual ~IPluginHost() = default;

    virtual bool ScanManifestsStatic(const std::vector<PluginRootDir>& roots,
                                     std::string_view data_root_utf8,
                                     std::string_view lang_bcp47) = 0;
    virtual void SetLanguage(std::string_view lang_bcp47) = 0;
    virtual void SetCallbacks(const PluginHostCallbacks& cb) noexcept = 0;

    virtual const std::vector<PluginDescriptor>& Plugins() const noexcept = 0;
    virtual const PluginDescriptor* FindPlugin(std::string_view plugin_id) const noexcept = 0;
    virtual bool HasAnyDecoder() const noexcept = 0;
    virtual bool HasOverrideDecoder() const noexcept = 0;
    virtual bool LastScanUsedCache() const noexcept = 0;

    virtual bool EnsurePluginLoaded(std::string_view plugin_id) = 0;
    virtual bool IsPluginLoaded(std::string_view plugin_id) const noexcept = 0;
    virtual const QVX_PluginHeader* GetLoadedHeader(std::string_view plugin_id) const noexcept = 0;

    virtual bool QueryPluginParams(std::string_view plugin_id,
                                   std::vector<PluginParamReflect>& out_params) const = 0;
    virtual bool QueryPluginPresets(std::string_view plugin_id,
                                    std::vector<PluginPresetReflect>& out_presets,
                                    PluginSlotCaps* out_caps = nullptr) const {
        (void)plugin_id; out_presets.clear();
        if (out_caps) *out_caps = {};
        return false;
    }
    virtual bool ApplyPluginParamNumber(std::string_view plugin_id,
                                        std::string_view param_id, float value) = 0;
    virtual bool ApplyPluginParamString(std::string_view plugin_id,
                                        std::string_view param_id, std::string_view value_utf8) = 0;

    virtual size_t  BindContributesToCommandBus(CommandBus& bus) = 0;
    virtual int32_t ExecuteContributedCommand(std::string_view plugin_id,
                                              std::string_view cmd_id,
                                              std::string_view ctx_json_utf8) = 0;

    virtual DecoderDocLease AcquireDecoderLease(std::string_view plugin_id,
                                                std::string_view file_path_utf8,
                                                uint64_t file_size,
                                                uint64_t mtime_100ns) = 0;
    virtual void InvalidateDecoderCache(std::string_view plugin_id = {}) noexcept = 0;

    // Capability-driven lookup & stream decode helpers (M4-B).
    virtual const PluginDescriptor* FindDecoderForExtension(
        std::string_view ext_lower,
        QVX_DecoderPriority prio,
        const ConfigStore* cfg_store) const noexcept {
        (void)ext_lower; (void)prio; (void)cfg_store;
        return nullptr;
    }
    virtual const PluginDescriptor* FindPluginByInterface(
        uint32_t iface_id,
        std::string_view preferred_id,
        const ConfigStore* cfg_store) const noexcept {
        (void)iface_id; (void)preferred_id; (void)cfg_store;
        return nullptr;
    }
    virtual void CollectDynamicDecoderExtensions(
        QVX_DecoderRole role,
        std::vector<std::string>& out_exts) const {
        (void)role; out_exts.clear();
    }
    virtual bool DecodePluginMemoryStream(
        std::string_view plugin_id,
        std::string_view virtual_name_utf8,
        const uint8_t* mem_buf,
        size_t mem_len,
        uint32_t page_index,
        const QVX_DecoderDecodeParams& params,
        const QVX_CancelToken* cancel,
        QVX_DecoderFrame& out_frame,
        uint32_t* out_page_count) {
        (void)plugin_id; (void)virtual_name_utf8; (void)mem_buf; (void)mem_len;
        (void)page_index; (void)params; (void)cancel; (void)out_frame; (void)out_page_count;
        return false;
    }
    virtual bool QueryPluginInfoRows(
        std::string_view file_path_utf8,
        std::string_view ext_lower,
        const std::atomic<bool>* cancel_flag,
        std::vector<PluginInfoRowCopy>& out_rows) {
        (void)file_path_utf8; (void)ext_lower; (void)cancel_flag; out_rows.clear();
        return false;
    }

    virtual void ShutdownAllSafe() noexcept = 0;

    // Diagnostics / test inspection helpers.
    virtual size_t  InitializedModuleCount() const noexcept = 0;
    virtual int32_t ActiveLeaseCount(std::string_view plugin_id) const noexcept = 0;
    virtual bool    DidSkipShutdownForActiveLease(std::string_view plugin_id) const noexcept = 0;
    virtual const QVX_HostServices* HostServices() const noexcept = 0;
};

// Helper implemented in plugin_registry_cache.cpp to inspect presets & caps from any loaded QVX header.
bool QueryPluginPresetsFromHeader(const QVX_PluginHeader* hdr,
                                  std::vector<PluginPresetReflect>& out_presets,
                                  PluginSlotCaps* out_caps);

std::unique_ptr<IPluginHost> CreatePluginHost(IPluginLoader* loader,
                                              const IFileSystem* fs,
                                              ConfigStore* config_store);

} // namespace qv::core
