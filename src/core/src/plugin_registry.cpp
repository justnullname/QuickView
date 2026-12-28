#include "qv_core/plugin_host.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/str_util.h"
#include "yyjson.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace qv::core {

namespace {

constexpr std::string_view kNativeArch =
#if defined(_M_ARM64) || defined(__aarch64__)
    "arm64";
#else
    "x64";
#endif

[[clang::noinline]] yyjson_val* JGet(yyjson_val* o, const char* k) noexcept { return yyjson_obj_get(o, k); }
std::string_view ReadStr(yyjson_val* v) noexcept { return yyjson_is_str(v) ? std::string_view(yyjson_get_str(v), yyjson_get_len(v)) : std::string_view{}; }
[[clang::noinline]] std::string_view JStr(yyjson_val* o, const char* k) noexcept { return ReadStr(JGet(o, k)); }
std::string JoinUtf8Path(std::string_view a, std::string_view b) {
    std::string out(a);
    while (!out.empty() && (out.back() == '\\' || out.back() == '/')) out.pop_back();
    if (!out.empty()) out.push_back('\\');
    out.append(b);
    return out;
}

uint32_t MapInterfaceBit(std::string_view name) noexcept {
    if (name == "decoder")         return 1u << QVX_IFACE_DECODER;
    if (name == "media_stream")    return 1u << QVX_IFACE_MEDIA_STREAM;
    if (name == "image_processor") return 1u << QVX_IFACE_IMAGE_PROCESSOR;
    if (name == "analyzer")        return 1u << QVX_IFACE_ANALYZER;
    if (name == "indexer")         return 1u << QVX_IFACE_INDEXER;
    if (name == "shell_ext")       return 1u << QVX_IFACE_SHELL_EXT;
    if (name == "peek")            return 1u << QVX_IFACE_PEEK;
    return 0u;
}

uint32_t MapDecoderCapBit(std::string_view name) noexcept {
    if (name == "multipage")      return QVX_DECODER_CAP_MULTIPAGE;
    if (name == "vector_roi")     return QVX_DECODER_CAP_VECTOR_ROI;
    if (name == "tile_region")    return QVX_DECODER_CAP_TILE_REGION;
    if (name == "hdr_fp16")       return QVX_DECODER_CAP_HDR_FP16;
    if (name == "hardware_accel") return QVX_DECODER_CAP_HARDWARE_ACCEL;
    if (name == "text_extract")   return QVX_DECODER_CAP_TEXT_EXTRACT;
    return 0u;
}

uint32_t MapWhenToken(std::string_view tok) noexcept {
    if (tok == "has_image")    return WHEN_HAS_IMAGE;
    if (tok == "is_animated")  return WHEN_IS_ANIMATED;
    if (tok == "is_multipage") return WHEN_IS_MULTIPAGE;
    if (tok == "book_mode")    return WHEN_IS_BOOK_MODE;
    if (tok == "compare_mode") return WHEN_IS_COMPARE_MODE;
    if (tok == "crop_mode")    return WHEN_IS_CROP_MODE;
    if (tok == "ocr_mode")     return WHEN_IS_OCR_MODE;
    if (tok == "gallery_open") return WHEN_IS_GALLERY_OPEN;
    if (tok == "hdr_active")   return WHEN_IS_HDR_ACTIVE;
    return 0u;
}

std::string CanonicalizeExtId(std::string_view plugin_id, std::string_view raw) {
    if (raw.starts_with(kExtCommandPrefix)) return std::string(raw);
    std::string out("ext.");
    out.append(plugin_id);
    out.push_back('.');
    out.append(raw);
    return out;
}

bool ShouldReplaceExisting(const PluginDescriptor& cur, const PluginDescriptor& cand) noexcept {
    if (cand.is_builtin_msix != cur.is_builtin_msix) return cand.is_builtin_msix;
    if (cand.version != cur.version) return cand.version > cur.version;
    if (cand.is_app_dir != cur.is_app_dir) return cand.is_app_dir;
    return false;
}

void ReadI18nObj(yyjson_val* obj, std::vector<PluginI18nEntry>& out) {
    out.clear();
    if (!yyjson_is_obj(obj)) return;
    size_t idx = 0, max = 0;
    yyjson_val* k = nullptr;
    yyjson_val* v = nullptr;
    yyjson_obj_foreach(obj, idx, max, k, v) {
        const auto txt = ReadStr(v);
        if (!txt.empty()) {
            out.push_back({ToLowerAscii(ReadStr(k)), std::string(txt)});
        }
    }
}

void ParseManifestI18n(yyjson_val* i18n_obj,
                       std::vector<PluginI18nEntry>& out_names,
                       std::vector<PluginI18nEntry>& out_descs) {
    out_names.clear();
    out_descs.clear();
    if (!yyjson_is_obj(i18n_obj)) return;
    size_t idx = 0, max = 0;
    yyjson_val* k = nullptr;
    yyjson_val* v = nullptr;
    yyjson_obj_foreach(i18n_obj, idx, max, k, v) {
        if (!yyjson_is_obj(v)) continue;
        const std::string lang = ToLowerAscii(ReadStr(k));
        if (const auto nm = JStr(v, "name"); !nm.empty()) {
            out_names.push_back({lang, std::string(nm)});
        }
        if (const auto ds = JStr(v, "desc"); !ds.empty()) {
            out_descs.push_back({lang, std::string(ds)});
        }
    }
}

[[clang::noinline]] void ParseContributes(yyjson_val* contrib, std::string_view lang_bcp47, PluginDescriptor& d) {
    if (!yyjson_is_obj(contrib)) return;
    if (yyjson_val* cmds = JGet(contrib, "commands"); yyjson_is_arr(cmds)) {
        size_t i = 0, m = 0;
        yyjson_val* it = nullptr;
        yyjson_arr_foreach(cmds, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto raw_id = JStr(it, "id");
            if (raw_id.empty()) continue;
            ContributedCommand c{};
            c.raw_id.assign(raw_id);
            c.id = CanonicalizeExtId(d.id, raw_id);
            ReadI18nObj(JGet(it, "title_i18n"), c.title_i18n);
            const auto title_fb = JStr(it, "title");
            c.title_utf8 = ResolveLocalizedText(c.title_i18n, lang_bcp47, title_fb.empty() ? raw_id : title_fb);
            if (const auto svg = JStr(it, "icon_svg_path"); !svg.empty()) {
                c.icon_id = c.id;
                c.icon_svg_path.assign(svg);
            }
            if (const auto wexpr = JStr(it, "when"); !wexpr.empty()) {
                (void)ParseWhenExpression(wexpr, c.required_mask, c.forbidden_mask);
            }
            if (yyjson_val* bnd = JGet(it, "bindable"); yyjson_is_bool(bnd)) {
                c.bindable = yyjson_get_bool(bnd);
            }
            d.commands.push_back(std::move(c));
        }
    }
    if (yyjson_val* tbs = JGet(contrib, "toolbar"); yyjson_is_arr(tbs)) {
        size_t i = 0, m = 0;
        yyjson_val* it = nullptr;
        yyjson_arr_foreach(tbs, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto cmd = JStr(it, "command");
            if (cmd.empty()) continue;
            ContributedToolbarItem ti{};
            ti.command_id = CanonicalizeExtId(d.id, cmd);
            const auto mode = JStr(it, "mode");
            ti.mode = (mode == "animated") ? 1u : 0u;
            if (yyjson_val* ov = JGet(it, "order"); yyjson_is_int(ov)) {
                ti.order = static_cast<int32_t>(yyjson_get_sint(ov));
            }
            if (yyjson_val* rq = JGet(it, "required"); yyjson_is_bool(rq)) ti.required = yyjson_get_bool(rq);
            if (yyjson_val* bg = JGet(it, "has_badge"); yyjson_is_bool(bg)) ti.has_badge = yyjson_get_bool(bg);
            d.toolbar_items.push_back(std::move(ti));
        }
    }
    if (yyjson_val* ms = JGet(contrib, "menus"); yyjson_is_arr(ms)) {
        size_t i = 0, m = 0;
        yyjson_val* it = nullptr;
        yyjson_arr_foreach(ms, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto cmd = JStr(it, "command");
            if (cmd.empty()) continue;
            ContributedMenuItem mi{};
            mi.command_id = CanonicalizeExtId(d.id, cmd);
            const auto grp = JStr(it, "group");
            mi.group = grp.empty() ? std::string("tools") : std::string(grp);
            if (yyjson_val* ov = JGet(it, "order"); yyjson_is_int(ov)) {
                mi.order = static_cast<int32_t>(yyjson_get_sint(ov));
            }
            d.menu_items.push_back(std::move(mi));
        }
    }
    if (yyjson_val* kbs = JGet(contrib, "keybindings"); yyjson_is_arr(kbs)) {
        size_t i = 0, m = 0;
        yyjson_val* it = nullptr;
        yyjson_arr_foreach(kbs, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            const auto cmd = JStr(it, "command");
            const auto key = JStr(it, "key");
            if (cmd.empty() || key.empty()) continue;
            ContributedKeybinding kb{};
            if (ParseKeybindingString(key, kb.vk, kb.modifiers)) {
                kb.command_id = CanonicalizeExtId(d.id, cmd);
                d.keybindings.push_back(std::move(kb));
            }
        }
    }
    if (yyjson_val* irs = JGet(contrib, "info_rows"); yyjson_is_arr(irs)) {
        size_t i = 0, m = 0;
        yyjson_val* it = nullptr;
        yyjson_arr_foreach(irs, i, m, it) {
            if (!yyjson_is_obj(it)) continue;
            PluginInfoRowHook hk{};
            if (yyjson_val* ov = JGet(it, "order"); yyjson_is_int(ov)) {
                hk.order = static_cast<int32_t>(yyjson_get_sint(ov));
            }
            if (yyjson_val* exs = JGet(it, "extensions"); yyjson_is_arr(exs)) {
                size_t j = 0, mj = 0; yyjson_val* ex = nullptr;
                yyjson_arr_foreach(exs, j, mj, ex) {
                    if (const auto s = ReadStr(ex); !s.empty()) hk.extensions.push_back(ToLowerAscii(s));
                }
            }
            d.info_row_hooks.push_back(std::move(hk));
        }
    }
}

} // namespace

