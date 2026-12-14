#pragma once
#include "qv_core/byte_source.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace qv::core {

struct ByteReadBudget {
    const bool*              cancel_flag = nullptr;
    uint32_t                 max_total_bytes = 2u * 1024u * 1024u; // 2 MiB hard I/O cap
    uint32_t                 max_read_ops = 64u;                   // Max unmapped ReadAt syscalls
    const std::atomic<bool>* cancel_atomic = nullptr;
};

enum class ByteReadStatus : uint8_t {
    Ok = 0,
    Eof,
    Cancelled,
    BudgetExceeded,
    IoError
};

// Non-owning, zero-allocation buffered seeker over any IByteSource.
// Zero-copy fast path when src.IsMapped() is true; 4 KiB sliding window otherwise.
class SeekableByteReader final {
public:
    static constexpr size_t kWindowBytes = 4096u;

    explicit SeekableByteReader(IByteSource& src, ByteReadBudget budget = {}) noexcept
        : src_(src),
          size_(src.Size()),
          mapped_(src.IsMapped() ? src.MappedView() : std::span<const uint8_t>{}),
          budget_(budget) {}

    SeekableByteReader(const SeekableByteReader&) = delete;
    SeekableByteReader& operator=(const SeekableByteReader&) = delete;

    uint64_t Size() const noexcept { return size_; }
    uint64_t Tell() const noexcept { return pos_; }
    uint64_t Remaining() const noexcept { return (pos_ < size_) ? (size_ - pos_) : 0u; }
    ByteReadStatus LastStatus() const noexcept { return last_status_; }
    uint32_t BytesReadTotal() const noexcept { return bytes_read_total_; }
    uint32_t ReadOpCount() const noexcept { return read_ops_; }

    bool IsCancelled() const noexcept {
        if (budget_.cancel_flag && *budget_.cancel_flag) return true;
        if (budget_.cancel_atomic && budget_.cancel_atomic->load(std::memory_order_acquire)) return true;
        return false;
    }

    bool Seek(uint64_t abs_offset) noexcept {
        if (IsCancelled()) {
            last_status_ = ByteReadStatus::Cancelled;
            return false;
        }
        if (abs_offset > size_) {
            last_status_ = ByteReadStatus::Eof;
            return false;
        }
        pos_ = abs_offset;
        last_status_ = ByteReadStatus::Ok;
        return true;
    }

    bool Skip(uint64_t delta) noexcept {
        if (delta > Remaining()) {
            last_status_ = ByteReadStatus::Eof;
            return false;
        }
        return Seek(pos_ + delta);
    }

    // Reads exact dst.size() bytes at current cursor and advances Tell().
    bool ReadExact(std::span<uint8_t> dst) noexcept {
        if (dst.empty()) return true;
        if (IsCancelled()) {
            last_status_ = ByteReadStatus::Cancelled;
            return false;
        }
        if (dst.size() > Remaining()) {
            last_status_ = ByteReadStatus::Eof;
            return false;
        }
        if (!mapped_.empty() && pos_ <= mapped_.size() && dst.size() <= mapped_.size() - pos_) {
            std::memcpy(dst.data(), mapped_.data() + pos_, dst.size());
            pos_ += dst.size();
            last_status_ = ByteReadStatus::Ok;
            return true;
        }
        size_t copied = 0;
        while (copied < dst.size()) {
            const size_t rem_dst = dst.size() - copied;
            const bool in_window = (pos_ >= win_start_) && ((pos_ - win_start_) < win_len_);
            if (!in_window && rem_dst >= kWindowBytes) {
                if (!ReadDirect(dst.subspan(copied))) return false;
                copied = dst.size();
                break;
            }
            if (!EnsureWindow(pos_)) return false;
            const size_t win_off = static_cast<size_t>(pos_ - win_start_);
            const size_t avail = win_len_ - win_off;
            const size_t take = std::min(avail, rem_dst);
            std::memcpy(dst.data() + copied, win_ + win_off, take);
            pos_ += take;
            copied += take;
        }
        last_status_ = ByteReadStatus::Ok;
        return true;
    }

    // Reads exact dst.size() bytes at abs_offset without changing Tell().
    bool ReadExactAt(uint64_t abs_offset, std::span<uint8_t> dst) noexcept {
        const uint64_t saved = pos_;
        const bool ok = Seek(abs_offset) && ReadExact(dst);
        pos_ = saved;
        return ok;
    }

