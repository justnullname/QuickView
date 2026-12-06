#pragma once
/*
 * Perceptual, Color-Layout, and Quantized Vector Feature Utilities
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include <windows.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace QuickView::Similarity {

// Fast non-cryptographic 64-bit file fingerprint sampling head/mid/tail 16KB + file size.
inline uint64_t ComputeFastFileHash(const wchar_t* filePath, uint64_t fileSize) noexcept {
    if (!filePath || filePath[0] == L'\0') return 0;

    HANDLE hFile = CreateFileW(
        filePath,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return 0;

    auto mix64 = [](uint64_t x) noexcept -> uint64_t {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    };

    auto hashBytes = [](uint64_t h, const uint8_t* data, size_t len) noexcept -> uint64_t {
        const size_t words = len / 8;
        for (size_t i = 0; i < words; ++i) {
            uint64_t w = 0;
            std::memcpy(&w, data + i * 8, 8);
            h ^= w;
            h *= 0x100000001b3ULL;
            h = std::rotl(h, 27);
        }
        for (size_t i = words * 8; i < len; ++i) {
            h ^= static_cast<uint64_t>(data[i]);
            h *= 0x100000001b3ULL;
        }
        return h;
    };

    uint64_t h = 0xcbf29ce484222325ULL ^ mix64(fileSize);
    constexpr size_t kChunk = 16384;
    uint8_t buf[kChunk]{};

    if (fileSize <= kChunk * 3) {
        DWORD br = 0;
        uint64_t totalRead = 0;
        while (ReadFile(hFile, buf, static_cast<DWORD>(kChunk), &br, nullptr) && br > 0) {
            h = hashBytes(h, buf, br);
            totalRead += br;
        }
        if (totalRead != fileSize) {
            CloseHandle(hFile);
            return 0;
        }
    } else {
        const uint64_t offsets[3] = {
            0ULL,
            (fileSize / 2ULL) - (kChunk / 2ULL),
            fileSize - kChunk
        };
        for (uint64_t off : offsets) {
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(off);
            if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN)) {
                CloseHandle(hFile);
                return 0;
            }
            DWORD br = 0;
            if (!ReadFile(hFile, buf, static_cast<DWORD>(kChunk), &br, nullptr) || br != kChunk) {
                CloseHandle(hFile);
                return 0;
            }
            h = hashBytes(h, buf, br);
        }
    }

    CloseHandle(hFile);
    const uint64_t out = mix64(h);
    return (out == 0) ? 1ULL : out;
}

// Byte-for-byte streaming verification for L0 exact-match candidates (invoked only on
// matching fastHash + fileSize pairs, so zero overhead on non-duplicate paths).
inline bool AreFilesByteIdentical(const wchar_t* pathA, const wchar_t* pathB, uint64_t expectedSize) noexcept {
    if (!pathA || !pathB || pathA[0] == L'\0' || pathB[0] == L'\0' || expectedSize == 0) return false;

    auto openRead = [](const wchar_t* p) noexcept -> HANDLE {
        return CreateFileW(
            p, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    };

    HANDLE hA = openRead(pathA);
    if (hA == INVALID_HANDLE_VALUE) return false;
    HANDLE hB = openRead(pathB);
    if (hB == INVALID_HANDLE_VALUE) {
        CloseHandle(hA);
        return false;
    }

    struct HandleGuard {
        HANDLE a, b;
        ~HandleGuard() noexcept {
            if (a != INVALID_HANDLE_VALUE) CloseHandle(a);
            if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
        }
    } guard{ hA, hB };

    LARGE_INTEGER szA{}, szB{};
    if (!GetFileSizeEx(hA, &szA) || !GetFileSizeEx(hB, &szB)) return false;
    if (szA.QuadPart <= 0 || szA.QuadPart != szB.QuadPart ||
        static_cast<uint64_t>(szA.QuadPart) != expectedSize) {
        return false;
    }

    constexpr DWORD kChunk = 32768u;
    uint8_t bufA[kChunk];
    uint8_t bufB[kChunk];
    uint64_t remaining = expectedSize;
    while (remaining > 0) {
        const DWORD toRead = (remaining < kChunk) ? static_cast<DWORD>(remaining) : kChunk;
        DWORD gotA = 0, gotB = 0;
        if (!ReadFile(hA, bufA, toRead, &gotA, nullptr) || !ReadFile(hB, bufB, toRead, &gotB, nullptr)) {
            return false;
        }
        if (gotA != toRead || gotB != toRead) return false;
        if (std::memcmp(bufA, bufB, toRead) != 0) return false;
        remaining -= toRead;
    }
    return true;
}

// Compute grayscale luma standard deviation on a subsampled grid to detect flat/solid images.
inline float ComputeGrayStdDev(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride) noexcept {
    if (!bgra || w == 0 || h == 0 || w > 65536u || h > 65536u ||
        static_cast<uint64_t>(stride) < static_cast<uint64_t>(w) * 4u) return 0.0f;
    const uint32_t stepX = (std::max)(1u, w / 32u);
    const uint32_t stepY = (std::max)(1u, h / 32u);

    double sum = 0.0;
    double sumSq = 0.0;
    uint64_t count = 0;

    for (uint32_t y = 0; y < h; y += stepY) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < w; x += stepX) {
            const uint8_t* px = row + static_cast<size_t>(x) * 4;
            const double yLuma = 0.114 * px[0] + 0.587 * px[1] + 0.299 * px[2];
            sum += yLuma;
            sumSq += yLuma * yLuma;
            ++count;
        }
    }
    if (count == 0) return 0.0f;
    const double mean = sum / static_cast<double>(count);
    const double var = (std::max)(0.0, (sumSq / static_cast<double>(count)) - mean * mean);
    return static_cast<float>(std::sqrt(var));
}

// 256-bit perceptual fingerprint: 128-bit DCT pHash + 128-bit gradient dHash.
inline void Compute256BitHash(
    const uint8_t* bgra,
    uint32_t w,
    uint32_t h,
    uint32_t stride,
    uint64_t outHash[4]
) noexcept {
    outHash[0] = outHash[1] = outHash[2] = outHash[3] = 0;
    if (!bgra || w == 0 || h == 0 || w > 65536u || h > 65536u ||
        static_cast<uint64_t>(stride) < static_cast<uint64_t>(w) * 4u) return;

    // 1. Area-box downsample to 32x32 grayscale
    float gray32[32][32]{};
    for (uint32_t gy = 0; gy < 32; ++gy) {
        const uint32_t y0 = static_cast<uint32_t>((static_cast<uint64_t>(gy) * h) / 32ull);
        const uint32_t y1 = (std::max)(y0 + 1, static_cast<uint32_t>((static_cast<uint64_t>(gy + 1) * h) / 32ull));
        for (uint32_t gx = 0; gx < 32; ++gx) {
            const uint32_t x0 = static_cast<uint32_t>((static_cast<uint64_t>(gx) * w) / 32ull);
            const uint32_t x1 = (std::max)(x0 + 1, static_cast<uint32_t>((static_cast<uint64_t>(gx + 1) * w) / 32ull));
            double acc = 0.0;
            uint32_t cnt = 0;
            for (uint32_t y = y0; y < y1 && y < h; ++y) {
                const uint8_t* row = bgra + static_cast<size_t>(y) * stride;
                for (uint32_t x = x0; x < x1 && x < w; ++x) {
                    const uint8_t* px = row + static_cast<size_t>(x) * 4;
                    acc += 0.114 * px[0] + 0.587 * px[1] + 0.299 * px[2];
                    ++cnt;
                }
            }
            gray32[gy][gx] = cnt ? static_cast<float>(acc / cnt) : 0.0f;
        }
    }

    // 2. Separable 2D DCT (top-left 12x12 -> 128 low-frequency coefficients excluding DC)
    static const auto cosTable = []() noexcept {
        constexpr float kPi = 3.14159265358979323846f;
        std::array<std::array<float, 32>, 12> table{};
        for (int k = 0; k < 12; ++k) {
            for (int n = 0; n < 32; ++n) {
                table[k][n] = std::cos((kPi / 32.0f) * (static_cast<float>(n) + 0.5f) * static_cast<float>(k));
            }
        }
        return table;
    }();

    float tmp[32][12]{};
    for (int y = 0; y < 32; ++y) {
        for (int u = 0; u < 12; ++u) {
            float s = 0.0f;
            for (int x = 0; x < 32; ++x) {
                s += gray32[y][x] * cosTable[u][x];
            }
            tmp[y][u] = s;
        }
    }

    float dctVals[128]{};
    int idx = 0;
    for (int v = 0; v < 12 && idx < 128; ++v) {
        for (int u = 0; u < 12 && idx < 128; ++u) {
            if (u == 0 && v == 0) continue; // skip DC
            float s = 0.0f;
            for (int y = 0; y < 32; ++y) {
                s += tmp[y][u] * cosTable[v][y];
            }
            dctVals[idx++] = s;
        }
    }

    float sortedDct[128];
    std::memcpy(sortedDct, dctVals, sizeof(dctVals));
    std::nth_element(sortedDct, sortedDct + 64, sortedDct + 128);
    const float median = sortedDct[64];

    for (int i = 0; i < 128; ++i) {
        if (dctVals[i] > median) {
            outHash[i / 64] |= (1ULL << (i % 64));
        }
    }

    // 3. Spatial dHash (64 horizontal diffs on 9x8 + 64 vertical diffs on 8x9 = 128 bits)
    float g9x8[8][9]{};
    for (uint32_t gy = 0; gy < 8; ++gy) {
        for (uint32_t gx = 0; gx < 9; ++gx) {
            const uint32_t sx = (gx * 32) / 9;
            const uint32_t sy = (gy * 32) / 8;
            g9x8[gy][gx] = gray32[sy][sx];
        }
    }
    int bit = 0;
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            if (g9x8[y][x] < g9x8[y][x + 1]) {
                outHash[2] |= (1ULL << bit);
            }
            ++bit;
        }
    }

    float g8x9[9][8]{};
    for (uint32_t gy = 0; gy < 9; ++gy) {
        for (uint32_t gx = 0; gx < 8; ++gx) {
            const uint32_t sx = (gx * 32) / 8;
            const uint32_t sy = (gy * 32) / 9;
            g8x9[gy][gx] = gray32[sy][sx];
        }
    }
    bit = 0;
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            if (g8x9[y][x] < g8x9[y + 1][x]) {
                outHash[3] |= (1ULL << bit);
            }
            ++bit;
        }
    }
}

inline float PerceptualSimilarity256(const uint64_t a[4], const uint64_t b[4]) noexcept {
    int dist = 0;
    for (int i = 0; i < 4; ++i) {
        dist += std::popcount(a[i] ^ b[i]);
    }
    return 1.0f - (static_cast<float>(dist) / 256.0f);
}

// 32-byte Opponent Chrominance Grid Descriptor (4x4 grid x (Cb, Cr) signed int8).
// Sensitive to hue/saturation changes (color variants), tolerant to uniform exposure/compression.
inline void ComputeColorLayout32B(
    const uint8_t* bgra,
    uint32_t w,
    uint32_t h,
    uint32_t stride,
    int8_t outCld[32]
) noexcept {
    std::memset(outCld, 0, 32);
    if (!bgra || w == 0 || h == 0 || w > 65536u || h > 65536u ||
        static_cast<uint64_t>(stride) < static_cast<uint64_t>(w) * 4u) return;

    for (uint32_t gy = 0; gy < 4; ++gy) {
        const uint32_t y0 = static_cast<uint32_t>((static_cast<uint64_t>(gy) * h) / 4ull);
        const uint32_t y1 = (std::max)(y0 + 1, static_cast<uint32_t>((static_cast<uint64_t>(gy + 1) * h) / 4ull));
        for (uint32_t gx = 0; gx < 4; ++gx) {
            const uint32_t x0 = static_cast<uint32_t>((static_cast<uint64_t>(gx) * w) / 4ull);
            const uint32_t x1 = (std::max)(x0 + 1, static_cast<uint32_t>((static_cast<uint64_t>(gx + 1) * w) / 4ull));
            double sumRg = 0.0;
            double sumYb = 0.0;
            uint32_t cnt = 0;
            const uint32_t stepY = (std::max)(1u, (y1 - y0) / 16u);
            const uint32_t stepX = (std::max)(1u, (x1 - x0) / 16u);
            for (uint32_t y = y0; y < y1 && y < h; y += stepY) {
                const uint8_t* row = bgra + static_cast<size_t>(y) * stride;
                for (uint32_t x = x0; x < x1 && x < w; x += stepX) {
                    const uint8_t* px = row + static_cast<size_t>(x) * 4;
                    const double b = px[0];
                    const double g = px[1];
                    const double r = px[2];
                    // Opponent chrominance: RG = R - G, YB = 0.5*(R + G) - B (range [-255, 255])
                    sumRg += (r - g);
                    sumYb += (0.5 * (r + g) - b);
                    ++cnt;
                }
            }
            const size_t cellIdx = static_cast<size_t>(gy * 4 + gx) * 2;
            if (cnt > 0) {
                const int rg = static_cast<int>(std::llround((sumRg / cnt) * 0.5));
                const int yb = static_cast<int>(std::llround((sumYb / cnt) * 0.5));
                outCld[cellIdx]     = static_cast<int8_t>(std::clamp(rg, -127, 127));
                outCld[cellIdx + 1] = static_cast<int8_t>(std::clamp(yb, -127, 127));
            }
        }
    }
}

inline float ComputeColorSimilarity32B(const int8_t a[32], const int8_t b[32]) noexcept {
    int sumDiff = 0;
    int sumMagA = 0;
    int sumMagB = 0;
    for (int i = 0; i < 32; ++i) {
        const int va = a[i];
        const int vb = b[i];
        sumDiff += std::abs(va - vb);
        sumMagA += std::abs(va);
        sumMagB += std::abs(vb);
    }
    // Both grayscale / near-achromatic -> colors match.
    if (sumMagA < 96 && sumMagB < 96) {
        return 1.0f;
    }
    const float denom = static_cast<float>((std::max)(sumMagA + sumMagB, 256));
    const float sim = 1.0f - (static_cast<float>(sumDiff) / denom);
    return std::clamp(sim, 0.0f, 1.0f);
}

// IEEE-754 float32 <-> float16 compact embedding conversion (no intrinsics portability hazard)
inline uint16_t FloatToFp16(float f) noexcept {
    if (!std::isfinite(f)) return 0;
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    const uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

inline float Fp16ToFloat(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t fBits = 0;
    if (exp == 0) {
        if (mant == 0) {
            fBits = sign;
        } else {
            // Subnormal
            uint32_t m = mant;
            uint32_t e = 127 - 14;
            while ((m & 0x400u) == 0) {
                m <<= 1;
                --e;
            }
            m &= 0x3FFu;
            fBits = sign | (e << 23) | (m << 13);
        }
    } else if (exp == 31) {
        fBits = sign | 0x7F800000u | (mant << 13);
    } else {
        fBits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &fBits, 4);
    return out;
}

inline void QuantizeBinary64Words(const float* emb, size_t dim, uint64_t* outWords, size_t wordCount) noexcept {
    std::memset(outWords, 0, wordCount * sizeof(uint64_t));
    const size_t limit = (std::min)(dim, wordCount * 64);
    for (size_t i = 0; i < limit; ++i) {
        if (emb[i] > 0.0f) {
            outWords[i / 64] |= (1ULL << (i % 64));
        }
    }
}

inline int BinaryHammingDistance(const uint64_t* a, const uint64_t* b, size_t wordCount) noexcept {
    int d = 0;
    for (size_t i = 0; i < wordCount; ++i) {
        d += std::popcount(a[i] ^ b[i]);
    }
    return d;
}

inline float CosineFp16(const uint16_t* a, const uint16_t* b, size_t dim) noexcept {
    if (!a || !b || dim == 0) return 0.0f;
    double dot = 0.0;
    double na = 0.0;
    double nb = 0.0;
    for (size_t i = 0; i < dim; ++i) {
        const double va = static_cast<double>(Fp16ToFloat(a[i]));
        const double vb = static_cast<double>(Fp16ToFloat(b[i]));
        if (!std::isfinite(va) || !std::isfinite(vb)) continue;
        dot += va * vb;
        na += va * va;
        nb += vb * vb;
    }
    const double denom = std::sqrt(na * nb);
    if (!(denom > 1e-8) || !std::isfinite(dot) || !std::isfinite(denom)) return 0.0f;
    return std::clamp(static_cast<float>(dot / denom), -1.0f, 1.0f);
}

} // namespace QuickView::Similarity