bool ParseSemVer(std::string_view s, SemVer& out) noexcept {
    out = SemVer{};
    s = TrimAscii(s);
    if (s.empty()) return false;
    uint32_t parts[3]{};
    size_t idx = 0u, pos = 0u;
    while (pos < s.size() && idx < 3u) {
        size_t end = pos;
        while (end < s.size() && s[end] >= '0' && s[end] <= '9') ++end;
        if (end == pos) return false;
        uint32_t val = 0u;
        for (size_t k = pos; k < end; ++k) val = val * 10u + static_cast<uint32_t>(s[k] - '0');
        parts[idx++] = val;
        if (end == s.size()) break;
        if (s[end] != '.') return (idx >= 2u);
        pos = end + 1u;
    }
    if (idx < 2u) return false;
    out = {parts[0], parts[1], parts[2]};
    return true;
}

bool IsSafeRelativePluginPath(std::string_view rel) noexcept {
    if (rel.empty() || rel.size() > 240u || rel.front() == '/' || rel.front() == '\\') return false;
    for (char c : rel) if (c == '\0' || c == ':') return false;
    for (size_t pos = 0u; pos < rel.size();) {
        const size_t sep = rel.find_first_of("\\/", pos);
        if (rel.substr(pos, sep == std::string_view::npos ? rel.size() - pos : sep - pos) == "..") return false;
        if (sep == std::string_view::npos) break;
        pos = sep + 1u;
    }
    return true;
}

