#pragma once
#include "ImageTypes.h"        // [Direct D2D] RawImageFrame
#include "TileMemoryManager.h" // [Titan]
#include "TileTypes.h"         // [Titan] RegionRect
#include "pch.h"
#include <cstdint>
#include <memory_resource>
#include <stop_token>
#include <vector>
#include <optional>
#include <string>
#include <cwchar>
#include <type_traits>

namespace QuickView {
class MappedFile;
namespace Codec {
struct DecodeContext;
struct DecodeResult;
} // namespace Codec
} // namespace QuickView

/// <summary>
/// Image Loader
/// Uses WIC to load image files
/// </summary>
class CImageLoader {
public:
  CImageLoader() = default;
  ~CImageLoader() = default;

  /// <summary>
  /// Initialize loader
  /// </summary>
  HRESULT Initialize(IWICImagingFactory *wicFactory);

  // [v4.0] Infrastructure: Atomic Cancellation Predicate
  using CancelPredicate = QuickView::SimplePredicate;

  // --- Metadata Structure ---
  struct ImageMetadata {
    std::wstring Make;
    std::wstring Model;
    std::wstring Lens;
    std::wstring ISO;             // e.g. "ISO 100"
    std::wstring Aperture;        // e.g. "f/2.8"
    std::wstring Shutter;         // e.g. "1/500s"
    std::wstring Focal;           // e.g. "50mm"
    std::wstring Focal35mm;       // e.g. "75mm" (35mm equivalent)
    std::wstring ExposureBias;    // e.g. "+0.3 EV"
    std::wstring Flash;           // New: Flash status
    std::wstring WhiteBalance;    // [v5.5] Auto/Manual
    std::wstring MeteringMode;    // [v5.5] Pattern/Spot/etc.
    std::wstring ExposureProgram; // [v5.5] Aperture Priority/Manual/etc.
    std::wstring Date;            // EXIF Date or File Date fallback
    std::wstring Software;        // New: Software/Firmware

    UINT Width = 0;
    UINT Height = 0;
    UINT SrWidth = 0;           // [QVX-SR] Super-resolution pixel width
    UINT SrHeight = 0;          // [QVX-SR] Super-resolution pixel height
    float SrScale = 1.0f;       // [QVX-SR] Active super-resolution scale
    bool HasSr = false;         // [QVX-SR] True if super-resolution metadata is present
    double DpiX = 96.0;         // [v10.5] Embedded Physical Resolution
    double DpiY = 96.0;
    bool hasAlpha = true;       // [Titan Perf] Alpha mode for Zero-Blend
    UINT64 FileSize = 0;
    std::wstring Format;        // e.g. "JPEG", "RAW (ARW)"
    std::wstring FormatDetails; // e.g. "4:2:0", "10-bit", "Lossy"
    std::wstring ColorSpace;    // e.g. "sRGB", "Display P3", "Adobe RGB"
    std::wstring SourcePath;    // New: Original file path

    // [v5.3] EXIF Orientation (1-8, 1=Normal)
    int ExifOrientation = 1;

    uint32_t PageCount = 1;
    uint32_t CurrentPage = 0;
    bool SupportsVectorRoi = false; // True for built-in PDF or QVX_DECODER_CAP_VECTOR_ROI plugins
    std::string DecoderPluginId;    // Non-empty when decoded by a QVX_IFACE_DECODER plugin
    bool IsIcoOverview = false;
    std::wstring IcoFrameSummary; // e.g. L"256x256 32bpp PNG" or L"6 sizes (256..16)"

    // Decoder Info
    std::wstring LoaderName; // e.g. "TurboJPEG", "libavif"
    DWORD LoadTimeMs = 0;    // Load time in milliseconds

    // [Phase 18] Embedded Profile Flag
    std::optional<bool> HasEmbeddedColorProfile;

    // GPS
    bool HasGPS = false;
    double Latitude = 0.0;
    double Longitude = 0.0;
    double Altitude = 0.0; // New: Altitude

    // [v5.3] Split Strategy: True if Aux data (EXIF strings) is loaded
    bool IsFullMetadataLoaded = false;
    uint64_t OwnerImageId = 0;

    // [v5.3] File Timestamps (for Sorting/Details)
    FILETIME CreationTime = {};
    FILETIME LastWriteTime = {};

