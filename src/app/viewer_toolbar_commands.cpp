#include "viewer_toolbar_commands.h"
#include "qv_core/supported_extensions.h"
#include "viewer_gallery_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_plugin_bridge.h"
#include "viewer_session.h"
#include "viewer_titan_bridge.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::app {

namespace {

using CmdBindCtx = ToolbarCmdBindCtx;

bool ComputeBookReadTargetScale(uint32_t lw, uint32_t lh,
                                const qv::core::TransformState& tf,
                                uint32_t client_w, uint32_t client_h,
                                float& out_fit, float& out_target,
                                qv::core::SizeU& out_vd) noexcept {
    if (lw == 0u || lh == 0u) return false;
    out_vd = qv::core::ComputeVisualDimensions(lw, lh, tf);
    const float cw = static_cast<float>(client_w);
    const float ch = static_cast<float>(client_h);
    out_fit = qv::core::ComputeFitScale(
        static_cast<float>(out_vd.width), static_cast<float>(out_vd.height), cw, ch);
    const float width_s = (out_vd.width > 0u && cw > 0.0f) ? (cw / static_cast<float>(out_vd.width)) : out_fit;
    out_target = (width_s > out_fit * 1.02f) ? width_s : std::max(1.0f, out_fit * 1.25f);
    return true;
}

} // namespace

void ViewerToolbarCommands::RedrawAfterViewMutate(ViewerSession& s) noexcept {
    s.svg_roi_valid_ = false;
    s.RenderCanvasGpu(false);
    if (s.titan_bridge_ && s.titan_bridge_->IsActive() && s.window_) {
        s.window_->SetTimerMs(ViewerSession::kTimerTitanDebounce, ViewerTitanBridge::kTitanDebounceMs);
    }
    if (s.media_bridge_ && s.media_bridge_->IsWebViewSvgActive() && s.window_) {
        s.window_->SetTimerMs(ViewerSession::kTimerSvgRoi, 50u);
    }
    if (s.ui_bridge_ && s.ui_bridge_->PluginBridge()) {
        s.ui_bridge_->PluginBridge()->BookMode().ScheduleVectorRoiIfNeeded(s);
        s.ui_bridge_->PluginBridge()->SrBridge().OnZoomChanged(s, *s.ui_bridge_);
    }
}

void ViewerToolbarCommands::ShowZoomOsd(const ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) {
    char buf[64]{};
    const int pct = std::max(1, static_cast<int>(std::lround(session.view_.scale * 100.0f)));
    const auto pfx = qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::OSD_ZoomPrefix);
    std::snprintf(buf, sizeof(buf), "%.*s %d%%", static_cast<int>(pfx.size()), pfx.data(), pct);
    ui_bridge.ShowTransientOsd(buf, now_ms);
}

