#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "yyjson.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace qv::core {

namespace {

enum class FieldScope : uint8_t { Portable = 0, Local = 1 };

std::string NormalizeCommandKey(std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1u);
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.remove_suffix(1u);
    if (raw.empty()) return {};
    if (raw.starts_with(kCoreCommandPrefix) || raw.starts_with(kExtCommandPrefix)) {
        return std::string(raw);
    }
    std::string out;
    out.reserve(kCoreCommandPrefix.size() + raw.size());
    out.append(kCoreCommandPrefix);
    out.append(raw);
    return out;
}

std::string_view LegacyToolbarIndexToKey(size_t mode_idx, uint8_t legacy_id) noexcept {
    if (legacy_id == 254u) return kSeparatorCommandId;
    static constexpr std::string_view kMode0Keys[] = {
        "core.nav.prev", "core.nav.next", "core.transform.rotate_left",
        "core.transform.rotate_right", "core.transform.flip_h", "core.view.zoom_100",
        "core.view.fit", "core.view.gallery", "core.view.info",
        "core.view.minimap", "core.toolbar.pin"
    };
    static constexpr std::string_view kMode1Keys[] = {
        "core.nav.prev", "core.anim.step_prev", "core.anim.toggle_play",
        "core.anim.step_next", "core.anim.speed_toggle", "core.nav.next", "core.toolbar.pin"
    };
    if (mode_idx == 1u) {
        return (legacy_id < std::size(kMode1Keys)) ? kMode1Keys[legacy_id] : std::string_view{};
    }
    if (mode_idx == 0u) {
        return (legacy_id < std::size(kMode0Keys)) ? kMode0Keys[legacy_id] : std::string_view{};
    }
    return {};
}

std::string_view LegacyActionIntToKey(int32_t legacy_action) noexcept {
    switch (legacy_action) {
        case 0:    return {};
        case 1002: return "core.view.smart_zoom";
        case 1003: return "core.nav.next";
        case 1004: return "core.nav.prev";
        case 2016: return "core.sys.exit";
        case 2101: return "core.transform.rotate_left";
        case 2102: return "core.transform.rotate_right";
        case 2103: return "core.transform.flip_h";
        case 2104: return "core.view.zoom_100";
        case 2105: return "core.view.fit";
        case 2106: return "core.view.gallery";
        case 2107: return "core.view.info";
        case 2108: return "core.view.minimap";
        case 2109: return "core.toolbar.pin";
        case 2110: return "core.anim.toggle_play";
        case 2111: return "core.anim.step_prev";
        case 2112: return "core.anim.step_next";
        case 2113: return "core.anim.speed_toggle";
        default:   return {};
    }
}

void ReadActionField(yyjson_val* val, std::string& out) {
    out.clear();
    if (!val) return;
    if (yyjson_is_str(val)) {
        out = NormalizeCommandKey(std::string_view(yyjson_get_str(val), yyjson_get_len(val)));
    } else if (yyjson_is_uint(val)) {
        const auto mapped = LegacyActionIntToKey(static_cast<int32_t>(yyjson_get_uint(val)));
        if (!mapped.empty()) out.assign(mapped);
    } else if (yyjson_is_sint(val)) {
        const auto mapped = LegacyActionIntToKey(static_cast<int32_t>(yyjson_get_sint(val)));
        if (!mapped.empty()) out.assign(mapped);
    }
}

yyjson_mut_val* EnsureGroupObj(yyjson_mut_doc* doc, yyjson_mut_val* root, const char* group) noexcept {
    yyjson_mut_val* obj = yyjson_mut_obj_get(root, group);
    if (!obj) {
        obj = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_val(doc, root, group, obj);
    }
    return obj;
}

void WriteWindowGeometry(yyjson_mut_doc* doc, yyjson_mut_val* local_obj, const WindowGeometry& g) noexcept {
    yyjson_mut_val* geo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, geo, "x", g.x);
    yyjson_mut_obj_add_int(doc, geo, "y", g.y);
    yyjson_mut_obj_add_int(doc, geo, "width", g.width);
    yyjson_mut_obj_add_int(doc, geo, "height", g.height);
    yyjson_mut_obj_add_bool(doc, geo, "maximized", g.maximized);
    yyjson_mut_obj_add_bool(doc, geo, "fullscreen", g.fullscreen);
    yyjson_mut_obj_add_val(doc, local_obj, "window_geometry", geo);
}