    // True if this image was decoded from a RAW file using the 'Full Decode'
    // logic
    bool IsRawFullDecode = false;

    // Histogram (256 bins)
    std::vector<uint32_t> HistR;
    std::vector<uint32_t> HistG;
    std::vector<uint32_t> HistB;
    std::vector<uint32_t> HistL; // Luminance
    float HistMapRange = 1.0f;   // Linear SDR multiplier mapped to 255 bin

    // Compare Metrics
    double Sharpness = 0.0; // Laplacian variance
    double Entropy = 0.0;   // Shannon entropy
    bool HasSharpness = false;
    bool HasEntropy = false;

    // [CMS] Unified pixel workspace description
    QuickView::PixelColorInfo colorInfo;
    std::pmr::vector<uint8_t> iccProfileData; // [CMS] Extracted raw ICC payload
    QuickView::HdrStaticMetadata hdrMetadata;

    // [v10.0] Measured Peak Statistics (Full Frame SIMD Scan)
    float MeasuredPeakNits = -1.0f; // -1 = Not measured yet

    bool IsEmpty() const {
      return Make.empty() && Model.empty() && ISO.empty() && Date.empty();
    }

    std::wstring GetCompactString() const {
      std::wstring s;
      if (!Make.empty())
        s += Make + L" ";
      if (!Model.empty())
        s += Model;
      if (!Focal.empty())
        s += (s.empty() ? L"" : L"  ") + Focal;
      if (!ISO.empty())
        s += (s.empty() ? L"" : L"  ") + (L"ISO " + ISO);
      if (!Aperture.empty())
        s += L"  " + Aperture;
      if (!Shutter.empty())
        s += L"  " + Shutter;
      if (!ExposureBias.empty())
        s += L"  " + ExposureBias;
      return s;
    }

    // [v10.4] Universal Predicate: Returns true if the HRESULT indicates a missing UI/Codec plugin.
    static bool IsWicCodecMissing(HRESULT hr) {
      // 0x88982F50: WINCODEC_ERR_COMPONENTNOTFOUND (Common on Win10/11)
      // 0x80040154: REGDB_E_CLASSNOTREG (Common when stub is present but no impl)
      // 0x88982F03: WINCODEC_ERR_CODECNOTHANDLED (Fallback)
      // 0xC00D5212: MF_E_TOPO_CODEC_NOT_FOUND (Crucial for Win10 HEVC missing)
      return (hr == (HRESULT)0x88982F50) || (hr == (HRESULT)0x80040154) || (hr == (HRESULT)0x88982F03) || (hr == (HRESULT)0xC00D5212);
    }
  };

  // [v6.2] Static Helpers (Defined here to see ImageMetadata)
  static std::wstring ParseICCProfileName(const uint8_t *data, size_t size);
  static bool HasJpegGainMapMarkers(const uint8_t *data, size_t size) {
    return QuickView::HasJpegGainMapMarkers(data, size);
  }

  // [v6.3] Helper to populate FormatDetails string
  static void PopulateFormatDetails(struct ImageMetadata *meta,
                                    const wchar_t *formatName, int bitDepth,
                                    bool isLossless, bool hasAlpha,
                                    bool isAnim);

  // --- NEW: Raw Thumbnail Data (Zero-Copy flow) ---
  struct ThumbData {
    std::vector<uint8_t> pixels; // Raw BGRA (Compatible with PBGRA/BGRX)
    int width = 0;
    int height = 0;
    int stride = 0;
    bool isValid = false;

    // Metadata for Hover
    int origWidth = 0;
    int origHeight = 0;
    uint64_t fileSize = 0;
    bool isBlurry = true; // Phase 6: Fast Pass (false = Clear, true = Blur)
    bool isFailed = false; // [New] Error Placeholder Strategy
    bool fromShellCache = false; // True when loaded directly from Windows Shell cache
    bool isPremultiplied = true; // BGRA pixel premultiplication state


    // [v3.2] Debug: Record the actual Loader used
    std::wstring loaderName;

    // [CMS] Color descriptors extracted alongside pixels
    QuickView::PixelColorMetadata colorMeta;
  };

