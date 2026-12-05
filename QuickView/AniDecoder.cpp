/*
 * QuickView Animated Cursor (.ani) Decoder & Animator - Implementation
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "pch.h"
#include "AniDecoder.h"
#include "AnimationDecoder.h"
#include "IcoDecoder.h"
#include "MappedFile.h"
#include <algorithm>
#include <cstring>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace QuickView::AniDecoder {

namespace {

constexpr uint32_t kMaxAniFrames = 1024;
constexpr uint32_t kMaxAniSteps = 4096;
constexpr uint32_t kAfIconFlag = 0x00000001u;
constexpr size_t   kMaxAniRawDibBytes = 32u * 1024u * 1024u;

inline uint32_t ReadLE32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t ReadLE16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline bool MatchFourCC(const uint8_t* p, const char (&tag)[5]) noexcept {
    return p[0] == static_cast<uint8_t>(tag[0]) &&
           p[1] == static_cast<uint8_t>(tag[1]) &&
           p[2] == static_cast<uint8_t>(tag[2]) &&
           p[3] == static_cast<uint8_t>(tag[3]);
}

inline uint32_t JiffiesToMs(uint32_t jiffies) noexcept {
    if (jiffies == 0) return 100u; // Safe fallback when anih omits dispRate
    // 1 jiffy = 1/60 s = 16.6667 ms
    const uint64_t ms = (static_cast<uint64_t>(jiffies) * 1000ull + 30ull) / 60ull;
    if (ms < 16ull) return 16u;
    if (ms > 60000ull) return 60000u;
    return static_cast<uint32_t>(ms);
}

HRESULT DecodeRawDibPayload(const uint8_t* payload, size_t payloadSize,
                            IWICImagingFactory* wicFactory,
                            QuickView::RawImageFrame& outFrame) {
    if (!payload || payloadSize < 40 || payloadSize > kMaxAniRawDibBytes || !wicFactory) return E_INVALIDARG;
    const uint32_t biSize = ReadLE32(payload);
    if (biSize < 40 || biSize > payloadSize) return E_FAIL;

    const int32_t signedW = static_cast<int32_t>(ReadLE32(payload + 4));
    const int32_t signedH2 = static_cast<int32_t>(ReadLE32(payload + 8));
    if (signedW <= 0 || signedH2 <= 1) return E_FAIL;
    const uint32_t rawW = static_cast<uint32_t>(signedW);
    const uint32_t rawH = static_cast<uint32_t>(signedH2) / 2u;
    const uint16_t planes = ReadLE16(payload + 12);
    const uint16_t bpp = ReadLE16(payload + 14);
    if (rawW == 0 || rawW > 4096 || rawH == 0 || rawH > 4096) return E_FAIL;

    // Wrap raw DIB payload in a minimal 22-byte single-entry ICO container
    // so IcoDecoder + WIC handle all bit depths, palettes, and AND masks uniformly.
    std::vector<uint8_t> wrapped(22u + payloadSize);
    wrapped[0] = 0; wrapped[1] = 0;       // reserved
    wrapped[2] = 1; wrapped[3] = 0;       // type = ICO
    wrapped[4] = 1; wrapped[5] = 0;       // count = 1
    wrapped[6] = (rawW >= 256u) ? 0u : static_cast<uint8_t>(rawW);
    wrapped[7] = (rawH >= 256u) ? 0u : static_cast<uint8_t>(rawH);
    wrapped[8] = 0; wrapped[9] = 0;
    wrapped[10] = static_cast<uint8_t>(planes & 0xFFu);
    wrapped[11] = static_cast<uint8_t>((planes >> 8) & 0xFFu);
    wrapped[12] = static_cast<uint8_t>(bpp & 0xFFu);
    wrapped[13] = static_cast<uint8_t>((bpp >> 8) & 0xFFu);
    const uint32_t sz32 = static_cast<uint32_t>(payloadSize);
    wrapped[14] = static_cast<uint8_t>(sz32 & 0xFFu);
    wrapped[15] = static_cast<uint8_t>((sz32 >> 8) & 0xFFu);
    wrapped[16] = static_cast<uint8_t>((sz32 >> 16) & 0xFFu);
    wrapped[17] = static_cast<uint8_t>((sz32 >> 24) & 0xFFu);
    wrapped[18] = 22u; wrapped[19] = 0; wrapped[20] = 0; wrapped[21] = 0;
    std::memcpy(wrapped.data() + 22u, payload, payloadSize);

    std::vector<IcoDecoder::IcoEntryInfo> entries;
    if (!IcoDecoder::ParseDirectory(wrapped.data(), wrapped.size(), entries) || entries.empty()) {
        return E_FAIL;
    }
    return IcoDecoder::DecodeEntry(wrapped.data(), wrapped.size(), entries[0], wicFactory, outFrame);
}

HRESULT DecodeFrameSlice(const uint8_t* data, size_t size,
                         const AniFrameSlice& slice, uint32_t flags,
                         IWICImagingFactory* wicFactory,
                         QuickView::RawImageFrame& outFrame) {
    if (!data || !wicFactory || slice.offset > size || slice.size > size - slice.offset || slice.size < 6) {
        return E_INVALIDARG;
    }
    const uint8_t* payload = data + slice.offset;

    // Standard AF_ICON frame (or valid ICO/CUR header even when AF_ICON bit was omitted by buggy tools)
    std::vector<IcoDecoder::IcoEntryInfo> entries;
    if (IcoDecoder::ParseDirectory(payload, slice.size, entries) && !entries.empty()) {
        // ParseDirectory sorts by (area desc, bpp desc), so entries[0] is the highest-quality frame.
        return IcoDecoder::DecodeEntry(payload, slice.size, entries[0], wicFactory, outFrame);
    }

    // Legacy raw DIB cursor frame fallback
    if ((flags & kAfIconFlag) == 0u || slice.size >= 40) {
        return DecodeRawDibPayload(payload, slice.size, wicFactory, outFrame);
    }
    return E_FAIL;
}

} // namespace

bool IsAniMagic(const uint8_t* data, size_t size) noexcept {
    return data && size >= 12 &&
           MatchFourCC(data, "RIFF") &&
           MatchFourCC(data + 8, "ACON");
}

bool Parse(const uint8_t* data, size_t size, ParsedAni& out) noexcept {
    out = ParsedAni{};
    if (!IsAniMagic(data, size)) return false;

    const uint32_t riffLen = ReadLE32(data + 4);
    const size_t endLimit = (riffLen > 4 && static_cast<size_t>(riffLen) <= size - 8)
        ? (8u + static_cast<size_t>(riffLen))
        : size;

    bool hasAnih = false;
    uint32_t nStepsHdr = 0;
    std::vector<uint32_t> rates;
    std::vector<uint32_t> seq;

    size_t pos = 12;
    while (pos + 8 <= endLimit) {
        const uint8_t* hdr = data + pos;
        const uint32_t chunkSize = ReadLE32(hdr + 4);
        const size_t dataStart = pos + 8;
        if (dataStart > endLimit) break;
        const size_t avail = endLimit - dataStart;
        const size_t clampedSize = (chunkSize <= avail) ? static_cast<size_t>(chunkSize) : avail;

        if (MatchFourCC(hdr, "anih") && clampedSize >= 36) {
            const uint8_t* p = data + dataStart;
            const uint32_t cbSize = ReadLE32(p + 0);
            if (cbSize >= 36) {
                hasAnih = true;
                nStepsHdr          = ReadLE32(p + 8);
                out.headerWidth    = ReadLE32(p + 12);
                out.headerHeight   = ReadLE32(p + 16);
                out.bitCount       = ReadLE32(p + 20);
                out.defaultJiffies = ReadLE32(p + 28);
                out.flags          = ReadLE32(p + 32);
            }
        } else if (MatchFourCC(hdr, "rate")) {
            const size_t count = (std::min<size_t>)(clampedSize / 4u, kMaxAniSteps);
            rates.resize(count);
            for (size_t i = 0; i < count; ++i) {
                rates[i] = ReadLE32(data + dataStart + i * 4u);
            }
        } else if (MatchFourCC(hdr, "seq ")) {
            const size_t count = (std::min<size_t>)(clampedSize / 4u, kMaxAniSteps);
            seq.resize(count);
            for (size_t i = 0; i < count; ++i) {
                seq[i] = ReadLE32(data + dataStart + i * 4u);
            }
        } else if (MatchFourCC(hdr, "LIST") && clampedSize >= 4) {
            if (MatchFourCC(data + dataStart, "fram")) {
                size_t subPos = dataStart + 4;
                const size_t listEnd = dataStart + clampedSize;
                while (subPos + 8 <= listEnd && out.frames.size() < kMaxAniFrames) {
                    const uint8_t* subHdr = data + subPos;
                    const uint32_t subSize = ReadLE32(subHdr + 4);
                    const size_t subData = subPos + 8;
                    if (subData > listEnd) break;
                    const size_t subAvail = listEnd - subData;
                    const size_t subClamped = (subSize <= subAvail) ? static_cast<size_t>(subSize) : subAvail;

                    if (MatchFourCC(subHdr, "icon") && subClamped >= 6) {
                        out.frames.push_back(AniFrameSlice{ subData, subClamped });
                    }
                    const size_t advance = subClamped + (subClamped & 1u);
                    if (subData + advance <= subPos) break;
                    subPos = subData + advance;
                }
            }
        }

        const size_t padded = clampedSize + (clampedSize & 1u);
        if (dataStart + padded <= pos) break;
        pos = dataStart + padded;
    }

    if (out.frames.empty()) return false;

    const uint32_t frameCount = static_cast<uint32_t>(out.frames.size());
    uint32_t totalSteps = (hasAnih && nStepsHdr > 0)
        ? nStepsHdr
        : (!seq.empty() ? static_cast<uint32_t>(seq.size()) : frameCount);
    if (!seq.empty()) {
        totalSteps = (std::min<uint32_t>)(totalSteps, static_cast<uint32_t>(seq.size()));
    }
    totalSteps = (std::clamp<uint32_t>)(totalSteps, 1u, kMaxAniSteps);

    const uint32_t defaultMs = JiffiesToMs(hasAnih ? out.defaultJiffies : 6u);
    out.steps.reserve(totalSteps);
    for (uint32_t i = 0; i < totalSteps; ++i) {
        uint32_t frameIdx = (!seq.empty() && i < seq.size()) ? seq[i] : (i % frameCount);
        if (frameIdx >= frameCount) frameIdx = frameIdx % frameCount;
        const uint32_t stepMs = (i < rates.size()) ? JiffiesToMs(rates[i]) : defaultMs;
        out.steps.push_back(AniStep{ frameIdx, stepMs });
    }
    return !out.steps.empty();
}

bool ProbeHeader(const uint8_t* data, size_t size,
                 uint32_t& outWidth, uint32_t& outHeight,
                 uint32_t& outStepCount) noexcept {
    outWidth = 0;
    outHeight = 0;
    outStepCount = 0;

    ParsedAni parsed;
    if (!Parse(data, size, parsed) || parsed.frames.empty()) return false;

    outStepCount = static_cast<uint32_t>(parsed.steps.size());

    // Probe actual pixel dimensions from the first step's embedded ICO/CUR directory
    // because anih iWidth/iHeight is frequently 0 for AF_ICON cursors.
    const uint32_t firstIdx = parsed.steps[0].frameIndex;
    const auto& slice = parsed.frames[firstIdx];
    if (slice.offset <= size && slice.size <= size - slice.offset) {
        std::vector<IcoDecoder::IcoEntryInfo> entries;
        if (IcoDecoder::ParseDirectory(data + slice.offset, slice.size, entries) && !entries.empty()) {
            outWidth = entries[0].width;
            outHeight = entries[0].height;
            return outWidth > 0 && outHeight > 0;
        }
        if (slice.size >= 16) {
            const uint8_t* p = data + slice.offset;
            const uint32_t biSize = ReadLE32(p);
            if (biSize >= 40 && biSize <= slice.size) {
                const int32_t signedW = static_cast<int32_t>(ReadLE32(p + 4));
                const int32_t signedH2 = static_cast<int32_t>(ReadLE32(p + 8));
                if (signedW > 0 && signedH2 > 1) {
                    const uint32_t w = static_cast<uint32_t>(signedW);
                    const uint32_t h = static_cast<uint32_t>(signedH2) / 2u;
                    if (w > 0 && w <= 4096 && h > 0 && h <= 4096) {
                        outWidth = w;
                        outHeight = h;
                        return true;
                    }
                }
            }
        }
    }

    if (parsed.headerWidth > 0 && parsed.headerHeight > 0) {
        outWidth = parsed.headerWidth;
        outHeight = parsed.headerHeight;
        return true;
    }
    return false;
}

HRESULT DecodeStep(const uint8_t* data, size_t size,
                   const ParsedAni& parsed, uint32_t stepIndex,
                   IWICImagingFactory* wicFactory,
                   QuickView::RawImageFrame& outFrame) {
    if (parsed.steps.empty() || parsed.frames.empty()) return E_FAIL;
    if (stepIndex >= parsed.steps.size()) stepIndex = static_cast<uint32_t>(parsed.steps.size() - 1);

    const AniStep& step = parsed.steps[stepIndex];
    if (step.frameIndex >= parsed.frames.size()) return E_FAIL;

    HRESULT hr = DecodeFrameSlice(data, size, parsed.frames[step.frameIndex], parsed.flags, wicFactory, outFrame);
    if (FAILED(hr)) return hr;

    outFrame.quality = QuickView::DecodeQuality::Full;
    outFrame.frameMeta.index = stepIndex;
    outFrame.frameMeta.delayMs = step.delayMs;
    outFrame.frameMeta.totalFrames = static_cast<uint32_t>(parsed.steps.size());
    outFrame.frameMeta.disposal = QuickView::FrameDisposalMode::Keep;
    outFrame.frameMeta.isDelta = false;
    outFrame.frameMeta.rcLeft = 0;
    outFrame.frameMeta.rcTop = 0;
    outFrame.frameMeta.rcRight = outFrame.width;
    outFrame.frameMeta.rcBottom = outFrame.height;
    return S_OK;
}

HRESULT DecodeFirstFrame(const uint8_t* data, size_t size,
                         IWICImagingFactory* wicFactory,
                         QuickView::RawImageFrame& outFrame,
                         uint32_t* outTotalSteps) {
    ParsedAni parsed;
    if (!Parse(data, size, parsed)) return E_FAIL;
    if (outTotalSteps) *outTotalSteps = static_cast<uint32_t>(parsed.steps.size());
    return DecodeStep(data, size, parsed, 0, wicFactory, outFrame);
}

} // namespace QuickView::AniDecoder

namespace QuickView {

class AniAnimator final : public IAnimationDecoder {
public:
    AniAnimator() = default;
    ~AniAnimator() override = default;

    bool Initialize(std::shared_ptr<QuickView::MappedFile> file,
                    QuickView::PixelFormat /*preferredFormat*/) override {
        if (!file || !file->IsValid()) return false;
        m_mappedFile = std::move(file);
        m_nextStep = 0;

        if (!AniDecoder::Parse(m_mappedFile->data(), m_mappedFile->size(), m_parsed)) {
            return false;
        }
        return m_parsed.steps.size() > 1;
    }

    std::shared_ptr<RawImageFrame> GetNextFrame() override {
        if (!m_mappedFile || m_parsed.steps.empty()) return nullptr;
        if (m_nextStep >= m_parsed.steps.size()) return nullptr;
        auto frame = DecodeAt(m_nextStep);
        if (frame) {
            ++m_nextStep;
        }
        return frame;
    }

    std::shared_ptr<RawImageFrame> SeekToFrame(uint32_t targetIndex) override {
        if (!m_mappedFile || m_parsed.steps.empty()) return nullptr;
        if (targetIndex >= m_parsed.steps.size()) {
            targetIndex = static_cast<uint32_t>(m_parsed.steps.size() - 1);
        }
        auto frame = DecodeAt(targetIndex);
        if (frame) {
            m_nextStep = targetIndex + 1;
        }
        return frame;
    }

    uint32_t GetTotalFrames() const override {
        return static_cast<uint32_t>(m_parsed.steps.size());
    }

    bool IsAnimated() const override {
        return m_parsed.steps.size() > 1;
    }

