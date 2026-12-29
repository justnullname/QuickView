#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core {

enum class SortOrder : uint8_t {
    NaturalName = 0,
    ModifiedTime,
    ExifDateTaken,
    FileSize,
    FileType
};

struct DirEntry {
    std::string name_utf8;
    std::string full_path_utf8;
    uint64_t    size_bytes = 0;
    uint64_t    mtime_100ns = 0;
    bool        is_directory = false;
    bool        is_cloud_placeholder = false;
};

// Pure C++23 filesystem abstraction (no Win32 headers or APIs in qv_core).
class IFileSystem {
public:
    virtual ~IFileSystem() = default;
    virtual bool Exists(std::string_view path_utf8) const noexcept = 0;
    virtual bool IsDirectory(std::string_view path_utf8) const noexcept = 0;
    virtual bool EnumerateDirectory(std::string_view dir_utf8, std::vector<DirEntry>& out_entries) const = 0;
    // Optional EXIF timestamp reader (returns 0 if unavailable).
    // Navigator enforces a strict 64-file synchronous fuse before falling back to mtime_100ns.
    virtual uint64_t ReadExifTimestamp(std::string_view path_utf8) const noexcept {
        (void)path_utf8;
        return 0;
    }
};

struct NavItem {
    std::string name_utf8;
    std::string full_path_utf8;
    std::string ext_lower;
    uint64_t    size_bytes = 0;
    uint64_t    mtime_100ns = 0;
    uint64_t    exif_timestamp = 0;
    bool        is_cloud_placeholder = false;
};

struct NavigatorConfig {
    SortOrder sort_order = SortOrder::NaturalName;
    bool      descending = false;
    bool      loop_navigation = true;
    uint32_t  exif_sync_file_limit = 64;   // Audit #18: hard fuse at 64 files
    uint32_t  dir_change_debounce_ms = 300; // Audit #17: 300ms sliding debounce
    uint32_t  self_write_echo_ms = 600;     // Suppress self-write echo window
};

class FileNavigator {
public:
    virtual ~FileNavigator() = default;

    virtual void SetConfig(const NavigatorConfig& cfg) = 0;
    virtual const NavigatorConfig& GetConfig() const noexcept = 0;
    virtual void SetExtraImageExtensions(std::span<const std::string> exts_lower) { (void)exts_lower; }
    virtual void SetDynamicExtensions(std::span<const std::string> extra_image_exts,
                                      std::span<const std::string> extra_doc_exts) {
        SetExtraImageExtensions(extra_image_exts);
        (void)extra_doc_exts;
    }

    // Cold-start single-file seed state (zero directory enumeration; audit #2).
    virtual bool SeedSingleFile(std::string_view file_path_utf8) = 0;

    // Hydrates full directory listing and preserves focus on current file.
    virtual bool HydrateDirectory() = 0;

    // Directly opens a directory (hydrates immediately).
    virtual bool OpenDirectory(std::string_view dir_path_utf8) = 0;

    virtual bool IsSeedOnly() const noexcept = 0;
    virtual bool DidExifSortFuseTrip() const noexcept = 0;
    virtual uint64_t Generation() const noexcept = 0;
    virtual size_t Count() const noexcept = 0;
    virtual int64_t CurrentIndex() const noexcept = 0;
    virtual const NavItem* CurrentItem() const noexcept = 0;
    virtual const NavItem* ItemAt(size_t index) const noexcept = 0;
    virtual std::span<const NavItem> Items() const noexcept = 0;

    // Navigation: if currently in seed-only state, automatically hydrates synchronously first.
    virtual bool Next() = 0;
    virtual bool Prev() = 0;
    virtual bool First() = 0;
    virtual bool Last() = 0;
    virtual bool JumpToIndex(size_t index) = 0;
    virtual bool SelectByPath(std::string_view path_utf8) = 0;

    // 300ms directory change coalescing & self-write echo suppression (audit #17).
    virtual void NotifySelfWrite(uint64_t now_ms) noexcept = 0;
    virtual void NotifyDirectoryChanged(uint64_t now_ms) noexcept = 0;
    virtual bool PollDirectoryRescan(uint64_t now_ms) = 0;
};

std::unique_ptr<FileNavigator> CreateFileNavigator(const IFileSystem* fs);

// Greedy reassembly of unquoted command-line path tokens containing spaces (audit #5).
std::optional<std::string> ReassembleUnquotedPath(
    std::span<const std::string_view> tokens,
    const IFileSystem& fs);

// Exact stem match helper preventing 8.3 short-name false positives (audit #19).
bool IsExactStemMatch(std::string_view file_a_utf8, std::string_view file_b_utf8) noexcept;

} // namespace qv::core
