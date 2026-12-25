#pragma once
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "qv_ui/context_menu_view.h"
#include <cstdint>
#include <memory>

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

struct ContextMenuPerfMetrics {
    float    last_open_first_ms = 0.0f;
    float    last_open_warm_ms = 0.0f;
    float    last_hover_redraw_ms = 0.0f;
    uint32_t open_count = 0u;
    uint32_t warm_open_count = 0u;
    int32_t  last_backdrop_style = 0;
};

// Owns two lazily-created pooled WS_POPUP windows (root + submenu) sharing the main window's
// warm D3D11/DComp/SdfUiBatcher/GlyphIconAtlas for < 2 ms warm open and 0.000 ms steady blur.
class ViewerContextMenu {
public:
    static constexpr uint32_t kTimerDwell = 122u;

    ViewerContextMenu();
    ~ViewerContextMenu();

    ViewerContextMenu(const ViewerContextMenu&) = delete;
    ViewerContextMenu& operator=(const ViewerContextMenu&) = delete;

    static void RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge);

    void OpenAtClientDip(ViewerSession& session, ViewerUiBridge& ui_bridge,
                         float client_x_dip, float client_y_dip, uint64_t now_ms) noexcept;
    void Dismiss(ViewerSession* session, ViewerUiBridge* ui_bridge,
                 uint64_t now_ms, bool arm_click_guard) noexcept;
    bool HandleKeyDown(ViewerSession& session, ViewerUiBridge& ui_bridge,
                       uint32_t vk_code, uint64_t now_ms) noexcept;
    void HandleDwellTimer(ViewerSession& session, ViewerUiBridge& ui_bridge,
                          uint64_t now_ms) noexcept;
    void CheckMainWindowBoundsChanged(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                      uint64_t now_ms) noexcept;
    void DetachFromRhi(qv::rhi::IRhiDevice* rhi) noexcept;

    bool IsOpen() const noexcept { return controller_.IsOpen(); }
    const ContextMenuPerfMetrics& PerfMetrics() const noexcept { return perf_; }

    // Pure testable menu builder (respects top_count, items.order/hidden, settings protection, and ext.* socket).
    static void BuildMenuModel(const ViewerSession& session,
                               const ViewerUiBridge& ui_bridge,
                               std::vector<qv::ui::ContextMenuActionTile>& out_top,
                               std::vector<qv::ui::ContextMenuItem>& out_items);

private:
    struct PopupCtx {
        ViewerContextMenu* self = nullptr;
        bool               is_submenu = false;
    };

    static void OnMouseMoveThunk(void* ctx, float lx, float ly);
    static void OnMouseLeaveThunk(void* ctx);
    static void OnMouseButtonThunk(void* ctx, qv::core::MouseButton btn, bool down, float lx, float ly);
    static void OnMouseWheelThunk(void* ctx, float delta, float lx, float ly);
    static void OnPaintThunk(void* ctx, void* native_hwnd);
    static void OnOverlayThunk(void* ctx, void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher);

    void EnsurePopupsCreated(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void RenderPopup(bool is_submenu) noexcept;
    void EmitPopupOverlay(bool is_submenu, void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher) noexcept;
    void ApplyEventResult(const qv::ui::ContextMenuEventResult& res, uint64_t now_ms) noexcept;
    void OpenSubmenuAtRow(int32_t row_idx, int32_t row_y_local_px) noexcept;
    void HideSubmenu() noexcept;
    static void ApplySortConfig(ViewerSession& s, qv::core::SortOrder order, bool descending) noexcept;
    static void ApplyThemeMode(ViewerSession& s, ViewerUiBridge& ui, uint32_t mode) noexcept;
    static void ApplyGlassPreset(ViewerSession& s, ViewerUiBridge& ui, int32_t preset) noexcept;
    static void ApplyMenuBackdropStyle(ViewerSession& s, ViewerUiBridge& ui, int32_t style) noexcept;

    qv::ui::ContextMenuController   controller_{};
    std::unique_ptr<qv::pal::IPopupWindow> root_popup_;
    std::unique_ptr<qv::pal::IPopupWindow> sub_popup_;
    PopupCtx                        root_ctx_{this, false};
    PopupCtx                        sub_ctx_{this, true};
    void*                           root_hwnd_ = nullptr;
    void*                           sub_hwnd_ = nullptr;
    bool                            root_taken_over_ = false;
    bool                            sub_taken_over_ = false;

    ViewerSession*                  active_session_ = nullptr;
    ViewerUiBridge*                 active_ui_ = nullptr;
    qv::rhi::IRhiDevice*            bound_rhi_ = nullptr;

    qv::ui::PopupPlacement          root_place_{};
    qv::ui::PopupPlacement          sub_place_{};
    int32_t                         open_main_rect_[4] = {};
    float                           open_dpi_scale_ = 1.0f;
    bool                            os_acrylic_supported_ = true;
    bool                            in_open_ = false;
    ContextMenuPerfMetrics          perf_{};
};

} // namespace qv::app
