#include "qv_core/plugin_host.h"
#include "qv_core/str_util.h"
#include "qvx_analyzer.h"
#include "qvx_indexer.h"
#include "qvx_processor.h"
#include "yyjson.h"
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core {

namespace {

constexpr uint32_t kCacheMagic = 0x31435651u; // "QVC1"

[[clang::noinline]] void PutBytes(std::vector<uint8_t>& buf, const void* p, size_t n) {
    if (n == 0u) return;
    const auto* b = static_cast<const uint8_t*>(p);
    buf.insert(buf.end(), b, b + n);
}
[[clang::noinline]] void PutU8(std::vector<uint8_t>& buf, uint8_t v) { buf.push_back(v); }
[[clang::noinline]] void PutU16(std::vector<uint8_t>& buf, uint16_t v) { PutBytes(buf, &v, sizeof(v)); }
[[clang::noinline]] void PutU32(std::vector<uint8_t>& buf, uint32_t v) { PutBytes(buf, &v, sizeof(v)); }
[[clang::noinline]] void PutU64(std::vector<uint8_t>& buf, uint64_t v) { PutBytes(buf, &v, sizeof(v)); }
[[clang::noinline]] void PutStr(std::vector<uint8_t>& buf, std::string_view s) {
    const uint32_t n = static_cast<uint32_t>(s.size());
    PutU32(buf, n);
    PutBytes(buf, s.data(), n);
}
[[clang::noinline]] void PutI18n(std::vector<uint8_t>& buf, const std::vector<PluginI18nEntry>& v) {
    PutU32(buf, static_cast<uint32_t>(v.size()));
    for (const auto& e : v) { PutStr(buf, e.lang_lower); PutStr(buf, e.text_utf8); }
}

struct Reader {
    const uint8_t* p = nullptr;
    size_t         rem = 0u;
    [[clang::noinline]] bool Read(void* dst, size_t n) noexcept {
        if (n > rem) return false;
        if (n > 0u) { std::memcpy(dst, p, n); p += n; rem -= n; }
        return true;
    }
    [[clang::noinline]] bool U8(uint8_t& v) noexcept { return Read(&v, 1u); }
    [[clang::noinline]] bool Bool(bool& v) noexcept { uint8_t b = 0u; if (!U8(b)) return false; v = (b != 0u); return true; }
    [[clang::noinline]] bool U16(uint16_t& v) noexcept { return Read(&v, 2u); }
    [[clang::noinline]] bool U32(uint32_t& v) noexcept { return Read(&v, 4u); }
    [[clang::noinline]] bool U64(uint64_t& v) noexcept { return Read(&v, 8u); }
    [[clang::noinline]] bool Str(std::string& s) {
        uint32_t n = 0u;
        if (!U32(n) || n > rem || n > 65536u) return false;
        s.assign(reinterpret_cast<const char*>(p), n);
        p += n; rem -= n;
        return true;
    }
    [[clang::noinline]] bool I18n(std::vector<PluginI18nEntry>& v) {
        uint32_t n = 0u;
        if (!U32(n) || n > 128u) return false;
        v.resize(n);
        for (auto& e : v) if (!Str(e.lang_lower) || !Str(e.text_utf8)) return false;
        return true;
    }
};

} // namespace

bool PluginRegistry::TryLoadCache(std::string_view cache_path, std::string_view lang_bcp47,
                                  const std::vector<DiscoveredManifest>& discovered) {
    if (!loader_) return false;
    std::vector<uint8_t> bytes;
    if (!loader_->ReadFileLimited(cache_path, kMaxPluginManifestBytes, bytes) || bytes.size() < 16u) return false;
    Reader r{bytes.data(), bytes.size()};
    uint32_t magic = 0u, ver = 0u, stamp_cnt = 0u, pl_cnt = 0u;
    std::string lang;
    if (!r.U32(magic) || magic != kCacheMagic || !r.U32(ver) || ver != kPluginsCacheSchemaVer || !r.Str(lang)) return false;
    if (!EqualsIgnoreCaseAscii(lang, lang_bcp47)) return false;
    if (!r.U32(stamp_cnt) || stamp_cnt != discovered.size()) return false;
    for (const auto& dm : discovered) {
        std::string path; uint64_t sz = 0u, mt = 0u;
        if (!r.Str(path) || !r.U64(sz) || !r.U64(mt)) return false;
        if (path != dm.manifest_path || sz != dm.file_size || mt != dm.mtime_100ns) return false;
    }
    if (!r.U32(pl_cnt) || pl_cnt > 256u) return false;
    std::vector<PluginDescriptor> loaded;
    loaded.reserve(pl_cnt);
    for (uint32_t pi = 0u; pi < pl_cnt; ++pi) {
        PluginDescriptor d{};
        uint32_t n = 0u;
        if (!r.Str(d.id) || !r.Str(d.display_name_utf8) || !r.Str(d.description_utf8) ||
            !r.I18n(d.name_i18n) || !r.I18n(d.desc_i18n) || !r.Str(d.author_utf8) ||
            !r.Str(d.version_str) || !r.U32(d.abi_version.major) || !r.U32(d.abi_version.minor) ||
            !r.Bool(d.has_min_host_version) || !r.U32(d.min_host_version.major) ||
            !r.U32(d.min_host_version.minor) || !r.U32(d.min_host_version.patch) ||
            !r.Str(d.entry_rel) || !r.Str(d.entry_abs_path) || !r.Str(d.plugin_dir) ||
            !r.Str(d.manifest_path) || !r.U64(d.manifest_size) || !r.U64(d.manifest_mtime_100ns) ||
            !r.U32(d.interfaces_mask) || !r.Bool(d.is_builtin_msix) || !r.Bool(d.is_app_dir) ||
            !r.Bool(d.incompatible_abi) || !r.Str(d.abi_status_note) || !r.Bool(d.has_decoder_meta)) return false;
        (void)ParseSemVer(d.version_str, d.version);
        if (d.has_decoder_meta) {
            if (!r.U8(d.decoder.role) || !r.U8(d.decoder.priority) || !r.U32(d.decoder.caps) || !r.U32(n) || n > 128u) return false;
            d.decoder.extensions.resize(n);
            for (auto& ex : d.decoder.extensions) if (!r.Str(ex)) return false;
        }
        if (!r.Str(d.processor_kind) || !r.Str(d.analyzer_kind) || !r.Str(d.indexer_kind)) return false;
        if (!r.U32(n) || n > 128u) return false;
        d.commands.resize(n);
        for (auto& c : d.commands) {
            if (!r.Str(c.id) || !r.Str(c.raw_id) || !r.Str(c.title_utf8) || !r.I18n(c.title_i18n) ||
                !r.Str(c.icon_id) || !r.Str(c.icon_svg_path) || !r.U32(c.required_mask) ||
                !r.U32(c.forbidden_mask) || !r.Bool(c.bindable)) return false;
        }
        if (!r.U32(n) || n > 128u) return false;
        d.toolbar_items.resize(n);
        for (auto& t : d.toolbar_items) {
            if (!r.Str(t.command_id) || !r.U8(t.mode) || !r.U32(reinterpret_cast<uint32_t&>(t.order)) ||
                !r.Bool(t.required) || !r.Bool(t.has_badge)) return false;
        }
        if (!r.U32(n) || n > 128u) return false;
        d.menu_items.resize(n);
        for (auto& m : d.menu_items) {
            if (!r.Str(m.command_id) || !r.Str(m.group) || !r.U32(reinterpret_cast<uint32_t&>(m.order))) return false;
        }
        if (!r.U32(n) || n > 128u) return false;
        d.keybindings.resize(n);
        for (auto& k : d.keybindings) {
            if (!r.Str(k.command_id) || !r.U16(k.vk) || !r.U8(k.modifiers)) return false;
        }
        if (!r.U32(n) || n > 128u) return false;
        d.info_row_hooks.resize(n);
        for (auto& h : d.info_row_hooks) {
            uint32_t m = 0u;
            if (!r.U32(reinterpret_cast<uint32_t&>(h.order)) || !r.U32(m) || m > 128u) return false;
            h.extensions.resize(m);
            for (auto& ex : h.extensions) if (!r.Str(ex)) return false;
        }
        loaded.push_back(std::move(d));
    }
    plugins_ = std::move(loaded);
    return true;
}

void PluginRegistry::SaveCache(std::string_view cache_path, std::string_view lang_bcp47,
                               const std::vector<DiscoveredManifest>& discovered) const {
    if (!loader_) return;
    std::vector<uint8_t> buf;
    buf.reserve(1024u);
    PutU32(buf, kCacheMagic);
    PutU32(buf, kPluginsCacheSchemaVer);
    PutStr(buf, lang_bcp47);
    PutU32(buf, static_cast<uint32_t>(discovered.size()));
    for (const auto& dm : discovered) {
        PutStr(buf, dm.manifest_path); PutU64(buf, dm.file_size); PutU64(buf, dm.mtime_100ns);
    }
    PutU32(buf, static_cast<uint32_t>(plugins_.size()));
    for (const auto& d : plugins_) {
        PutStr(buf, d.id); PutStr(buf, d.display_name_utf8); PutStr(buf, d.description_utf8);
        PutI18n(buf, d.name_i18n); PutI18n(buf, d.desc_i18n); PutStr(buf, d.author_utf8);
        PutStr(buf, d.version_str); PutU32(buf, d.abi_version.major); PutU32(buf, d.abi_version.minor);
        PutU8(buf, d.has_min_host_version ? 1u : 0u);
        PutU32(buf, d.min_host_version.major); PutU32(buf, d.min_host_version.minor); PutU32(buf, d.min_host_version.patch);
        PutStr(buf, d.entry_rel); PutStr(buf, d.entry_abs_path); PutStr(buf, d.plugin_dir);
        PutStr(buf, d.manifest_path); PutU64(buf, d.manifest_size); PutU64(buf, d.manifest_mtime_100ns);
        PutU32(buf, d.interfaces_mask); PutU8(buf, d.is_builtin_msix ? 1u : 0u); PutU8(buf, d.is_app_dir ? 1u : 0u);
        PutU8(buf, d.incompatible_abi ? 1u : 0u); PutStr(buf, d.abi_status_note);
        PutU8(buf, d.has_decoder_meta ? 1u : 0u);
        if (d.has_decoder_meta) {
            PutU8(buf, d.decoder.role); PutU8(buf, d.decoder.priority); PutU32(buf, d.decoder.caps);
            PutU32(buf, static_cast<uint32_t>(d.decoder.extensions.size()));
            for (const auto& ex : d.decoder.extensions) PutStr(buf, ex);
        }
        PutStr(buf, d.processor_kind); PutStr(buf, d.analyzer_kind); PutStr(buf, d.indexer_kind);
        PutU32(buf, static_cast<uint32_t>(d.commands.size()));
        for (const auto& c : d.commands) {
            PutStr(buf, c.id); PutStr(buf, c.raw_id); PutStr(buf, c.title_utf8); PutI18n(buf, c.title_i18n);
            PutStr(buf, c.icon_id); PutStr(buf, c.icon_svg_path); PutU32(buf, c.required_mask);
            PutU32(buf, c.forbidden_mask); PutU8(buf, c.bindable ? 1u : 0u);
        }
        PutU32(buf, static_cast<uint32_t>(d.toolbar_items.size()));
        for (const auto& t : d.toolbar_items) {
            PutStr(buf, t.command_id); PutU8(buf, t.mode); PutU32(buf, static_cast<uint32_t>(t.order));
            PutU8(buf, t.required ? 1u : 0u); PutU8(buf, t.has_badge ? 1u : 0u);
        }
        PutU32(buf, static_cast<uint32_t>(d.menu_items.size()));
        for (const auto& m : d.menu_items) {
            PutStr(buf, m.command_id); PutStr(buf, m.group); PutU32(buf, static_cast<uint32_t>(m.order));
        }
        PutU32(buf, static_cast<uint32_t>(d.keybindings.size()));
        for (const auto& k : d.keybindings) {
            PutStr(buf, k.command_id); PutU16(buf, k.vk); PutU8(buf, k.modifiers);
        }
        PutU32(buf, static_cast<uint32_t>(d.info_row_hooks.size()));
        for (const auto& h : d.info_row_hooks) {
            PutU32(buf, static_cast<uint32_t>(h.order));
            PutU32(buf, static_cast<uint32_t>(h.extensions.size()));
            for (const auto& ex : h.extensions) PutStr(buf, ex);
        }
    }
    (void)loader_->WriteFileBytesAtomic(cache_path, buf);
}

bool QueryPluginPresetsFromHeader(const QVX_PluginHeader* hdr,
                                  std::vector<PluginPresetReflect>& out_presets,
                                  PluginSlotCaps* out_caps) {
    out_presets.clear();
    if (out_caps) *out_caps = {};
    if (!hdr || !hdr->get_interface) return false;
    auto check_asset_installed = [&](const char* req_id) -> bool {
        if (!req_id || !req_id[0] || !hdr->get_asset_count || !hdr->get_asset_desc) return true;
        const uint32_t ac = std::min<uint32_t>(hdr->get_asset_count(), 64u);
        for (uint32_t i = 0u; i < ac; ++i) {
            const QVX_AssetDesc* ad = hdr->get_asset_desc(i);
            if (ad && ad->struct_size >= sizeof(QVX_AssetDesc) && ad->asset_id && std::strcmp(ad->asset_id, req_id) == 0) {
                return ad->is_installed;
            }
        }
        return true;
    };
    if ((hdr->supported_interfaces & (1u << QVX_IFACE_IMAGE_PROCESSOR)) != 0u) {
        if (const auto* vt = static_cast<const QVX_Processor_VTable*>(
                hdr->get_interface(QVX_IFACE_IMAGE_PROCESSOR, QVX_PROCESSOR_INTERFACE_VERSION))) {
            if (out_caps) { out_caps->processor_kind = static_cast<uint32_t>(vt->kind); out_caps->processor_caps = vt->caps; }
            if (vt->get_preset_count && vt->get_preset_info) {
                const uint32_t n = std::min<uint32_t>(vt->get_preset_count(), 64u);
                for (uint32_t i = 0u; i < n; ++i) {
                    const auto* pi = vt->get_preset_info(i);
                    if (!pi || pi->struct_size < sizeof(QVX_ProcPresetInfo) || !pi->preset_id) continue;
                    PluginPresetReflect pr{};
                    pr.preset_id = pi->preset_id;
                    pr.display_name_utf8 = (pi->display_name && pi->display_name[0]) ? pi->display_name : pi->preset_id;
                    if (pi->description) pr.description_utf8 = pi->description;
                    if (pi->required_asset_id) pr.required_asset_id = pi->required_asset_id;
                    pr.is_installed = check_asset_installed(pi->required_asset_id);
                    pr.scale_factor = pi->scale_factor;
                    out_presets.push_back(std::move(pr));
                }
            }
        }
    }
    if ((hdr->supported_interfaces & (1u << QVX_IFACE_ANALYZER)) != 0u) {
        if (const auto* vt = static_cast<const QVX_Analyzer_VTable*>(
                hdr->get_interface(QVX_IFACE_ANALYZER, QVX_ANALYZER_INTERFACE_VERSION))) {
            if (out_caps && vt->get_caps) out_caps->analyzer_caps = vt->get_caps();
            if (vt->get_preset_count && vt->get_preset_info) {
                const uint32_t n = std::min<uint32_t>(vt->get_preset_count(), 64u);
                for (uint32_t i = 0u; i < n; ++i) {
                    const auto* pi = vt->get_preset_info(i);
                    if (!pi || pi->struct_size < sizeof(QVX_AnalyzerPresetInfo) || !pi->preset_id) continue;
                    PluginPresetReflect pr{};
                    pr.preset_id = pi->preset_id;
                    pr.display_name_utf8 = (pi->display_name && pi->display_name[0]) ? pi->display_name : pi->preset_id;
                    if (pi->description) pr.description_utf8 = pi->description;
                    if (pi->required_asset_id) pr.required_asset_id = pi->required_asset_id;
                    pr.is_installed = pi->is_installed && check_asset_installed(pi->required_asset_id);
                    out_presets.push_back(std::move(pr));
                }
            }
        }
    }
    if ((hdr->supported_interfaces & (1u << QVX_IFACE_INDEXER)) != 0u) {
        if (const auto* vt = static_cast<const QVX_Indexer_VTable*>(
                hdr->get_interface(QVX_IFACE_INDEXER, QVX_INDEXER_INTERFACE_VERSION))) {
            if (out_caps) out_caps->indexer_caps = vt->caps;
            if (vt->get_preset_count && vt->get_preset_info) {
                const uint32_t n = std::min<uint32_t>(vt->get_preset_count(), 64u);
                for (uint32_t i = 0u; i < n; ++i) {
                    const auto* pi = vt->get_preset_info(i);
                    if (!pi || pi->struct_size < sizeof(QVX_IndexerPresetInfo) || !pi->preset_id) continue;
                    PluginPresetReflect pr{};
                    pr.preset_id = pi->preset_id;
                    pr.display_name_utf8 = (pi->display_name && pi->display_name[0]) ? pi->display_name : pi->preset_id;
                    if (pi->description) pr.description_utf8 = pi->description;
                    if (pi->required_asset_id) pr.required_asset_id = pi->required_asset_id;
                    pr.is_installed = pi->is_installed && check_asset_installed(pi->required_asset_id);
                    out_presets.push_back(std::move(pr));
                }
            }
        }
    }
    return !out_presets.empty() || (out_caps && (out_caps->processor_kind || out_caps->analyzer_caps || out_caps->indexer_caps));
}

namespace {

std::string_view JStrC(yyjson_val* o, const char* k) noexcept {
    yyjson_val* v = yyjson_obj_get(o, k);
    return yyjson_is_str(v) ? std::string_view(yyjson_get_str(v), yyjson_get_len(v)) : std::string_view{};
}

std::string CanonExtIdC(std::string_view plugin_id, std::string_view raw) {
    if (raw.starts_with(kExtCommandPrefix)) return std::string(raw);
    std::string out("ext.");
    out.append(plugin_id);
    out.push_back('.');
    out.append(raw);
    return out;
}

uint8_t ParseToolbarModeValue(yyjson_val* v) noexcept {
    if (!v) return 0u;
    if (yyjson_is_int(v)) {
        const int64_t iv = yyjson_get_sint(v);
        return (iv >= 0 && iv <= 3) ? static_cast<uint8_t>(iv) : 0u;
    }
    if (yyjson_is_str(v)) {
        const std::string mode = ToLowerAscii(std::string_view(yyjson_get_str(v), yyjson_get_len(v)));
        if (mode == "animated") return 1u;
        if (mode == "ocr")      return 2u;
        if (mode == "compare")  return 3u;
    }
    return 0u;
}

} // namespace

void ParsePluginSlotKindsJson(yyjson_val* root, PluginDescriptor& d) {
    if (!yyjson_is_obj(root)) return;
    if (yyjson_val* ip = yyjson_obj_get(root, "image_processor"); yyjson_is_obj(ip)) {
        d.processor_kind = ToLowerAscii(JStrC(ip, "kind"));
    }
    if (yyjson_val* an = yyjson_obj_get(root, "analyzer"); yyjson_is_obj(an)) {
        d.analyzer_kind = ToLowerAscii(JStrC(an, "kind"));
    }
    if (yyjson_val* ix = yyjson_obj_get(root, "indexer"); yyjson_is_obj(ix)) {
        d.indexer_kind = ToLowerAscii(JStrC(ix, "kind"));
    }
}

void ParsePluginContributesJson(yyjson_val* contrib, std::string_view lang_bcp47, PluginDescriptor& d) {
    if (!yyjson_is_obj(contrib)) return;
    if (yyjson_val* cmds = yyjson_obj_get(contrib, "commands"); yyjson_is_arr(cmds)) {
        size_t i = 0, m = 0; yyjson_val* it = nullptr;
        yyjson_arr_foreach(cmds, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto raw_id = JStrC(it, "id");
            if (raw_id.empty()) continue;
            ContributedCommand c{};
            c.raw_id.assign(raw_id);
            c.id = CanonExtIdC(d.id, raw_id);
            if (yyjson_val* iobj = yyjson_obj_get(it, "title_i18n"); yyjson_is_obj(iobj)) {
                size_t ii = 0, im = 0; yyjson_val *ik = nullptr, *iv = nullptr;
                yyjson_obj_foreach(iobj, ii, im, ik, iv) {
                    if (yyjson_is_str(iv) && yyjson_get_len(iv) > 0u) {
                        c.title_i18n.push_back({ToLowerAscii(std::string_view(yyjson_get_str(ik), yyjson_get_len(ik))),
                                                std::string(yyjson_get_str(iv), yyjson_get_len(iv))});
                    }
                }
            }
            const auto title_fb = JStrC(it, "title");
            c.title_utf8 = ResolveLocalizedText(c.title_i18n, lang_bcp47, title_fb.empty() ? raw_id : title_fb);
            if (const auto svg = JStrC(it, "icon_svg_path"); !svg.empty()) {
                c.icon_id = c.id;
                c.icon_svg_path.assign(svg);
            }
            if (const auto wexpr = JStrC(it, "when"); !wexpr.empty()) {
                (void)ParseWhenExpression(wexpr, c.required_mask, c.forbidden_mask);
            }
            if (yyjson_val* bnd = yyjson_obj_get(it, "bindable"); yyjson_is_bool(bnd)) {
                c.bindable = yyjson_get_bool(bnd);
            }
            d.commands.push_back(std::move(c));
        }
    }
    if (yyjson_val* tbs = yyjson_obj_get(contrib, "toolbar"); yyjson_is_arr(tbs)) {
        size_t i = 0, m = 0; yyjson_val* it = nullptr;
        yyjson_arr_foreach(tbs, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto cmd = JStrC(it, "command");
            if (cmd.empty()) continue;
            ContributedToolbarItem ti{};
            ti.command_id = CanonExtIdC(d.id, cmd);
            ti.mode = ParseToolbarModeValue(yyjson_obj_get(it, "mode"));
            if (yyjson_val* ov = yyjson_obj_get(it, "order"); yyjson_is_int(ov)) ti.order = static_cast<int32_t>(yyjson_get_sint(ov));
            if (yyjson_val* rq = yyjson_obj_get(it, "required"); yyjson_is_bool(rq)) ti.required = yyjson_get_bool(rq);
            if (yyjson_val* bg = yyjson_obj_get(it, "has_badge"); yyjson_is_bool(bg)) ti.has_badge = yyjson_get_bool(bg);
            d.toolbar_items.push_back(std::move(ti));
        }
    }
    if (yyjson_val* ms = yyjson_obj_get(contrib, "menus"); yyjson_is_arr(ms)) {
        size_t i = 0, m = 0; yyjson_val* it = nullptr;
        yyjson_arr_foreach(ms, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto cmd = JStrC(it, "command");
            if (cmd.empty()) continue;
            ContributedMenuItem mi{};
            mi.command_id = CanonExtIdC(d.id, cmd);
            const auto grp = JStrC(it, "group");
            mi.group = grp.empty() ? std::string("tools") : std::string(grp);
            if (yyjson_val* ov = yyjson_obj_get(it, "order"); yyjson_is_int(ov)) mi.order = static_cast<int32_t>(yyjson_get_sint(ov));
            d.menu_items.push_back(std::move(mi));
        }
    }
    if (yyjson_val* kbs = yyjson_obj_get(contrib, "keybindings"); yyjson_is_arr(kbs)) {
        size_t i = 0, m = 0; yyjson_val* it = nullptr;
        yyjson_arr_foreach(kbs, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto cmd = JStrC(it, "command"), key = JStrC(it, "key");
            if (cmd.empty() || key.empty()) continue;
            ContributedKeybinding kb{};
            if (ParseKeybindingString(key, kb.vk, kb.modifiers)) {
                kb.command_id = CanonExtIdC(d.id, cmd);
                d.keybindings.push_back(std::move(kb));
            }
        }
    }
    if (yyjson_val* irs = yyjson_obj_get(contrib, "info_rows"); yyjson_is_arr(irs)) {
        size_t i = 0, m = 0; yyjson_val* it = nullptr;
        yyjson_arr_foreach(irs, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            PluginInfoRowHook hk{};
            if (yyjson_val* ov = yyjson_obj_get(it, "order"); yyjson_is_int(ov)) hk.order = static_cast<int32_t>(yyjson_get_sint(ov));
            if (yyjson_val* exs = yyjson_obj_get(it, "extensions"); yyjson_is_arr(exs)) {
                size_t j = 0, mj = 0; yyjson_val* ex = nullptr;
                yyjson_arr_foreach(exs, j, mj, ex) {
                    if (yyjson_is_str(ex) && yyjson_get_len(ex) > 0u) {
                        hk.extensions.push_back(ToLowerAscii(std::string_view(yyjson_get_str(ex), yyjson_get_len(ex))));
                    }
                }
            }
            d.info_row_hooks.push_back(std::move(hk));
        }
    }
}

} // namespace qv::core
