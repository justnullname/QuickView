#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include "ItemOrderConfig.h"

namespace QuickView {

constexpr uint8_t kMaxContextTopActions = 4;

// Stable integer IDs for all top-level main context menu entries (persisted in INI CSV).
// Single-command items can live in either the top action bar (0..4) or the main vertical list.
// Submenus are atomic top-level entries restricted to the vertical list.
// IMPORTANT: Append-only; never renumber existing values.
enum class ContextMenuItemId : uint8_t {
    Open = 1,
    Rename = 2,
    Edit = 3,
    Delete = 4,
    OpenWith = 5,
    CopyPixels = 6,
    CopyFile = 7,
    CopyPath = 8,
    Crop = 9,
    SuperResolution = 10,
    AiAction = 11,
    OcrText = 12,
    IndexerRelated = 13,
    SaveAs = 14,
    ShowInExplorer = 15,
    OpenFolder = 16,
    Print = 17,
    Undo = 18,
    Transform = 19,
    View = 20,
    ColorSpace = 21,
    SoftProof = 22,
    Wallpaper = 23,
    FixExtension = 24,
    SortBy = 25,
    NavOrder = 26,
    Settings = 27,
    Exit = 28,
    Count
};

static_assert(static_cast<size_t>(ContextMenuItemId::Count) <= kMaxOrderedItems);

constexpr bool IsContextMenuSubmenu(ContextMenuItemId id) noexcept {
    using ID = ContextMenuItemId;
    switch (id) {
    case ID::IndexerRelated:
    case ID::Transform:
    case ID::View:
    case ID::ColorSpace:
    case ID::SoftProof:
    case ID::Wallpaper:
    case ID::SortBy:
    case ID::NavOrder:
        return true;
    default:
        return false;
    }
}

// Only single-command entries can be placed in the top quick-action bar.
constexpr bool CanBeContextTopAction(ContextMenuItemId id) noexcept {
    return !IsContextMenuSubmenu(id);
}

constexpr uint64_t ContextMenuRequiredMask() noexcept {
    // Protect Settings so users can never lock themselves out of configuration.
    return OrderedItemBit(static_cast<uint8_t>(ContextMenuItemId::Settings));
}

constexpr bool IsContextMenuItemRequired(ContextMenuItemId id) noexcept {
    return (ContextMenuRequiredMask() & OrderedItemBit(static_cast<uint8_t>(id))) != 0;
}

inline std::span<const uint8_t> GetDefaultContextMenuItemOrder() noexcept {
    using ID = ContextMenuItemId;
    static constexpr uint8_t kDefault[] = {
        static_cast<uint8_t>(ID::Open),
        static_cast<uint8_t>(ID::Rename),
        static_cast<uint8_t>(ID::Edit),
        static_cast<uint8_t>(ID::Delete),
        static_cast<uint8_t>(ID::OpenWith),
        static_cast<uint8_t>(ID::CopyPixels),
        static_cast<uint8_t>(ID::CopyFile),
        static_cast<uint8_t>(ID::CopyPath),
        static_cast<uint8_t>(ID::Crop),
        static_cast<uint8_t>(ID::SuperResolution),
        static_cast<uint8_t>(ID::AiAction),
        static_cast<uint8_t>(ID::OcrText),
        static_cast<uint8_t>(ID::IndexerRelated),
        static_cast<uint8_t>(ID::SaveAs),
        static_cast<uint8_t>(ID::ShowInExplorer),
        static_cast<uint8_t>(ID::OpenFolder),
        static_cast<uint8_t>(ID::Print),
        static_cast<uint8_t>(ID::Undo),
        static_cast<uint8_t>(ID::Transform),
        static_cast<uint8_t>(ID::View),
        static_cast<uint8_t>(ID::ColorSpace),
        static_cast<uint8_t>(ID::SoftProof),
        static_cast<uint8_t>(ID::Wallpaper),
        static_cast<uint8_t>(ID::FixExtension),
        static_cast<uint8_t>(ID::SortBy),
        static_cast<uint8_t>(ID::NavOrder),
        static_cast<uint8_t>(ID::Settings),
        static_cast<uint8_t>(ID::Exit),
    };
    return kDefault;
}

// Unified DOD context menu layout:
// - items.order[0 .. topCount-1]           : visible top quick-action bar (0..4 non-submenu entries)
// - items.order[topCount .. visCount-1]    : visible vertical menu rows
// - items.order[visCount .. count-1]       : hidden entries
struct ContextMenuLayoutConfig {
    OrderedItemList items{};
    uint8_t topCount = kMaxContextTopActions;

    ContextMenuLayoutConfig() noexcept {
        ResetAll();
    }

