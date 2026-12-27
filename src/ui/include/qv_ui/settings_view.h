#pragma once
#include "qv_core/config_store.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/settings_schema.h"
#include "qv_ui/text_field.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <vector>

namespace qv::ui {

struct SettingsActionResult {
    bool             consumed = false;
    bool             needs_redraw = false;
    bool             closed = false;
    bool             config_changed = false;
    uint32_t         dirty_domain_mask = 0u;
    SettingsActionId action_id = SettingsActionId::None;
    bool             focus_changed = false;
};

// Pure C++23 declarative 7-section Settings modal island.
// Surface contract: outer island strictly uses canonical SurfaceVariant::AmbientCloud
// (ZERO per-component glass overrides); inner panes are open-layout without SubCard fog.
class SettingsView {
public:
    static constexpr float kMaxWidthDp = 820.0f;
    static constexpr float kMaxHeightDp = 600.0f;
    static constexpr float kTopBarDp = 52.0f;
    static constexpr float kSidebarWideDp = 212.0f;
    static constexpr float kSidebarRailDp = 60.0f;
    static constexpr float kCollapseWidthDp = 580.0f;
    static constexpr float kRowHeightDp = 42.0f;
    static constexpr float kHeaderHeightDp = 28.0f;
    static constexpr float kInfoCardHeightDp = 58.0f;

    void Open(SettingsSection initial_section = SettingsSection::General) noexcept;
    void Close() noexcept;
    bool IsOpen() const noexcept { return open_; }

    SettingsSection ActiveSection() const noexcept { return active_section_; }
    void SetActiveSection(SettingsSection sec) noexcept;

    void SetInstalledPluginCount(uint32_t count) noexcept { installed_plugins_ = count; }
    uint32_t InstalledPluginCount() const noexcept { return installed_plugins_; }

    // Exposes currently focused TextField (inline numeric editor or search bar) for dynamic Win32 IME.
    TextField* ActiveTextField() noexcept;
    const TextField* ActiveTextField() const noexcept;
    TextField& SearchField() noexcept { return search_field_; }
    const TextField& SearchField() const noexcept { return search_field_; }
    bool IsDropdownOpen() const noexcept { return open_dropdown_idx_ >= 0; }
    bool IsInlineEditing() const noexcept { return inline_edit_idx_ >= 0; }
    float ScrollY() const noexcept { return scroll_y_px_; }

    Rect ComputePanelRect(float viewport_w_px, float viewport_h_px, float dpi_scale) const noexcept;
    bool ComputeLayout(float vp_w, float vp_h, float dpi_scale,
                       const qv::core::AppConfig& cfg, Language lang) noexcept;

    SettingsActionResult OnPointerMove(float x_px, float y_px, float vp_w, float vp_h,
                                       const UiTokens& tokens, qv::core::AppConfig& cfg) noexcept;
    SettingsActionResult OnPointerDown(float x_px, float y_px, float vp_w, float vp_h,
                                       const UiTokens& tokens, qv::core::AppConfig& cfg,
                                       bool is_double_click = false) noexcept;
    SettingsActionResult OnPointerUp(qv::core::AppConfig* cfg = nullptr) noexcept;
    SettingsActionResult OnWheel(float x_px, float y_px, float delta_y, float vp_w, float vp_h,
                                 const UiTokens& tokens, const qv::core::AppConfig& cfg) noexcept;
    SettingsActionResult OnKeyDown(uint32_t vk_code, uint8_t mods, const UiTokens& tokens,
                                   qv::core::AppConfig& cfg) noexcept;
    SettingsActionResult OnCharInput(uint32_t cp, qv::core::AppConfig& cfg) noexcept;
    void OnPointerLeave() noexcept;
    bool Update(uint64_t now_ms, float dpi_scale, bool anim_enabled) noexcept;
    bool NeedsAnimTick() const noexcept;

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float viewport_w_px,
              float viewport_h_px,
              const qv::core::AppConfig& cfg) noexcept;

private:
    struct LayoutRow {
        int32_t schema_idx = -1;
        Rect    row_rect{};
        Rect    ctrl_rect{};
        Rect    reset_rect{};
        Rect    info_rect{};
        bool    is_search_result = false;
        bool    is_first_header = false;
    };

    void EnsureSearchPlaceholder(Language lang) noexcept;
    void ClampScroll(float dpi_scale) noexcept;
    Rect ComputeDropdownPopupRect(float dpi_scale) const noexcept;
    void CommitInlineEdit(qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    void CancelInlineEdit() noexcept;
    void ApplySliderNormalized(int32_t schema_idx, float value_01,
                               qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    void StepSlider(int32_t schema_idx, float dir,
                    qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    void BeginInlineNumericEdit(int32_t schema_idx, const qv::core::AppConfig& cfg) noexcept;
    void FormatSliderValue(const SettingControlDesc& d, const qv::core::AppConfig& cfg,
                           char buf[32]) const noexcept;
    void EmitDropdownPopup(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                           const qv::core::AppConfig& cfg) noexcept;
    void EmitHoverTooltips(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens) const noexcept;

    bool            open_ = false;
    SettingsSection active_section_ = SettingsSection::General;
    uint32_t        installed_plugins_ = 0u;

    TextField       search_field_{};
    TextField       inline_num_field_{};
    Language        last_placeholder_lang_ = Language::Auto;

    float           scroll_y_px_ = 0.0f;
    float           content_total_h_px_ = 0.0f;
    float           last_vp_w_ = 0.0f;
    float           last_vp_h_ = 0.0f;
    float           last_dpi_ = 1.0f;

    Rect            panel_rect_{};
    Rect            top_bar_rect_{};
    Rect            search_rect_{};
    Rect            close_rect_{};
    Rect            sidebar_rect_{};
    Rect            content_rect_{};
    Rect            scrollbar_rect_{};
    Rect            section_rects_[static_cast<size_t>(SettingsSection::Count)]{};
    bool            sidebar_collapsed_ = false;

    std::vector<LayoutRow>  rows_{};

    bool            hover_close_ = false;
    int32_t         hover_section_ = -1;
    int32_t         hover_row_schema_ = -1;
    int32_t         hover_ctrl_schema_ = -1;
    int32_t         hover_seg_idx_ = -1;
    int32_t         hover_reset_schema_ = -1;
    int32_t         hover_info_schema_ = -1;
    int32_t         hover_slider_sub_ = 0; // 0=none, 1=left<, 2=body, 3=right>
    int32_t         hover_swatch_idx_ = -1;
    bool            hover_scrollbar_ = false;

    int32_t         drag_slider_schema_ = -1;
    Rect            drag_slider_rect_{};
    float           drag_slider_start_x_ = 0.0f;
    bool            drag_slider_moved_ = false;
    bool            drag_scrollbar_ = false;
    float           drag_scroll_anchor_y_ = 0.0f;
    float           drag_scroll_start_y_ = 0.0f;

    int32_t         open_dropdown_idx_ = -1;
    Rect            dropdown_anchor_rect_{};
    int32_t         hover_dropdown_opt_ = -1;
    int32_t         inline_edit_idx_ = -1;
    Rect            inline_edit_rect_{};

    uint64_t        last_anim_ms_ = 0u;
    float           sb_lens_cy_ = 0.0f;
    float           sb_lens_vy_ = 0.0f;
    float           sb_lens_alpha_ = 0.0f;
    bool            sb_lens_init_ = false;
    float           sb_ripple_t_ = 1.0f;
    float           sb_ripple_xy_[2] = {};
    float           ctrl_ripple_t_ = 1.0f;
    float           ctrl_ripple_xy_[2] = {};
};

} // namespace qv::ui