bool ReadWindowGeometry(yyjson_val* root, WindowGeometry& out) noexcept {
    yyjson_val* local = yyjson_obj_get(root, "local");
    if (!yyjson_is_obj(local)) return false;
    yyjson_val* geo = yyjson_obj_get(local, "window_geometry");
    if (!yyjson_is_obj(geo)) return false;
    if (yyjson_val* v = yyjson_obj_get(geo, "x"); yyjson_is_int(v)) out.x = static_cast<int32_t>(yyjson_get_sint(v));
    if (yyjson_val* v = yyjson_obj_get(geo, "y"); yyjson_is_int(v)) out.y = static_cast<int32_t>(yyjson_get_sint(v));
    if (yyjson_val* v = yyjson_obj_get(geo, "width"); yyjson_is_int(v)) out.width = static_cast<int32_t>(yyjson_get_sint(v));
    if (yyjson_val* v = yyjson_obj_get(geo, "height"); yyjson_is_int(v)) out.height = static_cast<int32_t>(yyjson_get_sint(v));
    if (yyjson_val* v = yyjson_obj_get(geo, "maximized"); yyjson_is_bool(v)) out.maximized = yyjson_get_bool(v);
    if (yyjson_val* v = yyjson_obj_get(geo, "fullscreen"); yyjson_is_bool(v)) out.fullscreen = yyjson_get_bool(v);
    return true;
}

yyjson_mut_val* WriteOrderedList(yyjson_mut_doc* doc, const OrderedCommandList& list) noexcept {
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    yyjson_mut_val* ord = yyjson_mut_arr(doc);
    const size_t oc = (std::min)(list.order.size(), kMaxOrderedCommands);
    for (size_t i = 0; i < oc; ++i) {
        yyjson_mut_arr_add_strn(doc, ord, list.order[i].data(), list.order[i].size());
    }
    yyjson_mut_obj_add_val(doc, obj, "order", ord);

    yyjson_mut_val* hid = yyjson_mut_arr(doc);
    const size_t hc = (std::min)(list.hidden.size(), kMaxOrderedCommands);
    for (size_t i = 0; i < hc; ++i) {
        yyjson_mut_arr_add_strn(doc, hid, list.hidden[i].data(), list.hidden[i].size());
    }
    yyjson_mut_obj_add_val(doc, obj, "hidden", hid);
    return obj;
}

void ReadOrderedList(yyjson_val* obj, OrderedCommandList& out, size_t mode_idx) noexcept {
    if (!yyjson_is_obj(obj)) return;
    out = OrderedCommandList{};
    if (yyjson_val* arr = yyjson_obj_get(obj, "order"); yyjson_is_arr(arr)) {
        size_t idx = 0, max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(arr, idx, max, item) {
            if (out.order.size() >= kMaxOrderedCommands) break;
            if (yyjson_is_str(item)) {
                std::string k = NormalizeCommandKey(std::string_view(yyjson_get_str(item), yyjson_get_len(item)));
                if (!k.empty()) out.order.push_back(std::move(k));
            } else if (yyjson_is_uint(item)) {
                const uint64_t val = yyjson_get_uint(item);
                if (val <= 255u) {
                    const auto mapped = LegacyToolbarIndexToKey(mode_idx, static_cast<uint8_t>(val));
                    if (!mapped.empty()) out.order.emplace_back(mapped);
                }
            }
        }
    }
    if (yyjson_val* hid = yyjson_obj_get(obj, "hidden"); yyjson_is_arr(hid)) {
        size_t idx = 0, max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(hid, idx, max, item) {
            if (out.hidden.size() >= kMaxOrderedCommands) break;
            if (yyjson_is_str(item)) {
                std::string k = NormalizeCommandKey(std::string_view(yyjson_get_str(item), yyjson_get_len(item)));
                if (!k.empty()) out.hidden.push_back(std::move(k));
            } else if (yyjson_is_uint(item)) {
                const uint64_t val = yyjson_get_uint(item);
                if (val <= 255u) {
                    const auto mapped = LegacyToolbarIndexToKey(mode_idx, static_cast<uint8_t>(val));
                    if (!mapped.empty()) out.hidden.emplace_back(mapped);
                }
            }
        }
    } else if (yyjson_val* hm = yyjson_obj_get(obj, "hidden_mask"); yyjson_is_uint(hm)) {
        const uint64_t mask = yyjson_get_uint(hm);
        for (uint8_t bit = 0u; bit < 64u; ++bit) {
            if ((mask & (1ULL << bit)) != 0u) {
                const auto mapped = LegacyToolbarIndexToKey(mode_idx, bit);
                if (!mapped.empty()) out.hidden.emplace_back(mapped);
            }
        }
    }
    out.NormalizePartition();
}