void ViewerToolbarCommands::RegisterAll(ViewerSession& session, ViewerUiBridge& ui_bridge) {
    if (!session.cmd_bus_) return;
    CmdBindCtx* bctx = &ui_bridge.ToolbarCmdCtx();
    bctx->session = &session;
    bctx->ui = &ui_bridge;
    auto& bus = *session.cmd_bus_;

    auto reg = [&](uint32_t id, std::string_view key, std::string_view icon,
                   qv::core::CommandGroup grp, uint32_t req_mask,
                   qv::core::CommandInvokeFn fn,
                   qv::core::CommandBadgeFn badge_fn = nullptr) {
        qv::core::CommandDesc d{};
        d.id = id;
        d.key = key;
        d.icon_id = icon;
        d.group = grp;
        d.required_mask = req_mask;
        d.invoke = fn;
        d.query_badge = badge_fn;
        d.user_ctx = bctx;
        (void)bus.RegisterCommand(d);
    };

    reg(2101u, "transform.rotate_left", "transform.rotate_left",
        qv::core::CommandGroup::Transform, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            qv::core::ApplyVisualRotateCW(b->session->view_.transform, -1);
            RedrawAfterViewMutate(*b->session);
            const auto lbl = qv::ui::GetString(b->ui->ActiveLanguage(), qv::ui::StringId::Toolbar_Tooltip_RotateL);
            char msg[64]{};
            std::snprintf(msg, sizeof(msg), "%.*s (%u\xC2\xB0)", static_cast<int>(lbl.size()), lbl.data(),
                          static_cast<unsigned>(b->session->view_.transform.user_rot_steps * 90u));
            b->ui->ShowTransientOsd(msg, qv::pal::SteadyClockMs());
            return true;
        });

    reg(2102u, "transform.rotate_right", "transform.rotate_right",
        qv::core::CommandGroup::Transform, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            qv::core::ApplyVisualRotateCW(b->session->view_.transform, +1);
            RedrawAfterViewMutate(*b->session);
            const auto lbl = qv::ui::GetString(b->ui->ActiveLanguage(), qv::ui::StringId::Toolbar_Tooltip_RotateR);
            char msg[64]{};
            std::snprintf(msg, sizeof(msg), "%.*s (%u\xC2\xB0)", static_cast<int>(lbl.size()), lbl.data(),
                          static_cast<unsigned>(b->session->view_.transform.user_rot_steps * 90u));
            b->ui->ShowTransientOsd(msg, qv::pal::SteadyClockMs());
            return true;
        });

    reg(2103u, "transform.flip_h", "transform.flip_h",
        qv::core::CommandGroup::Transform, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            qv::core::ApplyVisualFlipH(b->session->view_.transform);
            RedrawAfterViewMutate(*b->session);
            const auto lbl = qv::ui::GetString(b->ui->ActiveLanguage(), qv::ui::StringId::Toolbar_Tooltip_FlipH);
            b->ui->ShowTransientOsd(lbl, qv::pal::SteadyClockMs());
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->session->view_.transform.user_flip_h};
        });

    reg(2104u, "view.zoom_100", "view.zoom_100",
        qv::core::CommandGroup::View, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            if (b->session->img_logical_w_ == 0) return false;
            b->session->view_.scale = 1.0f;
            b->session->view_.pan_x = 0.0f;
            b->session->view_.pan_y = 0.0f;
            RedrawAfterViewMutate(*b->session);
            ShowZoomOsd(*b->session, *b->ui, qv::pal::SteadyClockMs());
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            const bool is_100 = std::fabs(b->session->view_.scale - 1.0f) < 0.01f;
            return qv::core::CommandBadge{0u, false, is_100};
        });

    reg(2105u, "view.fit", "view.fit",
        qv::core::CommandGroup::View, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            if (b->session->img_logical_w_ == 0) return false;
            const auto vd = qv::core::ComputeVisualDimensions(
                b->session->img_logical_w_, b->session->img_logical_h_, b->session->view_.transform);
            b->session->view_.scale = qv::core::ComputeFitScale(
                static_cast<float>(vd.width), static_cast<float>(vd.height),
                static_cast<float>(b->session->client_w_), static_cast<float>(b->session->client_h_));
            b->session->view_.pan_x = 0.0f;
            b->session->view_.pan_y = 0.0f;
            RedrawAfterViewMutate(*b->session);
            ShowZoomOsd(*b->session, *b->ui, qv::pal::SteadyClockMs());
            return true;
        });

    reg(2106u, "view.gallery", "view.gallery",
        qv::core::CommandGroup::View, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            if (auto* gb = b->ui->GalleryBridge()) gb->ToggleGalleryCommand(*b->session, *b->ui);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui->Root().Gallery().IsVisible()};
        });

    reg(2107u, "view.info", "view.info",
        qv::core::CommandGroup::View, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            if (auto* gb = b->ui->GalleryBridge()) gb->ToggleInfoCommand(*b->session, *b->ui);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui->Root().Info().IsOpen()};
        });

    reg(2108u, "view.minimap", "view.minimap",
        qv::core::CommandGroup::View, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            if (auto* gb = b->ui->GalleryBridge()) gb->ToggleMinimapCommand(*b->session, *b->ui);
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui->Root().Minimap().LastVisible()};
        });

    reg(2109u, "toolbar.pin", "view.pin",
        qv::core::CommandGroup::System, qv::core::WHEN_NONE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            b->ui->ToggleToolbarPinned();
            const auto sid = b->ui->IsToolbarPinned() ? qv::ui::StringId::Toolbar_Tooltip_Pin
                                                      : qv::ui::StringId::Toolbar_Tooltip_Unpin;
            b->ui->ShowTransientOsd(qv::ui::GetString(b->ui->ActiveLanguage(), sid), qv::pal::SteadyClockMs());
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->ui->IsToolbarPinned()};
        });

    reg(2110u, "anim.toggle_play", "anim.pause",
        qv::core::CommandGroup::Playback, qv::core::WHEN_IS_ANIMATED,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            const bool playing = b->ui->ToggleAnimPlaying();
            const auto sid = playing ? qv::ui::StringId::OSD_AnimPlaying : qv::ui::StringId::OSD_AnimPaused;
            b->ui->ShowTransientOsd(qv::ui::GetString(b->ui->ActiveLanguage(), sid), qv::pal::SteadyClockMs());
            return true;
        });

    reg(2111u, "anim.step_prev", "anim.step_prev",
        qv::core::CommandGroup::Playback, qv::core::WHEN_IS_ANIMATED,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            b->ui->ShowTransientOsd(qv::ui::GetString(b->ui->ActiveLanguage(), qv::ui::StringId::Toolbar_Tooltip_AnimPrev),
                                    qv::pal::SteadyClockMs());
            return true;
        });

    reg(2112u, "anim.step_next", "anim.step_next",
        qv::core::CommandGroup::Playback, qv::core::WHEN_IS_ANIMATED,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            b->ui->ShowTransientOsd(qv::ui::GetString(b->ui->ActiveLanguage(), qv::ui::StringId::Toolbar_Tooltip_AnimNext),
                                    qv::pal::SteadyClockMs());
            return true;
        });

    reg(2113u, "anim.speed_toggle", "anim.speed",
        qv::core::CommandGroup::Playback, qv::core::WHEN_IS_ANIMATED,
        [](void*, const qv::core::CommandContext&) {
            return true;
        });

    reg(2114u, "core.view.lock_window", "view.lock_window",
        qv::core::CommandGroup::View, qv::core::WHEN_NONE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            b->session->window_locked_ = !b->session->window_locked_;
            const bool locked = b->session->window_locked_;
            b->session->services_.config_store.Mutate(qv::core::kDomView, [locked](qv::core::AppConfig& cfg) {
                cfg.auto_fit_window = !locked;
            });
            const auto sid = locked ? qv::ui::StringId::Toolbar_Tooltip_Lock
                                    : qv::ui::StringId::Toolbar_Tooltip_Unlock;
            b->ui->ShowTransientOsd(qv::ui::GetString(b->ui->ActiveLanguage(), sid), qv::pal::SteadyClockMs());
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            return qv::core::CommandBadge{0u, false, b->session->window_locked_};
        });

    reg(2115u, "core.view.book_mode", "view.book_mode",
        qv::core::CommandGroup::View, qv::core::WHEN_IS_MULTIPAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            auto& s = *b->session;
            float fit_s = 1.0f, target_s = 1.0f;
            qv::core::SizeU vd{};
            if (!ComputeBookReadTargetScale(s.img_logical_w_, s.img_logical_h_, s.view_.transform,
                                            s.client_w_, s.client_h_, fit_s, target_s, vd)) return false;
            const float cw = static_cast<float>(s.client_w_);
            const float ch = static_cast<float>(s.client_h_);
            const bool at_read = (std::fabs(s.view_.scale - target_s) <= target_s * 0.05f);
            if (at_read) {
                s.view_.scale = fit_s;
                s.view_.pan_x = 0.0f;
                s.view_.pan_y = 0.0f;
            } else {
                s.view_.scale = target_s;
                s.view_.pan_x = 0.0f;
                const float sh = static_cast<float>(vd.height) * target_s;
                s.view_.pan_y = (sh > ch) ? ((sh - ch) * 0.5f) : 0.0f;
                const auto cp = qv::core::ClampPan(
                    static_cast<float>(vd.width), static_cast<float>(vd.height),
                    s.view_.scale, cw, ch, s.view_.pan_x, s.view_.pan_y, false);
                s.view_.pan_x = cp.x;
                s.view_.pan_y = cp.y;
            }
            RedrawAfterViewMutate(s);
            ShowZoomOsd(s, *b->ui, qv::pal::SteadyClockMs());
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            float fit_s = 1.0f, target_s = 1.0f;
            qv::core::SizeU vd{};
            const auto& s = *b->session;
            if (!ComputeBookReadTargetScale(s.img_logical_w_, s.img_logical_h_, s.view_.transform,
                                            s.client_w_, s.client_h_, fit_s, target_s, vd)) return qv::core::CommandBadge{};
            const bool at_read = (std::fabs(b->session->view_.scale - target_s) <= target_s * 0.05f);
            return qv::core::CommandBadge{0u, false, at_read};
        });

    reg(2116u, "core.image.raw_toggle", "image.raw_toggle",
        qv::core::CommandGroup::View, qv::core::WHEN_HAS_RAW_OR_PAIR,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            auto& s = *b->session;
            bool full_raw = false;
            s.services_.config_store.Mutate(qv::core::kDomImage, [&](qv::core::AppConfig& cfg) {
                cfg.force_raw_decode = !cfg.force_raw_decode;
                full_raw = cfg.force_raw_decode;
            });
            if (s.navigator_) {
                if (const auto* cur = s.navigator_->CurrentItem()) {
                    uint64_t h = 14695981039346656037ull;
                    for (unsigned char ch : cur->full_path_utf8) {
                        h ^= (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch + 32) : ch;
                        h *= 1099511628211ull;
                    }
                    if (s.frame_cache_) (void)s.frame_cache_->Remove(h);
                    s.SubmitActiveDecode(
                        s.navigator_->CurrentIndex(), cur->full_path_utf8,
                        s.services_.rhi && s.window_ &&
                            s.services_.rhi->IsTakeoverCommitted(s.window_->NativeHandle()));
                }
            }
            const auto sid = full_raw ? qv::ui::StringId::Toolbar_Tooltip_RawFull
                                      : qv::ui::StringId::Toolbar_Tooltip_RawPreview;
            b->ui->ShowTransientOsd(qv::ui::GetString(b->ui->ActiveLanguage(), sid), qv::pal::SteadyClockMs());
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            return qv::core::CommandBadge{
                0u, false, b->session->services_.config_store.Config().force_raw_decode};
        });

    reg(2117u, "core.image.gamut_warning", "ui.warning",
        qv::core::CommandGroup::View, qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            auto& s = *b->session;
            bool enabled = false;
            s.services_.config_store.Mutate(qv::core::kDomImage, [&](qv::core::AppConfig& cfg) {
                cfg.gamut_warning_mode = (cfg.gamut_warning_mode == 0) ? 2 : 0;
                enabled = (cfg.gamut_warning_mode != 0);
            });
            s.RenderCanvasGpu(false);
            b->ui->ShowTransientOsd(
                qv::ui::GetString(b->ui->ActiveLanguage(), qv::ui::StringId::Toolbar_Tooltip_GamutWarning),
                qv::pal::SteadyClockMs());
            (void)enabled;
            return true;
        },
        [](void* c, uint32_t) {
            auto* b = static_cast<CmdBindCtx*>(c);
            const bool on = (b->session->services_.config_store.Config().gamut_warning_mode != 0);
            return qv::core::CommandBadge{0u, on, on};
        });
}

