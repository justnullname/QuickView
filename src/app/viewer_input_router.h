#pragma once
#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/types.h"
#include <cstdint>

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

// Unified input router sibling for ViewerSession (friend class).
// Routes all keyboard, mouse, IME, focus/capture, and kTimerInputArbiter events
// through InputArbiter::Process() first without modifying frozen viewer_session_input.cpp.
class ViewerInputRouter {
public:
    void RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge);

    void HandleInput(ViewerSession& session,
                     ViewerUiBridge& ui_bridge,
                     const qv::core::InputEvent& raw_ev,
                     uint64_t now_ms) noexcept;

    void HandleArbiterTimer(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;

private:
    uint32_t ComputeWhenMask(const ViewerSession& session, const ViewerUiBridge& ui_bridge) const noexcept;
    void HandleMouseWheelZoom(ViewerSession& session,
                              ViewerUiBridge& ui_bridge,
                              const qv::core::InputEvent& ev,
                              uint64_t now_ms) noexcept;
    void HandleViewerKeyDown(ViewerSession& session,
                             ViewerUiBridge& ui_bridge,
                             const qv::core::InputEvent& ev,
                             const qv::core::CommandContext& cctx) noexcept;
    void NavigateWithWarp(ViewerSession& session, int32_t delta, bool warp_active) noexcept;
    void FlushWarpFinalDecode(ViewerSession& session) noexcept;
    void ApplyRightDragZoom(ViewerSession& session,
                            ViewerUiBridge& ui_bridge,
                            float zoom_factor,
                            uint64_t now_ms) noexcept;
    void ShowGestureSectorOsd(const ViewerSession& session,
                              ViewerUiBridge& ui_bridge,
                              int32_t sector,
                              uint64_t now_ms) noexcept;
    void CommitGestureSector(ViewerSession& session,
                             int32_t sector,
                             const qv::core::CommandContext& cctx) noexcept;

    struct RouterCmdCtx {
        ViewerSession* session = nullptr;
        const float*   click_x_dip = nullptr;
        const float*   click_vp_w_dip = nullptr;
    };

    RouterCmdCtx     cmd_ctx_{};
    bool             warp_decode_pending_ = false;
    bool             right_zoom_active_ = false;
    qv::core::PointF right_zoom_anchor_px_{};
    int32_t          last_gesture_sector_ = -2;
    float            last_click_x_dip_ = 0.0f;
    float            last_click_vp_w_dip_ = 0.0f;
};

} // namespace qv::app