bool ParseWhenExpression(std::string_view expr, uint32_t& out_req, uint32_t& out_forb) noexcept {
    out_req = WHEN_NONE;
    out_forb = WHEN_NONE;
    size_t pos = 0u;
    while (pos < expr.size()) {
        const size_t amp = expr.find("&&", pos);
        std::string_view part = (amp == std::string_view::npos) ? expr.substr(pos) : expr.substr(pos, amp - pos);
        part = TrimAscii(part);
        bool neg = false;
        while (!part.empty() && part.front() == '!') { neg = !neg; part.remove_prefix(1u); part = TrimAscii(part); }
        const uint32_t bit = MapWhenToken(part);
        if (bit != 0u) { if (neg) out_forb |= bit; else out_req |= bit; }
        if (amp == std::string_view::npos) break;
        pos = amp + 2u;
    }
    return true;
}

bool ParseKeybindingString(std::string_view key_str, uint16_t& out_vk, uint8_t& out_mods) noexcept {
    out_vk = 0u;
    out_mods = 0u;
    size_t pos = 0u;
    while (pos < key_str.size()) {
        const size_t plus = key_str.find('+', pos);
        std::string_view tok = TrimAscii((plus == std::string_view::npos) ? key_str.substr(pos) : key_str.substr(pos, plus - pos));
        if (!tok.empty()) {
            const std::string low = ToLowerAscii(tok);
            if (low == "ctrl" || low == "control") out_mods |= kHkModCtrl;
            else if (low == "shift") out_mods |= kHkModShift;
            else if (low == "alt" || low == "menu") out_mods |= kHkModAlt;
            else if (low.size() == 1u && low[0] >= 'a' && low[0] <= 'z') out_vk = static_cast<uint16_t>('A' + (low[0] - 'a'));
            else if (low.size() == 1u && low[0] >= '0' && low[0] <= '9') out_vk = static_cast<uint16_t>(low[0]);
            else if (low.size() >= 2u && low[0] == 'f') {
                uint32_t fn = 0u;
                for (size_t k = 1u; k < low.size(); ++k) {
                    if (low[k] < '0' || low[k] > '9') { fn = 0u; break; }
                    fn = fn * 10u + static_cast<uint32_t>(low[k] - '0');
                }
                if (fn >= 1u && fn <= 12u) out_vk = static_cast<uint16_t>(kVkF1 + fn - 1u);
            } else if (low == "space") out_vk = kVkSpace;
            else if (low == "enter" || low == "return") out_vk = kVkReturn;
            else if (low == "esc" || low == "escape") out_vk = kVkEscape;
            else if (low == "tab") out_vk = kVkTab;
            else if (low == "del" || low == "delete") out_vk = kVkDelete;
            else if (low == "backspace") out_vk = kVkBack;
            else if (low == "home") out_vk = kVkHome;
            else if (low == "end") out_vk = kVkEnd;
            else if (low == "pgup" || low == "pageup") out_vk = kVkPageUp;
            else if (low == "pgdn" || low == "pagedown") out_vk = kVkPageDown;
            else if (low == "left") out_vk = kVkLeft;
            else if (low == "right") out_vk = kVkRight;
            else if (low == "up") out_vk = kVkUp;
            else if (low == "down") out_vk = kVkDown;
        }
        if (plus == std::string_view::npos) break;
        pos = plus + 1u;
    }
    return out_vk != 0u;
}

