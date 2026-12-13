#include "qv_codecs/archive_vfs.h"
#include <charconv>

namespace qv::codecs {

bool ValidateArchiveEntryPath(std::string_view rel_path_utf8) noexcept {
    if (rel_path_utf8.empty()) return false;
    // Reject embedded NUL, leading slash/backslash, or Windows drive prefix ("C:").
    if (rel_path_utf8[0] == '/' || rel_path_utf8[0] == '\\') return false;
    if (rel_path_utf8.size() >= 2u && rel_path_utf8[1] == ':') return false;
    for (char c : rel_path_utf8) {
        if (c == '\0' || c == ':') return false;
    }

    size_t pos = 0;
    while (pos < rel_path_utf8.size()) {
        size_t sep = rel_path_utf8.find_first_of("/\\", pos);
        if (sep == std::string_view::npos) sep = rel_path_utf8.size();
        const std::string_view seg = rel_path_utf8.substr(pos, sep - pos);
        if (seg == "..") return false;
        pos = (sep < rel_path_utf8.size()) ? (sep + 1u) : sep;
    }
    return true;
}

std::optional<std::string> NormalizeArchiveEntryPath(std::string_view rel_path_utf8) {
    if (!ValidateArchiveEntryPath(rel_path_utf8)) return std::nullopt;
    std::string out;
    out.reserve(rel_path_utf8.size());
    size_t pos = 0;
    while (pos < rel_path_utf8.size()) {
        size_t sep = rel_path_utf8.find_first_of("/\\", pos);
        if (sep == std::string_view::npos) sep = rel_path_utf8.size();
        const std::string_view seg = rel_path_utf8.substr(pos, sep - pos);
        if (!seg.empty() && seg != ".") {
            if (!out.empty()) out.push_back('/');
            out.append(seg);
        }
        pos = (sep < rel_path_utf8.size()) ? (sep + 1u) : sep;
    }
    if (out.empty()) return std::nullopt;
    return out;
}

std::string FormatVirtualArchivePath(std::string_view archive_path_utf8,
                                     uint32_t entry_index,
                                     std::string_view inner_path_utf8) {
    std::string out;
    out.reserve(archive_path_utf8.size() + inner_path_utf8.size() + 16u);
    out.append(archive_path_utf8);
    out.push_back('|');
    char num[16];
    auto [ptr, ec] = std::to_chars(num, num + sizeof(num), entry_index);
    if (ec == std::errc{}) out.append(num, static_cast<size_t>(ptr - num));
    out.push_back('|');
    out.append(inner_path_utf8);
    return out;
}

std::optional<VirtualArchivePath> ParseVirtualArchivePath(std::string_view virtual_path_utf8) {
    const size_t p1 = virtual_path_utf8.find('|');
    if (p1 == std::string_view::npos || p1 == 0u) return std::nullopt;
    const size_t p2 = virtual_path_utf8.find('|', p1 + 1u);
    if (p2 == std::string_view::npos || p2 <= p1 + 1u || p2 + 1u >= virtual_path_utf8.size()) {
        return std::nullopt;
    }
    uint32_t idx = 0;
    const std::string_view idx_sv = virtual_path_utf8.substr(p1 + 1u, p2 - p1 - 1u);
    const auto [ptr, ec] = std::from_chars(idx_sv.data(), idx_sv.data() + idx_sv.size(), idx);
    if (ec != std::errc{} || ptr != idx_sv.data() + idx_sv.size()) return std::nullopt;

    VirtualArchivePath res{};
    res.archive_path_utf8.assign(virtual_path_utf8.substr(0u, p1));
    res.entry_index = idx;
    res.inner_path_utf8.assign(virtual_path_utf8.substr(p2 + 1u));
    return res;
}

std::string_view StripArchiveVirtualSuffix(std::string_view path_utf8) noexcept {
    const size_t p = path_utf8.find('|');
    return (p == std::string_view::npos) ? path_utf8 : path_utf8.substr(0u, p);
}

} // namespace qv::codecs
