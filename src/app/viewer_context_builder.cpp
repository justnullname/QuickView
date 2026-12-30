#include "viewer_context_menu.h"
#include "qv_core/hotkey_table.h"
#include "viewer_session.h"
#include "viewer_toolbar_commands.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace qv::app {

namespace {

qv::core::CommandBadge QueryCmdBadge(const qv::core::CommandBus* bus, std::string_view key, uint32_t mask) noexcept {
    if (!bus) return {};
    const auto id = bus->ResolveId(key);
    return (id != qv::core::kInvalidCommandId) ? bus->QueryBadge(id, mask) : qv::core::CommandBadge{};
}

bool IsCmdEnabled(const qv::core::CommandBus* bus, std::string_view key, uint32_t mask) noexcept {
    if (!bus) return true;
    const auto id = bus->ResolveId(key);
    return (id == qv::core::kInvalidCommandId) ? true : bus->IsEnabled(id, mask);
}

std::string StrOf(qv::ui::Language lang, qv::ui::StringId id) {
    const auto sv = qv::ui::GetString(lang, id);
    return std::string(sv.data(), sv.size());
}

std::string StripTrailingEllipsis(std::string s) {
    while (s.size() >= 3u && s.ends_with("...")) {
        s.resize(s.size() - 3u);
    }
    while (s.size() >= 3u && s.ends_with("\xE2\x80\xA6")) {
        s.resize(s.size() - 3u);
    }
    while (!s.empty() && s.back() == ' ') {
        s.pop_back();
    }
    return s;
}

bool IsKeyHidden(const qv::core::OrderedCommandList* layout, std::string_view key) noexcept {
    if (!layout || key.empty() || key == "core.sys.settings") return false;
    return layout->IsHidden(key);
}

qv::ui::ContextMenuActionTile ItemToTopTile(const qv::ui::ContextMenuItem& it) {
    qv::ui::ContextMenuActionTile tile{};
    tile.command_key = it.command_key;
    tile.icon_id = it.icon_id;
    tile.label = (it.command_key == "core.file.open") ? StripTrailingEllipsis(it.label) : it.label;
    tile.enabled = it.enabled;
    tile.danger = it.danger;
    return tile;
}

void ApplyCustomContextMenuLayout(std::vector<qv::ui::ContextMenuItem>& pool,
                                  const qv::core::OrderedCommandList& layout,
                                  uint8_t top_count,
                                  std::vector<qv::ui::ContextMenuActionTile>& out_top,
                                  std::vector<qv::ui::ContextMenuItem>& out_items) {
    std::erase_if(pool, [&](const qv::ui::ContextMenuItem& it) {
        return !it.command_key.empty() && IsKeyHidden(&layout, it.command_key);
    });

    std::vector<bool> used(pool.size(), false);
    out_top.clear();
    out_items.clear();
    out_items.reserve(pool.size() + 8u);

    for (const auto& key : layout.order) {
        if (qv::core::IsSeparatorCommandId(key)) {
            qv::ui::ContextMenuItem sep{};
            sep.type = qv::ui::ContextMenuItemType::Separator;
            out_items.push_back(std::move(sep));
            continue;
        }
        for (size_t i = 0; i < pool.size(); ++i) {
            if (used[i] || pool[i].command_key != key) continue;
            used[i] = true;
            if (out_top.size() < top_count &&
                pool[i].type != qv::ui::ContextMenuItemType::Submenu &&
                pool[i].type != qv::ui::ContextMenuItemType::Separator) {
                out_top.push_back(ItemToTopTile(pool[i]));
            } else {
                out_items.push_back(std::move(pool[i]));
            }
            break;
        }
    }

    // Collect unused items; insert newly added ext.* right before Settings/Exit tail anchors.
    size_t anchor_pos = out_items.size();
    for (size_t k = 0; k < out_items.size(); ++k) {
        if (out_items[k].command_key == "core.sys.settings" ||
            out_items[k].command_key == "core.sys.exit") {
            anchor_pos = k;
            break;
        }
    }
    std::vector<qv::ui::ContextMenuItem> unplaced_ext;
    std::vector<qv::ui::ContextMenuItem> unplaced_other;
    for (size_t i = 0; i < pool.size(); ++i) {
        if (used[i]) continue;
        if (pool[i].command_key.starts_with("ext.") || pool[i].command_key == "core.tools.ocr") {
            unplaced_ext.push_back(std::move(pool[i]));
        } else {
            unplaced_other.push_back(std::move(pool[i]));
        }
    }
    if (!unplaced_ext.empty()) {
        qv::ui::ContextMenuItem sep{};
        sep.type = qv::ui::ContextMenuItemType::Separator;
        if (anchor_pos < out_items.size()) {
            const bool need_head_sep = (anchor_pos > 0u && out_items[anchor_pos - 1u].type != qv::ui::ContextMenuItemType::Separator);
            if (need_head_sep) unplaced_ext.insert(unplaced_ext.begin(), sep);
            unplaced_ext.push_back(sep);
            out_items.insert(out_items.begin() + static_cast<ptrdiff_t>(anchor_pos),
                             std::make_move_iterator(unplaced_ext.begin()),
                             std::make_move_iterator(unplaced_ext.end()));
        } else {
            if (!out_items.empty() && out_items.back().type != qv::ui::ContextMenuItemType::Separator) {
                out_items.push_back(sep);
            }
            for (auto& it : unplaced_ext) out_items.push_back(std::move(it));
        }
    }
    for (auto& it : unplaced_other) {
        out_items.push_back(std::move(it));
    }
}

} // namespace