    bool ReadU16BE(uint16_t& out) noexcept {
        uint8_t b[2]{};
        if (!ReadExact(b)) return false;
        out = static_cast<uint16_t>((static_cast<uint16_t>(b[0]) << 8u) | b[1]);
        return true;
    }

    bool ReadU32BE(uint32_t& out) noexcept {
        uint8_t b[4]{};
        if (!ReadExact(b)) return false;
        out = (static_cast<uint32_t>(b[0]) << 24u) | (static_cast<uint32_t>(b[1]) << 16u) |
              (static_cast<uint32_t>(b[2]) << 8u) | static_cast<uint32_t>(b[3]);
        return true;
    }

    bool ReadU64BE(uint64_t& out) noexcept {
        uint32_t hi = 0, lo = 0;
        if (!ReadU32BE(hi) || !ReadU32BE(lo)) return false;
        out = (static_cast<uint64_t>(hi) << 32u) | static_cast<uint64_t>(lo);
        return true;
    }

    bool ReadU16LE(uint16_t& out) noexcept {
        uint8_t b[2]{};
        if (!ReadExact(b)) return false;
        out = static_cast<uint16_t>(b[0] | (static_cast<uint16_t>(b[1]) << 8u));
        return true;
    }

    bool ReadU32LE(uint32_t& out) noexcept {
        uint8_t b[4]{};
        if (!ReadExact(b)) return false;
        out = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8u) |
              (static_cast<uint32_t>(b[2]) << 16u) | (static_cast<uint32_t>(b[3]) << 24u);
        return true;
    }

private:
    bool ReadDirect(std::span<uint8_t> dst) noexcept {
        size_t done = 0;
        while (done < dst.size()) {
            if (IsCancelled()) {
                last_status_ = ByteReadStatus::Cancelled;
                return false;
            }
            if (read_ops_ >= budget_.max_read_ops || bytes_read_total_ >= budget_.max_total_bytes) {
                last_status_ = ByteReadStatus::BudgetExceeded;
                return false;
            }
            const uint32_t rem_budget = budget_.max_total_bytes - bytes_read_total_;
            const size_t want = static_cast<size_t>(
                std::min<uint64_t>({dst.size() - done, size_ - pos_, rem_budget}));
            if (want == 0u) {
                last_status_ = ByteReadStatus::BudgetExceeded;
                return false;
            }
            const size_t got = src_.ReadAt(pos_, dst.subspan(done, want));
            ++read_ops_;
            bytes_read_total_ += static_cast<uint32_t>(got);
            if (IsCancelled()) {
                last_status_ = ByteReadStatus::Cancelled;
                return false;
            }
            if (got == 0u) {
                last_status_ = ByteReadStatus::IoError;
                return false;
            }
            pos_ += got;
            done += got;
        }
        return true;
    }

    bool EnsureWindow(uint64_t abs_offset) noexcept {
        if (abs_offset >= win_start_ && (abs_offset - win_start_) < win_len_) {
            return true;
        }
        if (IsCancelled()) {
            last_status_ = ByteReadStatus::Cancelled;
            return false;
        }
        if (read_ops_ >= budget_.max_read_ops || bytes_read_total_ >= budget_.max_total_bytes) {
            last_status_ = ByteReadStatus::BudgetExceeded;
            return false;
        }
        const uint32_t rem_budget = budget_.max_total_bytes - bytes_read_total_;
        const size_t want = static_cast<size_t>(
            std::min<uint64_t>({kWindowBytes, size_ - abs_offset, rem_budget}));
        if (want == 0u) {
            last_status_ = ByteReadStatus::BudgetExceeded;
            return false;
        }
        const size_t got = src_.ReadAt(abs_offset, std::span<uint8_t>(win_, want));
        ++read_ops_;
        bytes_read_total_ += static_cast<uint32_t>(got);
        if (IsCancelled()) {
            last_status_ = ByteReadStatus::Cancelled;
            return false;
        }
        if (got == 0u) {
            last_status_ = ByteReadStatus::IoError;
            return false;
        }
        win_start_ = abs_offset;
        win_len_ = got;
        return true;
    }

    IByteSource&             src_;
    uint64_t                 size_ = 0;
    std::span<const uint8_t> mapped_{};
    ByteReadBudget           budget_{};
    uint64_t                 pos_ = 0;
    uint64_t                 win_start_ = 0;
    size_t                   win_len_ = 0;
    uint32_t                 bytes_read_total_ = 0;
    uint32_t                 read_ops_ = 0;
    ByteReadStatus           last_status_ = ByteReadStatus::Ok;
    uint8_t                  win_[kWindowBytes]{};
};

} // namespace qv::core