void WriteStructuredPortable(yyjson_mut_doc* doc, yyjson_mut_val* root, const AppConfig& cfg) noexcept {
    yyjson_mut_val* layouts = EnsureGroupObj(doc, root, "layouts");

    yyjson_mut_val* tb_arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < kToolbarModeCount; ++i) {
        yyjson_mut_arr_add_val(tb_arr, WriteOrderedList(doc, cfg.toolbar_layouts.modes[i]));
    }
    yyjson_mut_obj_add_val(doc, layouts, "toolbar_modes", tb_arr);

    yyjson_mut_val* cm_obj = WriteOrderedList(doc, cfg.context_menu_layout.items);
    yyjson_mut_obj_add_uint(doc, cm_obj, "top_count", cfg.context_menu_layout.top_count);
    yyjson_mut_obj_add_val(doc, layouts, "context_menu", cm_obj);

    yyjson_mut_val* inp = EnsureGroupObj(doc, root, "input");

    yyjson_mut_val* mg_arr = yyjson_mut_arr(doc);
    for (const auto& r : cfg.mouse_gestures) {
        yyjson_mut_val* ro = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, ro, "mod1", r.mod1);
        yyjson_mut_obj_add_uint(doc, ro, "mod2", r.mod2);
        yyjson_mut_obj_add_uint(doc, ro, "trigger", r.trigger);
        yyjson_mut_obj_add_strn(doc, ro, "action", r.action_id.data(), r.action_id.size());
        yyjson_mut_arr_add_val(mg_arr, ro);
    }
    yyjson_mut_obj_add_val(doc, inp, "mouse_gestures", mg_arr);

    yyjson_mut_val* hk_arr = yyjson_mut_arr(doc);
    for (const auto& r : cfg.hotkey_rules) {
        yyjson_mut_val* ro = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strn(doc, ro, "action", r.action_id.data(), r.action_id.size());
        yyjson_mut_obj_add_uint(doc, ro, "vk", r.vk);
        yyjson_mut_obj_add_uint(doc, ro, "modifiers", r.modifiers);
        yyjson_mut_arr_add_val(hk_arr, ro);
    }
    yyjson_mut_obj_add_val(doc, inp, "hotkey_rules", hk_arr);

    yyjson_mut_val* gw4 = yyjson_mut_arr(doc);
    for (const auto& v : cfg.gesture_wheel_actions4) yyjson_mut_arr_add_strn(doc, gw4, v.data(), v.size());
    yyjson_mut_obj_add_val(doc, inp, "gesture_wheel_4", gw4);

    yyjson_mut_val* gw8 = yyjson_mut_arr(doc);
    for (const auto& v : cfg.gesture_wheel_actions8) yyjson_mut_arr_add_strn(doc, gw8, v.data(), v.size());
    yyjson_mut_obj_add_val(doc, inp, "gesture_wheel_8", gw8);
}

