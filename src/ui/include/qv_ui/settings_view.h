#pragma once
#include "qv_core/config_store.h"
#include "qv_core/plugin_host.h"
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
    static constexpr float kWheelEditorHeightDp = 286.0f;

    void Open(SettingsSection initial_section = SettingsSection::General) noexcept;
    void Close() noexcept;
    bool IsOpen() const noexcept { return open_; }

    SettingsSection ActiveSection() const noexcept { return active_section_; }
    void SetActiveSection(SettingsSection sec) noexcept;
    int32_t ControlsSubTab() const noexcept { return controls_subtab_; }
    void SetControlsSubTab(int32_t idx) noexcept;
    int32_t DropdownScrollOffset() const noexcept { return dropdown_scroll_off_; }

    void SetInstalledPluginCount(uint32_t count) noexcept { installed_plugins_ = count; }
    uint32_t InstalledPluginCount() const noexcept { return installed_plugins_; }
    void SetPluginHost(qv::core::IPluginHost* host) noexcept;
    qv::core::IPluginHost* PluginHost() const noexcept { return plugin_host_; }
    bool IsPluginExpanded(std::string_view plugin_id) const noexcept;
    bool ExpandPluginCardForTest(std::string_view plugin_id) noexcept;
    size_t ReflectedParamCount(std::string_view plugin_id) const noexcept;
    bool IsPluginDropdownOpen() const noexcept { return open_pl_enum_card_ >= 0; }
    size_t ExtBindableCommandCount() const noexcept { return ext_bindable_cmds_.size(); }
    void RefreshExtBindableCommands(const qv::core::AppConfig& cfg) noexcept;
    int32_t TotalWheelOptionCount() const noexcept;
    std::string_view WheelOptionKeyAt(int32_t idx) const noexcept;
    int32_t MouseActionOptionCountEx(uint8_t trig) const noexcept;
    std::string_view MouseActionOptionKeyAt(uint8_t trig, int32_t idx) const noexcept;
    static bool IsPluginParamVisible(const qv::core::AppConfig& cfg,
                                     std::string_view plugin_id,
                                     const std::vector<qv::core::PluginParamReflect>& all_params,
                                     const qv::core::PluginParamReflect& pr,
                                     std::string_view active_preset) noexcept;

    // Exposes currently focused TextField (inline numeric editor or search bar) for dynamic Win32 IME.
    TextField* ActiveTextField() noexcept;
    const TextField* ActiveTextField() const noexcept;
    TextField& SearchField() noexcept { return search_field_; }
    const TextField& SearchField() const noexcept { return search_field_; }
    bool IsDropdownOpen() const noexcept {
        return open_dropdown_idx_ >= 0 || open_wheel_slot_ >= 0 ||
               open_gesture_preset_dd_ || open_gesture_col_ >= 0 || open_pl_enum_card_ >= 0;
    }
    bool IsInlineEditing() const noexcept { return inline_edit_idx_ >= 0; }
    bool IsCapturingHotkey() const noexcept { return capturing_hotkey_schema_ >= 0; }
    int32_t HoveredWheelSector() const noexcept { return hover_wheel_sector_; }
    int32_t OpenWheelSlot() const noexcept { return open_wheel_slot_; }
    bool IsGestureDropdownOpen() const noexcept { return open_gesture_preset_dd_ || open_gesture_col_ >= 0; }
    float ScrollY() const noexcept { return scroll_y_px_; }

    Rect ComputePanelRect(float viewport_w_px, float viewport_h_px, float dpi_scale) const noexcept;
    bool ComputeLayout(float vp_w, float vp_h, float dpi_scale,
                       const qv::core::AppConfig& cfg, Language lang) noexcept;

    SettingsActionResult OnPointerMove(float x_px, float y_px, float vp_w, float vp_h,
                                       const UiTokens& tokens, qv::core::AppConfig& cfg) noexcept;
    SettingsActionResult OnPointerDown(float x_px, float y_px, float vp_w, float vp_h,
                                       const UiTokens& tokens, qv::core::AppConfig& cfg,
                                       bool is_double_click = false,
                                       bool is_right_button = false) noexcept;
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
    void EmitControlsSubTabBar(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens) const noexcept;
    void InitDropdownScroll(int32_t cur_val, int32_t opt_cnt, float pop_h, float dpi) noexcept;
    void EnsureDropdownItemVisible(int32_t idx, int32_t opt_cnt, float pop_h, float dpi) noexcept;
    bool HandleDropdownWheel(float delta_y, float dpi, const qv::core::AppConfig& cfg,
                             SettingsActionResult& out) noexcept;
    void EmitHoverTooltips(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens) const noexcept;
    int32_t HitTestWheelSector(float x_px, float y_px) const noexcept;
    Rect ComputeWheelDropdownRect(float dpi_scale) const noexcept;
    void EmitGestureWheelEditor(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                                const Rect& row_rect, const qv::core::AppConfig& cfg) noexcept;
    void EmitHotkeyBindPill(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                            int32_t schema_idx, const SettingControlDesc& desc,
                            const Rect& ctrl_rect, const Rect& reset_rect,
                            const qv::core::AppConfig& cfg, bool ctrl_hov) noexcept;
    void EmitWheelDropdownPopup(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                                const qv::core::AppConfig& cfg) noexcept;
    bool HandleWheelDropdownPointerMove(float x, float y, float dpi,
                                        const qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool HandleWheelDropdownPointerDown(float x, float y, float dpi,
                                        qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    void HandleWheelEditorClick(float x, float y, bool is_right,
                                qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool HandleHotkeyBindKeyDown(uint32_t vk, uint8_t mods,
                                 qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool HandleWheelDropdownKeyDown(uint32_t vk, qv::core::AppConfig& cfg,
                                    SettingsActionResult& out) noexcept;
    void HandleHotkeyBindClick(float x, float y, int32_t schema_idx, const SettingControlDesc& d,
                               const Rect& ctrl_rect, qv::core::AppConfig& cfg,
                               SettingsActionResult& out) noexcept;
    int32_t HitTestHotkeyChip(int32_t schema_idx, const Rect& ctrl_rect, float x, float y) const noexcept;
    float ComputeMouseGestureListHeight(float dpi_scale, const qv::core::AppConfig& cfg) const noexcept;
    void EmitMouseGestureList(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                              const Rect& row_rect, const qv::core::AppConfig& cfg) noexcept;
    void EmitGestureDropdownPopup(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                  const qv::core::AppConfig& cfg) noexcept;
    Rect ComputeGestureDropdownRect(float dpi_scale, const qv::core::AppConfig& cfg) const noexcept;
    int32_t CountGestureDropdownOptions(const qv::core::AppConfig& cfg) const noexcept;
    bool HandleGestureDropdownPointerMove(float x, float y, float dpi,
                                          const qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool HandleGestureDropdownPointerDown(float x, float y, float dpi,
                                          qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool HandleGestureDropdownKeyDown(uint32_t vk, qv::core::AppConfig& cfg,
                                      SettingsActionResult& out) noexcept;
    void HandleMouseGestureListHover(float x, float y, float dpi, const Rect& row_rect,
                                     const qv::core::AppConfig& cfg, bool& changed) noexcept;
    void HandleMouseGestureListClick(float x, float y, float dpi, const Rect& row_rect,
                                     qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    void ClearGesturePopupState() noexcept;
    float ComputePluginListHeight(float dpi_scale, const qv::core::AppConfig& cfg) const noexcept;
    void EmitPluginList(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                        const Rect& row_rect, const qv::core::AppConfig& cfg) noexcept;
    void EmitPluginDropdownPopup(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                 const qv::core::AppConfig& cfg) noexcept;
    bool HandlePluginListMove(float x, float y, float dpi, const Rect& row_rect,
                              const qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool HandlePluginListClick(float x, float y, float dpi, const Rect& row_rect,
                               qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool HandlePluginPopupMove(float x, float y, float dpi, SettingsActionResult& out) noexcept;
    bool HandlePluginPopupDown(float x, float y, float dpi, qv::core::AppConfig& cfg,
                               SettingsActionResult& out) noexcept;
    bool HandlePluginPopupKeyDown(uint32_t vk, qv::core::AppConfig& cfg,
                                  SettingsActionResult& out) noexcept;
    bool HandlePluginSliderDrag(float x, qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    bool CommitPluginStringEdit(qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    void CancelPluginStringEdit() noexcept;
    bool HandlePluginListKeyDown(uint32_t vk, uint8_t mods, qv::core::AppConfig& cfg,
                                 SettingsActionResult& out) noexcept;
    bool HandlePluginDropdownWheel(float delta_y, float dpi, SettingsActionResult& out) noexcept;
    void ClearPluginPopupState() noexcept;
    std::string_view ResolveExtHotkeyActionId(int32_t schema_idx) const noexcept;
    void AppendExtHotkeyLayoutRows(bool searching, std::string_view query, float dpi_scale, float& y_cur) noexcept;
    void EmitExtHotkeyRow(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok, const LayoutRow& lr, const qv::core::AppConfig& cfg) noexcept;
    void HandleExtHotkeyRowClick(float x, float y, const LayoutRow& lr, qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept;
    std::string_view WheelOptionLabelAt(Language lang, int32_t idx) const noexcept;
    std::string_view FindExtCommandLabel(std::string_view action_key) const noexcept;
    std::string_view FindExtCommandIcon(std::string_view action_key) const noexcept;
    int32_t FindWheelOptionIndexEx(std::string_view action_key) const noexcept;

    struct ExtBindableCmd {
        std::string command_id{};
        std::string title_utf8{};
        std::string icon_id{};
    };
    std::vector<ExtBindableCmd> ext_bindable_cmds_{};

    struct CachedHotkeyRow {
        int32_t schema_idx = -1;
        uint8_t count = 0u;
        Rect    chip_rects[4]{};
        Rect    add_rect{};
    };
    struct CachedGestureRow {
        int32_t rule_idx = -1;
        Rect    row_rect{};
        Rect    cells[6]{}; // 0=mod1, 1=mod2, 2=trig, 3=act, 4=del, 5=add_mod(+)
    };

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
    Rect            controls_subtab_rect_{};
    Rect            content_rect_{};
    Rect            scrollbar_rect_{};
    Rect            section_rects_[static_cast<size_t>(SettingsSection::Count)]{};
    bool            sidebar_collapsed_ = false;
    int32_t         controls_subtab_ = 0; // 0=Mouse Gestures, 1=Radial Wheel, 2=Shortcuts, 3=Behavior
    int32_t         hover_controls_subtab_ = -1;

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
    int32_t         dropdown_scroll_off_ = 0;
    int32_t         inline_edit_idx_ = -1;
    Rect            inline_edit_rect_{};
    int32_t         hover_wheel_sector_ = -1;
    int32_t         open_wheel_slot_ = -1;
    float           wheel_center_x_ = 0.0f;
    float           wheel_center_y_ = 0.0f;
    float           wheel_inner_r_ = 0.0f;
    float           wheel_outer_r_ = 0.0f;
    uint32_t        wheel_sector_count_ = 4u;
    int32_t         capturing_hotkey_schema_ = -1;
    int32_t         conflict_schema_ = -1;
    int32_t         hover_hotkey_chip_idx_ = -2; // -2=none, -1=add(+), 0..3=binding chip
    std::vector<CachedHotkeyRow>  hk_row_cache_{};
    std::vector<CachedGestureRow> gesture_row_cache_{};
    int32_t         hover_gesture_bar_btn_ = -1; // 0=preset, 1=reset, 2=add
    int32_t         hover_gesture_rule_ = -1;
    int32_t         hover_gesture_col_ = -1;     // 0=mod1, 1=mod2, 2=trig, 3=act, 4=del, 5=add_mod
    bool            open_gesture_preset_dd_ = false;
    int32_t         open_gesture_rule_ = -1;
    int32_t         open_gesture_col_ = -1;      // 0..3 or 5=add_mod
    Rect            gesture_anchor_rect_{};
    Rect            gesture_list_rect_{};

    uint64_t        last_anim_ms_ = 0u;
    float           sb_lens_cy_ = 0.0f;
    float           sb_lens_vy_ = 0.0f;
    float           sb_lens_alpha_ = 0.0f;
    bool            sb_lens_init_ = false;
    float           sb_ripple_t_ = 1.0f;
    float           sb_ripple_xy_[2] = {};
    float           ctrl_ripple_t_ = 1.0f;
    float           ctrl_ripple_xy_[2] = {};

    struct PluginCardState {
        std::string                              plugin_id{};
        bool                                     expanded = false;
        uint8_t                                  expanded_desc_lines = 1u;
        float                                    expanded_desc_wrap_w = 0.0f;
        std::vector<qv::core::PluginParamReflect> params{};
        Rect                                     header_rect{};
        Rect                                     enable_rect{};
        std::vector<Rect>                        ctrl_rects{};
        std::vector<Rect>                        info_rects{};
        std::vector<Rect>                        reset_rects{};
    };
    void PopulatePluginCardParams(PluginCardState& cs, Language lang) noexcept;
    static float ReadPluginParamNum(const qv::core::AppConfig& cfg,
                                    std::string_view plugin_id,
                                    const qv::core::PluginParamReflect& pr) noexcept;
    static void WritePluginParamNum(qv::core::AppConfig& cfg,
                                    qv::core::IPluginHost* host,
                                    std::string_view plugin_id,
                                    const qv::core::PluginParamReflect& pr,
                                    float val) noexcept;
    static bool IsPluginParamModified(const qv::core::AppConfig& cfg,
                                      std::string_view plugin_id,
                                      const qv::core::PluginParamReflect& pr) noexcept;
    static void ResetPluginParamToDefault(qv::core::AppConfig& cfg,
                                          qv::core::IPluginHost* host,
                                          std::string_view plugin_id,
                                          const qv::core::PluginParamReflect& pr) noexcept;
    qv::core::IPluginHost*       plugin_host_ = nullptr;
    std::vector<PluginCardState> plugin_cards_{};
    Rect                         pl_open_dir_rect_{};
    Rect                         pl_rescan_rect_{};
    int32_t                      hover_pl_bar_btn_ = -1; // 0=open_dir, 1=rescan
    int32_t                      hover_pl_card_ = -1;
    int32_t                      hover_pl_param_ = -1;
    int32_t                      hover_pl_info_card_ = -1;
    int32_t                      hover_pl_info_param_ = -1;
    int32_t                      hover_pl_reset_card_ = -1;
    int32_t                      hover_pl_reset_param_ = -1;
    int8_t                       hover_pl_slider_sub_ = 0; // 0=none, 1=left<, 2=body, 3=right>
    int32_t                      drag_pl_card_ = -1;
    int32_t                      drag_pl_param_ = -1;
    Rect                         drag_pl_rect_{};
    int32_t                      open_pl_enum_card_ = -1;
    int32_t                      open_pl_enum_param_ = -1;
    Rect                         pl_enum_anchor_{};
    int32_t                      edit_pl_card_ = -1;
    int32_t                      edit_pl_param_ = -1;
    Rect                         edit_pl_rect_{};
    TextField                    plugin_str_field_{};
};

} // namespace qv::ui
