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
                              uint64_t now_ms,
                              bool force_zoom = false) noexcept;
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
    void CommitGestureSector(ViewerSession& session,
                             int32_t sector,
                             const qv::core::CommandContext& cctx) noexcept;

    struct RouterCmdCtx {
        ViewerSession* session = nullptr;
        const float*   click_x_dip = nullptr;
        const float*   click_vp_w_dip = nullptr;
    };

    enum class DragMode : uint8_t { None = 0, WindowDrag, Pan, Zoom };

    static void StartWindowDrag(ViewerSession& session) noexcept;
    static bool IsImageOverflowing(const ViewerSession& session) noexcept;
    static void ApplyCanvasPanDelta(ViewerSession& session, float dx_dip, float dy_dip, float raw_dpi) noexcept;
    uint8_t BuildHeldModMask(uint8_t key_mods, uint8_t exclude_hold_bit) const noexcept;
    void TrackMouseButtonState(const qv::core::InputEvent& ev) noexcept;
    void ResetMouseGestureState() noexcept;
    DragMode ClassifyDragAction(std::string_view action, const ViewerSession& session) const noexcept;
    void ExecuteMouseAction(ViewerSession& session, ViewerUiBridge& ui_bridge,
                            std::string_view action_id, const qv::core::InputEvent& ev,
                            uint64_t now_ms, const qv::core::CommandContext& cctx, bool is_xbutton) noexcept;
    void HandleMouseWheelGesture(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                 const qv::core::InputEvent& ev, uint64_t now_ms) noexcept;
    bool HandleAuxOrChordMouse(ViewerSession& session, ViewerUiBridge& ui_bridge,
                               const qv::core::InputEvent& raw_ev, uint64_t now_ms,
                               const qv::core::CommandContext& cctx) noexcept;
    void HandleBeginPrimaryDrag(ViewerSession& session, const qv::core::InputEvent& ev,
                                bool is_right, float raw_dpi) noexcept;
    void HandleUpdatePrimaryDrag(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                 const qv::core::InputEvent& ev, const qv::core::InputResult& res,
                                 bool is_right, float raw_dpi, uint64_t now_ms) noexcept;

    RouterCmdCtx     cmd_ctx_{};
    bool             warp_decode_pending_ = false;
    bool             right_zoom_active_ = false;
    qv::core::PointF right_zoom_anchor_px_{};
    float            last_zoom_y_dip_ = 0.0f;
    float            last_click_x_dip_ = 0.0f;
    float            last_click_vp_w_dip_ = 0.0f;
    bool             held_left_ = false;
    bool             held_right_ = false;
    bool             held_middle_ = false;
    bool             held_x1_ = false;
    bool             held_x2_ = false;
    bool             suppress_right_up_ = false;
    bool             suppress_left_up_ = false;
    bool             chord_fired_ = false;
    DragMode         left_drag_mode_ = DragMode::None;
    DragMode         right_drag_mode_ = DragMode::None;
    qv::core::MouseButton aux_btn_ = qv::core::MouseButton::None;
    bool             aux_dragging_ = false;
    DragMode         aux_drag_mode_ = DragMode::None;
    float            aux_down_x_ = 0.0f;
    float            aux_down_y_ = 0.0f;
    float            aux_last_x_ = 0.0f;
    float            aux_last_y_ = 0.0f;
};

} // namespace qv::app
