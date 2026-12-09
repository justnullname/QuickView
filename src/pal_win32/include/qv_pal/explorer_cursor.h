#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qv::pal {

enum class ExplorerSortKey : uint8_t {
    Unknown = 0,
    Name,
    DateModified,
    DateCreated,
    Size,
    Type
};

struct ExplorerCursorState {
    bool                     found_window = false;
    ExplorerSortKey          sort_key = ExplorerSortKey::Unknown;
    bool                     sort_ascending = true;
    std::string              focused_path_utf8;
    std::vector<std::string> ordered_paths_utf8;  // Optional capped snapshot of visible order
    std::vector<std::string> selected_paths_utf8; // Currently selected items in Explorer
};

// Queries the active Windows Explorer window displaying `dir_utf8` (STA-safe, on-demand COM).
// Never loads ole32/shell32 statically; returns found_window=false if called off-STA or no match.
ExplorerCursorState QueryExplorerCursorForDir(std::string_view dir_utf8,
                                              uint32_t max_ordered_items = 4096u);

} // namespace qv::pal