  // --- NEW: PMR-backed Decoded Image (Zero-Copy) ---
  struct DecodedImage {
    std::pmr::vector<uint8_t> pixels; // BGRA/BGRX pixels in PMR memory
    UINT width = 0;
    UINT height = 0;
    UINT stride = 0;
    bool isValid = false;

    DecodedImage() : pixels(std::pmr::get_default_resource()) {}
    explicit DecodedImage(std::pmr::memory_resource *mr) : pixels(mr) {}

    // [v5.4] Metadata
    std::wstring FormatDetails;
    std::pmr::vector<uint8_t> iccProfileData; // [CMS]
  };

  // --- NEW: Pre-flight Check Types (v3.1) ---
  enum class ImageType {
    TypeA_Sprint, // Express Lane: Small files, embedded thumbs
    TypeB_Heavy,  // Main Lane: Large files requiring Fit decode
    Invalid       // Unsupported or corrupt
  };

  // --- NEW: Header Info for Pre-flight Check ---
  struct ImageHeaderInfo {
    std::wstring format; // JPEG/PNG/WEBP/RAW/JXL/AVIF
    int width = 0;
    int height = 0;
    int exifOrientation = 1;
    uintmax_t fileSize = 0;
    bool hasEmbeddedThumb = false;
    ImageType type = ImageType::Invalid;

    // [v9.1] Embedded Preview Info for smart RAW dispatch
    int embeddedPreviewWidth = 0;
    int embeddedPreviewHeight = 0;
    bool embeddedPreviewIsJpeg = false;

    int64_t GetPixelCount() const { return (int64_t)width * height; }
    int64_t GetEmbeddedPreviewPixelCount() const {
      return (int64_t)embeddedPreviewWidth * embeddedPreviewHeight;
    }
    // [v3.1] Reverted to 2MB/2.1MP per user request
    bool IsSmall() const {
      return width > 0 && fileSize < 2 * 1024 * 1024 &&
             GetPixelCount() < 2100000;
    }
  };

  // --- Pre-flight Check API ---
  /// <summary>
  /// Fast header peek (reads ~512 bytes) to classify image without full decode.
  /// </summary>
  ImageHeaderInfo PeekHeader(LPCWSTR filePath);

  /// <summary>
  /// Fast header peek from an already mapped in-memory buffer (zero file open).
  /// </summary>
  ImageHeaderInfo PeekHeaderFromMemory(LPCWSTR filePath, const uint8_t *data, size_t size);

  /// <summary>
  /// Read metadata from file using WIC
  /// </summary>
  HRESULT ReadMetadata(LPCWSTR filePath, ImageMetadata *pMetadata,
                       bool clear = true);

  /// <summary>
  /// Compute Histogram from bitmap (Sparse Sampling supported)
  /// </summary>
  HRESULT ComputeHistogram(IWICBitmapSource *source, ImageMetadata *pMetadata);

  /// <summary>
  /// Compute Histogram from RawImageFrame (for HeavyLanePool pipeline)
  /// </summary>
  static void ComputeHistogramFromFrame(const QuickView::RawImageFrame &frame,
                                        ImageMetadata *pMetadata);

  /// <summary>
  /// Load WIC bitmap from file
  /// </summary>
  HRESULT LoadFromFile(LPCWSTR filePath, IWICBitmapSource **bitmap);

  /// <summary>
  /// Load WIC bitmap from file and force decode to memory
  /// </summary>
  HRESULT LoadToMemory(LPCWSTR filePath, IWICBitmap **ppBitmap,
                       std::wstring *pLoaderName = nullptr,
                       bool forceFullDecode = false,
                       CancelPredicate checkCancel = {}, int targetWidth = 0,
                       int targetHeight = 0, uint32_t frameIndex = 0,
                       uint32_t *outFrameCount = nullptr);

  /// <summary>
  /// NEW: Load image directly into PMR-backed buffer (Zero-Copy for Heavy Lane)
  /// Support specialized "Decode-to-Scale" based on target dimensions.
  /// </summary>
  HRESULT LoadToMemoryPMR(LPCWSTR filePath, DecodedImage *pOutput,
                          std::pmr::memory_resource *pmr, int targetWidth,
                          int targetHeight, /* 0 for full decode */
                          std::wstring *pLoaderName = nullptr,
                          std::stop_token st = {},
                          CancelPredicate checkCancel = {});

