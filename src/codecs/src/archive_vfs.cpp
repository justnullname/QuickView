#include "qv_codecs/archive_vfs.h"
#include <zlib.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <mutex>
#include <vector>

#define RAR_NOCRYPT
#define SILENT
#define NOVOLUME
#define UNRAR_CORE_BUILD

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "rar.hpp"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace qv::codecs {

namespace {

constexpr uint64_t kMaxArchiveBytes = 1024ull * 1024ull * 1024ull;

uint16_t RdU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t RdU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// Pure UTF-16LE -> UTF-8 converter (zero Win32 APIs or wchar_t token usage).
std::string ConvertUtf16UnitsToUtf8(const uint16_t* units, size_t max_units) {
    std::string out;
    if (!units) return out;
    for (size_t i = 0; i < max_units && units[i] != 0u; ++i) {
        uint32_t cp = units[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && (i + 1u) < max_units) {
            const uint32_t lo = units[i + 1u];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

class ZipArchiveImpl final : public IArchive {
public:
    explicit ZipArchiveImpl(std::vector<uint8_t> owned, std::span<const uint8_t> view)
        : owned_(std::move(owned)), data_(owned_.empty() ? view : std::span<const uint8_t>(owned_)) {}

    ~ZipArchiveImpl() override { PurgeState(); }

    ArchiveError Parse() {
        if (data_.size() < 22u) return ArchiveError::InvalidFormat;

        // Search backwards for End of Central Directory (0x06054b50), max 64KiB comment.
        const size_t min_pos = (data_.size() > 65557u) ? (data_.size() - 65557u) : 0u;
        size_t eocd = SIZE_MAX;
        for (size_t i = data_.size() - 22u;; --i) {
            if (RdU32LE(data_.data() + i) == 0x06054B50u) {
                eocd = i;
                break;
            }
            if (i == min_pos) break;
        }
        if (eocd == SIZE_MAX) return ArchiveError::InvalidFormat;

        const uint16_t disk_num = RdU16LE(data_.data() + eocd + 4u);
        const uint16_t cd_disk = RdU16LE(data_.data() + eocd + 6u);
        const uint16_t entries_disk = RdU16LE(data_.data() + eocd + 8u);
        const uint16_t entries_total = RdU16LE(data_.data() + eocd + 10u);
        const uint32_t cd_size = RdU32LE(data_.data() + eocd + 12u);
        const uint32_t cd_off = RdU32LE(data_.data() + eocd + 16u);

        // Audit 01 #21: Reject ZIP64 sentinels explicitly.
        if (disk_num == 0xFFFFu || cd_disk == 0xFFFFu || entries_disk == 0xFFFFu ||
            entries_total == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu) {
            return ArchiveError::UnsupportedZip64;
        }
        if (cd_off > data_.size() || cd_size > data_.size() - cd_off) {
            return ArchiveError::CorruptData;
        }

        entries_.reserve(std::min<uint32_t>(entries_total, 65535u));
        size_t pos = cd_off;
        const size_t cd_end = static_cast<size_t>(cd_off) + cd_size;

        for (uint16_t i = 0; i < entries_total && pos + 46u <= cd_end; ++i) {
            if (RdU32LE(data_.data() + pos) != 0x02014B50u) return ArchiveError::CorruptData;

            const uint16_t flags = RdU16LE(data_.data() + pos + 8u);
            const uint16_t method = RdU16LE(data_.data() + pos + 10u);
            const uint32_t crc = RdU32LE(data_.data() + pos + 16u);
            const uint32_t comp_sz = RdU32LE(data_.data() + pos + 20u);
            const uint32_t uncomp_sz = RdU32LE(data_.data() + pos + 24u);
            const uint16_t name_len = RdU16LE(data_.data() + pos + 28u);
            const uint16_t extra_len = RdU16LE(data_.data() + pos + 30u);
            const uint16_t comment_len = RdU16LE(data_.data() + pos + 32u);
            const uint32_t local_off = RdU32LE(data_.data() + pos + 42u);

            if (comp_sz == 0xFFFFFFFFu || uncomp_sz == 0xFFFFFFFFu || local_off == 0xFFFFFFFFu) {
                return ArchiveError::UnsupportedZip64;
            }
            const size_t next = pos + 46u + name_len + extra_len + comment_len;
            if (next > cd_end) return ArchiveError::CorruptData;

            const std::string_view raw_name(reinterpret_cast<const char*>(data_.data() + pos + 46u), name_len);
            const bool is_dir = (!raw_name.empty() && (raw_name.back() == '/' || raw_name.back() == '\\'));
            if (!is_dir && uncomp_sz > 0u) {
                if ((flags & 0x01u) != 0u) return ArchiveError::PasswordProtected;
                if (method == 0u || method == 8u) {
                    ArchiveEntry e{};
                    e.header_offset = local_off;
                    e.comp_size = comp_sz;
                    e.uncomp_size = uncomp_sz;
                    e.crc32 = crc;
                    e.method = method;
                    e.name_utf8.assign(raw_name.data(), raw_name.size());
                    entries_.push_back(std::move(e));
                }
            }
            pos = next;
        }
        return entries_.empty() ? ArchiveError::InvalidFormat : ArchiveError::Ok;
    }

    ArchiveFormat Format() const noexcept override { return ArchiveFormat::Zip; }
    bool IsSolid() const noexcept override { return false; }
    size_t EntryCount() const noexcept override { return entries_.size(); }
    const ArchiveEntry* EntryAt(size_t index) const noexcept override {
        return (index < entries_.size()) ? &entries_[index] : nullptr;
    }

    std::expected<size_t, ArchiveError> ExtractEntry(
        size_t index, std::span<uint8_t> dst) const override {
        if (index >= entries_.size()) return std::unexpected(ArchiveError::OutOfRange);
        const ArchiveEntry& e = entries_[index];
        if (dst.size() < e.uncomp_size) return std::unexpected(ArchiveError::BudgetExceeded);
        if (static_cast<size_t>(e.header_offset) + 30u > data_.size()) {
            return std::unexpected(ArchiveError::CorruptData);
        }

        const uint8_t* lh = data_.data() + e.header_offset;
        if (RdU32LE(lh) != 0x04034B50u) return std::unexpected(ArchiveError::CorruptData);
        const uint16_t name_len = RdU16LE(lh + 26u);
        const uint16_t extra_len = RdU16LE(lh + 28u);
        const size_t payload_off = static_cast<size_t>(e.header_offset) + 30u + name_len + extra_len;
        if (payload_off > data_.size() || e.comp_size > data_.size() - payload_off) {
            return std::unexpected(ArchiveError::CorruptData);
        }

        const uint8_t* payload = data_.data() + payload_off;
        if (e.method == 0u) {
            if (e.comp_size != e.uncomp_size) return std::unexpected(ArchiveError::CorruptData);
            std::memcpy(dst.data(), payload, e.uncomp_size);
        } else if (e.method == 8u) {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!zs_init_) {
                std::memset(&zs_, 0, sizeof(zs_));
                if (inflateInit2(&zs_, -MAX_WBITS) != Z_OK) return std::unexpected(ArchiveError::CorruptData);
                zs_init_ = true;
            } else {
                inflateReset(&zs_);
            }
            zs_.next_in = const_cast<Bytef*>(payload);
            zs_.avail_in = static_cast<uInt>(e.comp_size);
            zs_.next_out = dst.data();
            zs_.avail_out = static_cast<uInt>(e.uncomp_size);
            const int rc = inflate(&zs_, Z_FINISH);
            if (rc != Z_STREAM_END || zs_.total_out != e.uncomp_size) {
                return std::unexpected(ArchiveError::CorruptData);
            }
        } else {
            return std::unexpected(ArchiveError::InvalidFormat);
        }

        const uint32_t actual_crc = static_cast<uint32_t>(
            ::crc32(0u, dst.data(), static_cast<uInt>(e.uncomp_size)));
        if (actual_crc != e.crc32) {
            return std::unexpected(ArchiveError::CrcMismatch);
        }
        return e.uncomp_size;
    }

    void PurgeState() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (zs_init_) {
            inflateEnd(&zs_);
            zs_init_ = false;
        }
    }

private:
    std::vector<uint8_t>     owned_;
    std::span<const uint8_t> data_;
    std::vector<ArchiveEntry> entries_;
    mutable std::mutex       mtx_;
    mutable z_stream         zs_{};
    mutable bool             zs_init_ = false;
};

class RarArchiveImpl final : public IArchive {
public:
    explicit RarArchiveImpl(std::vector<uint8_t> owned, std::span<const uint8_t> view)
        : owned_(std::move(owned)), data_(owned_.empty() ? view : std::span<const uint8_t>(owned_)) {}

    ~RarArchiveImpl() override { PurgeState(); }

    ArchiveError Parse() {
        ::Archive arc;
        static_cast<::File&>(arc).SetMemoryBuffer(const_cast<byte*>(data_.data()), data_.size());
        if (!arc.IsArchive(true) || arc.Format == RARFMT_NONE) {
            return ArchiveError::InvalidFormat;
        }
        if (arc.Encrypted) return ArchiveError::PasswordProtected;

        while (arc.ReadHeader() > 0) {
            if (arc.GetHeaderType() == HEAD_FILE) {
                if (arc.FileHead.Encrypted) return ArchiveError::PasswordProtected;
                if (!arc.FileHead.Dir && arc.FileHead.UnpSize != 0) {
                    if (arc.FileHead.UnpSize < 0) return ArchiveError::CorruptData;
                    if (static_cast<uint64_t>(arc.FileHead.UnpSize) > UINT32_MAX) return ArchiveError::BudgetExceeded;
                    if (arc.CurBlockPos < 0 || static_cast<uint64_t>(arc.CurBlockPos) > UINT32_MAX ||
                        arc.FileHead.PackSize < 0 || static_cast<uint64_t>(arc.FileHead.PackSize) > UINT32_MAX) {
                        return ArchiveError::CorruptData;
                    }
                    ArchiveEntry e{};
                    e.header_offset = static_cast<uint32_t>(arc.CurBlockPos);
                    e.comp_size = static_cast<uint32_t>(arc.FileHead.PackSize);
                    e.uncomp_size = static_cast<uint32_t>(arc.FileHead.UnpSize);
                    e.method = static_cast<uint16_t>(arc.FileHead.Method);
                    const auto* u16 = reinterpret_cast<const uint16_t*>(arc.FileHead.FileName.data());
                    e.name_utf8 = ConvertUtf16UnitsToUtf8(u16, arc.FileHead.FileName.size());
                    entries_.push_back(std::move(e));
                }
            }
            arc.SeekToNext();
        }
        is_solid_ = arc.Solid;
        return entries_.empty() ? ArchiveError::InvalidFormat : ArchiveError::Ok;
    }

    ArchiveFormat Format() const noexcept override { return ArchiveFormat::Rar; }
    bool IsSolid() const noexcept override { return is_solid_; }
    size_t EntryCount() const noexcept override { return entries_.size(); }
    const ArchiveEntry* EntryAt(size_t index) const noexcept override {
        return (index < entries_.size()) ? &entries_[index] : nullptr;
    }

    std::expected<size_t, ArchiveError> ExtractEntry(
        size_t index, std::span<uint8_t> dst) const override {
        if (index >= entries_.size()) return std::unexpected(ArchiveError::OutOfRange);
        const ArchiveEntry& target = entries_[index];
        if (dst.size() < target.uncomp_size) return std::unexpected(ArchiveError::BudgetExceeded);

        // Audit 01 #21: Serialized mutex for all stateful RAR extraction.
        std::lock_guard<std::mutex> lk(mtx_);

        if (!is_solid_) {
            ::Archive arc;
            static_cast<::File&>(arc).SetMemoryBuffer(const_cast<byte*>(data_.data()), data_.size());
            if (!arc.IsArchive(true)) return std::unexpected(ArchiveError::CorruptData);
            arc.Seek(target.header_offset, SEEK_SET);
            if (arc.ReadHeader() <= 0 || arc.FileHead.UnpSize < 0 ||
                static_cast<uint64_t>(arc.FileHead.UnpSize) != target.uncomp_size) {
                return std::unexpected(ArchiveError::CorruptData);
            }

            ::ComprDataIO io;
            io.SetMemorySource(const_cast<uint8_t*>(data_.data()), data_.size());
            io.SetMemoryDest(dst.data(), dst.size());
            io.SetMemoryPos(static_cast<size_t>(arc.Tell()));
            io.SetPackedSize(arc.FileHead.PackSize);
            io.SetFiles(&arc, nullptr);

            if (arc.FileHead.Method == 0) {
                const size_t pos = static_cast<size_t>(arc.Tell());
                if (pos > data_.size() || static_cast<uint64_t>(arc.FileHead.UnpSize) > data_.size() - pos) {
                    return std::unexpected(ArchiveError::CorruptData);
                }
                io.UnpWrite(const_cast<uint8_t*>(data_.data()) + pos, static_cast<size_t>(arc.FileHead.UnpSize));
            } else {
                ::Unpack unpack(&io);
                unpack.Init(arc.FileHead.WinSize, arc.FileHead.Solid);
                unpack.SetDestSize(arc.FileHead.UnpSize);
                unpack.DoUnpack(arc.FileHead.UnpVer, arc.FileHead.Solid);
            }
            const size_t written = static_cast<size_t>(io.GetWrittenSize());
            return (written > 0u) ? std::expected<size_t, ArchiveError>(written)
                                  : std::unexpected(ArchiveError::CorruptData);
        }

        // Solid RAR stateful stream with backward-jump reset and 10,000-entry skip fuse.
        if (!solid_) {
            solid_ = std::make_unique<SolidCtx>();
            if (!solid_->Reset(data_.data(), data_.size())) return std::unexpected(ArchiveError::CorruptData);
        } else if ((solid_->next_index > index || !solid_->unpack) &&
                   !solid_->Reset(data_.data(), data_.size())) {
            return std::unexpected(ArchiveError::CorruptData);
        }

        size_t skipped = 0;
        while (solid_->next_index <= index) {
            if (++skipped > kRarSolidMaxSkipEntries) {
                solid_->Reset(data_.data(), data_.size());
                return std::unexpected(ArchiveError::SolidSkipFuseTripped);
            }
            if (solid_->arc->ReadHeader() <= 0) {
                solid_->Reset(data_.data(), data_.size());
                return std::unexpected(ArchiveError::CorruptData);
            }
            if (solid_->arc->GetHeaderType() != HEAD_FILE) {
                solid_->arc->SeekToNext();
                continue;
            }
            if (solid_->arc->FileHead.Dir || solid_->arc->FileHead.UnpSize == 0) {
                solid_->arc->SeekToNext();
                continue;
            }

            const int64_t unp_sz = solid_->arc->FileHead.UnpSize;
            const bool is_target = (solid_->next_index == index);
            if (unp_sz < 0 || (is_target && static_cast<uint64_t>(unp_sz) != target.uncomp_size)) {
                solid_->Reset(data_.data(), data_.size());
                return std::unexpected(ArchiveError::CorruptData);
            }
            solid_->io->SetMemorySource(const_cast<uint8_t*>(data_.data()), data_.size());
            solid_->io->SetMemoryPos(static_cast<size_t>(solid_->arc->Tell()));
            solid_->io->SetPackedSize(solid_->arc->FileHead.PackSize);
            solid_->io->SetFiles(solid_->arc.get(), nullptr);

            if (is_target) {
                solid_->io->SetMemoryDest(dst.data(), dst.size());
            } else {
                solid_->io->SetMemoryDest(nullptr, 0);
            }

            const bool solid_flag = solid_->arc->FileHead.Solid && (solid_->next_index > 0u);
            if (solid_->arc->FileHead.Method == 0) {
                if (is_target) {
                    const size_t pos = static_cast<size_t>(solid_->arc->Tell());
                    if (pos > data_.size() || static_cast<uint64_t>(unp_sz) > data_.size() - pos) {
                        solid_->Reset(data_.data(), data_.size());
                        return std::unexpected(ArchiveError::CorruptData);
                    }
                    solid_->io->UnpWrite(const_cast<uint8_t*>(data_.data()) + pos, static_cast<size_t>(unp_sz));
                }
            } else {
                if (!solid_->unpack) return std::unexpected(ArchiveError::CorruptData);
                solid_->unpack->Init(solid_->arc->FileHead.WinSize, solid_flag);
                solid_->unpack->SetDestSize(unp_sz);
                solid_->unpack->DoUnpack(solid_->arc->FileHead.UnpVer, solid_flag);
            }

            solid_->arc->SeekToNext();
            ++solid_->next_index;

            if (is_target) {
                const size_t written = static_cast<size_t>(solid_->io->GetWrittenSize());
                return (written > 0u) ? std::expected<size_t, ArchiveError>(written)
                                      : std::unexpected(ArchiveError::CorruptData);
            }
        }
        return std::unexpected(ArchiveError::CorruptData);
    }

    void PurgeState() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        solid_.reset();
    }

private:
    struct SolidCtx {
        std::unique_ptr<::Archive> arc;
        std::unique_ptr<::ComprDataIO> io;
        std::unique_ptr<::Unpack> unpack;
        size_t next_index = 0;

        bool Reset(const uint8_t* ptr, size_t sz) {
            unpack.reset();
            io = std::make_unique<::ComprDataIO>();
            arc = std::make_unique<::Archive>();
            next_index = 0;
            static_cast<::File&>(*arc).SetMemoryBuffer(const_cast<byte*>(ptr), sz);
            if (!arc->IsArchive(true)) return false;
            io->SetMemorySource(const_cast<uint8_t*>(ptr), sz);
            io->SetFiles(arc.get(), nullptr);
            unpack = std::make_unique<::Unpack>(io.get());
            return true;
        }
    };

    std::vector<uint8_t>      owned_;
    std::span<const uint8_t>  data_;
    bool                      is_solid_ = false;
    std::vector<ArchiveEntry> entries_;
    mutable std::mutex        mtx_;
    mutable std::unique_ptr<SolidCtx> solid_;
};

} // namespace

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

std::expected<std::unique_ptr<IArchive>, ArchiveError> OpenArchive(qv::core::IByteSource& src) {
    const uint64_t sz = src.Size();
    if (sz < 7u || sz > kMaxArchiveBytes) return std::unexpected(ArchiveError::InvalidFormat);

    std::vector<uint8_t> owned;
    std::span<const uint8_t> view;
    if (src.IsMapped()) {
        view = src.MappedView();
    } else {
        owned.resize(static_cast<size_t>(sz));
        size_t off = 0;
        while (off < owned.size()) {
            const size_t rd = src.ReadAt(off, std::span<uint8_t>(owned.data() + off, owned.size() - off));
            if (rd == 0u) break;
            off += rd;
        }
        owned.resize(off);
        view = owned;
    }
    if (view.size() < 7u) return std::unexpected(ArchiveError::InvalidFormat);

    // Detect RAR4/RAR5 magic ("Rar!\x1A\x07")
    static constexpr uint8_t kRarSig[6] = {'R', 'a', 'r', '!', 0x1Au, 0x07u};
    if (std::memcmp(view.data(), kRarSig, 6) == 0) {
        auto rar = std::make_unique<RarArchiveImpl>(std::move(owned), view);
        const ArchiveError err = rar->Parse();
        if (err != ArchiveError::Ok) return std::unexpected(err);
        return rar;
    }

    auto zip = std::make_unique<ZipArchiveImpl>(std::move(owned), view);
    const ArchiveError err = zip->Parse();
    if (err != ArchiveError::Ok) return std::unexpected(err);
    return zip;
}

ArchiveError ExtractZipToSink(const IArchive& zip_archive,
                              const ZipExtractSink& sink,
                              const ZipExtractLimits& limits) {
    if (zip_archive.Format() != ArchiveFormat::Zip || !sink.write_file) {
        return ArchiveError::InvalidFormat;
    }
    const size_t count = zip_archive.EntryCount();
    if (count > limits.max_entries) return ArchiveError::BudgetExceeded;

    std::vector<std::string> written_paths;
    written_paths.reserve(count);
    auto rollback = [&]() {
        if (!sink.delete_file) return;
        for (size_t i = written_paths.size(); i > 0u; --i) {
            sink.delete_file(sink.ctx, written_paths[i - 1u]);
        }
    };

    uint64_t total_written = 0;
    std::vector<uint8_t> scratch;
    for (size_t i = 0; i < count; ++i) {
        const ArchiveEntry* e = zip_archive.EntryAt(i);
        if (!e) { rollback(); return ArchiveError::CorruptData; }

        auto norm = NormalizeArchiveEntryPath(e->name_utf8);
        if (!norm.has_value()) { rollback(); return ArchiveError::PathTraversal; }

        if (e->uncomp_size > limits.max_single_bytes ||
            total_written + e->uncomp_size > limits.max_total_bytes) {
            rollback();
            return ArchiveError::BudgetExceeded;
        }

        scratch.resize(e->uncomp_size);
        auto res = zip_archive.ExtractEntry(i, scratch);
        if (!res.has_value()) { rollback(); return res.error(); }

        if (!sink.write_file(sink.ctx, *norm, std::span<const uint8_t>(scratch.data(), *res))) {
            rollback();
            return ArchiveError::CorruptData;
        }
        written_paths.push_back(std::move(*norm));
        total_written += *res;
    }
    return ArchiveError::Ok;
}

} // namespace qv::codecs
