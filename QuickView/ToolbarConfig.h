#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include "ItemOrderConfig.h"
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
constexpr uint8_t kMaxToolbarButtonsPerMode = kMaxOrderedItems;

static_assert(sizeof(ToolbarButtonID) == sizeof(uint8_t));

constexpr uint64_t ToolbarButtonBit(ToolbarButtonID id) noexcept {
    return OrderedItemBit(static_cast<uint8_t>(id));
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
        ID::OcrCopy, ID::OcrSelectAll, ID::OcrFallback, ID::OcrExit, ID::Pin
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

inline std::span<const uint8_t> GetDefaultToolbarOrderBytes(ToolbarMode mode) noexcept {
    const auto def = GetDefaultToolbarOrder(mode);
    return { reinterpret_cast<const uint8_t*>(def.data()), def.size() };
}

// Thin wrapper over shared OrderedItemList preserving existing ToolbarModeLayout API.
struct ToolbarModeLayout : OrderedItemList {
    bool IsHidden(ToolbarButtonID id) const noexcept {
        return IsHiddenId(static_cast<uint8_t>(id));
    }

    void ResetToDefault(ToolbarMode mode) noexcept {
        OrderedItemList::ResetToDefault(GetDefaultToolbarOrderBytes(mode));
    }

    bool IsDefault(ToolbarMode mode) const noexcept {
        return OrderedItemList::IsDefault(GetDefaultToolbarOrderBytes(mode));
    }

    bool ToggleAt(ToolbarMode mode, uint8_t idx) noexcept {
        return OrderedItemList::ToggleAt(idx, GetToolbarRequiredMask(mode), 1);
    }

    bool MoveAndSetHidden(ToolbarMode mode, uint8_t fromIdx, uint8_t targetIdx, bool makeHidden) noexcept {
        return OrderedItemList::MoveAndSetHidden(fromIdx, targetIdx, makeHidden, GetToolbarRequiredMask(mode), 1);
    }

    std::wstring Serialize(ToolbarMode mode) const {
        return OrderedItemList::Serialize(GetDefaultToolbarOrderBytes(mode));
    }

    void Deserialize(ToolbarMode mode, std::wstring_view csv) noexcept {
        OrderedItemList::Deserialize(GetDefaultToolbarOrderBytes(mode), GetToolbarRequiredMask(mode), 1, csv);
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