uint32_t ViewerToolbarCommands::ComputeWhenMask(const ViewerSession& session) noexcept {
    uint32_t mask = qv::core::WHEN_NONE;
    if (session.img_logical_w_ > 0u && session.img_logical_h_ > 0u) {
        mask |= qv::core::WHEN_HAS_IMAGE;
    }
    if (session.navigator_) {
        if (const auto* cur = session.navigator_->CurrentItem()) {
            if (qv::core::IsRawExtension(qv::core::ExtractExtensionUtf8(cur->full_path_utf8))) {
                mask |= qv::core::WHEN_HAS_RAW_OR_PAIR;
            }
        }
    }
    if (session.media_bridge_ && session.media_bridge_->IsAnimationActive()) {
        mask |= qv::core::WHEN_IS_ANIMATED;
    }
    if (session.color_bridge_ && session.color_bridge_->IsHdrOutputActive()) {
        mask |= qv::core::WHEN_IS_HDR_ACTIVE;
    }
    if (session.ui_bridge_ && session.ui_bridge_->PluginBridge()) {
        if (session.ui_bridge_->PluginBridge()->BookMode().IsMultiPage()) {
            mask |= qv::core::WHEN_IS_BOOK_MODE | qv::core::WHEN_IS_MULTIPAGE;
        }
        if (session.ui_bridge_->PluginBridge()->SrBridge().IsCompareActive()) {
            mask |= qv::core::WHEN_IS_COMPARE_MODE;
        }
    }
    if (session.ui_bridge_ && session.ui_bridge_->Root().Overlay().IsOcrExplicitMode()) {
        mask |= qv::core::WHEN_IS_OCR_MODE;
    }
    return mask;
}

