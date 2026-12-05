#pragma once
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

namespace QuickView {

constexpr uint8_t kMaxOrderedItems = 32;

constexpr uint64_t OrderedItemBit(uint8_t id) noexcept {
    return (id < 64u) ? (1ULL << id) : 0ULL;
}

// Compact non-template DOD list for customizable UI item ordering and visibility.
// Invariant: order[0 .. VisibleCount()-1] are visible, order[VisibleCount() .. count-1] are hidden.
struct OrderedItemList {
    uint8_t order[kMaxOrderedItems]{};
    uint8_t count = 0;
    uint64_t hiddenMask = 0;

    bool IsHiddenId(uint8_t id) const noexcept {
        return (hiddenMask & OrderedItemBit(id)) != 0;
    }

    uint8_t VisibleCount() const noexcept {
        uint8_t n = 0;
        for (uint8_t i = 0; i < count; ++i) {
            if (!IsHiddenId(order[i])) {
                ++n;
            }
        }
        return n;
    }

    void ResetToDefault(std::span<const uint8_t> defOrder) noexcept {
        count = 0;
        hiddenMask = 0;
        for (const uint8_t id : defOrder) {
            if (count < kMaxOrderedItems) {
                order[count++] = id;
            }
        }
    }

    bool IsDefault(std::span<const uint8_t> defOrder) const noexcept {
        if (hiddenMask != 0) return false;
        if (count != defOrder.size()) return false;
        for (size_t i = 0; i < defOrder.size(); ++i) {
            if (order[i] != defOrder[i]) return false;
        }
        return true;
    }

    // Partition order[] stably so all visible items precede all hidden items.
    void NormalizePartition() noexcept {
        uint8_t tmp[kMaxOrderedItems]{};
        uint8_t out = 0;
        for (uint8_t i = 0; i < count; ++i) {
            if (!IsHiddenId(order[i])) {
                tmp[out++] = order[i];
            }
        }
        for (uint8_t i = 0; i < count; ++i) {
            if (IsHiddenId(order[i])) {
                tmp[out++] = order[i];
            }
        }
        std::memcpy(order, tmp, count);
    }

    // Toggle visibility of item at index `idx`. Returns true if state changed.
    bool ToggleAt(uint8_t idx, uint64_t reqMask, uint8_t minVisible) noexcept {
        if (idx >= count) return false;
        const uint8_t id = order[idx];
        const uint64_t bit = OrderedItemBit(id);
        const uint8_t prevVis = VisibleCount();
        if (hiddenMask & bit) {
            // Unhide: move to end of visible section
            hiddenMask &= ~bit;
            for (uint8_t i = idx; i > prevVis; --i) {
                order[i] = order[i - 1];
            }
            order[prevVis] = id;
            return true;
        }
        // Hide: block if required or at minimum visible count
        if ((reqMask & bit) != 0) return false;
        if (prevVis <= minVisible) return false;
        hiddenMask |= bit;
        // Move to end of hidden section
        for (uint8_t i = idx; i + 1 < count; ++i) {
            order[i] = order[i + 1];
        }
        order[count - 1] = id;
        return true;
    }

    // Move item at `fromIdx` to `targetIdx` (0..count) and set hidden state `makeHidden`.
    // Returns true if order or visibility changed.
    bool MoveAndSetHidden(uint8_t fromIdx, uint8_t targetIdx, bool makeHidden,
                          uint64_t reqMask, uint8_t minVisible) noexcept {
        if (fromIdx >= count) return false;
        const uint8_t id = order[fromIdx];
        const uint64_t bit = OrderedItemBit(id);
        const bool wasHidden = (hiddenMask & bit) != 0;

        if (makeHidden && !wasHidden) {
            if ((reqMask & bit) != 0 || VisibleCount() <= minVisible) {
                return false;
            }
        }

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
        order[dst] = id;

        if (makeHidden) {
            hiddenMask |= bit;
        } else {
            hiddenMask &= ~bit;
        }
        NormalizePartition();
        return true;
    }

    // Compact integer CSV: positive = visible, negative = hidden. Empty string if default.
    std::wstring Serialize(std::span<const uint8_t> defOrder) const {
        if (IsDefault(defOrder)) return {};
        std::wstring out;
        out.reserve(static_cast<size_t>(count) * 4);
        for (uint8_t i = 0; i < count; ++i) {
            if (i > 0) out.push_back(L',');
            const uint8_t raw = order[i];
            if (IsHiddenId(raw)) out.push_back(L'-');
            if (raw >= 100) out.push_back(static_cast<wchar_t>(L'0' + (raw / 100)));
            if (raw >= 10)  out.push_back(static_cast<wchar_t>(L'0' + ((raw / 10) % 10)));
            out.push_back(static_cast<wchar_t>(L'0' + (raw % 10)));
        }
        return out;
    }

    // Parse compact integer CSV with forward-compatible completion for newly added items.
    void Deserialize(std::span<const uint8_t> defOrder, uint64_t reqMask,
                     uint8_t minVisible, std::wstring_view csv) noexcept {
        ResetToDefault(defOrder);
        if (csv.empty()) return;

        uint64_t validMask = 0;
        for (const uint8_t id : defOrder) {
            validMask |= OrderedItemBit(id);
        }

        uint8_t parsed[kMaxOrderedItems]{};
        uint8_t parsedCount = 0;
        uint64_t seenMask = 0;
        uint64_t parsedHidden = 0;

        size_t pos = 0;
        while (pos < csv.size() && parsedCount < kMaxOrderedItems) {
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
                if (val < 1000) val = val * 10 + (csv[pos] - L'0');
                hasDigit = true;
                ++pos;
            }
            while (pos < csv.size() && csv[pos] != L',') ++pos;

            if (!hasDigit || val <= 0 || val >= 64) continue;
            const uint8_t id = static_cast<uint8_t>(val);
            const uint64_t bit = OrderedItemBit(id);
            if ((validMask & bit) == 0 || (seenMask & bit) != 0) continue;

            seenMask |= bit;
            parsed[parsedCount++] = id;
            if (neg && (reqMask & bit) == 0) {
                parsedHidden |= bit;
            }
        }

        // Forward compatibility: append any new default items not present in old config as visible.
        for (const uint8_t id : defOrder) {
            const uint64_t bit = OrderedItemBit(id);
            if ((seenMask & bit) == 0 && parsedCount < kMaxOrderedItems) {
                parsed[parsedCount++] = id;
            }
        }

        if (parsedCount == 0) return;

        // Guard: ensure at least `minVisible` items remain visible.
        uint8_t visCount = 0;
        for (uint8_t i = 0; i < parsedCount; ++i) {
            if ((parsedHidden & OrderedItemBit(parsed[i])) == 0) {
                ++visCount;
            }
        }
        for (uint8_t i = 0; i < parsedCount && visCount < minVisible; ++i) {
            const uint64_t bit = OrderedItemBit(parsed[i]);
            if (parsedHidden & bit) {
                parsedHidden &= ~bit;
                ++visCount;
            }
        }

        std::memcpy(order, parsed, parsedCount);
        count = parsedCount;
        hiddenMask = parsedHidden;
        NormalizePartition();
    }
};

} // namespace QuickView
