#pragma once
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace qv::ui {

enum class OsdAnchor : uint8_t {
    Bottom = 0,
    Top    = 1,
    TopRight = 2
};

// Liquid-glass OSD capsule with dual-stack priority:
// - Transient toast (default 1000ms auto-dismiss) overrides persistent background task
// - When transient expires, persistent task seamlessly resumes display
// - Supports bottom thin ScrubBar progress, "★" accent tinting, and light-theme text inversion
class HudOsd {
public:
    static constexpr uint64_t kDefaultTransientMs = 1000u;

    void SetEnabled(bool enabled) noexcept;
    bool IsEnabled() const noexcept { return enabled_; }

    void SetAnchor(OsdAnchor anchor) noexcept { anchor_ = anchor; }
    OsdAnchor Anchor() const noexcept { return anchor_; }

    // Shows a transient OSD message (overrides persistent task until expiry).
    // When show_osd is disabled, non-critical messages are suppressed; critical warnings still display.
    void ShowTransient(std::string_view text_utf8,
                       uint64_t now_ms,
                       uint64_t duration_ms = kDefaultTransientMs,
                       float progress_01 = -1.0f,
                       bool critical = false);

    // Sets/updates a persistent background task (e.g. Titan decode / AI SR progress).
    void SetPersistentTask(std::string_view text_utf8, float progress_01 = -1.0f);
    void ClearPersistentTask() noexcept;
    void ClearAll() noexcept;

    // Advances expiration & fade state. Returns true while visible or animating.
    bool Update(uint64_t now_ms) noexcept;

    // Queries currently active text & progress (transient takes priority over persistent).
    bool HasActiveContent() const noexcept;
    std::string_view ActiveText() const noexcept;
    float ActiveProgress() const noexcept;
    bool IsShowingTransient() const noexcept { return transient_active_; }
    bool IsVisible() const noexcept { return (enabled_ || transient_critical_) && HasActiveContent() && opacity_ > 0.005f; }

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float viewport_w_px,
              float viewport_h_px,
              bool toolbar_visible) noexcept;

    Rect LastPillRect() const noexcept { return last_pill_rect_; }

private:
    bool        enabled_ = true;
    OsdAnchor   anchor_ = OsdAnchor::Bottom;
    Rect        last_pill_rect_{};

    bool        transient_active_ = false;
    bool        transient_critical_ = false;
    std::string transient_text_;
    float       transient_progress_ = -1.0f;
    uint64_t    transient_expire_ms_ = 0;

    bool        persistent_active_ = false;
    std::string persistent_text_;
    float       persistent_progress_ = -1.0f;

    float       opacity_ = 0.0f;
};

} // namespace qv::ui