qv::ui::ToolbarRuntimeState ViewerToolbarCommands::BuildRuntimeState(
    const ViewerSession& session, const ViewerUiBridge& ui_bridge) noexcept {
    qv::ui::ToolbarRuntimeState st{};
    st.active_when_mask = ComputeWhenMask(session);
    if ((st.active_when_mask & qv::core::WHEN_IS_COMPARE_MODE) != 0u) {
        st.mode = qv::ui::ToolbarMode::Compare;
    } else if ((st.active_when_mask & qv::core::WHEN_IS_OCR_MODE) != 0u) {
        st.mode = qv::ui::ToolbarMode::Ocr;
    } else if ((st.active_when_mask & qv::core::WHEN_IS_ANIMATED) != 0u) {
        st.mode = qv::ui::ToolbarMode::Animated;
    } else {
        st.mode = qv::ui::ToolbarMode::Standard;
    }
    st.pinned = ui_bridge.IsToolbarPinned();
    const auto* cfg = ui_bridge.ActiveConfig();
    st.show_toolbar = cfg ? cfg->show_toolbar : true;
    st.ui_animations_enabled = cfg ? cfg->glass_animations : true;
    st.window_always_on_top = session.window_ ? session.window_->IsAlwaysOnTop() : (cfg && cfg->always_on_top);
    st.window_is_maximized_or_fullscreen =
        session.window_ && (session.window_->IsMaximized() || session.window_->IsFullscreen());
    st.language = ui_bridge.ActiveLanguage();
    st.anim_playing = ui_bridge.IsAnimPlaying();
    st.anim_speed = ui_bridge.AnimSpeed();
    if (session.media_bridge_ && session.media_bridge_->IsAnimationActive()) {
        st.anim_frame_index = session.media_bridge_->AnimFrameIndex();
        st.anim_frame_count = session.media_bridge_->AnimFrameCount();
    } else {
        st.anim_frame_index = 0u;
        st.anim_frame_count = 0u;
    }
    if (session.ui_bridge_ && session.ui_bridge_->PluginBridge() &&
        session.ui_bridge_->PluginBridge()->BookMode().IsMultiPage()) {
        st.doc_page_index = session.ui_bridge_->PluginBridge()->BookMode().PageIndex();
        st.doc_page_count = session.ui_bridge_->PluginBridge()->BookMode().PageCount();
    }
    return st;
}

} // namespace qv::app