private:
    std::shared_ptr<RawImageFrame> DecodeAt(uint32_t stepIndex) {
        // Thread-affine COM guard: AniAnimator may be initialized on a worker thread
        // and decoded/destroyed on a different thread, so never hold COM init across calls.
        struct ScopedComInit {
            bool owned = false;
            ScopedComInit() noexcept {
                owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
            }
            ~ScopedComInit() {
                if (owned) CoUninitialize();
            }
        } comGuard;

        ComPtr<IWICImagingFactory> wicFactory;
        HRESULT hrCreate = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_PPV_ARGS(&wicFactory));
        if (FAILED(hrCreate) || !wicFactory) {
            return nullptr;
        }

        auto frame = std::make_shared<RawImageFrame>();
        HRESULT hr = AniDecoder::DecodeStep(
            m_mappedFile->data(), m_mappedFile->size(),
            m_parsed, stepIndex, wicFactory.Get(), *frame);
        if (FAILED(hr) || !frame->pixels) return nullptr;
        return frame;
    }

    std::shared_ptr<QuickView::MappedFile> m_mappedFile;
    AniDecoder::ParsedAni m_parsed;
    uint32_t m_nextStep = 0;
};

std::unique_ptr<IAnimationDecoder> CreateAniAnimator() {
    return std::make_unique<AniAnimator>();
}

} // namespace QuickView
