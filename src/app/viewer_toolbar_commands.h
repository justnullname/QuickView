#pragma once
#include "qv_core/command_bus.h"
#include "qv_core/view_state.h"
#include "qv_ui/toolbar_view.h"
#include <cstdint>

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

// Registers M3-B1 built-in toolbar commands into ViewerSession's CommandBus
// and provides live WhenMask / ToolbarRuntimeState queries without modifying frozen files.
class ViewerToolbarCommands {
public:
    static void RegisterAll(ViewerSession& session, ViewerUiBridge& ui_bridge);
    static uint32_t ComputeWhenMask(const ViewerSession& session) noexcept;
    static qv::ui::ToolbarRuntimeState BuildRuntimeState(const ViewerSession& session,
                                                         const ViewerUiBridge& ui_bridge) noexcept;
    static void ShowZoomOsd(const ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms);
    static void RedrawAfterViewMutate(ViewerSession& session) noexcept;
    static bool CanAdaptWindow(const ViewerSession& session) noexcept;
    static bool ApplyWindowAdaptForViewOp(ViewerSession& session,
                                          float target_scale,
                                          bool use_cursor_anchor,
                                          qv::core::PointF cursor_screen_px) noexcept;
    static bool ApplyWindowAdaptRect(ViewerSession& session, bool clamp_fit_to_100) noexcept;

private:
    static qv::core::ViewportConstraints BuildWindowAdaptConstraints(const ViewerSession& s) noexcept;
};

} // namespace qv::app
