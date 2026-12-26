#pragma once
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace qv::ui {

struct ModalActionResult {
    bool consumed = false;
    bool needs_redraw = false;
    bool closed = false;
    bool confirmed = false;
};

// Reusable AmbientCloud confirmation dialog (no std::function; uses C callback + void* ctx).
class ConfirmDialogView {
public:
    static constexpr float kMaxWidthDp = 380.0f;
    static constexpr float kHeightDp = 176.0f;

    using ResultCallback = void (*)(void* ctx, bool confirmed);

    struct OpenDesc {
        std::string_view title_utf8{};
        std::string_view message_utf8{};
        std::string_view confirm_label_utf8{}; // Empty -> Common_Confirm
        std::string_view cancel_label_utf8{};  // Empty -> Common_Cancel
        bool             danger = false;
        ResultCallback   on_result = nullptr;
        void*            user_ctx = nullptr;
    };

    void Open(const OpenDesc& desc);
    void Dismiss(bool confirmed) noexcept;
    bool IsOpen() const noexcept { return open_; }
    bool IsDanger() const noexcept { return danger_; }
    std::string_view Title() const noexcept { return title_utf8_; }
    std::string_view Message() const noexcept { return message_utf8_; }

    Rect ComputePanelRect(float viewport_w_px, float viewport_h_px, float dpi_scale) const noexcept;

    ModalActionResult OnPointerMove(float x_px, float y_px,
                                    float viewport_w_px, float viewport_h_px,
                                    float dpi_scale) noexcept;
    ModalActionResult OnPointerDown(float x_px, float y_px,
                                    float viewport_w_px, float viewport_h_px,
                                    float dpi_scale) noexcept;
    ModalActionResult OnKeyDown(uint32_t vk_code) noexcept;
    void OnPointerLeave() noexcept;

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float viewport_w_px,
              float viewport_h_px) noexcept;

private:
    void ComputeButtonRects(const Rect& panel_rect, float dpi_scale,
                            Rect& out_cancel, Rect& out_confirm) const noexcept;

    bool           open_ = false;
    bool           danger_ = false;
    bool           hover_cancel_ = false;
    bool           hover_confirm_ = false;
    std::string    title_utf8_;
    std::string    message_utf8_;
    std::string    confirm_label_utf8_;
    std::string    cancel_label_utf8_;
    ResultCallback on_result_ = nullptr;
    void*          user_ctx_ = nullptr;
};

} // namespace qv::ui
