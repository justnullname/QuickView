#include "qv_core/file_navigator.h"
#include "qv_core/str_util.h"
#include "qv_core/supported_extensions.h"
#include <algorithm>

namespace qv::core {

namespace {

bool IsRegularImageExtension(std::string_view ext_utf8) noexcept {
    // Standard playlist excludes archives (handled via ArchiveVFS / cross-container).
    return IsSupportedExtension(ext_utf8) && !IsArchiveExtension(ext_utf8);
}

class FileNavigatorImpl final : public FileNavigator {
public:
    explicit FileNavigatorImpl(const IFileSystem* fs) : fs_(fs) {}

    void SetConfig(const NavigatorConfig& cfg) override {
        const bool sort_changed =
            (cfg_.sort_order != cfg.sort_order) || (cfg_.descending != cfg.descending);
        cfg_ = cfg;
        if (sort_changed && !is_seed_only_ && !items_.empty()) {
            const std::string focus_path = CurrentItem() ? CurrentItem()->full_path_utf8 : std::string{};
            SortItems();
            RestoreFocus(focus_path);
            ++generation_;
        }
    }

    const NavigatorConfig& GetConfig() const noexcept override { return cfg_; }

    void SetExtraImageExtensions(std::span<const std::string> exts_lower) override {
        extra_image_exts_.assign(exts_lower.begin(), exts_lower.end());
    }

    void SetDynamicExtensions(std::span<const std::string> extra_image_exts,
                              std::span<const std::string> extra_doc_exts) override {
        extra_image_exts_.assign(extra_image_exts.begin(), extra_image_exts.end());
        extra_doc_exts_.assign(extra_doc_exts.begin(), extra_doc_exts.end());
    }

    bool IsAllowedImageExtension(std::string_view ext_utf8) const noexcept {
        if (IsRegularImageExtension(ext_utf8)) return true;
        if (IsDocumentExtension(ext_utf8) || IsArchiveExtension(ext_utf8)) return false;
        const std::string low = ToLowerAscii(ext_utf8);
        for (const auto& ex : extra_doc_exts_) {
            if (ex == low) return false;
        }
        for (const auto& ex : extra_image_exts_) {
            if (ex == low) return true;
        }
        return false;
    }

    bool SeedSingleFile(std::string_view file_path_utf8) override {
        if (file_path_utf8.empty()) return false;
        items_.clear();
        exif_fuse_tripped_ = false;
        pending_dir_change_ = false;

        std::string norm = NormalizeSlashes(file_path_utf8);
        current_dir_ = std::string(PathParentDir(norm));

        NavItem seed{};
        seed.full_path_utf8 = std::move(norm);
        seed.name_utf8 = std::string(PathFileName(seed.full_path_utf8));
        seed.ext_lower = ToLowerAscii(ExtractExtensionUtf8(seed.name_utf8));
        items_.push_back(std::move(seed));
        current_index_ = 0;
        is_seed_only_ = true;
        ++generation_;
        return true;
    }

    bool HydrateDirectory() override {
        if (!fs_ || current_dir_.empty()) return false;
        if (const NavItem* cur = CurrentItem(); cur && !IsAllowedImageExtension(cur->ext_lower)) {
            // Document / container isolation contract (Document-as-Playlist):
            // Never wipe an explicitly opened document (.pdf/.epub/.xps/.mobi/.fb2/.ai) or mix
            // unrelated folder images into it during directory hydration; only refresh its file stat.
            std::vector<DirEntry> raw_entries;
            if (fs_->EnumerateDirectory(current_dir_, raw_entries)) {
                const std::string target_norm = NormalizeSlashes(cur->full_path_utf8);
                for (const auto& e : raw_entries) {
                    if (e.is_directory) continue;
                    if (EqualsIgnoreCaseAscii(NormalizeSlashes(e.full_path_utf8), target_norm)) {
                        items_[static_cast<size_t>(current_index_)].size_bytes = e.size_bytes;
                        items_[static_cast<size_t>(current_index_)].mtime_100ns = e.mtime_100ns;
                        items_[static_cast<size_t>(current_index_)].is_cloud_placeholder = e.is_cloud_placeholder;
                        break;
                    }
                }
            }
            is_seed_only_ = false;
            ++generation_;
            return true;
        }
        const std::string focus_path = CurrentItem() ? CurrentItem()->full_path_utf8 : std::string{};
        return ScanDirectoryInternal(current_dir_, focus_path);
    }

    bool OpenDirectory(std::string_view dir_path_utf8) override {
        if (!fs_ || dir_path_utf8.empty()) return false;
        current_dir_ = NormalizeSlashes(dir_path_utf8);
        return ScanDirectoryInternal(current_dir_, {});
    }

