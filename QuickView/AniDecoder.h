/*
 * QuickView Animated Cursor (.ani) Decoder & Animator - Public API
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include "ImageTypes.h"
#include <cstddef>
#include <cstdint>
#include <vector>
#include <wincodec.h>

namespace QuickView::AniDecoder {

struct AniFrameSlice {
    size_t offset = 0;
    size_t size = 0;
};

struct AniStep {
    uint32_t frameIndex = 0;
    uint32_t delayMs = 100;
};

struct ParsedAni {
    uint32_t headerWidth = 0;
    uint32_t headerHeight = 0;
    uint32_t bitCount = 0;
    uint32_t defaultJiffies = 6;
    uint32_t flags = 0; // bit 0: AF_ICON (ICO/CUR frames), bit 1: AF_SEQUENCE
    std::vector<AniFrameSlice> frames;
    std::vector<AniStep> steps;
};

// Fast RIFF 'ACON' signature check (zero allocation).
[[nodiscard]] bool IsAniMagic(const uint8_t* data, size_t size) noexcept;

// Parse RIFF 'ACON' container into zero-copy frame slices and step schedule.
[[nodiscard]] bool Parse(const uint8_t* data, size_t size, ParsedAni& out) noexcept;

// Lightweight header probe for dimensions and frame/step count without full pixel decode.
[[nodiscard]] bool ProbeHeader(const uint8_t* data, size_t size,
                               uint32_t& outWidth, uint32_t& outHeight,
                               uint32_t& outStepCount) noexcept;

// Decode a specific animation step into a premultiplied BGRA8888 RawImageFrame.
HRESULT DecodeStep(const uint8_t* data, size_t size,
                   const ParsedAni& parsed, uint32_t stepIndex,
                   IWICImagingFactory* wicFactory,
                   QuickView::RawImageFrame& outFrame);

// Convenience helper: parse and decode step 0 (used for thumbnails and single-frame .ani).
HRESULT DecodeFirstFrame(const uint8_t* data, size_t size,
                         IWICImagingFactory* wicFactory,
                         QuickView::RawImageFrame& outFrame,
                         uint32_t* outTotalSteps = nullptr);

} // namespace QuickView::AniDecoder
