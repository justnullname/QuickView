#pragma once
#include "qv_core/file_navigator.h"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core {

enum class PairVerifyMode : uint8_t {
    FilenameOnly = 0, // Fold by exact stem only
    Relaxed      = 1, // Unfold only when both have timestamps and they disagree
    Strict       = 2  // Require both timestamps present and matching
};

enum class PairMultiMatchMode : uint8_t {
    StrictSingle = 0, // Fold only when exactly 1 rendered + 1 RAW share the stem
    PriorityBest = 1  // Pick highest-priority rendered extension + first RAW
};

struct RawPairingPolicy {
    bool               enabled = true;
    PairVerifyMode     verify_mode = PairVerifyMode::Relaxed;
    PairMultiMatchMode multi_match = PairMultiMatchMode::PriorityBest;
    // Ordered list of rendered extensions (lowercase with dot, e.g. ".jpg"), or "*" for any non-RAW.
    std::vector<std::string> rendered_exts = {".jpg", ".jpeg", ".heic", ".heif", ".hif"};

    static RawPairingPolicy Default() { return RawPairingPolicy{}; }
    static RawPairingPolicy FromExtensionCsv(std::string_view csv_utf8,
                                             PairVerifyMode verify = PairVerifyMode::Relaxed,
                                             PairMultiMatchMode multi = PairMultiMatchMode::PriorityBest);
};

struct PairedRawRecord {
    std::string rendered_path_utf8;
    std::string raw_path_utf8;
    std::string raw_ext_badge; // e.g. "+CR2"
};

struct RawPairingResult {
    // Remaining visible items after folding RAW siblings behind rendered siblings.
    std::vector<NavItem>         visible_items;
    // Paired records mapping rendered item -> folded RAW sibling.
    std::vector<PairedRawRecord> pairs;

    // Resolves a folded RAW path back to its rendered sibling path (empty if not folded).
    std::string_view ResolveFoldedRawToRendered(std::string_view raw_path_utf8) const noexcept;
    // Finds the paired RAW record for a visible rendered path (nullptr if unpaired).
    const PairedRawRecord* FindPairForRendered(std::string_view rendered_path_utf8) const noexcept;
};

// Pure capture-time verification predicate (0 = timestamp unavailable).
bool VerifyPairCaptureTime(uint64_t rendered_ts, uint64_t raw_ts, PairVerifyMode mode) noexcept;

// Applies RAW+JPEG pairing to a directory item list (disabled automatically for archive virtual paths).
// Optional skip_raw_paths lists RAW paths previously unfolded after background capture-time mismatch.
RawPairingResult ApplyRawJpegPairing(
    std::span<const NavItem> input_items,
    const RawPairingPolicy& policy,
    std::span<const std::string> skip_raw_paths = {});

} // namespace qv::core
