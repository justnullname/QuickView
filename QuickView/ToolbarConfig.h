#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include "ToolbarVisibility.h"

namespace QuickView {

enum class ToolbarMode : uint8_t {
    Standard = 0,
    ComicBook = 1,
    Compare = 2,
    Animation = 3,
    Slideshow = 4,
    Overlay = 5,
    Crop = 6,
    Ocr = 7,
    Count
};

constexpr size_t kToolbarModeCount = static_cast<size_t>(ToolbarMode::Count);
constexpr uint8_t kMaxToolbarButtonsPerMode = 24;

constexpr uint64_t ToolbarButtonBit(ToolbarButtonID id) noexcept {
    const auto idx = static_cast<unsigned>(id);
    return (idx < 64u) ? (1ULL << idx) : 0ULL;
}

// CompareZoomIn acts as the anchor for the composite [ZoomIn + Step% + ZoomOut] group
// in Compare and Overlay modes so it is moved and hidden as a single atomic unit.
constexpr bool IsToolbarZoomGroupMode(ToolbarMode mode) noexcept {
    return mode == ToolbarMode::Compare || mode == ToolbarMode::Overlay;
}

constexpr bool IsToolbarZoomGroupAnchor(ToolbarMode mode, ToolbarButtonID id) noexcept {
    return IsToolbarZoomGroupMode(mode) && id == ToolbarButtonID::CompareZoomIn;
}

// Required buttons per mode: can be reordered, cannot be hidden.
constexpr uint64_t GetToolbarRequiredMask(ToolbarMode mode) noexcept {
    switch (mode) {
    case ToolbarMode::Compare:
        return ToolbarButtonBit(ToolbarButtonID::CompareExit);
    case ToolbarMode::Animation:
        return ToolbarButtonBit(ToolbarButtonID::AnimPlayPause);
    case ToolbarMode::Slideshow:
        return ToolbarButtonBit(ToolbarButtonID::SlideshowExit);
    case ToolbarMode::Overlay:
        return ToolbarButtonBit(ToolbarButtonID::OverlayExit);
    case ToolbarMode::Crop:
        return ToolbarButtonBit(ToolbarButtonID::CropApply) |
               ToolbarButtonBit(ToolbarButtonID::CropCancel);
    case ToolbarMode::Ocr:
        return ToolbarButtonBit(ToolbarButtonID::OcrExit);
    default:
        return 0ULL;
    }
}

constexpr bool IsToolbarButtonRequired(ToolbarMode mode, ToolbarButtonID id) noexcept {
    return (GetToolbarRequiredMask(mode) & ToolbarButtonBit(id)) != 0;
}

// Default button order for each mode (CompareZoomOut omitted because CompareZoomIn anchors the composite zoom group).
inline std::span<const ToolbarButtonID> GetDefaultToolbarOrder(ToolbarMode mode) noexcept {
    using ID = ToolbarButtonID;
    static constexpr ID kStandard[] = {
        ID::Prev, ID::Next, ID::RotateL, ID::RotateR, ID::FlipH,
        ID::LockSize, ID::BookMode, ID::Gallery, ID::Exif, ID::Ocr,
        ID::RawToggle, ID::FixExtension, ID::GamutWarning,
        ID::CompareToggle, ID::IndexerRelated, ID::CropSave, ID::Pin
    };
    static constexpr ID kComicBook[] = {
        ID::Prev, ID::Next, ID::RotateL, ID::RotateR, ID::BookMode,
        ID::Gallery, ID::Exif, ID::Ocr, ID::CompareToggle, ID::Pin
    };
    static constexpr ID kCompare[] = {
        ID::CompareOpen, ID::CompareSwap, ID::CompareLayout, ID::CompareInfo,
        ID::CompareRawToggle, ID::CompareDelete, ID::CompareZoomIn,
        ID::CompareSyncZoom, ID::CompareSyncPan, ID::CompareSave,
        ID::AnimPlayPause, ID::CompareExit, ID::Pin
    };
    static constexpr ID kAnimation[] = {
        ID::Prev, ID::Next, ID::LockSize, ID::Exif,
        ID::AnimPrevFrame, ID::AnimPlayPause, ID::AnimNextFrame,
        ID::AnimDirtyRect, ID::Pin
    };
    static constexpr ID kSlideshow[] = {
        ID::Gallery, ID::Exif, ID::AnimPrevFrame, ID::AnimPlayPause,
        ID::AnimNextFrame, ID::SlideshowImmersiveToggle, ID::SlideshowExit, ID::Pin
    };
    static constexpr ID kOverlay[] = {
        ID::LockSize, ID::CompareZoomIn, ID::OverlayAlphaUp,
        ID::OverlayAlphaDown, ID::OverlayPassthrough, ID::OverlayExit, ID::Pin
    };
    static constexpr ID kCrop[] = {
        ID::RotateL, ID::RotateR, ID::FlipH,
        ID::CropCopy, ID::CropSave, ID::CropApply, ID::CropCancel
    };
    static constexpr ID kOcr[] = {
        ID::OcrCopy, ID::OcrSelectAll, ID::OcrExit, ID::Pin
    };

    switch (mode) {
    case ToolbarMode::Standard:  return kStandard;
    case ToolbarMode::ComicBook: return kComicBook;
    case ToolbarMode::Compare:   return kCompare;
    case ToolbarMode::Animation: return kAnimation;
    case ToolbarMode::Slideshow: return kSlideshow;
    case ToolbarMode::Overlay:   return kOverlay;
    case ToolbarMode::Crop:      return kCrop;
    case ToolbarMode::Ocr:       return kOcr;
    default:                     return kStandard;
    }
}

// Compact DOD layout for a single toolbar mode.
// Invariant: order[0 .. visibleCount-1] are visible, order[visibleCount .. count-1] are hidden.
struct ToolbarModeLayout {
    uint8_t order[kMaxToolbarButtonsPerMode]{};
    uint8_t count = 0;
    uint64_t hiddenMask = 0;

