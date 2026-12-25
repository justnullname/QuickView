#include "qv_ui/context_menu_view.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkSpace  = 0x20u;
constexpr uint32_t kVkLeft   = 0x25u;
constexpr uint32_t kVkUp     = 0x26u;
constexpr uint32_t kVkRight  = 0x27u;
constexpr uint32_t kVkDown   = 0x28u;

} // namespace

void ContextMenuController::OpenRoot(std::vector<ContextMenuActionTile> top_actions,
                                     std::vector<ContextMenuItem> items) noexcept {
    SanitizeContextMenuItems(items);
    root_.Clear();
    root_.is_submenu = false;
    root_.top_actions = std::move(top_actions);
    root_.items = std::move(items);
    submenu_.Clear();
    submenu_.is_submenu = true;
    open_ = true;
    submenu_open_ = false;
    dwell_target_idx_ = -1;
    dwell_deadline_ms_ = 0u;
}

void ContextMenuController::CloseAll() noexcept {
    open_ = false;
    submenu_open_ = false;
    dwell_target_idx_ = -1;
    dwell_deadline_ms_ = 0u;
    root_.Clear();
    submenu_.Clear();
}

bool ContextMenuController::IsSelectableItem(const ContextMenuItem& it) noexcept {
    return it.type != ContextMenuItemType::Separator && it.enabled;
}

int32_t ContextMenuController::FindNextSelectable(const ContextMenuPanelState& panel,
                                                    int32_t from, int32_t dir) noexcept {
    const int32_t n = static_cast<int32_t>(panel.items.size());
    if (n <= 0) return -1;
    int32_t cur = from;
    for (int32_t step = 0; step < n; ++step) {
        if (cur < 0) cur = (dir > 0) ? 0 : (n - 1);
        else cur = (cur + dir + n) % n;
        if (IsSelectableItem(panel.items[static_cast<size_t>(cur)])) return cur;
    }
    return -1;
}

ContextMenuEventResult ContextMenuController::OnPointerMove(bool in_submenu,
                                                            float local_x_px, float local_y_px,
                                                            uint64_t now_ms) noexcept {
    ContextMenuEventResult res{};
    if (!open_) return res;
    res.consumed = true;

    ContextMenuPanelState& panel = in_submenu ? submenu_ : root_;
    int32_t hit_top = -1;
    int32_t hit_item = -1;
    if (!in_submenu) {
        for (size_t i = 0; i < panel.top_rects.size(); ++i) {
            if (panel.top_rects[i].Contains(local_x_px, local_y_px)) {
                hit_top = static_cast<int32_t>(i);
                break;
            }
        }
    }
    if (hit_top < 0) {
        const float test_y = local_y_px + panel.scroll_y_px;
        for (size_t i = 0; i < panel.item_rects.size(); ++i) {
            if (panel.items[i].type == ContextMenuItemType::Separator) continue;
            if (panel.item_rects[i].Contains(local_x_px, test_y)) {
                hit_item = static_cast<int32_t>(i);
                break;
            }
        }
    }

    const bool changed = (panel.hover_top_idx != hit_top || panel.hover_item_idx != hit_item);
    panel.hover_top_idx = hit_top;
    panel.hover_item_idx = hit_item;
    if (changed) {
        if (in_submenu) res.submenu_dirty = true;
        else res.root_dirty = true;
    }

    const bool enabled_hit =
        (hit_top >= 0 && hit_top < static_cast<int32_t>(panel.top_actions.size()) && panel.top_actions[static_cast<size_t>(hit_top)].enabled) ||
        (hit_item >= 0 && hit_item < static_cast<int32_t>(panel.items.size()) && panel.items[static_cast<size_t>(hit_item)].enabled);
    res.cursor = enabled_hit ? qv::core::CursorShape::Hand : qv::core::CursorShape::Default;

    if (!in_submenu) {
        if (hit_item >= 0 &&
            panel.items[static_cast<size_t>(hit_item)].type == ContextMenuItemType::Submenu &&
            panel.items[static_cast<size_t>(hit_item)].enabled) {
            if (panel.active_submenu_idx != hit_item) {
                if (dwell_target_idx_ != hit_item) {
                    dwell_target_idx_ = hit_item;
                    dwell_deadline_ms_ = now_ms + kSubmenuDwellMs;
                }
            } else {
                dwell_target_idx_ = -1;
            }
        } else {
            dwell_target_idx_ = -1;
            if (submenu_open_ && changed) {
                res.close_submenu = true;
            }
        }
    }
    return res;
}

