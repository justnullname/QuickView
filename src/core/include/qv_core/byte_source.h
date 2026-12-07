#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace qv::core {

// Read-only byte source abstraction (memory-mapped file or streaming reader).
class IByteSource {
public:
    virtual ~IByteSource() = default;
    virtual uint64_t Size() const noexcept = 0;
    virtual bool IsMapped() const noexcept = 0;
    // Returns mapped view when IsMapped() is true; empty span otherwise.
    virtual std::span<const uint8_t> MappedView() const noexcept = 0;
    // Reads up to dst.size() bytes starting at offset; returns bytes read.
    virtual size_t ReadAt(uint64_t offset, std::span<uint8_t> dst) noexcept = 0;
};

} // namespace qv::core