void ReadStructuredPortable(yyjson_val* root, AppConfig& cfg) noexcept {
    if (yyjson_val* layouts = yyjson_obj_get(root, "layouts"); yyjson_is_obj(layouts)) {
        if (yyjson_val* tb = yyjson_obj_get(layouts, "toolbar_modes"); yyjson_is_arr(tb)) {
            size_t idx = 0, max = 0;
            yyjson_val* item = nullptr;
            yyjson_arr_foreach(tb, idx, max, item) {
                if (idx >= kToolbarModeCount) break;
                ReadOrderedList(item, cfg.toolbar_layouts.modes[idx], idx);
            }
        }
        if (yyjson_val* cm = yyjson_obj_get(layouts, "context_menu"); yyjson_is_obj(cm)) {
            ReadOrderedList(cm, cfg.context_menu_layout.items, 0u);
            if (yyjson_val* tc = yyjson_obj_get(cm, "top_count"); yyjson_is_uint(tc)) {
                cfg.context_menu_layout.top_count = static_cast<uint8_t>((std::min<uint64_t>)(yyjson_get_uint(tc), kMaxContextTopActions));
            }
        }
    }

    if (yyjson_val* inp = yyjson_obj_get(root, "input"); yyjson_is_obj(inp)) {
        if (yyjson_val* mg = yyjson_obj_get(inp, "mouse_gestures"); yyjson_is_arr(mg)) {
            cfg.mouse_gestures.clear();
            size_t idx = 0, max = 0;
            yyjson_val* item = nullptr;
            yyjson_arr_foreach(mg, idx, max, item) {
                if (!yyjson_is_obj(item) || cfg.mouse_gestures.size() >= 128u) continue;
                MouseGestureRule r{};
                if (yyjson_val* v = yyjson_obj_get(item, "mod1"); yyjson_is_uint(v)) r.mod1 = static_cast<uint8_t>(yyjson_get_uint(v));
                if (yyjson_val* v = yyjson_obj_get(item, "mod2"); yyjson_is_uint(v)) r.mod2 = static_cast<uint8_t>(yyjson_get_uint(v));
                if (yyjson_val* v = yyjson_obj_get(item, "trigger"); yyjson_is_uint(v)) r.trigger = static_cast<uint8_t>(yyjson_get_uint(v));
                ReadActionField(yyjson_obj_get(item, "action"), r.action_id);
                cfg.mouse_gestures.push_back(std::move(r));
            }
        }
        if (yyjson_val* hk = yyjson_obj_get(inp, "hotkey_rules"); yyjson_is_arr(hk)) {
            cfg.hotkey_rules.clear();
            size_t idx = 0, max = 0;
            yyjson_val* item = nullptr;
            yyjson_arr_foreach(hk, idx, max, item) {
                if (!yyjson_is_obj(item) || cfg.hotkey_rules.size() >= 256u) continue;
                HotkeyRule r{};
                ReadActionField(yyjson_obj_get(item, "action"), r.action_id);
                if (yyjson_val* v = yyjson_obj_get(item, "vk"); yyjson_is_uint(v)) r.vk = static_cast<uint16_t>(yyjson_get_uint(v));
                if (yyjson_val* v = yyjson_obj_get(item, "modifiers"); yyjson_is_uint(v)) r.modifiers = static_cast<uint8_t>(yyjson_get_uint(v));
                cfg.hotkey_rules.push_back(std::move(r));
            }
        }
        if (yyjson_val* gw4 = yyjson_obj_get(inp, "gesture_wheel_4"); yyjson_is_arr(gw4)) {
            size_t idx = 0, max = 0;
            yyjson_val* item = nullptr;
            bool any_non_empty = false;
            yyjson_arr_foreach(gw4, idx, max, item) {
                if (idx >= 4u) break;
                ReadActionField(item, cfg.gesture_wheel_actions4[idx]);
                if (!cfg.gesture_wheel_actions4[idx].empty()) any_non_empty = true;
            }
            if (!any_non_empty) {
                const auto& d4 = ConfigStore::DefaultGestureWheelActions4();
                for (size_t i = 0; i < 4u; ++i) cfg.gesture_wheel_actions4[i].assign(d4[i]);
            }
        }
        if (yyjson_val* gw8 = yyjson_obj_get(inp, "gesture_wheel_8"); yyjson_is_arr(gw8)) {
            size_t idx = 0, max = 0;
            yyjson_val* item = nullptr;
            bool any_non_empty = false;
            yyjson_arr_foreach(gw8, idx, max, item) {
                if (idx >= 8u) break;
                ReadActionField(item, cfg.gesture_wheel_actions8[idx]);
                if (!cfg.gesture_wheel_actions8[idx].empty()) any_non_empty = true;
            }
            if (!any_non_empty) {
                const auto& d8 = ConfigStore::DefaultGestureWheelActions8();
                for (size_t i = 0; i < 8u; ++i) cfg.gesture_wheel_actions8[i].assign(d8[i]);
            }
        }
    }
}