    bool IsSeedOnly() const noexcept override { return is_seed_only_; }
    bool DidExifSortFuseTrip() const noexcept override { return exif_fuse_tripped_; }
    uint64_t Generation() const noexcept override { return generation_; }
    size_t Count() const noexcept override { return items_.size(); }
    int64_t CurrentIndex() const noexcept override { return current_index_; }

    const NavItem* CurrentItem() const noexcept override {
        if (current_index_ < 0 || static_cast<size_t>(current_index_) >= items_.size()) {
            return nullptr;
        }
        return &items_[static_cast<size_t>(current_index_)];
    }

    const NavItem* ItemAt(size_t index) const noexcept override {
        return (index < items_.size()) ? &items_[index] : nullptr;
    }

    std::span<const NavItem> Items() const noexcept override {
        return std::span<const NavItem>(items_);
    }

    bool Next() override {
        if (is_seed_only_) {
            (void)HydrateDirectory();
        }
        if (items_.empty()) return false;
        const int64_t count = static_cast<int64_t>(items_.size());
        if (current_index_ + 1 < count) {
            ++current_index_;
            return true;
        }
        if (cfg_.loop_navigation) {
            current_index_ = 0;
            return true;
        }
        return false;
    }

    bool Prev() override {
        if (is_seed_only_) {
            (void)HydrateDirectory();
        }
        if (items_.empty()) return false;
        if (current_index_ > 0) {
            --current_index_;
            return true;
        }
        if (cfg_.loop_navigation) {
            current_index_ = static_cast<int64_t>(items_.size()) - 1;
            return true;
        }
        return false;
    }

    bool First() override {
        if (is_seed_only_) {
            (void)HydrateDirectory();
        }
        if (items_.empty()) return false;
        current_index_ = 0;
        return true;
    }

    bool Last() override {
        if (is_seed_only_) {
            (void)HydrateDirectory();
        }
        if (items_.empty()) return false;
        current_index_ = static_cast<int64_t>(items_.size()) - 1;
        return true;
    }

    bool JumpToIndex(size_t index) override {
        if (is_seed_only_) {
            (void)HydrateDirectory();
        }
        if (index >= items_.size()) return false;
        current_index_ = static_cast<int64_t>(index);
        return true;
    }

    bool SelectByPath(std::string_view path_utf8) override {
        const std::string target = NormalizeSlashes(path_utf8);
        for (size_t i = 0; i < items_.size(); ++i) {
            if (EqualsIgnoreCaseAscii(items_[i].full_path_utf8, target)) {
                current_index_ = static_cast<int64_t>(i);
                return true;
            }
        }
        return false;
    }

    void NotifySelfWrite(uint64_t now_ms) noexcept override {
        last_self_write_ms_ = now_ms;
    }

    void NotifyDirectoryChanged(uint64_t now_ms) noexcept override {
        // Audit #17: suppress self-write echo within configured window.
        if (last_self_write_ms_ > 0 && now_ms >= last_self_write_ms_ &&
            (now_ms - last_self_write_ms_) <= cfg_.self_write_echo_ms) {
            return;
        }
        pending_dir_change_ = true;
        last_dir_change_ms_ = now_ms;
    }

    bool PollDirectoryRescan(uint64_t now_ms) override {
        if (!pending_dir_change_) return false;
        if (now_ms < last_dir_change_ms_ || (now_ms - last_dir_change_ms_) < cfg_.dir_change_debounce_ms) {
            return false;
        }
        pending_dir_change_ = false;
        if (is_seed_only_) return false;
        return HydrateDirectory();
    }

private:
    bool ScanDirectoryInternal(const std::string& dir_utf8, const std::string& focus_path) {
        std::vector<DirEntry> raw_entries;
        if (!fs_->EnumerateDirectory(dir_utf8, raw_entries)) {
            return false;
        }

        items_.clear();
        items_.reserve(raw_entries.size());
        exif_fuse_tripped_ = false;

        const std::string focus_norm = focus_path.empty() ? std::string{} : NormalizeSlashes(focus_path);

        for (auto& e : raw_entries) {
            if (e.is_directory) continue;
            const std::string_view ext = ExtractExtensionUtf8(e.name_utf8);
            if (!IsAllowedImageExtension(ext)) continue;

            std::string full_norm = NormalizeSlashes(e.full_path_utf8);
            const bool is_active_focus = !focus_norm.empty() && EqualsIgnoreCaseAscii(full_norm, focus_norm);

            // Audit #3: skip offline cloud placeholders during directory scan (only allow active focused file).
            if (e.is_cloud_placeholder && !is_active_focus) {
                continue;
            }

            NavItem item{};
            item.name_utf8 = std::move(e.name_utf8);
            item.full_path_utf8 = std::move(full_norm);
            item.ext_lower = ToLowerAscii(ext);
            item.size_bytes = e.size_bytes;
            item.mtime_100ns = e.mtime_100ns;
            item.is_cloud_placeholder = e.is_cloud_placeholder;
            items_.push_back(std::move(item));
        }

        // Audit #18: EXIF synchronous sort fuse at cfg_.exif_sync_file_limit (default 64 files).
        if (cfg_.sort_order == SortOrder::ExifDateTaken) {
            if (items_.size() > cfg_.exif_sync_file_limit) {
                exif_fuse_tripped_ = true;
            } else {
                for (auto& item : items_) {
                    if (!item.is_cloud_placeholder) {
                        item.exif_timestamp = fs_->ReadExifTimestamp(item.full_path_utf8);
                    }
                }
            }
        }

        SortItems();
        is_seed_only_ = false;
        RestoreFocus(focus_norm);
        ++generation_;
        return true;
    }