std::string ResolveLocalizedText(const std::vector<PluginI18nEntry>& entries,
                                 std::string_view lang_bcp47,
                                 std::string_view fallback_utf8) {
    if (entries.empty()) return std::string(fallback_utf8);
    const std::string want = ToLowerAscii(lang_bcp47);
    for (const auto& e : entries) if (e.lang_lower == want) return e.text_utf8;
    const size_t dash = want.find('-');
    const std::string_view prefix = (dash == std::string_view::npos) ? std::string_view(want) : std::string_view(want).substr(0u, dash);
    if (!prefix.empty()) {
        for (const auto& e : entries) {
            if (e.lang_lower == prefix || (e.lang_lower.size() > prefix.size() && e.lang_lower.starts_with(prefix) && e.lang_lower[prefix.size()] == '-')) {
                return e.text_utf8;
            }
        }
    }
    for (const auto& e : entries) if (e.lang_lower == "en-us" || e.lang_lower == "en") return e.text_utf8;
    return entries.front().text_utf8.empty() ? std::string(fallback_utf8) : entries.front().text_utf8;
}

std::string SanitizePluginDataDirName(std::string_view plugin_id) {
    std::string out;
    out.reserve(plugin_id.size());
    for (char c : plugin_id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        out.push_back(ok ? c : '_');
    }
    return out.empty() ? std::string("plugin") : out;
}