std::string SerializeJsonImpl(const AppConfig& cfg, bool include_local) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    if (!doc) return {};
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_uint(doc, root, "schema_version", kConfigSchemaVersion);

#define QV_CFG_BOOL(field, group, key, def_val, scope, domain)                                     \
    if (include_local || FieldScope::scope == FieldScope::Portable) {                              \
        yyjson_mut_obj_add_bool(doc, EnsureGroupObj(doc, root, group), key, cfg.field);            \
    }
#define QV_CFG_INT(field, group, key, def_val, min_v, max_v, scope, domain)                        \
    if (include_local || FieldScope::scope == FieldScope::Portable) {                              \
        yyjson_mut_obj_add_int(doc, EnsureGroupObj(doc, root, group), key, cfg.field);             \
    }
#define QV_CFG_UINT(field, group, key, def_val, min_v, max_v, scope, domain)                       \
    if (include_local || FieldScope::scope == FieldScope::Portable) {                              \
        yyjson_mut_obj_add_uint(doc, EnsureGroupObj(doc, root, group), key, cfg.field);            \
    }
#define QV_CFG_FLOAT(field, group, key, def_val, min_v, max_v, scope, domain)                      \
    if (include_local || FieldScope::scope == FieldScope::Portable) {                              \
        yyjson_mut_obj_add_real(doc, EnsureGroupObj(doc, root, group), key, static_cast<double>(cfg.field)); \
    }
#define QV_CFG_STR(field, group, key, def_val, scope, domain)                                      \
    if (include_local || FieldScope::scope == FieldScope::Portable) {                              \
        yyjson_mut_obj_add_strn(doc, EnsureGroupObj(doc, root, group), key, cfg.field.data(), cfg.field.size()); \
    }
#include "qv_core/config_fields.def"
#undef QV_CFG_BOOL
#undef QV_CFG_INT
#undef QV_CFG_UINT
#undef QV_CFG_FLOAT
#undef QV_CFG_STR

    if (include_local) {
        WriteWindowGeometry(doc, EnsureGroupObj(doc, root, "local"), cfg.window_geometry);
    }
    WriteStructuredPortable(doc, root, cfg);

    size_t out_len = 0;
    char* json_str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &out_len);
    std::string result;
    if (json_str) {
        result.assign(json_str, out_len);
        std::free(json_str);
    }
    yyjson_mut_doc_free(doc);
    return result;
}

bool DeserializeJsonImpl(std::span<const uint8_t> raw_bytes, bool allow_local, AppConfig& cfg) noexcept {
    if (raw_bytes.empty()) return false;
    size_t off = 0;
    if (raw_bytes.size() >= 3u && raw_bytes[0] == 0xEFu && raw_bytes[1] == 0xBBu && raw_bytes[2] == 0xBFu) {
        off = 3u;
    }
    const char* ptr = reinterpret_cast<const char*>(raw_bytes.data() + off);
    const size_t len = raw_bytes.size() - off;
    yyjson_doc* doc = yyjson_read(ptr, len, YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_COMMENTS);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return false;
    }

#define QV_CFG_BOOL(field, group, key, def_val, scope, domain)                                     \
    if (allow_local || FieldScope::scope == FieldScope::Portable) {                                \
        if (yyjson_val* g = yyjson_obj_get(root, group); yyjson_is_obj(g)) {                       \
            if (yyjson_val* v = yyjson_obj_get(g, key); yyjson_is_bool(v)) {                       \
                cfg.field = yyjson_get_bool(v);                                                    \
            }                                                                                      \
        }                                                                                          \
    }