    bool IsHidden(ToolbarButtonID id) const noexcept {
        return (hiddenMask & ToolbarButtonBit(id)) != 0;
    }

    uint8_t VisibleCount() const noexcept {
        uint8_t n = 0;
        for (uint8_t i = 0; i < count; ++i) {
            if (!IsHidden(static_cast<ToolbarButtonID>(order[i]))) {
                ++n;
            }
        }
        return n;
    }

    void ResetToDefault(ToolbarMode mode) noexcept {
        const auto def = GetDefaultToolbarOrder(mode);
        count = 0;
        hiddenMask = 0;
        for (const ToolbarButtonID id : def) {
            if (count < kMaxToolbarButtonsPerMode) {
                order[count++] = static_cast<uint8_t>(id);
            }
        }
    }

    bool IsDefault(ToolbarMode mode) const noexcept {
        if (hiddenMask != 0) return false;
        const auto def = GetDefaultToolbarOrder(mode);
        if (count != def.size()) return false;
        for (size_t i = 0; i < def.size(); ++i) {
            if (order[i] != static_cast<uint8_t>(def[i])) return false;
        }
        return true;
    }

    // Partition order[] stably so all visible items precede all hidden items.
    void NormalizePartition() noexcept {
        uint8_t tmp[kMaxToolbarButtonsPerMode]{};
        uint8_t out = 0;
        for (uint8_t i = 0; i < count; ++i) {
            if (!IsHidden(static_cast<ToolbarButtonID>(order[i]))) {
                tmp[out++] = order[i];
            }
        }
        for (uint8_t i = 0; i < count; ++i) {
            if (IsHidden(static_cast<ToolbarButtonID>(order[i]))) {
                tmp[out++] = order[i];
            }
        }
        std::memcpy(order, tmp, count);
    }

    // Toggle visibility of item at index `idx`. Returns true if state changed.
    bool ToggleAt(ToolbarMode mode, uint8_t idx) noexcept {
        if (idx >= count) return false;
        const auto id = static_cast<ToolbarButtonID>(order[idx]);
        const uint64_t bit = ToolbarButtonBit(id);
        if (hiddenMask & bit) {
            // Unhide: move to end of visible section
            hiddenMask &= ~bit;
            const uint8_t visCount = VisibleCount() - 1; // Previous visible count
            const uint8_t val = order[idx];
            for (uint8_t i = idx; i > visCount; --i) {
                order[i] = order[i - 1];
            }
            order[visCount] = val;
            return true;
        }
        // Hide: block if required or if it is the last visible button
        if (IsToolbarButtonRequired(mode, id)) return false;
        if (VisibleCount() <= 1) return false;
        hiddenMask |= bit;
        // Move to end of order[] (end of hidden section)
        const uint8_t val = order[idx];
        for (uint8_t i = idx; i + 1 < count; ++i) {
            order[i] = order[i + 1];
        }
        order[count - 1] = val;
        return true;
    }

    // Move item at `fromIdx` to `targetIdx` (0..count) and set hidden state `makeHidden`.
    // Returns true if order or visibility changed.
    bool MoveAndSetHidden(ToolbarMode mode, uint8_t fromIdx, uint8_t targetIdx, bool makeHidden) noexcept {
        if (fromIdx >= count) return false;
        const auto id = static_cast<ToolbarButtonID>(order[fromIdx]);
        const uint64_t bit = ToolbarButtonBit(id);
        const bool wasHidden = (hiddenMask & bit) != 0;

        if (makeHidden && !wasHidden) {
            if (IsToolbarButtonRequired(mode, id) || VisibleCount() <= 1) {
                return false;
            }
        }

        const uint8_t val = order[fromIdx];
        uint8_t dst = (targetIdx > count) ? count : targetIdx;
        if (dst > fromIdx) {
            --dst;
        }
        if (dst >= count) {
            dst = count - 1;
        }

        if (dst == fromIdx && makeHidden == wasHidden) {
            return false;
        }

        if (dst < fromIdx) {
            for (uint8_t i = fromIdx; i > dst; --i) {
                order[i] = order[i - 1];
            }
        } else if (dst > fromIdx) {
            for (uint8_t i = fromIdx; i < dst; ++i) {
                order[i] = order[i + 1];
            }
        }
        order[dst] = val;

        if (makeHidden) {
            hiddenMask |= bit;
        } else {
            hiddenMask &= ~bit;
        }
        NormalizePartition();
        return true;
    }