PluginRegistry::PluginRegistry(IPluginLoader* loader, const IFileSystem* fs) noexcept
    : loader_(loader), fs_(fs) {}

void PluginRegistry::WalkRoot(const PluginRootDir& root, std::string_view dir, uint32_t depth,
                              std::vector<DiscoveredManifest>& out_found) const {
    if (!fs_ || depth > kMaxPluginScanDepth) return;
    std::vector<DirEntry> entries;
    if (!fs_->EnumerateDirectory(dir, entries)) return;
    for (const auto& e : entries) {
        if (e.is_directory) WalkRoot(root, e.full_path_utf8, depth + 1u, out_found);
        else if (EqualsIgnoreCaseAscii(e.name_utf8, "manifest.json")) out_found.push_back({e.full_path_utf8, std::string(dir), e.size_bytes, e.mtime_100ns, root});
    }
}

bool PluginRegistry::ParseManifest(const DiscoveredManifest& dm, std::string_view lang_bcp47,
                                   PluginDescriptor& d) const {
    if (!loader_ || !fs_ || dm.file_size == 0u || dm.file_size > kMaxPluginManifestBytes) return false;
    std::vector<uint8_t> bytes;
    if (!loader_->ReadFileLimited(dm.manifest_path, kMaxPluginManifestBytes, bytes) || bytes.empty()) return false;
    size_t off = (bytes.size() >= 3u && bytes[0] == 0xEFu && bytes[1] == 0xBBu && bytes[2] == 0xBFu) ? 3u : 0u;
    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(bytes.data() + off), bytes.size() - off,
                                  YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_COMMENTS);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);
    bool ok = false;
    if (yyjson_is_obj(root)) {
        const uint64_t schema = yyjson_get_uint(JGet(root, "schema_version"));
        const auto id = JStr(root, "id");
        const auto entry = JStr(root, "entry");
        const auto arch = ToLowerAscii(JStr(root, "arch"));
        const auto ver_s = JStr(root, "version");
        const auto abi_s = JStr(root, "abi_version");
        uint32_t ifaces_mask = 0u;
        size_t i = 0, m = 0; yyjson_val* it = nullptr;
        yyjson_arr_foreach(JGet(root, "interfaces"), i, m, it) {
            ifaces_mask |= MapInterfaceBit(ReadStr(it));
        }
        SemVer abi_v{};
        const bool abi_ok = ParseSemVer(abi_s, abi_v);
        const bool arch_ok = arch.empty() || arch == "any" || arch == kNativeArch;
        const std::string entry_abs = IsSafeRelativePluginPath(entry) ? JoinUtf8Path(dm.plugin_dir, entry) : std::string{};
        if (schema == 3u && !id.empty() && abi_ok && arch_ok && ifaces_mask != 0u &&
            !entry_abs.empty() && fs_->Exists(entry_abs)) {
            d = PluginDescriptor{};
            d.id.assign(id);
            d.version_str = ver_s.empty() ? std::string("0.0.0") : std::string(ver_s);
            (void)ParseSemVer(d.version_str, d.version);
            d.abi_version = abi_v;
            d.author_utf8 = std::string(JStr(root, "author"));
            d.entry_rel.assign(entry);
            d.entry_abs_path = entry_abs;
            d.plugin_dir = dm.plugin_dir;
            d.manifest_path = dm.manifest_path;
            d.manifest_size = dm.file_size;
            d.manifest_mtime_100ns = dm.mtime_100ns;
            d.interfaces_mask = ifaces_mask;
            d.is_builtin_msix = dm.root.is_builtin_msix;
            d.is_app_dir = dm.root.is_app_dir;
            if (abi_v.major != 3u || abi_v.minor > 3u) {
                d.incompatible_abi = true;
                d.abi_status_note = "Incompatible ABI " + std::string(abi_s) + " (host 3.3)";
            }
            ParseManifestI18n(JGet(root, "i18n"), d.name_i18n, d.desc_i18n);
            d.display_name_utf8 = ResolveLocalizedText(d.name_i18n, lang_bcp47, d.id);
            d.description_utf8 = ResolveLocalizedText(d.desc_i18n, lang_bcp47, {});
            if (yyjson_val* dec = JGet(root, "decoder"); yyjson_is_obj(dec)) {
                d.has_decoder_meta = true;
                const auto role = JStr(dec, "role");
                d.decoder.role = (role == "document") ? QVX_DECODER_ROLE_DOCUMENT :
                                 (role == "image") ? QVX_DECODER_ROLE_IMAGE : QVX_DECODER_ROLE_UNKNOWN;
                d.decoder.priority = (JStr(dec, "priority") == "override")
                                         ? QVX_DECODER_PRIORITY_OVERRIDE : QVX_DECODER_PRIORITY_FALLBACK;
                yyjson_arr_foreach(JGet(dec, "caps"), i, m, it) d.decoder.caps |= MapDecoderCapBit(ReadStr(it));
                yyjson_arr_foreach(JGet(dec, "extensions"), i, m, it) {
                    if (const auto ex = ReadStr(it); !ex.empty()) d.decoder.extensions.push_back(ToLowerAscii(ex));
                }
            }
            ParseContributes(JGet(root, "contributes"), lang_bcp47, d);
            ok = true;
        }
    }
    yyjson_doc_free(doc);
    return ok;
}

