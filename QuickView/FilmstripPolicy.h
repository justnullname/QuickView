#pragma once
#include <cstddef>
#include <cstdint>

namespace QuickView {

enum class FilmstripSuspendReason : uint16_t {
    None = 0,
    Crop = 1 << 0,
    Overlay = 1 << 1,
    Compare = 1 << 2,
    Slideshow = 1 << 3,
    Peek = 1 << 4,
    WindowTooSmall = 1 << 5,
    Settings = 1 << 6,
    Help = 1 << 7,
};

struct FilmstripAutoState {
    static constexpr float kMinLogicalWidth = 360.0f;
    static constexpr float kMinLogicalHeight = 280.0f;

    uint16_t suspendMask = 0;
    bool dismissedByUser = false;
    bool wasPinnedBeforeSuspend = false;
    bool wasVisibleBeforeSuspend = false;

    bool IsSuspended() const noexcept {
        return suspendMask != 0;
    }

    bool HasReason(FilmstripSuspendReason r) const noexcept {
        return (suspendMask & static_cast<uint16_t>(r)) != 0;
    }

    void ClearSavedSuspendState() noexcept {
        wasVisibleBeforeSuspend = false;
        wasPinnedBeforeSuspend = false;
    }

    static bool IsWindowLargeEnough(float clientW, float clientH, float uiScale) noexcept {
        const float s = uiScale > 0.0f ? uiScale : 1.0f;
        return clientW >= kMinLogicalWidth * s && clientH >= kMinLogicalHeight * s;
    }

    bool BeginSuspend(FilmstripSuspendReason reason, bool currentlyVisibleFilmstrip, bool currentlyPinned) noexcept {
        const uint16_t bit = static_cast<uint16_t>(reason);
        if (bit == 0) return false;
        const bool wasSuspended = (suspendMask != 0);
        if (!wasSuspended) {
            wasVisibleBeforeSuspend = currentlyVisibleFilmstrip;
            wasPinnedBeforeSuspend = currentlyPinned;
        }
        suspendMask |= bit;
        return !wasSuspended || currentlyVisibleFilmstrip;
    }

    bool EndSuspend(FilmstripSuspendReason reason, bool alwaysShowConfig, bool& outShouldRestorePinned) noexcept {
        outShouldRestorePinned = false;
        if (!HasReason(reason)) return false;
        suspendMask &= static_cast<uint16_t>(~static_cast<uint16_t>(reason));
        if (suspendMask != 0) return false;

        const bool restore = (wasVisibleBeforeSuspend && wasPinnedBeforeSuspend) ||
                             (alwaysShowConfig && !dismissedByUser);
        wasVisibleBeforeSuspend = false;
        wasPinnedBeforeSuspend = false;
        outShouldRestorePinned = restore;
        return restore;
    }

    bool ShouldAutoShow(bool alwaysShowConfig, bool isPeekMode, bool hasImage, size_t navCount, bool isFullGrid) const noexcept {
        return alwaysShowConfig && !isPeekMode && !IsSuspended() && !dismissedByUser &&
               hasImage && navCount > 0 && !isFullGrid;
    }
};

} // namespace QuickView