  // [Infinity Engine] Zero-Copy Tile Loader
  // Decodes a region directly from a memory pointer (MMF) into a slab.
  static HRESULT LoadTileFromMemory(
      const uint8_t *sourceData, size_t sourceSize,
      QuickView::RegionRect region, float scale,
      QuickView::RawImageFrame *outFrame,
      QuickView::TileMemoryManager *tileManager, int targetWidth = 0,
      int targetHeight = 0); // [Fix] Explicit Target Size for padding

  // ============================================================================
  // [P15] Format-Agnostic Full Decode from Memory
  // ============================================================================
  // Decodes a full frame from a memory buffer via the unified buffer dispatcher.
  // Output pixels are heap-allocated and owned by outFrame::memoryDeleter.
  static HRESULT FullDecodeFromMemory(const uint8_t *data, size_t size,
                                      QuickView::RawImageFrame *outFrame,
                                      CancelPredicate checkCancel = {});

  // [Direct-to-MMF] Decode directly into caller-provided buffer (MMF view).
  // Zero heap allocation for pixel data — libjxl/Wuffs write directly into MMF.
  // Supported natively: JXL, PNG. Others fall back to FullDecodeFromMemory +
  // memcpy. dcReadyCallback: Optional. Called when progressive DC (1:8) is
  // flushed to MMF.
  //   This allows early tile serving from the blurry DC preview while full
  //   decode continues.
  static HRESULT FullDecodeToMMF(const uint8_t *data, size_t size,
                                 uint8_t *mmfBuf, size_t mmfBufSize, int *outW,
                                 int *outH, int *outStride,
                                 QuickView::SimpleCallback dcReadyCallback = {},
                                 CancelPredicate checkCancel = {},
                                 QuickView::PixelColorMetadata *outColorMeta = nullptr);

  // ============================================================================
  // [Direct D2D] Zero-Copy Loading API
  // ============================================================================

  HRESULT LoadImageUnified(LPCWSTR filePath,
                           const QuickView::Codec::DecodeContext &ctx,
                           QuickView::Codec::DecodeResult &result);

  /// <summary>
  /// Load image directly to RawImageFrame (Zero-Copy path for Direct D2D).
  /// This is the primary loading API for the new rendering pipeline.
  /// </summary>
  /// <param name="filePath">Path to image file</param>
  /// <param name="outFrame">Output frame (caller provides, function
  /// fills)</param> <param name="arena">Optional QuantumArena for memory
  /// allocation (nullptr = use new[])</param> <param name="targetWidth">Target
  /// width for scaling (0 = full decode)</param> <param
  /// name="targetHeight">Target height for scaling (0 = full decode)</param>
  /// <param name="pLoaderName">Optional output: name of decoder used</param>
  /// <param name="checkCancel">Optional cancellation predicate</param>
  /// <returns>S_OK on success</returns>
  HRESULT LoadToFrame(LPCWSTR filePath, QuickView::RawImageFrame *outFrame,
                      class QuantumArena *arena = nullptr, int targetWidth = 0,
                      int targetHeight = 0, std::wstring *pLoaderName = nullptr,
                      CancelPredicate checkCancel = {},
                      ImageMetadata *pMetadata = nullptr,
                      bool allowFakeBase = true, bool isTitanMode = false,
                      float targetHdrHeadroomStops = -1.0f,
                      QuickView::ColorPrimaries targetPrimaries = QuickView::ColorPrimaries::SRGB,
                      std::shared_ptr<QuickView::MappedFile> existingMmf = nullptr,
                      bool preserveFloat = true);

  /// <summary>
  /// Load a frame directly from a mapped/in-memory buffer via the unified
  /// buffer dispatcher, with WIC fallback for unsupported formats.
  /// </summary>
  HRESULT LoadToFrameFromMemory(const uint8_t *data, size_t size,
                                QuickView::RawImageFrame *outFrame,
                                class QuantumArena *arena = nullptr,
                                int targetWidth = 0, int targetHeight = 0,
                                std::wstring *pLoaderName = nullptr,
                                ImageMetadata *pMetadata = nullptr,
                                float targetHdrHeadroomStops = -1.0f,
                                std::shared_ptr<QuickView::MappedFile> sourceMmf = nullptr,
                                bool preserveFloat = true,
                                LPCWSTR virtualPathHint = nullptr);