void PluginRegistry::RecomputeFastFlags() noexcept {
    bool any = false, ovr = false;
    for (const auto& p : plugins_) {
        if (p.incompatible_abi) continue;
        if ((p.interfaces_mask & (1u << QVX_IFACE_DECODER)) != 0u) {
            any = true;
            if (p.has_decoder_meta && p.decoder.priority == QVX_DECODER_PRIORITY_OVERRIDE) ovr = true;
        }
    }
    has_any_decoder_.store(any, std::memory_order_release);
    has_override_decoder_.store(ovr, std::memory_order_release);
}

bool PluginRegistry::ScanManifestsStatic(const std::vector<PluginRootDir>& roots,
                                         std::string_view data_root_utf8,
                                         std::string_view lang_bcp47) {
    data_root_utf8_.assign(data_root_utf8);
    last_scan_used_cache_ = false;
    std::vector<DiscoveredManifest> discovered;
    for (const auto& r : roots) {
        if (loader_ && r.writable) loader_->CleanupPendingDeletes(r.path_utf8);
        WalkRoot(r, r.path_utf8, 0u, discovered);
    }
    for (size_t i = 1u; i < discovered.size(); ++i) {
        size_t j = i;
        while (j > 0u && discovered[j].manifest_path < discovered[j - 1u].manifest_path) {
            std::swap(discovered[j], discovered[j - 1u]);
            --j;
        }
    }
    const std::string cache_path = data_root_utf8_.empty() ? std::string{} : JoinUtf8Path(data_root_utf8_, "plugins.cache");
    if (!cache_path.empty() && TryLoadCache(cache_path, lang_bcp47, discovered)) {
        last_scan_used_cache_ = true;
        RecomputeFastFlags();
        return true;
    }
    plugins_.clear();
    for (const auto& dm : discovered) {
        PluginDescriptor pd{};
        if (!ParseManifest(dm, lang_bcp47, pd)) continue;
        auto it = std::find_if(plugins_.begin(), plugins_.end(), [&](const PluginDescriptor& e) { return e.id == pd.id; });
        if (it == plugins_.end()) plugins_.push_back(std::move(pd));
        else if (ShouldReplaceExisting(*it, pd)) *it = std::move(pd);
    }
    if (!cache_path.empty()) SaveCache(cache_path, lang_bcp47, discovered);
    RecomputeFastFlags();
    return true;
}

