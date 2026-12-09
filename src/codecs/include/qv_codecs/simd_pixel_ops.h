#pragma once
#include <cstddef>
#include <cstdint>

namespace qv::codecs::simd {

// Returns the active Google Highway target name (e.g. "AVX2", "SSE4", "NEON", "Scalar").
const char* GetActiveTargetName() noexcept;

// Unfilters a single PNG scanline in-place (filter_type 0..4, bpp in {1, 2, 3, 4, 6, 8}).
// prev may be nullptr for row 0 (treated as all zeros).
void PngUnfilterRow(uint8_t filter_type, uint8_t* curr, const uint8_t* prev,
                    size_t row_bytes, uint32_t bpp) noexcept;

// Converts packed 24-bit RGB row to 32-bit Straight BGRA8 (alpha = 255).
void ConvertRgb24ToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width) noexcept;

// Converts packed 48-bit RGB16 row (3x uint16) to 32-bit Straight BGRA8 (alpha = 255).
void ConvertRgb16ToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width,
                           bool is_little_endian) noexcept;

// Converts packed 64-bit RGBA16 row (4x uint16) to 32-bit Straight BGRA8.
void ConvertRgba16ToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width,
                            bool is_little_endian) noexcept;

// Swizzles RGBA8 <-> BGRA8 in-place without modifying alpha or premultiplying RGB.
void SwizzleRgbaToBgraInPlace(uint8_t* data, size_t pixel_count) noexcept;

// Swizzles RGBA8 -> BGRA8 into separate destination buffer (Straight Alpha).
void SwizzleRgbaToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width) noexcept;

// Premultiplies BGRA8 pixels in-place (Straight -> Premultiplied).
void PremultiplyBgraInPlace(uint8_t* data, uint32_t width, uint32_t height,
                            uint32_t stride) noexcept;

// Packs uint16_t channel array to uint8_t (taking upper 8 bits).
void Pack16To8(const uint16_t* src, uint8_t* dst, size_t sample_count) noexcept;

// Bilinear resize of Straight BGRA8 image.
void ResizeBilinearBgra(const uint8_t* src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                        uint8_t* dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride) noexcept;

// Sanitizes RGBA32F pixels in-place:
//   RGB: NaN -> 0.0f, +Inf -> +65504.0f, -Inf -> -65504.0f
//   Alpha: NaN -> 1.0f, clamped to [0.0f, 1.0f]
void SanitizeRgba32F(float* rgba, size_t pixel_count) noexcept;

// Finds peak BT.2020 luminance (0.2627*R + 0.6780*G + 0.0593*B) in RGBA32F buffer,
// skipping non-finite and negative values.
float FindPeakLuminanceFloat(const float* rgba, size_t pixel_count) noexcept;

// Converts linear RGBA32F (already sanitized) to Straight BGRA8 using sRGB OETF and [0,1] clamp.
void ConvertLinearRgba32FToBgra8(const float* src_rgba, uint32_t src_stride_floats,
                                 uint8_t* dst_bgra, uint32_t dst_stride_bytes,
                                 uint32_t width, uint32_t height, float exposure) noexcept;

// Converts RGBA32F to IEEE-754 half-float RGBA16F (4x uint16_t per pixel).
// Input must be pre-sanitized (finite, |v| <= 65504); uses round-to-nearest-even demotion.
void ConvertRgba32FToRgba16F(const float* src_rgba, uint16_t* dst_rgba16f,
                             size_t pixel_count) noexcept;

// Converts a big-endian PNG RGBA16 row to native-endian RGBA16U (src may be unaligned).
void ConvertRgba16BeToRgba16URow(const uint8_t* src, uint16_t* dst, uint32_t width) noexcept;

// Converts a big-endian PNG RGB16 row to native-endian RGBA16U with alpha = 65535.
void ConvertRgb16BeToRgba16URow(const uint8_t* src, uint16_t* dst, uint32_t width) noexcept;

} // namespace qv::codecs::simd