  // ============================================================================
  // [Titan Engine] Region Decoding API
  // ============================================================================

  /// <summary>
  /// Load a specific region of the image.
  /// Used by Titan Engine for tile-based decoding.
  /// </summary>
  /// <param name="filePath">Path to image file</param>
  /// <param name="srcRect">Source rectangle in original image
  /// coordinates</param> <param name="scale">Downscale factor (0.5 = half
  /// size, 1.0 = full size)</param> <param name="outFrame">Output frame</param>
  HRESULT LoadRegionToFrame(LPCWSTR filePath, QuickView::RegionRect srcRect,
                            float scale, QuickView::RawImageFrame *outFrame,
                            QuickView::TileMemoryManager *tileManager,
                            class QuantumArena *arena,
                            std::wstring *pLoaderName,
                            CancelPredicate checkCancel, int targetWidth = 0,
                            int targetHeight = 0);

  HRESULT LoadRegionGeneric_StrategyB(
      LPCWSTR filePath, QuickView::RegionRect srcRect, float scale,
      QuickView::RawImageFrame *outFrame,
      QuickView::TileMemoryManager *tileManager, class QuantumArena *arena,
      CancelPredicate checkCancel, int targetWidth = 0, int targetHeight = 0);

  HRESULT LoadWebPRegionToFrame(LPCWSTR filePath, QuickView::RegionRect srcRect,
                                float scale, QuickView::RawImageFrame *outFrame,
                                QuickView::TileMemoryManager *tileManager,
                                class QuantumArena *arena,
                                CancelPredicate checkCancel,
                                int targetWidth = 0, int targetHeight = 0,
                                const uint8_t *mappedData = nullptr,
                                size_t mappedSize = 0);

  HRESULT LoadJxlRegionToFrame(LPCWSTR filePath, QuickView::RegionRect srcRect,
                               float scale, QuickView::RawImageFrame *outFrame,
                               QuickView::TileMemoryManager *tileManager,
                               class QuantumArena *arena,
                               CancelPredicate checkCancel, int targetWidth = 0,
                               int targetHeight = 0,
                               const uint8_t *mappedData = nullptr,
                               size_t mappedSize = 0);

  HRESULT LoadJPEG(LPCWSTR filePath, IWICBitmap **ppBitmap); // libjpeg-turbo

