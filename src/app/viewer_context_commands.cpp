#include "viewer_context_menu.h"
#include "viewer_gallery_bridge.h"
#include "viewer_session.h"
#include "viewer_toolbar_commands.h"
#include "viewer_ui_bridge.h"
#include "qv_pal/platform.h"
#include <string>

namespace qv::app {

void ViewerContextMenu::ApplySortConfig(ViewerSession& s, qv::core::SortOrder order, bool descending) noexcept {
    s.services_.config_store.Mutate(qv::core::kDomGeneral | qv::core::kDomGallery,
                                    [&](qv::core::AppConfig& c) {
                                        c.sort_mode = static_cast<uint32_t>(order);
                                        c.sort_ascending = !descending;
                                    });
    if (s.navigator_) {
        qv::core::NavigatorConfig nc = s.navigator_->GetConfig();
        nc.sort_order = order;
        nc.descending = descending;
        s.navigator_->SetConfig(nc);
    }
    s.RenderCanvasGpu(false);
}

void ViewerContextMenu::ApplyThemeMode(ViewerSession& s, ViewerUiBridge& ui, uint32_t mode) noexcept {
    s.services_.config_store.Mutate(qv::core::kDomTheme, [&](qv::core::AppConfig& c) {
        c.theme_mode = mode;
    });
    ui.RefreshSystemTheme();
    s.RenderCanvasGpu(false);
}

void ViewerContextMenu::ApplyGlassPreset(ViewerSession& s, ViewerUiBridge& ui, int32_t preset) noexcept {
    s.services_.config_store.Mutate(qv::core::kDomGlass, [&](qv::core::AppConfig& c) {
        c.glass_preset = preset;
        c.glass_enabled = true;
    });
    ui.RefreshSystemTheme();
    s.RenderCanvasGpu(false);
}

void ViewerContextMenu::ApplyMenuBackdropStyle(ViewerSession& s, ViewerUiBridge& ui, int32_t style) noexcept {
    s.services_.config_store.Mutate(qv::core::kDomTheme, [&](qv::core::AppConfig& c) {
        c.menu_backdrop_style = style;
    });
    ui.RefreshSystemTheme();
    s.RenderCanvasGpu(false);
}

void ViewerContextMenu::RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge) {
    if (!session.cmd_bus_) return;
    ToolbarCmdBindCtx* bctx = &ui_bridge.ToolbarCmdCtx();
    bctx->session = &session;
    bctx->ui = &ui_bridge;
    auto& bus = *session.cmd_bus_;

    auto reg = [&](std::string_view key, std::string_view icon,
                   qv::core::CommandGroup grp, uint32_t req_mask, uint32_t forbid_mask,
                   qv::core::CommandInvokeFn fn,
                   qv::core::CommandBadgeFn badge_fn = nullptr) {
        qv::core::CommandDesc d{};
        d.id = 0u;
        d.key = key;
        d.icon_id = icon;
        d.group = grp;
        d.required_mask = req_mask;
        d.forbidden_mask = forbid_mask;
        d.invoke = fn;
        d.query_badge = badge_fn;
        d.user_ctx = bctx;
        (void)bus.RegisterCommand(d);
    };

    reg("core.file.open", "file.open", qv::core::CommandGroup::File,
        qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session || !b->session->window_) return false;
            const auto lang = b->ui ? b->ui->ActiveLanguage() : qv::ui::Language::EnUs;
            const std::string_view cat_labels[6] = {
                qv::ui::GetString(lang, qv::ui::StringId::Settings_Label_FileAssocCatStandard),
                qv::ui::GetString(lang, qv::ui::StringId::Settings_Label_FileAssocCatModern),
                qv::ui::GetString(lang, qv::ui::StringId::Settings_Label_FileAssocCatPro),
                qv::ui::GetString(lang, qv::ui::StringId::Settings_Label_FileAssocCatRaw),
                qv::ui::GetString(lang, qv::ui::StringId::Settings_Label_FileAssocCatExtRaw),
                qv::ui::GetString(lang, qv::ui::StringId::Settings_Label_FileAssocCatArchive),
            };
            std::vector<qv::core::OpenFilterGroup> groups;
            b->session->services_.format_registry.BuildOpenDialogFilterGroups(
                cat_labels, qv::ui::GetString(lang, qv::ui::StringId::Dialog_Filter_AllSupported), groups);
            std::string path_utf8;
            if (!qv::pal::ShowOpenImageFileDialogUtf8(
                    b->session->window_->NativeHandle(), path_utf8, groups,
                    qv::ui::GetString(lang, qv::ui::StringId::Dialog_Filter_AllFiles))) {
                return false;
            }
            b->session->OpenPathInSession(path_utf8, true);
            return true;
        });

    reg("core.file.copy_path", "file.copy", qv::core::CommandGroup::File,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            const auto* item = (b->session && b->session->navigator_) ? b->session->navigator_->CurrentItem() : nullptr;
            if (!item || item->full_path_utf8.empty()) return false;
            if (!ViewerGalleryBridge::CopyUtf8ToClipboard(item->full_path_utf8)) return false;
            b->ui->ShowTransientOsd(qv::ui::GetString(b->ui->ActiveLanguage(), qv::ui::StringId::OSD_FilePathCopied),
                                    qv::pal::SteadyClockMs());
            return true;
        });

    reg("core.file.show_in_explorer", "file.folder", qv::core::CommandGroup::File,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            const auto* item = (b->session && b->session->navigator_) ? b->session->navigator_->CurrentItem() : nullptr;
            return item && qv::pal::ShowFileInExplorerUtf8(item->full_path_utf8);
        });

    reg("core.file.edit", "file.edit", qv::core::CommandGroup::File,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            const auto* item = (b->session && b->session->navigator_) ? b->session->navigator_->CurrentItem() : nullptr;
            return item && qv::pal::EditFileInDefaultAppUtf8(item->full_path_utf8);
        });

    reg("core.file.open_with", "file.open_with", qv::core::CommandGroup::File,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            const auto* item = (b->session && b->session->navigator_) ? b->session->navigator_->CurrentItem() : nullptr;
            void* hwnd = (b->session && b->session->window_) ? b->session->window_->NativeHandle() : nullptr;
            return item && qv::pal::ShowOpenWithDialogUtf8(hwnd, item->full_path_utf8);
        });

    reg("core.file.open_folder", "file.folder", qv::core::CommandGroup::File,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            const auto* item = (b->session && b->session->navigator_) ? b->session->navigator_->CurrentItem() : nullptr;
            return item && qv::pal::OpenParentFolderUtf8(item->full_path_utf8);
        });

    reg("core.file.delete", "file.delete", qv::core::CommandGroup::File,
        qv::core::WHEN_HAS_IMAGE, qv::core::WHEN_IS_READONLY,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session || !b->session->window_ || !b->session->navigator_) return false;
            const auto* item = b->session->navigator_->CurrentItem();
            if (!item || item->full_path_utf8.empty()) return false;
            const std::string target_path = item->full_path_utf8;
            if (!qv::pal::MoveFileToRecycleBinUtf8(b->session->window_->NativeHandle(), target_path)) {
                return false;
            }
            const int64_t prev_idx = b->session->navigator_->CurrentIndex();
            (void)b->session->navigator_->HydrateDirectory();
            const size_t n = b->session->navigator_->Count();
            if (n == 0u) {
                b->session->ResetCanvasForEmptyFolder();
                return true;
            }
            const size_t next_idx = static_cast<size_t>(std::min<int64_t>(std::max<int64_t>(0, prev_idx), static_cast<int64_t>(n) - 1));
            return b->session->JumpToIndexAndDecode(next_idx);
        });

    reg("core.view.always_on_top", "view.pin", qv::core::CommandGroup::View,
        qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session || !b->session->window_) return false;
            const bool next = !b->session->window_->IsAlwaysOnTop();
            b->session->window_->SetAlwaysOnTop(next);
            b->session->services_.config_store.Mutate(qv::core::kDomView, [&](qv::core::AppConfig& cfg) {
                cfg.always_on_top = next;
            });
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->session && b->session->window_ && b->session->window_->IsAlwaysOnTop()};
        });

    reg("core.view.filmstrip", "view.gallery", qv::core::CommandGroup::View,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session || !b->ui) return false;
            const uint64_t now_ms = qv::pal::SteadyClockMs();
            if (b->session->navigator_ && b->session->navigator_->IsSeedOnly()) {
                (void)b->session->navigator_->HydrateDirectory();
            }
            auto& gal = b->ui->Root().Gallery();
            const bool was_open = gal.IsVisible();
            const int32_t idx = b->session->navigator_ ? static_cast<int32_t>(b->session->navigator_->CurrentIndex()) : 0;
            gal.ToggleFilmstrip(idx, now_ms);
            if (was_open && !gal.IsVisible()) {
                b->ui->Root().NotifyOverlayClosed(now_ms, b->session->input_arbiter_.get());
                if (auto* cfg = b->ui->ActiveConfig(); cfg && cfg->show_filmstrip) {
                    b->session->services_.config_store.Mutate(qv::core::kDomGallery, [](qv::core::AppConfig& cc) {
                        cc.show_filmstrip = false;
                    });
                }
            }
            if (auto* gb = b->ui->GalleryBridge()) {
                gb->SyncGalleryVisibilityCache(*b->session, *b->ui);
                gb->SyncPinnedFilmstripCanvasShift(*b->session, *b->ui);
            }
            b->ui->RequestUiAnimTick();
            ViewerToolbarCommands::RedrawAfterViewMutate(*b->session);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui && b->ui->Root().Gallery().IsFilmstrip()};
        });

    reg("core.view.info_lite", "view.info", qv::core::CommandGroup::View,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session || !b->ui) return false;
            auto& info = b->ui->Root().Info();
            const bool was_open = info.IsOpen();
            info.ToggleCompact();
            if (was_open && !info.IsOpen()) {
                b->ui->Root().NotifyOverlayClosed(qv::pal::SteadyClockMs(), b->session->input_arbiter_.get());
            }
            ViewerToolbarCommands::RedrawAfterViewMutate(*b->session);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui && b->ui->Root().Info().Mode() == qv::ui::InfoPanelMode::Compact};
        });

    reg("core.view.info_full", "view.info", qv::core::CommandGroup::View,
        qv::core::WHEN_HAS_IMAGE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session || !b->ui) return false;
            auto& info = b->ui->Root().Info();
            const bool was_open = info.IsOpen();
            info.ToggleFull();
            if (was_open && !info.IsOpen()) {
                b->ui->Root().NotifyOverlayClosed(qv::pal::SteadyClockMs(), b->session->input_arbiter_.get());
            }
            ViewerToolbarCommands::RedrawAfterViewMutate(*b->session);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui && b->ui->Root().Info().Mode() == qv::ui::InfoPanelMode::Full};
        });

    reg("core.view.overlay_transparent", "view.fit", qv::core::CommandGroup::View,
        qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session || !b->session->window_) return false;
            b->session->overlay_transparent_ = !b->session->overlay_transparent_;
            (void)b->session->window_->SetBackdropStyle(b->session->overlay_transparent_
                                                            ? qv::pal::BackdropStyle::TransparentOverlay
                                                            : qv::pal::BackdropStyle::Opaque);
            if (b->session->services_.rhi) {
                b->session->services_.rhi->SetTransparentBackdrop(
                    b->session->window_->NativeHandle(), b->session->overlay_transparent_);
            }
            b->session->RenderCanvasGpu(false);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->session && b->session->overlay_transparent_};
        });

    reg("core.view.debug_hud", "anim.speed", qv::core::CommandGroup::View,
        qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            b->ui->Root().Hud().ToggleVisible();
            b->session->RenderCanvasGpu(false);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui && b->ui->IsHudVisible()};
        });

    reg("core.theme.system", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyThemeMode(*b->session, *b->ui, 0u); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().theme_mode == 0u}; });
    reg("core.theme.dark", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyThemeMode(*b->session, *b->ui, 1u); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().theme_mode == 1u}; });
    reg("core.theme.light", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyThemeMode(*b->session, *b->ui, 2u); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().theme_mode == 2u}; });

    reg("core.glass.toggle", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            b->session->services_.config_store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& cfg) { cfg.glass_enabled = !cfg.glass_enabled; });
            b->ui->RefreshSystemTheme();
            b->session->RenderCanvasGpu(false);
            return true;
        },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().glass_enabled}; });
    reg("core.glass.preset_crystal", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyGlassPreset(*b->session, *b->ui, 0); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().glass_preset == 0}; });
    reg("core.glass.preset_frosted", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyGlassPreset(*b->session, *b->ui, 1); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().glass_preset == 1}; });

    reg("core.menu.backdrop_acrylic", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyMenuBackdropStyle(*b->session, *b->ui, 0); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().menu_backdrop_style == 0}; });
    reg("core.menu.backdrop_mica", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyMenuBackdropStyle(*b->session, *b->ui, 1); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().menu_backdrop_style == 1}; });
    reg("core.menu.backdrop_mica_alt", "", qv::core::CommandGroup::System, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplyMenuBackdropStyle(*b->session, *b->ui, 2); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().menu_backdrop_style == 2}; });

    reg("core.sort.name", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplySortConfig(*b->session, qv::core::SortOrder::NaturalName, !b->session->services_.config_store.Config().sort_ascending); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().sort_mode == static_cast<uint32_t>(qv::core::SortOrder::NaturalName)}; });
    reg("core.sort.date", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplySortConfig(*b->session, qv::core::SortOrder::ModifiedTime, !b->session->services_.config_store.Config().sort_ascending); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().sort_mode == static_cast<uint32_t>(qv::core::SortOrder::ModifiedTime)}; });
    reg("core.sort.date_taken", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplySortConfig(*b->session, qv::core::SortOrder::ExifDateTaken, !b->session->services_.config_store.Config().sort_ascending); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().sort_mode == static_cast<uint32_t>(qv::core::SortOrder::ExifDateTaken)}; });
    reg("core.sort.size", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplySortConfig(*b->session, qv::core::SortOrder::FileSize, !b->session->services_.config_store.Config().sort_ascending); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().sort_mode == static_cast<uint32_t>(qv::core::SortOrder::FileSize)}; });
    reg("core.sort.type", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplySortConfig(*b->session, qv::core::SortOrder::FileType, !b->session->services_.config_store.Config().sort_ascending); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().sort_mode == static_cast<uint32_t>(qv::core::SortOrder::FileType)}; });
    reg("core.sort.asc", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplySortConfig(*b->session, static_cast<qv::core::SortOrder>(b->session->services_.config_store.Config().sort_mode), false); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, b->session->services_.config_store.Config().sort_ascending}; });
    reg("core.sort.desc", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); ApplySortConfig(*b->session, static_cast<qv::core::SortOrder>(b->session->services_.config_store.Config().sort_mode), true); return true; },
        [](void* c, uint32_t) { auto* b = static_cast<ToolbarCmdBindCtx*>(c); return qv::core::CommandBadge{0u, false, !b->session->services_.config_store.Config().sort_ascending}; });

    reg("core.nav.loop", "", qv::core::CommandGroup::Navigate, qv::core::WHEN_NONE, 0u,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            if (!b->session) return false;
            bool next_loop = true;
            b->session->services_.config_store.Mutate(qv::core::kDomGeneral, [&](qv::core::AppConfig& cfg) {
                cfg.nav_loop = !cfg.nav_loop;
                next_loop = cfg.nav_loop;
            });
            if (b->session->navigator_) {
                qv::core::NavigatorConfig nc = b->session->navigator_->GetConfig();
                nc.loop_navigation = next_loop;
                b->session->navigator_->SetConfig(nc);
            }
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<ToolbarCmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->session && b->session->services_.config_store.Config().nav_loop};
        });

    if (!bus.FindByKey("core.sys.exit")) {
        reg("core.sys.exit", "ui.exit", qv::core::CommandGroup::System,
            qv::core::WHEN_NONE, 0u,
            [](void* c, const qv::core::CommandContext&) {
                auto* b = static_cast<ToolbarCmdBindCtx*>(c);
                if (b->session && b->session->window_) { b->session->window_->Close(); return true; }
                return false;
            });
    }
}

} // namespace qv::app
