#pragma once
// ============================================================================
// ImageTypes.h - Core Data Structures for Zero-Copy Rendering Pipeline
// ============================================================================
// This header defines the "standardized cargo box" (RawImageFrame) used
// throughout the rendering pipeline. All decoders produce this format,
// and the RenderEngine consumes it directly.
// ============================================================================

#include "DisplayColorInfo.h"
#include <cstdint>
#include <malloc.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>


namespace QuickView {

// ============================================================================
// Lightweight Callbacks (Zero-Exceptions, C-Style Context Passing)
// ============================================================================

struct MemoryDeleter {
  void (*pfn)(uint8_t *pixels, void *ctx) = nullptr;
  void *ctx = nullptr;
  void (*ctxDeleter)(void *ctx) =
      nullptr; // Optional: destroy heap-allocated ctx

  void Clear() noexcept {
    pfn = nullptr;
    ctx = nullptr;
    ctxDeleter = nullptr;
  }
  void operator()(uint8_t *pixels) const {
    if (pfn)
      pfn(pixels, ctx);
  }
  void DestroyCtx() {
    if (ctxDeleter && ctx) {
      ctxDeleter(ctx);
    }
    pfn = nullptr;
    ctx = nullptr;
    ctxDeleter = nullptr;
  }
  explicit operator bool() const { return pfn != nullptr; }

  static MemoryDeleter FromAlignedFree() {
    return {[](uint8_t *p, void *) { _aligned_free(p); }, nullptr, nullptr};
  }
  static MemoryDeleter FromDeleteArray() {
    return {[](uint8_t *p, void *) { delete[] p; }, nullptr, nullptr};
  }
  static MemoryDeleter FromFree() {
    return {[](uint8_t *p, void *) { free(p); }, nullptr, nullptr};
  }
};

struct SimplePredicate {
  bool (*pfn)(void *ctx) = nullptr;
  void *ctx = nullptr;

  void Clear() noexcept {
    pfn = nullptr;
    ctx = nullptr;
  }
  bool operator()() const { return pfn ? pfn(ctx) : false; }
  explicit operator bool() const { return pfn != nullptr; }
};

struct SimpleCallback {
  void (*pfn)(void *ctx) = nullptr;
  void *ctx = nullptr;

  void Clear() noexcept {
    pfn = nullptr;
    ctx = nullptr;
  }
  void operator()() const {
    if (pfn)
      pfn(ctx);
  }
  explicit operator bool() const { return pfn != nullptr; }
};

struct AllocatorCallback {
  uint8_t *(*pfn)(void *ctx, size_t size) = nullptr;
  void *ctx = nullptr;

  void Clear() noexcept {
    pfn = nullptr;
    ctx = nullptr;
  }
  uint8_t *operator()(size_t size) const {
    return pfn ? pfn(ctx, size) : nullptr;
  }
  explicit operator bool() const { return pfn != nullptr; }
};

struct FreeCallback {
  void (*pfn)(void *ctx, uint8_t *ptr) = nullptr;
  void *ctx = nullptr;

