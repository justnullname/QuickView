#include "viewer_toolbar_commands.h"
#include "viewer_gallery_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_session.h"
#include "viewer_titan_bridge.h"
#include "viewer_ui_bridge.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::app {

namespace {

struct CmdBindCtx {
    ViewerSession*  session = nullptr;
    ViewerUiBridge* ui = nullptr;
};

constexpr size_t kMaxCmdCtxSlots = 16;
CmdBindCtx g_cmd_ctxs[kMaxCmdCtxSlots]{};

CmdBindCtx* AcquireCmdCtx(ViewerSession* s, ViewerUiBridge* u) noexcept {
    for (auto& slot : g_cmd_ctxs) {
        if (slot.session == s || slot.ui == u) {
            slot.session = s;
            slot.ui = u;
            return &slot;
        }
    }
    for (auto& slot : g_cmd_ctxs) {
        if (!slot.session) {
            slot.session = s;
            slot.ui = u;
            return &slot;
        }
    }
    return &g_cmd_ctxs[0];
}

} // namespace

void ViewerToolbarCommands::RedrawAfterViewMutate(ViewerSession& s) noexcept {
    s.svg_roi_valid_ = false;
    s.RenderCanvasGpu(false);
    if (s.titan_bridge_ && s.titan_bridge_->IsActive() && s.window_) {
        s.window_->SetTimerMs(ViewerSession::kTimerTitanDebounce, ViewerTitanBridge::kTitanDebounceMs);
    }
}

void ViewerToolbarCommands::ShowZoomOsd(const ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) {
    char buf[48]{};
    const int pct = std::max(1, static_cast<int>(std::lround(session.view_.scale * 100.0f)));
    std::snprintf(buf, sizeof(buf), "Zoom %d%%", pct);
    ui_bridge.ShowTransientOsd(buf, now_ms);
}

void ViewerToolbarCommands::RegisterAll(ViewerSession& session, ViewerUiBridge& ui_bridge) {
    if (!session.cmd_bus_) return;
    CmdBindCtx* bctx = AcquireCmdCtx(&session, &ui_bridge);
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
            char msg[48]{};
            std::snprintf(msg, sizeof(msg), "Rotate %u deg",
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
            char msg[48]{};
            std::snprintf(msg, sizeof(msg), "Rotate %u deg",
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
            b->ui->ShowTransientOsd(b->session->view_.transform.user_flip_h ? "Flip Horizontal: ON" : "Flip Horizontal: OFF",
                                    qv::pal::SteadyClockMs());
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
            b->ui->ShowTransientOsd(b->ui->IsToolbarPinned() ? "Toolbar Pinned" : "Toolbar Auto-Hide",
                                    qv::pal::SteadyClockMs());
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
            b->ui->ShowTransientOsd(playing ? "Animation: Playing" : "Animation: Paused",
                                    qv::pal::SteadyClockMs());
            return true;
        });

    reg(2111u, "anim.step_prev", "anim.step_prev",
        qv::core::CommandGroup::Playback, qv::core::WHEN_IS_ANIMATED,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            b->ui->ShowTransientOsd("Previous Frame", qv::pal::SteadyClockMs());
            return true;
        });

    reg(2112u, "anim.step_next", "anim.step_next",
        qv::core::CommandGroup::Playback, qv::core::WHEN_IS_ANIMATED,
        [](void* c, const qv::core::CommandContext&) {
            auto* b = static_cast<CmdBindCtx*>(c);
            b->ui->ShowTransientOsd("Next Frame", qv::pal::SteadyClockMs());
            return true;
        });

    reg(2113u, "anim.speed_toggle", "anim.speed",
        qv::core::CommandGroup::Playback, qv::core::WHEN_IS_ANIMATED,
        [](void*, const qv::core::CommandContext&) {
            return true;
        });
}

uint32_t ViewerToolbarCommands::ComputeWhenMask(const ViewerSession& session) noexcept {
    uint32_t mask = qv::core::WHEN_NONE;
    if (session.img_logical_w_ > 0u && session.img_logical_h_ > 0u) {
        mask |= qv::core::WHEN_HAS_IMAGE;
    }
    if (session.media_bridge_ && session.media_bridge_->IsAnimationActive()) {
        mask |= qv::core::WHEN_IS_ANIMATED;
    }
    if (session.color_bridge_ && session.color_bridge_->IsHdrOutputActive()) {
        mask |= qv::core::WHEN_IS_HDR_ACTIVE;
    }
    return mask;
}

qv::ui::ToolbarRuntimeState ViewerToolbarCommands::BuildRuntimeState(
    const ViewerSession& session, const ViewerUiBridge& ui_bridge) noexcept {
    qv::ui::ToolbarRuntimeState st{};
    st.active_when_mask = ComputeWhenMask(session);
    st.mode = ((st.active_when_mask & qv::core::WHEN_IS_ANIMATED) != 0u)
                  ? qv::ui::ToolbarMode::Animated
                  : qv::ui::ToolbarMode::Standard;
    st.pinned = ui_bridge.IsToolbarPinned();
    st.ui_animations_enabled = true;
    st.anim_playing = ui_bridge.IsAnimPlaying();
    st.anim_speed = ui_bridge.AnimSpeed();
    st.anim_frame_index = 0u;
    st.anim_frame_count = (st.mode == qv::ui::ToolbarMode::Animated) ? 24u : 0u;
    return st;
}

} // namespace qv::app