  // --- NEW: Fast Image Info (Header-Only Parsing) ---
  struct ImageInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    int exifOrientation = 1;
    uint64_t fileSize = 0;
    std::wstring format; // "JPEG", "PNG", "WebP", "AVIF", "JXL", "RAW", etc.
    std::wstring colorSpace; // Optional: "sRGB", "Display P3", etc.
    int bitDepth = 0;        // Optional: 8, 10, 12, 16
    int channels = 0;        // Optional: 3 (RGB), 4 (RGBA)
    bool hasAlpha = false;
    bool isAnimated = false; // For GIF, WebP, AVIF animations
  };

  /// <summary>
  /// Fast header-only parsing using native decoders (< 5ms for most formats)
  /// Only reads first ~64KB of file, uses format-specific optimized parsers.
  /// </summary>
  HRESULT GetImageInfoFast(LPCWSTR filePath, ImageInfo *pInfo);
  HRESULT GetImageInfoFastFromMemory(const uint8_t *data, size_t size, ImageInfo *pInfo, LPCWSTR filePath = nullptr);

  /// <summary>
  /// Get image size without full decode (Legacy, uses WIC)
  /// </summary>
  HRESULT GetImageSize(LPCWSTR filePath, UINT *width, UINT *height);

  /// <summary>
  /// [v6.5 Recursor] Get Embedded Thumbnail/Preview dimensions for RAW files
  /// Used by FastLane to decide if it should reject a huge embedded preview
  /// </summary>
  HRESULT GetEmbeddedPreviewInfo(LPCWSTR filePath, int *width, int *height);

  // Helper: Create WIC bitmap from raw bits
  HRESULT CreateWICBitmapFromMemory(UINT width, UINT height, REFGUID format,
                                    UINT stride, UINT size, BYTE *data,
                                    IWICBitmap **ppBitmap);

  /// <summary>
  /// Creates a WIC Bitmap by DEEP COPYING memory. Safe for cross-thread Arena
  /// usage.
  /// </summary>
  HRESULT CreateWICBitmapCopy(UINT width, UINT height, REFGUID format,
                              UINT stride, UINT size, BYTE *data,
                              IWICBitmap **ppBitmap);

  /// <summary>
  /// Try to load a "Fast Pass" image (Full Decode, Timeout 15ms)
  /// </summary>
  HRESULT LoadFastPass(LPCWSTR filePath, ThumbData *pData);

  // Core Thumbnail API
  HRESULT LoadThumbnail(LPCWSTR filePath, int targetSize, ThumbData *pData,
                        bool allowSlow = true, bool skipShellCache = false,
                        CancelPredicate checkCancel = {});
  HRESULT LoadThumbnailFromMemory(const uint8_t *data, size_t size,
                                  LPCWSTR extHint, int targetSize,
                                  ThumbData *pData, bool allowSlow = true,
                                  CancelPredicate checkCancel = {});

  // Direct RAW Loader API
  HRESULT LoadRaw(LPCWSTR filePath, IWICBitmap **ppBitmap, bool forceFullDecode, ImageMetadata* pMetadata = nullptr); // libraw

  // [JXL Global Runner] Global thread pool singleton to avoid creation overhead for each decode
  static void *GetJxlRunner();
  // Public Specialized Loaders (needed by helpers)
  static HRESULT LoadThumbJXL_DC(const uint8_t *data, size_t size,
                                 ThumbData *pData,
                                 ImageMetadata *pMetadata = nullptr,
                                 bool allowFakeBase = true,
                                 bool preserveSourceColor = false,
                                 CancelPredicate checkCancel = {});
  static HRESULT LoadThumbAVIF_Proxy(const uint8_t *data, size_t size,
                                     int targetSize, ThumbData *pData,
                                     bool allowSlow = true,
                                     ImageMetadata *pMetadata = nullptr);

  static void ReleaseJxlRunner();

  static HRESULT RasterizeSvgToPixels(const uint8_t *xmlData, size_t xmlSize,
                                      float viewBoxW, float viewBoxH,
                                      int targetSize,
                                      ThumbData *pData,
                                      float cropX = 0.0f, float cropY = 0.0f,
                                      float cropW = 0.0f, float cropH = 0.0f,
                                      float zoomScale = 1.0f,
                                      bool allowWebViewFallback = true);