    void SortItems() {
        const SortOrder effective_order =
            (cfg_.sort_order == SortOrder::ExifDateTaken && exif_fuse_tripped_)
                ? SortOrder::ModifiedTime
                : cfg_.sort_order;
        const bool desc = cfg_.descending;

        std::sort(items_.begin(), items_.end(), [effective_order, desc](const NavItem& a, const NavItem& b) {
            int cmp = 0;
            switch (effective_order) {
                case SortOrder::ModifiedTime:
                    if (a.mtime_100ns != b.mtime_100ns) {
                        cmp = (a.mtime_100ns < b.mtime_100ns) ? -1 : 1;
                    }
                    break;
                case SortOrder::ExifDateTaken:
                    // Items without EXIF timestamp always sink to the end regardless of direction.
                    if ((a.exif_timestamp == 0) != (b.exif_timestamp == 0)) {
                        return a.exif_timestamp != 0;
                    }
                    if (a.exif_timestamp != b.exif_timestamp) {
                        cmp = (a.exif_timestamp < b.exif_timestamp) ? -1 : 1;
                    }
                    break;
                case SortOrder::FileSize:
                    if (a.size_bytes != b.size_bytes) {
                        cmp = (a.size_bytes < b.size_bytes) ? -1 : 1;
                    }
                    break;
                case SortOrder::FileType:
                    cmp = NaturalCompareUtf8(a.ext_lower, b.ext_lower);
                    break;
                case SortOrder::NaturalName:
                default:
                    break;
            }
            if (cmp == 0) {
                cmp = NaturalCompareUtf8(a.name_utf8, b.name_utf8);
            }
            return desc ? (cmp > 0) : (cmp < 0);
        });
    }

    void RestoreFocus(const std::string& focus_norm) {
        if (items_.empty()) {
            current_index_ = -1;
            return;
        }
        if (!focus_norm.empty()) {
            for (size_t i = 0; i < items_.size(); ++i) {
                if (EqualsIgnoreCaseAscii(items_[i].full_path_utf8, focus_norm)) {
                    current_index_ = static_cast<int64_t>(i);
                    return;
                }
            }
        }
        // Clamp index safely to valid range if previous file was externally deleted (audit #17).
        if (current_index_ < 0) {
            current_index_ = 0;
        } else if (static_cast<size_t>(current_index_) >= items_.size()) {
            current_index_ = static_cast<int64_t>(items_.size()) - 1;
        }
    }

    const IFileSystem*   fs_ = nullptr;
    NavigatorConfig      cfg_{};
    std::string          current_dir_;
    std::vector<NavItem>     items_;
    std::vector<std::string> extra_image_exts_;
    std::vector<std::string> extra_doc_exts_;
    int64_t              current_index_ = -1;
    bool                 is_seed_only_ = false;
    bool                 exif_fuse_tripped_ = false;
    bool                 pending_dir_change_ = false;
    uint64_t             last_dir_change_ms_ = 0;
    uint64_t             last_self_write_ms_ = 0;
    uint64_t             generation_ = 0;
};

} // namespace

std::unique_ptr<FileNavigator> CreateFileNavigator(const IFileSystem* fs) {
    return std::make_unique<FileNavigatorImpl>(fs);
}

std::optional<std::string> ReassembleUnquotedPath(
    std::span<const std::string_view> tokens,
    const IFileSystem& fs) {
    if (tokens.empty()) return std::nullopt;

    std::string candidate;
    std::optional<std::string> best_match;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) candidate.push_back(' ');
        candidate.append(tokens[i]);
        if (fs.Exists(candidate)) {
            best_match = candidate;
        }
    }
    return best_match;
}

bool IsExactStemMatch(std::string_view file_a_utf8, std::string_view file_b_utf8) noexcept {
    const std::string_view stem_a = PathStem(file_a_utf8);
    const std::string_view stem_b = PathStem(file_b_utf8);
    if (stem_a.empty() || stem_a.size() != stem_b.size()) {
        return false;
    }
    return EqualsIgnoreCaseAscii(stem_a, stem_b);
}

} // namespace qv::core