ContextMenuEventResult ContextMenuController::OnPointerLeave(bool in_submenu) noexcept {
    ContextMenuEventResult res{};
    if (!open_) return res;
    ContextMenuPanelState& panel = in_submenu ? submenu_ : root_;
    if (panel.hover_top_idx >= 0 || panel.hover_item_idx >= 0) {
        panel.hover_top_idx = -1;
        panel.hover_item_idx = -1;
        if (in_submenu) res.submenu_dirty = true;
        else res.root_dirty = true;
    }
    if (!in_submenu) dwell_target_idx_ = -1;
    return res;
}

ContextMenuEventResult ContextMenuController::OnPointerClick(bool in_submenu,
                                                             float local_x_px, float local_y_px,
                                                             uint64_t now_ms) noexcept {
    ContextMenuEventResult res = OnPointerMove(in_submenu, local_x_px, local_y_px, now_ms);
    if (!open_) return res;
    const ContextMenuPanelState& panel = in_submenu ? submenu_ : root_;

    if (!in_submenu && panel.hover_top_idx >= 0) {
        const auto& ta = panel.top_actions[static_cast<size_t>(panel.hover_top_idx)];
        if (ta.enabled && !ta.command_key.empty()) {
            res.execute_command_key = ta.command_key;
            res.close_all = true;
        }
        return res;
    }
    if (panel.hover_item_idx >= 0) {
        const auto& it = panel.items[static_cast<size_t>(panel.hover_item_idx)];
        if (!it.enabled) return res;
        if (it.type == ContextMenuItemType::Submenu && !in_submenu) {
            dwell_target_idx_ = -1;
            res.open_submenu = true;
            res.submenu_row_idx = panel.hover_item_idx;
            res.submenu_row_y_px = static_cast<int32_t>(
                std::lround(panel.item_rects[static_cast<size_t>(panel.hover_item_idx)].y - panel.scroll_y_px));
            return res;
        }
        if (!it.command_key.empty()) {
            res.execute_command_key = it.command_key;
            res.close_all = true;
        }
    }
    return res;
}

ContextMenuEventResult ContextMenuController::OnWheel(bool in_submenu, float delta,
                                                      float dpi_scale) noexcept {
    ContextMenuEventResult res{};
    if (!open_) return res;
    res.consumed = true;
    ContextMenuPanelState& panel = in_submenu ? submenu_ : root_;
    const float prev = panel.scroll_y_px;
    panel.ScrollBy(delta, dpi_scale);
    if (std::fabs(panel.scroll_y_px - prev) > 0.1f) {
        if (in_submenu) res.submenu_dirty = true;
        else {
            res.root_dirty = true;
            if (submenu_open_) res.close_submenu = true;
        }
    }
    return res;
}