#define QV_CFG_INT(field, group, key, def_val, min_v, max_v, scope, domain)                        \
    if (allow_local || FieldScope::scope == FieldScope::Portable) {                                \
        if (yyjson_val* g = yyjson_obj_get(root, group); yyjson_is_obj(g)) {                       \
            if (yyjson_val* v = yyjson_obj_get(g, key); yyjson_is_int(v)) {                        \
                cfg.field = static_cast<int32_t>(yyjson_get_sint(v));                              \
            }                                                                                      \
        }                                                                                          \
    }
#define QV_CFG_UINT(field, group, key, def_val, min_v, max_v, scope, domain)                       \
    if (allow_local || FieldScope::scope == FieldScope::Portable) {                                \
        if (yyjson_val* g = yyjson_obj_get(root, group); yyjson_is_obj(g)) {                       \
            if (yyjson_val* v = yyjson_obj_get(g, key); yyjson_is_uint(v)) {                       \
                cfg.field = static_cast<uint32_t>(yyjson_get_uint(v));                             \
            }                                                                                      \
        }                                                                                          \
    }
#define QV_CFG_FLOAT(field, group, key, def_val, min_v, max_v, scope, domain)                      \
    if (allow_local || FieldScope::scope == FieldScope::Portable) {                                \
        if (yyjson_val* g = yyjson_obj_get(root, group); yyjson_is_obj(g)) {                       \
            if (yyjson_val* v = yyjson_obj_get(g, key); yyjson_is_num(v)) {                        \
                cfg.field = static_cast<float>(yyjson_get_num(v));                                 \
            }                                                                                      \
        }                                                                                          \
    }
#define QV_CFG_STR(field, group, key, def_val, scope, domain)                                      \
    if (allow_local || FieldScope::scope == FieldScope::Portable) {                                \
        if (yyjson_val* g = yyjson_obj_get(root, group); yyjson_is_obj(g)) {                       \
            if (yyjson_val* v = yyjson_obj_get(g, key); yyjson_is_str(v)) {                        \
                cfg.field.assign(yyjson_get_str(v), yyjson_get_len(v));                            \
            }                                                                                      \
        }                                                                                          \
    }
#include "qv_core/config_fields.def"
#undef QV_CFG_BOOL
#undef QV_CFG_INT
#undef QV_CFG_UINT
#undef QV_CFG_FLOAT
#undef QV_CFG_STR

    if (allow_local) {
        (void)ReadWindowGeometry(root, cfg.window_geometry);
    }
    ReadStructuredPortable(root, cfg);
    yyjson_doc_free(doc);
    return true;
}

} // namespace

bool ConfigStore::LoadFromJsonBytes(std::span<const uint8_t> raw_bytes) noexcept {
    if (!DeserializeJsonImpl(raw_bytes, /*allow_local=*/true, config_)) {
        return false;
    }
    config_.geometry_dirty = false;
    CommitMutation(kDomAll);
    return true;
}

std::string ConfigStore::SerializeToJsonUtf8() const {
    return SerializeJsonImpl(config_, /*include_local=*/true);
}

std::string ConfigStore::SerializeMergedWithDiskJson(std::span<const uint8_t> disk_json_bytes) const {
    if (config_.geometry_dirty || disk_json_bytes.empty()) {
        return SerializeToJsonUtf8();
    }
    AppConfig merged = config_;
    const char* ptr = reinterpret_cast<const char*>(disk_json_bytes.data());
    yyjson_doc* doc = yyjson_read(ptr, disk_json_bytes.size(), YYJSON_READ_ALLOW_TRAILING_COMMAS);
    if (doc) {
        yyjson_val* root = yyjson_doc_get_root(doc);
        if (yyjson_is_obj(root)) {
            (void)ReadWindowGeometry(root, merged.window_geometry);
        }
        yyjson_doc_free(doc);
    }
    return SerializeJsonImpl(merged, /*include_local=*/true);
}

std::string ConfigStore::ExportPortableJsonUtf8() const {
    return SerializeJsonImpl(config_, /*include_local=*/false);
}

bool ConfigStore::ImportPortableJson(std::span<const uint8_t> imported_json_bytes) noexcept {
    if (!DeserializeJsonImpl(imported_json_bytes, /*allow_local=*/false, config_)) {
        return false;
    }
    CommitMutation(kDomAll & ~kDomLocal);
    return true;
}

} // namespace qv::core
