#include "qv_core/raw_pairing.h"
#include "qv_core/str_util.h"
#include "qv_core/supported_extensions.h"
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace qv::core {

namespace {

bool IsArchiveVirtualPath(std::string_view path_utf8) noexcept {
    return path_utf8.find('|') != std::string_view::npos;
}

std::string ToLowerAsciiStr(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return out;
}

std::string ToUpperBadge(std::string_view ext_utf8) {
    std::string out;
    out.push_back('+');
    size_t start = (!ext_utf8.empty() && ext_utf8[0] == '.') ? 1u : 0u;
    for (size_t i = start; i < ext_utf8.size(); ++i) {
        const char c = ext_utf8[i];
        out.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
    }
    return out;
}

std::string_view ExtractDirectoryKey(std::string_view full_path_utf8) noexcept {
    const size_t slash = full_path_utf8.find_last_of("/\\");
    return (slash == std::string_view::npos) ? std::string_view{} : full_path_utf8.substr(0u, slash);
}

std::string_view ExtractStemView(std::string_view path_utf8) noexcept {
    const size_t slash = path_utf8.find_last_of("/\\");
    const size_t start = (slash == std::string_view::npos) ? 0u : (slash + 1u);
    const size_t dot = path_utf8.find_last_of('.');
    if (dot == std::string_view::npos || dot <= start) {
        return path_utf8.substr(start);
    }
    return path_utf8.substr(start, dot - start);
}

// Returns rendered extension priority rank (0 = highest), or -1 if not eligible as rendered image.
int RenderedExtRank(std::string_view ext_lower, const RawPairingPolicy& policy) noexcept {
    if (ext_lower.empty() || IsRawExtension(ext_lower) ||
        IsArchiveExtension(ext_lower) || IsDocumentExtension(ext_lower)) {
        return -1;
    }
    for (size_t i = 0; i < policy.rendered_exts.size(); ++i) {
        const std::string& pat = policy.rendered_exts[i];
        if (pat == "*") return static_cast<int>(i);
        if (EqualsIgnoreCaseAscii(pat, ext_lower)) return static_cast<int>(i);
    }
    return -1;
}

bool IsInSkipList(std::string_view path_utf8, std::span<const std::string> skip_list) noexcept {
    for (const auto& s : skip_list) {
        if (EqualsIgnoreCaseAscii(s, path_utf8)) return true;
    }
    return false;
}

} // namespace

RawPairingPolicy RawPairingPolicy::FromExtensionCsv(std::string_view csv_utf8,
                                                    PairVerifyMode verify,
                                                    PairMultiMatchMode multi) {
    RawPairingPolicy p{};
    p.enabled = true;
    p.verify_mode = verify;
    p.multi_match = multi;
    p.rendered_exts.clear();

    size_t pos = 0;
    while (pos < csv_utf8.size()) {
        size_t comma = csv_utf8.find(',', pos);
        if (comma == std::string_view::npos) comma = csv_utf8.size();
        std::string_view tok = csv_utf8.substr(pos, comma - pos);
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.remove_prefix(1u);
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.remove_suffix(1u);
        if (!tok.empty()) {
            if (tok == "*") {
                p.rendered_exts.push_back("*");
            } else {
                std::string ext = ToLowerAsciiStr(tok);
                if (ext.front() != '.') ext.insert(ext.begin(), '.');
                p.rendered_exts.push_back(std::move(ext));
            }
        }
        pos = (comma < csv_utf8.size()) ? (comma + 1u) : comma;
    }
    if (p.rendered_exts.empty()) {
        p.rendered_exts = {".jpg", ".jpeg", ".heic", ".heif", ".hif"};
    }
    return p;
}

bool VerifyPairCaptureTime(uint64_t rendered_ts, uint64_t raw_ts, PairVerifyMode mode) noexcept {
    if (mode == PairVerifyMode::FilenameOnly) return true;
    if (mode == PairVerifyMode::Strict) {
        return (rendered_ts != 0u) && (raw_ts != 0u) && (rendered_ts == raw_ts);
    }
    // Relaxed: unfold only when both timestamps exist and disagree.
    if (rendered_ts != 0u && raw_ts != 0u) {
        return rendered_ts == raw_ts;
    }
    return true;
}

std::string_view RawPairingResult::ResolveFoldedRawToRendered(std::string_view raw_path_utf8) const noexcept {
    for (const auto& p : pairs) {
        if (EqualsIgnoreCaseAscii(p.raw_path_utf8, raw_path_utf8)) {
            return p.rendered_path_utf8;
        }
    }
    return {};
}

const PairedRawRecord* RawPairingResult::FindPairForRendered(std::string_view rendered_path_utf8) const noexcept {
    for (const auto& p : pairs) {
        if (EqualsIgnoreCaseAscii(p.rendered_path_utf8, rendered_path_utf8)) {
            return &p;
        }
    }
    return nullptr;
}

RawPairingResult ApplyRawJpegPairing(
    std::span<const NavItem> input_items,
    const RawPairingPolicy& policy,
    std::span<const std::string> skip_raw_paths) {
    RawPairingResult result{};
    if (!policy.enabled || input_items.empty()) {
        result.visible_items.assign(input_items.begin(), input_items.end());
        return result;
    }

    // Group items by (directory_lower + '\x1F' + stem_lower) while preserving exact stem-length checks.
    struct Group {
        std::string key;
        std::vector<size_t> rendered_indices;
        std::vector<size_t> raw_indices;
    };
    std::vector<Group> groups;
    std::vector<bool> folded(input_items.size(), false);

    auto find_or_add_group = [&](std::string_view dir_key, std::string_view stem) -> Group& {
        std::string key;
        key.reserve(dir_key.size() + 1u + stem.size());
        key.append(ToLowerAsciiStr(dir_key));
        key.push_back('\x1F');
        key.append(ToLowerAsciiStr(stem));
        for (auto& g : groups) {
            if (g.key == key) return g;
        }
        groups.push_back(Group{std::move(key), {}, {}});
        return groups.back();
    };

    for (size_t i = 0; i < input_items.size(); ++i) {
        const NavItem& item = input_items[i];
        // Audit 01 §1.2: Pairing is disabled inside archive VFS.
        if (IsArchiveVirtualPath(item.full_path_utf8)) continue;

        const std::string_view ext = item.ext_lower.empty()
            ? ExtractExtensionUtf8(item.full_path_utf8)
            : std::string_view(item.ext_lower);
        const std::string_view dir = ExtractDirectoryKey(item.full_path_utf8);
        const std::string_view stem = ExtractStemView(item.full_path_utf8);
        if (stem.empty()) continue;

        if (IsRawExtension(ext)) {
            if (!IsInSkipList(item.full_path_utf8, skip_raw_paths)) {
                find_or_add_group(dir, stem).raw_indices.push_back(i);
            }
        } else if (RenderedExtRank(ext, policy) >= 0) {
            find_or_add_group(dir, stem).rendered_indices.push_back(i);
        }
    }

    for (const auto& g : groups) {
        if (g.rendered_indices.empty() || g.raw_indices.empty()) continue;

        if (policy.multi_match == PairMultiMatchMode::StrictSingle &&
            (g.rendered_indices.size() != 1u || g.raw_indices.size() != 1u)) {
            continue;
        }

        // Select best rendered candidate by extension priority rank.
        size_t best_r = g.rendered_indices[0];
        int best_rank = 1000000;
        for (size_t idx : g.rendered_indices) {
            const std::string_view ext = input_items[idx].ext_lower.empty()
                ? ExtractExtensionUtf8(input_items[idx].full_path_utf8)
                : std::string_view(input_items[idx].ext_lower);
            const int rank = RenderedExtRank(ext, policy);
            if (rank >= 0 && rank < best_rank) {
                best_rank = rank;
                best_r = idx;
            }
        }

        const size_t best_raw = g.raw_indices[0];
        const NavItem& r_item = input_items[best_r];
        const NavItem& raw_item = input_items[best_raw];

        // Audit 01 #19: Exact stem length and case-insensitive match prevents 8.3 short-name collision.
        if (!IsExactStemMatch(r_item.full_path_utf8, raw_item.full_path_utf8)) {
            continue;
        }

        if (!VerifyPairCaptureTime(r_item.exif_timestamp, raw_item.exif_timestamp, policy.verify_mode)) {
            continue;
        }

        folded[best_raw] = true;
        const std::string_view raw_ext = raw_item.ext_lower.empty()
            ? ExtractExtensionUtf8(raw_item.full_path_utf8)
            : std::string_view(raw_item.ext_lower);
        result.pairs.push_back(PairedRawRecord{
            r_item.full_path_utf8,
            raw_item.full_path_utf8,
            ToUpperBadge(raw_ext)
        });
    }

    result.visible_items.reserve(input_items.size() - result.pairs.size());
    for (size_t i = 0; i < input_items.size(); ++i) {
        if (!folded[i]) {
            result.visible_items.push_back(input_items[i]);
        }
    }
    return result;
}

} // namespace qv::core