    void ResetAll() noexcept {
        items.ResetToDefault(GetDefaultContextMenuItemOrder());
        topCount = kMaxContextTopActions;
    }

    bool IsDefault() const noexcept {
        return topCount == kMaxContextTopActions &&
               items.IsDefault(GetDefaultContextMenuItemOrder());
    }

    void ClampTopInvariant() noexcept {
        const uint8_t vis = items.VisibleCount();
        if (topCount > kMaxContextTopActions) topCount = kMaxContextTopActions;
        if (topCount > vis) topCount = vis;
        // Demote any invalid submenu entries out of the top slice stably.
        uint8_t validTop = 0;
        for (uint8_t i = 0; i < topCount; ++i) {
            const auto id = static_cast<ContextMenuItemId>(items.order[i]);
            if (CanBeContextTopAction(id)) {
                if (i != validTop) {
                    const uint8_t v = items.order[i];
                    for (uint8_t k = i; k > validTop; --k) items.order[k] = items.order[k - 1];
                    items.order[validTop] = v;
                }
                ++validTop;
            }
        }
        topCount = validTop;
    }

    bool ToggleAt(uint8_t idx) noexcept {
        if (idx >= items.count) return false;
        const bool wasTop = (idx < topCount);
        if (!items.ToggleAt(idx, ContextMenuRequiredMask(), 1)) {
            return false;
        }
        if (wasTop && topCount > 0) {
            --topCount;
        }
        ClampTopInvariant();
        return true;
    }

    // Move item from `fromIdx` (0..count-1) to either top bar (`toTop=true`, `targetIdx` in 0..topCount)
    // or vertical list (`toTop=false`, `targetIdx` in topCount..count, `toHidden` selects visible/hidden section).
    bool Move(uint8_t fromIdx, uint8_t targetIdx, bool toTop, bool toHidden) noexcept {
        if (fromIdx >= items.count) return false;
        const auto id = static_cast<ContextMenuItemId>(items.order[fromIdx]);
        const bool fromTop = (fromIdx < topCount);

        if (toTop) {
            if (!CanBeContextTopAction(id)) return false;
            if (fromTop) {
                const uint8_t clampedTarget = (targetIdx > topCount) ? topCount : targetIdx;
                return items.MoveAndSetHidden(fromIdx, clampedTarget, false, ContextMenuRequiredMask(), 1);
            }
            // Promote from body/hidden into the top bar; if already at 4, place in [0..3] and overflow old 4th to body[0].
            const uint8_t maxSlot = (topCount < kMaxContextTopActions) ? topCount : static_cast<uint8_t>(kMaxContextTopActions - 1);
            const uint8_t clampedTarget = (targetIdx > maxSlot) ? maxSlot : targetIdx;
            const bool moved = items.MoveAndSetHidden(fromIdx, clampedTarget, false, ContextMenuRequiredMask(), 1);
            if (topCount < kMaxContextTopActions) {
                ++topCount;
                ClampTopInvariant();
                return true;
            }
            ClampTopInvariant();
            return moved;
        }

        // Moving into body visible or hidden section
        if (fromTop) {
            const uint64_t bit = OrderedItemBit(static_cast<uint8_t>(id));
            if (toHidden && ((ContextMenuRequiredMask() & bit) != 0 || items.VisibleCount() <= 1)) {
                return false;
            }
            const uint8_t minTarget = topCount;
            const uint8_t adjTarget = (targetIdx < minTarget) ? minTarget : targetIdx;
            (void)items.MoveAndSetHidden(fromIdx, adjTarget, toHidden, ContextMenuRequiredMask(), 1);
            --topCount;
            ClampTopInvariant();
            return true; // Demoting from top to body[0] always reduces topCount
        }

        const uint8_t adjTarget = (targetIdx < topCount) ? topCount : targetIdx;
        return items.MoveAndSetHidden(fromIdx, adjTarget, toHidden, ContextMenuRequiredMask(), 1);
    }

    std::wstring SerializeItems() const {
        if (IsDefault()) return {};
        return items.Serialize(GetDefaultContextMenuItemOrder());
    }

    void Deserialize(int savedTopCount, std::wstring_view csv) noexcept {
        items.Deserialize(GetDefaultContextMenuItemOrder(), ContextMenuRequiredMask(), 1, csv);
        if (savedTopCount < 0) {
            topCount = kMaxContextTopActions;
        } else {
            topCount = static_cast<uint8_t>(savedTopCount > kMaxContextTopActions ? kMaxContextTopActions : savedTopCount);
        }
        ClampTopInvariant();
    }
};

} // namespace QuickView