void PluginRegistry::SetLanguage(std::string_view lang_bcp47) {
    for (auto& p : plugins_) {
        p.display_name_utf8 = ResolveLocalizedText(p.name_i18n, lang_bcp47, p.id);
        p.description_utf8 = ResolveLocalizedText(p.desc_i18n, lang_bcp47, {});
        for (auto& c : p.commands) c.title_utf8 = ResolveLocalizedText(c.title_i18n, lang_bcp47, c.raw_id);
    }
}

const PluginDescriptor* PluginRegistry::Find(std::string_view plugin_id) const noexcept {
    for (const auto& p : plugins_) {
        if (p.id == plugin_id) return &p;
    }
    return nullptr;
}

const PluginDescriptor* PluginRegistry::FindDecoderForExtension(
    std::string_view ext_lower, QVX_DecoderPriority prio, const ConfigStore* cfg_store) const noexcept {
    if (ext_lower.empty()) return nullptr;
    const std::string ext_low = ToLowerAscii(ext_lower);
    std::string ext_key("takeover_");
    ext_key.append(ext_low.starts_with('.') ? std::string_view(ext_low).substr(1u) : std::string_view(ext_low));
    const PluginDescriptor* best = nullptr;
    for (const auto& p : plugins_) {
        if (p.incompatible_abi || !p.has_decoder_meta || (p.interfaces_mask & (1u << QVX_IFACE_DECODER)) == 0u) continue;
        if (std::find(p.decoder.extensions.begin(), p.decoder.extensions.end(), ext_low) == p.decoder.extensions.end()) continue;
        bool enabled = true, takeover = true;
        if (cfg_store) {
            for (const auto& pc : cfg_store->Config().plugin_configs) {
                if (pc.plugin_id != p.id) continue;
                enabled = pc.enabled;
                for (const auto& pr : pc.params) {
                    if (!pr.is_string && (pr.key == "takeover_builtin" || pr.key == ext_key) && pr.num_val < 0.5f) takeover = false;
                }
                break;
            }
        }
        if (!enabled) continue;
        const bool is_ovr = (p.decoder.priority == static_cast<uint8_t>(QVX_DECODER_PRIORITY_OVERRIDE));
        if (prio == QVX_DECODER_PRIORITY_OVERRIDE ? (!is_ovr || !takeover) : (is_ovr && takeover)) continue;
        if (!best || p.version > best->version) best = &p;
    }
    return best;
}

void PluginRegistry::CollectDynamicDecoderExtensions(QVX_DecoderRole role, std::vector<std::string>& out_exts) const {
    out_exts.clear();
    for (const auto& p : plugins_) {
        if (p.incompatible_abi || !p.has_decoder_meta || (p.interfaces_mask & (1u << QVX_IFACE_DECODER)) == 0u) continue;
        if (p.decoder.role != static_cast<uint8_t>(role)) continue;
        for (const auto& ex : p.decoder.extensions) {
            if (std::find(out_exts.begin(), out_exts.end(), ex) == out_exts.end()) out_exts.push_back(ex);
        }
    }
}