private:
  HRESULT LoadImageUnifiedInternal(LPCWSTR filePath,
                                   const QuickView::Codec::DecodeContext &ctx,
                                   QuickView::Codec::DecodeResult &result);
  HRESULT LoadThumbnailFromMappedBuffer(
      const uint8_t *mappedData,
      size_t mappedSize,
      const ImageHeaderInfo &headerInfo,
      uint64_t fallbackFileSize,
      LPCWSTR filePathOrNull,
      const std::wstring &pathLower,
      const std::wstring &format,
      int targetSize,
      ThumbData *pData,
      bool allowSlow,
      CancelPredicate checkCancel = {});

  // Windows Shell Thumbnail Extractor
  HRESULT LoadShellThumbnail(LPCWSTR filePath, int targetSize,
                             ThumbData *pData);

  ComPtr<IWICImagingFactory> m_wicFactory;

  // [JXL Global Runner] Static singleton
  static void* s_jxlRunner;
  static std::mutex s_jxlRunnerMutex;

  // Specialized High-Performance Loaders
  HRESULT LoadThumbJPEG(LPCWSTR filePath, int targetSize,
                        ThumbData *pData); // New TurboJPEG Scaled Loader
  HRESULT
  LoadThumbJPEGFromMemory(const uint8_t *pBuf, size_t size, int targetSize,
                          ThumbData *pData); // Helper for in-memory buffers
  HRESULT ExtractRawThumbViaLibRaw(LPCWSTR filePath, int targetSize, ThumbData *pData);
  HRESULT LoadThumbWebPFromMemory(const uint8_t *pBuf, size_t size,
                                  int targetSize,
                                  ThumbData *pData); // Helper for WebP buffers

  // LoadPNG REMOVED - replaced by LoadPngWuffs
  HRESULT LoadWebP(LPCWSTR filePath, IWICBitmap **ppBitmap, ImageMetadata* pMetadata = nullptr); // libwebp
  HRESULT LoadAVIF(LPCWSTR filePath, IWICBitmap **ppBitmap, ImageMetadata* pMetadata = nullptr); // libavif + dav1d
  HRESULT LoadJXL(LPCWSTR filePath, IWICBitmap **ppBitmap, ImageMetadata* pMetadata = nullptr);  // libjxl

  // Wuffs (Google's memory-safe decoder) - Ultimate Performance
  // [v4.0] Cancellation Support
  HRESULT LoadPngWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                       CancelPredicate checkCancel = {});
  HRESULT LoadGifWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                       CancelPredicate checkCancel = {});
  HRESULT LoadBmpWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                       CancelPredicate checkCancel = {});
  HRESULT LoadTgaWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                       CancelPredicate checkCancel = {});
  HRESULT LoadWbmpWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                        CancelPredicate checkCancel = {});

  // Stb Image (Legacy/Special Formats: PSD, HDR, PIC, PNM)
  HRESULT LoadStbImage(LPCWSTR filePath, IWICBitmap **ppBitmap,
                       bool floatFormat = false, ImageMetadata* pMetadata = nullptr); // PIC, HDR, PNM, etc.
  // TinyEXR (OpenEXR)
  HRESULT LoadTinyExrImage(LPCWSTR filePath, IWICBitmap **ppBitmap, ImageMetadata* pMetadata = nullptr);

  // NanoSVG (SVG)
  HRESULT LoadSVG(LPCWSTR filePath, IWICBitmap **ppBitmap);

  // NetPBM via Wuffs (PAM, PBM, PGM, PPM)
  HRESULT LoadNetpbmWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap);

  // QOI via Wuffs
  HRESULT LoadQoiWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap);

  // Robust JPEG Thumbnail Helper
  HRESULT LoadThumbJPEG_Robust(LPCWSTR filePath, int targetSize,
                               ThumbData *pData);

  // Custom PCX Decoder
  HRESULT LoadPCX(LPCWSTR filePath, IWICBitmap **ppBitmap);
};

namespace QuickView {
class MappedFile;
namespace Codec {

struct DecodeContext {
  QuickView::AllocatorCallback allocator;
  QuickView::FreeCallback freeFunc;

  QuickView::SimplePredicate checkCancel;
  std::stop_token stopToken;

  int targetWidth = 0;
  int targetHeight = 0;
  PixelFormat format = PixelFormat::BGRA8888;
  bool forcePreview = false;
  float targetHdrHeadroomStops = -1.0f;
  QuickView::ColorPrimaries targetPrimaries = QuickView::ColorPrimaries::SRGB;

  std::wstring *pLoaderName = nullptr;
  std::wstring *pFormatDetails = nullptr;

  ::CImageLoader::ImageMetadata *pMetadata = nullptr;

  bool forceRenderFull = false;
  bool allowFakeBase = true;
  bool isTitanMode = false;
  bool preserveFloat = false;
  // Explicit zero-copy opt-in: caller guarantees pixel buffers detached from 64B-aligned
  // _aligned_malloc (e.g. QVX HostSvc_AllocBuffer) will be freed via _aligned_free.
  bool allowAlignedHeapDetach = false;

  std::shared_ptr<QuickView::MappedFile> sourceMmf;
  mutable QuickView::AuxLayerCallback onAuxLayerReady;
  uint32_t pageIndex = 0;
  float dpiScale = 1.0f;
};

struct DecodeResult {
  uint8_t *pixels = nullptr;
  int width = 0;
  int height = 0;
  int stride = 0;
  PixelFormat format = PixelFormat::BGRA8888;
  bool success = false;

  ::CImageLoader::ImageMetadata metadata;

  GpuBlendOp blendOp = GpuBlendOp::None;
  std::unique_ptr<AuxLayer> auxLayer;
  GpuShaderPayload shaderPayload;

  std::shared_ptr<QuickView::IAnimationDecoder> animator;
  QuickView::AnimationFrameMeta frameMeta;
};

} // namespace Codec
} // namespace QuickView