  void Clear() noexcept {
    pfn = nullptr;
    ctx = nullptr;
  }
  void operator()(uint8_t *ptr) const {
    if (pfn)
      pfn(ctx, ptr);
  }
  explicit operator bool() const { return pfn != nullptr; }
};

enum class PaintLayer : uint32_t {
    None    = 0,
    Static  = 1 << 0,   // Toolbar, Window Controls, Info Panel, Settings
    Dynamic = 1 << 1,   // HUD, OSD, Tooltip, Dialog
    Gallery = 1 << 2,   // Gallery Overlay
    Image   = 1 << 3,   // DComp Image Layer
    All     = 0xFF
};
inline PaintLayer operator|(PaintLayer a, PaintLayer b) {
    return static_cast<PaintLayer>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
inline PaintLayer operator&(PaintLayer a, PaintLayer b) {
    return static_cast<PaintLayer>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
inline bool HasLayer(PaintLayer flags, PaintLayer layer) {
    return (static_cast<uint32_t>(flags) & static_cast<uint32_t>(layer)) != 0;
}

// ============================================================================
// PixelFormat - Supported pixel formats for RawImageFrame
// ============================================================================
// D2D/Windows prefers BGRA. Some decoders output RGBA.
// RenderEngine handles format mapping to DXGI_FORMAT.
// ============================================================================
enum class PixelFormat : uint8_t {
    BGRA8888,           // D2D Native (DXGI_FORMAT_B8G8R8A8_UNORM) - Preferred
    BGRX8888,           // D2D Native (Opaque Alpha)
    RGBA8888,           // Some decoders (stb) - Compatible
    R32G32B32A32_FLOAT, // HDR (TinyEXR) - 128-bit floating point
    R16G16B16A16_UNORM, // HDR (HEIC/AVIF native PQ/HLG) - 64-bit unsigned normalized [0,1]
    R16G16B16A16_FLOAT, // HDR (WIC linearized scRGB) - 64-bit half-float, preserves >1.0
    SVG_XML,            // [D2D Native] Raw SVG XML Data
    SVG_WEBVIEW         // [DComp] Complex SVG for WebView2 composition rendering
};

// [v9.0] Decode Quality Tag (for Cache Validation)
enum class DecodeQuality : uint8_t {
    Preview = 0, // Embedded Thumb / Scaled / Fast
    Full = 1     // Full Resolution / Raw Decode
};

// [v9.1] Navigation Direction (for Prefetch)
enum class BrowseDirection {
    BACKWARD = -1,
    IDLE = 0,
    FORWARD = 1
};

// [v9.1] Task Priority
enum class Priority {
    Critical = 0, // On Screen (was Visible)
    High = 1,     // Next/Prev (was Preload)
    Low = 2,      // Further out (was Cached)
    Idle = 3      // Background
};

// ============================================================================
// GPU Multi-Layer Composition Types (Data-Driven Pipeline)
// ============================================================================

// GPU blend operation dispatch tag
enum class GpuBlendOp : uint8_t {
    None = 0,             // No blend - standard single layer
    UltraHdrGainMap = 1,  // ISO 21496-1 Gain Map composition
    // Future: AppleGainMap, AdobeGainMap, ...
};

// Auxiliary layer data (Gain Map, depth map, etc.)
// Lifetime managed by unique_ptr in RawImageFrame
struct AuxLayer {
    uint8_t* pixels = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;         // Bytes per row
    int bytesPerPixel = 1;  // 1 for grayscale Gain Map
    MemoryDeleter deleter;

    ~AuxLayer() {
        if (pixels && deleter) deleter(pixels);
        deleter.DestroyCtx();
        deleter.Clear();
        pixels = nullptr;
    }

    AuxLayer() = default;
    AuxLayer(const AuxLayer&) = delete;
    AuxLayer& operator=(const AuxLayer&) = delete;
    AuxLayer(AuxLayer&& o) noexcept
        : pixels(o.pixels), width(o.width), height(o.height),
          stride(o.stride), bytesPerPixel(o.bytesPerPixel),
          deleter(std::move(o.deleter)) {
        o.pixels = nullptr;
    }

    AuxLayer& operator=(AuxLayer&& o) noexcept {
        if (this != &o) {
            if (pixels && deleter) deleter(pixels);
            deleter.DestroyCtx();
            deleter.Clear();
            pixels = o.pixels;
            width = o.width;
            height = o.height;
            stride = o.stride;
            bytesPerPixel = o.bytesPerPixel;
            deleter = std::move(o.deleter);
            o.pixels = nullptr;
        }
        return *this;
    }

    std::unique_ptr<AuxLayer> Clone() const {
        if (!pixels || width <= 0 || height <= 0 || stride <= 0) return nullptr;
        const size_t size = static_cast<size_t>(stride) * static_cast<size_t>(height);
        if (size == 0) return nullptr;
        uint8_t* dst = static_cast<uint8_t*>(_aligned_malloc(size, 64));
        if (!dst) return nullptr;
        memcpy(dst, pixels, size);
        auto cloned = std::make_unique<AuxLayer>();
        cloned->width = width;
        cloned->height = height;
        cloned->stride = stride;
        cloned->bytesPerPixel = bytesPerPixel;
        cloned->pixels = dst;
        cloned->deleter = MemoryDeleter::FromAlignedFree();
        return cloned;
    }
};

// GPU shader constant buffer payload (strict 16-byte / float4 alignment)
// Layout MUST match HLSL cbuffer exactly. Each float3 is padded to float4.
//
// HLSL cbuffer GainMapParams : register(b0) {
//     float3 GainMapMin;    float _pad0;
//     float3 GainMapMax;    float _pad1;
//     float3 Gamma;         float _pad2;
//     float3 OffsetSdr;     float _pad3;
//     float3 OffsetHdr;     float _pad4;
//     float  HdrCapacityMin;
//     float  HdrCapacityMax;
//     float  TargetHeadroom;
//     float  BaseIsHdr;
//     uint   SdrWidth;
//     uint   SdrHeight;
//     uint   _pad5;
//     uint   _pad6;
// };
struct alignas(16) GpuShaderPayload {
    // Row 0: GainMapMin.xyz + pad
    float gainMapMin[3] = {0, 0, 0};    float _pad0 = 0;
    // Row 1: GainMapMax.xyz + pad
    float gainMapMax[3] = {1, 1, 1};    float _pad1 = 0;
    // Row 2: Gamma.xyz + pad
    float gamma[3] = {1, 1, 1};         float _pad2 = 0;
    // Row 3: OffsetSdr.xyz + pad
    float offsetSdr[3] = {0, 0, 0};     float _pad3 = 0;
    // Row 4: OffsetHdr.xyz + pad
    float offsetHdr[3] = {0, 0, 0};     float _pad4 = 0;
    // Row 5: scalar params
    float hdrCapacityMin = 0;
    float hdrCapacityMax = 1;
    float targetHeadroom = 0; // Filled at render time
    float baseIsHdr = 0;      // 0.0 or 1.0
    // Row 6: dimension info for UV calculation
    uint32_t sdrWidth = 0;
    uint32_t sdrHeight = 0;
    uint32_t _pad5 = 0;
    uint32_t _pad6 = 0;
};
static_assert(sizeof(GpuShaderPayload) % 16 == 0, "GpuShaderPayload must be 16-byte aligned for D3D11 cbuffer");

struct AuxLayerCallback {
  void (*pfn)(void *ctx, std::unique_ptr<AuxLayer> aux, GpuBlendOp op,
              GpuShaderPayload payload) = nullptr;
  void *ctx = nullptr;
  void (*ctxDeleter)(void *ctx) =
      nullptr; // Optional: destroy heap-allocated ctx

  void Clear() noexcept {
    pfn = nullptr;
    ctx = nullptr;
    ctxDeleter = nullptr;
  }
  void DestroyCtx() {
    if (ctxDeleter && ctx) {
      ctxDeleter(ctx);
    }
    pfn = nullptr;
    ctx = nullptr;
    ctxDeleter = nullptr;
  }
  void operator()(std::unique_ptr<AuxLayer> aux, GpuBlendOp op,
                  GpuShaderPayload payload) const {
    if (pfn)
      pfn(ctx, std::move(aux), op, payload);
  }
  explicit operator bool() const { return pfn != nullptr; }
};

// ============================================================================
// Animation Types
// ============================================================================
class IAnimationDecoder;

enum class FrameDisposalMode : uint8_t {
    Unspecified = 0,
    Keep = 1,                 // Core: do not dispose
    RestoreBackground = 2,    // Clear to transparent/bg
    RestorePrevious = 3       // Restore to state before this frame was drawn
};

struct AnimationFrameMeta {
    uint32_t index = 0;              // Frame counter
    uint32_t delayMs = 100;          // Delay before next frame in milliseconds
    FrameDisposalMode disposal = FrameDisposalMode::Keep; // Disposal method
    float blendOp = 0;               // usually 0 = over, 1 = source (APNG specific)
    bool isDelta = false;            // If this frame just updates a sub-rect
    int rcLeft = 0, rcTop = 0, rcRight = 0, rcBottom = 0; // Dirty rect details
    
    // Total frames info (if known from container)
    uint32_t totalFrames = 0;
};

// ============================================================================
// RawImageFrame - The Standardized Cargo Box
// ============================================================================
// Design Principles:
//   1. POD-like: Only data, no complex logic
//   2. Move-Only: No copying (raw pointer ownership)
//   3. Custom Deleter: Supports mixed memory sources (Arena, malloc, new)
//   4. Self-Cleaning: Destructor calls deleter automatically
// ============================================================================

struct RawImageFrame {
    // === Data Section ===
    uint8_t* pixels = nullptr;  // Raw pixel data pointer (nullptr if SVG)
    int width = 0;              // Image width in pixels
    int height = 0;             // Image height in pixels
    int stride = 0;             // Bytes per row (pitch), must be aligned
    PixelFormat format = PixelFormat::BGRA8888;
    
    // [v9.0] Quality Tag (Default to Preview to be safe)
    DecodeQuality quality = DecodeQuality::Preview;

    // [v5.4] Intrinsic Decoder Details (e.g. "4:2:0", "Progressive")
    std::wstring formatDetails;
    uint64_t sourceFileSize = 0;
    std::wstring sourceFormat;
    
    // [v8.7] EXIF Orientation (1-8)
    int exifOrientation = 1; /* 1 = Normal */

    std::vector<uint8_t> iccProfile;
    PixelColorInfo colorInfo;
    HdrStaticMetadata hdrMetadata;

    // Lazily populated by the render path. These avoid re-scanning large HDR
    // frames when the window repaints or tone-map settings are adjusted.
    mutable float measuredPeakScRgb = -1.0f;
    mutable float measuredAverageScRgb = -1.0f;

    // [v10.1] Original source dimensions (for Titan scaled base layers)
    // When width/height hold the scaled preview size (e.g. 3840x2160),
    // srcWidth/srcHeight preserve the true source resolution (e.g. 1080x9123).
    // Zero means width/height ARE the original dimensions (no scaling).
    int srcWidth = 0;
    int srcHeight = 0;

    // [v10.5] Physical Resolution (DPI)
    double dpiX = 96.0;
    double dpiY = 96.0;

    // Multi-page & ICO overview metadata (cached/IPC source of truth)
    uint32_t pageCount = 1;
    uint32_t currentPage = 0;
    bool supportsVectorRoi = false;
    std::string decoderPluginId;
    bool isIcoOverview = false;
    std::wstring icoFrameSummary;

    // [D2D Native] SVG Specific Data (Used only when format == SVG_XML)
    // Use unique_ptr to ensure zero overhead for non-SVG paths
    struct SvgData {
        std::vector<uint8_t> xmlData;  // Sanitized SVG Source
        float viewBoxW = 0;            // SVG Intrinsic Width
        float viewBoxH = 0;            // SVG Intrinsic Height
    };
    std::unique_ptr<SvgData> svg;  // nullptr = Non-SVG
    
    // Helper: SVG only call (D2D native SVG path)
    bool IsSvg() const { return format == PixelFormat::SVG_XML && svg; }
    
    // Helper: WebView2 DComp composition path (complex SVG)
    bool IsWebView() const { return format == PixelFormat::SVG_WEBVIEW && svg; }

    // [GPU Pipeline] Release auxiliary layer
    GpuBlendOp blendOp = GpuBlendOp::None;
    std::unique_ptr<AuxLayer> auxLayer;   // nullptr = single layer
    GpuShaderPayload shaderPayload;       // Only meaningful when blendOp != None
    
    // [v10.5] Animation Frame Metadata
    AnimationFrameMeta frameMeta;
    std::shared_ptr<IAnimationDecoder> animator; // Hand-off for animation player

    // === Lifecycle Management ===
    // Callback to release memory when frame is destroyed.
    // - For Arena: empty (Arena manages memory)
    // - For malloc (stb): MemoryDeleter wrapper
    // - For new[]: MemoryDeleter::FromDeleteArray()
    MemoryDeleter memoryDeleter;

    // [Async Gain Map] Callback to post AuxLayer back to main engine
    AuxLayerCallback onAuxLayerReady;

    // === Helper Methods ===
    
    /// Check if frame contains valid data (pixels for raster, or XML for SVG)
    [[nodiscard]] bool IsValid() const noexcept {
        // SVG frames don't have pixels, only XML data
        if ((format == PixelFormat::SVG_XML || format == PixelFormat::SVG_WEBVIEW) && svg && !svg->xmlData.empty()) {
            return true;
        }
        return pixels != nullptr && width > 0 && height > 0 && stride > 0;
    }
    
    /// Calculate total buffer size in bytes
    [[nodiscard]] size_t GetBufferSize() const noexcept {
        return static_cast<size_t>(stride) * static_cast<size_t>(height);
    }
    
    /// Get bytes per pixel based on format
    [[nodiscard]] int GetBytesPerPixel() const noexcept {
        switch (format) {
            case PixelFormat::BGRA8888:
            case PixelFormat::RGBA8888:
                return 4;
            case PixelFormat::R32G32B32A32_FLOAT:
                return 16;
            case PixelFormat::R16G16B16A16_UNORM:
            case PixelFormat::R16G16B16A16_FLOAT:
                return 8;
            default:
                return 4;
        }
    }
    
    // === Constructors & Destructor ===
    
    RawImageFrame() = default;
    
    ~RawImageFrame() {
        Release();
    }
    
    // === Move Semantics (No Copying) ===
    
    RawImageFrame(const RawImageFrame&) = delete;
    RawImageFrame& operator=(const RawImageFrame&) = delete;
    
    RawImageFrame(RawImageFrame&& other) noexcept {
        MoveFrom(std::move(other));
    }
    
    RawImageFrame& operator=(RawImageFrame&& other) noexcept {
        if (this != &other) {
            Release();  // Release current resources first
            MoveFrom(std::move(other));
        }
        return *this;
    }
    
    // === Manual Release ===
    
    /// Explicitly release resources (called by destructor)
    void Release() noexcept {
        if (pixels && memoryDeleter) {
            memoryDeleter(pixels);
        }
        pixels = nullptr;
        width = 0;
        height = 0;
        stride = 0;
        srcWidth = 0;
        srcHeight = 0;
        quality = DecodeQuality::Preview;
        sourceFileSize = 0;
        sourceFormat.clear();
        dpiX = 96.0;
        dpiY = 96.0;
        pageCount = 1;
        currentPage = 0;
        supportsVectorRoi = false;
        decoderPluginId.clear();
        isIcoOverview = false;
        icoFrameSummary.clear();
        memoryDeleter.DestroyCtx();
        memoryDeleter.Clear();
        onAuxLayerReady.DestroyCtx();
        onAuxLayerReady.Clear();
        svg.reset(); // [D2D Native] Release SVG data
        iccProfile.clear(); // Ensure it is cleared on reset
        colorInfo = {};
        hdrMetadata = {};
        exifOrientation = 1;
        measuredPeakScRgb = -1.0f;
        measuredAverageScRgb = -1.0f;
        // [GPU Pipeline] Release auxiliary layer
        auxLayer.reset();
        blendOp = GpuBlendOp::None;
        shaderPayload = {};
        frameMeta = {};
        animator.reset();
    }
    
    /// Detach pointer without calling deleter (transfers ownership out)
    [[nodiscard]] uint8_t* Detach() noexcept {
        uint8_t* temp = pixels;
        pixels = nullptr;
        memoryDeleter.Clear();
        return temp;
    }

    /// Promote this frame into a standalone heap-owned shared_ptr (zero-copy when already heap-backed).
    [[nodiscard]] std::shared_ptr<RawImageFrame> PromoteToStandalone() {
        if (!IsSvg() && !IsWebView()) {
            if (!pixels) {
                Release();
                return nullptr;
            }
            if (memoryDeleter.pfn == nullptr) {
                const size_t bufSize = GetBufferSize();
                if (bufSize == 0) {
                    Release();
                    return nullptr;
                }
                uint8_t* heapPixels = static_cast<uint8_t*>(_aligned_malloc(bufSize, 64));
                if (!heapPixels) {
                    Release();
                    return nullptr;
                }
                memcpy(heapPixels, pixels, bufSize);
                pixels = heapPixels;
                memoryDeleter = MemoryDeleter::FromAlignedFree();
            }
        }
        if (auxLayer && auxLayer->pixels && auxLayer->deleter.pfn == nullptr) {
            auto clonedAux = auxLayer->Clone();
            if (!clonedAux) {
                Release();
                return nullptr;
            }
            auxLayer = std::move(clonedAux);
        }
        onAuxLayerReady.DestroyCtx();
        onAuxLayerReady.Clear();
        return std::make_shared<RawImageFrame>(std::move(*this));
    }

    /// Deep-copy this frame into a new standalone heap-owned shared_ptr.
    [[nodiscard]] std::shared_ptr<RawImageFrame> CloneToStandalone() const {
        if (!IsSvg() && !IsWebView()) {
            const size_t bufSize = GetBufferSize();
            if (!pixels || bufSize == 0) return nullptr;
        }
        auto copy = std::make_shared<RawImageFrame>();
        copy->width = width;
        copy->height = height;
        copy->stride = stride;
        copy->format = format;
        copy->quality = quality;
        copy->formatDetails = formatDetails;
        copy->sourceFileSize = sourceFileSize;
        copy->sourceFormat = sourceFormat;
        copy->exifOrientation = exifOrientation;
        copy->iccProfile = iccProfile;
        copy->colorInfo = colorInfo;
        copy->hdrMetadata = hdrMetadata;
        copy->measuredPeakScRgb = measuredPeakScRgb;
        copy->measuredAverageScRgb = measuredAverageScRgb;
        copy->srcWidth = srcWidth;
        copy->srcHeight = srcHeight;
        copy->dpiX = dpiX;
        copy->dpiY = dpiY;
        copy->pageCount = pageCount;
        copy->currentPage = currentPage;
        copy->supportsVectorRoi = supportsVectorRoi;
        copy->decoderPluginId = decoderPluginId;
        copy->isIcoOverview = isIcoOverview;
        copy->icoFrameSummary = icoFrameSummary;
        copy->blendOp = blendOp;
        copy->shaderPayload = shaderPayload;
        copy->frameMeta = frameMeta;
        if (IsSvg() || IsWebView()) {
            if (svg) {
                copy->svg = std::make_unique<SvgData>(*svg);
            }
        } else {
            const size_t bufSize = GetBufferSize();
            uint8_t* heapPixels = static_cast<uint8_t*>(_aligned_malloc(bufSize, 64));
            if (!heapPixels) return nullptr;
            memcpy(heapPixels, pixels, bufSize);
            copy->pixels = heapPixels;
            copy->memoryDeleter = MemoryDeleter::FromAlignedFree();
            if (auxLayer && auxLayer->pixels) {
                copy->auxLayer = auxLayer->Clone();
                if (!copy->auxLayer) return nullptr;
            }
        }
        return copy;
    }

private:
    void MoveFrom(RawImageFrame&& other) noexcept {
        pixels = other.pixels;
        width = other.width;
        height = other.height;
        stride = other.stride;
        format = other.format;
        quality = other.quality;
        // [v5.6 Fix] Move formatDetails!
        formatDetails = std::move(other.formatDetails);
        sourceFileSize = other.sourceFileSize;
        sourceFormat = std::move(other.sourceFormat);
        exifOrientation = other.exifOrientation;
        iccProfile = std::move(other.iccProfile);
        colorInfo = other.colorInfo;
        hdrMetadata = other.hdrMetadata;
        measuredPeakScRgb = other.measuredPeakScRgb;
        measuredAverageScRgb = other.measuredAverageScRgb;
        srcWidth = other.srcWidth;
        srcHeight = other.srcHeight;
        dpiX = other.dpiX;
        dpiY = other.dpiY;
        pageCount = other.pageCount;
        currentPage = other.currentPage;
        supportsVectorRoi = other.supportsVectorRoi;
        decoderPluginId = std::move(other.decoderPluginId);
        isIcoOverview = other.isIcoOverview;
        icoFrameSummary = std::move(other.icoFrameSummary);
        memoryDeleter = std::move(other.memoryDeleter);
        onAuxLayerReady = std::move(other.onAuxLayerReady);

        // [D2D Native] Move SVG Data
        svg = std::move(other.svg);
        
        // [GPU Pipeline] Move multi-layer data
        blendOp = other.blendOp;
        auxLayer = std::move(other.auxLayer);
        shaderPayload = other.shaderPayload;
        
        frameMeta = other.frameMeta;
        animator = std::move(other.animator);
        
        // Nullify source
        other.pixels = nullptr;
        other.width = 0;
        other.height = 0;
        other.stride = 0;
        other.srcWidth = 0;
        other.srcHeight = 0;
        other.quality = DecodeQuality::Preview;
        other.sourceFileSize = 0;
        other.dpiX = 96.0;
        other.dpiY = 96.0;
        other.pageCount = 1;
        other.currentPage = 0;
        other.supportsVectorRoi = false;
        other.decoderPluginId.clear();
        other.isIcoOverview = false;
        other.icoFrameSummary.clear();
        // other.formatDetails / sourceFormat are moved
        other.iccProfile.clear(); // Clear source vector after move
        other.colorInfo = {};
        other.hdrMetadata = {};
        other.measuredPeakScRgb = -1.0f;
        other.measuredAverageScRgb = -1.0f;
        other.exifOrientation = 1;
        other.blendOp = GpuBlendOp::None;
        other.shaderPayload = {};
        other.frameMeta = {};
        other.memoryDeleter.Clear();
        other.onAuxLayerReady.Clear();
        // other.svg / other.auxLayer / other.animator are moved (nullptr)
    }
};

// ============================================================================
// PixelColorMetadata - Transport Bundle for Color Descriptors
// ============================================================================
struct PixelColorMetadata {
    std::vector<uint8_t> iccProfile;
    PixelColorInfo colorInfo;
    HdrStaticMetadata hdrMetadata;
    int exifOrientation = 1;

    void Clear() noexcept {
        iccProfile.clear();
        colorInfo = {};
        hdrMetadata = {};
        exifOrientation = 1;
    }

    [[nodiscard]] bool HasColorDescriptor() const noexcept {
        return !iccProfile.empty() ||
               colorInfo.hasEmbeddedIcc ||
               colorInfo.primaries != ColorPrimaries::Unknown ||
               colorInfo.transfer != TransferFunction::Unknown ||
               colorInfo.dataSpace != PixelDataSpace::Unknown ||
               hdrMetadata.isValid;
    }
};

[[nodiscard]] inline PixelColorMetadata ExtractColorMetadata(const RawImageFrame& frame) {
    PixelColorMetadata meta;
    meta.iccProfile = frame.iccProfile;
    meta.colorInfo = frame.colorInfo;
    meta.hdrMetadata = frame.hdrMetadata;
    meta.exifOrientation = frame.exifOrientation;
    return meta;
}

inline void ApplyColorMetadata(RawImageFrame& dst, const PixelColorMetadata& meta,
                               bool applyOrientation = false) {
    dst.iccProfile = meta.iccProfile;
    dst.colorInfo = meta.colorInfo;
    if (!dst.iccProfile.empty()) {
        dst.colorInfo.hasEmbeddedIcc = true;
    }
    dst.hdrMetadata = meta.hdrMetadata;
    if (applyOrientation && meta.exifOrientation >= 1 && meta.exifOrientation <= 8) {
        dst.exifOrientation = meta.exifOrientation;
    }
}

inline void MergeColorInfo(PixelColorInfo& dst, const PixelColorInfo& src) noexcept {
    if (dst.dataSpace == PixelDataSpace::Unknown && src.dataSpace != PixelDataSpace::Unknown) {
        dst.dataSpace = src.dataSpace;
    }
    if (dst.transfer == TransferFunction::Unknown && src.transfer != TransferFunction::Unknown) {
        dst.transfer = src.transfer;
    }
    if (dst.primaries == ColorPrimaries::Unknown && src.primaries != ColorPrimaries::Unknown) {
        dst.primaries = src.primaries;
    }
    if (dst.nominalBitDepth == 0 && src.nominalBitDepth != 0) {
        dst.nominalBitDepth = src.nominalBitDepth;
    }
    if (src.hasEmbeddedIcc) {
        dst.hasEmbeddedIcc = true;
    }
}

// ============================================================================
// Stride Alignment Helper
// ============================================================================
// D2D prefers 16-byte aligned strides for optimal upload performance.
// Some formats require 64-byte (cache line) for SIMD operations.
// ============================================================================

/// Calculate aligned stride for given width and bytes per pixel
/// @param width Image width in pixels
/// @param bytesPerPixel Bytes per pixel (4 for BGRA, 16 for float RGBA)
/// @param alignment Alignment in bytes (default 16 for D2D)
/// @return Aligned stride in bytes
[[nodiscard]] inline int CalculateAlignedStride(int width, int bytesPerPixel, int alignment = 4) noexcept {
    const int rawStride = width * bytesPerPixel;
    return (rawStride + alignment - 1) & ~(alignment - 1);
}

/// Calculate 64-byte (cache line) aligned stride for SIMD operations
[[nodiscard]] inline int CalculateSIMDAlignedStride(int width, int bytesPerPixel) noexcept {
    return CalculateAlignedStride(width, bytesPerPixel, 64);
}

} // namespace QuickView
