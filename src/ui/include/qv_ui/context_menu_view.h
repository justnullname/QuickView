#pragma once
#include "qv_core/input_arbiter.h"
#include "qv_core/types.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace qv::ui {

enum class ContextMenuItemType : uint8_t {
    Action    = 0,
    Separator = 1,
    Submenu   = 2,
    Check     = 3
};

struct ContextMenuActionTile {
    std::string command_key;
    std::string icon_id;
    std::string label;
    bool        enabled = true;
    bool        danger = false;
};

struct ContextMenuItem {
    ContextMenuItemType          type = ContextMenuItemType::Action;
    std::string                  command_key;
    std::string                  icon_id;
    std::string                  label;
    std::string                  shortcut;
    bool                         enabled = true;
    bool                         checked = false;
    bool                         danger = false;
    std::vector<ContextMenuItem> children{};
};

// All rectangles use {x, y, w, h} in screen pixels.
struct PopupPlacement {
    int32_t x_px = 0;
    int32_t y_px = 0;
    int32_t w_px = 0;
    int32_t h_px = 0;
    int32_t max_visible_h_px = 0;
    bool    inside_main_client = false;
    bool    needs_scroll = false;
};

// Multi-monitor smart placement for root popup menu.
PopupPlacement ComputePopupPlacement(int32_t anchor_x, int32_t anchor_y,
                                     int32_t menu_w, int32_t menu_h,
                                     const int32_t work_area_xywh[4],
                                     const int32_t main_client_xywh[4],
                                     float dpi_scale = 1.0f) noexcept;

// Cascading submenu placement (prefers right of parent row, flips left on monitor overflow).
PopupPlacement ComputeSubmenuPlacement(const int32_t parent_rect_xywh[4],
                                       int32_t row_y_local_px,
                                       int32_t sub_w, int32_t sub_h,
                                       const int32_t work_area_xywh[4],
                                       const int32_t main_client_xywh[4],
                                       float dpi_scale = 1.0f) noexcept;

// Recursively strips leading/trailing/consecutive separators and prunes empty submenus.
void SanitizeContextMenuItems(std::vector<ContextMenuItem>& items) noexcept;

struct ContextMenuPanelState {
    std::vector<ContextMenuActionTile> top_actions{};
    std::vector<ContextMenuItem>       items{};
    std::vector<Rect>                  top_rects{};
    std::vector<Rect>                  item_rects{};
    std::vector<std::string>           top_display_labels{};
    std::vector<float>                 top_label_widths{};
    std::vector<std::string>           item_display_labels{};
    std::vector<float>                 item_shortcut_widths{};

    int32_t                            hover_top_idx = -1;
    int32_t                            hover_item_idx = -1;
    int32_t                            active_submenu_idx = -1;
    float                              scroll_y_px = 0.0f;
    float                              content_h_px = 0.0f;
    float                              viewport_h_px = 0.0f;
    float                              width_px = 0.0f;
    bool                               is_submenu = false;

    void Clear() noexcept;
    void MeasureAndLayout(const UiTokens& tokens,
                          const qv::rhi::ISdfUiBatcher* measure_batcher,
                          float max_height_px,
                          int32_t& out_w_px, int32_t& out_h_px) noexcept;
    void ScrollBy(float wheel_delta, float dpi_scale) noexcept;
    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float panel_w_px, float panel_h_px,
              int32_t backdrop_style = 0,
              bool os_backdrop_active = true,
              bool win11_native_round = true) const noexcept;
};

struct ContextMenuEventResult {
    bool                 consumed = false;
    bool                 root_dirty = false;
    bool                 submenu_dirty = false;
    bool                 open_submenu = false;
    bool                 close_submenu = false;
    bool                 close_all = false;
    int32_t              submenu_row_idx = -1;
    int32_t              submenu_row_y_px = 0;
    std::string_view     execute_command_key{};
    qv::core::CursorShape cursor = qv::core::CursorShape::Default;
};

class ContextMenuController {
public:
    static constexpr uint64_t kSubmenuDwellMs = 150u;

    void OpenRoot(std::vector<ContextMenuActionTile> top_actions,
                  std::vector<ContextMenuItem> items) noexcept;
    void CloseAll() noexcept;
    bool IsOpen() const noexcept { return open_; }
    bool IsSubmenuOpen() const noexcept { return submenu_open_; }

    ContextMenuPanelState& Root() noexcept { return root_; }
    const ContextMenuPanelState& Root() const noexcept { return root_; }
    ContextMenuPanelState& Submenu() noexcept { return submenu_; }
    const ContextMenuPanelState& Submenu() const noexcept { return submenu_; }

    ContextMenuEventResult OnPointerMove(bool in_submenu, float local_x_px, float local_y_px,
                                         uint64_t now_ms) noexcept;
    ContextMenuEventResult OnPointerLeave(bool in_submenu) noexcept;
    ContextMenuEventResult OnPointerClick(bool in_submenu, float local_x_px, float local_y_px,
                                          uint64_t now_ms) noexcept;
    ContextMenuEventResult OnWheel(bool in_submenu, float delta, float dpi_scale) noexcept;
    ContextMenuEventResult OnKeyDown(uint32_t vk_code, uint64_t now_ms) noexcept;
    ContextMenuEventResult PollDwell(uint64_t now_ms) noexcept;

    bool HasPendingDwell() const noexcept { return dwell_target_idx_ >= 0; }
    uint64_t DwellDeadlineMs() const noexcept { return dwell_deadline_ms_; }

    // Called by host after sizing/positioning submenu popup.
    void ActivateSubmenu(int32_t row_idx) noexcept;
    void CloseSubmenuState() noexcept;

private:
    static bool IsSelectableItem(const ContextMenuItem& it) noexcept;
    static int32_t FindNextSelectable(const ContextMenuPanelState& panel, int32_t from, int32_t dir) noexcept;

    bool                  open_ = false;
    bool                  submenu_open_ = false;
    ContextMenuPanelState root_{};
    ContextMenuPanelState submenu_{};
    int32_t               dwell_target_idx_ = -1;
    uint64_t              dwell_deadline_ms_ = 0u;
};

} // namespace qv::ui