    // Compact integer CSV: positive = visible, negative = hidden. Empty string if default.
    std::wstring Serialize(ToolbarMode mode) const {
        if (IsDefault(mode)) return {};
        std::wstring out;
        out.reserve(count * 4);
        for (uint8_t i = 0; i < count; ++i) {
            if (i > 0) out.push_back(L',');
            const uint8_t raw = order[i];
            if (IsHidden(static_cast<ToolbarButtonID>(raw))) out.push_back(L'-');
            if (raw >= 100) out.push_back(static_cast<wchar_t>(L'0' + (raw / 100)));
            if (raw >= 10)  out.push_back(static_cast<wchar_t>(L'0' + ((raw / 10) % 10)));
            out.push_back(static_cast<wchar_t>(L'0' + (raw % 10)));
        }
        return out;
    }

    // Parse compact integer CSV with forward-compatible completion for newly added buttons.
    void Deserialize(ToolbarMode mode, std::wstring_view csv) noexcept {
        ResetToDefault(mode);
        if (csv.empty()) return;

        const auto def = GetDefaultToolbarOrder(mode);
        uint64_t validMask = 0;
        for (const ToolbarButtonID id : def) {
            validMask |= ToolbarButtonBit(id);
        }
        const uint64_t reqMask = GetToolbarRequiredMask(mode);

        uint8_t parsed[kMaxToolbarButtonsPerMode]{};
        uint8_t parsedCount = 0;
        uint64_t seenMask = 0;
        uint64_t parsedHidden = 0;

        size_t pos = 0;
        while (pos < csv.size() && parsedCount < kMaxToolbarButtonsPerMode) {
            while (pos < csv.size() && (csv[pos] == L' ' || csv[pos] == L',')) ++pos;
            if (pos >= csv.size()) break;

            bool neg = false;
            if (csv[pos] == L'-') {
                neg = true;
                ++pos;
            }
            int val = 0;
            bool hasDigit = false;
            while (pos < csv.size() && csv[pos] >= L'0' && csv[pos] <= L'9') {
                val = val * 10 + (csv[pos] - L'0');
                hasDigit = true;
                ++pos;
            }
            while (pos < csv.size() && csv[pos] != L',') ++pos;

            if (!hasDigit || val <= 0 || val >= static_cast<int>(ToolbarButtonID::Count)) continue;
            const auto id = static_cast<ToolbarButtonID>(val);
            const uint64_t bit = ToolbarButtonBit(id);
            if ((validMask & bit) == 0 || (seenMask & bit) != 0) continue;

            seenMask |= bit;
            parsed[parsedCount++] = static_cast<uint8_t>(id);
            if (neg && (reqMask & bit) == 0) {
                parsedHidden |= bit;
            }
        }

        // Forward compatibility: append any new default buttons not present in old config as visible.
        for (const ToolbarButtonID id : def) {
            const uint64_t bit = ToolbarButtonBit(id);
            if ((seenMask & bit) == 0 && parsedCount < kMaxToolbarButtonsPerMode) {
                parsed[parsedCount++] = static_cast<uint8_t>(id);
            }
        }

        if (parsedCount == 0) return;

        // Guard: ensure at least 1 button remains visible.
        bool anyVisible = false;
        for (uint8_t i = 0; i < parsedCount; ++i) {
            if ((parsedHidden & ToolbarButtonBit(static_cast<ToolbarButtonID>(parsed[i]))) == 0) {
                anyVisible = true;
                break;
            }
        }
        if (!anyVisible) {
            parsedHidden &= ~ToolbarButtonBit(static_cast<ToolbarButtonID>(parsed[0]));
        }

        std::memcpy(order, parsed, parsedCount);
        count = parsedCount;
        hiddenMask = parsedHidden;
        NormalizePartition();
    }
};

struct ToolbarLayoutConfig {
    std::array<ToolbarModeLayout, kToolbarModeCount> modes{};

    ToolbarLayoutConfig() noexcept {
        ResetAll();
    }

    void ResetAll() noexcept {
        for (size_t i = 0; i < kToolbarModeCount; ++i) {
            modes[i].ResetToDefault(static_cast<ToolbarMode>(i));
        }
    }

    void ResetMode(ToolbarMode mode) noexcept {
        modes[static_cast<size_t>(mode)].ResetToDefault(mode);
    }

    ToolbarModeLayout& Get(ToolbarMode mode) noexcept {
        return modes[static_cast<size_t>(mode)];
    }

    const ToolbarModeLayout& Get(ToolbarMode mode) const noexcept {
        return modes[static_cast<size_t>(mode)];
    }
};

} // namespace QuickView