std::vector<std::string> PluginRegistry::CollectMatchingInfoRowPlugins(std::string_view ext_lower, const ConfigStore* cfg_store) const {
    const std::string ext_low = ToLowerAscii(ext_lower);
    struct Match { int32_t order; std::string id; };
    std::vector<Match> matches;
    for (const auto& p : plugins_) {
        if (p.incompatible_abi || p.info_row_hooks.empty()) continue;
        if (cfg_store) {
            bool en = true;
            for (const auto& pc : cfg_store->Config().plugin_configs) if (pc.plugin_id == p.id) { en = pc.enabled; break; }
            if (!en) continue;
        }
        for (const auto& hk : p.info_row_hooks) {
            if (hk.extensions.empty() || std::find(hk.extensions.begin(), hk.extensions.end(), ext_low) != hk.extensions.end()) {
                matches.push_back({hk.order, p.id}); break;
            }
        }
    }
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) { return a.order < b.order; });
    std::vector<std::string> out; out.reserve(matches.size());
    for (auto& m : matches) out.push_back(std::move(m.id));
    return out;
}

bool ValidateQvxDecoderFrame(const QVX_DecoderFrame& frame, void (*free_fn)(void*, uint8_t*), void* host_ctx) noexcept {
    auto reject = [&]() noexcept {
        if (free_fn) {
            if (frame.pixels) free_fn(host_ctx, frame.pixels);
            if (frame.icc_data) free_fn(host_ctx, frame.icc_data);
            if (frame.struct_size >= QVX_DECODER_FRAME_V3_1_SIZE && frame.gainmap_pixels) free_fn(host_ctx, frame.gainmap_pixels);
            if (frame.struct_size >= QVX_DECODER_FRAME_V3_3_SIZE && frame.uv_pixels) free_fn(host_ctx, frame.uv_pixels);
        }
        return false;
    };
    if (!frame.width || !frame.height || frame.width > kMaxQvxFrameDim || frame.height > kMaxQvxFrameDim || !frame.pixels) return reject();
    if (frame.format == QVX_PIXFMT_NV12 || frame.format == QVX_PIXFMT_P010) {
        const bool is_p010 = (frame.format == QVX_PIXFMT_P010);
        const uint64_t y_bytes = static_cast<uint64_t>(frame.stride) * frame.height;
        const uint64_t uv_bytes = static_cast<uint64_t>(frame.uv_stride) * ((static_cast<uint64_t>(frame.height) + 1u) / 2u);
        if (frame.struct_size < QVX_DECODER_FRAME_V3_3_SIZE || !frame.uv_pixels ||
            frame.stride < static_cast<uint64_t>(frame.width) * (is_p010 ? 2u : 1u) ||
            frame.uv_stride < ((static_cast<uint64_t>(frame.width) + 1u) / 2u) * (is_p010 ? 4u : 2u) ||
            !y_bytes || !uv_bytes || y_bytes > kMaxQvxFrameBytes || uv_bytes > kMaxQvxFrameBytes || y_bytes + uv_bytes > kMaxQvxFrameBytes) return reject();
    } else {
        const uint32_t bpp = (frame.format == QVX_PIXFMT_RGBA16F || frame.format == QVX_PIXFMT_RGBA16U) ? 8u : (frame.format == QVX_PIXFMT_RGBA32F ? 16u : 4u);
        const uint64_t total_bytes = static_cast<uint64_t>(frame.stride) * frame.height;
        if (static_cast<uint64_t>(frame.stride) < static_cast<uint64_t>(frame.width) * bpp || !total_bytes || total_bytes > kMaxQvxFrameBytes) return reject();
    }
    if (frame.struct_size >= QVX_DECODER_FRAME_V3_1_SIZE && frame.gainmap_pixels &&
        (!frame.gainmap_width || !frame.gainmap_height || frame.gainmap_stride < frame.gainmap_width ||
         static_cast<uint64_t>(frame.gainmap_stride) * frame.gainmap_height > kMaxQvxGainmapBytes)) return reject();
    return true;
}

} // namespace qv::core
