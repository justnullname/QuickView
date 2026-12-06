/*
 * QuickView Lightweight EPS Embedded Preview Extractor - Header-Only
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

// Supports embedded preview extraction from Encapsulated PostScript (.eps) files
// with zero external dependencies (-fno-exceptions):
//   1. Binary DOS EPS (magic C5 D0 D3 C6): zero-copy TIFF or WMF preview slice
//   2. Adobe XMP Thumbnail (<xmpGImg:image> / <xapGImg:image>): Base64 JPEG preview
//   3. ASCII EPSI (%%BeginPreview: w h depth lines): 1/2/4/8-bit grayscale rasterizer

#include "ImageTypes.h"
#include <winerror.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <malloc.h>
#include <vector>

namespace QuickView::EpsPreview {

enum class PreviewKind : uint8_t {
    None = 0,
    Tiff,
    Wmf,
    XmpJpeg,
    Epsi
};

struct ExtractedPreview {
    PreviewKind kind = PreviewKind::None;
    size_t offset = 0;      // Byte offset of TIFF/WMF payload, or start of EPSI hex body
    size_t length = 0;      // Byte length of TIFF/WMF payload, or remaining scan range for EPSI
    uint32_t epsiWidth = 0;
    uint32_t epsiHeight = 0;
    uint32_t epsiDepth = 0; // 1, 2, 4, or 8 bits per pixel
    uint32_t epsiLines = 0;
};

namespace detail {

inline uint32_t ReadLE32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline bool IsTiffMagic(const uint8_t* p, size_t len) noexcept {
    if (!p || len < 8) return false;
    return (p[0] == 'I' && p[1] == 'I' && p[2] == 0x2A && p[3] == 0x00) ||
           (p[0] == 'M' && p[1] == 'M' && p[2] == 0x00 && p[3] == 0x2A);
}

inline int HexDigit(uint8_t c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline bool ParseUint(const uint8_t*& p, const uint8_t* end, uint32_t& out) noexcept {
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    if (p >= end || *p < '0' || *p > '9') return false;
    uint64_t val = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        val = val * 10u + static_cast<uint64_t>(*p - '0');
        if (val > 0xFFFFFFFFull) return false;
        ++p;
    }
    out = static_cast<uint32_t>(val);
    return true;
}

inline bool HasSubstr(const uint8_t* data, size_t len, const char* needle) noexcept {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || len < nlen) return false;
    for (size_t i = 0; i + nlen <= len; ++i) {
        if (std::memcmp(data + i, needle, nlen) == 0) return true;
    }
    return false;
}

// Fast memchr-anchored tag search over a byte range.
inline size_t FindTagInRange(const uint8_t* data, size_t start, size_t end,
                             const char* tag, size_t tagLen) noexcept {
    if (!data || tagLen == 0 || start >= end || (end - start) < tagLen) return SIZE_MAX;
    const uint8_t first = static_cast<uint8_t>(tag[0]);
    size_t pos = start;
    while (pos + tagLen <= end) {
        const void* hit = std::memchr(data + pos, first, (end - pos) - tagLen + 1);
        if (!hit) return SIZE_MAX;
        const size_t idx = static_cast<size_t>(static_cast<const uint8_t*>(hit) - data);
        if (std::memcmp(data + idx, tag, tagLen) == 0) return idx;
        pos = idx + 1;
    }
    return SIZE_MAX;
}

inline bool TryFindXmpJpegRange(const uint8_t* data, size_t size,
                                size_t scanStart, size_t scanEnd,
                                size_t& outOffset, size_t& outLength) noexcept {
    static constexpr char kOpenXmp[]  = "<xmpGImg:image>";
    static constexpr char kCloseXmp[] = "</xmpGImg:image>";
    static constexpr char kOpenXap[]  = "<xapGImg:image>";
    static constexpr char kCloseXap[] = "</xapGImg:image>";
    constexpr size_t kOpenLen = sizeof(kOpenXmp) - 1;
    constexpr size_t kCloseLen = sizeof(kCloseXmp) - 1;
    constexpr size_t kMaxBase64Bytes = 4u * 1024u * 1024u;

    if (!data || scanStart >= scanEnd || (scanEnd - scanStart) < kOpenLen) return false;
    // Single-pass '<' anchor scan for both <xmpGImg:image> and <xapGImg:image>
    size_t pos = scanStart;
    while (pos + kOpenLen <= scanEnd) {
        const void* hit = std::memchr(data + pos, '<', (scanEnd - pos) - kOpenLen + 1);
        if (!hit) return false;
        const size_t idx = static_cast<size_t>(static_cast<const uint8_t*>(hit) - data);
        const char* closeTag = nullptr;
        if (std::memcmp(data + idx, kOpenXmp, kOpenLen) == 0) {
            closeTag = kCloseXmp;
        } else if (std::memcmp(data + idx, kOpenXap, kOpenLen) == 0) {
            closeTag = kCloseXap;
        }
        if (closeTag) {
            const size_t bodyStart = idx + kOpenLen;
            const size_t closeLimit = (std::min<size_t>)(size, bodyStart + kMaxBase64Bytes);
            const size_t closePos = FindTagInRange(data, bodyStart, closeLimit, closeTag, kCloseLen);
            if (closePos != SIZE_MAX && closePos > bodyStart + 16u) {
                outOffset = bodyStart;
                outLength = closePos - bodyStart;
                return true;
            }
        }
        pos = idx + 1;
    }
    return false;
}

inline int8_t Base64Value(uint8_t c) noexcept {
    if (c >= 'A' && c <= 'Z') return static_cast<int8_t>(c - 'A');
    if (c >= 'a' && c <= 'z') return static_cast<int8_t>(c - 'a' + 26);
    if (c >= '0' && c <= '9') return static_cast<int8_t>(c - '0' + 52);
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

} // namespace detail

// Binary DOS EPS header magic: C5 D0 D3 C6 (30-byte binary wrapper)
[[nodiscard]] inline bool IsBinaryDosEps(const uint8_t* data, size_t size) noexcept {
    return data && size >= 30 &&
           data[0] == 0xC5u && data[1] == 0xD0u &&
           data[2] == 0xD3u && data[3] == 0xC6u;
}

// ASCII EPS header magic: starts with "%!PS-Adobe" and declares "EPSF" on the first line
[[nodiscard]] inline bool IsAsciiEps(const uint8_t* data, size_t size) noexcept {
    if (!data || size < 16) return false;
    static constexpr char kPsAdobe[] = "%!PS-Adobe";
    if (std::memcmp(data, kPsAdobe, 10) != 0) return false;
    const size_t lineLimit = (std::min<size_t>)(size, 96u);
    size_t lineEnd = 10;
    while (lineEnd < lineLimit && data[lineEnd] != '\r' && data[lineEnd] != '\n') {
        ++lineEnd;
    }
    return detail::HasSubstr(data + 10, lineEnd - 10, "EPSF");
}

// Strict magic signature detection safe for content-based format sniffing.
[[nodiscard]] inline bool IsEpsMagic(const uint8_t* data, size_t size) noexcept {
    return IsBinaryDosEps(data, size) || IsAsciiEps(data, size);
}

// Non-recursive extraction for text PostScript sections (XMP JPEG & ASCII EPSI).
[[nodiscard]] inline bool ExtractTextEpsPreview(const uint8_t* data, size_t size, ExtractedPreview& out) noexcept {
    if (!data || size < 16) return false;

    // Tolerate optional leading UTF-8 BOM or DOS Ctrl-D (0x04) prefix before PostScript header
    size_t hdrOff = 0;
    if (size >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
        hdrOff = 3;
    } else if (data[0] == 0x04) {
        hdrOff = 1;
    }
    if (size - hdrOff < 16 || data[hdrOff] != '%' || data[hdrOff + 1] != '!') return false;

    // 1. Adobe Illustrator / Photoshop XMP Base64 JPEG thumbnail (<xmpGImg:image> / <xapGImg:image>)
    // Scan first 4 MB (covers standard Illustrator header/XMP blocks) and last 512 KB (trailer XMP).
    {
        size_t xmpOff = 0, xmpLen = 0;
        const size_t headScan = (std::min<size_t>)(size, 4u * 1024u * 1024u);
        if (detail::TryFindXmpJpegRange(data, size, 0, headScan, xmpOff, xmpLen)) {
            out.kind = PreviewKind::XmpJpeg;
            out.offset = xmpOff;
            out.length = xmpLen;
            return true;
        }
        if (size > headScan) {
            const size_t tailCandidate = (size > 512u * 1024u) ? (size - 512u * 1024u) : headScan;
            const size_t tailStart = (std::max<size_t>)(headScan > 16u ? headScan - 16u : 0u, tailCandidate);
            if (detail::TryFindXmpJpegRange(data, size, tailStart, size, xmpOff, xmpLen)) {
                out.kind = PreviewKind::XmpJpeg;
                out.offset = xmpOff;
                out.length = xmpLen;
                return true;
            }
        }
    }

    // 2. ASCII EPSI (%%BeginPreview: width height depth lines)
    static constexpr char kBeginTag[] = "%%BeginPreview:";
    constexpr size_t kBeginTagLen = sizeof(kBeginTag) - 1;
    const size_t scanLimit = (std::min<size_t>)(size, 65536u);
    for (size_t i = 0; i + kBeginTagLen < scanLimit; ++i) {
        if (data[i] == '%' && (i == 0 || data[i - 1] == '\n' || data[i - 1] == '\r') &&
            std::memcmp(data + i, kBeginTag, kBeginTagLen) == 0) {
            const uint8_t* p = data + i + kBeginTagLen;
            const uint8_t* lineEnd = p;
            while (lineEnd < data + scanLimit && *lineEnd != '\r' && *lineEnd != '\n') ++lineEnd;

            uint32_t w = 0, h = 0, depth = 0, lines = 0;
            if (detail::ParseUint(p, lineEnd, w) &&
                detail::ParseUint(p, lineEnd, h) &&
                detail::ParseUint(p, lineEnd, depth) &&
                detail::ParseUint(p, lineEnd, lines)) {
                if (w > 0 && w <= 8192 && h > 0 && h <= 8192 &&
                    (depth == 1 || depth == 2 || depth == 4 || depth == 8)) {
                    size_t bodyStart = static_cast<size_t>(lineEnd - data);
                    while (bodyStart < size && (data[bodyStart] == '\r' || data[bodyStart] == '\n')) {
                        ++bodyStart;
                    }
                    out.kind = PreviewKind::Epsi;
                    out.offset = bodyStart;
                    out.length = size - bodyStart;
                    out.epsiWidth = w;
                    out.epsiHeight = h;
                    out.epsiDepth = depth;
                    out.epsiLines = lines;
                    return true;
                }
            }
        }
    }
    return false;
}

// Extract embedded preview descriptor (zero-copy). Returns true if a preview is found.
[[nodiscard]] inline bool ExtractPreview(const uint8_t* data, size_t size, ExtractedPreview& out) noexcept {
    out = ExtractedPreview{};
    if (!data || size < 16) return false;

    // 1. Binary DOS EPS (most common: Photoshop / Illustrator / CorelDRAW)
    if (IsBinaryDosEps(data, size)) {
        const uint32_t wmfOffset  = detail::ReadLE32(data + 12);
        const uint32_t wmfLength  = detail::ReadLE32(data + 16);
        const uint32_t tiffOffset = detail::ReadLE32(data + 20);
        const uint32_t tiffLength = detail::ReadLE32(data + 24);

        // Prefer embedded TIFF preview (higher color fidelity than legacy WMF)
        if (tiffLength >= 8 && tiffOffset >= 30 && tiffOffset <= size && tiffLength <= size - tiffOffset) {
            if (detail::IsTiffMagic(data + tiffOffset, tiffLength)) {
                out.kind = PreviewKind::Tiff;
                out.offset = tiffOffset;
                out.length = tiffLength;
                return true;
            }
        }
        // Fallback to embedded WMF preview
        if (wmfLength >= 18 && wmfOffset >= 30 && wmfOffset <= size && wmfLength <= size - wmfOffset) {
            out.kind = PreviewKind::Wmf;
            out.offset = wmfOffset;
            out.length = wmfLength;
            return true;
        }
        // Binary DOS EPS may still contain an XMP JPEG or EPSI preview inside its PostScript section
        const uint32_t psOffset = detail::ReadLE32(data + 4);
        const uint32_t psLength = detail::ReadLE32(data + 8);
        if (psLength >= 32 && psOffset >= 30 && psOffset <= size && psLength <= size - psOffset) {
            ExtractedPreview sub;
            if (ExtractTextEpsPreview(data + psOffset, psLength, sub)) {
                sub.offset += psOffset;
                out = sub;
                return true;
            }
        }
        return false;
    }

    return ExtractTextEpsPreview(data, size, out);
}

// Decode Base64 JPEG payload from <xmpGImg:image>, stripping whitespace and XML entities (e.g. &#xA;).
[[nodiscard]] inline bool DecodeXmpJpegBytes(const uint8_t* data, size_t size,
                                             const ExtractedPreview& preview,
                                             std::vector<uint8_t>& outJpeg) noexcept {
    outJpeg.clear();
    if (!data || preview.kind != PreviewKind::XmpJpeg ||
        preview.offset > size || preview.length > size - preview.offset || preview.length < 16u) {
        return false;
    }
    constexpr size_t kMaxDecodedBytes = 4u * 1024u * 1024u;
    const uint8_t* p = data + preview.offset;
    const uint8_t* end = p + preview.length;

    outJpeg.reserve((std::min)(kMaxDecodedBytes, (preview.length / 4u) * 3u + 4u));
    uint32_t accum = 0;
    int bits = 0;
    while (p < end) {
        const uint8_t c = *p++;
        if (c == '&') {
            // Skip XML character entities such as &#xA; / &#xD; / &#10;
            size_t skipped = 0;
            while (p < end && *p != ';' && skipped < 12u) {
                ++p;
                ++skipped;
            }
            if (p < end && *p == ';') ++p;
            continue;
        }
        if (c == '=') break;
        const int8_t v = detail::Base64Value(c);
        if (v < 0) continue;
        accum = (accum << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (outJpeg.size() >= kMaxDecodedBytes) {
                outJpeg.clear();
                return false;
            }
            outJpeg.push_back(static_cast<uint8_t>((accum >> bits) & 0xFFu));
        }
    }

    // Validate JPEG SOI marker (FF D8 FF)
    if (outJpeg.size() < 16u || outJpeg[0] != 0xFFu || outJpeg[1] != 0xD8u || outJpeg[2] != 0xFFu) {
        outJpeg.clear();
        return false;
    }
    return true;
}

// Rasterize an ASCII EPSI hex preview into a premultiplied BGRA8888 RawImageFrame.
inline HRESULT DecodeEpsiToFrame(const uint8_t* data, size_t size,
                                 const ExtractedPreview& preview,
                                 QuickView::RawImageFrame& outFrame) noexcept {
    if (!data || preview.kind != PreviewKind::Epsi || preview.offset >= size) {
        return E_INVALIDARG;
    }
    const uint32_t w = preview.epsiWidth;
    const uint32_t h = preview.epsiHeight;
    const uint32_t depth = preview.epsiDepth;
    if (w == 0 || h == 0 || w > 8192 || h > 8192 ||
        (depth != 1 && depth != 2 && depth != 4 && depth != 8)) {
        return E_INVALIDARG;
    }

    const uint64_t totalPixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (totalPixels > 64ull * 1024ull * 1024ull) return E_OUTOFMEMORY;

    const int stride = static_cast<int>(w) * 4;
    const size_t totalBytes = static_cast<size_t>(stride) * static_cast<size_t>(h);
    uint8_t* pixels = static_cast<uint8_t*>(_aligned_malloc(totalBytes, 64));
    if (!pixels) return E_OUTOFMEMORY;
    std::memset(pixels, 0xFF, totalBytes); // Default paper-white background

    // Each EPSI scanline is padded to a whole number of bytes (per Adobe EPSI spec).
    const uint32_t bytesPerRow = (w * depth + 7u) / 8u;
    const uint8_t* p = data + preview.offset;
    const size_t scanLen = (preview.length > 0 && preview.length <= size - preview.offset)
        ? preview.length
        : (size - preview.offset);
    const uint8_t* end = p + scanLen;

    auto readNextHexByte = [&]() noexcept -> int {
        int hi = -1;
        while (p < end) {
            const uint8_t c = *p;
            if (c == '%' && (p + 1 < end && p[1] == '%')) {
                // Reached %%EndPreview or another DSC comment
                return -1;
            }
            if (c == '%' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++p;
                continue;
            }
            const int d = detail::HexDigit(c);
            ++p;
            if (d < 0) continue;
            if (hi < 0) {
                hi = d;
            } else {
                return (hi << 4) | d;
            }
        }
        return -1;
    };

    const uint32_t pixelsPerByte = 8u / depth;
    const uint32_t sampleMask = (1u << depth) - 1u;
    bool decodedAnyRow = false;

    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* dstRow = pixels + static_cast<size_t>(y) * static_cast<size_t>(stride);
        uint32_t x = 0;
        bool rowTruncated = false;
        for (uint32_t bx = 0; bx < bytesPerRow; ++bx) {
            const int byteVal = readNextHexByte();
            if (byteVal < 0) {
                rowTruncated = true;
                break;
            }
            for (uint32_t k = 0; k < pixelsPerByte && x < w; ++k, ++x) {
                const uint32_t shift = (pixelsPerByte - 1u - k) * depth;
                const uint32_t sample = (static_cast<uint32_t>(byteVal) >> shift) & sampleMask;
                // Adobe EPSI convention: 0 = white (paper), max = black (ink)
                uint8_t gray = 255u;
                switch (depth) {
                    case 1: gray = sample ? 0u : 255u; break;
                    case 2: gray = static_cast<uint8_t>(255u - sample * 85u); break;
                    case 4: gray = static_cast<uint8_t>(255u - sample * 17u); break;
                    case 8: gray = static_cast<uint8_t>(255u - sample); break;
                    default: break;
                }
                dstRow[x * 4 + 0] = gray;
                dstRow[x * 4 + 1] = gray;
                dstRow[x * 4 + 2] = gray;
                dstRow[x * 4 + 3] = 255u;
            }
        }
        if (rowTruncated) break;
        decodedAnyRow = true;
    }

    if (!decodedAnyRow) {
        _aligned_free(pixels);
        return E_FAIL;
    }

    outFrame = QuickView::RawImageFrame();
    outFrame.pixels = pixels;
    outFrame.width = static_cast<int>(w);
    outFrame.height = static_cast<int>(h);
    outFrame.stride = stride;
    outFrame.format = QuickView::PixelFormat::BGRA8888;
    outFrame.quality = QuickView::DecodeQuality::Full;
    outFrame.memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
    outFrame.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
    outFrame.colorInfo.primaries = QuickView::ColorPrimaries::Unknown;
    outFrame.colorInfo.transfer = QuickView::TransferFunction::SRGB;
    outFrame.colorInfo.nominalBitDepth = 8;
    return S_OK;
}

} // namespace QuickView::EpsPreview
