#pragma once
#include "qv_core/byte_source.h"
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace qv::codecs {

enum class ArchiveFormat : uint8_t {
    Unknown = 0,
    Zip,
    Rar
};

enum class ArchiveError : uint8_t {
    Ok = 0,
    InvalidFormat,
    UnsupportedZip64,
    PasswordProtected,
    PathTraversal,
    CrcMismatch,
    BudgetExceeded,
    SolidSkipFuseTripped,
    CorruptData,
    OutOfRange
};

struct ArchiveEntry {
    uint32_t    header_offset = 0;
    uint32_t    comp_size = 0;
    uint32_t    uncomp_size = 0;
    uint32_t    crc32 = 0;
    uint16_t    method = 0;
    std::string name_utf8;
};

struct VirtualArchivePath {
    std::string archive_path_utf8;
    uint32_t    entry_index = 0;
    std::string inner_path_utf8;
};

inline constexpr size_t   kZipExtractMaxEntries = 4096u;
inline constexpr uint64_t kZipExtractMaxSingleBytes = 512ull * 1024ull * 1024ull;
inline constexpr uint64_t kZipExtractMaxTotalBytes = 1024ull * 1024ull * 1024ull;
inline constexpr size_t   kRarSolidMaxSkipEntries = 10000u;
inline constexpr uint64_t kMaxRarWinSizeBytes = 128ull * 1024ull * 1024ull;

class IArchive {
public:
    virtual ~IArchive() = default;
    virtual ArchiveFormat Format() const noexcept = 0;
    virtual bool IsSolid() const noexcept = 0;
    virtual size_t EntryCount() const noexcept = 0;
    virtual const ArchiveEntry* EntryAt(size_t index) const noexcept = 0;
    // Extracts entry into caller buffer (must be >= entry.uncomp_size).
    virtual std::expected<size_t, ArchiveError> ExtractEntry(
        size_t index, std::span<uint8_t> dst) const = 0;
    virtual void PurgeState() const noexcept = 0;
};

// Opens a ZIP or RAR archive from a byte source (copies into internal buffer if unmapped).
std::expected<std::unique_ptr<IArchive>, ArchiveError> OpenArchive(qv::core::IByteSource& src);

// Validates a relative archive entry path against directory traversal, drive letters,
// leading slashes, and embedded NUL bytes (Audit 01 #21).
bool ValidateArchiveEntryPath(std::string_view rel_path_utf8) noexcept;

// Normalizes a validated archive entry path to forward-slash relative form.
std::optional<std::string> NormalizeArchiveEntryPath(std::string_view rel_path_utf8);

// Three-segment virtual path helpers: "<archive_path>|<entry_index>|<inner_path>".
std::string FormatVirtualArchivePath(std::string_view archive_path_utf8,
                                     uint32_t entry_index,
                                     std::string_view inner_path_utf8);
std::optional<VirtualArchivePath> ParseVirtualArchivePath(std::string_view virtual_path_utf8);
std::string_view StripArchiveVirtualSuffix(std::string_view path_utf8) noexcept;

// Pure-C++ sink interface for atomic/rollback-capable ZIP extraction (testable without Win32 I/O).
struct ZipExtractSink {
    void* ctx = nullptr;
    bool (*write_file)(void* ctx, std::string_view norm_rel_path, std::span<const uint8_t> bytes) = nullptr;
    void (*delete_file)(void* ctx, std::string_view norm_rel_path) = nullptr;
};

struct ZipExtractLimits {
    size_t   max_entries = kZipExtractMaxEntries;
    uint64_t max_single_bytes = kZipExtractMaxSingleBytes;
    uint64_t max_total_bytes = kZipExtractMaxTotalBytes;
};

// Extracts all entries of a ZIP archive into sink with strict traversal/ZIP64/size checks.
// On any failure mid-way, invokes sink.delete_file in reverse order to roll back written files.
ArchiveError ExtractZipToSink(const IArchive& zip_archive,
                              const ZipExtractSink& sink,
                              const ZipExtractLimits& limits = {});

} // namespace qv::codecs