ContextMenuEventResult ContextMenuController::OnKeyDown(uint32_t vk_code, uint64_t) noexcept {
    ContextMenuEventResult res{};
    if (!open_) return res;
    res.consumed = true;

    ContextMenuPanelState& active = submenu_open_ ? submenu_ : root_;
    switch (vk_code) {
        case kVkEscape:
            if (submenu_open_) res.close_submenu = true;
            else res.close_all = true;
            return res;
        case kVkLeft:
            if (submenu_open_) res.close_submenu = true;
            return res;
        case kVkDown:
        case kVkUp: {
            const int32_t next = FindNextSelectable(active, active.hover_item_idx, (vk_code == kVkDown) ? +1 : -1);
            if (next >= 0) {
                active.hover_top_idx = -1;
                active.hover_item_idx = next;
                if (submenu_open_) res.submenu_dirty = true;
                else res.root_dirty = true;
            }
            return res;
        }
        case kVkRight:
            if (!submenu_open_ && root_.hover_item_idx >= 0) {
                const auto& it = root_.items[static_cast<size_t>(root_.hover_item_idx)];
                if (it.type == ContextMenuItemType::Submenu && it.enabled && !it.children.empty()) {
                    dwell_target_idx_ = -1;
                    res.open_submenu = true;
                    res.submenu_row_idx = root_.hover_item_idx;
                    res.submenu_row_y_px = static_cast<int32_t>(
                        std::lround(root_.item_rects[static_cast<size_t>(root_.hover_item_idx)].y - root_.scroll_y_px));
                }
            }
            return res;
        case kVkReturn:
        case kVkSpace:
            if (!submenu_open_ && root_.hover_top_idx >= 0) {
                const auto& ta = root_.top_actions[static_cast<size_t>(root_.hover_top_idx)];
                if (ta.enabled && !ta.command_key.empty()) {
                    res.execute_command_key = ta.command_key;
                    res.close_all = true;
                }
                return res;
            }
            if (active.hover_item_idx >= 0) {
                const auto& it = active.items[static_cast<size_t>(active.hover_item_idx)];
                if (!it.enabled) return res;
                if (!submenu_open_ && it.type == ContextMenuItemType::Submenu && !it.children.empty()) {
                    dwell_target_idx_ = -1;
                    res.open_submenu = true;
                    res.submenu_row_idx = root_.hover_item_idx;
                    res.submenu_row_y_px = static_cast<int32_t>(
                        std::lround(root_.item_rects[static_cast<size_t>(root_.hover_item_idx)].y - root_.scroll_y_px));
                    return res;
                }
                if (!it.command_key.empty()) {
                    res.execute_command_key = it.command_key;
                    res.close_all = true;
                }
            }
            return res;
        default:
            return res;
    }
}

ContextMenuEventResult ContextMenuController::PollDwell(uint64_t now_ms) noexcept {
    ContextMenuEventResult res{};
    if (!open_ || dwell_target_idx_ < 0 || now_ms < dwell_deadline_ms_) return res;
    const int32_t idx = dwell_target_idx_;
    dwell_target_idx_ = -1;
    if (idx < static_cast<int32_t>(root_.items.size()) &&
        root_.items[static_cast<size_t>(idx)].type == ContextMenuItemType::Submenu &&
        root_.items[static_cast<size_t>(idx)].enabled &&
        !root_.items[static_cast<size_t>(idx)].children.empty()) {
        res.open_submenu = true;
        res.submenu_row_idx = idx;
        res.submenu_row_y_px = static_cast<int32_t>(
            std::lround(root_.item_rects[static_cast<size_t>(idx)].y - root_.scroll_y_px));
    }
    return res;
}

void ContextMenuController::ActivateSubmenu(int32_t row_idx) noexcept {
    if (row_idx < 0 || row_idx >= static_cast<int32_t>(root_.items.size())) return;
    root_.active_submenu_idx = row_idx;
    submenu_.Clear();
    submenu_.is_submenu = true;
    submenu_.items = root_.items[static_cast<size_t>(row_idx)].children;
    submenu_.hover_item_idx = FindNextSelectable(submenu_, -1, +1);
    submenu_open_ = true;
}

void ContextMenuController::CloseSubmenuState() noexcept {
    submenu_open_ = false;
    root_.active_submenu_idx = -1;
    submenu_.Clear();
    submenu_.is_submenu = true;
}

} // namespace qv::ui