void ViewerContextMenu::BuildMenuModel(const ViewerSession& session,
                                       const ViewerUiBridge& ui_bridge,
                                       std::vector<qv::ui::ContextMenuActionTile>& out_top,
                                       std::vector<qv::ui::ContextMenuItem>& out_items) {
    using namespace qv::ui;
    out_top.clear();
    out_items.clear();

    const Language lang = ui_bridge.ActiveLanguage();
    const auto* bus = session.cmd_bus_.get();
    const auto* cfg = ui_bridge.ActiveConfig() ? ui_bridge.ActiveConfig() : &session.services_.config_store.Config();
    const uint32_t mask = ViewerToolbarCommands::ComputeWhenMask(session);
    const auto* layout = cfg ? &cfg->context_menu_layout.items : nullptr;
    const uint8_t top_count = cfg ? std::min<uint8_t>(cfg->context_menu_layout.top_count, 4u) : 4u;

    auto hint_of = [&](std::string_view action_key, char buf[48]) noexcept -> std::string_view {
        if (!cfg) return {};
        const auto* rule = qv::core::FindHotkeyRuleByAction(cfg->hotkey_rules, action_key);
        if (!rule || rule->vk == 0u) return {};
        return qv::core::FormatHotkeyLabel(rule->vk, rule->modifiers, buf);
    };
    auto make_action = [&](std::string_view key, std::string_view icon, StringId sid,
                           std::string_view shortcut = {}, bool danger = false) {
        ContextMenuItem it{};
        it.type = ContextMenuItemType::Action;
        it.command_key = std::string(key);
        it.icon_id = std::string(icon);
        it.label = StrOf(lang, sid);
        it.shortcut = std::string(shortcut);
        it.enabled = IsCmdEnabled(bus, key, mask);
        it.danger = danger;
        return it;
    };
    auto make_check = [&](std::string_view key, std::string_view icon, StringId sid,
                          std::string_view shortcut = {}) {
        ContextMenuItem it = make_action(key, icon, sid, shortcut, false);
        it.type = ContextMenuItemType::Check;
        it.checked = QueryCmdBadge(bus, key, mask).checked;
        return it;
    };
    auto make_sep = []() {
        ContextMenuItem it{};
        it.type = ContextMenuItemType::Separator;
        return it;
    };
    auto make_sub = [&](std::string_view key, std::string_view icon, StringId sid,
                        std::vector<ContextMenuItem> ch) {
        ContextMenuItem it{};
        it.type = ContextMenuItemType::Submenu;
        it.command_key = std::string(key);
        it.icon_id = std::string(icon);
        it.label = StrOf(lang, sid);
        it.children = std::move(ch);
        return it;
    };

    char hb[48]{};
    // Canonical top-level action candidates
    ContextMenuItem act_open      = make_action("core.file.open",      "file.open",   StringId::Context_Open,     hint_of("core.file.open", hb));
    ContextMenuItem act_copy_path = make_action("core.file.copy_path", "file.copy",   StringId::Context_CopyPath, hint_of("core.file.copy_path", hb));
    ContextMenuItem act_edit      = make_action("core.file.edit",      "file.edit",   StringId::Context_Edit);
    ContextMenuItem act_delete    = make_action("core.file.delete",    "file.delete", StringId::Context_Delete,   hint_of("core.file.delete", hb), true);

    ContextMenuItem act_open_with   = make_action("core.file.open_with",        "file.open_with", StringId::Context_OpenWith);
    ContextMenuItem act_explorer    = make_action("core.file.show_in_explorer", "file.explorer",  StringId::Context_ShowInExplorer, hint_of("core.file.show_in_explorer", hb));
    ContextMenuItem act_open_folder = make_action("core.file.open_folder",      "file.folder",    StringId::Context_OpenFolder);

    ContextMenuItem sub_transform = make_sub("core.submenu.transform", "transform.rotate_right", StringId::Context_Transform, {
        make_action("transform.rotate_right", "transform.rotate_right", StringId::Context_RotateCW,  hint_of("core.transform.rotate_right", hb)),
        make_action("transform.rotate_left",  "transform.rotate_left",  StringId::Context_RotateCCW, hint_of("core.transform.rotate_left", hb)),
        make_sep(),
        make_check("transform.flip_h", "transform.flip_h", StringId::Context_FlipH, hint_of("core.transform.flip_h", hb)),
        make_check("transform.flip_v", "transform.flip_v", StringId::Context_FlipV, hint_of("core.transform.flip_v", hb)),
    });

    ContextMenuItem sub_view = make_sub("core.submenu.view", "view.eye", StringId::Context_View, {
        make_check("view.zoom_100", "view.zoom_100", StringId::Context_ActualSize, hint_of("core.view.zoom_100", hb)),
        make_action("view.fit",     "view.fit",      StringId::Context_FitWindow,  hint_of("core.view.fit", hb)),
        make_sep(),
        make_check("view.gallery",        "view.gallery", StringId::Context_HUDGallery,    hint_of("core.view.gallery", hb)),
        make_check("core.view.filmstrip", "view.gallery", StringId::Context_Filmstrip,     hint_of("core.view.filmstrip", hb)),
        make_check("core.view.info_lite", "view.info",    StringId::Context_LiteInfoPanel, hint_of("core.view.info_lite", hb)),
        make_check("core.view.info_full", "view.info",    StringId::Context_FullInfoPanel, hint_of("core.view.info_full", hb)),
        make_check("view.minimap",        "view.minimap", StringId::Context_Minimap,       hint_of("core.view.minimap", hb)),
        make_sep(),
        make_check("view.fullscreen",               "view.fullscreen", StringId::Context_Fullscreen,         hint_of("core.view.fullscreen", hb)),
        make_check("core.view.always_on_top",       "view.pin",        StringId::Context_AlwaysOnTop,        hint_of("core.view.always_on_top", hb)),
        make_check("core.view.overlay_transparent", "view.eye",        StringId::Context_TransparentOverlay, hint_of("core.view.overlay_transparent", hb)),
        make_check("core.view.debug_hud",           "anim.speed",      StringId::Context_DebugHud,           hint_of("core.view.debug_hud", hb)),
    });

    ContextMenuItem sub_theme = make_sub("core.submenu.theme_glass", "ui.theme", StringId::Context_ThemeAndGlass, {
        make_check("core.theme.system", "", StringId::Context_ThemeSystem),
        make_check("core.theme.dark",   "", StringId::Context_ThemeDark),
        make_check("core.theme.light",  "", StringId::Context_ThemeLight),
        make_sep(),
        make_check("core.menu.backdrop_acrylic",  "", StringId::Context_MenuBackdropAcrylic),
        make_check("core.menu.backdrop_mica",     "", StringId::Context_MenuBackdropMica),
        make_check("core.menu.backdrop_mica_alt", "", StringId::Context_MenuBackdropMicaAlt),
        make_sep(),
        make_check("core.glass.toggle",         "", StringId::Context_GlassToggle),
        make_check("core.glass.preset_crystal", "", StringId::Context_GlassCrystal),
        make_check("core.glass.preset_frosted", "", StringId::Context_GlassFrosted),
    });

    ContextMenuItem sub_sort = make_sub("core.submenu.sort", "ui.sort", StringId::Context_SortBy, {
        make_check("core.sort.name",       "", StringId::Settings_Option_SortName),
        make_check("core.sort.date",       "", StringId::Settings_Option_SortModified),
        make_check("core.sort.date_taken", "", StringId::Settings_Option_SortDateTaken),
        make_check("core.sort.size",       "", StringId::Settings_Option_SortSize),
        make_check("core.sort.type",       "", StringId::Settings_Option_SortType),
        make_sep(),
        make_check("core.sort.asc",  "", StringId::Context_SortAscending),
        make_check("core.sort.desc", "", StringId::Context_SortDescending),
    });

    ContextMenuItem sub_nav = make_sub("core.submenu.nav_order", "ui.nav_order", StringId::Context_NavOrder, {
        make_check("core.nav.loop", "", StringId::Context_NavLoop),
    });

    ContextMenuItem act_settings = make_action("core.sys.settings", "ui.settings", StringId::Context_Settings, hint_of("core.sys.settings", hb));
    ContextMenuItem act_exit     = make_action("core.sys.exit",     "ui.exit",     StringId::Context_Exit,     hint_of("core.sys.exit", hb));

    // Zero-bloat plugin socket: collect contributed menus strictly from ENABLED plugins, grouped & ordered.
    struct RankedMenuItem { int32_t order; ContextMenuItem item; };
    std::vector<RankedMenuItem> ext_top_r, ext_file_r, ext_transform_r, ext_tools_r;
    bool has_plugin_ocr_menu = false;
    if (const auto* host = session.services_.plugin_host.get()) {
        for (const auto& p : host->Plugins()) {
            if (p.incompatible_abi) continue;
            if (cfg) {
                if (const auto* pc = cfg->FindPluginConfig(p.id); pc && !pc->enabled) continue;
            }
            for (const auto& mi : p.menu_items) {
                const qv::core::ContributedCommand* cmd = nullptr;
                for (const auto& c : p.commands) if (c.id == mi.command_id) { cmd = &c; break; }
                if (!cmd) continue;
                if ((mask & cmd->required_mask) != cmd->required_mask) continue;
                if ((mask & cmd->forbidden_mask) != 0u) continue;
                if (bus && !IsCmdEnabled(bus, cmd->id, mask)) continue;
                if (cmd->id == "core.tools.ocr" || p.analyzer_kind == "ocr") has_plugin_ocr_menu = true;
                ContextMenuItem pit{};
                pit.type = ContextMenuItemType::Action;
                pit.command_key = cmd->id;
                pit.icon_id = cmd->icon_id;
                pit.label = !cmd->title_utf8.empty() ? cmd->title_utf8 : cmd->id;
                pit.shortcut = std::string(hint_of(cmd->id, hb));
                pit.enabled = true;
                if (mi.group == "top_bar")        ext_top_r.push_back({mi.order, std::move(pit)});
                else if (mi.group == "file")      ext_file_r.push_back({mi.order, std::move(pit)});
                else if (mi.group == "transform") ext_transform_r.push_back({mi.order, std::move(pit)});
                else                              ext_tools_r.push_back({mi.order, std::move(pit)});
            }
        }
    }
    auto sort_take = [](std::vector<RankedMenuItem>& src, std::vector<ContextMenuItem>& dst) {
        std::sort(src.begin(), src.end(), [](const auto& a, const auto& b) { return a.order < b.order; });
        for (auto& r : src) dst.push_back(std::move(r.item));
    };
    std::vector<ContextMenuItem> ext_top_items, ext_file_items, ext_items;
    sort_take(ext_top_r, ext_top_items);
    sort_take(ext_file_r, ext_file_items);
    sort_take(ext_transform_r, sub_transform.children);
    // Keep built-in OCR ONLY as 0-plugin fallback when no enabled OCR plugin contributes a menu item.
    if (!has_plugin_ocr_menu && bus) {
        const auto id = bus->ResolveId("core.tools.ocr");
        if (id != qv::core::kInvalidCommandId && bus->IsEnabled(id, mask)) {
            ContextMenuItem tit{};
            tit.type = ContextMenuItemType::Action;
            tit.command_key = "core.tools.ocr";
            tit.icon_id = "tool.ocr";
            tit.label = StrOf(lang, StringId::Context_OcrText);
            tit.shortcut = std::string(hint_of("core.tools.ocr", hb));
            tit.enabled = true;
            ext_items.push_back(std::move(tit));
        }
    }
    sort_take(ext_tools_r, ext_items);

    if (layout && !layout->order.empty()) {
        std::vector<ContextMenuItem> pool;
        pool.reserve(16u + ext_top_items.size() + ext_file_items.size() + ext_items.size());
        for (auto& pit : ext_top_items) pool.push_back(std::move(pit));
        pool.push_back(std::move(act_open));
        pool.push_back(std::move(act_copy_path));
        pool.push_back(std::move(act_edit));
        pool.push_back(std::move(act_delete));
        pool.push_back(std::move(act_open_with));
        pool.push_back(std::move(act_explorer));
        pool.push_back(std::move(act_open_folder));
        for (auto& pit : ext_file_items) pool.push_back(std::move(pit));
        pool.push_back(std::move(sub_transform));
        pool.push_back(std::move(sub_view));
        pool.push_back(std::move(sub_theme));
        pool.push_back(std::move(sub_sort));
        pool.push_back(std::move(sub_nav));
        for (auto& pit : ext_items) pool.push_back(std::move(pit));
        pool.push_back(std::move(act_settings));
        pool.push_back(std::move(act_exit));
        ApplyCustomContextMenuLayout(pool, *layout, top_count, out_top, out_items);
    } else {
        // Default v6 layout with explicit group separators
        const ContextMenuItem top_defaults[4] = {
            std::move(act_open), std::move(act_copy_path), std::move(act_edit), std::move(act_delete)
        };
        for (uint8_t i = 0u; i < 4u && out_top.size() < top_count; ++i) {
            if (!IsKeyHidden(layout, top_defaults[i].command_key)) {
                out_top.push_back(ItemToTopTile(top_defaults[i]));
            }
        }
        for (auto& pit : ext_top_items) {
            if (out_top.size() < top_count) out_top.push_back(ItemToTopTile(pit));
            else out_items.push_back(std::move(pit));
        }
        out_items.push_back(std::move(act_open_with));
        out_items.push_back(std::move(act_explorer));
        out_items.push_back(std::move(act_open_folder));
        for (auto& pit : ext_file_items) out_items.push_back(std::move(pit));
        out_items.push_back(make_sep());
        out_items.push_back(std::move(sub_transform));
        out_items.push_back(std::move(sub_view));
        out_items.push_back(std::move(sub_theme));
        out_items.push_back(make_sep());
        out_items.push_back(std::move(sub_sort));
        out_items.push_back(std::move(sub_nav));
        if (!ext_items.empty()) {
            out_items.push_back(make_sep());
            for (auto& pit : ext_items) out_items.push_back(std::move(pit));
        }
        out_items.push_back(make_sep());
        out_items.push_back(std::move(act_settings));
        out_items.push_back(std::move(act_exit));
        if (layout) {
            std::erase_if(out_items, [&](const ContextMenuItem& it) {
                return !it.command_key.empty() && IsKeyHidden(layout, it.command_key);
            });
        }
    }

    SanitizeContextMenuItems(out_items);
}

} // namespace qv::app
