#include "pch.h"
#include <DirectXPackedVector.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <wincodec.h>
#include <wincodecsdk.h>

#include "StringUtils.h"


#include "ImageLoader.h"
#include "ColorMath.h"
#include "QuickViewETW.h"
#include "AsyncJob.h"
static constexpr const char *CURRENT_MODULE = "ImageLoader";
#include "AnimationDecoder.h"
#include "EditState.h"         // For g_runtime
#include "MemoryArena.h"       // [Fix] Include for QuantumArena definition
#include "TileMemoryManager.h" // [Titan]

// [Deep Cancel] Use low-level libjpeg API for scanline cancellation
extern struct AppConfig g_config;
#include <setjmp.h>           // For error handling
#include <stdio.h>            // jpeglib needs stdio

#define HAVE_BOOLEAN          // Prevent conflict with Windows boolean
#include "PreviewExtractor.h" // [Titan]
#include "StbLoader.h"
#include "WuffsLoader.h"
#include <avif/avif.h> // AVIF
#include <jpeglib.h>
#include <jxl/decode.h> // JXL
#include <jxl/decode_cxx.h>
#include <jxl/resizable_parallel_runner.h>
#include <jxl/thread_parallel_runner.h>
#include <turbojpeg.h>  // [v5.0] Required for JPEGLoader fallback logic
#include <webp/demux.h> // [Phase 18] Required for Native WebP ICC extraction


using namespace QuickView;
#include "FileNavigator.h"
#include "ImageLoaderSimd.h"
#include "MappedFile.h" // [Opt]
#include "TinyExrLoader.h"
#include <shobjidl.h> // [Add] for IShellItemImageFactory
#include <thread>
#include "MiniTiff.h"
#include "IcoDecoder.h"
#include "AniDecoder.h"
#include "EpsPreview.h"
#include "PdfDecoder.h"
#include "Plugin/PluginHost.h"
#include "OffscreenWebView2.h"
#include "WebViewThumbService.h"
#include "ImageTypes.h"
#include "MetafileCodec.h"
#include <zlib.h>

extern FileNavigator& g_navigator;

// Forward declaration
static bool ReadFileToVector(LPCWSTR filePath, std::vector<uint8_t> &buffer);
static std::string_view GetSvgRootTag(std::string_view xml);
static std::string GetSvgRootAttrVal(const std::string &xml, const char *attr);
static void ParseSvgDimensions(std::string_view svgContent, float &outW, float &outH);

// [CMS/PMR] Forward declaration
static bool ReadFileToPMR(LPCWSTR filePath, std::pmr::vector<uint8_t> &buffer,
                          std::pmr::memory_resource *mr = nullptr);

// [v6.3] Forward Declaration for JXL Helper

static QuickView::TransferFunction
MapJxlTransferFunction(JxlTransferFunction tf);
static QuickView::ColorPrimaries MapJxlPrimaries(JxlPrimaries primaries);
static QuickView::TransferFunction MapAvifTransferFunction(uint8_t tf);
static QuickView::ColorPrimaries MapAvifPrimaries(uint16_t primaries);
static void
PopulateAvifHdrStaticMetadata(const avifImage *image,
                              QuickView::HdrStaticMetadata *hdrMetadata);
static float DecodePqToLinearScRgb(float value);
static float DecodeSrgbToLinear(float value);
static float DecodeRec709ToLinear(float value);
static float DecodeTransferToLinear(float value,
                                    QuickView::TransferFunction tf);
static bool TryDecodeAvifGainMappedLinearRGBA(
    avifDecoder *decoder, const QuickView::Codec::DecodeContext &ctx,
    uint8_t **outPixels, int *outWidth, int *outHeight, int *outStride,
    QuickView::HdrStaticMetadata *hdrMetadata, std::wstring *formatDetails);

// [Fast Header] AVIF/HEIC dimension probes (implemented later in this file)
static bool GetAVIFDimensionsFromMemory(const uint8_t *data, size_t size,
                                        uint32_t *width, uint32_t *height);
static bool GetAVIFDimensions(LPCWSTR filePath, uint32_t *width,
                              uint32_t *height);
static bool GetISOBMFFDimensionsFromMemory(const uint8_t *data, size_t size,
                                           uint32_t *width, uint32_t *height);
static bool GetISOBMFFDimensions(LPCWSTR filePath, uint32_t *width,
                                 uint32_t *height);
static void ProbeHdrMetadataNative(const uint8_t *data, size_t size,
                                   QuickView::HdrStaticMetadata *pHdr,
                                   CImageLoader::ImageMetadata *pMetadata = nullptr);

// [v18] Brute force scan for 'nclx' box in HEIF/AVIF streams.
// Used when standard ISOBMFF parsing fails due to non-standard container brands
// (e.g. Canon 'heix').
static bool FindNclx(const uint8_t *data, size_t size, uint16_t &p, uint16_t &t,
                     uint16_t &m, size_t *outOffset = nullptr) {
  if (size < 16)
    return false;

  // Safety: Only scan first 1MB to avoid false positives in media data (mdat)
  const size_t scanLimit = (size > 1024 * 1024) ? 1024 * 1024 : size;

  for (size_t i = 0; i < scanLimit - 12; ++i) {
    // Look for 'colr' followed by 'nclx'
    if (data[i] == 'c' && data[i + 1] == 'o' && data[i + 2] == 'l' &&
        data[i + 3] == 'r' && data[i + 4] == 'n' && data[i + 5] == 'c' &&
        data[i + 6] == 'l' && data[i + 7] == 'x') {

      // Standard nclx layout (ISO/IEC 14496-12):
      // Type(4) + Subtype(4) + Primaries(2) + Transfer(2) + Matrix(2) +
      // FullRange(1) Big-endian 16-bit values:
      p = (static_cast<uint16_t>(data[i + 8]) << 8) | data[i + 9];
      t = (static_cast<uint16_t>(data[i + 10]) << 8) | data[i + 11];
      m = (static_cast<uint16_t>(data[i + 12]) << 8) | data[i + 13];

      if (outOffset)
        *outOffset = i;
      return true;
    }
  }
  return false;
}

// [v18] Helper to map CICP Primaries to Internal Enum
static QuickView::ColorPrimaries MapCicpPrimaries(uint16_t p) {
  if (p == 1)
    return QuickView::ColorPrimaries::SRGB;
  if (p == 9)
    return QuickView::ColorPrimaries::Rec2020;
  if (p == 11 || p == 12)
    return QuickView::ColorPrimaries::DisplayP3; // DCI-P3 or Display P3
  return QuickView::ColorPrimaries::Unknown;
}

// [v18] Helper to map CICP Transfer function to Internal Enum
static QuickView::TransferFunction MapCicpTransfer(uint16_t t) {
  if (t == 1 || t == 6 || t == 14 || t == 15)
    return QuickView::TransferFunction::Rec709;
  if (t == 8)
    return QuickView::TransferFunction::Linear;
  if (t == 13)
    return QuickView::TransferFunction::SRGB;
  if (t == 16)
    return QuickView::TransferFunction::PQ;
  if (t == 18)
    return QuickView::TransferFunction::HLG;
  return QuickView::TransferFunction::Unknown;
}

// [v10.3] Manual ISOBMFF Scanner for Hidden Gain Map Items
// DJI and some Apple HEIC files store the gain map as an auxiliary Item
// that WIC doesn't expose via GetFrameCount. This scanner locates it by:
//   1. Parsing iref boxes to find ALL 'auxl' references
//   2. Resolving each item's byte offset/length via iloc
//   3. Picking the largest one (gain map is always the biggest aux item)
static void FindHeifGainMapManual(const uint8_t *data, size_t size,
                                  uint64_t *outOffset, uint64_t *outLength,
                                  uint32_t *outPitmOffset = nullptr,
                                  uint8_t *outPitmSize = nullptr,
                                  uint32_t *outBestID = nullptr) {
  if (!data || size < 64 || !outOffset || !outLength)
    return;
  *outOffset = 0;
  *outLength = 0;
  if (outPitmOffset)
    *outPitmOffset = 0;
  if (outPitmSize)
    *outPitmSize = 0;
  if (outBestID)
    *outBestID = 0;

  auto read32 = [](const uint8_t *p) -> uint32_t {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
  };
  auto read16 = [](const uint8_t *p) -> uint16_t {
    return (static_cast<uint16_t>(p[0]) << 8) | p[1];
  };

  const char *targetUrn = "urn:com:apple:photo:2020:aux:hdrgainmap";
  const size_t targetUrnLen = strlen(targetUrn);
  const size_t metaLimit = (size > 64000) ? 64000 : size;

  // Collect ALL auxl item IDs and also check infe for URN
  uint32_t auxlItems[32];
  int auxlCount = 0;
  uint32_t infeItemID = 0; // Precise match from infe URN

  auto scanBoxChain = [&](size_t start, size_t end, auto &self) -> void {
    size_t curr = start;
    while (curr + 8 <= end) {
      uint32_t bSize = read32(data + curr);
      if (bSize < 8 || curr + bSize > end)
        break;
      char bType[5] = {(char)data[curr + 4], (char)data[curr + 5],
                       (char)data[curr + 6], (char)data[curr + 7], 0};

      if (strcmp(bType, "meta") == 0) {
        self(curr + 12, curr + bSize, self);
      } else if (strcmp(bType, "iinf") == 0) {
        self(curr + 14, curr + bSize, self);
      } else if (strcmp(bType, "pitm") == 0) {
        if (outPitmOffset && outPitmSize) {
          uint8_t ver = data[curr + 8];
          *outPitmOffset = static_cast<uint32_t>(curr + 12);
          *outPitmSize = (ver == 0) ? 2 : 4;
        }
      } else if (strcmp(bType, "iref") == 0) {
        uint8_t ver = data[curr + 8];
        size_t rc = curr + 12;
        while (rc + 12 <= curr + bSize) {
          uint32_t rSize = read32(data + rc);
          if (rSize < 12 || rc + rSize > curr + bSize)
            break;
          if (memcmp(data + rc + 4, "auxl", 4) == 0 && auxlCount < 32) {
            auxlItems[auxlCount++] =
                (ver == 0) ? read16(data + rc + 8) : read32(data + rc + 8);
          }
          rc += rSize;
        }
      } else if (strcmp(bType, "infe") == 0 && bSize > targetUrnLen + 8) {
        for (size_t j = curr + 8; j + targetUrnLen <= curr + bSize; ++j) {
          if (memcmp(data + j, targetUrn, targetUrnLen) == 0) {
            uint8_t ver = data[curr + 8];
            infeItemID = (ver == 2) ? read16(data + curr + 12)
                                    : read32(data + curr + 12);
            break;
          }
        }
      }
      curr += bSize;
    }
  };
  scanBoxChain(0, metaLimit, scanBoxChain);

  // If infe found exact URN match, use it directly
  if (infeItemID != 0) {
    auxlItems[0] = infeItemID;
    auxlCount = 1;
  }

  if (auxlCount == 0)
    return;

  {
    QV_LOG("Scanner_AuxlCandidates", TraceLoggingInt32(auxlCount, "AuxlCount"),
           TraceLoggingUInt32(infeItemID, "InfeItemID"));
  }

  // iloc resolver: returns offset+length for a given itemID
  auto resolveIloc = [&](uint32_t targetID, uint64_t *off,
                         uint64_t *len) -> bool {
    *off = 0;
    *len = 0;
    const size_t scanLimit = (size > 4 * 1024 * 1024) ? 4 * 1024 * 1024 : size;
    for (size_t i = 4; i < scanLimit - 12; ++i) {
      if (memcmp(data + i, "iloc", 4) != 0)
        continue;
      uint32_t boxSize = read32(data + i - 4);
      if (boxSize < 16 || i - 4 + boxSize > size)
        continue;

      const uint8_t *p = data + i + 4;
      const uint8_t *boxEnd = data + i - 4 + boxSize;
      if (p + 12 > boxEnd)
        continue;

      uint8_t version = *p++;
      p += 3;
      uint8_t sizeInfo = *p++;
      uint8_t offsetSize = (sizeInfo >> 4) & 0x0F;
      uint8_t lengthSize = sizeInfo & 0x0F;
      uint8_t baseOffSize = (*p >> 4) & 0x0F;
      uint8_t indexSize = (version >= 1) ? (*p & 0x0F) : 0;
      p++;

      if (p + 4 > boxEnd)
        continue;
      uint32_t itemCount = (version < 2) ? read16(p) : read32(p);
      p += (version < 2) ? 2 : 4;

      for (uint32_t n = 0; n < itemCount; ++n) {
        if (p + 8 > boxEnd)
          return false;
        uint32_t id = (version < 2) ? read16(p) : read32(p);
        p += (version < 2) ? 2 : 4;

        if (version >= 1)
          p += 2; // construction_method
        p += 2;   // data_reference_index (ALWAYS)

        uint64_t baseOffset = 0;
        if (baseOffSize == 4 && p + 4 <= boxEnd)
          baseOffset = read32(p);
        else if (baseOffSize == 8 && p + 8 <= boxEnd)
          baseOffset = (static_cast<uint64_t>(read32(p)) << 32) | read32(p + 4);
        p += baseOffSize;

        if (p + 2 > boxEnd)
          return false;
        uint16_t extentCount = read16(p);
        p += 2;

        for (uint16_t e = 0; e < extentCount; ++e) {
          if (version >= 1 && indexSize > 0)
            p += indexSize;
          if (p + offsetSize + lengthSize > boxEnd)
            return false;

          uint64_t extOff = 0;
          if (offsetSize == 4)
            extOff = read32(p);
          else if (offsetSize == 8)
            extOff = (static_cast<uint64_t>(read32(p)) << 32) | read32(p + 4);
          p += offsetSize;

          uint64_t extLen = 0;
          if (lengthSize == 4)
            extLen = read32(p);
          else if (lengthSize == 8)
            extLen = (static_cast<uint64_t>(read32(p)) << 32) | read32(p + 4);
          p += lengthSize;

          if (id == targetID && extLen > 0 &&
              baseOffset + extOff + extLen <= size) {
            *off = baseOffset + extOff;
            *len = extLen;
            return true;
          }
        }
        if (p > boxEnd)
          return false;
      }
    }
    return false;
  };

  // Resolve all candidates, pick the largest (gain map is always the biggest
  // aux)
  uint64_t bestOff = 0, bestLen = 0;
  uint32_t bestID = 0;
  for (int c = 0; c < auxlCount; ++c) {
    uint64_t off = 0, len = 0;
    if (resolveIloc(auxlItems[c], &off, &len) && len > bestLen) {
      bestOff = off;
      bestLen = len;
      bestID = auxlItems[c];
    }
  }

  if (bestLen > 0) {
    *outOffset = bestOff;
    *outLength = bestLen;
    if (outBestID)
      *outBestID = bestID;
    QV_LOG("Scanner_Solved", TraceLoggingUInt32(bestID, "ItemID"),
           TraceLoggingUInt64(bestOff, "Offset"),
           TraceLoggingUInt64(bestLen, "Length"));
  }
}

static bool ContainsBytesSpan(const uint8_t *haystack, size_t haystackLen,
                              const char *needle, size_t needleLen) {
  if (!haystack || !needle || needleLen == 0 || haystackLen < needleLen) {
    return false;
  }
  for (size_t i = 0; i + needleLen <= haystackLen; ++i) {
    if (memcmp(haystack + i, needle, needleLen) == 0) {
      return true;
    }
  }
  return false;
}

// [v18] Fallback Metadata Prober for Native WIC Path
static void ProbeHdrMetadataNative(const uint8_t *data, size_t size,
                                   QuickView::HdrStaticMetadata *pHdr,
                                   CImageLoader::ImageMetadata *pMetadata) {
  if (!data || size == 0 || !pHdr)
    return;

  // 1. Try standard libavif container parsing first

  avifDecoder *decoder = avifDecoderCreate();
  if (decoder) {
    if (avifDecoderSetIOMemory(decoder, data, size) == AVIF_RESULT_OK) {
      if (avifDecoderParse(decoder) == AVIF_RESULT_OK) {
        PopulateAvifHdrStaticMetadata(decoder->image, pHdr);
        if (pMetadata) {
          pMetadata->colorInfo.nominalBitDepth = decoder->image->depth;
          pMetadata->colorInfo.primaries = pHdr->primaries;
          pMetadata->colorInfo.transfer = pHdr->transfer;
          pMetadata->colorInfo.dataSpace =
              pHdr->isHdr ? QuickView::PixelDataSpace::EncodedHdr
                          : QuickView::PixelDataSpace::EncodedSdr;
          if (decoder->image->icc.data && decoder->image->icc.size > 0) {
            pMetadata->HasEmbeddedColorProfile = true;
            pMetadata->colorInfo.hasEmbeddedIcc = true;
            pMetadata->iccProfileData.assign(decoder->image->icc.data,
                                             decoder->image->icc.data + decoder->image->icc.size);
          } else {
            pMetadata->HasEmbeddedColorProfile = false;
          }
        }
        avifDecoderDestroy(decoder);
        return;
      }
    }
    avifDecoderDestroy(decoder);
  }

  // 2. Brute-force fallback for Canon .hif (Brand='heix') or other unhandled
  // containers
  uint16_t p = 0, t = 0, m = 0;
  size_t offset = 0;
  if (FindNclx(data, size, p, t, m, &offset)) {
    pHdr->isHdr = (t == 16 || t == 18); // PQ or HLG
    pHdr->primaries = MapCicpPrimaries(p);
    pHdr->transfer = MapCicpTransfer(t);
    pHdr->isValid = true;
    if (pMetadata) {
      pMetadata->colorInfo.primaries = pHdr->primaries;
      pMetadata->colorInfo.transfer = pHdr->transfer;
      pMetadata->colorInfo.dataSpace = pHdr->isHdr ? QuickView::PixelDataSpace::EncodedHdr
                                                   : QuickView::PixelDataSpace::EncodedSdr;
      if (!pMetadata->HasEmbeddedColorProfile.has_value()) {
        pMetadata->HasEmbeddedColorProfile = false;
      }
    }
  }

  // 3. Detect Apple or ISO 21496-1 HDR Gain Map URNs in first or last 64KB (meta after mdat)
  constexpr const char *kAppleUrn = "urn:com:apple:photo:2020:aux:hdrgainmap";
  constexpr size_t kAppleUrnLen = 37;
  constexpr const char *kIsoGainMapUrn = "urn:iso:std:iso:ts:21496:-1";
  constexpr size_t kIsoGainMapUrnLen = 27;

  const size_t headLimit = (size > 64000) ? 64000 : size;
  const bool hasHeadApple = ContainsBytesSpan(data, headLimit, kAppleUrn, kAppleUrnLen);
  const bool hasTailApple = (size > 64000) &&
      ContainsBytesSpan(data + (size - 64000), 64000, kAppleUrn, kAppleUrnLen);
  const bool hasHeadIso = ContainsBytesSpan(data, headLimit, kIsoGainMapUrn, kIsoGainMapUrnLen);
  const bool hasTailIso = (size > 64000) &&
      ContainsBytesSpan(data + (size - 64000), 64000, kIsoGainMapUrn, kIsoGainMapUrnLen);

  if (hasHeadApple || hasTailApple || hasHeadIso || hasTailIso) {
    pHdr->hasGainMap = true;
    pHdr->isValid = true;
    if (pHdr->primaries == QuickView::ColorPrimaries::Unknown) {
      pHdr->primaries = QuickView::ColorPrimaries::DisplayP3;
    }
    if (pHdr->gainMapAlternateHeadroom <= 0.0f)
      pHdr->gainMapAlternateHeadroom = 1.5f;
    if (pMetadata && pMetadata->colorInfo.primaries == QuickView::ColorPrimaries::Unknown) {
      pMetadata->colorInfo.primaries = pHdr->primaries;
    }
    QV_LOG("Metadata_HDR",
           TraceLoggingString("GainMap URN Detected", "Action"));
  }
}

// [Phase 18] Determine whether a JXL color encoding is the default sRGB
// (i.e. no custom profile was explicitly embedded). uses_original_profile is
// NOT a reliable signal — it only controls the output color transform, not
// whether a profile exists.
static bool IsJxlDefaultSrgb(const JxlColorEncoding& enc) {
  return enc.color_space == JXL_COLOR_SPACE_RGB &&
         enc.primaries == JXL_PRIMARIES_SRGB &&
         enc.transfer_function == JXL_TRANSFER_FUNCTION_SRGB;
}

static void ExtractJxlOutputColorMetadata(
    JxlDecoder *dec, const JxlBasicInfo &info,
    QuickView::PixelColorMetadata *outColor,
    CImageLoader::ImageMetadata *outMeta = nullptr) {
  if (!dec || (!outColor && !outMeta))
    return;

  // Query TARGET_DATA first so metadata matches the pixel buffer libjxl emits
  // when no output profile override was forced; fall back to TARGET_ORIGINAL.
  std::vector<uint8_t> icc;
  size_t iccSize = 0;
  JxlColorProfileTarget iccTarget = JXL_COLOR_PROFILE_TARGET_DATA;
  if (JXL_DEC_SUCCESS != JxlDecoderGetICCProfileSize(dec, iccTarget, &iccSize) ||
      iccSize == 0) {
    iccTarget = JXL_COLOR_PROFILE_TARGET_ORIGINAL;
    if (JXL_DEC_SUCCESS !=
        JxlDecoderGetICCProfileSize(dec, iccTarget, &iccSize)) {
      iccSize = 0;
    }
  }
  if (iccSize > 0) {
    icc.resize(iccSize);
    if (JXL_DEC_SUCCESS != JxlDecoderGetColorAsICCProfile(
                               dec, iccTarget, icc.data(), iccSize)) {
      icc.clear();
    }
  }

  JxlColorEncoding enc = {};
  if (JXL_DEC_SUCCESS !=
      JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_DATA,
                                         &enc)) {
    JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL,
                                       &enc);
  }

  QuickView::PixelColorInfo colorInfo;
  QuickView::HdrStaticMetadata hdrMeta;
  colorInfo.hasEmbeddedIcc = !icc.empty();
  colorInfo.nominalBitDepth =
      static_cast<uint8_t>((std::min)(info.bits_per_sample, 255u));

  if (enc.color_space != JXL_COLOR_SPACE_UNKNOWN) {
    const auto transfer = MapJxlTransferFunction(enc.transfer_function);
    const auto primaries = MapJxlPrimaries(enc.primaries);
    colorInfo.transfer = transfer;
    colorInfo.primaries = primaries;
    colorInfo.dataSpace =
        (transfer == QuickView::TransferFunction::PQ ||
         transfer == QuickView::TransferFunction::HLG)
            ? QuickView::PixelDataSpace::EncodedHdr
            : (transfer == QuickView::TransferFunction::Linear
                   ? QuickView::PixelDataSpace::SceneLinear
                   : QuickView::PixelDataSpace::EncodedSdr);
    hdrMeta.isValid = true;
    hdrMeta.transfer = transfer;
    hdrMeta.primaries = primaries;
    hdrMeta.isSceneLinear = (transfer == QuickView::TransferFunction::Linear);
    hdrMeta.isHdr = (transfer == QuickView::TransferFunction::PQ ||
                     transfer == QuickView::TransferFunction::HLG);
  } else if (!icc.empty()) {
    colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
  }

  if (outColor) {
    outColor->iccProfile = icc;
    outColor->colorInfo = colorInfo;
    outColor->hdrMetadata = hdrMeta;
  }
  if (outMeta) {
    if (!icc.empty()) {
      outMeta->iccProfileData.assign(icc.begin(), icc.end());
      std::wstring desc =
          CImageLoader::ParseICCProfileName(icc.data(), icc.size());
      if (!desc.empty())
        outMeta->ColorSpace = desc;
    }
    outMeta->colorInfo = colorInfo;
    outMeta->hdrMetadata = hdrMeta;
    if (enc.color_space != JXL_COLOR_SPACE_UNKNOWN) {
      outMeta->HasEmbeddedColorProfile = !IsJxlDefaultSrgb(enc);
    } else {
      outMeta->HasEmbeddedColorProfile = !icc.empty();
    }
  }
}

// [v18] Fallback Metadata Prober for Native JXL Path
static void ProbeJxlMetadataNative(const uint8_t *data, size_t size,
                                   CImageLoader::ImageMetadata *pMetadata) {
  if (!data || size == 0 || !pMetadata)
    return;

  JxlDecoder *dec = JxlDecoderCreate(nullptr);
  if (!dec)
    return;

  if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING)) {
    JxlDecoderDestroy(dec);
    return;
  }

  if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec, data, size)) {
    JxlDecoderDestroy(dec);
    return;
  }

  JxlBasicInfo info;
  JxlDecoderStatus status;
  
  while ((status = JxlDecoderProcessInput(dec)) != JXL_DEC_ERROR && status != JXL_DEC_SUCCESS) {
    if (status == JXL_DEC_BASIC_INFO) {
      JxlDecoderGetBasicInfo(dec, &info);
      // Note: do NOT set HasEmbeddedColorProfile from uses_original_profile.
      // That flag controls XYB transform, not whether an ICC exists.
    } else if (status == JXL_DEC_COLOR_ENCODING) {
      // 1. Always extract ICC profile name → ColorSpace
      size_t iccSize = 0;
      JxlColorProfileTarget target = JXL_COLOR_PROFILE_TARGET_ORIGINAL;
      if (JXL_DEC_SUCCESS != JxlDecoderGetICCProfileSize(dec, target, &iccSize)) {
        target = JXL_COLOR_PROFILE_TARGET_DATA;
        JxlDecoderGetICCProfileSize(dec, target, &iccSize);
      }
      if (iccSize > 0) {
        std::vector<uint8_t> icc(iccSize);
        if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsICCProfile(dec, target, icc.data(), iccSize)) {
          std::wstring desc = CImageLoader::ParseICCProfileName(icc.data(), iccSize);
          if (!desc.empty())
            pMetadata->ColorSpace = desc;
        }
      }

      // 2. Determine HasEmbeddedColorProfile from encoded color parameters
      JxlColorEncoding enc = {};
      if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsEncodedProfile(
              dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &enc)) {
        pMetadata->HasEmbeddedColorProfile = !IsJxlDefaultSrgb(enc);
      } else {
        // No parametric encoding → custom ICC profile → tagged
        pMetadata->HasEmbeddedColorProfile = true;
      }

      break;
    } else if (status == JXL_DEC_NEED_MORE_INPUT) {
      break;
    }
  }
  JxlDecoderDestroy(dec);
}

std::mutex CImageLoader::s_jxlRunnerMutex;
void *CImageLoader::s_jxlRunner = nullptr;

void *CImageLoader::GetJxlRunner() {
  std::lock_guard lock(s_jxlRunnerMutex);
  if (!s_jxlRunner) {
    size_t threads = std::thread::hardware_concurrency();
    if (threads == 0)
      threads = 4;
    s_jxlRunner = JxlThreadParallelRunnerCreate(NULL, threads);
    QV_LOG("JXL_ThreadRunner", TraceLoggingString("Created", "Action"));
  }
  return s_jxlRunner;
}

void CImageLoader::ReleaseJxlRunner() {
  std::lock_guard lock(s_jxlRunnerMutex);
  if (s_jxlRunner) {
    JxlThreadParallelRunnerDestroy(s_jxlRunner);
    s_jxlRunner = nullptr;
    QV_LOG("JXL_ThreadRunner", TraceLoggingString("Destroyed", "Action"));
  }
}

// ============================================================================
// [v4.2] Unified Codec Infrastructure
// ============================================================================
namespace QuickView {
namespace Codec {

// File I/O Helpers
// ------------------------------------------------------------------------

// Helper to resolve multi-page/multi-size virtual paths ("host.tif|2|Page 3" -> hostPath + pageIndex).
static bool ResolveMultiPageVirtualPath(LPCWSTR filePath, std::wstring& outHostPath, uint32_t& outPageIndex) {
  if (!filePath) return false;
  std::wstring pathStr(filePath);
  if (pathStr.find(L"|") == std::wstring::npos) return false;
  std::wstring host;
  size_t idx = 0;
  if (!FileNavigator::ParseVirtualPath(pathStr, host, idx)) return false;
  if (QuickView::IsArchiveExtension(QuickView::ExtensionOf(host))) return false;
  outHostPath = std::move(host);
  outPageIndex = static_cast<uint32_t>(idx);
  return true;
}

// Helper to get raw data from VFS or physical file
static bool GetVfsFileData(LPCWSTR filePath, std::vector<uint8_t> &buffer) {
  std::wstring pathStr(filePath);
  if (pathStr.find(L"|") == std::wstring::npos)
    return false;

  std::wstring archivePath;
  size_t entryIndex;
  if (FileNavigator::ParseVirtualPath(pathStr, archivePath, entryIndex)) {
    if (!QuickView::IsArchiveExtension(QuickView::ExtensionOf(archivePath))) {
      return false;
    }
    QuickView::IArchive *archive = g_navigator.GetArchive();
    std::shared_ptr<QuickView::IArchive> cachedArchive;
    if (!archive || archivePath != g_navigator.m_archivePath) {
      cachedArchive = QuickView::IArchive::OpenCached(archivePath);
      archive = cachedArchive.get();
    }
    if (archive && archive->IsValid() &&
        entryIndex < archive->GetEntryCount()) {
      const auto &entry = archive->GetEntry(entryIndex);
      buffer.resize(entry.uncompSize);
      size_t written =
          archive->ExtractEntry(entryIndex, buffer.data(), buffer.size());
      if (written > 0) {
        if (written < buffer.size())
          buffer.resize(written);
        return true;
      }
      return false;
    }
  }
  return false;
}

// Peek first 4KB of file (for format detection)
static size_t PeekHeader(LPCWSTR filePath, uint8_t *buffer, size_t bufferSize) {
  std::vector<uint8_t> vfsData;
  if (GetVfsFileData(filePath, vfsData)) {
    size_t toCopy = (std::min)(bufferSize, vfsData.size());
    if (toCopy > 0)
      memcpy(buffer, vfsData.data(), toCopy);
    return toCopy;
  }

  HANDLE hFile = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return 0;

  DWORD bytesRead = 0;
  ReadFile(hFile, buffer, (DWORD)bufferSize, &bytesRead, nullptr);
  CloseHandle(hFile);
  return bytesRead;
}

// Forward declarations for integrated unified decoders
namespace Wuffs {
static HRESULT LoadPNG(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result);
static HRESULT LoadGIF(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result);
static HRESULT LoadBMP(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result);
static HRESULT LoadTGA(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result);
static HRESULT LoadQOI(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result);
static HRESULT LoadWBMP(const uint8_t *data, size_t size,
                        const DecodeContext &ctx, DecodeResult &result);
static HRESULT LoadNetPBM(const uint8_t *data, size_t size,
                          const DecodeContext &ctx, DecodeResult &result);
} // namespace Wuffs
namespace JPEG {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
}
namespace WebP {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
}
namespace JXL {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
}
namespace AVIF {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
}
namespace TinyEXR {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
}
namespace Stb {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
static HRESULT LoadHdr(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result);
} // namespace Stb
namespace PsdComposite {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
} // namespace PsdComposite

} // namespace Codec
} // namespace QuickView

using namespace QuickView::Codec;

// [v5.0] Forward// Forward declarations
struct IStream;
struct IWICBitmap;
namespace QuickView {
namespace Codec {
namespace PsdComposite {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result);
} // namespace PsdComposite
} // namespace Codec
} // namespace QuickView

// Helper to detect format from buffer
static std::wstring DetectFormatFromContent(const uint8_t *magic, size_t size) {
  if (size < 4)
    return L"Unknown";

  struct MagicSignature {
    const wchar_t *name;
    size_t offset;
    const uint8_t *signature;
    size_t sig_len;
  };

  static const uint8_t sig_jpeg[] = {0xFF, 0xD8, 0xFF};
  static const uint8_t sig_png[] = {0x89, 0x50, 0x4E, 0x47};
  static const uint8_t sig_webp[] = {'W', 'E', 'B', 'P'};
  static const uint8_t sig_ani[] = {'A', 'C', 'O', 'N'};
  static const uint8_t sig_jxl1[] = {0xFF, 0x0A};
  static const uint8_t sig_jxl2[] = {'J', 'X', 'L', ' '};
  static const uint8_t sig_dds[] = {'D', 'D', 'S', ' '};
  static const uint8_t sig_bmp[] = {'B', 'M'};
  static const uint8_t sig_psd[] = {'8', 'B', 'P', 'S'};
  static const uint8_t sig_hdr[] = {'#', '?'};
  static const uint8_t sig_exr[] = {0x76, 0x2F, 0x31, 0x01};
  static const uint8_t sig_pic[] = {0x53, 0x80, 0xF6, 0x34};
  static const uint8_t sig_qoi[] = {'q', 'o', 'i', 'f'};
  static const uint8_t sig_pcx[] = {0x0A};
  static const uint8_t sig_ico[] = {0x00, 0x00, 0x01, 0x00};
  static const uint8_t sig_cur[] = {0x00, 0x00, 0x02, 0x00};
  static const uint8_t sig_tif1[] = {0x49, 0x49, 0x2A, 0x00};
  static const uint8_t sig_tif2[] = {0x4D, 0x4D, 0x00, 0x2A};
  static const uint8_t sig_jxr[] = {0x49, 0x49, 0xBC, 0x01};
  static const uint8_t sig_pdf[] = {'%', 'P', 'D', 'F', '-'};

  static const MagicSignature signatures[] = {
      {L"JPEG", 0, sig_jpeg, sizeof(sig_jpeg)},
      {L"PNG", 0, sig_png, sizeof(sig_png)},
      {L"WebP", 8, sig_webp, sizeof(sig_webp)},
      {L"ANI", 8, sig_ani, sizeof(sig_ani)},
      {L"JXL", 0, sig_jxl1, sizeof(sig_jxl1)},
      {L"JXL", 4, sig_jxl2, sizeof(sig_jxl2)},
      {L"DDS", 0, sig_dds, sizeof(sig_dds)},
      {L"BMP", 0, sig_bmp, sizeof(sig_bmp)},
      {L"PSD", 0, sig_psd, sizeof(sig_psd)},
      {L"HDR", 0, sig_hdr, sizeof(sig_hdr)},
      {L"EXR", 0, sig_exr, sizeof(sig_exr)},
      {L"PIC", 0, sig_pic, sizeof(sig_pic)},
      {L"QOI", 0, sig_qoi, sizeof(sig_qoi)},
      {L"PCX", 0, sig_pcx, sizeof(sig_pcx)},
      {L"ICO", 0, sig_ico, sizeof(sig_ico)},
      {L"CUR", 0, sig_cur, sizeof(sig_cur)},
      {L"TIFF", 0, sig_tif1, sizeof(sig_tif1)},
      {L"TIFF", 0, sig_tif2, sizeof(sig_tif2)},
      {L"JXR", 0, sig_jxr, sizeof(sig_jxr)},
      {L"PDF", 0, sig_pdf, sizeof(sig_pdf)}};

  for (const auto &sig : signatures) {
    if (size >= sig.offset + sig.sig_len) {
      bool match = true;
      size_t i = 0;
      for (size_t k = 0; k < sig.sig_len; ++k) {
        uint8_t byte = sig.signature[k];
        if (magic[sig.offset + i] != byte) {
          match = false;
          break;
        }
        i++;
      }
      // Additional context rules for WebP / JXL box / ICO-CUR vs TGA disambiguation
      if (match) {
        if ((wcscmp(sig.name, L"WebP") == 0 || wcscmp(sig.name, L"ANI") == 0) &&
            !(magic[0] == 'R' && magic[1] == 'I' && magic[2] == 'F' &&
              magic[3] == 'F'))
          match = false;
        if (sig.offset == 4 && wcscmp(sig.name, L"JXL") == 0 &&
            !(magic[0] == 0x00 && magic[1] == 0x00 && magic[2] == 0x00 &&
              magic[3] == 0x0C))
          match = false;
        if (wcscmp(sig.name, L"ICO") == 0 || wcscmp(sig.name, L"CUR") == 0) {
          if (size < 22) {
            match = false;
          } else {
            const uint16_t count = static_cast<uint16_t>(magic[4] | (magic[5] << 8));
            const uint32_t dataOff = static_cast<uint32_t>(magic[18]) |
                                     (static_cast<uint32_t>(magic[19]) << 8) |
                                     (static_cast<uint32_t>(magic[20]) << 16) |
                                     (static_cast<uint32_t>(magic[21]) << 24);
            if (count == 0 || count > 256 ||
                dataOff < 6u + static_cast<uint32_t>(count) * 16u) {
              match = false;
            }
          }
        }
      }
      if (match)
        return sig.name;
    }
  }

  // Complex / Heuristic checks
  if (size >= 12 && magic[4] == 'f' && magic[5] == 't' && magic[6] == 'y' &&
      magic[7] == 'p') {
    if (magic[8] == 'a' && magic[9] == 'v' && magic[10] == 'i' &&
        (magic[11] == 'f' || magic[11] == 's'))
      return L"AVIF";
    if (magic[8] == 'c' && magic[9] == 'r' && magic[10] == 'x')
      return L"RAW";
    if ((magic[8] == 'h' && magic[9] == 'e' && magic[10] == 'i' &&
         (magic[11] == 'c' || magic[11] == 'x' || magic[11] == 's' ||
          magic[11] == 'm')) ||
        (magic[8] == 'h' && magic[9] == 'e' && magic[10] == 'v' &&
         (magic[11] == 'c' || magic[11] == 'm' || magic[11] == 's')) ||
        (magic[8] == 'm' && magic[9] == 'i' && magic[10] == 'f' &&
         magic[11] == '1') ||
        (magic[8] == 'm' && magic[9] == 's' && magic[10] == 'f' &&
         magic[11] == '1'))
      return L"HEIC";
  }

  if (size >= 6 && magic[0] == 'G' && magic[1] == 'I' && magic[2] == 'F' &&
      magic[3] == '8' && (magic[4] == '7' || magic[4] == '9') &&
      magic[5] == 'a')
    return L"GIF";
  if (QuickView::EpsPreview::IsEpsMagic(magic, size))
    return L"EPS";

  if (size >= 2 && magic[0] == 'P' && magic[1] >= '1' && magic[1] <= '7')
    return L"PNM";

  {
    const auto mf = QuickView::Metafile::Detect(magic, size);
    if (mf == QuickView::Metafile::Kind::Emf)
      return L"EMF";
    if (mf == QuickView::Metafile::Kind::Wmf)
      return L"WMF";
  }

  if (size >= 18) {
    bool validColorMap = (magic[1] == 0 || magic[1] == 1);
    bool validType = (magic[2] == 1 || magic[2] == 2 || magic[2] == 3 ||
                      magic[2] == 9 || magic[2] == 10 || magic[2] == 11);
    bool validBpp = (magic[16] == 8 || magic[16] == 15 || magic[16] == 16 ||
                     magic[16] == 24 || magic[16] == 32);
    if (validColorMap && validType && validBpp)
      return L"TGA";
  }

  if (size >= 2 && magic[0] == 0x00 && magic[1] == 0x00) {
    if (size >= 8 && magic[4] == 'f' && magic[5] == 't' && magic[6] == 'y' &&
        magic[7] == 'p')
      return L"Unknown";
    return L"WBMP";
  }

  return L"Unknown";
}

namespace {

bool IsUnifiedBufferCodec(const std::wstring &fmt) {
  return fmt == L"JPEG" || fmt == L"WebP" || fmt == L"PNG" || fmt == L"GIF" ||
         fmt == L"BMP" || fmt == L"JXL" || fmt == L"AVIF" || fmt == L"QOI" ||
         fmt == L"TGA" || fmt == L"PNM" || fmt == L"WBMP" || fmt == L"PSD" ||
         fmt == L"HDR" || fmt == L"PIC" || fmt == L"PCX" || fmt == L"EXR" ||
         fmt == L"TIFF" || fmt == L"ICO" || fmt == L"CUR" || fmt == L"ANI" ||
         fmt == L"EPS";
}

bool ShouldProbeAnimatedBufferCodec(const std::wstring &fmt) {
  return fmt == L"WebP" || fmt == L"WEBP" || fmt == L"GIF" ||
         fmt == L"PNG" || fmt == L"APNG" || fmt == L"AVIF" || fmt == L"JXL" ||
         fmt == L"ANI";
}

bool IsMetafileFormat(const std::wstring &fmt) {
  return fmt == L"EMF" || fmt == L"WMF" || fmt == L"EMZ" || fmt == L"WMZ";
}

bool InflateGzip(const uint8_t *src, size_t srcLen, std::vector<uint8_t> &dst,
                 bool requireComplete = true) {
  if (!src || srcLen < 2 || src[0] != 0x1F || src[1] != 0x8B)
    return false;

  z_stream strm{};
  if (inflateInit2(&strm, 15 + 16) != Z_OK)
    return false;

  strm.next_in = const_cast<Bytef *>(src);
  strm.avail_in = static_cast<uInt>(srcLen);
  dst.resize(std::min<size_t>(srcLen * 4 + 4096, 64 * 1024));
  strm.next_out = dst.data();
  strm.avail_out = static_cast<uInt>(dst.size());

  int ret = Z_OK;
  constexpr size_t kMaxInflated = 64 * 1024 * 1024;
  while (ret == Z_OK) {
    if (strm.avail_out == 0) {
      if (dst.size() >= kMaxInflated) {
        inflateEnd(&strm);
        dst.clear();
        return false;
      }
      const size_t produced = strm.total_out;
      dst.resize(std::min(dst.size() * 2, kMaxInflated));
      strm.next_out = dst.data() + produced;
      strm.avail_out = static_cast<uInt>(dst.size() - produced);
    }
    ret = inflate(&strm, Z_NO_FLUSH);
  }

  const size_t produced = strm.total_out;
  inflateEnd(&strm);
  if (ret != Z_STREAM_END && (requireComplete || produced < 88)) {
    dst.clear();
    return false;
  }
  dst.resize(produced);
  return true;
}

HRESULT DecodeMetafileBuffer(const uint8_t *data, size_t size,
                             const std::wstring &fmtHint,
                             const QuickView::Codec::DecodeContext &ctx,
                             QuickView::Codec::DecodeResult &result) {
  if (!data || size == 0)
    return E_INVALIDARG;

  const uint8_t *bytes = data;
  size_t nbytes = size;
  std::vector<uint8_t> inflated;
  if (size >= 2 && data[0] == 0x1F && data[1] == 0x8B) {
    if (!InflateGzip(data, size, inflated) || inflated.empty())
      return E_FAIL;
    bytes = inflated.data();
    nbytes = inflated.size();
  }

  auto kind = QuickView::Metafile::Detect(bytes, nbytes);
  if (kind == QuickView::Metafile::Kind::None) {
    if (fmtHint == L"WMF" || fmtHint == L"WMZ")
      kind = QuickView::Metafile::Kind::Wmf;
    else if (fmtHint == L"EMF" || fmtHint == L"EMZ")
      kind = QuickView::Metafile::Kind::Emf;
    else
      return E_NOTIMPL;
  }

  HENHMETAFILE hemf = QuickView::Metafile::OpenHemf(bytes, nbytes);
  if (!hemf)
    return E_FAIL;

  int dpiX = 96, dpiY = 96;
  if (HDC screen = GetDC(nullptr)) {
    dpiX = GetDeviceCaps(screen, LOGPIXELSX);
    dpiY = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(nullptr, screen);
  }

  int logicalW = 0, logicalH = 0;
  auto headerSize = QuickView::Metafile::MeasureHeader(bytes, nbytes, dpiX, dpiY);
  if (headerSize.valid) {
    logicalW = headerSize.width;
    logicalH = headerSize.height;
  } else if (!QuickView::Metafile::MeasureViaGdi(hemf, dpiX, dpiY, logicalW,
                                                logicalH)) {
    DeleteEnhMetaFile(hemf);
    return E_FAIL;
  }

  int outW = 0, outH = 0;
  QuickView::Metafile::ChooseRasterSize(logicalW, logicalH, ctx.targetWidth,
                                        ctx.targetHeight, outW, outH);
  const int stride = outW * 4;
  const size_t bufSize = static_cast<size_t>(stride) * outH;
  uint8_t *pixels = ctx.allocator
                        ? ctx.allocator(bufSize)
                        : static_cast<uint8_t *>(_aligned_malloc(bufSize, 64));
  if (!pixels) {
    DeleteEnhMetaFile(hemf);
    return E_OUTOFMEMORY;
  }

  bool hasAlpha = false;
  if (!QuickView::Metafile::Rasterize(hemf, outW, outH, pixels, stride, &hasAlpha)) {
    if (!ctx.allocator)
      _aligned_free(pixels);
    DeleteEnhMetaFile(hemf);
    return E_FAIL;
  }
  DeleteEnhMetaFile(hemf);

  result.pixels = pixels;
  result.width = outW;
  result.height = outH;
  result.stride = stride;
  result.format = PixelFormat::BGRA8888;
  result.success = true;
  result.metadata.Width = static_cast<UINT>(outW);
  result.metadata.Height = static_cast<UINT>(outH);
  result.metadata.Format = QuickView::Metafile::KindName(kind);
  result.metadata.LoaderName = L"GDI+ Metafile";
  result.metadata.hasAlpha = hasAlpha;
  result.metadata.DpiX = dpiX;
  result.metadata.DpiY = dpiY;
  result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
  result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
  result.metadata.colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
  result.metadata.colorInfo.nominalBitDepth = 8;
  return S_OK;
}

bool PrefersSdrTarget(const QuickView::Codec::DecodeContext &ctx) {
  // Thumbnails / preview paths always require 8-bit SDR BGRA8888 output
  // even when user forced AdvancedColorMode == 1 (HDR On) for the main canvas.
  if (ctx.forcePreview && !ctx.preserveFloat) {
    return true;
  }
  // AdvancedColorMode mapping: 0=Off, 1=On, 2=Auto
  // Mode 1 (On):  User explicitly forced HDR → never collapse to SDR
  if (g_config.AdvancedColorMode == 1) {
    return false;
  }
  // Mode 0 (Off): User explicitly disabled HDR → always prefer SDR
  if (g_config.AdvancedColorMode == 0) {
    return true;
  }
  // Mode 2 (Auto): Decide by actual display headroom.
  // Negative headroom (-1) means unknown/not-yet-resolved → conservative SDR
  // assumption. Near-zero headroom (≤ 0.01 stops) means confirmed SDR display.
  return ctx.targetHdrHeadroomStops <= 0.01f;
}

HRESULT CollapseFloatResultToSdr(const QuickView::Codec::DecodeContext &ctx,
                                 QuickView::Codec::DecodeResult &result) {
  using namespace QuickView;

  const bool isFp16 = (result.format == PixelFormat::R16G16B16A16_FLOAT);
  const bool isFp32 = (result.format == PixelFormat::R32G32B32A32_FLOAT);

  if ((!isFp16 && !isFp32) || !result.pixels || result.width <= 0 ||
      result.height <= 0) {
    return S_FALSE;
  }

  // [v6.2.5.3] Fully unleash GPU compute: the main rendering pipeline (both FastLane/HeavyLane will set
  // preserveFloat=true) and never executes any CPU-side ToneMap that causes highlight clipping or compromised quality.
  // Downscaling is avoided! FP16/FP32 are preserved and sent intact to RenderEngine, utilizing its built-in high-precision
  // GPU Spline ToneMapping to produce beautiful smooth gradations on ordinary 8-bit SDR canvases.
  if (ctx.preserveFloat) {
    return S_FALSE;
  }

  if (!PrefersSdrTarget(ctx)) {
    return S_FALSE;
  }

  const int dstStride = CalculateSIMDAlignedStride(result.width, 4);
  const size_t dstSize =
      static_cast<size_t>(dstStride) * static_cast<size_t>(result.height);
  uint8_t *dstPixels = ctx.allocator(dstSize);
  if (!dstPixels)
    return E_OUTOFMEMORY;

  // [v6.1.4.27] SDR targets now use the 100-nit baseline (1.0 / 1.25 = 0.8)
  // to match the high-fidelity GPU path and professional standards.
  const float kSdrExposure = 0.8f;
  const bool useClip = (g_config.HdrToneMappingMode == 1) ||
                       (!result.metadata.hdrMetadata.isHdr);

  if (isFp16) {
    if (useClip) { // 1 = Colorimetric (Clip) or Non-HDR SDR
      ImageLoaderSimd::ToneMapClipBatchHalf(
          reinterpret_cast<const uint16_t *>(result.pixels), result.stride,
          dstPixels, dstStride, result.width, result.height, kSdrExposure);
    } else { // 0 = ACES
      ImageLoaderSimd::ToneMapAcesBatchHalf(
          reinterpret_cast<const uint16_t *>(result.pixels), result.stride,
          dstPixels, dstStride, result.width, result.height, kSdrExposure);
    }
  } else {         // isFp32
    if (useClip) { // 1 = Colorimetric (Clip) or Non-HDR SDR
      ImageLoaderSimd::ToneMapClipBatch(
          reinterpret_cast<const float *>(result.pixels), result.stride,
          dstPixels, dstStride, result.width, result.height, kSdrExposure);
    } else { // 0 = ACES
      ImageLoaderSimd::ToneMapAcesBatch(
          reinterpret_cast<const float *>(result.pixels), result.stride,
          dstPixels, dstStride, result.width, result.height, kSdrExposure);
    }
  }

  if (ctx.freeFunc) {
    ctx.freeFunc(result.pixels);
  }

  result.pixels = dstPixels;
  result.stride = dstStride;
  result.format = PixelFormat::BGRA8888;
  result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
  result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
  result.metadata.colorInfo.nominalBitDepth = 8;
  result.metadata.hdrMetadata.isHdr = false;
  result.metadata.hdrMetadata.isSceneLinear = false;
  result.metadata.hdrMetadata.transfer = QuickView::TransferFunction::SRGB;
  if (result.metadata.FormatDetails.find(L"SDR Target") == std::wstring::npos) {
    if (!result.metadata.FormatDetails.empty()) {
      result.metadata.FormatDetails += L" / ";
    }
    result.metadata.FormatDetails += L"SDR Target";
  }
  return S_OK;
}

bool TryProbeAnimatedBuffer(std::shared_ptr<QuickView::MappedFile> fileMap,
                            const std::wstring &fmt,
                            QuickView::Codec::DecodeResult &result,
                            const QuickView::Codec::DecodeContext *ctx = nullptr) {
  if ((ctx && ctx->forcePreview) ||
      !ShouldProbeAnimatedBufferCodec(fmt) || !fileMap || !fileMap->IsValid()) {
    return false;
  }

  std::unique_ptr<QuickView::IAnimationDecoder> animator;
  if (fmt == L"WebP" || fmt == L"WEBP") {
    animator = QuickView::CreateWebPAnimator();
  } else if (fmt == L"AVIF") {
    animator = QuickView::CreateAvifAnimator();
  } else if (fmt == L"JXL") {
    animator = QuickView::CreateJxlAnimator();
  } else if (fmt == L"ANI") {
    animator = QuickView::CreateAniAnimator();
  } else {
    animator = QuickView::CreateWuffsAnimator();
  }

  if (!animator ||
      !animator->Initialize(fileMap, QuickView::PixelFormat::BGRA8888) ||
      !animator->IsAnimated()) {
    return false;
  }

  const QuickView::AllocatorCallback *allocator = ctx ? &ctx->allocator : nullptr;
  if (!QuickView::ExtractFirstAnimatedFrame(
          std::move(animator), allocator, result.pixels, result.width,
          result.height, result.stride, result.format, result.frameMeta,
          result.animator)) {
    QV_LOG("Anim_Loader",
           TraceLoggingString("GetNextFrame Null", "Action"));
    return false;
  }

  result.success = true;
  result.metadata.Width = static_cast<UINT>(result.width);
  result.metadata.Height = static_cast<UINT>(result.height);
  result.metadata.Format = fmt;
  result.metadata.LoaderName =
      (fmt == L"WebP" || fmt == L"WEBP")
          ? L"WebPAnimator"
          : (fmt == L"AVIF"
                 ? L"AvifAnimator"
                 : (fmt == L"JXL"
                        ? L"JxlAnimator"
                        : (fmt == L"ANI" ? L"AniAnimator" : L"WuffsAnimator")));
  QV_LOG("Anim_Loader",
         TraceLoggingString("Hijack Success", "Action"));
  return true;
}

void MoveDecodeResultToFrame(QuickView::Codec::DecodeResult &result,
                             QuickView::RawImageFrame *outFrame,
                             QuantumArena *arena) {
  outFrame->pixels = result.pixels;
  outFrame->width = result.width;
  outFrame->height = result.height;
  outFrame->stride = result.stride;
  outFrame->format = result.format;

  if (result.animator) {
    outFrame->animator = std::move(result.animator);
    outFrame->frameMeta = result.frameMeta;
  }

  outFrame->formatDetails = result.metadata.FormatDetails;
  outFrame->exifOrientation = result.metadata.ExifOrientation;
  outFrame->srcWidth = (result.metadata.Width > 0) ? static_cast<int>(result.metadata.Width) : result.width;
  outFrame->srcHeight = (result.metadata.Height > 0) ? static_cast<int>(result.metadata.Height) : result.height;
  outFrame->dpiX = result.metadata.DpiX;
  outFrame->dpiY = result.metadata.DpiY;
  outFrame->colorInfo = result.metadata.colorInfo;
  outFrame->hdrMetadata = result.metadata.hdrMetadata;
  if (outFrame->format == QuickView::PixelFormat::R16G16B16A16_FLOAT) {
      outFrame->colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
      outFrame->colorInfo.transfer = QuickView::TransferFunction::Linear;
      outFrame->hdrMetadata.isSceneLinear = true;
  }
  if (!result.metadata.iccProfileData.empty()) {
      outFrame->iccProfile.assign(result.metadata.iccProfileData.begin(), result.metadata.iccProfileData.end());
  }

  if (arena && arena->Owns(result.pixels)) {
    outFrame->memoryDeleter.Clear();
  } else {
    outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
  }

  // [GPU Pipeline] Bridge multi-layer composition data (e.g. Ultra HDR Gain Map)
  if (result.blendOp != QuickView::GpuBlendOp::None && result.auxLayer) {
    outFrame->blendOp = result.blendOp;
    outFrame->shaderPayload = result.shaderPayload;
    if (result.auxLayer->pixels) {
      uint8_t *auxPtr = result.auxLayer->pixels;
      if (arena && arena->Owns(auxPtr)) {
        result.auxLayer->deleter.Clear();
      } else {
        result.auxLayer->deleter = QuickView::MemoryDeleter::FromAlignedFree();
      }
    }
    outFrame->auxLayer = std::move(result.auxLayer);
  }
}

HRESULT LoadBufferUnified(const uint8_t *mappedData, size_t mappedSize,
                          const std::wstring &fmt,
                          const QuickView::Codec::DecodeContext &ctx,
                          QuickView::Codec::DecodeResult &result) {
  using namespace QuickView::Codec;

  if (!mappedData || !mappedSize)
    return E_INVALIDARG;

  if (fmt == L"AVIF") {
    HRESULT hr = AVIF::Load(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      HRESULT collapseHr = CollapseFloatResultToSdr(ctx, result);
      if (FAILED(collapseHr))
        return collapseHr;
      result.metadata.LoaderName = L"libavif (Unified)";
      return S_OK;
    }
  } else if (fmt == L"JXL") {
    // Titan-only preview remains outside the low-level codec implementations,
    // but the dispatch source is now shared by every memory entrypoint.
    if (ctx.isTitanMode &&
        (ctx.targetWidth > 0 || ctx.targetHeight > 0 || ctx.forceRenderFull)) {
      CImageLoader::ThumbData tmp;
      HRESULT hr = CImageLoader::LoadThumbJXL_DC(
          mappedData, mappedSize, &tmp, ctx.pMetadata, ctx.allowFakeBase, true);
      if (hr == E_ABORT) {
        if (ctx.targetWidth < 1000 && ctx.targetHeight < 1000) {
          return E_ABORT;
        }
      } else if (SUCCEEDED(hr) && tmp.isValid) {
        result.width = tmp.width;
        result.height = tmp.height;
        result.stride = tmp.stride;
        size_t bufSize =
            static_cast<size_t>(tmp.stride) * static_cast<size_t>(tmp.height);
        result.pixels = ctx.allocator(bufSize);
        if (!result.pixels)
          return E_OUTOFMEMORY;
        memcpy(result.pixels, tmp.pixels.data(), bufSize);
        result.format = PixelFormat::BGRA8888;
        result.success = true;
        result.metadata.LoaderName = tmp.loaderName;
        if (tmp.origWidth > 0 && result.metadata.Width == 0)
          result.metadata.Width = static_cast<UINT>(tmp.origWidth);
        if (tmp.origHeight > 0 && result.metadata.Height == 0)
          result.metadata.Height = static_cast<UINT>(tmp.origHeight);
        result.metadata.colorInfo = tmp.colorMeta.colorInfo;
        result.metadata.hdrMetadata = tmp.colorMeta.hdrMetadata;
        if (!tmp.colorMeta.iccProfile.empty()) {
          result.metadata.iccProfileData.assign(
              tmp.colorMeta.iccProfile.begin(),
              tmp.colorMeta.iccProfile.end());
          result.metadata.HasEmbeddedColorProfile = true;
          result.metadata.colorInfo.hasEmbeddedIcc = true;
          if (result.metadata.ColorSpace.empty()) {
            result.metadata.ColorSpace = CImageLoader::ParseICCProfileName(
                result.metadata.iccProfileData.data(),
                result.metadata.iccProfileData.size());
          }
        }
        return S_OK;
      } else if (FAILED(hr) && hr != E_NOTIMPL) {
        return hr;
      }
    }

    HRESULT hr = JXL::Load(mappedData, mappedSize, ctx, result);
    if (hr == E_OUTOFMEMORY || hr == E_ABORT)
      return hr;
    if (SUCCEEDED(hr)) {
      HRESULT collapseHr = CollapseFloatResultToSdr(ctx, result);
      if (FAILED(collapseHr))
        return collapseHr;
      result.metadata.LoaderName = L"libjxl (Unified)";
      return S_OK;
    }
  } else if (fmt == L"WebP") {
    HRESULT hr = WebP::Load(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"WebP (Unified)";
      return S_OK;
    }
  } else if (fmt == L"JPEG") {
    HRESULT hr = JPEG::Load(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"TurboJPEG (Unified)";
      return S_OK;
    }
  } else if (fmt == L"PNG") {
    HRESULT hr = Wuffs::LoadPNG(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"Wuffs PNG (Unified)";
      return S_OK;
    }
  } else if (fmt == L"GIF") {
    HRESULT hr = Wuffs::LoadGIF(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"Wuffs GIF (Unified)";
      return S_OK;
    }
  } else if (fmt == L"BMP") {
    HRESULT hr = Wuffs::LoadBMP(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"Wuffs BMP (Unified)";
      return S_OK;
    }
  } else if (fmt == L"QOI") {
    HRESULT hr = Wuffs::LoadQOI(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"Wuffs QOI (Unified)";
      return S_OK;
    }
  } else if (fmt == L"TGA") {
    HRESULT hr = Wuffs::LoadTGA(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"Wuffs TGA (Unified)";
      return S_OK;
    }
    hr = Stb::Load(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      return S_OK;
    }
  } else if (fmt == L"PNM") {
    HRESULT hr = Wuffs::LoadNetPBM(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"Wuffs NetPBM (Unified)";
      return S_OK;
    }
  } else if (fmt == L"WBMP") {
    HRESULT hr = Wuffs::LoadWBMP(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      result.metadata.LoaderName = L"Wuffs WBMP (Unified)";
      return S_OK;
    }
  } else if (fmt == L"EXR") {
    HRESULT hr = TinyEXR::Load(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      HRESULT collapseHr = CollapseFloatResultToSdr(ctx, result);
      if (FAILED(collapseHr))
        return collapseHr;
      return S_OK;
    }
  } else if (fmt == L"PSD") {
    // Prefer native PsdComposite::Load (handles 8-bit & 16-bit RGB/Gray PSD/PSB cleanly)
    HRESULT hr = PsdComposite::Load(mappedData, mappedSize, ctx, result);
    if (hr == E_ABORT || hr == E_OUTOFMEMORY)
      return hr;
    if (SUCCEEDED(hr))
      return S_OK;

    // Fallback to Stb::Load if native composite fails
    hr = Stb::Load(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      return S_OK;
    }

    PreviewExtractor::ExtractedData exData;
    if (PreviewExtractor::ExtractFromPSD(mappedData, mappedSize, exData) &&
        exData.IsValid()) {
      HRESULT previewHr = JPEG::Load(exData.pData, exData.size, ctx, result);
      if (SUCCEEDED(previewHr)) {
        result.metadata.Format = L"PSD";
        result.metadata.LoaderName = L"PSD Preview (Embedded JPEG)";
        if (result.metadata.FormatDetails.empty()) {
          result.metadata.FormatDetails = L"PSD Preview";
        } else {
          result.metadata.FormatDetails += L" / PSD Preview";
        }
        return S_OK;
      }
    }
  } else if (fmt == L"HDR") {
    HRESULT hr = Stb::LoadHdr(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      HRESULT collapseHr = CollapseFloatResultToSdr(ctx, result);
      if (FAILED(collapseHr))
        return collapseHr;
      return S_OK;
    }
  } else if (fmt == L"PIC" || fmt == L"PCX") {
    HRESULT hr = Stb::Load(mappedData, mappedSize, ctx, result);
    if (SUCCEEDED(hr)) {
      return S_OK;
    }
  } else if (fmt == L"TIFF") {
    HRESULT hr = QuickView::MiniTiff::Load(mappedData, mappedSize, ctx, result, ctx.pageIndex);
    if (hr == E_OUTOFMEMORY || hr == E_ABORT || SUCCEEDED(hr)) {
      return hr;
    }
    return hr;
  } else if (IsMetafileFormat(fmt)) {
    HRESULT hr = DecodeMetafileBuffer(mappedData, mappedSize, fmt, ctx, result);
    if (SUCCEEDED(hr)) {
      return S_OK;
    }
  } else if (fmt == L"EPS") {
    QuickView::EpsPreview::ExtractedPreview preview;
    if (QuickView::EpsPreview::ExtractPreview(mappedData, mappedSize, preview)) {
      if (preview.kind == QuickView::EpsPreview::PreviewKind::Tiff) {
        HRESULT hr = QuickView::MiniTiff::Load(
            mappedData + preview.offset, preview.length, ctx, result, 0);
        if (SUCCEEDED(hr)) {
          result.metadata.Format = L"EPS";
          result.metadata.LoaderName = L"EPS Preview (TIFF)";
          result.metadata.FormatDetails = L"EPS Embedded TIFF Preview";
          return S_OK;
        }
        if (hr == E_OUTOFMEMORY || hr == E_ABORT) return hr;
      } else if (preview.kind == QuickView::EpsPreview::PreviewKind::Wmf) {
        HRESULT hr = DecodeMetafileBuffer(
            mappedData + preview.offset, preview.length, L"WMF", ctx, result);
        if (SUCCEEDED(hr)) {
          result.metadata.Format = L"EPS";
          result.metadata.LoaderName = L"EPS Preview (WMF)";
          result.metadata.FormatDetails = L"EPS Embedded WMF Preview";
          return S_OK;
        }
        if (hr == E_OUTOFMEMORY || hr == E_ABORT) return hr;
      } else if (preview.kind == QuickView::EpsPreview::PreviewKind::XmpJpeg) {
        std::vector<uint8_t> jpegBuf;
        if (QuickView::EpsPreview::DecodeXmpJpegBytes(mappedData, mappedSize, preview, jpegBuf)) {
          HRESULT hr = JPEG::Load(jpegBuf.data(), jpegBuf.size(), ctx, result);
          if (SUCCEEDED(hr)) {
            result.metadata.Format = L"EPS";
            result.metadata.LoaderName = L"EPS Preview (XMP JPEG)";
            result.metadata.FormatDetails = L"EPS Embedded XMP JPEG Preview";
            return S_OK;
          }
          if (hr == E_OUTOFMEMORY || hr == E_ABORT) return hr;
        }
      } else if (preview.kind == QuickView::EpsPreview::PreviewKind::Epsi) {
        QuickView::RawImageFrame epsiFrame;
        HRESULT hr = QuickView::EpsPreview::DecodeEpsiToFrame(
            mappedData, mappedSize, preview, epsiFrame);
        if (SUCCEEDED(hr) && epsiFrame.pixels) {
          const size_t totalBytes = static_cast<size_t>(epsiFrame.stride) * epsiFrame.height;
          uint8_t* dst = ctx.allocator
              ? ctx.allocator(totalBytes)
              : static_cast<uint8_t*>(_aligned_malloc(totalBytes, 64));
          if (!dst) return E_OUTOFMEMORY;
          std::memcpy(dst, epsiFrame.pixels, totalBytes);
          result.pixels = dst;
          result.width = epsiFrame.width;
          result.height = epsiFrame.height;
          result.stride = epsiFrame.stride;
          result.format = epsiFrame.format;
          result.success = true;
          result.metadata.Format = L"EPS";
          result.metadata.LoaderName = L"EPS Preview (EPSI)";
          result.metadata.FormatDetails = L"EPS Embedded ASCII Preview";
          result.metadata.Width = static_cast<UINT>(result.width);
          result.metadata.Height = static_cast<UINT>(result.height);
          result.metadata.colorInfo = epsiFrame.colorInfo;
          return S_OK;
        }
      }
    }
  }

  return E_NOTIMPL;
}

} // namespace

static int ReadJpegExifOrientation(const uint8_t *data, size_t size);
static QuickView::ColorPrimaries GuessPrimariesFromMetadataColorSpace(
    const CImageLoader::ImageMetadata &metadata);

static void ApplyJpegIccColorMetadata(
    const uint8_t *iccData, size_t iccSize,
    QuickView::PixelColorInfo &colorInfo,
    QuickView::HdrStaticMetadata &hdrMeta,
    std::wstring *outColorSpace = nullptr) {
  if (!iccData || iccSize == 0)
    return;

  const std::wstring parsedName =
      CImageLoader::ParseICCProfileName(iccData, iccSize);
  if (outColorSpace && !parsedName.empty()) {
    *outColorSpace = parsedName;
  }

  QuickView::ColorPrimaries cicpPrimaries = QuickView::ColorPrimaries::Unknown;
  QuickView::TransferFunction cicpTransfer = QuickView::TransferFunction::Unknown;
  if (QuickView::TryParseIccCicp(iccData, iccSize, &cicpPrimaries,
                                  &cicpTransfer)) {
    if (cicpPrimaries != QuickView::ColorPrimaries::Unknown) {
      colorInfo.primaries = cicpPrimaries;
      hdrMeta.primaries = cicpPrimaries;
    }
    if (cicpTransfer != QuickView::TransferFunction::Unknown) {
      colorInfo.transfer = cicpTransfer;
      hdrMeta.transfer = cicpTransfer;
      if (cicpTransfer == QuickView::TransferFunction::PQ ||
          cicpTransfer == QuickView::TransferFunction::HLG) {
        colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedHdr;
        hdrMeta.isValid = true;
        hdrMeta.isHdr = true;
        hdrMeta.isSceneLinear = false;
      }
    }
  }

  if (colorInfo.primaries == QuickView::ColorPrimaries::Unknown &&
      !parsedName.empty()) {
    CImageLoader::ImageMetadata tmpMeta;
    tmpMeta.ColorSpace = parsedName;
    const QuickView::ColorPrimaries guessed =
        GuessPrimariesFromMetadataColorSpace(tmpMeta);
    if (guessed != QuickView::ColorPrimaries::Unknown) {
      colorInfo.primaries = guessed;
      if (hdrMeta.primaries == QuickView::ColorPrimaries::Unknown) {
        hdrMeta.primaries = guessed;
      }
    }
  }
}

// Unified in-memory frame loading entry for MMF/Titan paths.
HRESULT CImageLoader::LoadToFrameFromMemory(const uint8_t *data, size_t size,
                                            QuickView::RawImageFrame *outFrame,
                                            class QuantumArena *arena,
                                            int targetWidth, int targetHeight,
                                            std::wstring *pLoaderName,
                                            ImageMetadata *pMetadata,
                                            float targetHdrHeadroomStops,
                                            std::shared_ptr<QuickView::MappedFile> sourceMmf,
                                            bool preserveFloat,
                                            LPCWSTR virtualPathHint) {
  if (!data || !size || !outFrame)
    return E_INVALIDARG;

  // 1. Detect Format
  std::wstring fmt = DetectFormatFromContent(data, size);
  if (fmt != L"JPEG" && !IsUnifiedBufferCodec(fmt)) {
    // Generic QVX Decoder Plugin memory-stream bridge (e.g. HEIC/PSD/new formats inside ZIP/CBZ/7z).
    // PluginHost bypasses disk LRU cache for memory buffers to avoid aliasing.
    if (virtualPathHint && virtualPathHint[0] != L'\0') {
      auto& pluginHost = QuickView::PluginHost::Instance();
      if (pluginHost.HasAnyDecoderPlugins()) {
        uint32_t decCaps = 0;
        std::string pluginId = pluginHost.FindDecoderPluginForPath(
            virtualPathHint, QVX_DECODER_PRIORITY_OVERRIDE, &decCaps);
        if (pluginId.empty()) {
          pluginId = pluginHost.FindDecoderPluginForPath(
              virtualPathHint, QVX_DECODER_PRIORITY_FALLBACK, &decCaps);
        }
        if (!pluginId.empty()) {
          uint32_t targetEdge = ((decCaps & QVX_DECODER_CAP_VECTOR_ROI) != 0)
              ? QuickView::PdfDecoder::GetDefaultBaseLongEdge()
              : 0u;
          if (targetWidth > 0 || targetHeight > 0) {
            targetEdge = static_cast<uint32_t>((std::max)(targetWidth, targetHeight));
          }
          QuickView::PluginDecoderResult decRes;
          const int32_t hrDec = pluginHost.DecodePluginPage(
              pluginId, virtualPathHint, 0, targetEdge,
              /*isThumbnail=*/false,
              /*preferHdrFp16=*/preserveFloat && (targetHdrHeadroomStops != 0.0f),
              nullptr, nullptr, decRes, data, size);
          if (hrDec == QVX_OK && decRes.pixels && decRes.width > 0 && decRes.height > 0 && decRes.stride > 0) {
            const size_t totalBytes = static_cast<size_t>(decRes.stride) * decRes.height;
            if (arena) {
              uint8_t* dst = static_cast<uint8_t*>(arena->Allocate(totalBytes, 64));
              if (!dst) return E_OUTOFMEMORY;
              std::memcpy(dst, decRes.pixels, totalBytes);
              outFrame->pixels = dst;
              if (arena->Owns(dst)) {
                outFrame->memoryDeleter.Clear();
              } else {
                outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
              }
            } else {
              outFrame->pixels = decRes.DetachPixels();
              outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
            }
            outFrame->width = static_cast<int>(decRes.width);
            outFrame->height = static_cast<int>(decRes.height);
            outFrame->stride = static_cast<int>(decRes.stride);
            switch (decRes.format) {
              case QVX_PIXFMT_BGRX8888: outFrame->format = PixelFormat::BGRX8888; break;
              case QVX_PIXFMT_RGBA16U:  outFrame->format = PixelFormat::R16G16B16A16_UNORM; break;
              case QVX_PIXFMT_RGBA16F:  outFrame->format = PixelFormat::R16G16B16A16_FLOAT; break;
              case QVX_PIXFMT_RGBA32F:  outFrame->format = PixelFormat::R32G32B32A32_FLOAT; break;
              default:                  outFrame->format = PixelFormat::BGRA8888; break;
            }
            const bool isVectorRoi = (decRes.decoderCaps & QVX_DECODER_CAP_VECTOR_ROI) != 0;
            const uint32_t nativeW = (decRes.sourceWidth > 0) ? decRes.sourceWidth : decRes.width;
            const uint32_t nativeH = (decRes.sourceHeight > 0) ? decRes.sourceHeight : decRes.height;
            outFrame->srcWidth = static_cast<int>(nativeW);
            outFrame->srcHeight = static_cast<int>(nativeH);
            outFrame->pageCount = decRes.pageCount > 0 ? decRes.pageCount : 1u;
            outFrame->currentPage = decRes.pageIndex;
            outFrame->supportsVectorRoi = isVectorRoi;
            outFrame->decoderPluginId = decRes.pluginId;
            if (decRes.iccData && decRes.iccSize > 0) {
              outFrame->iccProfile.assign(decRes.iccData, decRes.iccData + decRes.iccSize);
              outFrame->colorInfo.hasEmbeddedIcc = true;
            }
            const bool hasGainMapPixels =
                (decRes.gainmapPixels && decRes.gainmapWidth > 0 && decRes.gainmapHeight > 0 && decRes.gainmapStride > 0);
            switch (decRes.colorPrimaries) {
              case QVX_PRIMARIES_DISPLAY_P3: outFrame->colorInfo.primaries = QuickView::ColorPrimaries::DisplayP3; break;
              case QVX_PRIMARIES_REC2020:    outFrame->colorInfo.primaries = QuickView::ColorPrimaries::Rec2020; break;
              case QVX_PRIMARIES_ADOBE_RGB:  outFrame->colorInfo.primaries = QuickView::ColorPrimaries::AdobeRGB; break;
              default:                       outFrame->colorInfo.primaries = QuickView::ColorPrimaries::SRGB; break;
            }
            if (!hasGainMapPixels && (decRes.transferFn == QVX_TRANSFER_PQ || decRes.transferFn == QVX_TRANSFER_HLG)) {
              outFrame->colorInfo.transfer = (decRes.transferFn == QVX_TRANSFER_PQ)
                  ? QuickView::TransferFunction::PQ : QuickView::TransferFunction::HLG;
              outFrame->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedHdr;
              outFrame->hdrMetadata.isValid = true;
              outFrame->hdrMetadata.isHdr = true;
              outFrame->hdrMetadata.transfer = outFrame->colorInfo.transfer;
              outFrame->hdrMetadata.primaries = outFrame->colorInfo.primaries;
            } else if (outFrame->format == PixelFormat::R16G16B16A16_FLOAT && decRes.transferFn == QVX_TRANSFER_LINEAR) {
              outFrame->colorInfo.transfer = QuickView::TransferFunction::Linear;
              outFrame->colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinearScRgb;
              outFrame->hdrMetadata.isValid = true;
              outFrame->hdrMetadata.isHdr = true;
              outFrame->hdrMetadata.isSceneLinear = true;
              outFrame->hdrMetadata.transfer = QuickView::TransferFunction::Linear;
              outFrame->hdrMetadata.primaries = outFrame->colorInfo.primaries;
            } else {
              outFrame->colorInfo.transfer = QuickView::TransferFunction::SRGB;
              outFrame->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
            }
            outFrame->colorInfo.nominalBitDepth = (outFrame->format == PixelFormat::R16G16B16A16_UNORM || outFrame->format == PixelFormat::R16G16B16A16_FLOAT)
                ? 16u : (decRes.nominalBitDepth > 0 ? decRes.nominalBitDepth : 8u);
            if (hasGainMapPixels) {
              outFrame->hdrMetadata.isValid = true;
              outFrame->hdrMetadata.hasGainMap = true;
              if (outFrame->hdrMetadata.gainMapAlternateHeadroom <= 0.0f) {
                outFrame->hdrMetadata.gainMapAlternateHeadroom = (decRes.gainmapHeadroom > 0.0f) ? decRes.gainmapHeadroom : 1.5f;
              }
              if (preserveFloat && (targetHdrHeadroomStops != 0.0f)) {
                auto aux = std::make_unique<QuickView::AuxLayer>();
                aux->pixels = decRes.DetachGainmapPixels();
                aux->width = static_cast<int>(decRes.gainmapWidth);
                aux->height = static_cast<int>(decRes.gainmapHeight);
                aux->stride = static_cast<int>(decRes.gainmapStride);
                aux->bytesPerPixel = 1;
                aux->deleter = QuickView::MemoryDeleter::FromAlignedFree();

                QuickView::GpuShaderPayload payload{};
                const float headroom = outFrame->hdrMetadata.gainMapAlternateHeadroom;
                payload.gainMapMin[0] = payload.gainMapMin[1] = payload.gainMapMin[2] = 0.0f;
                payload.gainMapMax[0] = payload.gainMapMax[1] = payload.gainMapMax[2] = headroom;
                payload.gamma[0] = payload.gamma[1] = payload.gamma[2] = 1.0f;
                payload.offsetSdr[0] = payload.offsetSdr[1] = payload.offsetSdr[2] = 0.0f;
                payload.offsetHdr[0] = payload.offsetHdr[1] = payload.offsetHdr[2] = 0.0f;
                payload.hdrCapacityMin = 0.0f;
                payload.hdrCapacityMax = headroom;
                payload.sdrWidth = decRes.width;
                payload.sdrHeight = decRes.height;

                outFrame->blendOp = QuickView::GpuBlendOp::UltraHdrGainMap;
                outFrame->auxLayer = std::move(aux);
                outFrame->shaderPayload = payload;
              }
            }
            if (!decRes.formatDetails.empty()) {
              outFrame->formatDetails = QuickView::Utf8ToWide(decRes.formatDetails);
            }
            const std::wstring wLoader = decRes.loaderName.empty()
                ? L"QVX Decoder (Memory)" : QuickView::Utf8ToWide(decRes.loaderName);
            if (pLoaderName) *pLoaderName = wLoader;
            if (pMetadata) {
              pMetadata->Width = nativeW;
              pMetadata->Height = nativeH;
              pMetadata->FileSize = size;
              pMetadata->hasAlpha = decRes.hasAlpha;
              pMetadata->PageCount = outFrame->pageCount;
              pMetadata->CurrentPage = outFrame->currentPage;
              pMetadata->SupportsVectorRoi = isVectorRoi;
              pMetadata->DecoderPluginId = decRes.pluginId;
              pMetadata->LoaderName = wLoader;
              if (!decRes.formatName.empty()) pMetadata->Format = QuickView::Utf8ToWide(decRes.formatName);
              if (!decRes.formatDetails.empty()) pMetadata->FormatDetails = outFrame->formatDetails;
              pMetadata->colorInfo = outFrame->colorInfo;
              pMetadata->hdrMetadata = outFrame->hdrMetadata;
              if (!outFrame->iccProfile.empty()) {
                pMetadata->iccProfileData.assign(outFrame->iccProfile.begin(), outFrame->iccProfile.end());
                pMetadata->HasEmbeddedColorProfile = true;
              }
            }
            return S_OK;
          }
          if (hrDec == QVX_E_ABORT) return E_ABORT;
          if (hrDec == QVX_E_PASSWORD) return E_ACCESSDENIED;
        }
      }
    }
    // Keep this entrypoint limited to codecs with a real in-memory/native
    // decoder path. Path-bound formats (RAW/HEIC/TIFF/SVG/etc.) must fall back
    // to the file loader so they preserve the exact historical behavior and
    // metadata extraction stack.
    return E_NOTIMPL;
  }

  // 2. TurboJPEG Fast Path (skip for Ultra HDR / gain-map JPEGs so unified JPEG::Load handles XMP + MPF)
  if (fmt == L"JPEG" && !HasJpegGainMapMarkers(data, size)) {
    QV_LOG("LoadToFrame_Memory", TraceLoggingString("JPEG_Start", "Action"),
           TraceLoggingUInt64(size, "Size"));
    if (pLoaderName)
      *pLoaderName = L"TurboJPEG (MMF)";

    // [Opt] Thread-Local TurboJPEG Handle to avoid init overhead
    // 5-10ms overhead per init avoided.
    struct TjCtx {
      tjhandle h;
      TjCtx() { h = tj3Init(TJINIT_DECOMPRESS); }
      ~TjCtx() {
        if (h)
          tj3Destroy(h);
      }
    };
    static thread_local TjCtx t_ctx;

    tjhandle handle = t_ctx.h;
    if (!handle) {
      QV_LOG("LoadToFrame_Memory",
             TraceLoggingString("JPEG_NoHandle", "Action"));
      return E_FAIL;
    }

    // No Guard needed, handle persists with thread
    // Resetting to defaults might be needed?
    // tj3DecompressHeader/tj3Decompress8 overrides params anyway usually.
    // But scaling factor persists?
    // tj3SetScalingFactor sets a property. We should reset it or set it
    // explicitly every time. We do set it below if targetWidth > 0. If not, we
    // should reset it? Default is 1/1.
    tjscalingfactor sf = {1, 1};
    tj3SetScalingFactor(handle, sf);

    // [Fix] Use TurboJPEG v3 API correctly (Header -> Get)
    if (tj3DecompressHeader(handle, data, size) != 0) {
      QV_LOG("LoadToFrame_Memory",
             TraceLoggingString("JPEG_HeaderFail", "Action"),
             TraceLoggingString(tj3GetErrorStr(handle), "Error"));
      return E_FAIL;
    }

    int width = tj3Get(handle, TJPARAM_JPEGWIDTH);
    int height = tj3Get(handle, TJPARAM_JPEGHEIGHT);

    // [CMS Fix] If the JPEG is CMYK, TurboJPEG's TJPF_BGRA is naive.
    // Fall back to the file-path loader so the historical WIC/CMS path is
    // preserved.
    int colorspace = tj3Get(handle, TJPARAM_COLORSPACE);
    if (colorspace == TJCS_CMYK || colorspace == TJCS_YCCK) {
      QV_LOG("LoadToFrame_Memory",
             TraceLoggingString("JPEG_CMYK_Fallback", "Action"));
      return E_NOTIMPL;
    }

    // [Metadata] Populate Original Dimensions BEFORE Scaling
    if (pMetadata) {
      pMetadata->Width = width;
      pMetadata->Height = height;
      pMetadata->FileSize = size;
      pMetadata->Format = L"JPEG";

      int subsamp = tj3Get(handle, TJPARAM_SUBSAMP);
      switch (subsamp) {
      case TJSAMP_444:
        pMetadata->FormatDetails = L"4:4:4";
        break;
      case TJSAMP_422:
        pMetadata->FormatDetails = L"4:2:2";
        break;
      case TJSAMP_420:
        pMetadata->FormatDetails = L"4:2:0";
        break;
      case TJSAMP_GRAY:
        pMetadata->FormatDetails = L"Gray";
        break;
      case TJSAMP_440:
        pMetadata->FormatDetails = L"4:4:0";
        break;
      default:
        pMetadata->FormatDetails = L"Unknown";
        break;
      }
    }

    // Calculate Scaling
    tjscalingfactor chosenFactor = {1, 1};
    if (targetWidth > 0 || targetHeight > 0) {
      int numFactors;
      tjscalingfactor *factors = tj3GetScalingFactors(&numFactors);

      // Default target if one dimension is missing (preserve aspect ratio)
      // But usually caller passes both (screen size).
      // Actually, for "Fit", we usually want the image to be <= target
      // dimensions. Let's emulate LoadThumbJPEGFromMemory logic: find factor
      // that keeps image LARGER than target? "Fit" strategy usually implies we
      // downscale so that image fits INSIDE target. But IDCT selection usually
      // looks for "smallest factor >= target" to avoid software upscaling, OR
      // "largest factor <= target" if we want purely hardware? TurboJPEG docs
      // say: "choose the smallest scaling factor that generates an image larger
      // than or equal to the desired size". That's for thumbnails where you
      // crop/resize later. For full image view, we want the closest match.
      // Let's use simple logic: find factor that makes image definitely >=
      // target (for quality) or closest? Let's pick Closest match to target
      // size (Fit).

      int neededW = (targetWidth > 0) ? targetWidth : width;
      int neededH = (targetHeight > 0) ? targetHeight : height;

      double targetScale =
          std::min((double)neededW / width, (double)neededH / height);
      if (targetScale > 1.0)
        targetScale = 1.0;

      // Find scaling factor closest to targetScale
      double bestDiff = 100.0;
      for (int i = 0; i < numFactors; i++) {
        double f = (double)factors[i].num / factors[i].denom;
        double diff = std::abs(f - targetScale);
        if (diff < bestDiff) {
          bestDiff = diff;
          chosenFactor = factors[i];
        }
      }
      tj3SetScalingFactor(handle, chosenFactor);
    }

    // Get Scaled Dimensions
    int finalW = TJSCALED(width, chosenFactor);
    int finalH = TJSCALED(height, chosenFactor);

    // Allocate Pixel Buffer
    outFrame->width = finalW;
    outFrame->height = finalH;
    outFrame->stride = QuickView::CalculateAlignedStride(finalW, 4);
    outFrame->format = PixelFormat::BGRA8888;
    outFrame->formatDetails = L"8-bit JPEG (MMF)";
    outFrame->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
    outFrame->colorInfo.transfer = QuickView::TransferFunction::SRGB;
    outFrame->colorInfo.nominalBitDepth = 8;
    outFrame->srcWidth = width;
    outFrame->srcHeight = height;
    if (chosenFactor.num != chosenFactor.denom) {
      outFrame->formatDetails += L" Scaled";
    }

    size_t bufSize = outFrame->GetBufferSize();

    if (arena) {
      // [Fix] Use Allocate instead of Alloc
      outFrame->pixels = (uint8_t *)arena->Allocate(bufSize, 64);
      outFrame->memoryDeleter.Clear(); // Arena owned
    } else {
      outFrame->pixels = (uint8_t *)_aligned_malloc(bufSize, 64);
      outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
    }

    if (!outFrame->pixels) {
      return E_OUTOFMEMORY;
    }

    // Decompress
    // NOTE: This will trigger PAGE FAULTS for the entire file sequentially!
    // This effectively "Warms Up" the OS Cache for random access later.
    if (tj3Decompress8(handle, data, size, outFrame->pixels, outFrame->stride,
                       TJPF_BGRA) != 0) {
      QV_LOG("LoadToFrame_Memory",
             TraceLoggingString("JPEG_DecompressFail", "Action"),
             TraceLoggingString(tj3GetErrorStr(handle), "Error"));
      return E_FAIL;
    }
    QV_LOG("LoadToFrame_Memory", TraceLoggingString("JPEG_End", "Action"),
           TraceLoggingInt32(finalW, "Width"),
           TraceLoggingInt32(finalH, "Height"));

    // [CMS] Extract ICC Profile from TurboJPEG
    uint8_t *iccBuf = nullptr;
    size_t iccSize = 0;
    if (tj3GetICCProfile(handle, &iccBuf, &iccSize) == 0 && iccSize > 0) {
      outFrame->iccProfile.assign(iccBuf, iccBuf + iccSize);
      outFrame->colorInfo.hasEmbeddedIcc = true;

      std::wstring parsedColorSpace;
      ApplyJpegIccColorMetadata(iccBuf, iccSize, outFrame->colorInfo,
                                outFrame->hdrMetadata, &parsedColorSpace);

      // [v10.1] Sync back to metadata for unified Info Panel & CMS check
      if (pMetadata) {
        pMetadata->iccProfileData.assign(iccBuf, iccBuf + iccSize);
        pMetadata->HasEmbeddedColorProfile = true;
        if (!parsedColorSpace.empty()) {
          pMetadata->ColorSpace = parsedColorSpace;
        }
      }

      tj3Free(iccBuf);
    }

    if (pMetadata) {
      pMetadata->colorInfo = outFrame->colorInfo;
      pMetadata->hdrMetadata = outFrame->hdrMetadata;
    }

    // [EXIF Orientation] Extract Tag 0x0112 from JPEG binary payload
    int exifOri = ReadJpegExifOrientation(data, size);
    outFrame->exifOrientation = exifOri;
    if (pMetadata) {
      pMetadata->ExifOrientation = exifOri;
    }

    return S_OK;
  }

  // 3. New Unified High-Performance Dispatch for MMF paths
  {
    // Set up context
    DecodeContext ctx;
    ctx.allocator.ctx = arena;
    ctx.allocator.pfn = [](void *c, size_t s) -> uint8_t * {
      auto *a = static_cast<QuantumArena *>(c);
      if (a)
        return static_cast<uint8_t *>(a->Allocate(s, 64));
      return static_cast<uint8_t *>(_aligned_malloc(s, 64));
    };
    ctx.freeFunc.ctx = arena;
    ctx.freeFunc.pfn = [](void *c, uint8_t *p) {
      if (!p)
        return;
      auto *a = static_cast<QuantumArena *>(c);
      if (a && a->Owns(p))
        return;
      _aligned_free(p);
    };
    ctx.targetWidth = targetWidth;
    ctx.targetHeight = targetHeight;
    ctx.pLoaderName = pLoaderName;
    ctx.pMetadata = pMetadata;
    ctx.isTitanMode = false; // Cannot assume MMF; often used for archive extraction where full decode is needed
    ctx.preserveFloat = preserveFloat;
    ctx.forceRenderFull = (targetWidth == 0 && targetHeight == 0);
    ctx.targetHdrHeadroomStops = targetHdrHeadroomStops;

    DecodeResult result;
    bool animProbed = false;
    if (ShouldProbeAnimatedBufferCodec(fmt)) {
      std::shared_ptr<QuickView::MappedFile> animMap = std::move(sourceMmf);
      if (!animMap || !animMap->IsValid()) {
        animMap = QuickView::MappedFile::FromMemory(data, size);
      }
      animProbed = TryProbeAnimatedBuffer(std::move(animMap), fmt, result);
    }

    HRESULT hrUnified = animProbed
                            ? S_OK
                            : LoadBufferUnified(data, size, fmt, ctx, result);

    if (hrUnified == E_OUTOFMEMORY || hrUnified == E_ABORT)
      return hrUnified;

    if (FAILED(hrUnified) && hrUnified != E_NOTIMPL) {
      QV_LOG("LoadToFrame_Memory", TraceLoggingString("Unified_Fail", "Action"),
             TraceLoggingHResult(hrUnified, "HR"),
             TraceLoggingWideString(fmt.c_str(), "Format"));
    }

    if (SUCCEEDED(hrUnified) && result.pixels) {
      MoveDecodeResultToFrame(result, outFrame, arena);
      QV_LOG("LoadToFrame_Memory",
             TraceLoggingString("Unified_Success", "Action"),
             TraceLoggingWideString(fmt.c_str(), "Format"));

      if (pMetadata && result.width > 0) {
        pMetadata->Width = (result.metadata.Width > 0) ? result.metadata.Width : static_cast<UINT>(result.width);
        pMetadata->Height = (result.metadata.Height > 0) ? result.metadata.Height : static_cast<UINT>(result.height);
        pMetadata->Format = fmt;
        pMetadata->ExifOrientation = result.metadata.ExifOrientation;
        pMetadata->FormatDetails = result.metadata.FormatDetails;
        if (!result.metadata.LoaderName.empty()) {
          pMetadata->LoaderName = result.metadata.LoaderName;
        }
        pMetadata->colorInfo = result.metadata.colorInfo;
        pMetadata->hdrMetadata = result.metadata.hdrMetadata;
        pMetadata->HasEmbeddedColorProfile = result.metadata.HasEmbeddedColorProfile;
        pMetadata->ColorSpace = result.metadata.ColorSpace;
        if (!result.metadata.iccProfileData.empty()) {
            pMetadata->iccProfileData.assign(result.metadata.iccProfileData.begin(), result.metadata.iccProfileData.end());
        }
      }
      if (pLoaderName && !result.metadata.LoaderName.empty()) {
        *pLoaderName = result.metadata.LoaderName;
      }
      return S_OK;
    }
  }

  return E_NOTIMPL;
}

// [v9.2] Redesigned Format Detection: Extension-First for RAW
// RAW formats are too varied (40+ types using TIFF/ISOBMFF/proprietary
// containers). Extension is the ONLY reliable indicator for RAW. Magic bytes
// are unreliable.
static std::wstring DetectFormatFromHeaderBytes(LPCWSTR filePath,
                                              const uint8_t *data,
                                              size_t size) {
  if (!filePath)
    return L"Unknown";

  // === STEP 1: Extension-based RAW / Vector / Metafile Detection ===
  if (QuickView::IsRawPath(filePath))
    return L"RAW";

  const std::wstring_view ext = QuickView::ExtensionOf(filePath);
  if (QuickView::ExtEqualsIgnoreCase(ext, L".svg") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".svgz"))
    return L"SVG";
  if (QuickView::ExtEqualsIgnoreCase(ext, L".emf") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".emz"))
    return L"EMF";
  if (QuickView::ExtEqualsIgnoreCase(ext, L".wmf") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".wmz"))
    return L"WMF";
  if (QuickView::ExtEqualsIgnoreCase(ext, L".pdf") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".ai"))
    return L"PDF";

  // === STEP 2: Magic Bytes Detection ===
  if (!data || size == 0)
    return L"Unknown";

  const size_t magicLen = (std::min)(size, static_cast<size_t>(64));
  std::wstring fmt = DetectFormatFromContent(data, magicLen);

  // === STEP 3: Extension Fallbacks ===
  if (fmt == L"Unknown") {
    if (QuickView::ExtEqualsIgnoreCase(ext, L".tga") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".icb") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".vda") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".vst"))
      return L"TGA";
    if (QuickView::ExtEqualsIgnoreCase(ext, L".jxl"))
      return L"JXL";
    if (QuickView::ExtEqualsIgnoreCase(ext, L".dds"))
      return L"DDS";
    if (QuickView::ExtEqualsIgnoreCase(ext, L".wdp") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".hdp") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".jxr"))
      return L"JXR";
    if (QuickView::ExtEqualsIgnoreCase(ext, L".hif"))
      return L"HEIC";
    if (QuickView::ExtEqualsIgnoreCase(ext, L".ani"))
      return L"ANI";
    if (QuickView::ExtEqualsIgnoreCase(ext, L".eps"))
      return L"EPS";
  }

  return fmt;
}

static std::wstring DetectFormatFromContent(LPCWSTR filePath) {
  if (!filePath)
    return L"Unknown";

  // === STEP 1: Extension-based RAW Detection (Highest Priority) ===
  if (QuickView::IsRawPath(filePath))
    return L"RAW";

  const std::wstring_view ext = QuickView::ExtensionOf(filePath);
  if (QuickView::ExtEqualsIgnoreCase(ext, L".svg") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".svgz"))
    return L"SVG";
  if (QuickView::ExtEqualsIgnoreCase(ext, L".emf") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".emz"))
    return L"EMF";
  if (QuickView::ExtEqualsIgnoreCase(ext, L".wmf") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".wmz"))
    return L"WMF";
  if (QuickView::ExtEqualsIgnoreCase(ext, L".pdf") ||
      QuickView::ExtEqualsIgnoreCase(ext, L".ai"))
    return L"PDF";

  // === STEP 2: Magic Bytes Detection (for non-RAW formats) ===
  uint8_t magic[64] = {0};
  size_t read = PeekHeader(filePath, magic, 64);
  return DetectFormatFromHeaderBytes(filePath, magic, read);
}

static QuickView::ColorPrimaries GuessPrimariesFromMetadataColorSpace(
    const CImageLoader::ImageMetadata &metadata) {
  std::wstring colorSpace = metadata.ColorSpace;
  std::transform(colorSpace.begin(), colorSpace.end(), colorSpace.begin(),
                 ::towlower);

  if (colorSpace.contains(L"p3"))
    return QuickView::ColorPrimaries::DisplayP3;
  if (colorSpace.contains(L"2020") || colorSpace.contains(L"2100"))
    return QuickView::ColorPrimaries::Rec2020;
  if (colorSpace.contains(L"adobe"))
    return QuickView::ColorPrimaries::AdobeRGB;
  if (colorSpace.contains(L"prophoto"))
    return QuickView::ColorPrimaries::ProPhotoRGB;
  if (colorSpace.contains(L"srgb"))
    return QuickView::ColorPrimaries::SRGB;
  return QuickView::ColorPrimaries::Unknown;
}

static bool IsHdrTransferFunction(QuickView::TransferFunction transfer) {
  return transfer == QuickView::TransferFunction::PQ ||
         transfer == QuickView::TransferFunction::HLG;
}

static bool IsWicFloatOrHalfFormat(const WICPixelFormatGUID &srcFormat) {
  return IsEqualGUID(srcFormat, GUID_WICPixelFormat128bppRGBAFloat) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat128bppPRGBAFloat) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat128bppRGBFloat) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat96bppRGBFloat) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppRGBAHalf) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppPRGBAHalf) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppRGBHalf) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat48bppRGBHalf) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat32bppRGBE) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat32bppGrayFloat) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat16bppGrayHalf);
}

static bool IsWicFixedPointOrXrFormat(const WICPixelFormatGUID &srcFormat) {
  return IsEqualGUID(srcFormat, GUID_WICPixelFormat16bppGrayFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat32bppGrayFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat48bppRGBFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat48bppBGRFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppRGBAFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppBGRAFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppRGBFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat96bppRGBFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat128bppRGBAFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat128bppRGBFixedPoint) ||
         IsEqualGUID(srcFormat, GUID_WICPixelFormat32bppRGBA1010102XR);
}

static bool IsWicExtendedRangeFormat(const WICPixelFormatGUID &srcFormat) {
  return IsWicFloatOrHalfFormat(srcFormat) ||
         IsWicFixedPointOrXrFormat(srcFormat);
}

static void PopulateHdrInfoFromWicPixelFormat(
    const WICPixelFormatGUID &pixelFormat,
    CImageLoader::ImageMetadata *metadata,
    QuickView::PixelColorInfo *colorInfoOut = nullptr) {
  if (!metadata)
    return;

  // For native formats where we have dedicated codecs (AVIF, JXL, RAW, PNG),
  // WIC is only used as an EXIF/GPS tag reader. Do not let WIC's intermediate
  // bitmap format overwrite our authoritative color and bit depth info!
  if (metadata->Format == L"AVIF" || metadata->Format == L"JXL" ||
      metadata->Format == L"RAW" || metadata->Format == L"Raw" ||
      metadata->Format == L"PNG") {
    return;
  }
  if (metadata->colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr ||
      metadata->colorInfo.IsSceneLinear() ||
      metadata->hdrMetadata.isHdr ||
      metadata->hdrMetadata.hasGainMap ||
      metadata->hdrMetadata.transfer == QuickView::TransferFunction::PQ ||
      metadata->hdrMetadata.transfer == QuickView::TransferFunction::HLG) {
    return;
  }

  const bool isFloat = IsWicFloatOrHalfFormat(pixelFormat);
  const bool isFixedOrXr = IsWicFixedPointOrXrFormat(pixelFormat);
  const bool isExtendedRange = isFloat || isFixedOrXr;

  const bool isHighBitDepth =
      isExtendedRange ||
      IsEqualGUID(pixelFormat, GUID_WICPixelFormat64bppRGBA) ||
      IsEqualGUID(pixelFormat, GUID_WICPixelFormat64bppPRGBA) ||
      IsEqualGUID(pixelFormat, GUID_WICPixelFormat64bppRGB) ||
      IsEqualGUID(pixelFormat, GUID_WICPixelFormat48bppRGB) ||
      IsEqualGUID(pixelFormat, GUID_WICPixelFormat16bppGray) ||
      IsEqualGUID(pixelFormat, GUID_WICPixelFormat32bppRGBA1010102);

  if (!isHighBitDepth)
    return;

  const bool isJxr = (metadata->Format == L"JXR");
  QuickView::PixelColorInfo inferred = metadata->colorInfo;
  if (isExtendedRange) {
    inferred.dataSpace = isJxr
                             ? QuickView::PixelDataSpace::SceneLinearScRgb
                             : QuickView::PixelDataSpace::SceneLinear;
    inferred.transfer = QuickView::TransferFunction::Linear;
  } else {
    const bool hasHdrTransfer =
        IsHdrTransferFunction(metadata->hdrMetadata.transfer) ||
        IsHdrTransferFunction(inferred.transfer);
    inferred.dataSpace = hasHdrTransfer
                             ? QuickView::PixelDataSpace::EncodedHdr
                             : QuickView::PixelDataSpace::EncodedSdr;
    if (inferred.transfer == QuickView::TransferFunction::Unknown) {
      inferred.transfer =
          metadata->hdrMetadata.transfer != QuickView::TransferFunction::Unknown
              ? metadata->hdrMetadata.transfer
              : QuickView::TransferFunction::SRGB;
    }
  }
  if (inferred.primaries == QuickView::ColorPrimaries::Unknown) {
    inferred.primaries = GuessPrimariesFromMetadataColorSpace(*metadata);
  }
  if (inferred.primaries == QuickView::ColorPrimaries::Unknown &&
      isExtendedRange) {
    inferred.primaries = QuickView::ColorPrimaries::SRGB;
  }
  if (inferred.nominalBitDepth == 0) {
    if (IsEqualGUID(pixelFormat, GUID_WICPixelFormat128bppRGBAFloat) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat128bppPRGBAFloat) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat128bppRGBFloat) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat96bppRGBFloat) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat32bppGrayFloat) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat32bppGrayFixedPoint) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat96bppRGBFixedPoint) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat128bppRGBAFixedPoint) ||
        IsEqualGUID(pixelFormat, GUID_WICPixelFormat128bppRGBFixedPoint)) {
      inferred.nominalBitDepth = 32;
    } else if (IsEqualGUID(pixelFormat, GUID_WICPixelFormat32bppRGBA1010102) ||
               IsEqualGUID(pixelFormat, GUID_WICPixelFormat32bppRGBA1010102XR)) {
      inferred.nominalBitDepth = 10;
    } else {
      inferred.nominalBitDepth = 16;
    }
  }
  metadata->colorInfo = inferred;
  if (colorInfoOut)
    *colorInfoOut = inferred;

  if (metadata->hdrMetadata.transfer == QuickView::TransferFunction::Unknown) {
    metadata->hdrMetadata.transfer = inferred.transfer;
  }
  if (metadata->hdrMetadata.primaries == QuickView::ColorPrimaries::Unknown) {
    metadata->hdrMetadata.primaries = inferred.primaries;
  }
  if (isExtendedRange) {
    metadata->hdrMetadata.isValid = true;
    metadata->hdrMetadata.isSceneLinear = true;
    if (isJxr) {
      metadata->hdrMetadata.isHdr = true;
    }
  } else if (inferred.dataSpace == QuickView::PixelDataSpace::EncodedHdr) {
    metadata->hdrMetadata.isValid = true;
    metadata->hdrMetadata.isHdr = true;
  }
}

static void PopulateHdrInfoFromPngInfo(const WuffsLoader::WuffsImageInfo &info,
                                       CImageLoader::ImageMetadata *metadata) {
  if (!metadata)
    return;

  if (info.bitDepth > 0) {
    metadata->colorInfo.nominalBitDepth =
        static_cast<uint8_t>((std::min)(info.bitDepth, 255));
  }
  if (info.transfer != QuickView::TransferFunction::Unknown) {
    metadata->colorInfo.transfer = info.transfer;
    metadata->hdrMetadata.transfer = info.transfer;
  } else if (metadata->colorInfo.transfer ==
             QuickView::TransferFunction::Unknown) {
    metadata->colorInfo.transfer = QuickView::TransferFunction::SRGB;
  }
  if (info.primaries != QuickView::ColorPrimaries::Unknown) {
    metadata->colorInfo.primaries = info.primaries;
    metadata->hdrMetadata.primaries = info.primaries;
  } else if (metadata->colorInfo.primaries ==
             QuickView::ColorPrimaries::Unknown) {
    metadata->colorInfo.primaries =
        metadata->HasEmbeddedColorProfile.value_or(false)
            ? GuessPrimariesFromMetadataColorSpace(*metadata)
            : QuickView::ColorPrimaries::SRGB;
  }

  metadata->colorInfo.hasEmbeddedIcc = metadata->HasEmbeddedColorProfile.value_or(false);
  metadata->colorInfo.dataSpace =
      IsHdrTransferFunction(metadata->colorInfo.transfer)
          ? QuickView::PixelDataSpace::EncodedHdr
          : QuickView::PixelDataSpace::EncodedSdr;

  if (metadata->colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr) {
    metadata->hdrMetadata.isValid = true;
    metadata->hdrMetadata.isHdr = true;
  }
  if (info.hasNitsMetadata) {
    metadata->hdrMetadata.hasNitsMetadata = true;
    metadata->hdrMetadata.maxCLLNits = info.maxCLLNits;
    metadata->hdrMetadata.maxFALLNits = info.maxFALLNits;
    metadata->hdrMetadata.masteringMaxNits = info.masteringMaxNits;
    metadata->hdrMetadata.masteringMinNits = info.masteringMinNits;
  }
}

static void
PopulateHdrInfoFromPsdHeader(const uint8_t *data, size_t size,
                             CImageLoader::ImageMetadata *metadata) {
  if (!data || size < 26 || !metadata)
    return;
  if (memcmp(data, "8BPS", 4) != 0)
    return;

  const uint16_t version = static_cast<uint16_t>((data[4] << 8) | data[5]);
  const uint16_t depth = static_cast<uint16_t>((data[22] << 8) | data[23]);
  const uint16_t colorMode = static_cast<uint16_t>((data[24] << 8) | data[25]);
  if (version != 1 && version != 2)
    return;

  metadata->colorInfo.nominalBitDepth =
      static_cast<uint8_t>((std::min)(depth, static_cast<uint16_t>(255)));
  if (metadata->colorInfo.transfer == QuickView::TransferFunction::Unknown) {
    metadata->colorInfo.transfer = (depth >= 32)
                                       ? QuickView::TransferFunction::Linear
                                       : QuickView::TransferFunction::SRGB;
  }
  if (metadata->colorInfo.primaries == QuickView::ColorPrimaries::Unknown &&
      depth >= 32 && (colorMode == 3 || colorMode == 1)) {
    metadata->colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
  }
  metadata->colorInfo.dataSpace = (depth >= 32)
                                      ? QuickView::PixelDataSpace::SceneLinear
                                      : QuickView::PixelDataSpace::EncodedSdr;

  if (depth >= 32) {
    metadata->hdrMetadata.isValid = true;
    metadata->hdrMetadata.isHdr = true;
    metadata->hdrMetadata.isSceneLinear = true;
    metadata->hdrMetadata.transfer = QuickView::TransferFunction::Linear;
    metadata->hdrMetadata.primaries = metadata->colorInfo.primaries;
  }
}

static void ProbeNativeWicFrameInfo(IWICBitmapFrameDecode *frame,
                                    IWICImagingFactory *factory,
                                    CImageLoader::ImageMetadata *metadata) {
  if (!frame || !metadata)
    return;

  double dpiX = 96.0;
  double dpiY = 96.0;
  if (SUCCEEDED(frame->GetResolution(&dpiX, &dpiY))) {
      if (dpiX > 0.0) metadata->DpiX = dpiX;
      if (dpiY > 0.0) metadata->DpiY = dpiY;
  }

  // Extract ICC color contexts before pixel-format inference so CICP / profile names
  // inform PopulateHdrInfoFromWicPixelFormat rather than leaving primaries Unknown.
  if (factory) {
    UINT count = 0;
    if (SUCCEEDED(frame->GetColorContexts(0, nullptr, &count)) && count > 0) {
      std::vector<ComPtr<IWICColorContext>> contexts(count);
      std::vector<IWICColorContext *> rawContexts(count);
      for (UINT i = 0; i < count; ++i) {
        if (FAILED(factory->CreateColorContext(&contexts[i])) || !contexts[i]) {
          rawContexts[i] = nullptr;
          continue;
        }
        rawContexts[i] = contexts[i].Get();
      }

      UINT actual = 0;
      if (SUCCEEDED(frame->GetColorContexts(count, rawContexts.data(), &actual))) {
        for (UINT i = 0; i < actual; ++i) {
          if (!contexts[i])
            continue;
          WICColorContextType type = WICColorContextUninitialized;
          if (FAILED(contexts[i]->GetType(&type)))
            continue;
          if (type != WICColorContextProfile)
            continue;

          UINT cbProfile = 0;
          if (FAILED(contexts[i]->GetProfileBytes(0, nullptr, &cbProfile)) ||
              cbProfile == 0) {
            continue;
          }

          std::vector<BYTE> profile(cbProfile);
          if (FAILED(contexts[i]->GetProfileBytes(cbProfile, profile.data(),
                                                  &cbProfile))) {
            continue;
          }

          if (metadata->HasEmbeddedColorProfile.has_value() &&
              !metadata->HasEmbeddedColorProfile.value()) {
            continue;
          }

          if (metadata->iccProfileData.empty()) {
            metadata->iccProfileData.assign(profile.begin(), profile.end());
          }
          if (!metadata->HasEmbeddedColorProfile.has_value()) {
            metadata->HasEmbeddedColorProfile = true;
          }
          metadata->colorInfo.hasEmbeddedIcc = true;
          if (metadata->ColorSpace.empty() ||
              metadata->ColorSpace == L"Uncalibrated") {
            std::wstring desc =
                CImageLoader::ParseICCProfileName(profile.data(), profile.size());
            if (!desc.empty())
              metadata->ColorSpace = desc;
          }

          QuickView::ColorPrimaries cicpPrimaries = QuickView::ColorPrimaries::Unknown;
          QuickView::TransferFunction cicpTransfer = QuickView::TransferFunction::Unknown;
          if (QuickView::TryParseIccCicp(profile.data(), profile.size(),
                                          &cicpPrimaries, &cicpTransfer)) {
            if (metadata->colorInfo.primaries == QuickView::ColorPrimaries::Unknown &&
                cicpPrimaries != QuickView::ColorPrimaries::Unknown) {
              metadata->colorInfo.primaries = cicpPrimaries;
              metadata->hdrMetadata.primaries = cicpPrimaries;
            }
            if (metadata->colorInfo.transfer == QuickView::TransferFunction::Unknown &&
                cicpTransfer != QuickView::TransferFunction::Unknown) {
              metadata->colorInfo.transfer = cicpTransfer;
              metadata->hdrMetadata.transfer = cicpTransfer;
              if (IsHdrTransferFunction(cicpTransfer)) {
                metadata->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedHdr;
                metadata->hdrMetadata.isValid = true;
                metadata->hdrMetadata.isHdr = true;
              }
            }
          }
          break;
        }
      }
    }
  }

  WICPixelFormatGUID srcFormat = {};
  if (SUCCEEDED(frame->GetPixelFormat(&srcFormat))) {
    PopulateHdrInfoFromWicPixelFormat(srcFormat, metadata);
  }
}

HRESULT CImageLoader::Initialize(IWICImagingFactory *wicFactory) {
  if (!wicFactory)
    return E_INVALIDARG;
  m_wicFactory = wicFactory;
  return S_OK;
}

HRESULT CImageLoader::LoadFromFile(LPCWSTR filePath,
                                   IWICBitmapSource **bitmap) {
  if (!filePath || !bitmap)
    return E_INVALIDARG;

  // Delegate to the new architecture (Detected Logic + Specialized Loaders +
  // WIC Fallback)

  std::wstring loaderName; // Optional, or ignore

  // We cast IWICBitmap** to IWICBitmapSource**?
  // No, LoadToMemory returns IWICBitmap. We want IWICBitmapSource.
  // IWICBitmap* supports IWICBitmapSource interface.
  // But pointers are different? No, inheritance.

  // Actually LoadToMemory signature:
  // HRESULT LoadToMemory(LPCWSTR filePath, IWICBitmap** ppBitmap, std::wstring*
  // pLoaderName = nullptr);

  ComPtr<IWICBitmap> ptrBitmap;
  HRESULT hr = LoadToMemory(filePath, &ptrBitmap, nullptr);

  if (SUCCEEDED(hr)) {
    *bitmap = ptrBitmap.Detach(); // Detach gives strictly the pointer.
    return S_OK;
  }

  return hr;
}

// High-Performance Library Includes

#include <libraw/libraw.h> // libraw
#include <webp/decode.h>   // libwebp
#include <wincodec.h>


#include "exif.h"
#include <algorithm>
#include <string>
#include <vector>
// [v6.0] EasyExif

// Wuffs (Google's memory-safe decoder)
// Implementation is in WuffsImpl.cpp with selective module loading

// [v5.3] Global storage - kept for internal decoder use, exposed via
// DecodeResult.metadata
std::wstring g_lastFormatDetails;
int g_lastExifOrientation = 1;

// Read EXIF Orientation from JPEG file (Tag 0x0112)
// Read EXIF Orientation from JPEG file (Tag 0x0112)
// Returns 1-8, or 1 if not found/error
static int ReadJpegExifOrientation(const uint8_t *data, size_t size) {
  if (size < 12)
    return 1;

  // Check JPEG SOI marker
  if (data[0] != 0xFF || data[1] != 0xD8)
    return 1;

  size_t offset = 2;
  while (offset + 4 < size) {
    if (data[offset] != 0xFF)
      break;
    uint8_t marker = data[offset + 1];

    // Skip padding
    if (marker == 0xFF) {
      offset++;
      continue;
    }

    // End markers
    if (marker == 0xD9 || marker == 0xDA)
      break;

    uint16_t segLen = (static_cast<uint16_t>(data[offset + 2]) << 8) | data[offset + 3];
    if (segLen < 2 || static_cast<size_t>(segLen) > size - (offset + 2)) {
      break;
    }

    // APP1 (EXIF)
    if (marker == 0xE1 && segLen > 8) {
      const uint8_t *exif = data + offset + 4;
      size_t exifLen = segLen - 2;

      // Check "Exif\0\0" header
      if (exifLen > 6 && memcmp(exif, "Exif\0\0", 6) == 0) {
        const uint8_t *tiff = exif + 6;
        size_t tiffLen = exifLen - 6;

        if (tiffLen < 8)
          return 1;

        // Byte order
        bool littleEndian = (tiff[0] == 'I' && tiff[1] == 'I');
        bool bigEndian = (tiff[0] == 'M' && tiff[1] == 'M');
        if (!littleEndian && !bigEndian)
          return 1;

        auto read16 = [&](const uint8_t *p) -> uint16_t {
          return littleEndian ? (p[0] | (p[1] << 8)) : ((p[0] << 8) | p[1]);
        };
        auto read32 = [&](const uint8_t *p) -> uint32_t {
          return littleEndian
                     ? (p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24))
                     : ((p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
        };

        // IFD0 offset
        uint32_t ifdOffset = read32(tiff + 4);
        if (static_cast<uint64_t>(ifdOffset) + 2 > tiffLen)
          return 1;

        const uint8_t *ifd = tiff + ifdOffset;
        uint16_t numEntries = read16(ifd);
        ifd += 2;

        for (uint16_t i = 0; i < numEntries && (ifd + 12 <= tiff + tiffLen);
             i++, ifd += 12) {
          uint16_t tag = read16(ifd);
          if (tag == 0x0112) { // Orientation tag
            uint16_t type = read16(ifd + 2);
            if (type == 3) { // SHORT
              uint16_t orientation = read16(ifd + 8);
              if (orientation >= 1 && orientation <= 8) {
                return orientation;
              }
            }
            break;
          }
        }
      }
    }

    offset += 2 + segLen;
  }
  return 1;
}

// [v6.2] Refined EasyExif Populator (Fixes Date Priority & 35mm)
// Moved to Top for visibility to JXL/AVIF loaders
static void
PopulateMetadataFromEasyExif_Refined(const easyexif::EXIFInfo &exif,
                                     CImageLoader::ImageMetadata &meta) {
  if (!exif.Make.empty())
    meta.Make = std::wstring(exif.Make.begin(), exif.Make.end());
  if (!exif.Model.empty())
    meta.Model = std::wstring(exif.Model.begin(), exif.Model.end());
  if (!exif.Software.empty())
    meta.Software = std::wstring(exif.Software.begin(), exif.Software.end());
  if (!exif.LensInfo.Model.empty())
    meta.Lens =
        std::wstring(exif.LensInfo.Model.begin(), exif.LensInfo.Model.end());

  // Date: FORCE OVERWRITE (Priority: EXIF > FileSystem)
  if (!exif.DateTimeOriginal.empty()) {
    meta.Date = std::wstring(exif.DateTimeOriginal.begin(),
                             exif.DateTimeOriginal.end());
  } else if (!exif.DateTime.empty()) {
    meta.Date = std::wstring(exif.DateTime.begin(), exif.DateTime.end());
  }

  // Exposure
  if (exif.ISOSpeedRatings > 0)
    meta.ISO = std::to_wstring(exif.ISOSpeedRatings);

  if (exif.ExposureTime > 0) {
    wchar_t buf[32];
    if (exif.ExposureTime >= 1.0)
      swprintf_s(buf, L"%.1fs", exif.ExposureTime);
    else
      swprintf_s(buf, L"1/%.0fs", 1.0 / exif.ExposureTime);
    meta.Shutter = buf;
  }

  if (exif.FNumber > 0) {
    wchar_t buf[32];
    swprintf_s(buf, L"f/%.1f", exif.FNumber);
    meta.Aperture = buf;
  }

  // Focal Length & 35mm Equivalent
  if (exif.FocalLength > 0) {
    wchar_t buf[64];
    if (exif.LensInfo.FocalLengthIn35mm > 0) {
      swprintf_s(buf, L"%.0fmm (%.0fmm)", exif.FocalLength,
                 exif.LensInfo.FocalLengthIn35mm);
      meta.Focal35mm =
          std::to_wstring((int)exif.LensInfo.FocalLengthIn35mm) + L"mm";
    } else {
      swprintf_s(buf, L"%.0fmm", exif.FocalLength);
    }
    meta.Focal = buf;
  }

  if (std::abs(exif.ExposureBiasValue) > 0.001) {
    wchar_t buf[32];
    swprintf_s(buf, L"%+.1f ev", exif.ExposureBiasValue);
    meta.ExposureBias = buf;
  }

  // Flash
  meta.Flash = (exif.Flash & 1) ? L"Flash: On" : L"Flash: Off";

  // GPS
  if (exif.GeoLocation.Latitude != 0 || exif.GeoLocation.Longitude != 0) {
    meta.HasGPS = true;
    meta.Latitude = exif.GeoLocation.Latitude;
    meta.Longitude = exif.GeoLocation.Longitude;
    meta.Altitude = exif.GeoLocation.Altitude;
  }

  // [v6.2] Level 1: EXIF Color Space (Only if ICC profile didn't specify a profile name)
  if (meta.ColorSpace.empty()) {
    if (exif.ColorSpace == 1)
      meta.ColorSpace = L"sRGB";
    else if (exif.ColorSpace == 2)
      meta.ColorSpace = L"Adobe RGB";
    else if (exif.ColorSpace == 65535)
      meta.ColorSpace = L"Uncalibrated";
  }

  // [Fix] Populate Orientation!
  if (exif.Orientation >= 1 && exif.Orientation <= 8) {
    meta.ExifOrientation = exif.Orientation;
  }
}

// Helper to read file to vector
bool ReadFileToVector(LPCWSTR filePath, std::vector<uint8_t> &buffer) {
  if (QuickView::Codec::GetVfsFileData(filePath, buffer))
    return true;

  HANDLE hFile = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return false;

  DWORD fileSize = GetFileSize(hFile, nullptr);
  if (fileSize == INVALID_FILE_SIZE) {
    CloseHandle(hFile);
    return false;
  }

  buffer.resize(fileSize);
  DWORD bytesRead;
  BOOL result = ReadFile(hFile, buffer.data(), fileSize, &bytesRead, nullptr);
  CloseHandle(hFile);
  return result && bytesRead == fileSize;
}

// [CMS/PMR] PMR-aware file reader
static bool ReadFileToPMR(LPCWSTR filePath, std::pmr::vector<uint8_t> &buffer,
                          [[maybe_unused]] std::pmr::memory_resource *mr) {
  HANDLE hFile = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return false;

  DWORD fileSize = GetFileSize(hFile, nullptr);
  if (fileSize == INVALID_FILE_SIZE) {
    CloseHandle(hFile);
    return false;
  }

  buffer.resize(fileSize);
  DWORD bytesRead;
  BOOL result = ReadFile(hFile, buffer.data(), fileSize, &bytesRead, nullptr);
  CloseHandle(hFile);
  return result && bytesRead == fileSize;
}

HRESULT CImageLoader::CreateWICBitmapFromMemory(UINT width, UINT height,
                                                REFGUID format, UINT stride,
                                                UINT size, BYTE *data,
                                                IWICBitmap **ppBitmap) {
  if (!m_wicFactory)
    return E_FAIL;
  return m_wicFactory->CreateBitmapFromMemory(width, height, format, stride,
                                              size, data, ppBitmap);
}

HRESULT CImageLoader::CreateWICBitmapCopy(UINT width, UINT height,
                                          REFGUID format, UINT stride,
                                          UINT size, BYTE *data,
                                          IWICBitmap **ppBitmap) {
  if (!m_wicFactory || !ppBitmap)
    return E_FAIL;

  // 1. Create a blank WIC Bitmap (Standalone)
  HRESULT hr = m_wicFactory->CreateBitmap(width, height, format,
                                          WICBitmapCacheOnDemand, ppBitmap);
  if (FAILED(hr))
    return hr;

  // 2. Lock the bitmap to access pixels
  ComPtr<IWICBitmapLock> pLock;
  WICRect rc = {0, 0, (INT)width, (INT)height};
  hr = (*ppBitmap)->Lock(&rc, WICBitmapLockWrite, &pLock);
  if (FAILED(hr))
    return hr;

  // 3. Robust Copy (Row-by-Row)
  UINT cbBufferSize = 0;
  BYTE *pvScan0 = nullptr;
  UINT wicStride = 0;

  hr = pLock->GetDataPointer(&cbBufferSize, &pvScan0);
  if (SUCCEEDED(hr)) {
    pLock->GetStride(&wicStride);

    // Case A: Strides match (Fast Path)
    if (wicStride == stride) {
      if (cbBufferSize >= size) {
        memcpy(pvScan0, data, size);
      } else {
        hr = E_OUTOFMEMORY;
      }
    }
    // Case B: Strides differ (Safe Path)
    else {
      for (UINT y = 0; y < height; ++y) {
        BYTE *pDest = pvScan0 + (size_t)y * wicStride;
        const BYTE *pSrc = data + (size_t)y * stride;
        // Safety check for buffer overrun
        if ((pDest + stride - pvScan0) <= cbBufferSize) {
          memcpy(pDest, pSrc, width * 4); // Copy ONLY valid pixels (Tight Row),
                                          // ignore stride padding
        }
      }
    }
  }

  // 4. Unlock
  pLock.Reset();
  return hr;
}

// Standard JPEG luminance quantization table (Q=50)
static const int std_luminance_qtable[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};

// Estimate JPEG quality from quantization table in buffer
// Returns 0-100, or -1 if unable to parse
static int GetJpegQualityFromBuffer(const uint8_t *data, size_t size) {
  if (!data || size < 20)
    return -1;

  auto ComputeQualityFromQTable64 = [](const uint8_t *qBytes) -> int {
    double total_scale = 0.0;
    for (int j = 0; j < 64; j++) {
      if (std_luminance_qtable[j] > 0) {
        total_scale += static_cast<double>(qBytes[j]) / std_luminance_qtable[j];
      }
    }
    const double avg_scale = total_scale / 64.0;
    int quality;
    if (avg_scale <= 0.0)
      quality = 100;
    else if (avg_scale >= 1.0)
      quality = static_cast<int>(50.0 / avg_scale);
    else
      quality = static_cast<int>(100.0 - (avg_scale * 50.0));

    if (quality > 100)
      quality = 100;
    if (quality < 1)
      quality = 1;
    return quality;
  };

  // Fast structured JPEG marker scan: jump segment-by-segment up to SOS (0xFF 0xDA),
  // avoiding false positives inside EXIF/XMP/ICC payloads and skipping entropy data.
  if (size >= 4 && data[0] == 0xFF && data[1] == 0xD8) {
    size_t pos = 2;
    const size_t headerLimit = (std::min)(size, static_cast<size_t>(1048576));
    while (pos + 4 <= headerLimit) {
      if (data[pos] != 0xFF) {
        ++pos;
        continue;
      }
      while (pos < headerLimit && data[pos] == 0xFF) {
        ++pos;
      }
      if (pos >= headerLimit)
        break;

      const uint8_t marker = data[pos++];
      if (marker == 0x00 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
        continue;
      }
      if (marker == 0xD9 || marker == 0xDA) { // EOI or SOS (scan entropy stream starts)
        break;
      }
      if (pos + 2 > headerLimit)
        break;

      const uint16_t segLen =
          (static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1];
      if (segLen < 2 || pos + segLen > size)
        break;

      if (marker == 0xDB && segLen >= 67) {
        const uint8_t pq = (data[pos + 2] >> 4) & 0x0F;
        if (pq == 0) {
          return ComputeQualityFromQTable64(data + pos + 3);
        }
      }
      pos += segLen;
    }
    return -1;
  }

  // Fallback for non-SOI fragments: strictly cap scan at 64 KB
  const size_t scanLimit = (std::min)(size, static_cast<size_t>(65536));
  if (scanLimit <= 70)
    return -1;
  for (size_t i = 0; i < scanLimit - 70; i++) {
    if (data[i] == 0xFF && data[i + 1] == 0xDB) {
      size_t offset = i + 5;
      if (offset + 64 <= size) {
        return ComputeQualityFromQTable64(data + offset);
      }
      return -1;
    }
  }
  return -1;
}

// ----------------------------------------------------------------------------
// [Titan Engine] Region Decoding Implementation
// ----------------------------------------------------------------------------

// Forward declaration

// Logic: Robust TurboJPEG 3 Region Decoding
// Logic: Robust TurboJPEG 3 Region Decoding with Software Resize Support
static HRESULT LoadJpegRegion_V3(const uint8_t *buf, size_t bufSize,
                                 QuickView::RegionRect rect, float scale,
                                 QuickView::RawImageFrame *outFrame,
                                 QuickView::TileMemoryManager *tileManager,
                                 QuantumArena *arena, int explicitTargetW = 0,
                                 int explicitTargetH = 0) {
  // Initialize v3 Decompressor
  tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
  if (!tj)
    return E_FAIL;
  struct TjGuard {
    tjhandle h;
    ~TjGuard() {
      if (h)
        tj3Destroy(h);
    }
  } guard{tj};

  if (tj3DecompressHeader(tj, buf, bufSize) != 0)
    return E_FAIL;

  int width = tj3Get(tj, TJPARAM_JPEGWIDTH);
  int height = tj3Get(tj, TJPARAM_JPEGHEIGHT);

  // 1. Calculate Scaling Factor
  int numFactors;
  tjscalingfactor *factors = tj3GetScalingFactors(&numFactors);
  tjscalingfactor chosen = {1, 1};

  // [Safety] Bounds Check Input
  if (rect.w <= 0 || rect.h <= 0)
    return E_INVALIDARG;

  // TurboJPEG supports max 1/8.
  float bestDiff = 100.0f;
  for (int i = 0; i < numFactors; i++) {
    float f = (float)factors[i].num / factors[i].denom;
    float diff = std::abs(f - scale);
    if (diff < bestDiff) {
      bestDiff = diff;
      chosen = factors[i];
    }
  }

  if (tj3SetScalingFactor(tj, chosen) != 0)
    return E_FAIL;

  // 2. Calculate Cropping in SCALED coordinates (TurboJPEG space)
  int tjScdX = TJSCALED(rect.x, chosen);
  int tjScdY = TJSCALED(rect.y, chosen);
  int tjScdW = TJSCALED(rect.w, chosen);
  int tjScdH = TJSCALED(rect.h, chosen);

  // Bounds check
  int fullScaledW = TJSCALED(width, chosen);
  int fullScaledH = TJSCALED(height, chosen);
  if (tjScdX + tjScdW > fullScaledW)
    tjScdW = fullScaledW - tjScdX;
  if (tjScdY + tjScdH > fullScaledH)
    tjScdH = fullScaledH - tjScdY;

  if (tjScdW <= 0 || tjScdH <= 0 || tjScdX < 0 || tjScdY < 0)
    return E_FAIL;

  // 3. Set Cropping Region
  tjregion cropRegion = {tjScdX, tjScdY, tjScdW, tjScdH};
  if (tj3SetCroppingRegion(tj, cropRegion) != 0)
    return E_FAIL;

  // 4. Determine Input vs Output Size
  // 4. Determine Input vs Output Size

  // [Fix] Calculate Content Size based on ACTUAL decoded data (clipped)
  // If we use rect.w/h directly, we might define a 32x32 target for a 512x512
  // request even if we only have 20x20 pixels of data available (clipped edge).
  // This causes the resizer to stretch 20px -> 32px.
  // We must scale relative to the TurboJPEG output.

  float tjScale = (float)chosen.num / chosen.denom;
  float relativeScale = scale / tjScale;

  int contentW = (int)(tjScdW * relativeScale + 0.5f);
  int contentH = (int)(tjScdH * relativeScale + 0.5f);

  if (contentW <= 0)
    contentW = 1;
  if (contentH <= 0)
    contentH = 1;

  // Frame Dimensions (Allocation size - can be larger for padding)
  // If explicit target is provided, use it. Otherwise match content.
  int frameW = (explicitTargetW > 0) ? explicitTargetW : contentW;
  int frameH = (explicitTargetH > 0) ? explicitTargetH : contentH;

  // Ensure we don't allocate smaller than content (clipping is okay? No,
  // usually expands) Actually if frameW < contentW, we might clip content. But
  // usually we use this for padding.

  // Check if we need software downscaling
  // Note: If relativeScale < 1.0, we are downscaling further from the TJ output
  bool needResize =
      (tjScdW > (int)(contentW * 1.2f)) || (tjScdH > (int)(contentH * 1.2f));

  // Allocate Pixel Buffer
  uint8_t *pDecodeBuf = nullptr;
  int decodeStride = 0;

  if (needResize) {
    // [Intermediate Decode]
    // We decode to a temporary buffer (potentially large)
    decodeStride = tjScdW * 4;
    size_t decodeSize = (size_t)decodeStride * tjScdH;

    if (arena) {
      pDecodeBuf = (uint8_t *)arena->Allocate(decodeSize, 64);
    }
    if (!pDecodeBuf) {
      pDecodeBuf = (uint8_t *)_aligned_malloc(decodeSize, 64);
    }
    if (!pDecodeBuf)
      return E_OUTOFMEMORY;

    // Decompress to Temp
    if (tj3Decompress8(tj, buf, bufSize, pDecodeBuf, decodeStride, TJPF_BGRX) !=
        0) {
      if (!arena)
        _aligned_free(pDecodeBuf);
      return E_FAIL;
    }

    // [Final Output]
    outFrame->width = frameW;
    outFrame->height = frameH;
    outFrame->stride = CalculateAlignedStride(frameW, 4);
    outFrame->format = PixelFormat::BGRA8888;
    outFrame->formatDetails = L"JPEG Region (Resized+Pad)";

    size_t finalSize = outFrame->GetBufferSize();

    if (tileManager && finalSize <= TILE_SLAB_SIZE) {
      outFrame->pixels = (uint8_t *)tileManager->Allocate();
      if (outFrame->pixels) {
        outFrame->memoryDeleter.ctx = tileManager;
        outFrame->memoryDeleter.pfn = [](uint8_t *p, void *ctx) {
          static_cast<QuickView::TileMemoryManager *>(ctx)->Free(p);
        };
      }
    }
    if (!outFrame->pixels) {
      outFrame->pixels = (uint8_t *)_aligned_malloc(finalSize, 64);
      outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
    }

    if (!outFrame->pixels) {
      if (!arena)
        _aligned_free(pDecodeBuf);
      return E_OUTOFMEMORY;
    }

    // Default Init (for padding)
    // If content < frame, we must zero out the whole buffer or just the
    // padding? Safest: Zero entire buffer if padding needed.
    if (contentH < frameH || contentW < frameW) {
      memset(outFrame->pixels, 0, finalSize);
    }

    // Software Resize
    // We resize into the top-left 'contentW x contentH' of the buffer.
    ImageLoaderSimd::ResizeBilinear(pDecodeBuf, tjScdW, tjScdH, 0 /*stride*/,
                                    outFrame->pixels, contentW, contentH,
                                    outFrame->stride);

    // Free temp
    if (!arena)
      _aligned_free(pDecodeBuf);

  } else {
    // [Direct Decode] - No resize needed (or close enough)
    // We decode directly into the final buffer.

    outFrame->width = frameW;
    outFrame->height = frameH;
    outFrame->stride = CalculateAlignedStride(frameW, 4);
    outFrame->format = PixelFormat::BGRA8888;
    outFrame->formatDetails = L"JPEG Region";

    size_t totalSize = outFrame->GetBufferSize();

    if (tileManager && totalSize <= TILE_SLAB_SIZE) {
      outFrame->pixels = (uint8_t *)tileManager->Allocate();
      if (outFrame->pixels) {
        outFrame->memoryDeleter.ctx = tileManager;
        outFrame->memoryDeleter.pfn = [](uint8_t *p, void *ctx) {
          static_cast<QuickView::TileMemoryManager *>(ctx)->Free(p);
        };
      }
    }

    if (!outFrame->pixels) {
      if (arena) {
        outFrame->pixels = (uint8_t *)arena->Allocate(totalSize, 64);
        outFrame->memoryDeleter.Clear(); // Arena managed
      } else {
        outFrame->pixels = (uint8_t *)_aligned_malloc(totalSize, 64);
        outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
      }
    }

    if (!outFrame->pixels)
      return E_OUTOFMEMORY;

    // If padding required, zero init first (or memset the gap later)
    // Since TurboJPEG writes row by row, pre-zeroing is safest/easiest.
    if (frameH > tjScdH || frameW > tjScdW) {
      memset(outFrame->pixels, 0, totalSize);
    }

    // Decompress (writes only tjScdW x tjScdH)
    // Stride handles the width.
    if (tj3Decompress8(tj, buf, bufSize, outFrame->pixels, outFrame->stride,
                       TJPF_BGRX) != 0) {
      return E_FAIL;
    }
  }

  outFrame->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
  outFrame->colorInfo.transfer = QuickView::TransferFunction::SRGB;
  outFrame->colorInfo.nominalBitDepth = 8;
  uint8_t *iccBuf = nullptr;
  size_t iccSize = 0;
  if (tj3GetICCProfile(tj, &iccBuf, &iccSize) == 0 && iccSize > 0) {
    outFrame->iccProfile.assign(iccBuf, iccBuf + iccSize);
    outFrame->colorInfo.hasEmbeddedIcc = true;
    tj3Free(iccBuf);
  }

  return S_OK;
}

// [Safety] SEH Helper to isolate C++ Unwinding from __try/__except (Fix C2712)
// This function must NOT have any local C++ objects with destructors.
static HRESULT SafeLoadJpegRegion(const uint8_t *data, size_t size,
                                  QuickView::RegionRect rect, float scale,
                                  QuickView::RawImageFrame *out,
                                  QuickView::TileMemoryManager *tileManager,
                                  QuantumArena *arena, int explicitTargetW = 0,
                                  int explicitTargetH = 0) {
  __try {
    return LoadJpegRegion_V3(data, size, rect, scale, out, tileManager, arena,
                             explicitTargetW, explicitTargetH);
  } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    QV_LOG("Loader_SEH", TraceLoggingString("ReadFile Fault", "Action"));
    return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
  }
}

// [Optimization] FileMappingCache REMOVED - using MappedFile locally or
// pass-through

// [Infinity Engine] Zero-Copy Tile Loader Implementation
// [Infinity Engine] Zero-Copy Tile Loader Implementation
// ----------------------------------------------------------------------------
// Internal Implementation (Contains C++ Destructors, so NO SEH here!)
// ----------------------------------------------------------------------------
// [Infinity Engine] Zero-Copy Tile Loader Implementation
// ----------------------------------------------------------------------------
// SEH Wrapper (No Destructors Allowed Here)
// ----------------------------------------------------------------------------
HRESULT
CImageLoader::LoadTileFromMemory(const uint8_t *sourceData, size_t sourceSize,
                                 QuickView::RegionRect region, float scale,
                                 QuickView::RawImageFrame *outFrame,
                                 QuickView::TileMemoryManager *tileManager,
                                 int targetWidth, int targetHeight) {
  if (!sourceData || !outFrame)
    return E_INVALIDARG;

  // [Safety] Wrap everything in __try/__except to catch MMF read faults
  __try {
    // [Fix] Unified Logic: Use V3 Loader which supports:
    // 1. Software Downscaling (fixing Jigsaw puzzle 1/16 vs 1/8 issue)
    // 2. Proper Padding (fixing Edge Smearing)
    // 3. Tile Slab Allocation
    return LoadJpegRegion_V3(sourceData, sourceSize, region, scale, outFrame,
                             tileManager, nullptr /*arena*/, targetWidth,
                             targetHeight);
  } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    QV_LOG("Loader_SEH", TraceLoggingString("TileDecode ReadFault", "Action"));
    return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
  }
}

// ============================================================================
// [P15] Format-Agnostic Full Decode from Memory
// ============================================================================
// Decodes entire image from memory to BGRA pixels (heap-allocated).
// Used by HeavyLanePool::FullDecodeAndCacheLOD for non-JPEG formats.
HRESULT CImageLoader::FullDecodeFromMemory(const uint8_t *data, size_t size,
                                           QuickView::RawImageFrame *outFrame,
                                           CancelPredicate checkCancel) {
  if (!data || size < 4 || !outFrame)
    return E_INVALIDARG;

  std::wstring fmt = DetectFormatFromContent(data, size);
  if (!IsUnifiedBufferCodec(fmt)) {
    QV_LOG("Loader_Decode", TraceLoggingString("UnsupportedFormat", "Action"));
    return E_NOTIMPL;
  }

  DecodeContext ctx;
  ctx.allocator.pfn = [](void *, size_t s) -> uint8_t * {
    return static_cast<uint8_t *>(_aligned_malloc(s, 64));
  };
  ctx.freeFunc.pfn = [](void *, uint8_t *p) { _aligned_free(p); };
  ctx.checkCancel = checkCancel;

  DecodeResult result;
  HRESULT hr = LoadBufferUnified(data, size, fmt, ctx, result);
  if (FAILED(hr) || !result.pixels) {
    if (FAILED(hr))
      return hr;
    return E_FAIL;
  }

  MoveDecodeResultToFrame(result, outFrame, nullptr);
  return S_OK;
}

// ============================================================================
// [Direct-to-MMF] Zero-Heap Full Decode into External Buffer
// ============================================================================
// Decodes entire image from memory, writing output pixels DIRECTLY into
// the caller-provided buffer (typically a MMF view). This eliminates all
// heap allocations for the pixel data — the OS VMM handles page faults
// and disk-backed paging, so even 4.8GB outputs work on 8GB RAM machines.
//
// Supported formats: JXL, PNG. Others fall back to FullDecodeFromMemory +
// memcpy. Returns: S_OK on success, dimensions written to outW/outH/outStride.
HRESULT CImageLoader::FullDecodeToMMF(
    const uint8_t *data, size_t size, uint8_t *mmfBuf, size_t mmfBufSize,
    int *outW, int *outH, int *outStride,
    [[maybe_unused]] QuickView::SimpleCallback dcReadyCallback,
    CancelPredicate checkCancel,
    QuickView::PixelColorMetadata *outColorMeta) {
  if (outColorMeta)
    outColorMeta->Clear();
  if (!data || size < 4 || !mmfBuf || !outW || !outH || !outStride)
    return E_INVALIDARG;

  std::wstring fmt = DetectFormatFromContent(data, size);

  // ---------------------------------------------------------------
  // JXL: libjxl natively supports external output buffer via
  // JxlDecoderSetImageOutBuffer — zero-copy into MMF view.
  // [Progressive DC] When libjxl reaches the DC (1:8) stage, we flush
  // the upsampled DC data into the MMF and call dcReadyCallback so
  // tiles can start immediately from the blurry preview.
  // ---------------------------------------------------------------
  if (fmt == L"JXL") {
    JxlDecoder *dec = JxlDecoderCreate(NULL);
    if (!dec)
      return E_OUTOFMEMORY;

    // [Fix] Create a DEDICATED runner for this decode session.
    // The global GetJxlRunner() is shared with metadata reads (LoadMetadata),
    // LoadJXL, and other consumers across threads. JxlThreadParallelRunner
    // is NOT thread-safe for concurrent use — corrupts internal state and
    // causes JXL_DEC_ERROR on subsequent decodes.
    size_t runnerThreads = std::thread::hardware_concurrency();
    if (runnerThreads == 0)
      runnerThreads = 4;

    // [Optimization] Cap warmup/direct threads
    if (runnerThreads > 16)
      runnerThreads = 16;

    void *runner = JxlThreadParallelRunnerCreate(NULL, runnerThreads);
    if (!runner) {
      JxlDecoderDestroy(dec);
      return E_OUTOFMEMORY;
    }
    JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, runner);

    // Subscribe to COLOR_ENCODING + FRAME_PROGRESSION to preserve color profile
    int events = JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING |
                 JXL_DEC_FULL_IMAGE | JXL_DEC_FRAME_PROGRESSION;
    if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec, events)) {
      JxlDecoderDestroy(dec);
      JxlThreadParallelRunnerDestroy(runner);
      return E_FAIL;
    }
    // Request DC-level progressive detail
    JxlDecoderSetProgressiveDetail(dec, JxlProgressiveDetail::kDC);

    JxlDecoderSetInput(dec, data, size);
    JxlDecoderCloseInput(dec);

    JxlBasicInfo info = {};
    JxlPixelFormat pixFmt = {4, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0};
    bool bufferSet = false;
    HRESULT hr = E_FAIL;

    for (;;) {
      if (checkCancel && checkCancel()) {
        hr = E_ABORT;
        break;
      }

      JxlDecoderStatus st = JxlDecoderProcessInput(dec);
      if (st == JXL_DEC_ERROR)
        break;
#ifdef JXL_DEC_UNSUPPORTED
      if (st == JXL_DEC_UNSUPPORTED) {
        QV_LOG("MMF_Decode", TraceLoggingString("JXL Unsupported Feature", "Action"));
        hr = E_NOTIMPL;
        break;
      }
#endif
      if (st == JXL_DEC_SUCCESS) {
        hr = S_OK;
        break;
      }

      if (st == JXL_DEC_BASIC_INFO) {
        if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec, &info))
          break;
      } else if (st == JXL_DEC_COLOR_ENCODING) {
        ExtractJxlOutputColorMetadata(dec, info, outColorMeta, nullptr);
      } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
        size_t needed = 0;
        if (JXL_DEC_SUCCESS !=
            JxlDecoderImageOutBufferSize(dec, &pixFmt, &needed))
          break;

        if (needed > mmfBufSize) {
          QV_LOG("MMF_Decode", TraceLoggingString("JXL OOM", "Action"),
                 TraceLoggingUInt64(needed / (1024 * 1024), "NeededMB"),
                 TraceLoggingUInt64(mmfBufSize / (1024 * 1024), "MmfMB"));
          JxlDecoderDestroy(dec);
          JxlThreadParallelRunnerDestroy(runner);
          return E_OUTOFMEMORY;
        }

        // Direct-to-MMF: libjxl writes directly into the MMF view!
        if (JXL_DEC_SUCCESS !=
            JxlDecoderSetImageOutBuffer(dec, &pixFmt, mmfBuf, needed)) {
          JxlDecoderDestroy(dec);
          JxlThreadParallelRunnerDestroy(runner);
          return E_FAIL;
        }
        bufferSet = true;
      } else if (st == JXL_DEC_FRAME_PROGRESSION) {
        size_t ratio = JxlDecoderGetIntendedDownsamplingRatio(dec);

        QV_LOG("MMF_Decode",
               TraceLoggingString("JXL FrameProgression", "Action"),
               TraceLoggingUInt64(ratio, "Ratio"),
               TraceLoggingUInt32(info.xsize, "Width"),
               TraceLoggingUInt32(info.ysize, "Height"));
        // Continue decode loop for full quality
      } else if (st == JXL_DEC_FULL_IMAGE) {
        hr = S_OK;
        break;
      }
    }

    JxlDecoderDestroy(dec);
    JxlThreadParallelRunnerDestroy(runner);

    if (FAILED(hr) || !bufferSet) {
      QV_LOG("MMF_Decode", TraceLoggingString("JXL Failed", "Action"));
      return FAILED(hr) ? hr : E_FAIL;
    }

    // Final RGBA -> BGRA swizzle for the full-quality image.
    // Respect libjxl 0.12.0 alpha_premultiplied flag: if bitstream already premultiplied alpha,
    // skip premultiplication to avoid double-premultiplied dark transparent edges.
    const size_t totalPixels = static_cast<size_t>(info.xsize) * static_cast<size_t>(info.ysize);
    if (info.alpha_bits > 0 && !info.alpha_premultiplied) {
      ImageLoaderSimd::SwizzleRGBAToBGRA(mmfBuf, totalPixels);
    } else {
      ImageLoaderSimd::SwizzleRGBAToBGRAOnly(mmfBuf, totalPixels);
    }

    *outW = (int)info.xsize;
    *outH = (int)info.ysize;
    *outStride = (int)(info.xsize * 4);

    QV_LOG("MMF_Decode", TraceLoggingString("JXL DirectToMMF OK", "Action"),
           TraceLoggingUInt32(info.xsize, "Width"),
           TraceLoggingUInt32(info.ysize, "Height"));
    return S_OK;
  }

  // ---------------------------------------------------------------
  // PNG: Wuffs AllocatorFunc redirect to MMF view
  // ---------------------------------------------------------------
  if (fmt == L"PNG") {
    uint32_t w = 0, h = 0;
    bool allocOK = true;

    struct MmfContext {
      size_t sz;
      bool *ok;
      uint8_t *buf;
    } mctx = {mmfBufSize, &allocOK, mmfBuf};
    QuickView::AllocatorCallback allocator;
    allocator.ctx = &mctx;
    allocator.pfn = [](void *context, size_t sz) -> uint8_t * {
      auto *p = static_cast<MmfContext *>(context);
      if (sz > p->sz) {
        *(p->ok) = false;
        return nullptr;
      }
      return p->buf;
    };

    WuffsLoader::WuffsImageInfo pngInfo;
    if (!WuffsLoader::DecodePNG(data, size, &w, &h, allocator, checkCancel,
                                &pngInfo, true) ||
        !allocOK) {
      QV_LOG("MMF_Decode", TraceLoggingString("PNG Failed", "Action"));
      return E_FAIL;
    }

    if (outColorMeta) {
      ImageMetadata tmpMeta;
      if (!pngInfo.iccProfile.empty()) {
        tmpMeta.iccProfileData.assign(pngInfo.iccProfile.begin(),
                                      pngInfo.iccProfile.end());
        tmpMeta.HasEmbeddedColorProfile = true;
        tmpMeta.colorInfo.hasEmbeddedIcc = true;
        tmpMeta.ColorSpace = CImageLoader::ParseICCProfileName(
            tmpMeta.iccProfileData.data(), tmpMeta.iccProfileData.size());
      }
      PopulateHdrInfoFromPngInfo(pngInfo, &tmpMeta);
      outColorMeta->iccProfile.assign(tmpMeta.iccProfileData.begin(),
                                      tmpMeta.iccProfileData.end());
      outColorMeta->colorInfo = tmpMeta.colorInfo;
      outColorMeta->colorInfo.nominalBitDepth = 8; // Direct-to-MMF always decodes 8-bit BGRA
      outColorMeta->hdrMetadata = tmpMeta.hdrMetadata;
      outColorMeta->exifOrientation = 1;
    }

    *outW = (int)w;
    *outH = (int)h;
    *outStride = (int)((size_t)w * 4);

    QV_LOG("MMF_Decode", TraceLoggingString("PNG DirectToMMF OK", "Action"),
           TraceLoggingUInt32(w, "Width"), TraceLoggingUInt32(h, "Height"));
    return S_OK;
  }

  // ---------------------------------------------------------------
  // TIFF: MiniTiff direct decode into MMF view (zero intermediate alloc)
  // ---------------------------------------------------------------
  if (fmt == L"TIFF") {
    QuickView::Codec::DecodeResult tiffResult;
    HRESULT hrTiff = QuickView::MiniTiff::LoadDirectToBuffer(
        data, size, mmfBuf, mmfBufSize, 0, checkCancel, tiffResult);
    if (SUCCEEDED(hrTiff) && tiffResult.success) {
      if (outColorMeta) {
        outColorMeta->iccProfile.assign(tiffResult.metadata.iccProfileData.begin(),
                                        tiffResult.metadata.iccProfileData.end());
        outColorMeta->colorInfo = tiffResult.metadata.colorInfo;
        outColorMeta->colorInfo.nominalBitDepth = 8; // Direct-to-MMF stores 8-bit BGRA
        if (!outColorMeta->iccProfile.empty()) {
          outColorMeta->colorInfo.hasEmbeddedIcc = true;
        }
        outColorMeta->hdrMetadata = tiffResult.metadata.hdrMetadata;
        outColorMeta->exifOrientation =
            (tiffResult.metadata.ExifOrientation >= 1 &&
             tiffResult.metadata.ExifOrientation <= 8)
                ? tiffResult.metadata.ExifOrientation
                : 1;
      }

      *outW = tiffResult.width;
      *outH = tiffResult.height;
      *outStride = tiffResult.stride;

      QV_LOG("MMF_Decode", TraceLoggingString("TIFF DirectToMMF OK", "Action"),
             TraceLoggingInt32(tiffResult.width, "Width"),
             TraceLoggingInt32(tiffResult.height, "Height"));
      return S_OK;
    }
    if (hrTiff == E_ABORT || hrTiff == E_OUTOFMEMORY) {
      return hrTiff;
    }
  }

  // ---------------------------------------------------------------
  // Fallback: Decode to heap, memcpy into MMF view
  // Works for AVIF, HEIC, TIFF, and any other format.
  // ---------------------------------------------------------------
  QuickView::RawImageFrame heapFrame;
  HRESULT hr = FullDecodeFromMemory(data, size, &heapFrame, checkCancel);
  if (FAILED(hr) || !heapFrame.IsValid())
    return FAILED(hr) ? hr : E_FAIL;

  // MasterBackingStore expects 4-bpp BGRA8888 / BGRX8888 buffers.
  if (heapFrame.format != QuickView::PixelFormat::BGRA8888 &&
      heapFrame.format != QuickView::PixelFormat::BGRX8888) {
    return E_NOTIMPL;
  }

  const size_t needed = static_cast<size_t>(heapFrame.stride) *
                        static_cast<size_t>(heapFrame.height);
  const size_t packedRowBytes = static_cast<size_t>(heapFrame.width) * 4u;
  const size_t packedTotalBytes =
      packedRowBytes * static_cast<size_t>(heapFrame.height);

  int committedStride = heapFrame.stride;
  if (needed <= mmfBufSize) {
    memcpy(mmfBuf, heapFrame.pixels, needed);
  } else if (packedTotalBytes <= mmfBufSize) {
    for (int y = 0; y < heapFrame.height; ++y) {
      memcpy(mmfBuf + static_cast<size_t>(y) * packedRowBytes,
             heapFrame.pixels + static_cast<size_t>(y) * heapFrame.stride,
             packedRowBytes);
    }
    committedStride = static_cast<int>(packedRowBytes);
  } else {
    QV_LOG("MMF_Decode", TraceLoggingString("Fallback OOM", "Action"),
           TraceLoggingUInt64(needed / (1024 * 1024), "NeededMB"),
           TraceLoggingUInt64(mmfBufSize / (1024 * 1024), "MmfMB"));
    return E_OUTOFMEMORY;
  }

  if (outColorMeta) {
    *outColorMeta = QuickView::ExtractColorMetadata(heapFrame);
  }

  *outW = heapFrame.width;
  *outH = heapFrame.height;
  *outStride = committedStride;

  QV_LOG("MMF_Decode", TraceLoggingString("FallbackCopy OK", "Action"),
         TraceLoggingInt32(heapFrame.width, "Width"),
         TraceLoggingInt32(heapFrame.height, "Height"));
  return S_OK;
}

namespace {
struct RegionScalePlan {
  int cropX = 0;
  int cropY = 0;
  int cropW = 0;
  int cropH = 0;
  int contentW = 0;
  int contentH = 0;
  int frameW = 0;
  int frameH = 0;
};

static bool BuildRegionScalePlan(QuickView::RegionRect srcRect, int imageW,
                                 int imageH, float scale, int explicitTargetW,
                                 int explicitTargetH, RegionScalePlan *out) {
  if (!out || imageW <= 0 || imageH <= 0)
    return false;

  if (!(scale > 0.0f))
    scale = 1.0f;

  if (srcRect.x < 0) {
    srcRect.w += srcRect.x;
    srcRect.x = 0;
  }
  if (srcRect.y < 0) {
    srcRect.h += srcRect.y;
    srcRect.y = 0;
  }
  if (srcRect.x > imageW)
    srcRect.x = imageW;
  if (srcRect.y > imageH)
    srcRect.y = imageH;
  if (srcRect.x + srcRect.w > imageW)
    srcRect.w = imageW - srcRect.x;
  if (srcRect.y + srcRect.h > imageH)
    srcRect.h = imageH - srcRect.y;
  if (srcRect.w <= 0 || srcRect.h <= 0)
    return false;

  const int contentW = (std::max)(1, (int)(srcRect.w * scale + 0.5f));
  const int contentH = (std::max)(1, (int)(srcRect.h * scale + 0.5f));
  const int frameW = (explicitTargetW > 0) ? explicitTargetW : contentW;
  const int frameH = (explicitTargetH > 0) ? explicitTargetH : contentH;

  out->cropX = srcRect.x;
  out->cropY = srcRect.y;
  out->cropW = srcRect.w;
  out->cropH = srcRect.h;
  out->contentW = contentW;
  out->contentH = contentH;
  out->frameW = frameW;
  out->frameH = frameH;
  return true;
}
} // namespace

HRESULT CImageLoader::LoadRegionToFrame(
    LPCWSTR filePath, QuickView::RegionRect srcRect, float scale,
    QuickView::RawImageFrame *outFrame,
    QuickView::TileMemoryManager *tileManager, class QuantumArena *arena,
    std::wstring *pLoaderName, CImageLoader::CancelPredicate checkCancel,
    int targetWidth, int targetHeight) {
  if (!filePath || !outFrame)
    return E_INVALIDARG;

  // Detect format to choose the best strategy
  std::wstring format = DetectFormatFromContent(filePath);

  // --- Strategy 1: TurboJPEG Region Decoding (The most optimized path) ---
  if (format == L"JPEG") {
    if (pLoaderName)
      *pLoaderName = L"TurboJPEG Region";

    QuickView::MappedFile mapping(
        filePath); // [Opt] Local map (OS handles caching)
    if (!mapping.IsValid())
      return E_FAIL;

    if (checkCancel && checkCancel())
      return E_ABORT;
    return SafeLoadJpegRegion(mapping.data(), mapping.size(), srcRect, scale,
                              outFrame, tileManager, arena, targetWidth,
                              targetHeight);
  }

  // --- Strategy 1b: WebP Native Region Decoding ---
  if (format == L"WebP") {
    if (pLoaderName)
      *pLoaderName = L"WebP Native Region";
    return LoadWebPRegionToFrame(filePath, srcRect, scale, outFrame,
                                 tileManager, arena, checkCancel, targetWidth,
                                 targetHeight);
  }

  // --- Strategy 1c: MiniTIFF Region Decoding ---
  if (format == L"TIFF") {
    int origWidth = 0, origHeight = 0;
    if (SUCCEEDED(GetImageSize(filePath, (UINT*)&origWidth, (UINT*)&origHeight))) {
      RegionScalePlan plan{};
      if (BuildRegionScalePlan(srcRect, origWidth, origHeight, scale, targetWidth, targetHeight, &plan)) {
        QuickView::MappedFile mapping(filePath);
        if (mapping.IsValid()) {
          outFrame->width = plan.frameW;
          outFrame->height = plan.frameH;
          outFrame->stride = CalculateAlignedStride(plan.frameW, 4);
          outFrame->format = PixelFormat::BGRA8888;
          size_t totalSize = outFrame->GetBufferSize();
          if (tileManager && totalSize <= TILE_SLAB_SIZE) {
            outFrame->pixels = (uint8_t *)tileManager->Allocate();
            if (outFrame->pixels) {
              outFrame->memoryDeleter.ctx = tileManager;
              outFrame->memoryDeleter.pfn = [](uint8_t *p, void *ctx) {
                static_cast<QuickView::TileMemoryManager *>(ctx)->Free(p);
              };
            }
          }
          if (!outFrame->pixels) {
            outFrame->pixels = (uint8_t *)_aligned_malloc(totalSize, 64);
            outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
          }
          if (!outFrame->pixels) {
            return E_OUTOFMEMORY;
          }
          if (plan.contentH < plan.frameH || plan.contentW < plan.frameW) {
            memset(outFrame->pixels, 0, totalSize);
          }

          QuickView::Codec::DecodeContext tiffCtx;
          tiffCtx.allocator.ctx = nullptr;
          tiffCtx.allocator.pfn = [](void*, size_t s) -> uint8_t* {
            return static_cast<uint8_t*>(_aligned_malloc(s, 64));
          };
          tiffCtx.checkCancel = checkCancel;

          QuickView::Codec::DecodeResult roiResult;
          HRESULT hrRegion = QuickView::MiniTiff::LoadRegion(
              mapping.data(), mapping.size(), tiffCtx, roiResult,
              plan.cropX, plan.cropY, plan.cropW, plan.cropH
          );

          if (SUCCEEDED(hrRegion)) {
            ImageLoaderSimd::ResizeBilinear(
                roiResult.pixels, plan.cropW, plan.cropH, roiResult.stride,
                outFrame->pixels, plan.contentW, plan.contentH, outFrame->stride
            );
            if (roiResult.pixels) {
              _aligned_free(roiResult.pixels);
            }
            outFrame->iccProfile.assign(
                roiResult.metadata.iccProfileData.begin(),
                roiResult.metadata.iccProfileData.end());
            outFrame->colorInfo = roiResult.metadata.colorInfo;
            if (!outFrame->iccProfile.empty()) {
              outFrame->colorInfo.hasEmbeddedIcc = true;
            }
            outFrame->hdrMetadata = roiResult.metadata.hdrMetadata;
            if (pLoaderName) {
              *pLoaderName = L"MiniTIFF Region";
            }
            return S_OK;
          } else {
            outFrame->Release();
            if (hrRegion == E_NOTIMPL) {
              return LoadRegionGeneric_StrategyB(filePath, srcRect, scale, outFrame,
                                                 tileManager, arena, checkCancel,
                                                 targetWidth, targetHeight);
            }
            return hrRegion;
          }
        }
      }
    }
  }

  // --- Strategy 2: Strategy B (Load Full & Crop/Resize) ---
  // For formats without native region decoding support (PNG, etc.)
  if (format == L"PNG") {
    if (pLoaderName)
      *pLoaderName = format + L" Strategy-B";
    return LoadRegionGeneric_StrategyB(filePath, srcRect, scale, outFrame,
                                       tileManager, arena, checkCancel,
                                       targetWidth, targetHeight);
  }

  // --- [P15] JXL: Callback-based Region Decode (Avoids massive allocation) ---
  if (format == L"JXL") {
    if (pLoaderName)
      *pLoaderName = L"JXL Region Callback";
    return LoadJxlRegionToFrame(filePath, srcRect, scale, outFrame, tileManager,
                                arena, checkCancel, targetWidth, targetHeight);
  }

  // --- Generic QVX Tile-Region Plugin Decode ---
  // Works for any installed decoder advertising QVX_DECODER_CAP_TILE_REGION (HEIF grid, JP2, PSD, etc.).
  // Single-frame images return QVX_E_NOTIMPL so Titan falls back cleanly to MasterBackingStore.
  {
    auto& pluginHost = QuickView::PluginHost::Instance();
    if (pluginHost.HasAnyDecoderPlugins()) {
      uint32_t decCaps = 0;
      std::string pluginId = pluginHost.FindDecoderPluginForPath(
          filePath, QVX_DECODER_PRIORITY_OVERRIDE, &decCaps);
      if (pluginId.empty()) {
        pluginId = pluginHost.FindDecoderPluginForPath(
            filePath, QVX_DECODER_PRIORITY_FALLBACK, &decCaps);
      }
      if (!pluginId.empty() && (decCaps & QVX_DECODER_CAP_TILE_REGION) != 0) {
        UINT origW = 0, origH = 0;
        if (SUCCEEDED(GetImageSize(filePath, &origW, &origH)) && origW > 0 && origH > 0) {
          RegionScalePlan plan{};
          if (BuildRegionScalePlan(srcRect, static_cast<int>(origW), static_cast<int>(origH),
                                   scale, targetWidth, targetHeight, &plan)) {
            const float normRect[4] = {
                static_cast<float>(plan.cropX) / static_cast<float>(origW),
                static_cast<float>(plan.cropY) / static_cast<float>(origH),
                static_cast<float>(plan.cropX + plan.cropW) / static_cast<float>(origW),
                static_cast<float>(plan.cropY + plan.cropH) / static_cast<float>(origH)
            };
            auto qvxCancelFn = [](void* ud) -> bool {
              const auto* pred = static_cast<const CancelPredicate*>(ud);
              return pred && (*pred)();
            };
            QuickView::PluginDecoderResult decRes;
            const int32_t decHr = pluginHost.DecodePluginRegion(
                pluginId, filePath, 0, normRect,
                static_cast<uint32_t>(plan.contentW), static_cast<uint32_t>(plan.contentH),
                checkCancel ? static_cast<QVX_CancelPredicate>(qvxCancelFn) : nullptr,
                checkCancel ? const_cast<CancelPredicate*>(&checkCancel) : nullptr,
                decRes);
            if (decHr == QVX_OK && decRes.pixels && decRes.width > 0 && decRes.height > 0 && decRes.stride > 0) {
              PixelFormat outFmt = PixelFormat::BGRA8888;
              uint32_t bpp = 4u;
              switch (decRes.format) {
                case QVX_PIXFMT_BGRX8888: outFmt = PixelFormat::BGRX8888; bpp = 4u; break;
                case QVX_PIXFMT_RGBA16U:  outFmt = PixelFormat::R16G16B16A16_UNORM; bpp = 8u; break;
                case QVX_PIXFMT_RGBA16F:  outFmt = PixelFormat::R16G16B16A16_FLOAT; bpp = 8u; break;
                case QVX_PIXFMT_RGBA32F:  outFmt = PixelFormat::R32G32B32A32_FLOAT; bpp = 16u; break;
                default:                  outFmt = PixelFormat::BGRA8888; bpp = 4u; break;
              }
              outFrame->width = plan.frameW;
              outFrame->height = plan.frameH;
              outFrame->format = outFmt;
              outFrame->stride = CalculateAlignedStride(plan.frameW, static_cast<int>(bpp));
              const size_t totalSize = outFrame->GetBufferSize();

              const bool canZeroCopy =
                  (!tileManager || totalSize > TILE_SLAB_SIZE) &&
                  plan.contentW == plan.frameW && plan.contentH == plan.frameH &&
                  static_cast<int>(decRes.width) == plan.frameW &&
                  static_cast<int>(decRes.height) == plan.frameH &&
                  decRes.stride >= static_cast<uint32_t>(plan.frameW) * bpp;

              if (canZeroCopy) {
                outFrame->stride = static_cast<int>(decRes.stride);
                outFrame->pixels = decRes.DetachPixels();
                outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
              } else {
                if (tileManager && totalSize <= TILE_SLAB_SIZE) {
                  outFrame->pixels = static_cast<uint8_t*>(tileManager->Allocate());
                  if (outFrame->pixels) {
                    outFrame->memoryDeleter.ctx = tileManager;
                    outFrame->memoryDeleter.pfn = [](uint8_t* p, void* ctx) {
                      static_cast<QuickView::TileMemoryManager*>(ctx)->Free(p);
                    };
                  }
                }
                if (!outFrame->pixels) {
                  outFrame->pixels = static_cast<uint8_t*>(_aligned_malloc(totalSize, 64));
                  outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
                }
                if (!outFrame->pixels) return E_OUTOFMEMORY;
                if (plan.contentW < plan.frameW || plan.contentH < plan.frameH) {
                  std::memset(outFrame->pixels, 0, totalSize);
                }
                const int copyW = (std::min)(static_cast<int>(decRes.width), plan.contentW);
                const int copyH = (std::min)(static_cast<int>(decRes.height), plan.contentH);
                const size_t rowBytes = static_cast<size_t>(copyW) * bpp;
                for (int y = 0; y < copyH; ++y) {
                  std::memcpy(
                      outFrame->pixels + static_cast<size_t>(y) * outFrame->stride,
                      decRes.pixels + static_cast<size_t>(y) * decRes.stride,
                      rowBytes);
                }
              }

              // Propagate full color/HDR metadata consistently with full-frame decode
              auto& ci = outFrame->colorInfo;
              auto& hm = outFrame->hdrMetadata;
              switch (decRes.colorPrimaries) {
                case QVX_PRIMARIES_DISPLAY_P3: ci.primaries = QuickView::ColorPrimaries::DisplayP3; break;
                case QVX_PRIMARIES_REC2020:    ci.primaries = QuickView::ColorPrimaries::Rec2020; break;
                case QVX_PRIMARIES_ADOBE_RGB:  ci.primaries = QuickView::ColorPrimaries::AdobeRGB; break;
                default:                       ci.primaries = QuickView::ColorPrimaries::SRGB; break;
              }
              if (outFmt == PixelFormat::R16G16B16A16_FLOAT && decRes.transferFn == QVX_TRANSFER_LINEAR) {
                ci.transfer = QuickView::TransferFunction::Linear;
                ci.dataSpace = QuickView::PixelDataSpace::SceneLinearScRgb;
                ci.nominalBitDepth = 16;
                hm.isValid = true;
                hm.isHdr = true;
                hm.isSceneLinear = true;
                hm.transfer = QuickView::TransferFunction::Linear;
                hm.primaries = ci.primaries;
              } else if (decRes.transferFn == QVX_TRANSFER_PQ || decRes.transferFn == QVX_TRANSFER_HLG) {
                ci.transfer = (decRes.transferFn == QVX_TRANSFER_PQ)
                    ? QuickView::TransferFunction::PQ : QuickView::TransferFunction::HLG;
                ci.dataSpace = QuickView::PixelDataSpace::EncodedHdr;
                ci.nominalBitDepth = (outFmt == PixelFormat::R16G16B16A16_UNORM)
                    ? 16u : (decRes.nominalBitDepth > 0 ? decRes.nominalBitDepth : 8u);
                hm.isValid = true;
                hm.isHdr = true;
                hm.isSceneLinear = false;
                hm.transfer = ci.transfer;
                hm.primaries = ci.primaries;
              } else {
                ci.transfer = QuickView::TransferFunction::SRGB;
                ci.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
                ci.nominalBitDepth = (outFmt == PixelFormat::R16G16B16A16_UNORM)
                    ? 16u : (decRes.nominalBitDepth > 0 ? decRes.nominalBitDepth : 8u);
              }
              if (decRes.iccData && decRes.iccSize > 0) {
                outFrame->iccProfile.assign(decRes.iccData, decRes.iccData + decRes.iccSize);
                ci.hasEmbeddedIcc = true;
              }
              if (pLoaderName) {
                *pLoaderName = decRes.loaderName.empty()
                    ? L"QVX Tile Region"
                    : QuickView::Utf8ToWide(decRes.loaderName);
              }
              return S_OK;
            }
            if (decHr == QVX_E_ABORT) return E_ABORT;
            if (decHr == QVX_E_PASSWORD) return E_ACCESSDENIED;
          }
        }
      }
    }
  }

  return E_NOTIMPL;
}

HRESULT CImageLoader::LoadRegionGeneric_StrategyB(
    LPCWSTR filePath, QuickView::RegionRect srcRect, float scale,
    QuickView::RawImageFrame *outFrame,
    QuickView::TileMemoryManager *tileManager, QuantumArena *arena,
    CancelPredicate checkCancel, int explicitTargetW, int explicitTargetH) {
  // 1. Load the full image first
  QuickView::RawImageFrame fullFrame;
  HRESULT hr =
      LoadToFrame(filePath, &fullFrame, arena, 0, 0, nullptr, checkCancel);
  if (FAILED(hr))
    return hr;

  if (fullFrame.GetBytesPerPixel() != 4)
    return E_NOTIMPL;

  RegionScalePlan plan{};
  if (!BuildRegionScalePlan(srcRect, fullFrame.width, fullFrame.height, scale,
                            explicitTargetW, explicitTargetH, &plan)) {
    return E_INVALIDARG;
  }

  outFrame->width = plan.frameW;
  outFrame->height = plan.frameH;
  outFrame->stride = CalculateAlignedStride(plan.frameW, 4);
  outFrame->format = fullFrame.format;

  size_t totalSize = outFrame->GetBufferSize();
  if (tileManager && totalSize <= TILE_SLAB_SIZE) {
    outFrame->pixels = (uint8_t *)tileManager->Allocate();
    if (outFrame->pixels) {
      outFrame->memoryDeleter.ctx = tileManager;
      outFrame->memoryDeleter.pfn = [](uint8_t *p, void *ctx) {
        static_cast<QuickView::TileMemoryManager *>(ctx)->Free(p);
      };
    }
  }

  if (!outFrame->pixels) {
    outFrame->pixels = (uint8_t *)_aligned_malloc(totalSize, 64);
    outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
  }

  if (!outFrame->pixels)
    return E_OUTOFMEMORY;

  // Zero-fill padding if needed
  if (plan.contentH < plan.frameH || plan.contentW < plan.frameW) {
    memset(outFrame->pixels, 0, totalSize);
  }

  // Resize/Crop from Full Image to Out Frame
  ImageLoaderSimd::ResizeBilinear(
      fullFrame.pixels + (size_t)plan.cropY * fullFrame.stride +
          (size_t)plan.cropX * 4,
      plan.cropW, plan.cropH, (int)fullFrame.stride, outFrame->pixels,
      plan.contentW, plan.contentH, outFrame->stride);

  outFrame->iccProfile = std::move(fullFrame.iccProfile);
  outFrame->colorInfo = fullFrame.colorInfo;
  if (!outFrame->iccProfile.empty()) {
    outFrame->colorInfo.hasEmbeddedIcc = true;
  }
  outFrame->hdrMetadata = fullFrame.hdrMetadata;

  return S_OK;
}

HRESULT CImageLoader::LoadWebPRegionToFrame(
    LPCWSTR filePath, QuickView::RegionRect srcRect, float scale,
    QuickView::RawImageFrame *outFrame,
    QuickView::TileMemoryManager *tileManager, QuantumArena *arena,
    CancelPredicate checkCancel, int explicitTargetW, int explicitTargetH,
    const uint8_t *mappedData, size_t mappedSize) {
  // [WebP Native Region] Reuse caller-provided MMF view when available.
  const uint8_t *srcData = mappedData;
  size_t srcSize = mappedSize;
  std::unique_ptr<QuickView::MappedFile> mappingOwner;
  if (!srcData || srcSize == 0) {
    mappingOwner = std::make_unique<QuickView::MappedFile>(filePath);
    if (!mappingOwner->IsValid())
      return E_FAIL;
    srcData = mappingOwner->data();
    srcSize = mappingOwner->size();
  }

  if (checkCancel && checkCancel())
    return E_ABORT;

  WebPDecoderConfig config;
  if (!WebPInitDecoderConfig(&config))
    return E_FAIL;

  // RAII for decoder output buffer
  struct ConfigGuard {
    WebPDecBuffer *b;
    ~ConfigGuard() { WebPFreeDecBuffer(b); }
  } cGuard{&config.output};

  if (WebPGetFeatures(srcData, srcSize, &config.input) != VP8_STATUS_OK)
    return E_FAIL;

  RegionScalePlan plan{};
  if (!BuildRegionScalePlan(srcRect, config.input.width, config.input.height,
                            scale, explicitTargetW, explicitTargetH, &plan)) {
    return E_FAIL;
  }

  // 1. Cropping
  config.options.use_cropping = 1;
  config.options.crop_left = plan.cropX;
  config.options.crop_top = plan.cropY;
  config.options.crop_width = plan.cropW;
  config.options.crop_height = plan.cropH;

  // 2. Scaling
  if (plan.contentW != plan.cropW || plan.contentH != plan.cropH) {
    config.options.use_scaling = 1;
    config.options.scaled_width = plan.contentW;
    config.options.scaled_height = plan.contentH;
  }

  outFrame->width = plan.frameW;
  outFrame->height = plan.frameH;
  outFrame->stride = CalculateAlignedStride(plan.frameW, 4);
  outFrame->format = PixelFormat::BGRA8888;
  outFrame->formatDetails = L"WebP Region";

  size_t totalSize = outFrame->GetBufferSize();

  if (tileManager && totalSize <= TILE_SLAB_SIZE) {
    outFrame->pixels = (uint8_t *)tileManager->Allocate();
    if (outFrame->pixels) {
      outFrame->memoryDeleter.ctx = tileManager;
      outFrame->memoryDeleter.pfn = [](uint8_t *p, void *ctx) {
        static_cast<QuickView::TileMemoryManager *>(ctx)->Free(p);
      };
    }
  }

  if (!outFrame->pixels) {
    if (arena) {
      outFrame->pixels = (uint8_t *)arena->Allocate(totalSize, 64);
      outFrame->memoryDeleter.Clear();
    } else {
      outFrame->pixels = (uint8_t *)_aligned_malloc(totalSize, 64);
      outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
    }
  }

  if (!outFrame->pixels)
    return E_OUTOFMEMORY;

  // Padding
  if (plan.contentH < plan.frameH || plan.contentW < plan.frameW) {
    memset(outFrame->pixels, 0, totalSize);
  }

  // Direct Decode setup
  config.output.colorspace = MODE_BGRA;
  config.output.is_external_memory = 1;
  config.output.u.RGBA.rgba = outFrame->pixels;
  config.output.u.RGBA.stride = outFrame->stride;
  config.output.u.RGBA.size = totalSize;
  config.options.use_threads = 1;

  if (WebPDecode(srcData, srcSize, &config) != VP8_STATUS_OK) {
    return E_FAIL;
  }

  // WebP returns un-premultiplied. We use Premultiplied visually.
  if (config.input.has_alpha) {
    ImageLoaderSimd::PremultiplyAlpha(outFrame->pixels, plan.contentW,
                                      plan.contentH, outFrame->stride);
  }

  outFrame->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
  outFrame->colorInfo.transfer = QuickView::TransferFunction::SRGB;
  outFrame->colorInfo.nominalBitDepth = 8;
  {
    WebPData webpData = {srcData, srcSize};
    WebPDemuxer *demux = WebPDemux(&webpData);
    if (demux) {
      WebPChunkIterator chunk;
      if (WebPDemuxGetChunk(demux, "ICCP", 1, &chunk)) {
        outFrame->iccProfile.assign(chunk.chunk.bytes,
                                    chunk.chunk.bytes + chunk.chunk.size);
        outFrame->colorInfo.hasEmbeddedIcc = !outFrame->iccProfile.empty();
        WebPDemuxReleaseChunkIterator(&chunk);
      }
      WebPDemuxDelete(demux);
    }
  }

  return S_OK;
}

// Struct to track state during JXL Callback
struct JxlCropCtx {
  uint8_t *tempBuf;
  int tempStride;
  int cropX, cropY, cropW, cropH;
};

static void JxlCropCallback(void *opaque, size_t x, size_t y, size_t num_pixels,
                            const void *pixels) {
  JxlCropCtx *ctx = (JxlCropCtx *)opaque;
  if (!ctx->tempBuf)
    return;

  if (y < (size_t)ctx->cropY || y >= (size_t)(ctx->cropY + ctx->cropH))
    return;
  if (x >= (size_t)(ctx->cropX + ctx->cropW) ||
      x + num_pixels <= (size_t)ctx->cropX)
    return;

  size_t startX = std::max(x, (size_t)ctx->cropX);
  size_t endX = std::min(x + num_pixels, (size_t)(ctx->cropX + ctx->cropW));

  size_t copyPixels = endX - startX;
  size_t srcOffset = startX - x;

  size_t dstX = startX - ctx->cropX;
  size_t dstY = y - ctx->cropY;

  uint8_t *dst = ctx->tempBuf + dstY * ctx->tempStride + dstX * 4;
  const uint8_t *src = (const uint8_t *)pixels + srcOffset * 4;

  memcpy(dst, src, copyPixels * 4);
}

HRESULT CImageLoader::LoadJxlRegionToFrame(
    LPCWSTR filePath, QuickView::RegionRect srcRect, float scale,
    QuickView::RawImageFrame *outFrame,
    QuickView::TileMemoryManager *tileManager, QuantumArena *arena,
    CancelPredicate checkCancel, int explicitTargetW, int explicitTargetH,
    const uint8_t *mappedData, size_t mappedSize) {
  // Reuse caller-provided MMF view when available.
  const uint8_t *srcData = mappedData;
  size_t srcSize = mappedSize;
  std::unique_ptr<QuickView::MappedFile> mappingOwner;
  if (!srcData || srcSize == 0) {
    mappingOwner = std::make_unique<QuickView::MappedFile>(filePath);
    if (!mappingOwner->IsValid())
      return E_FAIL;
    srcData = mappingOwner->data();
    srcSize = mappingOwner->size();
  }

  if (checkCancel && checkCancel())
    return E_ABORT;

  JxlDecoder *dec = JxlDecoderCreate(NULL);
  if (!dec)
    return E_OUTOFMEMORY;

  // RAII for decoder
  struct DecGuard {
    JxlDecoder *d;
    ~DecGuard() { JxlDecoderDestroy(d); }
  } dGuard{dec};

  void *runner = CImageLoader::GetJxlRunner();
  if (runner) {
    JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, runner);
  }

  if (JXL_DEC_SUCCESS !=
      JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE)) {
    return E_FAIL;
  }

  JxlDecoderSetInput(dec, srcData, srcSize);
  JxlDecoderCloseInput(dec);

  JxlBasicInfo info = {};
  JxlPixelFormat pixFmt = {4, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0};

  HRESULT hr = E_FAIL;
  RegionScalePlan plan{};
  bool planReady = false;
  QuickView::PixelColorMetadata jxlColor;

  uint8_t *tempBuf = nullptr;
  int tempStride = 0;

  JxlCropCtx ctx = {};

  for (;;) {
    if (checkCancel && checkCancel()) {
      if (tempBuf && !arena)
        _aligned_free(tempBuf);
      return E_ABORT;
    }

    JxlDecoderStatus st = JxlDecoderProcessInput(dec);
    if (st == JXL_DEC_ERROR) {
      QV_LOG("JXL_ROI",
             TraceLoggingString("DecoderError ProcessInput", "Action"));
      break;
    }
    if (st == JXL_DEC_SUCCESS) {
      hr = S_OK;
      break;
    }

    if (st == JXL_DEC_BASIC_INFO) {
      if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec, &info)) {
        QV_LOG("JXL_ROI", TraceLoggingString("GetBasicInfo Failed", "Action"));
        break;
      }

      if (!BuildRegionScalePlan(srcRect, (int)info.xsize, (int)info.ysize,
                                scale, explicitTargetW, explicitTargetH,
                                &plan)) {
        QV_LOG("JXL_ROI",
               TraceLoggingString("BuildRegionScalePlan Failed", "Action"));
        hr = E_FAIL;
        break;
      }
      planReady = true;

      // Allocate temp buffer for 1:1 cropped region
      tempStride = CalculateAlignedStride(plan.cropW, 4);
      size_t tempSize = (size_t)tempStride * plan.cropH;

      if (arena) {
        tempBuf = (uint8_t *)arena->Allocate(tempSize, 64);
      }
      if (!tempBuf) {
        tempBuf = (uint8_t *)_aligned_malloc(tempSize, 64);
      }
      if (!tempBuf) {
        hr = E_OUTOFMEMORY;
        break;
      }

      // Initialize context
      ctx.tempBuf = tempBuf;
      ctx.tempStride = tempStride;
      ctx.cropX = plan.cropX;
      ctx.cropY = plan.cropY;
      ctx.cropW = plan.cropW;
      ctx.cropH = plan.cropH;

      if (JXL_DEC_SUCCESS !=
          JxlDecoderSetImageOutCallback(dec, &pixFmt, JxlCropCallback, &ctx)) {
        QV_LOG("JXL_ROI",
               TraceLoggingString("SetImageOutCallback Failed", "Action"));
        hr = E_FAIL;
        break;
      }
    } else if (st == JXL_DEC_COLOR_ENCODING) {
      ExtractJxlOutputColorMetadata(dec, info, &jxlColor, nullptr);
    } else if (st == JXL_DEC_FULL_IMAGE) {
      hr = S_OK;
      break;
    } else if (st == JXL_DEC_NEED_MORE_INPUT) {
      QV_LOG("JXL_ROI",
             TraceLoggingString("NeedMoreInput InputClosed", "Action"));
      break;
    }
  }

  if (FAILED(hr) || !tempBuf || !planReady) {
    QV_LOG("JXL_ROI", TraceLoggingString("FailureExit", "Action"),
           TraceLoggingUInt32((uint32_t)hr, "HR"),
           TraceLoggingBool(planReady, "PlanReady"));
    if (tempBuf && !arena)
      _aligned_free(tempBuf);
    return hr == S_OK ? E_FAIL : hr;
  }

  // Allocate Output Frame
  outFrame->width = plan.frameW;
  outFrame->height = plan.frameH;
  outFrame->stride = CalculateAlignedStride(plan.frameW, 4);
  outFrame->format = PixelFormat::BGRA8888;
  outFrame->formatDetails = L"JXL Region Callback";

  size_t totalSize = outFrame->GetBufferSize();

  if (tileManager && totalSize <= TILE_SLAB_SIZE) {
    outFrame->pixels = (uint8_t *)tileManager->Allocate();
    if (outFrame->pixels) {
      outFrame->memoryDeleter.ctx = tileManager;
      outFrame->memoryDeleter.pfn = [](uint8_t *p, void *ctx) {
        static_cast<QuickView::TileMemoryManager *>(ctx)->Free(p);
      };
    }
  }

  if (!outFrame->pixels) {
    if (arena) {
      outFrame->pixels = (uint8_t *)arena->Allocate(totalSize, 64);
      outFrame->memoryDeleter.Clear();
    } else {
      outFrame->pixels = (uint8_t *)_aligned_malloc(totalSize, 64);
      outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
    }
  }

  if (!outFrame->pixels) {
    if (tempBuf && !arena)
      _aligned_free(tempBuf);
    return E_OUTOFMEMORY;
  }

  // Zero-fill padding
  if (plan.contentH < plan.frameH || plan.contentW < plan.frameW) {
    memset(outFrame->pixels, 0, totalSize);
  }

  // Resize (or direct copy if scale == 1.0)
  // Remember libjxl outputs RGBA, we need BGRA
  ImageLoaderSimd::SwizzleRGBAToBGRA(tempBuf, (size_t)plan.cropW * plan.cropH);

  ImageLoaderSimd::ResizeBilinear(tempBuf, plan.cropW, plan.cropH, tempStride,
                                  outFrame->pixels, plan.contentW,
                                  plan.contentH, outFrame->stride);

  // Cleanup
  if (tempBuf && !arena) {
    _aligned_free(tempBuf);
  }

  QuickView::ApplyColorMetadata(*outFrame, jxlColor);

  return S_OK;
}

HRESULT CImageLoader::LoadJPEG(LPCWSTR filePath, IWICBitmap **ppBitmap) {
  std::vector<uint8_t> jpegBuf;
  if (!ReadFileToVector(filePath, jpegBuf))
    return E_FAIL;

  // Initialize TurboJPEG (Decompressor)
  tjhandle tjInstance = tj3Init(TJINIT_DECOMPRESS);
  if (!tjInstance)
    return E_FAIL;

  HRESULT hr = E_FAIL;

  // Parse header (TurboJPEG v3 API)
  if (tj3DecompressHeader(tjInstance, jpegBuf.data(), jpegBuf.size()) == 0) {

    // Get dimensions from handle
    int width = tj3Get(tjInstance, TJPARAM_JPEGWIDTH);
    int height = tj3Get(tjInstance, TJPARAM_JPEGHEIGHT);
    int jpegSubsamp = tj3Get(tjInstance, TJPARAM_SUBSAMP);

    if (width > 0 && height > 0) {
      // Decompress to BGRX (compatible with PBGRA/BGRA)
      // Stride must be 4-byte aligned (width * 4 is always 4-byte aligned)
      int pixelFormat = TJPF_BGRX;
      int stride = width * 4;
      size_t bufSize = (size_t)stride * height;

      std::vector<uint8_t> pixelBuf(bufSize);

      if (tj3Decompress8(tjInstance, jpegBuf.data(), jpegBuf.size(),
                         pixelBuf.data(), stride, pixelFormat) == 0) {
        // Create WIC Bitmap from pixels
        hr = CreateWICBitmapFromMemory(
            width, height, GUID_WICPixelFormat32bppPBGRA, stride, (UINT)bufSize,
            pixelBuf.data(), ppBitmap);

        // Extract format details with quality estimation
        if (SUCCEEDED(hr)) {
          std::wstring subsamp;
          switch (jpegSubsamp) {
          case TJSAMP_444:
            subsamp = L"4:4:4";
            break;
          case TJSAMP_422:
            subsamp = L"4:2:2";
            break;
          case TJSAMP_420:
            subsamp = L"4:2:0";
            break;
          case TJSAMP_GRAY:
            subsamp = L"Gray";
            break;
          case TJSAMP_440:
            subsamp = L"4:4:0";
            break;
          default:
            subsamp = L"";
            break;
          }

          // Estimate quality from quantization table
          int quality =
              GetJpegQualityFromBuffer(jpegBuf.data(), jpegBuf.size());
          if (quality > 0) {
            wchar_t buf[64];
            swprintf_s(buf, L"%s Q~%d", subsamp.c_str(), quality);
            // [v5.3] Metadata now handled by Codec::JPEG::Load via
            // result.metadata
          } else {
          }

          // Read EXIF Orientation (Handled in Codec::JPEG)
        }
      }
    }
  }

  tj3Destroy(tjInstance);
  return hr;
}

// ----------------------------------------------------------------------------
// Step 2: Optimized Thumbnail Loading
// ----------------------------------------------------------------------------

// Forward declaration
static void ApplyOrientationToThumbData(CImageLoader::ThumbData *pData,
                                        int orientation);

static constexpr uint64_t kThumbMaxFullFrameBytes = 256ULL * 1024ULL * 1024ULL;

static bool ExceedsThumbFullFrameBudget(uint32_t w, uint32_t h,
                                        uint32_t estBytesPerPixel = 4u) noexcept {
  if (w == 0 || h == 0)
    return false;
  const uint64_t bpp = estBytesPerPixel > 0 ? estBytesPerPixel : 4u;
  return static_cast<uint64_t>(w) * static_cast<uint64_t>(h) >
         (kThumbMaxFullFrameBytes / bpp);
}

HRESULT CImageLoader::LoadThumbJPEGFromMemory(const uint8_t *pBuf, size_t size,
                                              int targetSize,
                                              ThumbData *pData) {
  if (!pData || !pBuf || size == 0)
    return E_INVALIDARG;

  // [Opt] Thread-Local Handle
  struct TjCtx {
    tjhandle h;
    TjCtx() { h = tj3Init(TJINIT_DECOMPRESS); }
    ~TjCtx() {
      if (h)
        tj3Destroy(h);
    }
  };
  static thread_local TjCtx t_ctx;

  tjhandle tj = t_ctx.h;
  if (!tj)
    return E_FAIL;

  // Reset defaults
  tjscalingfactor sf = {1, 1};
  tj3SetScalingFactor(tj, sf);

  int width = 0, height = 0;
  if (tj3DecompressHeader(tj, pBuf, size) < 0) {
    return E_FAIL;
  }
  width = tj3Get(tj, TJPARAM_JPEGWIDTH);
  height = tj3Get(tj, TJPARAM_JPEGHEIGHT);
  pData->origWidth = width;
  pData->origHeight = height;
  pData->fileSize = size;

  if (width <= 0 || height <= 0)
    return E_FAIL;

  // Calculate Scaling Factor
  // TurboJPEG supports: 2/1, 15/8, 7/4, 13/8, 3/2, 11/8, 5/4, 9/8, 1/1, 7/8,
  // 3/4, 5/8, 1/2, 3/8, 1/4, 1/8
  int numFactors;
  tjscalingfactor *factors = tj3GetScalingFactors(&numFactors);
  tjscalingfactor chosenFactor = {1, 8}; // Default to 1/8 (smallest)

  // Find smallest factor where MAX(sW, sH) >= targetSize
  // We want the decoded image to be at least targetSize in its largest
  // dimension
  int bestSize = 0;
  for (int i = 0; i < numFactors; i++) {
    int sW = TJSCALED(width, factors[i]);
    int sH = TJSCALED(height, factors[i]);
    int maxDim = std::max(sW, sH);

    // Find the smallest scaling that still gives us >= targetSize
    if (maxDim >= targetSize && (bestSize == 0 || maxDim < bestSize)) {
      bestSize = maxDim;
      chosenFactor = factors[i];
    }
  }

  // If no factor gives >= targetSize, use smallest (1/8) to minimize decode
  // time
  if (bestSize == 0) {
    chosenFactor = {1, 8};
  }

  if (tj3SetScalingFactor(tj, chosenFactor) < 0) {
    // Fallback to 1/1
    tjscalingfactor one = {1, 1};
    tj3SetScalingFactor(tj, one);
  }

  int finalW = TJSCALED(width, chosenFactor);
  int finalH = TJSCALED(height, chosenFactor);
  if (finalW <= 0 || finalH <= 0 ||
      ExceedsThumbFullFrameBudget(static_cast<uint32_t>(finalW),
                                  static_cast<uint32_t>(finalH), 4u)) {
    return E_FAIL;
  }

  // Decode directly to target buffer
  pData->width = finalW;
  pData->height = finalH;
  pData->stride = finalW * 4;
  pData->pixels.resize((size_t)pData->stride * finalH);

  // Use TJPF_BGRA for D2D compatibility
  // Note: TurboJPEG BGRA is straight alpha. If extracted thumb has no alpha
  // (JPEG doesn't), it's opaque (A=255).
  if (tj3Decompress8(tj, pBuf, size, pData->pixels.data(), pData->stride,
                     TJPF_BGRA) < 0) {
    return E_FAIL;
  }

  // Apply EXIF Orientation
  int orientation = ReadJpegExifOrientation(pBuf, size);
  if (orientation != 1 && orientation >= 2 && orientation <= 8) {
    ApplyOrientationToThumbData(pData, orientation);
  }

  pData->isValid = true;
  return S_OK;
}

// Helper: Apply EXIF Orientation transform to ThumbData
static void ApplyOrientationToThumbData(CImageLoader::ThumbData *pData,
                                        int orientation) {
  if (!pData || pData->pixels.empty())
    return;

  int w = pData->width;
  int h = pData->height;
  int stride = pData->stride;

  // Need rotation? (5,6,7,8)
  bool rotate90 = (orientation >= 5 && orientation <= 8);

  std::vector<uint8_t> temp;
  if (rotate90) {
    // Output dimensions swap
    int newW = h;
    int newH = w;
    int newStride = newW * 4;
    temp.resize((size_t)newStride * newH);

    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint32_t pixel =
            *reinterpret_cast<uint32_t *>(&pData->pixels[y * stride + x * 4]);
        int nx, ny;
        switch (orientation) {
        case 5:
          nx = y;
          ny = x;
          break; // Transpose (Flip H + Rotate 90 CCW)
        case 6:
          nx = h - 1 - y;
          ny = x;
          break; // Rotate 90 CW
        case 7:
          nx = h - 1 - y;
          ny = w - 1 - x;
          break; // Transverse (Flip V + Rotate 90 CW)
        case 8:
          nx = y;
          ny = w - 1 - x;
          break; // Rotate 90 CCW
        default:
          nx = x;
          ny = y;
          break;
        }
        *reinterpret_cast<uint32_t *>(&temp[ny * newStride + nx * 4]) = pixel;
      }
    }
    pData->pixels = std::move(temp);
    pData->width = newW;
    pData->height = newH;
    pData->stride = newStride;
  } else {
    // Horizontal/Vertical flip only (2,3,4)
    temp.resize((size_t)stride * h);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint32_t pixel =
            *reinterpret_cast<uint32_t *>(&pData->pixels[y * stride + x * 4]);
        int nx, ny;
        switch (orientation) {
        case 2:
          nx = w - 1 - x;
          ny = y;
          break; // Flip H
        case 3:
          nx = w - 1 - x;
          ny = h - 1 - y;
          break; // Rotate 180
        case 4:
          nx = x;
          ny = h - 1 - y;
          break; // Flip V
        default:
          nx = x;
          ny = y;
          break;
        }
        *reinterpret_cast<uint32_t *>(&temp[ny * stride + nx * 4]) = pixel;
      }
    }
    pData->pixels = std::move(temp);
  }

  // Swap orig dimensions if rotated 90
  if (rotate90) {
    std::swap(pData->origWidth, pData->origHeight);
  }
}

HRESULT CImageLoader::LoadShellThumbnail(LPCWSTR filePath, int targetSize,
                                         ThumbData *pData) {
  if (!filePath || !pData || !m_wicFactory)
    return E_INVALIDARG;

  ComPtr<IShellItemImageFactory> imageFactory;
  HRESULT hr = SHCreateItemFromParsingName(filePath, nullptr,
                                           IID_PPV_ARGS(&imageFactory));
  if (FAILED(hr) || !imageFactory)
    return hr;

  SIZE size = {targetSize, targetSize};
  HBITMAP hBitmap = nullptr;

  // Step 1: Request from shell cache (exactly target size) and strictly NO Icon
  // fallback (SIIGBF_THUMBNAILONLY)
  hr = imageFactory->GetImage(
      size, static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY),
      &hBitmap);

  // Step 2: Fallback to System Large Icon Cache size (256) if the requested
  // size failed
  if (FAILED(hr) || !hBitmap) {
    SIZE fallbackSize = {256, 256};
    hr = imageFactory->GetImage(
        fallbackSize,
        static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY),
        &hBitmap);
  }

  if (FAILED(hr) || !hBitmap)
    return E_FAIL;

  // Reject standard icon sizes to avoid meaningless fallback
  BITMAP bm;
  if (GetObject(hBitmap, sizeof(bm), &bm)) {
    if (bm.bmWidth == bm.bmHeight &&
        (bm.bmWidth == 16 || bm.bmWidth == 32 || bm.bmWidth == 48 ||
         bm.bmWidth == 64 || bm.bmWidth == 128)) {
      DeleteObject(hBitmap);
      return E_FAIL; // It's an icon, reject it
    }
  } else {
    DeleteObject(hBitmap);
    return E_FAIL;
  }

  ComPtr<IWICBitmap> wicBitmap;
  // IShellItemImageFactory::GetImage returns straight-alpha (WTSAT_ARGB) 32bpp DIBs;
  // request WICBitmapUseAlpha so the FormatConverter below properly premultiplies to 32bppPBGRA.
  hr = m_wicFactory->CreateBitmapFromHBITMAP(
      hBitmap, nullptr, WICBitmapUseAlpha, &wicBitmap);
  DeleteObject(hBitmap);

  if (FAILED(hr) || !wicBitmap)
    return hr;

  ComPtr<IWICBitmapSource> sourceToCopy = wicBitmap;
  WICPixelFormatGUID srcFormat = {};
  if (SUCCEEDED(wicBitmap->GetPixelFormat(&srcFormat)) &&
      !IsEqualGUID(srcFormat, GUID_WICPixelFormat32bppPBGRA)) {
    ComPtr<IWICFormatConverter> converter;
    if (SUCCEEDED(m_wicFactory->CreateFormatConverter(&converter)) &&
        converter) {
      hr = converter->Initialize(wicBitmap.Get(), GUID_WICPixelFormat32bppPBGRA,
                                 WICBitmapDitherTypeNone, nullptr, 0.0f,
                                 WICBitmapPaletteTypeCustom);
      if (SUCCEEDED(hr)) {
        sourceToCopy = converter;
      }
    }
  }

  UINT w = 0, h = 0;
  if (FAILED(sourceToCopy->GetSize(&w, &h)) || w == 0 || h == 0)
    return E_FAIL;

  UINT stride = QuickView::CalculateAlignedStride(w, 4);
  size_t byteCount = static_cast<size_t>(stride) * h;

  pData->pixels.resize(byteCount);

  hr = sourceToCopy->CopyPixels(nullptr, stride, static_cast<UINT>(byteCount),
                                pData->pixels.data());
  if (FAILED(hr)) {
    pData->pixels.clear();
    return hr;
  }

  pData->width = static_cast<int>(w);
  pData->height = static_cast<int>(h);
  pData->stride = static_cast<int>(stride);
  pData->isValid = true;
  pData->loaderName = L"Shell Cache";

  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (GetFileAttributesExW(filePath, GetFileExInfoStandard, &fad)) {
    pData->fileSize =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
  }
  pData->origWidth = pData->width;
  pData->origHeight = pData->height;

  return S_OK;
}

HRESULT CImageLoader::LoadThumbJPEG(LPCWSTR filePath, int targetSize,
                                    ThumbData *pData) {
  if (!pData)
    return E_INVALIDARG;

  std::vector<uint8_t> jpegBuf;
  if (!ReadFileToVector(filePath, jpegBuf))
    return E_FAIL;

  return LoadThumbJPEGFromMemory(jpegBuf.data(), jpegBuf.size(), targetSize,
                                 pData);
}

static void
PopulateThumbOriginalInfo(const CImageLoader::ImageHeaderInfo &headerInfo,
                          uint64_t fallbackFileSize,
                          CImageLoader::ThumbData *pData) {
  if (!pData)
    return;

  if (headerInfo.width > 0 && headerInfo.height > 0) {
    pData->origWidth = headerInfo.width;
    pData->origHeight = headerInfo.height;
  } else if (pData->origWidth <= 0 || pData->origHeight <= 0) {
    pData->origWidth = pData->width;
    pData->origHeight = pData->height;
  }

  if (headerInfo.fileSize > 0) {
    pData->fileSize = static_cast<uint64_t>(headerInfo.fileSize);
  } else if (pData->fileSize == 0) {
    pData->fileSize = fallbackFileSize;
  }
}

static void ResizeBilinearFloatScalar(const float *src, int srcW, int srcH,
                                      int srcStride, float *dst, int dstW,
                                      int dstH, int dstStride) {
  float scaleX = (float)srcW / dstW;
  float scaleY = (float)srcH / dstH;
  int srcStrideFloats = srcStride / sizeof(float);
  int dstStrideFloats = dstStride / sizeof(float);

  for (int y = 0; y < dstH; ++y) {
    float srcY = y * scaleY;
    int y1 = (int)srcY;
    int y2 = (std::min)(y1 + 1, srcH - 1);
    float dy = srcY - y1;
    float dy1 = 1.0f - dy;

    const float *row1 = src + y1 * srcStrideFloats;
    const float *row2 = src + y2 * srcStrideFloats;
    float *dstRow = dst + y * dstStrideFloats;

    for (int x = 0; x < dstW; ++x) {
      float srcX = x * scaleX;
      int x1 = (int)srcX;
      int x2 = (std::min)(x1 + 1, srcW - 1);
      float dx = srcX - x1;
      float dx1 = 1.0f - dx;

      float w1 = dx1 * dy1;
      float w2 = dx * dy1;
      float w3 = dx1 * dy;
      float w4 = dx * dy;

      int px1 = x1 * 4;
      int px2 = x2 * 4;
      int dxOut = x * 4;

      for (int c = 0; c < 4; ++c) {
        dstRow[dxOut + c] = row1[px1 + c] * w1 + row1[px2 + c] * w2 +
                            row2[px1 + c] * w3 + row2[px2 + c] * w4;
      }
    }
  }
}

static void DownscaleBgra8BoxBilinear(const uint8_t *src, int srcW, int srcH,
                                     int srcStride, uint8_t *dst, int dstW,
                                     int dstH, int dstStride) {
  if (!src || !dst || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0)
    return;

  const uint8_t *curPtr = src;
  int curW = srcW;
  int curH = srcH;
  int curStride = srcStride;
  std::vector<uint8_t> ping;
  std::vector<uint8_t> pong;
  bool usePing = true;

  // Iterative 2x2 premultiplied-safe box halving avoids aliasing and preserves
  // exact 0 / 255 alpha endpoints before the final SIMD bilinear resample.
  while (curW >= dstW * 2 && curH >= dstH * 2) {
    const int nextW = (std::max)(1, curW / 2);
    const int nextH = (std::max)(1, curH / 2);
    const int nextStride = CalculateAlignedStride(nextW, 4);
    std::vector<uint8_t> &outBuf = usePing ? ping : pong;
    outBuf.resize(static_cast<size_t>(nextStride) * static_cast<size_t>(nextH));

    for (int y = 0; y < nextH; ++y) {
      const uint8_t *r0 = curPtr + static_cast<size_t>(y * 2) * curStride;
      const uint8_t *r1 = curPtr + static_cast<size_t>(y * 2 + 1) * curStride;
      uint8_t *dRow = outBuf.data() + static_cast<size_t>(y) * nextStride;
      for (int x = 0; x < nextW; ++x) {
        const size_t x0 = static_cast<size_t>(x * 2) * 4u;
        const size_t x1 = x0 + 4u;
        uint8_t *dp = dRow + static_cast<size_t>(x) * 4u;
        for (size_t c = 0; c < 4u; ++c) {
          const uint32_t sum = static_cast<uint32_t>(r0[x0 + c]) +
                               static_cast<uint32_t>(r0[x1 + c]) +
                               static_cast<uint32_t>(r1[x0 + c]) +
                               static_cast<uint32_t>(r1[x1 + c]);
          dp[c] = static_cast<uint8_t>((sum + 2u) >> 2u);
        }
      }
    }

    curPtr = outBuf.data();
    curW = nextW;
    curH = nextH;
    curStride = nextStride;
    usePing = !usePing;
  }

  if (curW == dstW && curH == dstH) {
    const size_t copyBytes = static_cast<size_t>(dstW) * 4u;
    for (int y = 0; y < dstH; ++y) {
      memcpy(dst + static_cast<size_t>(y) * dstStride,
             curPtr + static_cast<size_t>(y) * curStride, copyBytes);
    }
  } else {
    ImageLoaderSimd::ResizeBilinear(curPtr, curW, curH, curStride, dst, dstW,
                                    dstH, dstStride);
  }
}

static HRESULT DownscaleThumbDataIfNeeded(CImageLoader::ThumbData *pData,
                                          int targetSize) {
  if (!pData || !pData->isValid || targetSize <= 0)
    return S_OK;
  if (pData->width <= targetSize && pData->height <= targetSize)
    return S_OK;

  float scaleW =
      static_cast<float>(targetSize) / static_cast<float>(pData->width);
  float scaleH =
      static_cast<float>(targetSize) / static_cast<float>(pData->height);
  float scale = (std::min)(scaleW, scaleH);
  if (scale >= 1.0f)
    return S_OK;

  int finalW = (std::max)(1, static_cast<int>(pData->width * scale + 0.5f));
  int finalH = (std::max)(1, static_cast<int>(pData->height * scale + 0.5f));

  bool isFloat = (pData->stride >= pData->width * 16);
  int bytesPerPixel = isFloat ? 16 : 4;
  int finalStride = CalculateAlignedStride(finalW, bytesPerPixel);
  std::vector<uint8_t> resized(static_cast<size_t>(finalStride) * finalH);

  if (isFloat) {
    ResizeBilinearFloatScalar(
        reinterpret_cast<const float *>(pData->pixels.data()), pData->width,
        pData->height, pData->stride, reinterpret_cast<float *>(resized.data()),
        finalW, finalH, finalStride);
  } else {
    DownscaleBgra8BoxBilinear(pData->pixels.data(), pData->width, pData->height,
                              pData->stride, resized.data(), finalW, finalH,
                              finalStride);
  }

  pData->pixels = std::move(resized);
  pData->width = finalW;
  pData->height = finalH;
  pData->stride = finalStride;
  pData->isBlurry = true;
  return S_OK;
}

static HRESULT CopyWicBitmapToThumbData(IWICImagingFactory *wicFactory,
                                        IWICBitmapSource *source,
                                        int targetSize,
                                        CImageLoader::ThumbData *pData) {
  if (!source || !pData)
    return E_INVALIDARG;

  UINT width = 0;
  UINT height = 0;
  HRESULT hr = source->GetSize(&width, &height);
  if (FAILED(hr) || width == 0 || height == 0)
    return FAILED(hr) ? hr : E_FAIL;

  if (pData->origWidth <= 0 || pData->origHeight <= 0) {
    pData->origWidth = static_cast<int>(width);
    pData->origHeight = static_cast<int>(height);
  }

  WICPixelFormatGUID pf = {};
  if (FAILED(source->GetPixelFormat(&pf)))
    return E_FAIL;

  ComPtr<IWICBitmapSource> copySource = source;
  bool isPremul = IsEqualGUID(pf, GUID_WICPixelFormat32bppPBGRA);

  // Always convert to 32bppPBGRA before scaling or copying into the premultiplied D2D pipeline.
  if (!isPremul) {
    if (!wicFactory)
      return E_FAIL;
    ComPtr<IWICFormatConverter> converter;
    hr = wicFactory->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter)
      return FAILED(hr) ? hr : E_FAIL;
    hr = converter->Initialize(copySource.Get(), GUID_WICPixelFormat32bppPBGRA,
                               WICBitmapDitherTypeNone, nullptr, 0.0f,
                               WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr))
      return hr;
    copySource = converter;
    isPremul = true;
  }

  if (targetSize > 0 && wicFactory &&
      (width > static_cast<UINT>(targetSize) ||
       height > static_cast<UINT>(targetSize))) {
    const double scaleW = static_cast<double>(targetSize) / width;
    const double scaleH = static_cast<double>(targetSize) / height;
    const double scale = (std::min)(scaleW, scaleH);
    const UINT dstW = (std::max)(1u, static_cast<UINT>(width * scale + 0.5));
    const UINT dstH = (std::max)(1u, static_cast<UINT>(height * scale + 0.5));

    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(wicFactory->CreateBitmapScaler(&scaler)) && scaler &&
        SUCCEEDED(scaler->Initialize(copySource.Get(), dstW, dstH,
                                     WICBitmapInterpolationModeFant))) {
      copySource = scaler;
      width = dstW;
      height = dstH;
    }
  }

  if (width == 0 || height == 0 || width > 32768u || height > 32768u ||
      static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4ULL >
          kThumbMaxFullFrameBytes) {
    return E_FAIL;
  }

  pData->width = static_cast<int>(width);
  pData->height = static_cast<int>(height);
  pData->stride = static_cast<int>(width) * 4;
  pData->pixels.resize(static_cast<size_t>(pData->stride) * height);

  hr = copySource->CopyPixels(nullptr, static_cast<UINT>(pData->stride),
                              static_cast<UINT>(pData->pixels.size()),
                              pData->pixels.data());
  if (FAILED(hr)) {
    pData->pixels.clear();
    return hr;
  }

  pData->isPremultiplied = isPremul;
  pData->isValid = true;
  return S_OK;
}

struct JxlThumbSampleCtx {
  CImageLoader::ThumbData *thumb = nullptr;
  std::vector<int> *sampleX = nullptr;
  std::unordered_map<int, std::vector<int>> *sampleRows = nullptr;
  std::atomic<size_t> *touchedPixels = nullptr;
};

static void JxlThumbSampleCallback(void *opaque, size_t x, size_t y,
                                   size_t num_pixels, const void *pixels) {
  auto *ctx = static_cast<JxlThumbSampleCtx *>(opaque);
  if (!ctx || !ctx->thumb || !ctx->sampleX || !ctx->sampleRows || num_pixels == 0)
    return;

  auto rowIt = ctx->sampleRows->find(static_cast<int>(y));
  if (rowIt == ctx->sampleRows->end())
    return;

  const int xMin = static_cast<int>(x);
  const int xMax = static_cast<int>(x + num_pixels);
  const auto itBegin = std::lower_bound(ctx->sampleX->begin(), ctx->sampleX->end(), xMin);
  const auto itEnd = std::lower_bound(itBegin, ctx->sampleX->end(), xMax);
  if (itBegin == itEnd)
    return;

  const int dstXStart = static_cast<int>(itBegin - ctx->sampleX->begin());
  const int dstXEnd = static_cast<int>(itEnd - ctx->sampleX->begin());

  const uint8_t *src = static_cast<const uint8_t *>(pixels);
  size_t localTouched = 0;
  for (int dstY : rowIt->second) {
    uint8_t *dstRow =
        ctx->thumb->pixels.data() + (size_t)dstY * ctx->thumb->stride;
    for (int dstX = dstXStart; dstX < dstXEnd; ++dstX) {
      const int srcX = (*ctx->sampleX)[dstX];
      const uint8_t *s = src + static_cast<size_t>(srcX - xMin) * 4u;
      uint8_t r = s[0];
      uint8_t g = s[1];
      uint8_t b = s[2];
      uint8_t a = s[3];
      if (a < 255) {
        r = static_cast<uint8_t>((r * a + 127) / 255);
        g = static_cast<uint8_t>((g * a + 127) / 255);
        b = static_cast<uint8_t>((b * a + 127) / 255);
      }
      uint8_t *d = dstRow + static_cast<size_t>(dstX) * 4u;
      d[0] = b;
      d[1] = g;
      d[2] = r;
      d[3] = a;
      ++localTouched;
    }
  }
  if (localTouched > 0 && ctx->touchedPixels) {
    ctx->touchedPixels->fetch_add(localTouched, std::memory_order_relaxed);
  }
}

#if defined(__clang__)
__attribute__((minsize))
#endif
static HRESULT LoadThumbJXL_Sampled(const uint8_t *pFile, size_t fileSize,
                                    int targetSize,
                                    CImageLoader::ThumbData *pData,
                                    CImageLoader::ImageMetadata *pMetadata,
                                    CImageLoader::CancelPredicate checkCancel = {}) {
  if (!pFile || fileSize == 0 || !pData)
    return E_INVALIDARG;
  if (checkCancel && checkCancel())
    return E_ABORT;

  JxlDecoder *dec = JxlDecoderCreate(NULL);
  if (!dec)
    return E_OUTOFMEMORY;

  auto cleanup = [&](HRESULT hr) {
    JxlDecoderDestroy(dec);
    return hr;
  };

  void *runner = CImageLoader::GetJxlRunner();
  if (!runner)
    return cleanup(E_OUTOFMEMORY);
  if (JXL_DEC_SUCCESS !=
      JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, runner)) {
    return cleanup(E_FAIL);
  }

  const int events = JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING |
                     JXL_DEC_FRAME_PROGRESSION | JXL_DEC_FULL_IMAGE;
  if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec, events)) {
    return cleanup(E_FAIL);
  }
  JxlDecoderSetProgressiveDetail(dec, JxlProgressiveDetail::kDC);

  if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec, pFile, fileSize)) {
    return cleanup(E_FAIL);
  }
  JxlDecoderCloseInput(dec);

  JxlBasicInfo info = {};
  JxlPixelFormat format = {4, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0};
  std::vector<int> sampleX;
  std::unordered_map<int, std::vector<int>> sampleRows;
  JxlThumbSampleCtx sampleCtx = {};
  std::atomic<size_t> touchedPixels{0};
  bool callbackSet = false;
  int origW = 0, origH = 0, dstW = 0, dstH = 0;

  for (;;) {
    if (checkCancel && checkCancel())
      return cleanup(E_ABORT);
    JxlDecoderStatus status = JxlDecoderProcessInput(dec);
    if (status == JXL_DEC_ERROR)
      return cleanup(E_FAIL);
    if (status == JXL_DEC_SUCCESS)
      break;

    if (status == JXL_DEC_BASIC_INFO) {
      if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec, &info)) {
        return cleanup(E_FAIL);
      }
      if (info.xsize == 0 || info.ysize == 0 ||
          info.xsize > 262144u || info.ysize > 262144u) {
        return cleanup(E_FAIL);
      }
      // Hard memory-budget circuit breaker before registering output callback so
      // libjxl never allocates multi-GB internal float buffers for giant images.
      if (ExceedsThumbFullFrameBudget(info.xsize, info.ysize, 8u)) {
        return cleanup(E_FAIL);
      }

      origW = static_cast<int>(info.xsize);
      origH = static_cast<int>(info.ysize);

      JxlColorEncoding colorEncoding = {};
      colorEncoding.color_space = JXL_COLOR_SPACE_RGB;
      colorEncoding.white_point = JXL_WHITE_POINT_D65;
      colorEncoding.primaries = JXL_PRIMARIES_SRGB;
      colorEncoding.transfer_function = JXL_TRANSFER_FUNCTION_SRGB;
      colorEncoding.rendering_intent = JXL_RENDERING_INTENT_PERCEPTUAL;
      JxlDecoderSetOutputColorProfile(dec, &colorEncoding, NULL, 0);

      const int effTarget = (targetSize > 0) ? targetSize : 256;
      dstW = origW;
      dstH = origH;
      if (origW > effTarget || origH > effTarget) {
        float ratio = (origW >= origH) ? ((float)effTarget / (float)origW)
                                       : ((float)effTarget / (float)origH);
        dstW = (std::max)(1, (int)std::lround(origW * ratio));
        dstH = (std::max)(1, (int)std::lround(origH * ratio));
      }

      pData->width = dstW;
      pData->height = dstH;
      pData->stride = CalculateAlignedStride(dstW, 4);
      pData->origWidth = origW;
      pData->origHeight = origH;
      pData->pixels.assign((size_t)pData->stride * dstH, 0);
      pData->isValid = false;
      pData->isBlurry = (dstW != origW || dstH != origH);
      pData->loaderName = L"libjxl (Sampled)";

      sampleX.resize(dstW);
      for (int dx = 0; dx < dstW; ++dx) {
        sampleX[dx] =
            (std::min)(origW - 1, (int)(((double)dx + 0.5) * origW / dstW));
      }
      sampleRows.clear();
      for (int dy = 0; dy < dstH; ++dy) {
        int sy =
            (std::min)(origH - 1, (int)(((double)dy + 0.5) * origH / dstH));
        sampleRows[sy].push_back(dy);
      }

      if (pMetadata) {
        pMetadata->Width = origW;
        pMetadata->Height = origH;
      }

      sampleCtx.thumb = pData;
      sampleCtx.sampleX = &sampleX;
      sampleCtx.sampleRows = &sampleRows;
      sampleCtx.touchedPixels = &touchedPixels;
      if (JXL_DEC_SUCCESS !=
          JxlDecoderSetImageOutCallback(dec, &format, JxlThumbSampleCallback,
                                        &sampleCtx)) {
        return cleanup(E_FAIL);
      }
      callbackSet = true;
    } else if (status == JXL_DEC_FRAME_PROGRESSION) {
      const size_t downRatio = JxlDecoderGetIntendedDownsamplingRatio(dec);
      if (callbackSet && downRatio >= 1 && downRatio <= 16) {
        const int effMax =
            (std::max)(origW, origH) / static_cast<int>(downRatio);
        const int minWant = (std::min)((std::max)(dstW, dstH), 128);
        if (effMax >= minWant && JXL_DEC_SUCCESS == JxlDecoderFlushImage(dec) &&
            touchedPixels.load(std::memory_order_relaxed) > 0) {
          pData->loaderName = L"libjxl (Sampled DC)";
          break;
        }
      }
    } else if (status == JXL_DEC_COLOR_ENCODING) {
      if (pMetadata) {
        // Always extract ICC profile
        size_t iccSize = 0;
        JxlColorProfileTarget target = JXL_COLOR_PROFILE_TARGET_ORIGINAL;
        if (JXL_DEC_SUCCESS != JxlDecoderGetICCProfileSize(dec, target, &iccSize)) {
          target = JXL_COLOR_PROFILE_TARGET_DATA;
          JxlDecoderGetICCProfileSize(dec, target, &iccSize);
        }
        if (iccSize > 0) {
          std::vector<uint8_t> icc(iccSize);
          if (JXL_DEC_SUCCESS ==
              JxlDecoderGetColorAsICCProfile(dec, target, icc.data(), iccSize)) {
            std::wstring desc =
                CImageLoader::ParseICCProfileName(icc.data(), iccSize);
            if (!desc.empty())
              pMetadata->ColorSpace = desc;
          }
        }

        // Determine HasEmbeddedColorProfile from encoded parameters
        JxlColorEncoding enc = {};
        if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsEncodedProfile(
                dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &enc)) {
          pMetadata->HasEmbeddedColorProfile = !IsJxlDefaultSrgb(enc);
        } else {
          pMetadata->HasEmbeddedColorProfile = true;
        }
      }
    } else if (status == JXL_DEC_FULL_IMAGE) {
      break;
    }
  }

  if (!callbackSet || touchedPixels.load(std::memory_order_relaxed) == 0 ||
      pData->pixels.empty()) {
    pData->isValid = false;
    pData->pixels.clear();
    return cleanup(E_FAIL);
  }
  pData->isValid = true;
  return cleanup(S_OK);
}

HRESULT CImageLoader::RasterizeSvgToPixels(const uint8_t *xmlData, size_t xmlSize,
                                           float viewBoxW, float viewBoxH,
                                           int targetSize,
                                           CImageLoader::ThumbData *pData,
                                           float cropX, float cropY,
                                           float cropW, float cropH,
                                           float zoomScale,
                                           bool allowWebViewFallback) {
  if (!pData || !xmlData || xmlSize == 0)
    return E_INVALIDARG;

  const float safeW = viewBoxW > 0.0f ? viewBoxW : 512.0f;
  const float safeH = viewBoxH > 0.0f ? viewBoxH : 512.0f;

  const bool hasCrop = (cropW > 0.0f && cropH > 0.0f);
  const float renderW = hasCrop ? cropW : safeW;
  const float renderH = hasCrop ? cropH : safeH;

  float scale = 1.0f;
  if (targetSize > 0) {
    scale = (float)targetSize / (std::max)(renderW, renderH);
  } else {
    // Vector graphics export / clipboard: ensure 4K/2K crystal sharpness.
    // Scale up so the longest dimension is at least 2048px (or matches current zoom factor).
    const float maxDim = (std::max)(renderW, renderH);
    const float minZoomTarget = (std::max)(1.0f, zoomScale);
    if (maxDim < 2048.0f) {
      scale = (std::max)(2048.0f / maxDim, minZoomTarget);
    } else {
      scale = minZoomTarget;
    }
  }
  const UINT outW = (UINT)(std::max)(1, (int)std::lround(renderW * scale));
  const UINT outH = (UINT)(std::max)(1, (int)std::lround(renderH * scale));

  std::string unwrappedSvg;
  {
    const std::string_view initialSv(reinterpret_cast<const char *>(xmlData), xmlSize);
    if (auto unwrapped = QuickView::OffscreenWebView2::TryUnwrapSimplePatternImageSvg(initialSv)) {
      unwrappedSvg = std::move(*unwrapped);
      xmlData = reinterpret_cast<const uint8_t *>(unwrappedSvg.data());
      xmlSize = unwrappedSvg.size();
    }
  }

  bool webViewTried = false;
  auto tryWebViewFallback = [&]() -> bool {
    if (!allowWebViewFallback || webViewTried || hasCrop)
      return false;
    webViewTried = true;
    std::vector<uint8_t> xmlVec(xmlData, xmlData + xmlSize);
    int webTarget = (targetSize > 0) ? targetSize : (int)(std::max)(outW, outH);
    return SUCCEEDED(WebViewThumbService::Instance().RasterizeSvgToThumb(
               xmlVec, safeW, safeH, webTarget, pData, false, 6000u)) &&
           pData->isValid;
  };

  // 1. Check if SVG requires WebView2 rendering (complex CSS, foreignObject, mask, filter, animations)
  const std::string_view xmlSv(reinterpret_cast<const char *>(xmlData), xmlSize);
  if (QuickView::OffscreenWebView2::NeedsFallback(xmlSv)) {
    if (tryWebViewFallback()) {
      return S_OK;
    }
    // Never fall back to Direct2D when <mask>, <filter>, or <pattern> is present:
    // D2D ignores them and draws garbled/black output (e.g. gemini.svg, 222.svg).
    if (QuickView::OffscreenWebView2::HasD2dBreakingFeatures(xmlSv)) {
      return E_FAIL;
    }
  }

  // 2. Direct2D WARP Hardware Rasterization
  UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
  ComPtr<ID3D11Device> d3dDevice;
  ComPtr<ID3D11DeviceContext> d3dContext;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                 creationFlags, &fl, 1, D3D11_SDK_VERSION,
                                 &d3dDevice, nullptr, &d3dContext);
  if (FAILED(hr))
    return hr;

  D3D11_TEXTURE2D_DESC texDesc = {};
  texDesc.Width = outW;
  texDesc.Height = outH;
  texDesc.MipLevels = 1;
  texDesc.ArraySize = 1;
  texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  texDesc.SampleDesc.Count = 1;
  texDesc.Usage = D3D11_USAGE_DEFAULT;
  texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

  ComPtr<ID3D11Texture2D> renderTex;
  hr = d3dDevice->CreateTexture2D(&texDesc, nullptr, &renderTex);
  if (FAILED(hr))
    return hr;

  ComPtr<IDXGISurface> dxgiSurface;
  hr = renderTex.As(&dxgiSurface);
  if (FAILED(hr))
    return hr;

  D2D1_FACTORY_OPTIONS options = {};
  ComPtr<ID2D1Factory1> d2dFactory;
  hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                         __uuidof(ID2D1Factory1), &options,
                         reinterpret_cast<void **>(d2dFactory.GetAddressOf()));
  if (FAILED(hr))
    return hr;

  ComPtr<IDXGIDevice> dxgiDevice;
  hr = d3dDevice.As(&dxgiDevice);
  if (FAILED(hr))
    return hr;

  ComPtr<ID2D1Device> d2dDevice;
  hr = d2dFactory->CreateDevice(dxgiDevice.Get(), &d2dDevice);
  if (FAILED(hr))
    return hr;

  ComPtr<ID2D1DeviceContext> d2dContext;
  hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
                                      &d2dContext);
  if (FAILED(hr))
    return hr;

  ComPtr<ID2D1DeviceContext5> d2dContext5;
  hr = d2dContext.As(&d2dContext5);
  if (FAILED(hr))
    return hr;

  D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
      D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                        D2D1_ALPHA_MODE_PREMULTIPLIED),
      96.0f, 96.0f);

  ComPtr<ID2D1Bitmap1> targetBitmap;
  hr = d2dContext5->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &targetProps,
                                                &targetBitmap);
  if (FAILED(hr))
    return hr;

  HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, xmlSize);
  if (!hMem)
    return E_OUTOFMEMORY;

  ComPtr<IStream> stream;
  void *mem = GlobalLock(hMem);
  if (!mem) {
    GlobalFree(hMem);
    return E_OUTOFMEMORY;
  }
  memcpy(mem, xmlData, xmlSize);
  GlobalUnlock(hMem);
  hr = CreateStreamOnHGlobal(hMem, TRUE, &stream);
  if (FAILED(hr)) {
    GlobalFree(hMem);
    return hr;
  }

  ComPtr<ID2D1SvgDocument> svgDoc;
  hr = d2dContext5->CreateSvgDocument(stream.Get(), D2D1::SizeF(safeW, safeH),
                                      &svgDoc);
  auto trySanitizedFallback = [&]() -> bool {
    std::string sanitized(reinterpret_cast<const char *>(xmlData), xmlSize);
    bool changed = false;
    auto stripElements = [&](const char *tagName) {
      const std::string openPat = std::string("<") + tagName;
      const std::string closePat = std::string("</") + tagName + ">";
      size_t searchPos = 0;
      for (;;) {
        const size_t start = sanitized.find(openPat, searchPos);
        if (start == std::string::npos)
          break;
        const size_t nextIdx = start + openPat.size();
        if (nextIdx >= sanitized.size() ||
            !(sanitized[nextIdx] == '>' || sanitized[nextIdx] == '/' ||
              std::isspace(static_cast<unsigned char>(sanitized[nextIdx])))) {
          searchPos = nextIdx;
          continue;
        }
        const size_t openEnd = sanitized.find('>', nextIdx);
        if (openEnd == std::string::npos)
          break;
        if (sanitized[openEnd - 1] == '/') {
          sanitized.erase(start, (openEnd + 1) - start);
        } else {
          const size_t closeStart = sanitized.find(closePat, openEnd + 1);
          if (closeStart == std::string::npos)
            break;
          sanitized.erase(start, (closeStart + closePat.size()) - start);
        }
        searchPos = start;
        changed = true;
      }
    };
    stripElements("foreignObject");
    stripElements("style");
    stripElements("marker");

    const size_t svgOpen = sanitized.find("<svg");
    if (svgOpen != std::string::npos) {
      size_t svgClose = sanitized.find('>', svgOpen);
      if (svgClose != std::string::npos) {
        auto replacePctAttr = [&](const char *attrName, float pxVal) {
          const size_t nameLen = strlen(attrName);
          size_t pos = sanitized.find(attrName, svgOpen);
          while (pos != std::string::npos && pos + nameLen + 3 < svgClose) {
            const bool isBoundary =
                (pos > svgOpen) &&
                std::isspace(static_cast<unsigned char>(sanitized[pos - 1]));
            if (isBoundary && sanitized[pos + nameLen] == '=') {
              const char q = sanitized[pos + nameLen + 1];
              if (q == '"' || q == '\'') {
                const size_t valStart = pos + nameLen + 2;
                const size_t valEnd = sanitized.find(q, valStart);
                if (valEnd != std::string::npos && valEnd < svgClose) {
                  std::string_view val(sanitized.data() + valStart, valEnd - valStart);
                  if (val.find('%') != std::string_view::npos) {
                    char buf[32];
                    const int len = snprintf(buf, sizeof(buf), "%.0f", pxVal);
                    if (len > 0) {
                      sanitized.replace(valStart, valEnd - valStart, buf, static_cast<size_t>(len));
                      svgClose = sanitized.find('>', svgOpen);
                      changed = true;
                    }
                  }
                }
                break;
              }
            }
            pos = sanitized.find(attrName, pos + 1);
          }
        };
        replacePctAttr("width", safeW);
        replacePctAttr("height", safeH);
      }
    }

    auto tryCreateFromXml = [&](const std::string &xml) -> bool {
      HGLOBAL hSanMem = GlobalAlloc(GMEM_MOVEABLE, xml.size());
      if (!hSanMem)
        return false;
      void *sanPtr = GlobalLock(hSanMem);
      if (!sanPtr) {
        GlobalFree(hSanMem);
        return false;
      }
      memcpy(sanPtr, xml.data(), xml.size());
      GlobalUnlock(hSanMem);
      ComPtr<IStream> sanStream;
      if (FAILED(CreateStreamOnHGlobal(hSanMem, TRUE, &sanStream))) {
        GlobalFree(hSanMem);
        return false;
      }
      svgDoc.Reset();
      return SUCCEEDED(d2dContext5->CreateSvgDocument(
                 sanStream.Get(), D2D1::SizeF(safeW, safeH), &svgDoc)) &&
             svgDoc != nullptr;
    };

    if (changed && tryCreateFromXml(sanitized))
      return true;

    // Stage 2: strip inline style="" and marker-* attributes for stubborn Mermaid SVGs
    bool stage2Changed = false;
    auto stripAttr = [&](const char *attrName) {
      const size_t nameLen = strlen(attrName);
      size_t pos = 0;
      while ((pos = sanitized.find(attrName, pos)) != std::string::npos) {
        const bool isBoundary =
            (pos > 0) &&
            std::isspace(static_cast<unsigned char>(sanitized[pos - 1]));
        if (isBoundary && pos + nameLen + 2 < sanitized.size() &&
            sanitized[pos + nameLen] == '=') {
          const char q = sanitized[pos + nameLen + 1];
          if (q == '"' || q == '\'') {
            const size_t valEnd = sanitized.find(q, pos + nameLen + 2);
            if (valEnd != std::string::npos) {
              sanitized.erase(pos - 1, (valEnd + 1) - (pos - 1));
              stage2Changed = true;
              continue;
            }
          }
        }
        pos += nameLen;
      }
    };
    stripAttr("style");
    stripAttr("marker-end");
    stripAttr("marker-start");
    stripAttr("marker-mid");
    return stage2Changed && tryCreateFromXml(sanitized);
  };
  if (FAILED(hr)) {
    // Direct2D SVG creation failed - fallback to WebView2 offscreen rasterizer (once max)
    if (tryWebViewFallback()) {
      return S_OK;
    }
    if (!trySanitizedFallback()) {
      return hr;
    }
    hr = S_OK;
  }

  auto applySvgTransform = [&]() {
    if (hasCrop) {
      // True Vector Sub-Region: Translate to crop origin, then scale to target dimensions
      d2dContext5->SetTransform(
          D2D1::Matrix3x2F::Translation(-cropX, -cropY) *
          D2D1::Matrix3x2F::Scale((float)outW / renderW, (float)outH / renderH));
    } else {
      d2dContext5->SetTransform(
          D2D1::Matrix3x2F::Scale((float)outW / safeW, (float)outH / safeH));
    }
  };

  d2dContext5->SetTarget(targetBitmap.Get());
  d2dContext5->BeginDraw();
  d2dContext5->Clear(D2D1::ColorF(0, 0, 0, 0));
  applySvgTransform();
  d2dContext5->DrawSvgDocument(svgDoc.Get());
  hr = d2dContext5->EndDraw();
  if (FAILED(hr)) {
    // Direct2D SVG drawing failed - fallback to WebView2 offscreen rasterizer (once max)
    if (tryWebViewFallback()) {
      return S_OK;
    }
    if (trySanitizedFallback()) {
      d2dContext5->SetTarget(targetBitmap.Get());
      d2dContext5->BeginDraw();
      d2dContext5->Clear(D2D1::ColorF(0, 0, 0, 0));
      applySvgTransform();
      d2dContext5->DrawSvgDocument(svgDoc.Get());
      hr = d2dContext5->EndDraw();
    }
    if (FAILED(hr)) {
      return hr;
    }
  }

  D3D11_TEXTURE2D_DESC stagingDesc = texDesc;
  stagingDesc.BindFlags = 0;
  stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  stagingDesc.Usage = D3D11_USAGE_STAGING;
  stagingDesc.MiscFlags = 0;

  ComPtr<ID3D11Texture2D> stagingTex;
  hr = d3dDevice->CreateTexture2D(&stagingDesc, nullptr, &stagingTex);
  if (FAILED(hr))
    return hr;

  d3dContext->CopyResource(stagingTex.Get(), renderTex.Get());

  D3D11_MAPPED_SUBRESOURCE mapped = {};
  hr = d3dContext->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr))
    return hr;

  pData->width = (int)outW;
  pData->height = (int)outH;
  pData->stride = CalculateAlignedStride((int)outW, 4);
  pData->pixels.resize((size_t)pData->stride * outH);

  for (UINT y = 0; y < outH; ++y) {
    memcpy(pData->pixels.data() + (size_t)y * pData->stride,
           static_cast<const uint8_t *>(mapped.pData) +
               (size_t)y * mapped.RowPitch,
           outW * 4);
  }

  d3dContext->Unmap(stagingTex.Get(), 0);
  pData->isValid = true;
  pData->isBlurry = false;
  return S_OK;
}

static HRESULT RasterizeSvgThumbnail(const std::vector<uint8_t> &xmlData,
                                     float viewBoxW, float viewBoxH,
                                     int targetSize,
                                     CImageLoader::ThumbData *pData,
                                     bool allowWebViewFallback = true) {
  if (xmlData.empty()) return E_INVALIDARG;
  return CImageLoader::RasterizeSvgToPixels(xmlData.data(), xmlData.size(), viewBoxW, viewBoxH, targetSize, pData,
                                            0.0f, 0.0f, 0.0f, 0.0f, 1.0f, allowWebViewFallback);
}

#if defined(__clang__)
__attribute__((minsize))
#endif
static bool ReadPrefixBytesFromFile(LPCWSTR filePath, DWORD maxBytes,
                                    std::vector<uint8_t> &out) {
  out.clear();
  if (!filePath || !filePath[0] || maxBytes == 0)
    return false;
  HANDLE hFile = CreateFileW(
      filePath, GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return false;
  out.resize(maxBytes);
  DWORD total = 0;
  while (total < maxBytes) {
    DWORD chunk = 0;
    if (!ReadFile(hFile, out.data() + total, maxBytes - total, &chunk, nullptr)) {
      CloseHandle(hFile);
      out.clear();
      return false;
    }
    if (chunk == 0)
      break;
    total += chunk;
  }
  CloseHandle(hFile);
  out.resize(total);
  return total > 0;
}

#if defined(__clang__)
__attribute__((minsize))
#endif
static HRESULT LoadThumbPNG_Streaming(LPCWSTR filePath, int targetSize,
                                      CImageLoader::ThumbData *pData,
                                      CImageLoader::CancelPredicate checkCancel) {
  if (!filePath || !pData)
    return E_INVALIDARG;
  HANDLE hFileRaw = CreateFileW(
      filePath, GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (hFileRaw == INVALID_HANDLE_VALUE)
    return E_FAIL;

  struct HandleGuard {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~HandleGuard() {
      if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    }
  } hg{hFileRaw};

  auto readExact = [&](void *dst, DWORD bytes) -> bool {
    uint8_t *p = static_cast<uint8_t *>(dst);
    DWORD done = 0;
    while (done < bytes) {
      DWORD got = 0;
      if (!ReadFile(hg.h, p + done, bytes - done, &got, nullptr) || got == 0)
        return false;
      done += got;
    }
    return true;
  };
  auto readBE32 = [](const uint8_t *b) -> uint32_t {
    return (static_cast<uint32_t>(b[0]) << 24) |
           (static_cast<uint32_t>(b[1]) << 16) |
           (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
  };

  LARGE_INTEGER liSize{};
  GetFileSizeEx(hg.h, &liSize);
  const uint64_t fileSize =
      (liSize.QuadPart > 0) ? static_cast<uint64_t>(liSize.QuadPart) : 0ULL;
  // Reject oversized PNG payloads before allocating zlib inflate state or scanlines.
  if (fileSize > 256ULL * 1024ULL * 1024ULL)
    return E_FAIL;

  uint8_t sig[8]{};
  if (!readExact(sig, 8))
    return E_FAIL;
  static constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47,
                                         0x0D, 0x0A, 0x1A, 0x0A};
  if (memcmp(sig, kPngSig, 8) != 0)
    return E_FAIL;

  bool haveIhdr = false;
  uint32_t width = 0, height = 0;
  uint8_t bitDepth = 0, colorType = 0, compression = 0, filterMethod = 0,
          interlace = 0;
  uint32_t channels = 0;
  uint32_t bytesPerPixel = 0;
  size_t rawRowBytes = 0;
  int dstW = 0, dstH = 0;

  std::vector<uint8_t> palette(256u * 3u, 0);
  uint32_t paletteEntries = 0;
  std::vector<uint8_t> paletteAlpha(256u, 255);
  bool hasTrnsKey = false;
  uint16_t trnsKeyR = 0, trnsKeyG = 0, trnsKeyB = 0;

  std::vector<uint32_t> srcXBounds;
  std::vector<uint32_t> srcYBounds;
  std::vector<uint64_t> rowAccum;
  std::vector<uint8_t> outPixels;
  std::vector<uint8_t> rawRow;
  std::vector<uint8_t> prevRow;
  std::vector<uint8_t> currRow;

  struct ZGuard {
    z_stream strm{};
    bool active = false;
    ~ZGuard() {
      if (active)
        inflateEnd(&strm);
    }
  } zg;

  size_t rowPos = 0;
  uint32_t curRow = 0;
  int nextDy = 0;
  bool streamEnded = false;
  std::vector<uint8_t> inBuf(131072);

  for (;;) {
    if (checkCancel && checkCancel())
      return E_ABORT;

    uint8_t chunkHdr[8]{};
    if (!readExact(chunkHdr, 8))
      break;
    const uint32_t chunkLen = readBE32(chunkHdr);
    const uint32_t chunkType = readBE32(chunkHdr + 4);

    constexpr uint32_t kIHDR = 0x49484452u;
    constexpr uint32_t kPLTE = 0x504C5445u;
    constexpr uint32_t kTRNS = 0x74524E53u;
    constexpr uint32_t kIDAT = 0x49444154u;
    constexpr uint32_t kIEND = 0x49454E44u;

    if (chunkType == kIHDR) {
      if (haveIhdr || chunkLen < 13 || chunkLen > 64)
        return E_FAIL;
      uint8_t ihdr[64]{};
      if (!readExact(ihdr, chunkLen))
        return E_FAIL;
      uint8_t crc[4]{};
      if (!readExact(crc, 4))
        return E_FAIL;

      width = readBE32(ihdr);
      height = readBE32(ihdr + 4);
      bitDepth = ihdr[8];
      colorType = ihdr[9];
      compression = ihdr[10];
      filterMethod = ihdr[11];
      interlace = ihdr[12];
      if (width == 0 || height == 0 || width > 250000u || height > 250000u)
        return E_FAIL;
      if (compression != 0 || filterMethod != 0 || interlace != 0)
        return E_NOTIMPL;
      if (bitDepth != 8 && bitDepth != 16)
        return E_NOTIMPL;
      if (colorType == 0)
        channels = 1;
      else if (colorType == 2)
        channels = 3;
      else if (colorType == 3 && bitDepth == 8)
        channels = 1;
      else if (colorType == 4)
        channels = 2;
      else if (colorType == 6)
        channels = 4;
      else
        return E_NOTIMPL;

      bytesPerPixel = channels * (bitDepth == 16 ? 2u : 1u);
      const uint64_t rawImageBytes =
          static_cast<uint64_t>(width) * static_cast<uint64_t>(height) *
          static_cast<uint64_t>(bytesPerPixel);
      if (rawImageBytes > 512ULL * 1024ULL * 1024ULL)
        return E_FAIL;
      const uint64_t rowBytes64 =
          1ULL + static_cast<uint64_t>(width) * bytesPerPixel;
      if (rowBytes64 > 16ULL * 1024ULL * 1024ULL)
        return E_FAIL;
      rawRowBytes = static_cast<size_t>(rowBytes64);

      const int req = (targetSize > 0) ? targetSize : 256;
      const double scale = (std::min)(
          1.0, (std::min)(static_cast<double>(req) / width,
                          static_cast<double>(req) / height));
      dstW = (std::max)(1, static_cast<int>(width * scale + 0.5));
      dstH = (std::max)(1, static_cast<int>(height * scale + 0.5));
      if (width <= static_cast<uint32_t>(req) &&
          height <= static_cast<uint32_t>(req)) {
        dstW = static_cast<int>(width);
        dstH = static_cast<int>(height);
      }
      srcXBounds.resize(static_cast<size_t>(dstW) + 1u);
      srcYBounds.resize(static_cast<size_t>(dstH) + 1u);
      for (int dx = 0; dx <= dstW; ++dx) {
        srcXBounds[static_cast<size_t>(dx)] = static_cast<uint32_t>(
            (static_cast<uint64_t>(dx) * width) / dstW);
      }
      for (int dy = 0; dy <= dstH; ++dy) {
        srcYBounds[static_cast<size_t>(dy)] = static_cast<uint32_t>(
            (static_cast<uint64_t>(dy) * height) / dstH);
      }
      rowAccum.assign(static_cast<size_t>(dstW) * 4u, 0ULL);
      outPixels.assign(static_cast<size_t>(dstW) * dstH * 4u, 0);
      rawRow.assign(rawRowBytes, 0);
      prevRow.assign(rawRowBytes - 1, 0);
      currRow.assign(rawRowBytes - 1, 0);

      if (inflateInit(&zg.strm) != Z_OK)
        return E_FAIL;
      zg.active = true;
      haveIhdr = true;
    } else if (chunkType == kPLTE && haveIhdr && chunkLen <= 768 &&
               (chunkLen % 3) == 0) {
      if (chunkLen > 0 && !readExact(palette.data(), chunkLen))
        return E_FAIL;
      paletteEntries = chunkLen / 3u;
      uint8_t crc[4]{};
      if (!readExact(crc, 4))
        return E_FAIL;
    } else if (chunkType == kTRNS && haveIhdr && chunkLen <= 256) {
      uint8_t tbuf[256]{};
      if (chunkLen > 0 && !readExact(tbuf, chunkLen))
        return E_FAIL;
      uint8_t crc[4]{};
      if (!readExact(crc, 4))
        return E_FAIL;
      if (colorType == 3) {
        for (uint32_t i = 0; i < chunkLen; ++i)
          paletteAlpha[i] = tbuf[i];
      } else if (colorType == 0 && chunkLen >= 2) {
        hasTrnsKey = true;
        trnsKeyR = static_cast<uint16_t>((tbuf[0] << 8) | tbuf[1]);
      } else if (colorType == 2 && chunkLen >= 6) {
        hasTrnsKey = true;
        trnsKeyR = static_cast<uint16_t>((tbuf[0] << 8) | tbuf[1]);
        trnsKeyG = static_cast<uint16_t>((tbuf[2] << 8) | tbuf[3]);
        trnsKeyB = static_cast<uint16_t>((tbuf[4] << 8) | tbuf[5]);
      }
    } else if (chunkType == kIDAT && haveIhdr) {
      uint32_t remaining = chunkLen;
      while (remaining > 0 && !streamEnded && nextDy < dstH) {
        const DWORD toRead =
            static_cast<DWORD>((std::min)(remaining, static_cast<uint32_t>(inBuf.size())));
        if (!readExact(inBuf.data(), toRead))
          return E_FAIL;
        remaining -= toRead;

        zg.strm.next_in = inBuf.data();
        zg.strm.avail_in = toRead;
        bool pump = true;
        while (pump && !streamEnded && curRow < height && nextDy < dstH) {
          zg.strm.next_out = rawRow.data() + rowPos;
          zg.strm.avail_out = static_cast<uInt>(rawRowBytes - rowPos);
          const int ret = inflate(&zg.strm, Z_NO_FLUSH);
          if (ret == Z_BUF_ERROR && zg.strm.avail_in == 0)
            break;
          if (ret != Z_OK && ret != Z_STREAM_END)
            return E_FAIL;
          const bool filledRow = (zg.strm.avail_out == 0);
          rowPos = rawRowBytes - zg.strm.avail_out;
          if (rowPos == rawRowBytes) {
            if ((curRow & 15u) == 0u && checkCancel && checkCancel())
              return E_ABORT;

            const uint8_t ftype = rawRow[0];
            if (ftype > 4)
              return E_FAIL;
            const size_t dataBytes = rawRowBytes - 1;
            memcpy(currRow.data(), rawRow.data() + 1, dataBytes);
            if (ftype != 0) {
              ImageLoaderSimd::PngUnfilterRow(
                  ftype, currRow.data(), prevRow.data(), dataBytes,
                  static_cast<int>(bytesPerPixel));
            }
            const uint8_t *dst = currRow.data();

            // Premultiplied box-filter accumulation across each destination pixel cell
            // to eliminate aliasing jaggies and alpha fringing on large transparent PNGs.
            if (nextDy < dstH) {
              const uint32_t y0 = srcYBounds[static_cast<size_t>(nextDy)];
              const uint32_t y1 = (std::max)(y0 + 1u, srcYBounds[static_cast<size_t>(nextDy) + 1u]);
              if (curRow >= y0 && curRow < y1) {
                const size_t step16 = (bitDepth == 16) ? 2u : 1u;
                for (int dx = 0; dx < dstW; ++dx) {
                  const uint32_t x0 = srcXBounds[static_cast<size_t>(dx)];
                  const uint32_t x1 = (std::max)(x0 + 1u, srcXBounds[static_cast<size_t>(dx) + 1u]);
                  uint64_t sb = 0, sg = 0, sr = 0, sa = 0;
                  for (uint32_t sx = x0; sx < x1; ++sx) {
                    const uint8_t *px = dst + static_cast<size_t>(sx) * bytesPerPixel;
                    uint8_t r = 0, g = 0, b = 0, a = 255;
                    if (colorType == 0) {
                      r = g = b = px[0];
                      if (hasTrnsKey) {
                        const uint16_t v =
                            (bitDepth == 16)
                                ? static_cast<uint16_t>((px[0] << 8) | px[1])
                                : static_cast<uint16_t>(px[0]);
                        if (v == trnsKeyR)
                          a = 0;
                      }
                    } else if (colorType == 2) {
                      r = px[0];
                      g = px[1 * step16];
                      b = px[2 * step16];
                      if (hasTrnsKey) {
                        const uint16_t rv =
                            (bitDepth == 16)
                                ? static_cast<uint16_t>((px[0] << 8) | px[1])
                                : static_cast<uint16_t>(px[0]);
                        const uint16_t gv =
                            (bitDepth == 16)
                                ? static_cast<uint16_t>((px[2] << 8) | px[3])
                                : static_cast<uint16_t>(px[1]);
                        const uint16_t bv =
                            (bitDepth == 16)
                                ? static_cast<uint16_t>((px[4] << 8) | px[5])
                                : static_cast<uint16_t>(px[2]);
                        if (rv == trnsKeyR && gv == trnsKeyG && bv == trnsKeyB)
                          a = 0;
                      }
                    } else if (colorType == 3) {
                      const uint8_t idx = px[0];
                      if (idx < paletteEntries) {
                        r = palette[idx * 3u + 0];
                        g = palette[idx * 3u + 1];
                        b = palette[idx * 3u + 2];
                        a = paletteAlpha[idx];
                      } else {
                        a = 0;
                      }
                    } else if (colorType == 4) {
                      r = g = b = px[0];
                      a = px[1 * step16];
                    } else if (colorType == 6) {
                      r = px[0];
                      g = px[1 * step16];
                      b = px[2 * step16];
                      a = px[3 * step16];
                    }
                    if (a < 255) {
                      b = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
                      g = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
                      r = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
                    }
                    sb += b;
                    sg += g;
                    sr += r;
                    sa += a;
                  }
                  uint64_t *acc = rowAccum.data() + static_cast<size_t>(dx) * 4u;
                  acc[0] += sb;
                  acc[1] += sg;
                  acc[2] += sr;
                  acc[3] += sa;
                }
                if (curRow + 1u == y1) {
                  uint8_t *outRow =
                      outPixels.data() + static_cast<size_t>(nextDy) * dstW * 4u;
                  const uint64_t yCount = static_cast<uint64_t>(y1 - y0);
                  for (int dx = 0; dx < dstW; ++dx) {
                    const uint32_t x0 = srcXBounds[static_cast<size_t>(dx)];
                    const uint32_t x1 = (std::max)(x0 + 1u, srcXBounds[static_cast<size_t>(dx) + 1u]);
                    const uint64_t totalCount = yCount * static_cast<uint64_t>(x1 - x0);
                    const uint64_t half = totalCount >> 1u;
                    uint64_t *acc = rowAccum.data() + static_cast<size_t>(dx) * 4u;
                    uint8_t *outPx = outRow + static_cast<size_t>(dx) * 4u;
                    outPx[0] = static_cast<uint8_t>((acc[0] + half) / totalCount);
                    outPx[1] = static_cast<uint8_t>((acc[1] + half) / totalCount);
                    outPx[2] = static_cast<uint8_t>((acc[2] + half) / totalCount);
                    outPx[3] = static_cast<uint8_t>((acc[3] + half) / totalCount);
                    acc[0] = acc[1] = acc[2] = acc[3] = 0ULL;
                  }
                  ++nextDy;
                }
              }
            }

            prevRow.swap(currRow);
            rowPos = 0;
            ++curRow;
          }
          if (ret == Z_STREAM_END) {
            streamEnded = true;
            break;
          }
          pump = (zg.strm.avail_in > 0 || filledRow) && (ret == Z_OK);
        }
      }
      if (nextDy >= dstH || streamEnded)
        break;
      uint8_t crc[4]{};
      if (!readExact(crc, 4))
        break;
    } else if (chunkType == kIEND) {
      break;
    } else {
      LARGE_INTEGER dist{};
      dist.QuadPart = static_cast<LONGLONG>(chunkLen) + 4LL;
      if (!SetFilePointerEx(hg.h, dist, nullptr, FILE_CURRENT))
        return E_FAIL;
    }
  }

  if (!haveIhdr || nextDy < dstH)
    return E_FAIL;

  pData->pixels = std::move(outPixels);
  pData->width = dstW;
  pData->height = dstH;
  pData->stride = dstW * 4;
  pData->origWidth = static_cast<int>(width);
  pData->origHeight = static_cast<int>(height);
  pData->fileSize = fileSize;
  pData->isValid = true;
  pData->isPremultiplied = true;
  pData->isBlurry =
      (dstW < static_cast<int>(width) || dstH < static_cast<int>(height));
  pData->loaderName = L"Streaming PNG";
  return S_OK;
}

#if defined(__clang__)
__attribute__((minsize))
#endif
HRESULT CImageLoader::ExtractRawThumbViaLibRaw(LPCWSTR filePath, int targetSize,
                                               ThumbData *pData) {
  if (!filePath || !filePath[0] || !pData)
    return E_INVALIDARG;
  std::unique_ptr<LibRaw> rawPtr(new (std::nothrow) LibRaw());
  if (!rawPtr)
    return E_OUTOFMEMORY;
  if (rawPtr->open_file(filePath) != LIBRAW_SUCCESS)
    return E_FAIL;
  if (rawPtr->unpack_thumb() != LIBRAW_SUCCESS)
    return E_FAIL;
  libraw_processed_image_t *thumb = rawPtr->dcraw_make_mem_thumb();
  if (!thumb)
    return E_FAIL;

  auto mapFlipToExif = [](int flip) -> int {
    switch (flip) {
    case 3:
      return 3;
    case 5:
      return 8;
    case 6:
      return 6;
    default:
      return 1;
    }
  };
  const int exifOrient = mapFlipToExif(rawPtr->imgdata.sizes.flip);
  const int rawW = static_cast<int>(rawPtr->imgdata.sizes.raw_width);
  const int rawH = static_cast<int>(rawPtr->imgdata.sizes.raw_height);

  HRESULT hr = E_FAIL;
  if (thumb->type == LIBRAW_IMAGE_JPEG && thumb->data_size > 0) {
    hr = LoadThumbJPEGFromMemory(reinterpret_cast<const uint8_t *>(thumb->data),
                                 thumb->data_size, targetSize, pData);
    if (SUCCEEDED(hr) && pData->isValid) {
      if (exifOrient > 1 &&
          ReadJpegExifOrientation(reinterpret_cast<const uint8_t *>(thumb->data),
                                  thumb->data_size) <= 1) {
        ApplyOrientationToThumbData(pData, exifOrient);
      }
      DownscaleThumbDataIfNeeded(pData, targetSize);
      if (rawW > 0 && rawH > 0) {
        const bool rot90 = (exifOrient >= 5 && exifOrient <= 8);
        pData->origWidth = rot90 ? rawH : rawW;
        pData->origHeight = rot90 ? rawW : rawH;
      }
      pData->loaderName = L"LibRaw Thumb";
      pData->isPremultiplied = false;
    }
  } else if (thumb->type == LIBRAW_IMAGE_BITMAP && thumb->bits == 8 &&
             thumb->colors == 3 && thumb->width > 0 && thumb->height > 0) {
    const int w = thumb->width;
    const int h = thumb->height;
    const int stride = w * 4;
    pData->width = w;
    pData->height = h;
    pData->stride = stride;
    pData->pixels.resize(static_cast<size_t>(stride) * h);
    ImageLoaderSimd::ConvertRGBToBGRA(
        reinterpret_cast<const uint8_t *>(thumb->data), pData->pixels.data(), w,
        h, stride);
    pData->isValid = true;
    pData->isPremultiplied = true;
    if (exifOrient > 1) {
      ApplyOrientationToThumbData(pData, exifOrient);
    }
    DownscaleThumbDataIfNeeded(pData, targetSize);
    const bool rot90 = (exifOrient >= 5 && exifOrient <= 8);
    pData->origWidth = rawW > 0 ? (rot90 ? rawH : rawW) : pData->width;
    pData->origHeight = rawH > 0 ? (rot90 ? rawW : rawH) : pData->height;
    pData->loaderName = L"LibRaw ThumbBmp";
    hr = S_OK;
  }
  rawPtr->dcraw_clear_mem(thumb);
  return hr;
}

HRESULT CImageLoader::LoadThumbnailFromMappedBuffer(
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
    CancelPredicate checkCancel) {
  if (!pData)
    return E_INVALIDARG;

  auto tryEmbeddedPreview = [&](const wchar_t *loaderName,
                                auto extractor) -> bool {
    if (!mappedData || mappedSize == 0)
      return false;
    PreviewExtractor::ExtractedData exData;
    if (!extractor(mappedData, mappedSize, exData) || !exData.IsValid()) {
      return false;
    }
    if (FAILED(LoadThumbJPEGFromMemory(exData.pData, exData.size, targetSize,
                                       pData)) ||
        !pData->isValid) {
      return false;
    }
    PopulateThumbOriginalInfo(headerInfo, static_cast<uint64_t>(mappedSize),
                              pData);
    const int embeddedOri = ReadJpegExifOrientation(exData.pData, exData.size);
    if (embeddedOri <= 1 && headerInfo.exifOrientation >= 2 &&
        headerInfo.exifOrientation <= 8) {
      ApplyOrientationToThumbData(pData, headerInfo.exifOrientation);
    }
    pData->loaderName = loaderName;
    pData->isBlurry = false;
    pData->isPremultiplied = false;
    return true;
  };

  if (format == L"RAW" &&
      tryEmbeddedPreview(L"RAW Preview", PreviewExtractor::ExtractFromRAW)) {
    return S_OK;
  }
  if (format == L"RAW" && filePathOrNull &&
      SUCCEEDED(ExtractRawThumbViaLibRaw(filePathOrNull, targetSize, pData)) &&
      pData->isValid) {
    if (pData->fileSize == 0)
      pData->fileSize = fallbackFileSize;
    return S_OK;
  }
  if (format == L"TIFF" &&
      tryEmbeddedPreview(L"TIFF Preview", PreviewExtractor::ExtractFromTIFF)) {
    return S_OK;
  }
  if (format == L"TIFF" && mappedData && mappedSize > 0 &&
      (mappedSize > 8ULL * 1024ULL * 1024ULL ||
       static_cast<uint64_t>(headerInfo.width) *
               static_cast<uint64_t>(headerInfo.height) >
           16000000ULL)) {
    HRESULT hrTiff = QuickView::MiniTiff::LoadThumbnailSampled(
        mappedData, mappedSize, targetSize, pData, checkCancel);
    if (hrTiff == E_ABORT)
      return E_ABORT;
    if (SUCCEEDED(hrTiff) && pData->isValid) {
      DownscaleThumbDataIfNeeded(pData, targetSize);
      PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
      return S_OK;
    }
  }
  if ((format == L"HEIC" || pathLower.ends_with(L".heic") ||
       pathLower.ends_with(L".heif") || pathLower.ends_with(L".hif"))) {
    if (tryEmbeddedPreview(L"HEIC Preview", PreviewExtractor::ExtractFromHEIC)) {
      return S_OK;
    }
    // Circuit breaker: reject giant HEICs (>64 MP) without embedded preview before WIC HEIF
    // explodes commit memory (e.g. 122 MP tiled HEIC consumes >12 GB in WIC).
    if (ExceedsThumbFullFrameBudget(headerInfo.width, headerInfo.height, 4u)) {
      return E_FAIL;
    }
  }
  if ((format == L"PSD" || pathLower.ends_with(L".psb")) &&
      tryEmbeddedPreview(L"PSD Preview", PreviewExtractor::ExtractFromPSD)) {
    return S_OK;
  }
  if (format == L"EPS" && mappedData && mappedSize > 0) {
    QuickView::EpsPreview::ExtractedPreview epsPrev;
    if (QuickView::EpsPreview::ExtractPreview(mappedData, mappedSize, epsPrev)) {
      if (epsPrev.kind == QuickView::EpsPreview::PreviewKind::Tiff) {
        if (SUCCEEDED(LoadThumbnailFromMemory(mappedData + epsPrev.offset, epsPrev.length,
                                              L"preview.tif", targetSize, pData, allowSlow, checkCancel)) &&
            pData->isValid) {
          if (fallbackFileSize > 0) pData->fileSize = fallbackFileSize;
          pData->loaderName = L"EPS Preview (TIFF)";
          return S_OK;
        }
      } else if (epsPrev.kind == QuickView::EpsPreview::PreviewKind::Wmf) {
        if (SUCCEEDED(LoadThumbnailFromMemory(mappedData + epsPrev.offset, epsPrev.length,
                                              L"preview.wmf", targetSize, pData, allowSlow, checkCancel)) &&
            pData->isValid) {
          if (fallbackFileSize > 0) pData->fileSize = fallbackFileSize;
          pData->loaderName = L"EPS Preview (WMF)";
          return S_OK;
        }
      } else if (epsPrev.kind == QuickView::EpsPreview::PreviewKind::XmpJpeg) {
        std::vector<uint8_t> jpegBuf;
        if (QuickView::EpsPreview::DecodeXmpJpegBytes(mappedData, mappedSize, epsPrev, jpegBuf) &&
            SUCCEEDED(LoadThumbJPEGFromMemory(jpegBuf.data(), jpegBuf.size(), targetSize, pData)) &&
            pData->isValid) {
          DownscaleThumbDataIfNeeded(pData, targetSize);
          if (fallbackFileSize > 0) pData->fileSize = fallbackFileSize;
          pData->loaderName = L"EPS Preview (XMP JPEG)";
          return S_OK;
        }
      } else if (epsPrev.kind == QuickView::EpsPreview::PreviewKind::Epsi) {
        QuickView::RawImageFrame epsiFrame;
        if (SUCCEEDED(QuickView::EpsPreview::DecodeEpsiToFrame(mappedData, mappedSize, epsPrev, epsiFrame)) &&
            epsiFrame.pixels && epsiFrame.width > 0 && epsiFrame.height > 0) {
          pData->width = epsiFrame.width;
          pData->height = epsiFrame.height;
          pData->stride = epsiFrame.stride;
          pData->pixels.assign(epsiFrame.pixels,
                               epsiFrame.pixels + static_cast<size_t>(epsiFrame.stride) * epsiFrame.height);
          pData->origWidth = epsiFrame.width;
          pData->origHeight = epsiFrame.height;
          pData->fileSize = fallbackFileSize > 0 ? fallbackFileSize : mappedSize;
          pData->loaderName = L"EPS Preview (EPSI)";
          pData->isValid = true;
          pData->isPremultiplied = true;
          DownscaleThumbDataIfNeeded(pData, targetSize);
          return S_OK;
        }
      }
    }
    return E_FAIL;
  }

  if ((format == L"AVIF" || format == L"HEIC" ||
       pathLower.ends_with(L".avif") || pathLower.ends_with(L".avifs") ||
       pathLower.ends_with(L".heic") || pathLower.ends_with(L".heif") ||
       pathLower.ends_with(L".hif")) &&
      mappedData && mappedSize > 0) {
    CImageLoader::ImageMetadata meta;
    HRESULT hr = CImageLoader::LoadThumbAVIF_Proxy(mappedData, mappedSize, targetSize, pData,
                                                   allowSlow, &meta);
    if (SUCCEEDED(hr) && pData->isValid) {
      DownscaleThumbDataIfNeeded(pData, targetSize);
      if (meta.Width > 0 && meta.Height > 0) {
        pData->origWidth = meta.Width;
        pData->origHeight = meta.Height;
      }
      pData->fileSize =
          meta.FileSize > 0 ? meta.FileSize : static_cast<uint64_t>(mappedSize);
      pData->loaderName = format == L"HEIC" ? L"libavif/HEIF" : L"libavif";
      pData->isPremultiplied = true;
      return S_OK;
    }
  }

  if ((format == L"JXL" || pathLower.ends_with(L".jxl")) && mappedData &&
      mappedSize > 0) {
    CImageLoader::ImageMetadata meta;
    // Try safe 1:8 DC / preview extraction first; never allocate multi-GB full frames.
    HRESULT hr = CImageLoader::LoadThumbJXL_DC(mappedData, mappedSize, pData, &meta,
                                               false, false, checkCancel);
    if (hr == E_ABORT)
      return E_ABORT;
    if (SUCCEEDED(hr) && pData->isValid) {
      const bool isFakeThumb =
          pData->width <= 1 && pData->height <= 1 &&
          pData->pixels.size() == 4 &&
          std::all_of(pData->pixels.begin(), pData->pixels.end(),
                      [](uint8_t v) { return v == 0; });
      if (isFakeThumb || pData->loaderName.contains(L"Fake Base")) {
        pData->isValid = false;
        pData->pixels.clear();
        hr = E_FAIL;
      }
    }
    const uint32_t jxlW = (headerInfo.width > 0)
        ? static_cast<uint32_t>(headerInfo.width)
        : static_cast<uint32_t>(meta.Width);
    const uint32_t jxlH = (headerInfo.height > 0)
        ? static_cast<uint32_t>(headerInfo.height)
        : static_cast<uint32_t>(meta.Height);
    const bool jxlWithinBudget = !ExceedsThumbFullFrameBudget(jxlW, jxlH, 8u);
    if (SUCCEEDED(hr) && pData->isValid) {
      const int origMax = (std::max)(static_cast<int>(meta.Width),
                                     static_cast<int>(meta.Height));
      const int dcMax = (std::max)(pData->width, pData->height);
      const int minDesired = (std::min)(targetSize > 0 ? targetSize : 256, 256);
      if (allowSlow && jxlWithinBudget && origMax >= minDesired && dcMax < minDesired) {
        ThumbData sampled;
        CImageLoader::ImageMetadata sampledMeta;
        if (SUCCEEDED(LoadThumbJXL_Sampled(mappedData, mappedSize, targetSize,
                                           &sampled, &sampledMeta, checkCancel)) &&
            sampled.isValid) {
          *pData = std::move(sampled);
          pData->isPremultiplied = true;
          PopulateThumbOriginalInfo(headerInfo, static_cast<uint64_t>(mappedSize),
                                    pData);
          return S_OK;
        }
      }

      DownscaleThumbDataIfNeeded(pData, targetSize);
      if (meta.Width > 0 && meta.Height > 0) {
        pData->origWidth = meta.Width;
        pData->origHeight = meta.Height;
      }
      pData->isPremultiplied = true;
      PopulateThumbOriginalInfo(headerInfo, static_cast<uint64_t>(mappedSize),
                                pData);
      return S_OK;
    }
    if (allowSlow && jxlWithinBudget) {
      pData->isValid = false;
      pData->pixels.clear();
      hr = LoadThumbJXL_Sampled(mappedData, mappedSize, targetSize, pData,
                                &meta, checkCancel);
      if (hr == E_ABORT)
        return E_ABORT;
      if (SUCCEEDED(hr) && pData->isValid) {
        pData->isPremultiplied = true;
        PopulateThumbOriginalInfo(headerInfo, static_cast<uint64_t>(mappedSize),
                                  pData);
        return S_OK;
      }
    }
    return E_FAIL;
  }

  if (format == L"SVG") {
    using namespace QuickView;
    if (filePathOrNull) {
      std::unique_ptr<RawImageFrame> pFrame(new (std::nothrow) RawImageFrame());
      if (!pFrame)
        return E_OUTOFMEMORY;

      HRESULT hr = LoadToFrame(filePathOrNull, pFrame.get(), nullptr, targetSize,
                               targetSize, &pData->loaderName, {}, {});
      if (SUCCEEDED(hr) && pFrame->svg &&
          (pFrame->IsSvg() || pFrame->IsWebView())) {
        // Complex SVG (WebView): CapturePreview via shared/STA offscreen WebView2.
        if (pFrame->IsWebView()) {
          // Prefer unmodified raw XML when available (non-gzipped) so CSS/styles stay intact.
          std::vector<uint8_t> rawSvgVec;
          const std::vector<uint8_t> *webXml = &pFrame->svg->xmlData;
          if (mappedData && mappedSize > 0 &&
              !(mappedSize >= 2 && mappedData[0] == 0x1F && mappedData[1] == 0x8B)) {
            rawSvgVec.assign(mappedData, mappedData + mappedSize);
            webXml = &rawSvgVec;
          }
          hr = WebViewThumbService::Instance().RasterizeSvgToThumb(
              *webXml, pFrame->svg->viewBoxW, pFrame->svg->viewBoxH,
              targetSize, pData, false, 6000u);
          if (FAILED(hr) || !pData->isValid) {
            pData->isValid = false;
            pData->pixels.clear();
            const std::string_view sv(reinterpret_cast<const char *>(webXml->data()), webXml->size());
            if (QuickView::OffscreenWebView2::HasD2dBreakingFeatures(sv)) {
              return E_FAIL;
            }
            hr = RasterizeSvgThumbnail(*webXml, pFrame->svg->viewBoxW,
                                       pFrame->svg->viewBoxH, targetSize, pData, false);
          }
        } else {
          hr = RasterizeSvgThumbnail(pFrame->svg->xmlData, pFrame->svg->viewBoxW,
                                     pFrame->svg->viewBoxH, targetSize, pData, true);
        }
      } else if (SUCCEEDED(hr) && pFrame->pixels && pFrame->width > 0 &&
                 pFrame->height > 0) {
        pData->width = pFrame->width;
        pData->height = pFrame->height;
        pData->stride = pFrame->stride;
        pData->pixels.resize(static_cast<size_t>(pFrame->stride) *
                             pFrame->height);
        memcpy(pData->pixels.data(), pFrame->pixels, pData->pixels.size());
        pData->isValid = true;
        pData->isBlurry = false;
      }
      if (SUCCEEDED(hr) && pData->isValid) {
        pData->isPremultiplied = true;
        PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
        return S_OK;
      }
      pData->isValid = false;
      pData->pixels.clear();
      return E_FAIL;
    }
    if (mappedData && mappedSize > 0) {
      std::vector<uint8_t> inflated;
      const uint8_t *xmlPtr = mappedData;
      size_t xmlLen = mappedSize;
      if (mappedSize >= 2 && mappedData[0] == 0x1F && mappedData[1] == 0x8B) {
        if (!InflateGzip(mappedData, mappedSize, inflated) || inflated.empty()) {
          return E_FAIL;
        }
        xmlPtr = inflated.data();
        xmlLen = inflated.size();
      }
      float svgW = 512.0f, svgH = 512.0f;
      ParseSvgDimensions(std::string_view(reinterpret_cast<const char *>(xmlPtr), xmlLen), svgW, svgH);
      HRESULT hr = CImageLoader::RasterizeSvgToPixels(
          xmlPtr, xmlLen, svgW, svgH, targetSize, pData);
      if (SUCCEEDED(hr) && pData->isValid) {
        pData->origWidth = static_cast<int>(std::lround(svgW));
        pData->origHeight = static_cast<int>(std::lround(svgH));
        pData->loaderName = L"Direct2D SVG";
        pData->isPremultiplied = true;
        PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
        return S_OK;
      }
    }
    return E_FAIL;
  }

  // 1. Unified Codec Dispatch (Primary)
  if (checkCancel && checkCancel())
    return E_ABORT;

  const uint32_t unifiedEstBpp =
      (format == L"AVIF" || format == L"EXR" ||
       format == L"HDR" || format == L"PNG")
          ? 8u
          : 4u;
  const bool headerOverBudget =
      ExceedsThumbFullFrameBudget(headerInfo.width, headerInfo.height, unifiedEstBpp);

  QuickView::Codec::DecodeContext ctx;
  ctx.forcePreview = true;
  ctx.targetWidth = targetSize;
  ctx.targetHeight = targetSize;
  ctx.checkCancel = checkCancel;
  ctx.allowAlignedHeapDetach = true;
  ctx.allocator.ctx = nullptr;
  ctx.allocator.pfn = [](void *, size_t s) -> uint8_t * {
    return static_cast<uint8_t *>(_aligned_malloc(s, 64));
  };
  ctx.freeFunc.ctx = nullptr;
  ctx.freeFunc.pfn = [](void *, uint8_t *p) {
    if (p)
      _aligned_free(p);
  };
  std::wstring loaderName;
  ctx.pLoaderName = &loaderName;

  // Giant JPEGs without EXIF thumbnails can still decode cleanly via TurboJPEG 1/8 DCT scaling.
  if (headerOverBudget &&
      (format == L"JPEG" || pathLower.ends_with(L".jpg") ||
       pathLower.ends_with(L".jpeg") || pathLower.ends_with(L".jpe") ||
       pathLower.ends_with(L".jfif")) &&
      mappedData && mappedSize > 0) {
    if (SUCCEEDED(LoadThumbJPEGFromMemory(mappedData, mappedSize, targetSize, pData)) &&
        pData->isValid) {
      DownscaleThumbDataIfNeeded(pData, targetSize);
      PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
      pData->loaderName = L"TurboJPEG (1/8 Scaled)";
      pData->isPremultiplied = false;
      return S_OK;
    }
  }

  QuickView::Codec::DecodeResult res;
  HRESULT hr = E_FAIL;
  if (!headerOverBudget) {
    if (mappedData && mappedSize > 0) {
      hr = LoadBufferUnified(mappedData, mappedSize, format, ctx, res);
    }
    // LoadBufferUnified does not handle container-based WIC formats like HEIC;
    // fall back to LoadImageUnified (WIC_HEIC::Load) when a file path is available.
    if (FAILED(hr) && filePathOrNull && format == L"HEIC") {
      hr = LoadImageUnified(filePathOrNull, ctx, res);
    } else if (FAILED(hr) && !(mappedData && mappedSize > 0) && filePathOrNull) {
      hr = LoadImageUnified(filePathOrNull, ctx, res);
    }
  }

  const bool unifiedFormatSupported =
      (res.format == QuickView::PixelFormat::BGRA8888 && res.stride >= res.width * 4) ||
      (res.format == QuickView::PixelFormat::R16G16B16A16_UNORM && res.stride >= res.width * 8);
  if (SUCCEEDED(hr) && res.pixels && res.width > 0 && res.height > 0 && unifiedFormatSupported) {
    if (res.format == QuickView::PixelFormat::BGRA8888) {
      const size_t copyBytes =
          static_cast<size_t>(res.stride) * static_cast<size_t>(res.height);
      pData->pixels.resize(copyBytes);
      memcpy(pData->pixels.data(), res.pixels, copyBytes);
      pData->stride = res.stride;
    } else {
      const int dstStride = res.width * 4;
      pData->pixels.resize(static_cast<size_t>(dstStride) * static_cast<size_t>(res.height));
      for (int y = 0; y < res.height; ++y) {
        const uint16_t* srcRow = reinterpret_cast<const uint16_t*>(
            res.pixels + static_cast<size_t>(y) * res.stride);
        uint8_t* dstRow = pData->pixels.data() + static_cast<size_t>(y) * dstStride;
        for (int x = 0; x < res.width; ++x) {
          uint8_t r = static_cast<uint8_t>(srcRow[x * 4 + 0] >> 8);
          uint8_t g = static_cast<uint8_t>(srcRow[x * 4 + 1] >> 8);
          uint8_t b = static_cast<uint8_t>(srcRow[x * 4 + 2] >> 8);
          const uint8_t a = static_cast<uint8_t>(srcRow[x * 4 + 3] >> 8);
          if (a < 255u) {
            b = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
            g = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
            r = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
          }
          dstRow[x * 4 + 0] = b;
          dstRow[x * 4 + 1] = g;
          dstRow[x * 4 + 2] = r;
          dstRow[x * 4 + 3] = a;
        }
      }
      pData->stride = dstStride;
    }
    ctx.freeFunc(res.pixels);
    res.pixels = nullptr;

    pData->width = res.width;
    pData->height = res.height;
    pData->isValid = true;
    pData->isPremultiplied = true;
    pData->loaderName = loaderName.empty() ? L"Unified" : loaderName;

    pData->origWidth =
        (res.metadata.Width > 0) ? res.metadata.Width : res.width;
    pData->origHeight =
        (res.metadata.Height > 0) ? res.metadata.Height : res.height;
    pData->fileSize = res.metadata.FileSize;

    if (pData->fileSize == 0 && filePathOrNull) {
      WIN32_FILE_ATTRIBUTE_DATA fad;
      if (GetFileAttributesExW(filePathOrNull, GetFileExInfoStandard, &fad)) {
        pData->fileSize =
            (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
      }
    }
    PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
    const int exifOri = (res.metadata.ExifOrientation >= 2 && res.metadata.ExifOrientation <= 8)
                            ? res.metadata.ExifOrientation
                            : headerInfo.exifOrientation;
    if (exifOri >= 2 && exifOri <= 8) {
      ApplyOrientationToThumbData(pData, exifOri);
    }
    DownscaleThumbDataIfNeeded(pData, targetSize);
    return S_OK;
  }

  if (res.pixels) {
    ctx.freeFunc(res.pixels);
    res.pixels = nullptr;
  }

  if (hr == E_ABORT)
    return E_ABORT;

  if (!allowSlow)
    return E_FAIL; // Scout gives up

  // 2. Full compatibility fallback through the main loader chain (guarded by 256 MiB pixel budget).
  const uint32_t wicEstBpp =
      (format == L"AVIF" || format == L"EXR" ||
       format == L"HDR" || format == L"PNG")
          ? 8u
          : 4u;
  if (ExceedsThumbFullFrameBudget(headerInfo.width, headerInfo.height, wicEstBpp)) {
    return E_FAIL;
  }

  if (filePathOrNull) {
    ComPtr<IWICBitmap> wicBitmap;
    std::wstring wicLoader;
    HRESULT wicHr = LoadToMemory(filePathOrNull, &wicBitmap, &wicLoader, false, checkCancel,
                                 targetSize, targetSize);
    if (SUCCEEDED(wicHr) && wicBitmap) {
      HRESULT copyHr = CopyWicBitmapToThumbData(m_wicFactory.Get(), wicBitmap.Get(),
                                                targetSize, pData);
      if (SUCCEEDED(copyHr)) {
        pData->loaderName = wicLoader.empty() ? L"WIC Thumbnail" : wicLoader;
        PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
        pData->isBlurry = (pData->origWidth > pData->width ||
                           pData->origHeight > pData->height);
        return S_OK;
      }
    }
  } else if (m_wicFactory && mappedData && mappedSize > 0 && mappedSize <= 0xFFFFFFFFu) {
    ComPtr<IWICStream> wicStream;
    ComPtr<IWICBitmapDecoder> wicDec;
    ComPtr<IWICBitmapFrameDecode> wicFrame;
    if (SUCCEEDED(m_wicFactory->CreateStream(&wicStream)) &&
        SUCCEEDED(wicStream->InitializeFromMemory(const_cast<BYTE*>(mappedData), static_cast<DWORD>(mappedSize))) &&
        SUCCEEDED(m_wicFactory->CreateDecoderFromStream(wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &wicDec)) &&
        SUCCEEDED(wicDec->GetFrame(0, &wicFrame))) {
      UINT origW = 0, origH = 0;
      if (SUCCEEDED(wicFrame->GetSize(&origW, &origH)) && origW > 0 && origH > 0 &&
          origW <= 32768 && origH <= 32768 &&
          !ExceedsThumbFullFrameBudget(origW, origH, wicEstBpp) &&
          SUCCEEDED(CopyWicBitmapToThumbData(m_wicFactory.Get(), wicFrame.Get(),
                                             targetSize, pData))) {
        pData->origWidth = static_cast<int>(origW);
        pData->origHeight = static_cast<int>(origH);
        pData->fileSize = fallbackFileSize;
        pData->loaderName = L"WIC Stream Thumbnail";
        pData->isBlurry = (pData->origWidth > pData->width || pData->origHeight > pData->height);
        return S_OK;
      }
    }
  }

  // Generic QVX FALLBACK Decoder Plugin thumbnail fallback (works for deferred OVERRIDE & native FALLBACK plugins)
  if (allowSlow && QuickView::PluginHost::Instance().HasAnyDecoderPlugins()) {
    auto& pluginHost = QuickView::PluginHost::Instance();
    const wchar_t* hintPath = (filePathOrNull && filePathOrNull[0] != L'\0')
        ? filePathOrNull
        : (!pathLower.empty() ? pathLower.c_str() : nullptr);
    if (hintPath) {
      uint32_t decCaps = 0;
      const std::string pluginId = pluginHost.FindDecoderPluginForPath(
          hintPath, QVX_DECODER_PRIORITY_FALLBACK, &decCaps);
      if (!pluginId.empty()) {
        const uint32_t thumbLong = static_cast<uint32_t>((std::max)(targetSize, 64));
        auto qvxCancelFn = [](void* ud) -> bool {
          const auto* pred = static_cast<const CancelPredicate*>(ud);
          return pred && (*pred)();
        };
        const bool passMem = (!filePathOrNull || filePathOrNull[0] == L'\0') && mappedData && mappedSize > 0;
        QuickView::PluginDecoderResult decRes;
        const int32_t hrDec = pluginHost.DecodePluginPage(
            pluginId, hintPath, 0, thumbLong, /*isThumbnail=*/true,
            /*preferHdrFp16=*/false,
            checkCancel ? static_cast<QVX_CancelPredicate>(qvxCancelFn) : nullptr,
            checkCancel ? const_cast<CancelPredicate*>(&checkCancel) : nullptr,
            decRes,
            passMem ? mappedData : nullptr,
            passMem ? mappedSize : 0);
        if (hrDec == QVX_E_ABORT) return E_ABORT;
        if (hrDec == QVX_E_PASSWORD) return E_ACCESSDENIED;
        if (hrDec == QVX_OK && decRes.pixels && decRes.width > 0 && decRes.height > 0 &&
            (decRes.format == QVX_PIXFMT_BGRA8888 || decRes.format == QVX_PIXFMT_BGRX8888)) {
          pData->width = static_cast<int>(decRes.width);
          pData->height = static_cast<int>(decRes.height);
          pData->stride = static_cast<int>(decRes.stride);
          pData->pixels.assign(decRes.pixels,
                               decRes.pixels + static_cast<size_t>(decRes.stride) * decRes.height);
          pData->origWidth = static_cast<int>(decRes.sourceWidth > 0 ? decRes.sourceWidth : decRes.width);
          pData->origHeight = static_cast<int>(decRes.sourceHeight > 0 ? decRes.sourceHeight : decRes.height);
          pData->fileSize = fallbackFileSize;
          pData->loaderName = decRes.loaderName.empty() ? L"QVX Decoder" : QuickView::Utf8ToWide(decRes.loaderName);
          pData->isValid = true;
          pData->isPremultiplied = decRes.isPremultiplied;
          PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
          DownscaleThumbDataIfNeeded(pData, targetSize);
          return S_OK;
        }
      }
    }
  }

  return E_FAIL;
}

HRESULT CImageLoader::LoadThumbnail(LPCWSTR filePath, int targetSize,
                                    ThumbData *pData, bool allowSlow,
                                    bool skipShellCache,
                                    CancelPredicate checkCancel) {
  if (!filePath || !pData)
    return E_INVALIDARG;
  if (checkCancel && checkCancel())
    return E_ABORT;
  pData->isValid = false;
  pData->fromShellCache = false;
  pData->isPremultiplied = true;
  pData->pixels.clear();

  std::wstring pathStr(filePath);
  const bool isVirtualPath = (pathStr.find(L'|') != std::wstring::npos);
  std::wstring multiHostPath;
  uint32_t multiPageIndex = 0;
  const bool isMultiPageVirtual = isVirtualPath && ResolveMultiPageVirtualPath(filePath, multiHostPath, multiPageIndex);

  auto tryPluginThumbData = [&](const wchar_t* targetPath, uint32_t pageIdx, uint64_t knownFileSize,
                                QVX_DecoderPriority prio, const uint8_t* memBuf, size_t memLen,
                                bool* outPluginMatched = nullptr) -> HRESULT {
    if (outPluginMatched) *outPluginMatched = false;
    if (checkCancel && checkCancel()) return E_ABORT;
    auto& pluginHost = QuickView::PluginHost::Instance();
    if (prio == QVX_DECODER_PRIORITY_OVERRIDE && !pluginHost.HasOverrideDecoderPlugins()) return E_NOTIMPL;
    if (!pluginHost.HasAnyDecoderPlugins()) return E_NOTIMPL;

    uint32_t decCaps = 0;
    const std::string pluginId = pluginHost.FindDecoderPluginForPath(targetPath, prio, &decCaps);
    if (pluginId.empty()) return E_NOTIMPL;
    if (outPluginMatched) *outPluginMatched = true;

    const uint32_t thumbLong = static_cast<uint32_t>((std::max)(targetSize, 64));
    auto qvxCancelFn = [](void* ud) -> bool {
      const auto* pred = static_cast<const CancelPredicate*>(ud);
      return pred && (*pred)();
    };
    QuickView::PluginDecoderResult decRes;
    const int32_t hrDec = pluginHost.DecodePluginPage(
        pluginId, targetPath, pageIdx, thumbLong, /*isThumbnail=*/true,
        /*preferHdrFp16=*/false,
        checkCancel ? static_cast<QVX_CancelPredicate>(qvxCancelFn) : nullptr,
        checkCancel ? const_cast<CancelPredicate*>(&checkCancel) : nullptr,
        decRes, memBuf, memLen);
    if (hrDec == QVX_E_ABORT || (checkCancel && checkCancel())) return E_ABORT;
    if (hrDec == QVX_E_PASSWORD) return E_ACCESSDENIED;
    if (hrDec == QVX_E_DECLINED) return E_NOTIMPL;
    if (hrDec == QVX_OK && decRes.pixels && decRes.width > 0 && decRes.height > 0 &&
        (decRes.format == QVX_PIXFMT_BGRA8888 || decRes.format == QVX_PIXFMT_BGRX8888)) {
      pData->width = static_cast<int>(decRes.width);
      pData->height = static_cast<int>(decRes.height);
      pData->stride = static_cast<int>(decRes.stride);
      pData->pixels.assign(decRes.pixels,
                           decRes.pixels + static_cast<size_t>(decRes.stride) * decRes.height);
      const bool isVectorRoi = (decRes.decoderCaps & QVX_DECODER_CAP_VECTOR_ROI) != 0;
      int logicalW = static_cast<int>(decRes.sourceWidth > 0 ? decRes.sourceWidth : decRes.width);
      int logicalH = static_cast<int>(decRes.sourceHeight > 0 ? decRes.sourceHeight : decRes.height);
      if (isVectorRoi && decRes.pageWidthDip > 0.0f && decRes.pageHeightDip > 0.0f) {
        const uint32_t baseLong = QuickView::PdfDecoder::GetDefaultBaseLongEdge();
        const float maxDip = (std::max)(decRes.pageWidthDip, decRes.pageHeightDip);
        const float scale = static_cast<float>(baseLong) / maxDip;
        logicalW = (std::max)(logicalW, static_cast<int>(std::lround(decRes.pageWidthDip * scale)));
        logicalH = (std::max)(logicalH, static_cast<int>(std::lround(decRes.pageHeightDip * scale)));
      }
      pData->origWidth = logicalW;
      pData->origHeight = logicalH;
      pData->fileSize = (knownFileSize > 0) ? knownFileSize : (memBuf ? memLen : QuickView::QueryFileSize(targetPath));
      pData->loaderName = decRes.loaderName.empty() ? L"QVX Decoder" : QuickView::Utf8ToWide(decRes.loaderName);
      pData->isValid = true;
      pData->isPremultiplied = decRes.isPremultiplied;
      DownscaleThumbDataIfNeeded(pData, targetSize);
      return S_OK;
    }
    return E_FAIL;
  };

  auto populatePdfThumbData = [&](const wchar_t* pdfTarget, uint32_t pageIdx, uint64_t knownFileSize) -> HRESULT {
    if (checkCancel && checkCancel()) {
      return E_ABORT;
    }
    const uint32_t thumbLong = static_cast<uint32_t>((std::max)(targetSize, 64));

    bool matchedPlugin = false;
    const HRESULT hrPlug = tryPluginThumbData(
        pdfTarget, pageIdx, knownFileSize, QVX_DECODER_PRIORITY_OVERRIDE, nullptr, 0, &matchedPlugin);
    if (hrPlug == S_OK || hrPlug == E_ABORT || hrPlug == E_ACCESSDENIED) return hrPlug;
    if (matchedPlugin && hrPlug == E_FAIL && !QuickView::IsDocumentPath(pdfTarget)) {
      return E_FAIL;
    }

    QuickView::PdfDecoder::PdfPageInfo pdfInfo{};
    QuickView::RawImageFrame pdfThumb;
    const HRESULT hrPdf = QuickView::PdfDecoder::RenderPage(
        pdfTarget, pageIdx, thumbLong,
        pdfThumb, &pdfInfo, /*highPriority=*/false);
    if (checkCancel && checkCancel()) {
      return E_ABORT;
    }
    if (SUCCEEDED(hrPdf) && pdfThumb.pixels && pdfThumb.width > 0 && pdfThumb.height > 0) {
      pData->width = pdfThumb.width;
      pData->height = pdfThumb.height;
      pData->stride = pdfThumb.stride;
      pData->pixels.assign(pdfThumb.pixels,
                           pdfThumb.pixels + static_cast<size_t>(pdfThumb.stride) * pdfThumb.height);
      int logicalW = static_cast<int>(pdfThumb.width);
      int logicalH = static_cast<int>(pdfThumb.height);
      if (pdfInfo.pageWidthDip > 0.0f && pdfInfo.pageHeightDip > 0.0f) {
        const uint32_t baseLong = QuickView::PdfDecoder::GetDefaultBaseLongEdge();
        const float maxDip = (std::max)(pdfInfo.pageWidthDip, pdfInfo.pageHeightDip);
        const float scale = static_cast<float>(baseLong) / maxDip;
        logicalW = (std::max)(logicalW, static_cast<int>(std::lround(pdfInfo.pageWidthDip * scale)));
        logicalH = (std::max)(logicalH, static_cast<int>(std::lround(pdfInfo.pageHeightDip * scale)));
      }
      pData->origWidth = logicalW;
      pData->origHeight = logicalH;
      pData->fileSize = (knownFileSize > 0) ? knownFileSize : QuickView::QueryFileSize(pdfTarget);
      pData->loaderName = L"Windows.Data.Pdf";
      pData->isValid = true;
      pData->isPremultiplied = true;
      return S_OK;
    }
    return FAILED(hrPdf) ? hrPdf : E_FAIL;
  };

  // Multi-page document virtual paths cannot exist in Shell thumbcache and do not need PeekHeader.
  if (isMultiPageVirtual &&
      (QuickView::IsDocumentPath(multiHostPath) ||
       QuickView::PluginHost::Instance().IsPluginDocumentExtension(QuickView::ExtensionOf(multiHostPath)))) {
    return populatePdfThumbData(multiHostPath.c_str(), multiPageIndex, 0);
  }

  // 0. Highest Priority: Windows Shell Thumbnail Cache (Insanely fast for
  // pre-cached heavy RAWs; bypassed inside --thumb-worker to avoid recursion).
  if (!skipShellCache && !isVirtualPath && SUCCEEDED(LoadShellThumbnail(filePath, targetSize, pData))) {
    pData->fromShellCache = true;
    pData->isPremultiplied = true;
    return S_OK;
  }
  const ImageHeaderInfo headerInfo = PeekHeader(filePath);
  const uint64_t fallbackFileSize = static_cast<uint64_t>(headerInfo.fileSize);

  std::vector<uint8_t> extractedData;
  const uint8_t *mappedData = nullptr;
  size_t mappedSize = 0;
  std::unique_ptr<QuickView::MappedFile> mapping;

  if (isVirtualPath && !isMultiPageVirtual) {
    std::wstring archivePath;
    size_t entryIndex;
    if (FileNavigator::ParseVirtualPath(pathStr, archivePath, entryIndex)) {
      QV_LOG("LoadThumbnail_Archive",
             TraceLoggingWideString(archivePath.c_str(), "Archive"),
             TraceLoggingUInt64(entryIndex, "Index"));
      QuickView::IArchive *archive = g_navigator.GetArchive();
      std::shared_ptr<QuickView::IArchive> cachedArchive;
      if (!archive || archivePath != g_navigator.m_archivePath) {
        cachedArchive = QuickView::IArchive::OpenCached(archivePath);
        archive = cachedArchive.get();
      }
      if (archive && archive->IsValid() &&
          entryIndex < archive->GetEntryCount()) {
        const auto &entry = archive->GetEntry(entryIndex);
        if (entry.uncompSize > 0 && entry.uncompSize <= 64ULL * 1024ULL * 1024ULL) {
          extractedData.resize(static_cast<size_t>(entry.uncompSize));
          size_t written = archive->ExtractEntry(entryIndex, extractedData.data(),
                                                 extractedData.size());
          if (written > 0) {
            mappedData = extractedData.data();
            mappedSize = written;
            QV_LOG("LoadThumbnail_Extracted",
                   TraceLoggingUInt64(mappedSize, "Size"));
          } else {
            QV_LOG("LoadThumbnail_ExtractFailed",
                   TraceLoggingWideString(archivePath.c_str(), "Archive"));
          }
        }
      }
    }
  }

  const wchar_t* thumbTargetPath = isMultiPageVirtual ? multiHostPath.c_str() : filePath;
  if (!isVirtualPath || isMultiPageVirtual) {
    const bool checkPdfMagic =
        (headerInfo.format == L"PDF") ||
        headerInfo.format.empty() ||
        (headerInfo.format == L"Unknown");
    if (QuickView::IsDocumentPath(thumbTargetPath) ||
        QuickView::PluginHost::Instance().IsPluginDocumentExtension(QuickView::ExtensionOf(thumbTargetPath)) ||
        (checkPdfMagic && DetectFormatFromContent(thumbTargetPath) == L"PDF")) {
      return populatePdfThumbData(
          thumbTargetPath, isMultiPageVirtual ? multiPageIndex : 0u, fallbackFileSize);
    }
    // Generic OVERRIDE image decoder plugin thumbnail fast path (activates isThumbnail=true
    // embedded thumbnails & memory-bounded tile downsampling before 256MiB full-frame budget caps).
    if (allowSlow && QuickView::PluginHost::Instance().HasOverrideDecoderPlugins()) {
      const HRESULT hrImgPlug = tryPluginThumbData(
          thumbTargetPath, isMultiPageVirtual ? multiPageIndex : 0u,
          fallbackFileSize, QVX_DECODER_PRIORITY_OVERRIDE, nullptr, 0);
      if (hrImgPlug == S_OK || hrImgPlug == E_ABORT) {
        if (hrImgPlug == S_OK) {
          PopulateThumbOriginalInfo(headerInfo, fallbackFileSize, pData);
        }
        return hrImgPlug;
      }
    }
  }

  if (pathStr.find(L"|") == std::wstring::npos && !isMultiPageVirtual) {
    const std::wstring_view rawExt = QuickView::ExtensionOf(pathStr);
    if (QuickView::ExtEqualsIgnoreCase(rawExt, L".cbz") ||
        QuickView::ExtEqualsIgnoreCase(rawExt, L".cbr")) {
      if (auto arc = QuickView::IArchive::OpenCached(pathStr); arc && arc->IsValid()) {
        size_t bestIdx = SIZE_MAX;
        std::wstring bestName;
        const size_t cnt = arc->GetEntryCount();
        for (size_t i = 0; i < cnt; ++i) {
          if (checkCancel && checkCancel())
            return E_ABORT;
          const auto &ent = arc->GetEntry(i);
          if (ent.uncompSize == 0 ||
              ent.uncompSize > 64ULL * 1024ULL * 1024ULL)
            continue;
          std::wstring ename = arc->GetEntryName(i);
          if (!QuickView::IsPlaylistImageExtension(QuickView::ExtensionOf(ename)))
            continue;
          if (bestIdx == SIZE_MAX || _wcsicmp(ename.c_str(), bestName.c_str()) < 0) {
            bestIdx = i;
            bestName = std::move(ename);
          }
        }
        if (bestIdx != SIZE_MAX) {
          const auto &ent = arc->GetEntry(bestIdx);
          std::vector<uint8_t> coverBuf(static_cast<size_t>(ent.uncompSize));
          const size_t got =
              arc->ExtractEntry(bestIdx, coverBuf.data(), coverBuf.size());
          if (got > 0 &&
              SUCCEEDED(LoadThumbnailFromMemory(coverBuf.data(), got,
                                                bestName.c_str(), targetSize,
                                                pData, allowSlow, checkCancel)) &&
              pData->isValid) {
            if (fallbackFileSize > 0)
              pData->fileSize = fallbackFileSize;
            if (pData->loaderName.empty())
              pData->loaderName = L"Archive Cover";
            return S_OK;
          }
        }
      }
      return E_FAIL;
    }

    // Zero-full-map fast paths for large local images (> 8..32 MiB)
    std::wstring fastFmt = headerInfo.format;
    if (fastFmt.empty() || fastFmt == L"Unknown")
      fastFmt = DetectFormatFromContent(filePath);
    const uint64_t fsize =
        (fallbackFileSize > 0)
            ? fallbackFileSize
            : static_cast<uint64_t>(QuickView::QueryFileSize(filePath));

    if ((fastFmt == L"PSD" || QuickView::ExtEqualsIgnoreCase(rawExt, L".psd") ||
         QuickView::ExtEqualsIgnoreCase(rawExt, L".psb")) &&
        fsize > 8ULL * 1024ULL * 1024ULL) {
      std::vector<uint8_t> psdJpeg;
      bool psdThumbIsBgr = false;
      if (PreviewExtractor::ExtractFromPSDFile(filePath, psdJpeg, &psdThumbIsBgr) &&
          SUCCEEDED(LoadThumbJPEGFromMemory(psdJpeg.data(), psdJpeg.size(),
                                            targetSize, pData)) &&
          pData->isValid) {
        if (psdThumbIsBgr) {
          for (int py = 0; py < pData->height; ++py) {
            uint8_t* row = pData->pixels.data() + static_cast<size_t>(py) * pData->stride;
            for (int px = 0; px < pData->width; ++px) {
              std::swap(row[static_cast<size_t>(px) * 4u + 0u],
                        row[static_cast<size_t>(px) * 4u + 2u]);
            }
          }
        }
        DownscaleThumbDataIfNeeded(pData, targetSize);
        pData->loaderName = L"PSD Preview (Header)";
        pData->isBlurry = false;
        pData->isPremultiplied = false;
        PopulateThumbOriginalInfo(headerInfo, fsize, pData);
        return S_OK;
      }
    } else if ((fastFmt == L"GIF" || QuickView::ExtEqualsIgnoreCase(rawExt, L".gif")) &&
               fsize > 8ULL * 1024ULL * 1024ULL) {
      QuickView::MappedFile gifMap(filePath);
      const uint8_t* gifPtr = nullptr;
      size_t gifSpan = 0;
      std::vector<uint8_t> gifPrefix;
      if (gifMap.IsValid() && gifMap.size() >= 10) {
        gifPtr = gifMap.data();
        gifSpan = (std::min)(gifMap.size(), static_cast<size_t>(8u * 1024u * 1024u));
      } else if (ReadPrefixBytesFromFile(filePath, 1024u * 1024u, gifPrefix) && gifPrefix.size() >= 10) {
        gifPtr = gifPrefix.data();
        gifSpan = gifPrefix.size();
      }
      if (gifPtr && gifSpan >= 10) {
        const uint32_t gifHdrW = static_cast<uint32_t>(gifPtr[6] | (gifPtr[7] << 8));
        const uint32_t gifHdrH = static_cast<uint32_t>(gifPtr[8] | (gifPtr[9] << 8));
        if (gifHdrW > 0 && gifHdrH > 0 && !ExceedsThumbFullFrameBudget(gifHdrW, gifHdrH, 4u)) {
          uint32_t gw = 0, gh = 0;
          if (WuffsLoader::DecodeGIF(gifPtr, gifSpan, &gw, &gh, pData->pixels, checkCancel) &&
              gw > 0 && gh > 0 && !pData->pixels.empty()) {
            pData->width = static_cast<int>(gw);
            pData->height = static_cast<int>(gh);
            pData->stride = static_cast<int>(gw * 4u);
            pData->origWidth = static_cast<int>(gw);
            pData->origHeight = static_cast<int>(gh);
            pData->fileSize = fsize;
            pData->isValid = true;
            pData->isPremultiplied = true;
            DownscaleThumbDataIfNeeded(pData, targetSize);
            pData->loaderName = L"Wuffs GIF (FirstFrame)";
            return S_OK;
          }
          if (checkCancel && checkCancel())
            return E_ABORT;
        }
      }
    } else if ((fastFmt == L"PNG" || QuickView::ExtEqualsIgnoreCase(rawExt, L".png")) &&
               (fsize > 16ULL * 1024ULL * 1024ULL ||
                static_cast<uint64_t>(headerInfo.width) * headerInfo.height >
                    16000000ULL)) {
      HRESULT pngHr =
          LoadThumbPNG_Streaming(filePath, targetSize, pData, checkCancel);
      if (pngHr == E_ABORT)
        return E_ABORT;
      if (SUCCEEDED(pngHr) && pData->isValid) {
        PopulateThumbOriginalInfo(headerInfo, fsize, pData);
        return S_OK;
      }
      if (!allowSlow || fsize > 128ULL * 1024ULL * 1024ULL ||
          ExceedsThumbFullFrameBudget(headerInfo.width, headerInfo.height, 8u))
        return E_FAIL;
    } else if ((fastFmt == L"JPEG" || QuickView::ExtEqualsIgnoreCase(rawExt, L".jpg") ||
                QuickView::ExtEqualsIgnoreCase(rawExt, L".jpeg") ||
                QuickView::ExtEqualsIgnoreCase(rawExt, L".jpe") ||
                QuickView::ExtEqualsIgnoreCase(rawExt, L".jfif")) &&
               fsize > 8ULL * 1024ULL * 1024ULL) {
      std::vector<uint8_t> exifJpeg;
      int mainW = 0, mainH = 0, mainOri = 1;
      if (PreviewExtractor::ExtractFromJPEGHeaderValidated(
              filePath, targetSize, exifJpeg, mainW, mainH, &mainOri) &&
          SUCCEEDED(LoadThumbJPEGFromMemory(exifJpeg.data(), exifJpeg.size(),
                                            targetSize, pData)) &&
          pData->isValid) {
        if (mainW > 0 && mainH > 0) {
          pData->origWidth = mainW;
          pData->origHeight = mainH;
        }
        const int embeddedOri = ReadJpegExifOrientation(exifJpeg.data(), exifJpeg.size());
        if (embeddedOri <= 1 && mainOri >= 2 && mainOri <= 8) {
          ApplyOrientationToThumbData(pData, mainOri);
        }
        DownscaleThumbDataIfNeeded(pData, targetSize);
        pData->fileSize = fsize;
        pData->loaderName = L"JPEG EXIF (Validated)";
        pData->isPremultiplied = false;
        return S_OK;
      }
    } else if ((fastFmt == L"JXL" || QuickView::ExtEqualsIgnoreCase(rawExt, L".jxl")) &&
               fsize > 32ULL * 1024ULL * 1024ULL) {
      std::vector<uint8_t> prefix;
      ImageMetadata jxlMeta;
      if (ReadPrefixBytesFromFile(filePath, 8u * 1024u * 1024u, prefix) &&
          SUCCEEDED(LoadThumbJXL_DC(prefix.data(), prefix.size(), pData, &jxlMeta,
                                    false, false, checkCancel)) &&
          pData->isValid && !(pData->width <= 1 && pData->height <= 1) &&
          !pData->loaderName.contains(L"Fake Base")) {
        DownscaleThumbDataIfNeeded(pData, targetSize);
        if (jxlMeta.Width > 0 && jxlMeta.Height > 0) {
          pData->origWidth = jxlMeta.Width;
          pData->origHeight = jxlMeta.Height;
        }
        pData->isPremultiplied = true;
        PopulateThumbOriginalInfo(headerInfo, fsize, pData);
        return S_OK;
      }
      pData->isValid = false;
      pData->pixels.clear();
      const uint64_t jxlPixels = (std::max)(
          static_cast<uint64_t>(headerInfo.width) * headerInfo.height,
          static_cast<uint64_t>(jxlMeta.Width) * jxlMeta.Height);
      if (fsize > 128ULL * 1024ULL * 1024ULL &&
          (jxlPixels == 0 || jxlPixels > 100000000ULL)) {
        return E_FAIL;
      }
    }
  }

  if (!mappedData) {
    mapping = std::make_unique<QuickView::MappedFile>(isMultiPageVirtual ? multiHostPath.c_str() : filePath);
    if (mapping->IsValid()) {
      mappedData = mapping->data();
      mappedSize = mapping->size();
    }
  }

  std::wstring format = headerInfo.format;
  if (format.empty() || format == L"Unknown") {
    if (mappedData)
      format = DetectFormatFromHeaderBytes(thumbTargetPath, mappedData,
                                           std::min<size_t>(mappedSize, 1024));
    else
      format = DetectFormatFromContent(thumbTargetPath);
  }

  // Multi-page TIFF thumbnail (extract requested pageIndex cleanly without loading page 0)
  if (isMultiPageVirtual && format == L"TIFF" && mappedData && mappedSize > 0 && allowSlow) {
    HRESULT hrTiff = QuickView::MiniTiff::LoadThumbnailSampled(
        mappedData, mappedSize, targetSize, pData, checkCancel, multiPageIndex);
    if (hrTiff == E_ABORT) return E_ABORT;
    if (SUCCEEDED(hrTiff) && pData->isValid) {
      DownscaleThumbDataIfNeeded(pData, targetSize);
      pData->fileSize = mappedSize;
      pData->loaderName = L"MiniTIFF (Page Sampled)";
      pData->isPremultiplied = true;
      return S_OK;
    }

    QuickView::Codec::DecodeContext tiffCtx;
    tiffCtx.checkCancel = checkCancel;
    tiffCtx.allocator.pfn = [](void*, size_t s) -> uint8_t* { return static_cast<uint8_t*>(_aligned_malloc(s, 64)); };
    tiffCtx.freeFunc.pfn = [](void*, uint8_t* p) { _aligned_free(p); };
    QuickView::Codec::DecodeResult tiffRes;
    hrTiff = QuickView::MiniTiff::Load(mappedData, mappedSize, tiffCtx, tiffRes, multiPageIndex);
    if (hrTiff == E_ABORT) {
      if (tiffRes.pixels) _aligned_free(tiffRes.pixels);
      return E_ABORT;
    }
    if (SUCCEEDED(hrTiff) && tiffRes.pixels && tiffRes.width > 0 && tiffRes.height > 0) {
      const int reqTiff = (targetSize > 0) ? targetSize : 256;
      const double ratio = (std::min)(1.0, (std::min)(static_cast<double>(reqTiff) / tiffRes.width,
                                                      static_cast<double>(reqTiff) / tiffRes.height));
      UINT newW = (ratio >= 1.0) ? (UINT)tiffRes.width : std::max<UINT>(1, (UINT)(tiffRes.width * ratio));
      UINT newH = (ratio >= 1.0) ? (UINT)tiffRes.height : std::max<UINT>(1, (UINT)(tiffRes.height * ratio));
      pData->width = (int)newW;
      pData->height = (int)newH;
      pData->stride = (int)newW * 4;
      pData->pixels.resize((size_t)pData->stride * newH);
      if (newW == (UINT)tiffRes.width && newH == (UINT)tiffRes.height) {
        for (UINT y = 0; y < newH; ++y) {
          memcpy(pData->pixels.data() + (size_t)y * pData->stride,
                 tiffRes.pixels + (size_t)y * tiffRes.stride, (size_t)newW * 4);
        }
      } else {
        ImageLoaderSimd::ResizeBilinear(tiffRes.pixels, tiffRes.width, tiffRes.height, tiffRes.stride,
                                        pData->pixels.data(), (int)newW, (int)newH, pData->stride);
      }
      _aligned_free(tiffRes.pixels);
      pData->origWidth = tiffRes.width;
      pData->origHeight = tiffRes.height;
      if (tiffRes.metadata.ExifOrientation >= 2 && tiffRes.metadata.ExifOrientation <= 8) {
        ApplyOrientationToThumbData(pData, tiffRes.metadata.ExifOrientation);
      }
      pData->fileSize = mappedSize;
      pData->loaderName = L"MiniTIFF (Page)";
      pData->isValid = true;
      pData->isPremultiplied = true;
      return S_OK;
    }
    if (tiffRes.pixels) _aligned_free(tiffRes.pixels);
    // WIC multi-frame fallback for TIFF compression outside MiniTiff subset
    if (m_wicFactory && mappedSize <= 0xFFFFFFFFu) {
      ComPtr<IWICStream> wicStream;
      ComPtr<IWICBitmapDecoder> wicDec;
      ComPtr<IWICBitmapFrameDecode> wicFrame;
      if (SUCCEEDED(m_wicFactory->CreateStream(&wicStream)) &&
          SUCCEEDED(wicStream->InitializeFromMemory(const_cast<BYTE*>(mappedData), static_cast<DWORD>(mappedSize))) &&
          SUCCEEDED(m_wicFactory->CreateDecoderFromStream(wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &wicDec)) &&
          SUCCEEDED(wicDec->GetFrame(multiPageIndex, &wicFrame))) {
        UINT origW = 0, origH = 0;
        wicFrame->GetSize(&origW, &origH);
        if (origW > 0 && origH > 0 && origW <= 32768 && origH <= 32768 &&
            !ExceedsThumbFullFrameBudget(origW, origH, 4u)) {
          const int reqWic = (targetSize > 0) ? targetSize : 256;
          const double ratio = (std::min)(1.0, (std::min)(static_cast<double>(reqWic) / origW,
                                                          static_cast<double>(reqWic) / origH));
          UINT newW = (ratio >= 1.0) ? origW : std::max<UINT>(1, (UINT)(origW * ratio));
          UINT newH = (ratio >= 1.0) ? origH : std::max<UINT>(1, (UINT)(origH * ratio));
          ComPtr<IWICBitmapScaler> scaler;
          ComPtr<IWICFormatConverter> conv;
          if (SUCCEEDED(m_wicFactory->CreateBitmapScaler(&scaler)) &&
              SUCCEEDED(scaler->Initialize(wicFrame.Get(), newW, newH, WICBitmapInterpolationModeFant)) &&
              SUCCEEDED(m_wicFactory->CreateFormatConverter(&conv)) &&
              SUCCEEDED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.f, WICBitmapPaletteTypeMedianCut))) {
            pData->width = (int)newW;
            pData->height = (int)newH;
            pData->stride = (int)newW * 4;
            pData->pixels.resize((size_t)pData->stride * newH);
            if (SUCCEEDED(conv->CopyPixels(nullptr, (UINT)pData->stride, (UINT)pData->pixels.size(), pData->pixels.data()))) {
              pData->origWidth = (int)origW;
              pData->origHeight = (int)origH;
              pData->fileSize = mappedSize;
              pData->loaderName = L"WIC TIFF (Page)";
              pData->isValid = true;
              pData->isPremultiplied = true;
              return S_OK;
            }
          }
        }
      }
    }
  }

  // ICO/CUR thumbnail: render requested virtual frame (in Book Mode) or largest frame cleanly (never Contact Sheet in gallery)
  if ((format == L"ICO" || format == L"CUR") && mappedData && mappedSize > 0 && m_wicFactory) {
    std::vector<QuickView::IcoDecoder::IcoEntryInfo> entries;
    if (QuickView::IcoDecoder::ParseDirectory(mappedData, mappedSize, entries) && !entries.empty()) {
      const size_t entryIdx = (isMultiPageVirtual && multiPageIndex < entries.size()) ? multiPageIndex : 0u;
      QuickView::RawImageFrame icoFrame;
      if (SUCCEEDED(QuickView::IcoDecoder::DecodeEntry(mappedData, mappedSize, entries[entryIdx], m_wicFactory.Get(), icoFrame)) &&
          icoFrame.pixels && icoFrame.width > 0 && icoFrame.height > 0) {
        pData->width = icoFrame.width;
        pData->height = icoFrame.height;
        pData->stride = icoFrame.stride;
        pData->pixels.assign(icoFrame.pixels, icoFrame.pixels + (size_t)icoFrame.stride * icoFrame.height);
        pData->origWidth = icoFrame.width;
        pData->origHeight = icoFrame.height;
        pData->fileSize = mappedSize;
        pData->loaderName = L"IcoDecoder";
        pData->isValid = true;
        pData->isPremultiplied = true;
        return S_OK;
      }
    }
  }

  // ANI animated cursor thumbnail: decode first animation step cleanly
  if (format == L"ANI" && mappedData && mappedSize > 0 && m_wicFactory) {
    QuickView::RawImageFrame aniFrame;
    if (SUCCEEDED(QuickView::AniDecoder::DecodeFirstFrame(mappedData, mappedSize, m_wicFactory.Get(), aniFrame)) &&
        aniFrame.pixels && aniFrame.width > 0 && aniFrame.height > 0) {
      pData->width = aniFrame.width;
      pData->height = aniFrame.height;
      pData->stride = aniFrame.stride;
      pData->pixels.assign(aniFrame.pixels, aniFrame.pixels + static_cast<size_t>(aniFrame.stride) * aniFrame.height);
      pData->origWidth = aniFrame.width;
      pData->origHeight = aniFrame.height;
      pData->fileSize = mappedSize;
      pData->loaderName = L"AniDecoder";
      pData->isValid = true;
      pData->isPremultiplied = true;
      DownscaleThumbDataIfNeeded(pData, targetSize);
      return S_OK;
    }
  }

  std::wstring pathLower = filePath;
  std::transform(pathLower.begin(), pathLower.end(), pathLower.begin(), ::towlower);

  return LoadThumbnailFromMappedBuffer(
      mappedData, mappedSize, headerInfo,
      fallbackFileSize, filePath, pathLower, format, targetSize, pData, allowSlow,
      checkCancel);
}

HRESULT CImageLoader::LoadThumbnailFromMemory(const uint8_t *data, size_t size,
                                              LPCWSTR extHint, int targetSize,
                                              ThumbData *pData, bool allowSlow,
                                              CancelPredicate checkCancel) {
  if (!data || size == 0 || !pData)
    return E_INVALIDARG;
  if (checkCancel && checkCancel())
    return E_ABORT;
  pData->isValid = false;
  pData->fromShellCache = false;
  pData->isPremultiplied = true;
  pData->pixels.clear();

  std::wstring hintPath = (extHint && extHint[0] != L'\0') ? extHint : L"stream.bin";
  std::wstring pathLower = hintPath;
  std::transform(pathLower.begin(), pathLower.end(), pathLower.begin(), ::towlower);

  std::wstring format = DetectFormatFromContent(data, std::min<size_t>(size, 1024));
  if (format.empty() || format == L"Unknown") {
    format = DetectFormatFromHeaderBytes(hintPath.c_str(), data, size);
  }
  if (format.empty() || format == L"Unknown") {
    if (pathLower.ends_with(L".svg") || pathLower.ends_with(L".svgz")) format = L"SVG";
    else if (pathLower.ends_with(L".psd") || pathLower.ends_with(L".psb")) format = L"PSD";
    else if (pathLower.ends_with(L".exr")) format = L"EXR";
    else if (pathLower.ends_with(L".tga") || pathLower.ends_with(L".icb") || pathLower.ends_with(L".vda") || pathLower.ends_with(L".vst")) format = L"TGA";
    else if (pathLower.ends_with(L".qoi")) format = L"QOI";
    else if (pathLower.ends_with(L".jxl")) format = L"JXL";
    else if (pathLower.ends_with(L".avif") || pathLower.ends_with(L".avifs")) format = L"AVIF";
    else if (pathLower.ends_with(L".heic") || pathLower.ends_with(L".heif") || pathLower.ends_with(L".hif")) format = L"HEIC";
    else if (pathLower.ends_with(L".ico")) format = L"ICO";
    else if (pathLower.ends_with(L".cur")) format = L"CUR";
    else if (pathLower.ends_with(L".ani")) format = L"ANI";
    else if (pathLower.ends_with(L".eps")) format = L"EPS";
    else if (pathLower.ends_with(L".dds")) format = L"DDS";
    else if (QuickView::IsRawExtension(QuickView::ExtensionOf(pathLower))) format = L"RAW";
  }

  ImageHeaderInfo headerInfo;
  headerInfo.fileSize = size;
  headerInfo.format = format;
  if (format != L"RAW") {
    headerInfo = PeekHeaderFromMemory(hintPath.c_str(), data, size);
    if (headerInfo.format.empty() || headerInfo.format == L"Unknown") {
      headerInfo.format = format;
    }
  }

  if ((format == L"ICO" || format == L"CUR") && m_wicFactory) {
    std::vector<QuickView::IcoDecoder::IcoEntryInfo> entries;
    if (QuickView::IcoDecoder::ParseDirectory(data, size, entries) && !entries.empty()) {
      QuickView::RawImageFrame icoFrame;
      if (SUCCEEDED(QuickView::IcoDecoder::DecodeEntry(data, size, entries[0], m_wicFactory.Get(), icoFrame)) &&
          icoFrame.pixels && icoFrame.width > 0 && icoFrame.height > 0) {
        pData->width = icoFrame.width;
        pData->height = icoFrame.height;
        pData->stride = icoFrame.stride;
        pData->pixels.assign(icoFrame.pixels, icoFrame.pixels + (size_t)icoFrame.stride * icoFrame.height);
        pData->origWidth = icoFrame.width;
        pData->origHeight = icoFrame.height;
        pData->fileSize = size;
        pData->loaderName = L"IcoDecoder";
        pData->isValid = true;
        pData->isPremultiplied = true;
        return S_OK;
      }
    }
  }

  if (format == L"ANI" && m_wicFactory) {
    QuickView::RawImageFrame aniFrame;
    if (SUCCEEDED(QuickView::AniDecoder::DecodeFirstFrame(data, size, m_wicFactory.Get(), aniFrame)) &&
        aniFrame.pixels && aniFrame.width > 0 && aniFrame.height > 0) {
      pData->width = aniFrame.width;
      pData->height = aniFrame.height;
      pData->stride = aniFrame.stride;
      pData->pixels.assign(aniFrame.pixels, aniFrame.pixels + static_cast<size_t>(aniFrame.stride) * aniFrame.height);
      pData->origWidth = aniFrame.width;
      pData->origHeight = aniFrame.height;
      pData->fileSize = size;
      pData->loaderName = L"AniDecoder";
      pData->isValid = true;
      pData->isPremultiplied = true;
      DownscaleThumbDataIfNeeded(pData, targetSize);
      return S_OK;
    }
  }

  return LoadThumbnailFromMappedBuffer(
      data, size, headerInfo,
      static_cast<uint64_t>(size), nullptr, pathLower, format, targetSize, pData, allowSlow,
      checkCancel);
}
#if 0  // Debris Deletion Start
// namespace Debris { HRESULT Garbage() { ...
    pData->isValid = false;
    
    // Get file size (cheap)
    // Actually we iterate file path anyway. But if we read to vector, we know size.
    // If we use WIC, we might not know size unless we query file.
    // Query file size via Win32 attribute probe
    // But most paths read vector.
    
    // Detect format
    std::wstring format = DetectFormatFromContent(filePath);

    // [Phase 6] Surgical Optimizations
    
    // Check IO Cost FIRST
    uintmax_t fsize = QuickView::QueryFileSize(filePath);

    // [STE] Universal Scout Lane Hard Limit
    // If Scout Lane (!allowSlow) AND file > 10MB, ABORT immediately.
    // This prevents ANY IO for large files, ensuring near-zero latency.
    // 10MB reads take ~50-100ms on HDD, which exceeds our 50ms budget.
    if (!allowSlow && fsize > 10 * 1024 * 1024) {
        return E_ABORT;
    }

    // [v4.2] Unified Codec Dispatch
    
    // Scout Limits (Circuit Breaker)
    if (!allowSlow) {
        if (format == L"JXL" && fsize > 3 * 1024 * 1024) return E_ABORT;
        if (format == L"AVIF" && fsize > 5 * 1024 * 1024) return E_ABORT;
        if (format == L"WebP" && fsize > 5 * 1024 * 1024) return E_ABORT;
        if (format == L"PNG") return E_ABORT; // Strict
        if (format == L"GIF" && fsize > 2 * 1024 * 1024) return E_ABORT;
        if (format == L"JPEG" && fsize > 5 * 1024 * 1024) return E_ABORT;
    }

    DecodeContext ctx;
    ctx.forcePreview = true;
    ctx.targetWidth = targetSize;
    ctx.targetHeight = targetSize;
    ctx.allocator.ctx = pData;
    ctx.allocator.pfn = [](void* c, size_t s) -> uint8_t* { auto* d = static_cast<ThumbData*>(c); d->pixels.resize(s); return d->pixels.data(); };
    ctx.freeFunc.ctx = pData;
    ctx.freeFunc.pfn = [](void* c, uint8_t*) { static_cast<ThumbData*>(c)->pixels.clear(); };
    ctx.pLoaderName = nullptr; 
    // Capture loader name if possible? pData->loaderName is wstring.
    // DecodeContext uses std::wstring*.
    std::wstring loaderName;
    ctx.pLoaderName = &loaderName;
    std::wstring fmtDetails;
    ctx.pFormatDetails = &fmtDetails;

    DecodeResult res;
    HRESULT hr = LoadImageUnified(filePath, ctx, res);
    
    if (SUCCEEDED(hr)) {
        pData->width = res.width;
        pData->height = res.height;
        pData->stride = res.stride;
        pData->isValid = true;
        pData->isBlurry = true; // Assumed for thumbnail (preview/scaled)
        pData->fileSize = fsize;
        
        if (!loaderName.empty()) pData->loaderName = loaderName;
        else pData->loaderName = L"Unified";
        
        return S_OK;
    }

    // Recalculate Extension for Fallbacks (PSD/HEIC)
    std::wstring ext = filePath;
    size_t dot = ext.find_last_of(L'.');
    bool isPsd = false;
    bool isHeic = false;
    if (dot != std::wstring::npos) {
        std::wstring e = ext.substr(dot);
        std::transform(e.begin(), e.end(), e.begin(), ::towlower);
        isPsd = (e == L".psd" || e == L".psb");
        isHeic = (e == L".heic" || e == L".heif" || e == L".hif");
    }
        
        // [STE Level 1] PSD: Use PreviewExtractor
        if (isPsd) {
            std::vector<uint8_t> buf;
            if (!ReadFileToVector(filePath, buf)) {
                return E_ABORT;
            }
            
            PreviewExtractor::ExtractedData exData;
            if (PreviewExtractor::ExtractFromPSD(buf.data(), buf.size(), exData) && exData.IsValid()) {
                if (SUCCEEDED(LoadThumbJPEGFromMemory(exData.pData, exData.size, targetSize, pData))) {
                    pData->fileSize = buf.size();
                    return S_OK;
                }
            }
            
            return E_ABORT;
        }
        
        // HEIC: Allow Exif extraction attempt (small files only in Scout mode)
        if (isHeic) {
            if (!allowSlow && fsize > 5 * 1024 * 1024) {
                return E_ABORT;
            }
            
            std::vector<uint8_t> buf;
            if (ReadFileToVector(filePath, buf)) {
                PreviewExtractor::ExtractedData exData;
                if (PreviewExtractor::ExtractFromHEIC(buf.data(), buf.size(), exData) && exData.IsValid()) {
                    if (SUCCEEDED(LoadThumbJPEGFromMemory(exData.pData, exData.size, targetSize, pData))) {
                        pData->fileSize = buf.size();
                        return S_OK;
                    }
                }
            }
            // HEIC extraction failed - let AVIF handler or WIC fallback try
        }
    }

    // 2. Fallback Path (WIC Scaler for everything else)
    
    // [STE] Scout Lane: NEVER use WIC fallback (it does full decode)
    if (!allowSlow) {
        return E_ABORT;
    }
    
    // Fail Fast: Check Dimensions to prevent OOM on massive files (e.g. 20k x 20k)
    {
        ComPtr<IWICBitmapDecoder> decoder;
        if (SUCCEEDED(m_wicFactory->CreateDecoderFromFilename(filePath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
            ComPtr<IWICBitmapFrameDecode> frame;
            if (SUCCEEDED(decoder->GetFrame(0, &frame))) {
                UINT w = 0, h = 0;
                frame->GetSize(&w, &h);
                if (w > 16384 || h > 16384) {
                     return E_OUTOFMEMORY;
                }
            }
        }
    }

    ComPtr<IWICBitmapSource> source;
    HRESULT hr = LoadFromFile(filePath, &source); 
    
    if (FAILED(hr) || !source) return hr;

    // Scale
    UINT origW, origH;
    source->GetSize(&origW, &origH);
    if (origW == 0 || origH == 0) return E_FAIL;

    // Compute ratio to fill targetSize (Center Crop style needs slightly larger coverage? 
    // Or just fit? Gallery uses Center Crop. So we should scale such that MIN(w,h) >= targetSize.
    // Let's ensure both dims >= targetSize if possible, or at least one matches?
    // Actually for center crop, we need the *smaller* dimension to be at least targetSize.
    // wait, if we request targetSize, we usually mean the cell size.
    // let's aim for the image covering targetSize x targetSize.
    // So scale factor = max(targetSize/w, targetSize/h).
    
    double ratio = std::max((double)targetSize / origW, (double)targetSize / origH);
    
    UINT newW, newH;
    if (ratio >= 1.0) {
        // Image is smaller than thumbnail slot? Keep original (don't upscale bloat)
        // Or upscale if needed? Let's just keep original effectively.
        // Actually WIC Scaler handles upscaling too.
        // If image is tiny, maybe just use it.
        newW = origW; 
        newH = origH;
    } else {
        newW = (UINT)(origW * ratio);
        newH = (UINT)(origH * ratio);
        if (newW < 1) newW = 1;
        if (newH < 1) newH = 1;
    }
    
    // For Float/Half formats, WIC Scaler throws WinRT originate error (not supported).
    WICPixelFormatGUID sourceFormat;
    source->GetPixelFormat(&sourceFormat);
    
    if (IsWicFloatOrHalfFormat(sourceFormat)) {
        // We cannot natively scale this format in WIC. 
        // Fail fast so the pipeline falls back to full image load and GPU downscale.
        return E_FAIL;
    }
    
    // WIC Scaler
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(m_wicFactory->CreateBitmapScaler(&scaler))) return E_FAIL;
    
    if (FAILED(scaler->Initialize(source.Get(), newW, newH, WICBitmapInterpolationModeFant))) return E_FAIL;

    // Format Converter (Ensure PBGRA/BGRA for D2D)
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(m_wicFactory->CreateFormatConverter(&converter))) return E_FAIL;
    
    if (FAILED(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.f, WICBitmapPaletteTypeMedianCut))) return E_FAIL;

    // Copy to raw buffer
    pData->width = newW;
    pData->height = newH;
    pData->stride = newW * 4;
    pData->pixels.resize((size_t)pData->stride * newH);

    hr = converter->CopyPixels(nullptr, pData->stride, (UINT)pData->pixels.size(), pData->pixels.data());
    if (SUCCEEDED(hr)) {
        pData->origWidth = origW;
        pData->origHeight = origH;
        // FileSize?
        // Check file manually
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesEx(filePath, GetFileExInfoStandard, &fad)) {
            pData->fileSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        }
        pData->isValid = true;
    }
    return hr;
}

// ============================================================================
// Internal Helper: Unified WebP Loading (Static + Anim + Scaling)
// ============================================================================
// ============================================================================
// [v4.2] Codec::WebP Implementation (Migrated)
// ============================================================================
#endif // Debris Deletion End

namespace QuickView {
// [v6.0] Helper for EasyExif population
static void PopulateMetadataFromEasyExif(const easyexif::EXIFInfo &exif,
                                         CImageLoader::ImageMetadata &meta) {
  auto toW = [](const std::string &s) -> std::wstring {
    if (s.empty())
      return L"";
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
    if (len <= 0)
      return L"";
    std::wstring w(len - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], len);
    return w;
  };

  if (!exif.Make.empty())
    meta.Make = toW(exif.Make);
  if (!exif.Model.empty())
    meta.Model = toW(exif.Model);
  if (!exif.DateTimeOriginal.empty())
    meta.Date = toW(exif.DateTimeOriginal);
  else if (!exif.DateTime.empty())
    meta.Date = toW(exif.DateTime);

  if (exif.ISOSpeedRatings > 0)
    meta.ISO = std::to_wstring(exif.ISOSpeedRatings);

  if (exif.ExposureTime > 0.0) {
    wchar_t buf[32];
    if (exif.ExposureTime >= 1.0)
      swprintf_s(buf, L"%.1fs", exif.ExposureTime);
    else
      swprintf_s(buf, L"1/%.0fs", 1.0 / exif.ExposureTime);
    meta.Shutter = buf;
  }

  if (exif.FNumber > 0.0) {
    wchar_t buf[32];
    swprintf_s(buf, L"f/%.1f", exif.FNumber);
    meta.Aperture = buf;
  }

  if (exif.FocalLength > 0.0) {
    wchar_t buf[32];
    swprintf_s(buf, L"%.0fmm", exif.FocalLength);
    meta.Focal = buf;
  }

  if (exif.Flash & 1)
    meta.Flash = L"Flash: On";
  else if (exif.Flash == 0)
    meta.Flash = L"Flash: Off";

  if (!exif.Software.empty())
    meta.Software = toW(exif.Software);
  if (!exif.LensInfo.Model.empty())
    meta.Lens = toW(exif.LensInfo.Model);

  // [v6.0] Color Space (Only if ICC profile didn't specify a profile name)
  if (meta.ColorSpace.empty()) {
    if (exif.ColorSpace == 1)
      meta.ColorSpace = L"sRGB";
    else if (exif.ColorSpace == 2)
      meta.ColorSpace = L"Adobe RGB";
    else if (exif.ColorSpace == 65535)
      meta.ColorSpace = L"Uncalibrated";
  }

  // [Fix] Populate Orientation! (Crucial for TurboJPEG/Buffer Loaders)
  if (exif.Orientation >= 1 && exif.Orientation <= 8) {
    meta.ExifOrientation = exif.Orientation;
  }
}

namespace Codec {
namespace WebP {
// Needs: #include <webp/demux.h> if not already included via header chain?
// Actually QuickView uses libwebp/src/webp/demux.h usually or similar.
// Let's assume headers are available via pch or similar.
// If not, we might need to include it.

static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result) {
  if (!data || size == 0)
    return E_FAIL;

  // [v6.0] WebP Metadata Extraction using WebPDemux (Exif + ICC)
  {
    WebPData webpData = {data, size};
    WebPDemuxer *demux = WebPDemux(&webpData);
    if (demux) {
      // 1. EXIF
      WebPChunkIterator chunk;
      if (WebPDemuxGetChunk(demux, "EXIF", 1, &chunk)) {
        easyexif::EXIFInfo exif;
        if (exif.parseFromEXIFSegment(
                chunk.chunk.bytes, static_cast<unsigned>(chunk.chunk.size)) !=
            0) {
          std::vector<unsigned char> tempBuf(chunk.chunk.size + 6);
          memcpy(tempBuf.data(), "Exif\0\0", 6);
          memcpy(tempBuf.data() + 6, chunk.chunk.bytes, chunk.chunk.size);
          if (exif.parseFromEXIFSegment(
                  tempBuf.data(), static_cast<unsigned>(tempBuf.size())) == 0) {
            PopulateMetadataFromEasyExif(exif, result.metadata);
          }
        } else {
          PopulateMetadataFromEasyExif(exif, result.metadata);
        }
        WebPDemuxReleaseChunkIterator(&chunk);
      }

      // 2. ICCP (CMS)
      if (WebPDemuxGetChunk(demux, "ICCP", 1, &chunk)) {
        result.metadata.iccProfileData.assign(
            chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size);
        result.metadata.HasEmbeddedColorProfile = true;
        result.metadata.colorInfo.hasEmbeddedIcc =
            !result.metadata.iccProfileData.empty();
        result.metadata.colorInfo.dataSpace =
            QuickView::PixelDataSpace::EncodedSdr;
        result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
        result.metadata.colorInfo.nominalBitDepth = 8;
        std::wstring parsedName;
        ApplyJpegIccColorMetadata(chunk.chunk.bytes, chunk.chunk.size,
                                  result.metadata.colorInfo,
                                  result.metadata.hdrMetadata, &parsedName);
        if (!parsedName.empty()) {
          result.metadata.ColorSpace = parsedName;
        }
        WebPDemuxReleaseChunkIterator(&chunk);
      }

      WebPDemuxDelete(demux);
    }
  }

  WebPDecoderConfig config;
  if (!WebPInitDecoderConfig(&config))
    return E_FAIL;

  // RAII
  struct ConfigGuard {
    WebPDecBuffer *b;
    ~ConfigGuard() { WebPFreeDecBuffer(b); }
  } cGuard{&config.output};

  if (WebPGetFeatures(data, size, &config.input) != VP8_STATUS_OK)
    return E_FAIL;

  // [v6.0] Format Details
  if (config.input.format == 2)
    result.metadata.FormatDetails = L"Lossless";
  else if (config.input.format == 1)
    result.metadata.FormatDetails = L"Lossy YUV";

  // [v7.0] Append Color Mode details
  // VP8 (Lossy) is YUV 4:2:0. VP8L (Lossless) is ARGB.
  // User Request: Show YUV.
  // Already added "YUV" above for lossy.
  // For Lossless, we can add ARGB?
  if (config.input.format == 2)
    result.metadata.FormatDetails += L" ARGB";
  // else result.metadata.FormatDetails += L"";

  // [CR Logic moved to specific decoder paths to ensure correct frame
  // count/size]

  if (config.input.has_animation)
    result.metadata.FormatDetails += L" Anim";
  if (config.input.has_alpha)
    result.metadata.FormatDetails += L" Alpha";

  // 1. Animated WebP
  if (config.input.has_animation) {
    WebPData webpData = {data, size};
    WebPAnimDecoderOptions decOpts;
    WebPAnimDecoderOptionsInit(&decOpts);
    decOpts.color_mode = MODE_BGRA;
    decOpts.use_threads = 1; // [v7.1] Re-enabled per user request

    WebPAnimDecoder *dec = WebPAnimDecoderNew(&webpData, &decOpts);
    if (dec) {
      WebPAnimInfo animInfo;
      if (WebPAnimDecoderGetInfo(dec, &animInfo)) {
        uint8_t *frameBuf = nullptr;
        int timestamp = 0;

        if (ctx.checkCancel && ctx.checkCancel()) {
          WebPAnimDecoderDelete(dec);
          return E_ABORT;
        }

        if (WebPAnimDecoderGetNext(dec, &frameBuf, &timestamp) && frameBuf) {
          int w = (int)animInfo.canvas_width;
          int h = (int)animInfo.canvas_height;
          int stride = CalculateSIMDAlignedStride(w, 4);
          size_t bufSize = (size_t)stride * h;

          uint8_t *pixels = ctx.allocator(bufSize);
          if (!pixels) {
            WebPAnimDecoderDelete(dec);
            return E_OUTOFMEMORY;
          }

          // Copy with periodic cancel check
          bool aborted = false;
          for (int y = 0; y < h; ++y) {
            if (y % 64 == 0 && ctx.checkCancel && ctx.checkCancel()) {
              aborted = true;
              break;
            }
            memcpy(pixels + (size_t)y * stride, frameBuf + (size_t)y * w * 4,
                   w * 4);
          }

          if (aborted) {
            if (ctx.freeFunc)
              ctx.freeFunc(pixels);
            WebPAnimDecoderDelete(dec);
            return E_ABORT;
          }

          if (config.input.has_alpha) {
            ImageLoaderSimd::PremultiplyAlpha(pixels, w, h, stride);
          }

          result.pixels = pixels;
          result.width = w;
          result.height = h;
          result.stride = stride;
          result.format = PixelFormat::BGRA8888;
          result.success = true;

          // [v7.2] Animated WebP Info
          result.metadata.FormatDetails = L"Anim";
          bool isLossless = (config.input.format == 2);

          // Anim usually mixes frames, but base format is indicative
          if (isLossless)
            result.metadata.FormatDetails += L" Lossless ARGB";
          else
            result.metadata.FormatDetails += L" Lossy YUV";

          if (config.input.has_alpha && !isLossless)
            result.metadata.FormatDetails += L" +Alpha";

          // [CR Removed per user request]

          result.metadata.Width = config.input.width;
          result.metadata.Height = config.input.height;

          WebPAnimDecoderDelete(dec);
          return S_OK;
        }
      }
      WebPAnimDecoderDelete(dec);
    }
    // Fallback to static if anim fails?
  }

  // 2. Static WebP (Optimized Direct Decode)
  if (ctx.checkCancel && ctx.checkCancel())
    return E_ABORT;

  int finalW = config.input.width;
  int finalH = config.input.height;

  // Configure Scaling
  if (ctx.targetWidth > 0 || ctx.targetHeight > 0) {
    config.options.use_scaling = 1;

    // Fix Bug 1: Must preserve aspect ratio when scaling
    int tw = ctx.targetWidth > 0 ? ctx.targetWidth : config.input.width;
    int th = ctx.targetHeight > 0 ? ctx.targetHeight : config.input.height;

    float scaleX = (float)tw / config.input.width;
    float scaleY = (float)th / config.input.height;
    float scale = (std::min)(scaleX, scaleY);

    if (scale > 1.0f)
      scale = 1.0f; // Only downscale

    config.options.scaled_width =
        (std::max)(1, (int)(config.input.width * scale));
    config.options.scaled_height =
        (std::max)(1, (int)(config.input.height * scale));

    finalW = config.options.scaled_width;
    finalH = config.options.scaled_height;
  }

  int stride = CalculateSIMDAlignedStride(finalW, 4);
  size_t bufSize = (size_t)stride * finalH;

  uint8_t *pixels = ctx.allocator(bufSize);
  if (!pixels)
    return E_OUTOFMEMORY;

  // Direct Decode Setup
  config.output.colorspace = MODE_BGRA;
  config.output.is_external_memory = 1;
  config.output.u.RGBA.rgba = pixels;
  config.output.u.RGBA.stride = stride;
  config.output.u.RGBA.size = bufSize;
  config.options.use_threads = 1;         // Safe for Static
  config.options.no_fancy_upsampling = 1; // Speed

  if (WebPDecode(data, size, &config) != VP8_STATUS_OK) {
    if (ctx.freeFunc)
      ctx.freeFunc(pixels);
    return E_FAIL;
  }

  // In-Place Premultiply
  if (config.input.has_alpha) {
    ImageLoaderSimd::PremultiplyAlpha(pixels, finalW, finalH, stride);
  }

  result.pixels = pixels;
  result.width = finalW;
  result.height = finalH;
  result.stride = stride;
  result.format = PixelFormat::BGRA8888;
  result.success = true;

  // [v7.2] Refined WebP Info (Short & Accurate)
  // Static WebP Path
  bool isLossless = (config.input.format == 2);
  result.metadata.FormatDetails = isLossless ? L"Lossless" : L"Lossy";

  if (config.options.use_scaling)
    result.metadata.FormatDetails += L" [Scaled]";

  // Append Color Mode
  if (isLossless)
    result.metadata.FormatDetails += L" ARGB";
  else
    result.metadata.FormatDetails += L" YUV";

  if (config.input.has_alpha && !isLossless)
    result.metadata.FormatDetails += L" +Alpha";

  // [CR Removed per user request]

  result.metadata.Width = config.input.width;
  result.metadata.Height = config.input.height;

  return S_OK;
}

} // namespace WebP
} // namespace Codec
} // namespace QuickView

// [v5.0] Legacy Wrapper Removed (LoadWebPFrame)

// #endif moved up
// LoadPNG REMOVED - replaced by LoadPngWuffs (Wuffs decoder)

// ----------------------------------------------------------------------------
// WebP (libwebp)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadWebP(LPCWSTR filePath, IWICBitmap **ppBitmap,
                               ImageMetadata *pMetadata) {
  std::pmr::vector<uint8_t> webpBuf(std::pmr::get_default_resource());
  if (!ReadFileToPMR(filePath, webpBuf, {}))
    return E_FAIL;

  // [v5.0] Unified via Codec
  using namespace QuickView::Codec;

  DecodeContext ctx;
  ctx.allocator.pfn = [](void *, size_t s) -> uint8_t * {
    return new (std::nothrow) uint8_t[s];
  };
  ctx.freeFunc.pfn = [](void *, uint8_t *p) { delete[] p; };
  std::wstring details;
  ctx.pFormatDetails = &details;

  DecodeResult res;
  HRESULT hr = WebP::Load(webpBuf.data(), webpBuf.size(), ctx, res);

  if (SUCCEEDED(hr)) {
    // Copy to WIC Bitmap (WIC will own the copy)
    hr = CreateWICBitmapFromMemory(
        res.width, res.height, GUID_WICPixelFormat32bppBGRA, res.stride,
        (UINT)(res.stride * res.height), res.pixels, ppBitmap);

    // Free our buffer
    if (res.pixels)
      ctx.freeFunc(res.pixels);

    if (SUCCEEDED(hr)) {
      // [CMS] Use WebPDemux to extract ICC Profile natively
      if (pMetadata) {
        WebPData webp_data = {webpBuf.data(), webpBuf.size()};
        WebPDemuxer *demux = WebPDemux(&webp_data);
        if (demux) {
          WebPChunkIterator chunk_iter;
          if (WebPDemuxGetChunk(demux, "ICCP", 1, &chunk_iter)) {
            pMetadata->iccProfileData.assign(chunk_iter.chunk.bytes,
                                             chunk_iter.chunk.bytes +
                                                 chunk_iter.chunk.size);
            WebPDemuxReleaseChunkIterator(&chunk_iter);
          }
          WebPDemuxDelete(demux);
        }
      }
    }
    return hr;
  }

  return hr;
}

// ----------------------------------------------------------------------------
// AVIF (libavif + dav1d)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadAVIF(LPCWSTR filePath, IWICBitmap **ppBitmap,
                               ImageMetadata *pMetadata) {
  if (!filePath || !ppBitmap)
    return E_INVALIDARG;

  // Read file to memory buffer
  std::pmr::vector<uint8_t> avifBuf(std::pmr::get_default_resource());
  if (!ReadFileToPMR(filePath, avifBuf, {}))
    return E_FAIL;

  // Create Decoder
  avifDecoder *decoder = avifDecoderCreate();
  if (!decoder)
    return E_OUTOFMEMORY;

  // Enable multi-threaded decoding
  unsigned int threads = std::thread::hardware_concurrency();
  if (threads > 0) {
    decoder->maxThreads = threads;
  } else {
    decoder->maxThreads = 4; // Fallback sensible default
  }

  // Disable strict flags to improve compatibility with non-compliant or
  // experimental files
  decoder->strictFlags = AVIF_STRICT_DISABLED;

  // Set Memory Source
  avifResult result =
      avifDecoderSetIOMemory(decoder, avifBuf.data(), avifBuf.size());
  if (result != AVIF_RESULT_OK) {
    QV_LOG("AVIF_Decode", TraceLoggingString("SetIOMemory Failed", "Action"));
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  // Parse
  result = avifDecoderParse(decoder);
  if (result != AVIF_RESULT_OK) {
    QV_LOG("AVIF_Decode", TraceLoggingString("Parse Failed", "Action"));
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  // Next Image (Frame 0)
  result = avifDecoderNextImage(decoder);
  if (result != AVIF_RESULT_OK) {
    QV_LOG("AVIF_Decode", TraceLoggingString("NextImage Failed", "Action"));
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  // Convert YUV to RGB directly into WIC Bitmap

  // 1. Create target WIC Bitmap
  ComPtr<IWICBitmap> pWicBitmap;
  HRESULT hr = m_wicFactory->CreateBitmap(
      decoder->image->width, decoder->image->height,
      GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &pWicBitmap);
  if (FAILED(hr)) {
    avifDecoderDestroy(decoder);
    return hr;
  }

  // 2. Lock buffer
  ComPtr<IWICBitmapLock> pLock;
  WICRect rc = {0, 0, (INT)decoder->image->width, (INT)decoder->image->height};
  hr = pWicBitmap->Lock(&rc, WICBitmapLockWrite, &pLock);
  if (FAILED(hr)) {
    avifDecoderDestroy(decoder);
    return hr;
  }

  UINT bufSize = 0;
  BYTE *pBuf = nullptr;
  UINT stride = 0;
  pLock->GetDataPointer(&bufSize, &pBuf);
  pLock->GetStride(&stride);

  // 3. Decode to Buffer
  avifRGBImage rgb;
  avifRGBImageSetDefaults(&rgb, decoder->image);
  rgb.format = AVIF_RGB_FORMAT_BGRA;
  rgb.depth = 8;
  rgb.alphaPremultiplied = AVIF_TRUE;
  rgb.pixels = pBuf;
  rgb.rowBytes = stride;

  // Validate buffer size safe-guard
  if (bufSize < (size_t)stride * rgb.height) {
    pLock.Reset();
    avifDecoderDestroy(decoder);
    return E_OUTOFMEMORY;
  }

  result = avifImageYUVToRGB(decoder->image, &rgb);
  pLock.Reset(); // Unlock

  if (result != AVIF_RESULT_OK) {
    QV_LOG("AVIF_Decode", TraceLoggingString("YUVToRGB Failed", "Action"));
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  *ppBitmap = pWicBitmap.Detach();

  // Extract format details (bit depth)
  if (SUCCEEDED(hr)) {
    int depth = decoder->image->depth;
    wchar_t buf[32];
    swprintf_s(buf, L"%d-bit", depth);
    g_lastFormatDetails = buf;
    if (decoder->image->alphaPlane != nullptr)
      g_lastFormatDetails += L" +Alpha";

    // [CMS] Extract ICC profile
    if (pMetadata) {
      pMetadata->colorInfo.nominalBitDepth = depth;
      pMetadata->colorInfo.primaries = MapAvifPrimaries(decoder->image->colorPrimaries);
      pMetadata->colorInfo.transfer = MapAvifTransferFunction(decoder->image->transferCharacteristics);
      if (decoder->image->icc.data && decoder->image->icc.size > 0) {
        pMetadata->colorInfo.hasEmbeddedIcc = true;
        pMetadata->iccProfileData.assign(decoder->image->icc.data,
                                         decoder->image->icc.data +
                                             decoder->image->icc.size);
      }
      PopulateAvifHdrStaticMetadata(decoder->image, &pMetadata->hdrMetadata);
      if (decoder->image->gainMap) {
        g_lastFormatDetails += L" [GainMap]";
      }
      if (decoder->image->clli.maxCLL > 0 || decoder->image->clli.maxPALL > 0) {
        g_lastFormatDetails += L" [CLLI]";
      }
    }
  }

  avifDecoderDestroy(decoder);
  return hr;
}

// ----------------------------------------------------------------------------
// JPEG XL (libjxl)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadJXL(LPCWSTR filePath, IWICBitmap **ppBitmap,
                              ImageMetadata *pMetadata) {
  if (!filePath || !ppBitmap)
    return E_INVALIDARG;

  std::pmr::vector<uint8_t> jxlBuf(std::pmr::get_default_resource());
  if (!ReadFileToPMR(filePath, jxlBuf, {}))
    return E_FAIL;

  // 1. Create Decoder and Runner
  JxlDecoder *dec = JxlDecoderCreate(NULL);
  if (!dec)
    return E_OUTOFMEMORY;

  // [JXL Global Runner] Use singleton
  void *runner = CImageLoader::GetJxlRunner();
  if (!runner) {
    JxlDecoderDestroy(dec);
    return E_OUTOFMEMORY;
  }

  JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, runner);

  // 2. Subscribe to events (Drop output color profile override, extract ICC
  // instead)
  if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(
                             dec, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING |
                                      JXL_DEC_FULL_IMAGE | JXL_DEC_FRAME)) {
    // NOTE: Do NOT destroy global runner!
    JxlDecoderDestroy(dec);
    return E_FAIL;
  }

  // 3. Set Input
  JxlDecoderSetInput(dec, jxlBuf.data(), jxlBuf.size());

  JxlBasicInfo info = {};
  JxlPixelFormat format = {4, JXL_TYPE_FLOAT16, JXL_LITTLE_ENDIAN, 0}; // RGBA

  std::vector<uint8_t> pixels;
  HRESULT hr = E_FAIL;

  // 4. Decode Loop
  ComPtr<IWICBitmap> pWicBitmap = nullptr;
  ComPtr<IWICBitmapLock> pLock = nullptr;
  BYTE *pWicBuf = nullptr;
  UINT wicStride = 0;

  for (;;) {
    JxlDecoderStatus status = JxlDecoderProcessInput(dec);

    if (status == JXL_DEC_ERROR) {
      hr = E_FAIL;
      break;
    } else if (status == JXL_DEC_SUCCESS) {
      hr = S_OK;
      break;
    } else if (status == JXL_DEC_BASIC_INFO) {
      if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec, &info)) {
        hr = E_FAIL;
        break;
      }
      if (pMetadata) {
        // Note: do NOT set HasEmbeddedColorProfile from uses_original_profile.
        // That flag controls XYB transform, not whether an ICC exists.
      }
      // Removed Force sRGB output color profile so original color gets
      // preserved.

      // [Optimization] Create WIC Bitmap Early and Lock
      hr = m_wicFactory->CreateBitmap(info.xsize, info.ysize,
                                      GUID_WICPixelFormat64bppRGBAHalf,
                                      WICBitmapCacheOnDemand, &pWicBitmap);
      if (SUCCEEDED(hr)) {
        WICRect rc = {0, 0, (INT)info.xsize, (INT)info.ysize};
        hr = pWicBitmap->Lock(&rc, WICBitmapLockWrite, &pLock);
        if (SUCCEEDED(hr)) {
          UINT bufSize = 0;
          pLock->GetDataPointer(&bufSize, &pWicBuf);
          pLock->GetStride(&wicStride);
        }
      }
    } else if (status == JXL_DEC_COLOR_ENCODING) {
      if (pMetadata) {
        // Always extract ICC profile for ColorSpace name
        size_t icc_size = 0;
        JxlColorProfileTarget target = JXL_COLOR_PROFILE_TARGET_ORIGINAL;
        if (JXL_DEC_SUCCESS == JxlDecoderGetICCProfileSize(dec, target, &icc_size) && icc_size > 0) {
          pMetadata->iccProfileData.resize(icc_size);
          if (JXL_DEC_SUCCESS ==
              JxlDecoderGetColorAsICCProfile(dec, target,
                                             pMetadata->iccProfileData.data(),
                                             icc_size)) {
            pMetadata->colorInfo.hasEmbeddedIcc = true;
            std::wstring desc = CImageLoader::ParseICCProfileName(
                pMetadata->iccProfileData.data(), icc_size);
            if (!desc.empty())
              pMetadata->ColorSpace = desc;
          } else {
            pMetadata->iccProfileData.clear();
          }
        }

        JxlColorEncoding colorEncoding = {};
        if (JXL_DEC_SUCCESS !=
            JxlDecoderGetColorAsEncodedProfile(dec, target, &colorEncoding)) {
          if (target != JXL_COLOR_PROFILE_TARGET_DATA) {
            target = JXL_COLOR_PROFILE_TARGET_DATA;
            JxlDecoderGetColorAsEncodedProfile(dec, target, &colorEncoding);
          }
        }
        if (colorEncoding.color_space != JXL_COLOR_SPACE_UNKNOWN) {
          const QuickView::TransferFunction transfer =
              MapJxlTransferFunction(colorEncoding.transfer_function);
          const QuickView::ColorPrimaries primaries =
              MapJxlPrimaries(colorEncoding.primaries);
          pMetadata->colorInfo.transfer = transfer;
          pMetadata->colorInfo.primaries = primaries;
          pMetadata->colorInfo.nominalBitDepth =
              static_cast<uint8_t>((std::min)(info.bits_per_sample, 255u));
          pMetadata->colorInfo.dataSpace =
              (transfer == QuickView::TransferFunction::PQ ||
               transfer == QuickView::TransferFunction::HLG)
                  ? QuickView::PixelDataSpace::EncodedHdr
                  : QuickView::PixelDataSpace::EncodedSdr;
          pMetadata->hdrMetadata.isValid = true;
          pMetadata->hdrMetadata.transfer = transfer;
          pMetadata->hdrMetadata.primaries = primaries;
          pMetadata->hdrMetadata.isSceneLinear =
              (pMetadata->hdrMetadata.transfer ==
               QuickView::TransferFunction::Linear);
          pMetadata->hdrMetadata.isHdr = pMetadata->hdrMetadata.transfer ==
                                             QuickView::TransferFunction::PQ ||
                                         pMetadata->hdrMetadata.transfer ==
                                             QuickView::TransferFunction::HLG;
        }

        // [Phase 18] Determine HasEmbeddedColorProfile from encoded parameters
        if (!pMetadata->HasEmbeddedColorProfile.has_value()) {
          if (colorEncoding.color_space != JXL_COLOR_SPACE_UNKNOWN)
            pMetadata->HasEmbeddedColorProfile = !IsJxlDefaultSrgb(colorEncoding);
          else
            pMetadata->HasEmbeddedColorProfile = true; // Custom ICC → tagged
        }
      }
    } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
      size_t bufferSize = 0;
      if (JXL_DEC_SUCCESS !=
          JxlDecoderImageOutBufferSize(dec, &format, &bufferSize)) {
        hr = E_FAIL;
        break;
      }

      // [Optimization] Use WIC buffer if stride matches
      if (pWicBuf && wicStride == info.xsize * 8) {
        if (JXL_DEC_SUCCESS !=
            JxlDecoderSetImageOutBuffer(dec, &format, pWicBuf, bufferSize)) {
          hr = E_FAIL;
          break;
        }
      } else {
        if (pixels.size() < bufferSize) {
          pixels.resize(bufferSize);
        }
        if (JXL_DEC_SUCCESS != JxlDecoderSetImageOutBuffer(
                                   dec, &format, pixels.data(), bufferSize)) {
          hr = E_FAIL;
          break;
        }
      }
    } else if (status == JXL_DEC_FULL_IMAGE) {
      hr = S_OK;
      break;
    } else if (status == JXL_DEC_FRAME) {
      // Continue to next event
    } else {
      hr = E_FAIL;
      break;
    }
  }

  if (SUCCEEDED(hr)) {
    if (!pixels.empty()) {
      // Fallback: Intermediate buffer used
      hr = CreateWICBitmapFromMemory(
          info.xsize, info.ysize, GUID_WICPixelFormat64bppRGBAHalf,
          info.xsize * 8, (UINT)pixels.size(), pixels.data(), ppBitmap);
    } else if (pWicBitmap) {
      // Optimization: Direct WIC buffer used
      pLock.Reset(); // Unlock
      *ppBitmap = pWicBitmap.Detach();
    }

    if (pMetadata && SUCCEEDED(hr)) {
      CImageLoader::PopulateFormatDetails(
          pMetadata, L"JXL", info.bits_per_sample, info.uses_original_profile,
          info.alpha_bits > 0, info.have_animation == JXL_TRUE);
    }
  }

  // Clean up if something failed mid-way or if we detached
  pLock.Reset();
  pWicBitmap.Reset();

  // NOTE: Do NOT destroy global runner!
  JxlDecoderDestroy(dec);
  return hr;
}

// ----------------------------------------------------------------------------
// RAW (LibRaw)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadRaw(LPCWSTR filePath, IWICBitmap **ppBitmap,
                              bool forceFullDecode,
                              [[maybe_unused]] ImageMetadata *pMetadata) {
  if (!filePath || !ppBitmap)
    return E_INVALIDARG;

  // Allocate LibRaw on heap to avoid ~750 KB stack frame overflow
  std::unique_ptr<LibRaw> rawPtr(new (std::nothrow) LibRaw());
  if (!rawPtr)
    return E_OUTOFMEMORY;
  LibRaw &RawProcessor = *rawPtr;
#ifdef _WIN32
  if (RawProcessor.open_file(filePath) != LIBRAW_SUCCESS)
    return E_FAIL;
#else
  std::string pathUtf8;
  int len = WideCharToMultiByte(CP_UTF8, 0, filePath, -1, NULL, 0, NULL, NULL);
  if (len > 0) {
    pathUtf8.resize(len);
    WideCharToMultiByte(CP_UTF8, 0, filePath, -1, &pathUtf8[0], len, NULL, NULL);
    pathUtf8.pop_back();
  }
  if (RawProcessor.open_file(pathUtf8.c_str()) != LIBRAW_SUCCESS)
    return E_FAIL;
#endif

  // [Fix] Capture RAW orientation early (same mapping as LoadImageUnified RAW Codec)
  int flip = RawProcessor.imgdata.sizes.flip;
  int exifOrientation = 1;
  if (flip == 3)
    exifOrientation = 3; // 180
  else if (flip == 6)
    exifOrientation = 6; // 90 CW
  else if (flip == 5)
    exifOrientation = 8; // 90 CCW
  else if (flip == 1)
    exifOrientation = 2; // Flip X
  else if (flip == 2)
    exifOrientation = 4; // Flip Y
  else if (flip == 4)
    exifOrientation = 5; // Transpose
  else if (flip == 7)
    exifOrientation = 7; // Transverse

  // 1. Try Unpack Thumbnail (Embedded Preview) - FASTEST
  if (!forceFullDecode && RawProcessor.unpack_thumb() == LIBRAW_SUCCESS) {
    int err = 0;
    libraw_processed_image_t *thumb = RawProcessor.dcraw_make_mem_thumb(&err);

    if (thumb) {
      if (thumb->type == LIBRAW_IMAGE_JPEG) {
        // High-compatibility TurboJPEG decompression (Consistent with RawCodec::Load)
        DecodeContext ctx;
        ctx.allocator.pfn = [](void *, size_t s) -> uint8_t * {
          return new (std::nothrow) uint8_t[s];
        };
        ctx.freeFunc.pfn = [](void *, uint8_t *p) { delete[] p; };

        DecodeResult result;
        HRESULT hr = JPEG::Load(reinterpret_cast<const uint8_t *>(thumb->data),
                                thumb->data_size, ctx, result);
        if (SUCCEEDED(hr) && result.pixels && result.width > 0 && result.height > 0) {
          hr = CreateWICBitmapCopy(
              result.width, result.height, GUID_WICPixelFormat32bppBGRA,
              result.stride, (UINT)(result.stride * result.height),
              result.pixels, ppBitmap);
          ctx.freeFunc(result.pixels);
          if (SUCCEEDED(hr)) {
            g_lastExifOrientation = (result.metadata.ExifOrientation > 1)
                                        ? result.metadata.ExifOrientation
                                        : exifOrientation;
            RawProcessor.dcraw_clear_mem(thumb);
            return S_OK; // Success with TurboJPEG Embedded Preview!
          }
        } else if (result.pixels) {
          ctx.freeFunc(result.pixels);
        }
      } else if (thumb->type == LIBRAW_IMAGE_BITMAP) {
        // Bitmap Thumbnail (RGB 24bpp -> BGRA 32bpp standalone copy via Google Highway SIMD)
        if (thumb->bits == 8 && thumb->colors == 3) {
          const UINT width = thumb->width;
          const UINT height = thumb->height;
          const UINT dstStride = width * 4;
          std::vector<uint8_t> bgraPixels((size_t)dstStride * height);
          ImageLoaderSimd::ConvertRGBToBGRA(reinterpret_cast<const uint8_t*>(thumb->data), bgraPixels.data(), width, height, dstStride);
          HRESULT hr = CreateWICBitmapCopy(
              width, height, GUID_WICPixelFormat32bppBGRA, dstStride,
              (UINT)bgraPixels.size(), bgraPixels.data(), ppBitmap);
          if (SUCCEEDED(hr)) {
            g_lastExifOrientation = exifOrientation;
            RawProcessor.dcraw_clear_mem(thumb);
            return hr; // Success with Bitmap Preview!
          }
        }
      }
      RawProcessor.dcraw_clear_mem(thumb);
    }
  }

  // 2. Full RAW Decode (LibRaw Demosaic)
  RawProcessor.imgdata.params.use_camera_wb = 1;
  RawProcessor.imgdata.params.use_auto_wb = 1; // Fallback to Auto-WB if camera WB is missing
  RawProcessor.imgdata.params.use_camera_matrix = 3; // Use camera color matrix
  RawProcessor.imgdata.params.no_auto_bright = 1; // Disable auto brightness guessing
  RawProcessor.imgdata.params.highlight = 0; // Natural highlight clip
  RawProcessor.imgdata.params.exp_correc = 0; // Preserve linear dynamic range
  RawProcessor.imgdata.params.exp_shift = 1.0f;
  RawProcessor.imgdata.params.gamm[0] = 1.0 / 2.222; // Standard sRGB Gamma curve
  RawProcessor.imgdata.params.gamm[1] = 4.5;
  RawProcessor.imgdata.params.user_qual = 2; // AHD (Standard Quality)
  RawProcessor.imgdata.params.half_size = 0;
  RawProcessor.imgdata.params.output_bps = 8; // Guarantee 8-bit output
  RawProcessor.imgdata.params.output_color = 1; // Guarantee sRGB
  RawProcessor.imgdata.params.user_flip = 0; // Sensor orientation (UI handles rotation)

  if (RawProcessor.unpack() != LIBRAW_SUCCESS)
    return E_FAIL;
  if (RawProcessor.dcraw_process() != LIBRAW_SUCCESS)
    return E_FAIL;

  libraw_processed_image_t *image = RawProcessor.dcraw_make_mem_image();
  if (!image)
    return E_FAIL;

  HRESULT hr = E_FAIL;

  if (image->type == LIBRAW_IMAGE_BITMAP && image->colors == 3) {
    const UINT width = image->width;
    const UINT height = image->height;
    const UINT dstStride = width * 4;
    std::vector<uint8_t> bgraPixels((size_t)dstStride * height);
    uint8_t* dst = bgraPixels.data();

    if (image->bits == 8) {
      // Highway SIMD + OpenMP multi-core accelerated conversion
      ImageLoaderSimd::ConvertRGBToBGRA(reinterpret_cast<const uint8_t*>(image->data), dst, width, height, dstStride);
    } else if (image->bits == 16) {
      const uint16_t* src = reinterpret_cast<const uint16_t*>(image->data);
      for (UINT y = 0; y < height; ++y) {
        const uint16_t* s = src + (size_t)y * (width * 3);
        uint8_t* d = dst + (size_t)y * dstStride;
        for (UINT x = 0; x < width; ++x) {
          d[x * 4 + 0] = static_cast<uint8_t>(s[x * 3 + 2] >> 8); // B
          d[x * 4 + 1] = static_cast<uint8_t>(s[x * 3 + 1] >> 8); // G
          d[x * 4 + 2] = static_cast<uint8_t>(s[x * 3 + 0] >> 8); // R
          d[x * 4 + 3] = 255;                                     // A
        }
      }
    }

    hr = CreateWICBitmapCopy(width, height, GUID_WICPixelFormat32bppBGRA,
                             dstStride, (UINT)bgraPixels.size(), bgraPixels.data(),
                             ppBitmap);
  }

  if (SUCCEEDED(hr)) {
    // Bitmap is un-rotated (user_flip=0). Store real orientation.
    g_lastExifOrientation = exifOrientation;
  }

  RawProcessor.dcraw_clear_mem(image);
  return hr;
}

HRESULT CImageLoader::LoadToMemory(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                   std::wstring *pLoaderName,
                                   bool forceFullDecode,
                                   CancelPredicate checkCancel, int targetWidth,
                                   int targetHeight, uint32_t frameIndex,
                                   uint32_t *outFrameCount) {
  if (!filePath || !ppBitmap)
    return E_INVALIDARG;

  // Clear previous state to avoid residue when switching formats
  g_lastFormatDetails.clear();
  g_lastExifOrientation = 0; // Reset to 0 ("not set by decoder")

  std::wstring physicalPath = filePath;
  uint32_t resolvedFrameIndex = frameIndex;
  {
    std::wstring hostPath;
    uint32_t vIdx = 0;
    if (ResolveMultiPageVirtualPath(filePath, hostPath, vIdx)) {
      physicalPath = std::move(hostPath);
      resolvedFrameIndex = vIdx;
    }
  }
  LPCWSTR targetFilePath = physicalPath.c_str();

  std::wstring path = physicalPath;
  std::transform(path.begin(), path.end(), path.begin(), ::towlower);

  // -------------------------------------------------------------
  // Architecture Upgrade: Robust Format Detection & Fallback
  // -------------------------------------------------------------

  // 1. Detect Format
  std::wstring detectedFmt = DetectFormatFromContent(targetFilePath);

  // -------------------------------------------------------------
  // Architecture Upgrade: Priority-Based Loading
  // -------------------------------------------------------------

  // 1. High-Performance Special Format Loaders (Bypass WIC)
  if (detectedFmt == L"JPEG") {
    HRESULT hr = LoadJPEG(targetFilePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"libjpeg-turbo";
      return S_OK;
    }
  } else if (detectedFmt == L"PNG") {
    HRESULT hr =
        LoadPngWuffs(filePath, ppBitmap, checkCancel); // Wuffs is faster/safer
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Wuffs PNG";
      return S_OK;
    }
  } else if (detectedFmt == L"WebP") {
    HRESULT hr = LoadWebP(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"libwebp";
      return S_OK;
    }
  } else if (detectedFmt == L"AVIF" ||
             ((detectedFmt == L"Unknown") &&
              (path.ends_with(L".avif") || path.ends_with(L".avifs")))) {
    HRESULT hr = LoadAVIF(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName) {
        *pLoaderName = L"libavif";
      }
      return S_OK;
    }
  } else if (detectedFmt == L"JXL") {
    HRESULT hr = LoadJXL(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"libjxl";
      return S_OK;
    }
  } else if (detectedFmt == L"GIF") {
    HRESULT hr = LoadGifWuffs(filePath, ppBitmap, checkCancel);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Wuffs GIF";
      return S_OK;
    }
  } else if (detectedFmt == L"BMP") {
    HRESULT hr = LoadBmpWuffs(filePath, ppBitmap, checkCancel);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Wuffs BMP";
      return S_OK;
    }
  } else if (detectedFmt == L"TGA") {
    HRESULT hr = LoadTgaWuffs(filePath, ppBitmap, checkCancel);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Wuffs TGA";
      return S_OK;
    }
  } else if (detectedFmt == L"WBMP") {
    HRESULT hr = LoadWbmpWuffs(filePath, ppBitmap, checkCancel);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Wuffs WBMP";
      return S_OK;
    }
  } else if (detectedFmt == L"PSD") {
    HRESULT hr = LoadStbImage(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Stb Image (PSD)";
      return S_OK;
    }

    // PSB path: try native composite decoder (Raw/RLE).
    std::vector<uint8_t> psdBuf;
    if (ReadFileToVector(filePath, psdBuf)) {
      DecodeContext decodeCtx;
      decodeCtx.allocator.pfn = [](void *, size_t s) -> uint8_t * {
        return new (std::nothrow) uint8_t[s];
      };
      decodeCtx.freeFunc.pfn = [](void *, uint8_t *p) { delete[] p; };
      decodeCtx.checkCancel = checkCancel;

      DecodeResult decodeRes;
      hr = QuickView::Codec::PsdComposite::Load(psdBuf.data(), psdBuf.size(),
                                                decodeCtx, decodeRes);
      if (SUCCEEDED(hr) && decodeRes.success && decodeRes.pixels) {
        const UINT cb = static_cast<UINT>(decodeRes.stride * decodeRes.height);
        hr = CreateWICBitmapFromMemory(
            decodeRes.width, decodeRes.height, GUID_WICPixelFormat32bppPBGRA,
            decodeRes.stride, cb, decodeRes.pixels, ppBitmap);
        decodeCtx.freeFunc(decodeRes.pixels);
        if (SUCCEEDED(hr)) {
          if (pLoaderName)
            *pLoaderName = decodeRes.metadata.LoaderName.empty()
                               ? L"PSB Composite"
                               : decodeRes.metadata.LoaderName;
          return S_OK;
        }
      } else if (decodeRes.pixels) {
        decodeCtx.freeFunc(decodeRes.pixels);
      }

      // Fallback to embedded JPEG preview if full composite decode fails.
      PreviewExtractor::ExtractedData exData;
      if (PreviewExtractor::ExtractFromPSD(psdBuf.data(), psdBuf.size(),
                                           exData) &&
          exData.IsValid() && exData.size <= static_cast<size_t>(MAXDWORD)) {
        ComPtr<IWICStream> stream;
        hr = m_wicFactory->CreateStream(&stream);
        if (SUCCEEDED(hr)) {
          hr = stream->InitializeFromMemory(const_cast<BYTE *>(exData.pData),
                                            static_cast<DWORD>(exData.size));
        }

        ComPtr<IWICBitmapDecoder> decoder;
        if (SUCCEEDED(hr)) {
          hr = m_wicFactory->CreateDecoderFromStream(
              stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
        }

        ComPtr<IWICBitmapFrameDecode> frame;
        if (SUCCEEDED(hr))
          hr = decoder->GetFrame(0, &frame);

        ComPtr<IWICFormatConverter> converter;
        if (SUCCEEDED(hr))
          hr = m_wicFactory->CreateFormatConverter(&converter);
        if (SUCCEEDED(hr)) {
          hr = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.f,
                                     WICBitmapPaletteTypeMedianCut);
        }
        if (SUCCEEDED(hr)) {
          hr = m_wicFactory->CreateBitmapFromSource(
              converter.Get(), WICBitmapCacheOnLoad, ppBitmap);
        }
        if (SUCCEEDED(hr)) {
          if (pLoaderName)
            *pLoaderName = L"PSD Preview (Embedded JPEG)";
          return S_OK;
        }
      }
    }
  } else if (detectedFmt == L"HDR") {
    HRESULT hr = LoadStbImage(filePath, ppBitmap, true); // float
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Stb Image (HDR)";
      return S_OK;
    }
  } else if (detectedFmt == L"PIC") {
    HRESULT hr = LoadStbImage(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Stb Image (PIC)";
      return S_OK;
    }
  } else if (detectedFmt == L"PNM") {
    // Try Wuffs first (safer), fallback to Stb? Not needed, Wuffs covers well.
    HRESULT hr = LoadNetpbmWuffs(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Wuffs NetPBM";
      return S_OK;
    }
  } else if (detectedFmt == L"EXR") {
    HRESULT hr = LoadTinyExrImage(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"TinyEXR";
      return S_OK;
    }
  }
  // NanoSVG Removed
  else if (detectedFmt == L"QOI") {
    HRESULT hr = LoadQoiWuffs(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Wuffs QOI";
      return S_OK;
    }
  } else if (detectedFmt == L"PCX") {
    HRESULT hr = LoadPCX(filePath, ppBitmap);
    if (SUCCEEDED(hr)) {
      if (pLoaderName)
        *pLoaderName = L"Custom PCX";
      return S_OK;
    }
  }

  // 2. Handle TIFF (CR2, NEF, ARW often identify as TIFF via Magic Bytes)
  else if (detectedFmt == L"TIFF") {
    // Check if it's actually a RAW file based on extension
    if (QuickView::IsRawPath(path)) {
      HRESULT hr = LoadRaw(filePath, ppBitmap, forceFullDecode);
      if (SUCCEEDED(hr)) {
        if (pLoaderName)
          *pLoaderName =
              forceFullDecode ? L"LibRaw (Full)" : L"LibRaw (Preview)";
        return S_OK;
      }
    }
    // If no RAW extension, fall through to WIC (Standard TIFF)
  }

  // RAW Check (no magic bytes usually reliable OR falls into Unknown)
  if (detectedFmt == L"Unknown") {
    // Check extension
    if (QuickView::IsRawPath(path)) {
      HRESULT hr = LoadRaw(filePath, ppBitmap, forceFullDecode);
      if (SUCCEEDED(hr)) {
        if (pLoaderName)
          *pLoaderName =
              forceFullDecode ? L"LibRaw (Full)" : L"LibRaw (Preview)";
        return S_OK;
      }
    }
    // NanoSVG Removed
    else if (path.ends_with(L".tga")) {
      HRESULT hr = LoadTgaWuffs(filePath, ppBitmap);
      if (SUCCEEDED(hr)) {
        if (pLoaderName)
          *pLoaderName = L"Wuffs TGA";
        return S_OK;
      }
    } else if (path.ends_with(L".avif")) {
      HRESULT hr = LoadAVIF(filePath, ppBitmap);
      if (SUCCEEDED(hr)) {
        if (pLoaderName)
          *pLoaderName = L"libavif";
        return S_OK;
      }
    } else if (path.ends_with(L".hdr") || path.ends_with(L".pic")) {
      HRESULT hr = LoadStbImage(filePath, ppBitmap, true);
      if (SUCCEEDED(hr)) {
        if (pLoaderName)
          *pLoaderName = L"Stb Image (HDR)";
        return S_OK;
      }
    } else if (path.ends_with(L".exr")) {
      HRESULT hr = LoadTinyExrImage(filePath, ppBitmap);
      if (SUCCEEDED(hr)) {
        if (pLoaderName)
          *pLoaderName = L"TinyEXR";
        return S_OK;
      }
    } else if (path.ends_with(L".psd") || path.ends_with(L".psb")) {
      HRESULT hr = LoadStbImage(filePath, ppBitmap);
      if (SUCCEEDED(hr)) {
        if (pLoaderName)
          *pLoaderName = L"Stb Image (PSD)";
        return S_OK;
      }
    }
  }

  // 3. Robust Fallback to WIC (Standard Loading)
  if (!m_wicFactory)
    return E_POINTER;

  if (pLoaderName && pLoaderName->empty())
    *pLoaderName = L"WIC (Fallback)";

  // 1. Load Lazy Source
  ComPtr<IWICBitmapSource> source;
  // Note: Can't use this->LoadFromFile nicely if we want to avoid double-open,
  // but LoadFromFile uses WIC factory directly. Let's just use the WIC path
  // inline or call existing helper. Re-use existing WIC fallback logic:

  ComPtr<IWICBitmapDecoder> decoder;
  HRESULT hr = E_FAIL;

  // [v10.4 Optimization] Fast path for WIC using memory-mapped IStream instead of File IStream.
  // This completely eliminates the severe small-read penalty of WIC's default file stream
  // on uncompressed or tiled formats (e.g. large TIFFs).
  QuickView::MappedFile fileMap(targetFilePath);
  ComPtr<IWICStream> stream;
  
  if (fileMap.IsValid() && fileMap.size() <= 0xFFFFFFFF) {
    if (SUCCEEDED(m_wicFactory->CreateStream(&stream))) {
      if (SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(fileMap.data()), static_cast<DWORD>(fileMap.size())))) {
        hr = m_wicFactory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
            &decoder);
      }
    }
  }

  // Fallback to filename stream if memory mapping or init failed
  if (FAILED(hr)) {
    hr = m_wicFactory->CreateDecoderFromFilename(
        targetFilePath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
        &decoder);
  }

  if (FAILED(hr))
    return hr;

  UINT wicFrameCount = 1;
  if (SUCCEEDED(decoder->GetFrameCount(&wicFrameCount)) && outFrameCount) {
    *outFrameCount = wicFrameCount;
  }
  const UINT safeFrameIdx = (resolvedFrameIndex < wicFrameCount) ? resolvedFrameIndex : 0;

  ComPtr<IWICBitmapFrameDecode> frame;
  hr = decoder->GetFrame(safeFrameIdx, &frame);
  if (FAILED(hr))
    return hr;

  // [v4.1] Native WIC Downscaling Support (IWICBitmapScaler)
  // For HEIC, HEIF, and TIFF, if Titan demands an LOD=1 base scale, we scale
  // natively here.
  ComPtr<IWICBitmapSource> finalSource = frame;

  // First, try fast native decoder-level scaling (IWICBitmapSourceTransform)
  bool usedNativeScaling = false;

  WICPixelFormatGUID srcFormat;
  frame->GetPixelFormat(&srcFormat);
  bool isExtendedRange = IsWicExtendedRangeFormat(srcFormat);

  bool isHdrSource = isExtendedRange ||
                     IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppRGBA) ||
                     IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppPRGBA) ||
                     IsEqualGUID(srcFormat, GUID_WICPixelFormat64bppRGB) ||
                     IsEqualGUID(srcFormat, GUID_WICPixelFormat48bppRGB) ||
                     IsEqualGUID(srcFormat, GUID_WICPixelFormat32bppRGBA1010102);

  bool isScalerUnsupported = isHdrSource;

  if (targetWidth > 0 && targetHeight > 0) {
    UINT width, height;
    if (SUCCEEDED(frame->GetSize(&width, &height)) &&
        (width > (UINT)targetWidth || height > (UINT)targetHeight)) {
      // Find proportional size
      float scaleW = (float)targetWidth / width;
      float scaleH = (float)targetHeight / height;
      float scale = (std::min)(scaleW, scaleH);

      UINT finalW = (UINT)(width * scale + 0.5f);
      UINT finalH = (UINT)(height * scale + 0.5f);
      if (finalW < 1)
        finalW = 1;
      if (finalH < 1)
        finalH = 1;

      // Try IWICBitmapSourceTransform for ultra-fast codec-level scale (HEVC
      // natively supports this)
      ComPtr<IWICBitmapSourceTransform> pTransform;
      if (SUCCEEDED(frame.As(&pTransform))) {
        UINT actualW = finalW, actualH = finalH;
        if (SUCCEEDED(pTransform->GetClosestSize(&actualW, &actualH))) {
          finalW = actualW;
          finalH = actualH;

          WICPixelFormatGUID requestedFormat =
              isHdrSource ? GUID_WICPixelFormat64bppRGBAHalf
                          : GUID_WICPixelFormat32bppPBGRA;
          WICPixelFormatGUID decodeFormat = requestedFormat;
          if (SUCCEEDED(pTransform->GetClosestPixelFormat(&decodeFormat))) {
            ComPtr<IWICBitmap> tempBitmap;
            if (SUCCEEDED(m_wicFactory->CreateBitmap(
                    finalW, finalH, decodeFormat, WICBitmapCacheOnDemand,
                    &tempBitmap))) {
              WICRect rect = {0, 0, (INT)finalW, (INT)finalH};
              ComPtr<IWICBitmapLock> lock;
              if (SUCCEEDED(
                      tempBitmap->Lock(&rect, WICBitmapLockWrite, &lock))) {
                UINT stride = 0;
                UINT cbBufferSize = 0;
                BYTE *pv = nullptr;
                if (SUCCEEDED(lock->GetStride(&stride)) &&
                    SUCCEEDED(lock->GetDataPointer(&cbBufferSize, &pv))) {
                  if (SUCCEEDED(pTransform->CopyPixels(
                          nullptr, finalW, finalH, &decodeFormat,
                          WICBitmapTransformRotate0, stride, cbBufferSize,
                          pv))) {
                    finalSource = tempBitmap;
                    if (pLoaderName)
                      *pLoaderName += L" [WIC Native Transform]";
                    usedNativeScaling = true;
                    srcFormat = decodeFormat;
                  }
                }
              }
            }
          }
        }
      }

      // Skip WIC Scaler for unsupported formats to prevent WinRT originate
      // errors
      if (!usedNativeScaling && !isScalerUnsupported) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(m_wicFactory->CreateBitmapScaler(&scaler))) {
          if (SUCCEEDED(scaler->Initialize(frame.Get(), finalW, finalH,
                                           WICBitmapInterpolationModeFant))) {
            finalSource = scaler;
            if (pLoaderName)
              *pLoaderName += L" [WIC Scaler]";
            usedNativeScaling = true;
          }
        }
      }
    }
  }

  // 2. Convert to D2D Compatible Format (PBGRA32 or 128bppRGBAFloat for HDR)
  ComPtr<IWICFormatConverter> converter;
  hr = m_wicFactory->CreateFormatConverter(&converter);
  if (FAILED(hr))
    return hr;

  // Re-evaluate high precision to include 16-bit integers like HEIC
  // so we retain HDR dynamic range via 64bppRGBAHalf (FP16 linear scRGB).
  bool isHighPrecision = isHdrSource;

  // Restore HDR for thumbnails!
  WICPixelFormatGUID targetFormat = isHighPrecision
                                        ? GUID_WICPixelFormat64bppRGBAHalf
                                        : GUID_WICPixelFormat32bppPBGRA;

  hr = converter->Initialize(finalSource.Get(), // Use frame source
                             targetFormat, WICBitmapDitherTypeNone, nullptr,
                             0.f, WICBitmapPaletteTypeMedianCut);
  if (FAILED(hr)) {
    // Fallback to PBGRA if float conversion is not supported
    targetFormat = GUID_WICPixelFormat32bppPBGRA;
    hr = converter->Initialize(finalSource.Get(), targetFormat,
                               WICBitmapDitherTypeNone, nullptr, 0.f,
                               WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr))
      return hr;
  }

  // 3. Force Decode to Memory
  HRESULT hrBitmap = m_wicFactory->CreateBitmapFromSource(
      converter.Get(), WICBitmapCacheOnLoad, ppBitmap);

  if (SUCCEEDED(hrBitmap) && pLoaderName && pLoaderName->contains(L"WIC") &&
      !usedNativeScaling) {
    UINT w = 0, h = 0;
    (*ppBitmap)->GetSize(&w, &h);
    wchar_t buf[32];
    swprintf_s(buf, L" [%u\u00d7%u]", w, h);
    *pLoaderName += buf;
  }

  return hrBitmap;
}

// ============================================================================
// Helper: Chunked Read with Cancel Check

// ============================================================================
// LibJpeg Deep Implementation (Scanline Cancellation)
// ============================================================================
// ============================================================================
// [v4.2] Codec::JPEG Implementation (Deep Cancel + Scaling)
// ============================================================================
namespace QuickView {
namespace Codec {
// ====================================================================
// [Ultra HDR] JPEG Gain Map Asset Extraction (ISO 21496-1)
// ====================================================================
// Stateless utility functions for extracting multi-layer data from
// Ultra HDR JPEGs. NO composition is performed here — all data is
// packaged into GpuShaderPayload + AuxLayer for GPU-side baking.
// ====================================================================
namespace UltraHdr {
static bool ContainsUltraHdrXmpSignature(const uint8_t *xmpData,
                                         size_t xmpLen) {
  if (!xmpData || xmpLen < 10)
    return false;
  std::string xml(reinterpret_cast<const char *>(xmpData), xmpLen);
  return xml.find("hdrgm:") != std::string::npos ||
         xml.find("HDRGainMap") != std::string::npos ||
         xml.find("GainMapMin") != std::string::npos ||
         xml.find("GainMapMax") != std::string::npos ||
         xml.find("HDRCapacityMax") != std::string::npos ||
         xml.find("GContainer") != std::string::npos;
}

// Extract float value from XMP attribute: attrName="value"
static bool FindXmpAttr(const std::string &xml, const char *attrName,
                        float *out) {
  auto pos = xml.find(attrName);
  if (pos == std::string::npos)
    return false;
  pos += strlen(attrName);
  auto q1 = xml.find('"', pos);
  if (q1 == std::string::npos)
    q1 = xml.find('\'', pos);
  if (q1 == std::string::npos)
    return false;
  char qc = xml[q1];
  auto q2 = xml.find(qc, q1 + 1);
  if (q2 == std::string::npos)
    return false;
  char buf[64] = {};
  size_t len = (std::min)((size_t)(q2 - q1 - 1), (size_t)63);
  memcpy(buf, xml.c_str() + q1 + 1, len);
  char *ep = nullptr;
  *out = strtof(buf, &ep);
  return (ep != buf);
}

// Extract 1 or 3 float values from XMP attribute OR <tagBase><rdf:Seq><rdf:li>...</rdf:li></rdf:Seq></tagBase>
static bool FindXmpFloatArray(const std::string &xml, const char *tagBase,
                              float out[3]) {
  std::string attrName = std::string(tagBase) + "=";
  float scalar = 0.0f;
  if (FindXmpAttr(xml, attrName.c_str(), &scalar)) {
    out[0] = out[1] = out[2] = scalar;
    return true;
  }

  const std::string openPrefix = std::string("<") + tagBase;
  size_t searchPos = 0;
  while (searchPos < xml.size()) {
    const size_t tagPos = xml.find(openPrefix, searchPos);
    if (tagPos == std::string::npos)
      break;
    const size_t afterPrefix = tagPos + openPrefix.size();
    if (afterPrefix >= xml.size())
      break;
    const char nextCh = xml[afterPrefix];
    if (nextCh != '>' && nextCh != ' ' && nextCh != '\t' && nextCh != '\r' &&
        nextCh != '\n') {
      searchPos = afterPrefix;
      continue;
    }
    const size_t gtPos = xml.find('>', afterPrefix);
    if (gtPos == std::string::npos)
      break;
    if (gtPos > afterPrefix && xml[gtPos - 1] == '/') {
      searchPos = gtPos + 1;
      continue;
    }
    const std::string closeTag = std::string("</") + tagBase + ">";
    const size_t closePos = xml.find(closeTag, gtPos + 1);
    if (closePos == std::string::npos)
      break;

    float vals[3] = {};
    int count = 0;
    size_t cur = gtPos + 1;
    while (cur < closePos && count < 3) {
      const size_t liStart = xml.find("<rdf:li", cur);
      if (liStart == std::string::npos || liStart >= closePos)
        break;
      const size_t liGt = xml.find('>', liStart + 7);
      if (liGt == std::string::npos || liGt >= closePos)
        break;
      const size_t liClose = xml.find("</rdf:li>", liGt + 1);
      if (liClose == std::string::npos || liClose > closePos)
        break;

      size_t valStart = liGt + 1;
      while (valStart < liClose &&
             (xml[valStart] == ' ' || xml[valStart] == '\t' ||
              xml[valStart] == '\r' || xml[valStart] == '\n')) {
        ++valStart;
      }
      char buf[64] = {};
      const size_t valLen = (std::min)(liClose - valStart, size_t{63});
      memcpy(buf, xml.data() + valStart, valLen);
      char *ep = nullptr;
      const float parsed = strtof(buf, &ep);
      if (ep != buf) {
        vals[count++] = parsed;
      }
      cur = liClose + 9;
    }

    if (count == 1) {
      out[0] = out[1] = out[2] = vals[0];
      return true;
    }
    if (count == 2) {
      out[0] = vals[0];
      out[1] = vals[1];
      out[2] = vals[1];
      return true;
    }
    if (count >= 3) {
      out[0] = vals[0];
      out[1] = vals[1];
      out[2] = vals[2];
      return true;
    }
    searchPos = closePos + closeTag.size();
  }
  return false;
}

// Parse XMP hdrgm: namespace → GpuShaderPayload
// Returns true only if actual numeric gain-map parameters were found.
static bool ParseXmpToPayload(const uint8_t *xmpData, size_t xmpLen,
                              GpuShaderPayload &payload) {
  if (!xmpData || xmpLen < 10)
    return false;
  std::string xml(reinterpret_cast<const char *>(xmpData), xmpLen);

  if (!ContainsUltraHdrXmpSignature(xmpData, xmpLen)) {
    return false;
  }

  bool parsedAny = false;
  float arr[3] = {};
  if (FindXmpFloatArray(xml, "hdrgm:GainMapMin", arr)) {
    memcpy(payload.gainMapMin, arr, sizeof(arr));
    parsedAny = true;
  }
  if (FindXmpFloatArray(xml, "hdrgm:GainMapMax", arr)) {
    memcpy(payload.gainMapMax, arr, sizeof(arr));
    parsedAny = true;
  }
  if (FindXmpFloatArray(xml, "hdrgm:Gamma", arr)) {
    memcpy(payload.gamma, arr, sizeof(arr));
    parsedAny = true;
  }
  if (FindXmpFloatArray(xml, "hdrgm:OffsetSDR", arr)) {
    memcpy(payload.offsetSdr, arr, sizeof(arr));
    parsedAny = true;
  }
  if (FindXmpFloatArray(xml, "hdrgm:OffsetHDR", arr)) {
    memcpy(payload.offsetHdr, arr, sizeof(arr));
    parsedAny = true;
  }

  float v = 0.0f;
  if (FindXmpAttr(xml, "hdrgm:HDRCapacityMin=", &v)) {
    payload.hdrCapacityMin = v;
    parsedAny = true;
  }
  if (FindXmpAttr(xml, "hdrgm:HDRCapacityMax=", &v)) {
    payload.hdrCapacityMax = v;
    parsedAny = true;
  }

  // BaseRenditionIsHDR
  if (xml.find("hdrgm:BaseRenditionIsHDR=\"True\"") != std::string::npos ||
      xml.find("hdrgm:BaseRenditionIsHDR=\"true\"") != std::string::npos) {
    payload.baseIsHdr = 1.0f;
  } else if (xml.find("hdrgm:BaseRenditionIsHDR=\"False\"") !=
                 std::string::npos ||
             xml.find("hdrgm:BaseRenditionIsHDR=\"false\"") !=
                 std::string::npos) {
    payload.baseIsHdr = 0.0f;
  }

  return parsedAny;
}

// Parse ISO/TS 21496-1 APP2 binary metadata (bytes after "urn:iso:std:iso:ts:21496:-1\0")
static bool ParseIso21496App2ToPayload(const uint8_t *body, size_t bodyLen,
                                         GpuShaderPayload &payload) {
  auto readU16 = [](const uint8_t *p) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) |
                                 static_cast<uint16_t>(p[1]));
  };
  auto readU32 = [](const uint8_t *p) -> uint32_t {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
  };
  auto readI32 = [&](const uint8_t *p) -> int32_t {
    return static_cast<int32_t>(readU32(p));
  };

  if (!body || bodyLen < 21u)
    return false;
  const uint16_t minVer = readU16(body + 0);
  if (minVer > 0u)
    return false;
  const uint8_t flags = body[4];
  const size_t channels = (flags & 0x80u) ? 3u : 1u;
  if (bodyLen < 21u + channels * 40u)
    return false;

  const uint32_t baseDen = readU32(body + 9);
  const uint32_t altDen = readU32(body + 17);
  if (baseDen == 0u || altDen == 0u)
    return false;

  const float baseHeadroom = static_cast<float>(
      static_cast<double>(readU32(body + 5)) / static_cast<double>(baseDen));
  const float altHeadroom = static_cast<float>(
      static_cast<double>(readU32(body + 13)) / static_cast<double>(altDen));
  const bool baseIsHdr = (baseHeadroom > altHeadroom);

  GpuShaderPayload parsed = payload;
  for (size_t c = 0; c < channels; ++c) {
    const uint8_t *ch = body + 21u + c * 40u;
    const int32_t minN = readI32(ch + 0);
    const uint32_t minD = readU32(ch + 4);
    const int32_t maxN = readI32(ch + 8);
    const uint32_t maxD = readU32(ch + 12);
    const uint32_t gamN = readU32(ch + 16);
    const uint32_t gamD = readU32(ch + 20);
    const int32_t baseOffN = readI32(ch + 24);
    const uint32_t baseOffD = readU32(ch + 28);
    const int32_t altOffN = readI32(ch + 32);
    const uint32_t altOffD = readU32(ch + 36);
    if (minD == 0u || maxD == 0u || gamN == 0u || gamD == 0u ||
        baseOffD == 0u || altOffD == 0u) {
      return false;
    }

    parsed.gainMapMin[c] =
        static_cast<float>(static_cast<double>(minN) / static_cast<double>(minD));
    parsed.gainMapMax[c] =
        static_cast<float>(static_cast<double>(maxN) / static_cast<double>(maxD));
    parsed.gamma[c] =
        static_cast<float>(static_cast<double>(gamN) / static_cast<double>(gamD));
    const float baseOff = static_cast<float>(
        static_cast<double>(baseOffN) / static_cast<double>(baseOffD));
    const float altOff = static_cast<float>(
        static_cast<double>(altOffN) / static_cast<double>(altOffD));
    parsed.offsetSdr[c] = baseIsHdr ? altOff : baseOff;
    parsed.offsetHdr[c] = baseIsHdr ? baseOff : altOff;
  }

  if (channels == 1u) {
    parsed.gainMapMin[1] = parsed.gainMapMin[2] = parsed.gainMapMin[0];
    parsed.gainMapMax[1] = parsed.gainMapMax[2] = parsed.gainMapMax[0];
    parsed.gamma[1] = parsed.gamma[2] = parsed.gamma[0];
    parsed.offsetSdr[1] = parsed.offsetSdr[2] = parsed.offsetSdr[0];
    parsed.offsetHdr[1] = parsed.offsetHdr[2] = parsed.offsetHdr[0];
  }

  parsed.baseIsHdr = baseIsHdr ? 1.0f : 0.0f;
  parsed.hdrCapacityMin = baseIsHdr ? altHeadroom : baseHeadroom;
  parsed.hdrCapacityMax = baseIsHdr ? baseHeadroom : altHeadroom;
  payload = parsed;
  return true;
}

static bool ScanSecondaryGainMapMetadata(const uint8_t *jpegData,
                                         size_t jpegSize,
                                         GpuShaderPayload &out) {
  if (!jpegData || jpegSize < 4 || jpegData[0] != 0xFF || jpegData[1] != 0xD8)
    return false;

  bool foundApp2 = false;
  bool foundXmp = false;
  GpuShaderPayload app2Payload = out;
  GpuShaderPayload xmpPayload = out;

  size_t offset = 2;
  while (offset + 1 < jpegSize) {
    if (jpegData[offset] != 0xFF) {
      ++offset;
      continue;
    }
    while (offset + 1 < jpegSize && jpegData[offset + 1] == 0xFF) {
      ++offset;
    }
    if (offset + 1 >= jpegSize)
      break;

    const uint8_t marker = jpegData[offset + 1];
    if (marker == 0x00 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
      offset += 2;
      continue;
    }
    if (marker == 0xDA || marker == 0xD9) {
      break;
    }
    if (offset + 4 > jpegSize)
      break;
    const uint16_t segLen = static_cast<uint16_t>(
        (static_cast<uint16_t>(jpegData[offset + 2]) << 8) | jpegData[offset + 3]);
    if (segLen < 2 || static_cast<size_t>(segLen) > jpegSize - offset - 2)
      break;

    const uint8_t *payload = jpegData + offset + 4;
    const size_t payloadLen = static_cast<size_t>(segLen) - 2;

    if (marker == 0xE1 && payloadLen >= 28) {
      constexpr const char *kXmpId = "http://ns.adobe.com/xap/1.0/";
      if (memcmp(payload, kXmpId, 28) == 0) {
        const size_t hdrLen = (payloadLen >= 29 && payload[28] == '\0') ? 29 : 28;
        if (ParseXmpToPayload(payload + hdrLen, payloadLen - hdrLen, xmpPayload)) {
          foundXmp = true;
        }
      }
    } else if (marker == 0xE2 && payloadLen >= 28) {
      constexpr const char kIsoHdr[28] = "urn:iso:std:iso:ts:21496:-1";
      if (memcmp(payload, kIsoHdr, 28) == 0) {
        if (ParseIso21496App2ToPayload(payload + 28, payloadLen - 28,
                                        app2Payload)) {
          foundApp2 = true;
        }
      }
    }

    offset += 2 + static_cast<size_t>(segLen);
  }

  if (foundApp2) {
    out = app2Payload;
    return true;
  }
  if (foundXmp) {
    out = xmpPayload;
    return true;
  }
  return false;
}

// Find second JPEG SOI (0xFF 0xD8) in MPF container → Gain Map offset
static bool FindMpfSecondImage(const uint8_t *buf, size_t bufSize,
                               const uint8_t **outData, size_t *outSize) {
  if (!buf || bufSize < 4)
    return false;
  // Verify SOI of primary image
  if (buf[0] != 0xFF || buf[1] != 0xD8)
    return false;

  size_t offset = 2;
  size_t eoiOffset = 0;

  while (offset < bufSize - 1) {
    if (buf[offset] != 0xFF) {
      offset++;
      continue;
    }

    uint8_t marker = buf[offset + 1];
    if (marker == 0xFF) {
      offset++;
      continue;
    }

    if (marker == 0x00) {
      offset += 2;
      continue;
    }

    if (marker == 0xDA) { // SOS (Start of Scan)
      if (offset + 4 > bufSize)
        return false;
      uint16_t sosLen = (buf[offset + 2] << 8) | buf[offset + 3];
      offset += 2 + sosLen;

      // Safe parse of compressed bitstream until real EOI (0xFF 0xD9)
      while (offset < bufSize - 1) {
        if (buf[offset] == 0xFF) {
          uint8_t m = buf[offset + 1];
          if (m == 0x00) {
            offset += 2;
          } else if (m >= 0xD0 && m <= 0xD7) {
            offset += 2;
          } else if (m == 0xD9) {
            eoiOffset = offset;
            break;
          } else if (m == 0xFF) {
            offset++;
          } else {
            offset += 2;
          }
        } else {
          offset++;
        }
      }
      break;
    }

    if (marker == 0xD8) {
      offset += 2;
      continue;
    }
    if (marker == 0xD9) {
      eoiOffset = offset;
      break;
    }

    // Skip segment
    if (offset + 4 > bufSize)
      return false;
    uint16_t segLen = (buf[offset + 2] << 8) | buf[offset + 3];
    offset += 2 + segLen;
  }

  if (eoiOffset == 0 || eoiOffset + 2 >= bufSize) {
    QV_LOG("UltraHDR_Scan",
           TraceLoggingString("EOI Parsing Failed, Fallback to direct search",
                              "Action"));
    offset = 2;
  } else {
    offset = eoiOffset + 2;
  }

  // Search for secondary SOI in outer payload only
  for (size_t i = offset; i < bufSize - 1; ++i) {
    if (buf[i] == 0xFF && buf[i + 1] == 0xD8) {
      *outData = buf + i;
      *outSize = bufSize - i;
      QV_LOG("UltraHDR_Scan",
             TraceLoggingString("SecondSOI Found after EOI", "Action"),
             TraceLoggingUInt64(i, "Offset"),
             TraceLoggingUInt64(*outSize, "Size"));
      return true;
    }
  }

  QV_LOG("UltraHDR_Scan", TraceLoggingString("SecondSOI NotFound", "Action"));
  return false;
}

// Decode a JPEG buffer to 8-bit grayscale, allocate via ctx.allocator
static std::unique_ptr<AuxLayer>
DecodeGainMapJpeg(const uint8_t *data, size_t size, const DecodeContext &ctx) {
  struct jpeg_decompress_struct cinfo;
  struct jpeg_error_mgr jerr;
  cinfo.err = jpeg_std_error(&jerr);
  jerr.error_exit = [](j_common_ptr ci) {
    QV_LOG("UltraHDR_Decode",
           TraceLoggingString("GainMap FatalError", "Action"));
    longjmp(*static_cast<jmp_buf *>(ci->client_data), 1);
  };

  jmp_buf jmpbuf;
  cinfo.client_data = &jmpbuf;
  if (setjmp(jmpbuf)) {
    jpeg_destroy_decompress(&cinfo);
    return nullptr;
  }

  jpeg_create_decompress(&cinfo);
  jpeg_mem_src(&cinfo, data, (unsigned long)size);
  if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
    QV_LOG("UltraHDR_Decode",
           TraceLoggingString("ReadHeader Failed", "Action"));
    jpeg_destroy_decompress(&cinfo);
    return nullptr;
  }

  const bool isColorGainMap = (cinfo.num_components >= 3);
  cinfo.out_color_space = isColorGainMap ? JCS_EXT_RGBA : JCS_GRAYSCALE;
  jpeg_start_decompress(&cinfo);

  const int w = cinfo.output_width;
  const int h = cinfo.output_height;
  const int gainBpp = isColorGainMap ? 4 : 1;
  const int stride =
      CalculateAlignedStride(w, gainBpp, 64); // 64-byte aligned for GPU upload

  auto aux = std::make_unique<AuxLayer>();
  aux->pixels = ctx.allocator((size_t)stride * h);
  if (!aux->pixels) {
    jpeg_abort_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return nullptr;
  }
  aux->width = w;
  aux->height = h;
  aux->stride = stride;
  aux->bytesPerPixel = gainBpp;

  while (cinfo.output_scanline < cinfo.output_height) {
    JSAMPROW row = aux->pixels + (size_t)cinfo.output_scanline * stride;
    jpeg_read_scanlines(&cinfo, &row, 1);
  }

  jpeg_finish_decompress(&cinfo);
  jpeg_destroy_decompress(&cinfo);
  return aux;
}

} // namespace UltraHdr

namespace JPEG {

struct my_error_mgr {
  struct jpeg_error_mgr pub;
  jmp_buf setjmp_buffer;
};

METHODDEF(void) my_error_exit(j_common_ptr cinfo) {
  my_error_mgr *myerr = (my_error_mgr *)cinfo->err;
  longjmp(myerr->setjmp_buffer, 1);
}

static HRESULT Load(const uint8_t *pBuf, size_t bufSize,
                    const DecodeContext &ctx, DecodeResult &result) {
  struct jpeg_decompress_struct cinfo;
  struct my_error_mgr jerr;

  cinfo.err = jpeg_std_error(&jerr.pub);
  jerr.pub.error_exit = my_error_exit;

  if (setjmp(jerr.setjmp_buffer)) {
    jpeg_destroy_decompress(&cinfo);
    return E_FAIL;
  }

  jpeg_create_decompress(&cinfo);
  jpeg_mem_src(&cinfo, pBuf, (unsigned long)bufSize);

  // [v6.0] Exif Marker Persistence for EasyExif
  jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xFFFF);

  // [CMS] Save APP2 markers for ICC Profile extraction
  jpeg_save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);

  if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
    jpeg_destroy_decompress(&cinfo);
    return E_FAIL;
  }

  GpuShaderPayload ultraHdrPayload;
  bool hasUltraHdr = false;
  bool ultraHdrPayloadParsed = false;

  result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
  result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
  result.metadata.colorInfo.nominalBitDepth = 8;

  // [CMS] Extract and Merge Multi-segment ICC Profile from APP2 markers
  {
    // First pass: identify markers for UltraHDR
    for (jpeg_saved_marker_ptr marker = cinfo.marker_list; marker;
         marker = marker->next) {
      // [UltraHDR Diagnostic]
      if (marker->marker == JPEG_APP0 + 1 || marker->marker == JPEG_APP0 + 2) {
        QV_LOG("UltraHDR_Marker",
               TraceLoggingInt32(marker->marker - JPEG_APP0, "AppN"),
               TraceLoggingInt32((int)marker->data_length, "Len"));
      }

      // [UltraHDR Phase 1] Parse XMP while marker_list is alive
      if (marker->marker == JPEG_APP0 + 1 && marker->data_length >= 28) {
        const char *xmpId = "http://ns.adobe.com/xap/1.0/";
        bool match = false;
        if (marker->data_length >= 29 && memcmp(marker->data, xmpId, 29) == 0)
          match = true;
        else if (memcmp(marker->data, xmpId, 28) == 0)
          match = true;

        if (match) {
          const size_t matchedLen =
              (marker->data_length >= 29 && marker->data[28] == '\0') ? 29 : 28;
          const uint8_t *xmpData = marker->data + matchedLen;
          const size_t xmpLen = marker->data_length - matchedLen;

          if (UltraHdr::ContainsUltraHdrXmpSignature(xmpData, xmpLen)) {
            hasUltraHdr = true;
          }

          if (UltraHdr::ParseXmpToPayload(xmpData, xmpLen, ultraHdrPayload)) {
            ultraHdrPayload.sdrWidth = (uint32_t)cinfo.image_width;
            ultraHdrPayload.sdrHeight = (uint32_t)cinfo.image_height;
            ultraHdrPayloadParsed = true;
            QV_LOG("UltraHDR_XMP", TraceLoggingString("Parsed OK", "Action"));
          } else {
            QV_LOG("UltraHDR_XMP", TraceLoggingString("ParseFailed", "Action"));
          }
        }
      } else if (marker->marker == JPEG_APP0 + 2 &&
                 marker->data_length >= 28) {
        constexpr const char kIsoHdr[28] = "urn:iso:std:iso:ts:21496:-1";
        if (memcmp(marker->data, kIsoHdr, 28) == 0) {
          hasUltraHdr = true;
          if (UltraHdr::ParseIso21496App2ToPayload(
                  marker->data + 28, marker->data_length - 28,
                  ultraHdrPayload)) {
            ultraHdrPayload.sdrWidth = (uint32_t)cinfo.image_width;
            ultraHdrPayload.sdrHeight = (uint32_t)cinfo.image_height;
            ultraHdrPayloadParsed = true;
          }
        }
      }
    }

    // Official libjpeg-turbo ICC Profile Reader (Handles multi-segment, sequence alignment & validation)
    JOCTET *iccBuf = nullptr;
    unsigned int iccLen = 0;
    if (jpeg_read_icc_profile(&cinfo, &iccBuf, &iccLen) && iccBuf && iccLen > 0) {
      result.metadata.iccProfileData.assign(iccBuf, iccBuf + iccLen);
      result.metadata.HasEmbeddedColorProfile = true;
      result.metadata.colorInfo.hasEmbeddedIcc = true;
      std::wstring parsedName;
      ApplyJpegIccColorMetadata(iccBuf, iccLen, result.metadata.colorInfo,
                                result.metadata.hdrMetadata, &parsedName);
      if (!parsedName.empty()) {
        result.metadata.ColorSpace = parsedName;
      }
      free(iccBuf);
    }
  }

  // [v6.0] Parse EXIF Marker (Native)
  for (jpeg_saved_marker_ptr marker = cinfo.marker_list; marker;
       marker = marker->next) {
    if (marker->marker == JPEG_APP0 + 1 && marker->data_length >= 6 &&
        memcmp(marker->data, "Exif\0\0", 6) == 0) {
      easyexif::EXIFInfo exif;
      if (exif.parseFromEXIFSegment(marker->data, marker->data_length) == 0) {
        PopulateMetadataFromEasyExif(exif, result.metadata);
      }
      break; // Found it
    }
  }

  // IDCT Scaling Logic
  cinfo.scale_num = 1;
  cinfo.scale_denom = 1;

  if (ctx.targetWidth > 0 && ctx.targetHeight > 0) {
    while (cinfo.scale_denom < 8) {
      int nextDenom = cinfo.scale_denom * 2;
      int scaledW = (cinfo.image_width + nextDenom - 1) / nextDenom;
      int scaledH = (cinfo.image_height + nextDenom - 1) / nextDenom;

      if (scaledW < ctx.targetWidth || scaledH < ctx.targetHeight)
        break;
      cinfo.scale_denom = nextDenom;
    }
  }

  // [v5.4 Quality Metrics] Extract JPEG Details
  std::wstring details;

  // 1. Progressive vs Baseline
  if (jpeg_has_multiple_scans(&cinfo))
    details += L"Progressive, ";
  else
    details += L"Baseline, ";

  // 2. Chroma Subsampling
  // cinfo.comp_info[0] is usually Y. Check sampling factors relative to Max.
  // Standard: MaxH=2 MaxV=2.
  // 4:4:4 -> Y=1x1 (relative) or Y=MaxH x MaxV
  // Actually easier: Check Sum of H*V?
  // Common check:
  int h0 = cinfo.comp_info[0].h_samp_factor;
  int v0 = cinfo.comp_info[0].v_samp_factor;
  int maxH = cinfo.max_h_samp_factor;
  int maxV = cinfo.max_v_samp_factor;
  int numComps = cinfo.num_components;

  if (numComps == 1) {
    details += L"Grayscale";
  } else if (numComps == 3) {
    if (h0 == maxH && v0 == maxV) {
      int h1 = cinfo.comp_info[1].h_samp_factor;
      int v1 = cinfo.comp_info[1].v_samp_factor;

      if (h1 == h0 && v1 == v0)
        details += L"4:4:4";
      else if (h1 * 2 == h0 && v1 == v0)
        details += L"4:2:2";
      else if (h1 * 2 == h0 && v1 * 2 == v0)
        details += L"4:2:0";
      else if (h1 == h0 && v1 * 2 == v0)
        details += L"4:4:0";
      else
        details += L"Subsampled (Custom)";
    } else {
      details += L"Subsampled";
    }
  } else if (numComps == 4) {
    details += L"CMYK";
  }

  // 3. Bit Depth (if available in this struct version, usually 8)
  // if (cinfo.data_precision != 8) details += L" " +
  // std::to_wstring(cinfo.data_precision) + L"bpp";

  // [v5.7] Append Estimated Q-Value
  int q = GetJpegQualityFromBuffer(pBuf, bufSize);
  if (q > 0) {
    details += L" Q~" + std::to_wstring(q);
  }

  result.metadata.FormatDetails = details;

  // Color Space Mapping
  // LibJpeg-Turbo supports: JCS_EXT_RGB, JCS_EXT_RGBX, JCS_EXT_BGR,
  // JCS_EXT_BGRX, JCS_EXT_XBGR, JCS_EXT_XRGB, JCS_EXT_RGBA, JCS_EXT_BGRA,
  // JCS_EXT_ABGR, JCS_EXT_ARGB
  if (ctx.format == PixelFormat::RGBA8888)
    cinfo.out_color_space = JCS_EXT_RGBA;
  else if (ctx.format == PixelFormat::BGRX8888)
    cinfo.out_color_space = JCS_EXT_BGRX;
  else
    cinfo.out_color_space = JCS_EXT_BGRA; // Default

  jpeg_start_decompress(&cinfo);

  int w = cinfo.output_width;
  int h = cinfo.output_height;
  int stride = CalculateSIMDAlignedStride(w, 4);
  size_t totalSize = (size_t)stride * h;

  uint8_t *pixels = ctx.allocator(totalSize);
  if (!pixels) {
    jpeg_abort_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return E_OUTOFMEMORY;
  }

  bool aborted = false;
  uint32_t scanlinesSinceCheck = 0;
  JSAMPROW row_pointers[16];
  while (cinfo.output_scanline < cinfo.output_height) {
    if (ctx.checkCancel &&
        (scanlinesSinceCheck == 0 || scanlinesSinceCheck >= 64)) {
      if (ctx.checkCancel()) {
        aborted = true;
        break;
      }
      scanlinesSinceCheck = 0;
    }

    const JDIMENSION remaining = cinfo.output_height - cinfo.output_scanline;
    const JDIMENSION batch = (remaining < 16) ? remaining : 16;
    for (JDIMENSION i = 0; i < batch; ++i) {
      row_pointers[i] =
          &pixels[(static_cast<size_t>(cinfo.output_scanline) + i) * stride];
    }
    const JDIMENSION readCount =
        jpeg_read_scanlines(&cinfo, row_pointers, batch);
    if (readCount == 0)
      break;
    scanlinesSinceCheck += readCount;
  }

  if (aborted) {
    if (ctx.freeFunc)
      ctx.freeFunc(pixels);
    jpeg_abort_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return E_ABORT;
  }

  // [v5.3] Fill metadata directly
  // result.metadata.FormatDetails already populated above
  if (cinfo.output_width < cinfo.image_width)
    result.metadata.FormatDetails += L" [Scaled]";
  result.metadata.Width = cinfo.image_width; // Original size
  result.metadata.Height = cinfo.image_height;

  jpeg_finish_decompress(&cinfo);

  jpeg_destroy_decompress(&cinfo);

  result.pixels = pixels;
  result.width = w;
  result.height = h;
  result.stride = stride;
  result.format = ctx.format;
  result.success = true;
  if (result.metadata.colorInfo.nominalBitDepth == 0) {
    result.metadata.colorInfo.nominalBitDepth = 8;
  }

  // [Fix] Respect EasyExif result if available. Fallback to Raw Scan only if
  // needed.
  if (result.metadata.ExifOrientation == 1) {
    result.metadata.ExifOrientation = ReadJpegExifOrientation(pBuf, bufSize);
  }

  // ============================================================
  // [Ultra HDR] Phase 2: Scan secondary MPF gain-map image markers
  // for metadata accuracy even on SDR targets; decode AuxLayer only
  // when HDR compositing is active.
  // ============================================================
  if (hasUltraHdr) {
    result.metadata.hdrMetadata.hasGainMap = true;
    result.metadata.hdrMetadata.isValid = true;
    result.metadata.hdrMetadata.isHdr = false;
    if (result.metadata.hdrMetadata.transfer ==
        QuickView::TransferFunction::Unknown) {
      result.metadata.hdrMetadata.transfer = QuickView::TransferFunction::SRGB;
    }

    ultraHdrPayload.sdrWidth = (uint32_t)result.width;
    ultraHdrPayload.sdrHeight = (uint32_t)result.height;

    const uint8_t *gainJpegData = nullptr;
    size_t gainJpegSize = 0;
    if (UltraHdr::FindMpfSecondImage(pBuf, bufSize, &gainJpegData,
                                     &gainJpegSize)) {
      GpuShaderPayload secondaryPayload = ultraHdrPayload;
      if (UltraHdr::ScanSecondaryGainMapMetadata(gainJpegData, gainJpegSize,
                                                 secondaryPayload)) {
        ultraHdrPayload = secondaryPayload;
        ultraHdrPayload.sdrWidth = (uint32_t)result.width;
        ultraHdrPayload.sdrHeight = (uint32_t)result.height;
        ultraHdrPayloadParsed = true;
      }
    }

    if (ultraHdrPayloadParsed) {
      result.metadata.hdrMetadata.gainMapBaseHeadroom =
          ultraHdrPayload.hdrCapacityMin;
      result.metadata.hdrMetadata.gainMapAlternateHeadroom =
          ultraHdrPayload.hdrCapacityMax;
    }
    result.metadata.FormatDetails += L" Ultra HDR";

    if (!PrefersSdrTarget(ctx) && ultraHdrPayloadParsed && gainJpegData &&
        gainJpegSize > 0) {
      QV_LOG("UltraHDR_Scan",
             TraceLoggingString("MPF GainMap Found", "Action"));
      auto auxLayer =
          UltraHdr::DecodeGainMapJpeg(gainJpegData, gainJpegSize, ctx);
      if (auxLayer) {
        result.blendOp = GpuBlendOp::UltraHdrGainMap;
        result.auxLayer = std::move(auxLayer);
        result.shaderPayload = ultraHdrPayload;
      }
    }
  }

  if (!result.metadata.iccProfileData.empty()) {
    result.metadata.colorInfo.hasEmbeddedIcc = true;
  }

  return S_OK;
}

} // namespace JPEG
} // namespace Codec
} // namespace QuickView

using namespace QuickView::Codec;

// [v5.0] Legacy Wrapper Removed (LoadJpegDeep)

// ============================================================================
// [v4.2] Codec::Wuffs Implementation (Generic Adaptor)
// ============================================================================
namespace QuickView {
namespace Codec {
namespace Wuffs {
struct CapturingAllocCtx {
  const QuickView::AllocatorCallback *inner;
  uint8_t **outPtr;
};

static uint8_t *CapturingAllocPfn(void *c, size_t s) {
  auto *ctx = static_cast<CapturingAllocCtx *>(c);
  *ctx->outPtr = ctx->inner->pfn(ctx->inner->ctx, s);
  return *ctx->outPtr;
}

static HRESULT LoadPNG(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result) {
  uint32_t w = 0, h = 0;

  // [v6.3] Capture metadata
  WuffsLoader::WuffsImageInfo info;

  // We can wrap the allocator to capture the pointer.
  uint8_t *capturedPtr = nullptr;
  CapturingAllocCtx cctx = {&ctx.allocator, &capturedPtr};
  QuickView::AllocatorCallback capturingAlloc = {.pfn = CapturingAllocPfn,
                                                 .ctx = &cctx};

  // For thumbnail/preview paths, decode 16-bit PNG directly to 8-bit premultiplied BGRA
  // inside Wuffs to halve memory usage and guarantee correct premultiplied alpha.
  const bool force8BitBgra = ctx.forcePreview && !ctx.preserveFloat;
  if (!WuffsLoader::DecodePNG(data, size, &w, &h, capturingAlloc,
                              ctx.checkCancel, &info, force8BitBgra))
    return E_FAIL;

  result.pixels = capturedPtr;
  result.width = w;
  result.height = h;
  if (info.bitDepth == 16 && !force8BitBgra) {
    const int packedStride = static_cast<int>(w) * 8;
    const int stride = CalculateSIMDAlignedStride(static_cast<int>(w), 8);
    result.stride = stride;
    result.format = PixelFormat::R16G16B16A16_UNORM;
    if (stride != packedStride) {
      const size_t totalSize = static_cast<size_t>(stride) * h;
      uint8_t *alignedPixels = ctx.allocator(totalSize);
      if (!alignedPixels) {
        if (ctx.freeFunc && capturedPtr)
          ctx.freeFunc(capturedPtr);
        return E_OUTOFMEMORY;
      }
#pragma omp parallel for schedule(static)
      for (int y = 0; y < static_cast<int>(h); ++y) {
        memcpy(alignedPixels + static_cast<size_t>(y) * stride,
               capturedPtr + static_cast<size_t>(y) * packedStride,
               static_cast<size_t>(w) * 8);
      }
      if (ctx.freeFunc && capturedPtr)
        ctx.freeFunc(capturedPtr);
      result.pixels = alignedPixels;
    }
  } else {
    result.stride = w * 4;                 // Wuffs is packed
    result.format = PixelFormat::BGRA8888; // Wuffs is BGRA Premul
  }
  result.success = true;

  // [v5.3] Fill metadata directly
  // [v6.3] Use PopulateFormatDetails helper for consistent formatting
  // "Wuffs PNG" is the base format name.
  // Info struct gives us: bitDepth, hasAlpha, isAnim.
  // We can use CImageLoader::PopulateFormatDetails(..., L"Wuffs PNG",
  // info.bitDepth, true (lossless), info.hasAlpha, info.isAnim); Wait,
  // PopulateFormatDetails helper is static member. We are inside CImageLoader
  // (friend/nested)? No, Codec namespace. But PopulateFormatDetails is public
  // static.

  // [v6.3] Manual formatting for FormatDetails using extracted info
  // Always show bit depth (User preference)
  bool showBitDepth = (info.bitDepth > 0);

  std::wstring details = L"Wuffs PNG";
  if (showBitDepth)
    details += L" " + std::to_wstring(info.bitDepth) + L"-bit";
  if (info.transfer == QuickView::TransferFunction::PQ)
    details += L" / PQ";
  else if (info.transfer == QuickView::TransferFunction::HLG)
    details += L" / HLG";
  else if (info.transfer == QuickView::TransferFunction::Linear)
    details += L" / Linear";
  if (info.primaries == QuickView::ColorPrimaries::Rec2020)
    details += L" / P2020";
  else if (info.primaries == QuickView::ColorPrimaries::DisplayP3)
    details += L" / P3";
  if (info.hasAlpha)
    details += L" Alpha";
  if (info.isAnim)
    details += L" [Anim]";

  result.metadata.FormatDetails = details;
  result.metadata.Width = w;
  result.metadata.Height = h;

  // [CMS] Extract ICC Profile from Wuffs result
  if (!info.iccProfile.empty()) {
    result.metadata.iccProfileData = std::move(info.iccProfile);
    result.metadata.HasEmbeddedColorProfile = true;
    result.metadata.colorInfo.hasEmbeddedIcc = true;
    if (result.metadata.ColorSpace.empty()) {
      result.metadata.ColorSpace = CImageLoader::ParseICCProfileName(
          result.metadata.iccProfileData.data(),
          result.metadata.iccProfileData.size());
    }
  }

  PopulateHdrInfoFromPngInfo(info, &result.metadata);

  return S_OK;
}

static HRESULT LoadGIF(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result) {
  uint32_t w = 0, h = 0;
  uint8_t *capturedPtr = nullptr;
  CapturingAllocCtx cctx = {&ctx.allocator, &capturedPtr};
  QuickView::AllocatorCallback capturingAlloc = {.pfn = CapturingAllocPfn,
                                                 .ctx = &cctx};

  if (WuffsLoader::DecodeGIF(data, size, &w, &h, capturingAlloc,
                             ctx.checkCancel)) {
    result.pixels = capturedPtr;
    result.width = w;
    result.height = h;
    result.stride = w * 4;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    // [v5.3] Fill metadata directly
    result.metadata.FormatDetails = L"Wuffs GIF";
    result.metadata.Width = w;
    result.metadata.Height = h;
    return S_OK;
  }
  return E_FAIL;
}

static HRESULT LoadBMP(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result) {
  uint32_t w = 0, h = 0;
  uint8_t *capturedPtr = nullptr;
  CapturingAllocCtx cctx = {&ctx.allocator, &capturedPtr};
  QuickView::AllocatorCallback capturingAlloc = {.pfn = CapturingAllocPfn,
                                                 .ctx = &cctx};

  if (WuffsLoader::DecodeBMP(data, size, &w, &h, capturingAlloc,
                             ctx.checkCancel)) {
    result.pixels = capturedPtr;
    result.width = w;
    result.height = h;
    result.stride = w * 4;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    // [v5.3] Fill metadata directly
    result.metadata.FormatDetails = L"Wuffs BMP";
    result.metadata.Width = w;
    result.metadata.Height = h;
    return S_OK;
  }
  return E_FAIL;
}

static HRESULT LoadTGA(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result) {
  uint32_t w = 0, h = 0;
  uint8_t *capturedPtr = nullptr;
  CapturingAllocCtx cctx = {&ctx.allocator, &capturedPtr};
  QuickView::AllocatorCallback capturingAlloc = {.pfn = CapturingAllocPfn,
                                                 .ctx = &cctx};

  if (WuffsLoader::DecodeTGA(data, size, &w, &h, capturingAlloc,
                             ctx.checkCancel)) {
    result.pixels = capturedPtr;
    result.width = w;
    result.height = h;
    result.stride = w * 4;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    // [v5.3] Fill metadata directly
    result.metadata.FormatDetails = L"Wuffs TGA";
    result.metadata.Width = w;
    result.metadata.Height = h;
    return S_OK;
  }
  return E_FAIL;
}

static HRESULT LoadQOI(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result) {
  uint32_t w = 0, h = 0;
  uint8_t *capturedPtr = nullptr;
  CapturingAllocCtx cctx = {&ctx.allocator, &capturedPtr};
  QuickView::AllocatorCallback capturingAlloc = {.pfn = CapturingAllocPfn,
                                                 .ctx = &cctx};

  if (WuffsLoader::DecodeQOI(data, size, &w, &h, capturingAlloc,
                             ctx.checkCancel)) {
    result.pixels = capturedPtr;
    result.width = w;
    result.height = h;
    result.stride = w * 4;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    // [v5.3] Fill metadata directly
    result.metadata.FormatDetails = L"Wuffs QOI";
    result.metadata.Width = w;
    result.metadata.Height = h;
    return S_OK;
  }
  return E_FAIL;
}

static HRESULT LoadWBMP(const uint8_t *data, size_t size,
                        const DecodeContext &ctx, DecodeResult &result) {
  uint32_t w = 0, h = 0;
  uint8_t *capturedPtr = nullptr;
  CapturingAllocCtx cctx = {&ctx.allocator, &capturedPtr};
  QuickView::AllocatorCallback capturingAlloc = {.pfn = CapturingAllocPfn,
                                                 .ctx = &cctx};

  if (WuffsLoader::DecodeWBMP(data, size, &w, &h, capturingAlloc,
                              ctx.checkCancel)) {
    result.pixels = capturedPtr;
    result.width = w;
    result.height = h;
    result.stride = w * 4;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    // [v5.3] Fill metadata directly
    result.metadata.FormatDetails = L"Wuffs WBMP";
    result.metadata.Width = w;
    result.metadata.Height = h;
    return S_OK;
  }
  return E_FAIL;
}

static HRESULT LoadNetPBM(const uint8_t *data, size_t size,
                          const DecodeContext &ctx, DecodeResult &result) {
  uint32_t w = 0, h = 0;
  uint8_t *capturedPtr = nullptr;
  CapturingAllocCtx cctx = {&ctx.allocator, &capturedPtr};
  QuickView::AllocatorCallback capturingAlloc = {.pfn = CapturingAllocPfn,
                                                 .ctx = &cctx};

  if (WuffsLoader::DecodeNetpbm(data, size, &w, &h, capturingAlloc,
                                ctx.checkCancel)) {
    result.pixels = capturedPtr;
    result.width = w;
    result.height = h;
    result.stride = w * 4;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    // [v5.3] Fill metadata directly
    result.metadata.FormatDetails = L"Wuffs NetPBM";
    result.metadata.Width = w;
    result.metadata.Height = h;
    return S_OK;
  }
  return E_FAIL;
}

} // namespace Wuffs

namespace JXL {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result) {
  JxlDecoder *dec = JxlDecoderCreate(NULL);
  if (!dec)
    return E_OUTOFMEMORY;

  // [Fix] Do NOT destroy global runner
  void *runner = CImageLoader::GetJxlRunner();
  if (!runner) {
    JxlDecoderDestroy(dec);
    return E_OUTOFMEMORY;
  }

  if (JXL_DEC_SUCCESS !=
      JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, runner)) {
    JxlDecoderDestroy(dec);
    return E_FAIL;
  }

  int events = JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE | JXL_DEC_FRAME |
               JXL_DEC_COLOR_ENCODING | JXL_DEC_FRAME_PROGRESSION;
  if (ctx.forcePreview)
    events |= JXL_DEC_PREVIEW_IMAGE;
  // [v6.2] Parse EXIF if metadata requested
  if (ctx.pMetadata)
    events |= JXL_DEC_BOX;

  if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec, events)) {
    JxlDecoderDestroy(dec);
    return E_FAIL;
  }

  JxlBasicInfo info = {};
  JxlColorEncoding encodedColor = {};
  bool useFloat16LinearOutput = false;
  bool useUint16Output = false;
  QuickView::PixelDataSpace outputDataSpace = QuickView::PixelDataSpace::EncodedSdr;
  QuickView::TransferFunction outputTransfer = QuickView::TransferFunction::SRGB;
  QuickView::ColorPrimaries outputPrimaries = QuickView::ColorPrimaries::Unknown;
  QuickView::TransferFunction transfer = QuickView::TransferFunction::Unknown;
  QuickView::ColorPrimaries primaries = QuickView::ColorPrimaries::Unknown;
  // Default RGBA
  JxlPixelFormat format = {4, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0};

  const size_t CHUNK_SIZE = 1024 * 1024; // 1MB chunks
  size_t offset = 0;

  // Initial Input
  size_t firstChunk = (size > CHUNK_SIZE) ? CHUNK_SIZE : size;
  if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec, data, firstChunk)) {
    JxlDecoderDestroy(dec);
    return E_FAIL;
  }
  offset += firstChunk;
  if (offset >= size)
    JxlDecoderCloseInput(dec);

  uint8_t *pixels = nullptr;

  // [v6.2] Buffer for EXIF data
  std::vector<uint8_t> jxlExifBuffer;

  int finalW = 0, finalH = 0;

  bool wantPreview = ctx.forcePreview;

  // [v6.2] Metadata Details (Lossy/Lossless, Bit Depth)
  // We need to query BasicInfo even if not strictly required for decode
  // But JXL decode event flow provides it.
  // We should subscribe to BASIC_INFO.

  for (;;) {
    // Check Cancel
    if (ctx.checkCancel && ctx.checkCancel()) {
      JxlDecoderDestroy(dec); // Do NOT destroy runner
      if (ctx.freeFunc && pixels)
        ctx.freeFunc(pixels);
      return E_ABORT;
    }

    JxlDecoderStatus status = JxlDecoderProcessInput(dec);

    if (status == JXL_DEC_ERROR) {
      JxlDecoderDestroy(dec);
      if (ctx.freeFunc && pixels)
        ctx.freeFunc(pixels);
      return E_FAIL;
    } else if (status == JXL_DEC_NEED_MORE_INPUT) {
      if (offset >= size) {
        JxlDecoderCloseInput(dec);
        continue;
      }
      size_t remain = JxlDecoderReleaseInput(dec);
      offset -= remain; // Backtrack to include unconsumed bytes

      size_t remaining = size - offset;
      size_t nextChunk = (remaining > CHUNK_SIZE) ? CHUNK_SIZE : remaining;

      if (JXL_DEC_SUCCESS !=
          JxlDecoderSetInput(dec, data + offset, nextChunk)) {
        JxlDecoderDestroy(dec);
        if (ctx.freeFunc && pixels)
          ctx.freeFunc(pixels);
        return E_FAIL;
      }
      offset += nextChunk;
      if (offset >= size)
        JxlDecoderCloseInput(dec);
    } else if (status == JXL_DEC_BASIC_INFO) {
      if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec, &info)) {
        JxlDecoderDestroy(dec);
        return E_FAIL;
      }

      // [v6.2] Populate Metadata
      result.metadata.Width = info.xsize;
      result.metadata.Height = info.ysize;
      if (result.metadata.Format.empty()) {
        result.metadata.Format = L"JXL";
      }
      if (ctx.pMetadata) {
        ctx.pMetadata->Width = info.xsize;
        ctx.pMetadata->Height = info.ysize;
        // Note: do NOT set HasEmbeddedColorProfile from uses_original_profile.
        CImageLoader::PopulateFormatDetails(
            ctx.pMetadata, L"JXL", info.bits_per_sample,
            info.uses_original_profile, // likely lossless
            info.alpha_bits > 0, (info.have_animation == JXL_TRUE));
      }
    }

    else if (status == JXL_DEC_COLOR_ENCODING) {
      // Follow libjxl decode order: inspect TARGET_ORIGINAL first, apply
      // JxlDecoderSetOutputColorProfile if needed, then query TARGET_DATA on fallback.
      size_t iccSize = 0;
      JxlColorProfileTarget iccTarget = JXL_COLOR_PROFILE_TARGET_ORIGINAL;
      if (JXL_DEC_SUCCESS != JxlDecoderGetICCProfileSize(dec, iccTarget, &iccSize) ||
          iccSize == 0) {
        iccTarget = JXL_COLOR_PROFILE_TARGET_DATA;
        if (JXL_DEC_SUCCESS != JxlDecoderGetICCProfileSize(dec, iccTarget, &iccSize)) {
          iccSize = 0;
        }
      }

      result.metadata.iccProfileData.clear();
      result.metadata.colorInfo.hasEmbeddedIcc = false;
      if (iccSize > 0) {
        result.metadata.iccProfileData.resize(iccSize);
        if (JXL_DEC_SUCCESS ==
            JxlDecoderGetColorAsICCProfile(
                dec, iccTarget, result.metadata.iccProfileData.data(), iccSize)) {
          result.metadata.colorInfo.hasEmbeddedIcc = true;
          std::wstring desc =
              CImageLoader::ParseICCProfileName(result.metadata.iccProfileData.data(), iccSize);
          if (!desc.empty())
            result.metadata.ColorSpace = desc;
        } else {
          result.metadata.iccProfileData.clear();
        }
      }

      encodedColor = {};
      if (JXL_DEC_SUCCESS !=
          JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &encodedColor)) {
        encodedColor = {};
        encodedColor.color_space = JXL_COLOR_SPACE_UNKNOWN;
      }

      transfer = QuickView::TransferFunction::Unknown;
      primaries = QuickView::ColorPrimaries::Unknown;
      if (encodedColor.color_space != JXL_COLOR_SPACE_UNKNOWN) {
        transfer = MapJxlTransferFunction(encodedColor.transfer_function);
        primaries = MapJxlPrimaries(encodedColor.primaries);
        result.metadata.HasEmbeddedColorProfile = !IsJxlDefaultSrgb(encodedColor);
      } else {
        // Custom embedded ICC (e.g. CICP-tagged PQ/HLG or wide-gamut ICC JXL)
        QuickView::ColorPrimaries cicpPrimaries = QuickView::ColorPrimaries::Unknown;
        QuickView::TransferFunction cicpTransfer = QuickView::TransferFunction::Unknown;
        if (!result.metadata.iccProfileData.empty() &&
            QuickView::TryParseIccCicp(result.metadata.iccProfileData.data(),
                                       result.metadata.iccProfileData.size(),
                                       &cicpPrimaries, &cicpTransfer)) {
          if (cicpTransfer != QuickView::TransferFunction::Unknown)
            transfer = cicpTransfer;
          if (cicpPrimaries != QuickView::ColorPrimaries::Unknown)
            primaries = cicpPrimaries;
        }
        if (primaries == QuickView::ColorPrimaries::Unknown &&
            !result.metadata.ColorSpace.empty()) {
          primaries = GuessPrimariesFromMetadataColorSpace(result.metadata);
        }
        result.metadata.HasEmbeddedColorProfile = true;
      }

      const bool isHdrTransfer =
          (transfer == QuickView::TransferFunction::PQ ||
           transfer == QuickView::TransferFunction::HLG);
      const bool isLinearOrFloat =
          (!isHdrTransfer) &&
          (transfer == QuickView::TransferFunction::Linear ||
           info.exponent_bits_per_sample > 0);

      auto syncFromTargetData = [&]() {
        JxlColorEncoding dataEnc = {};
        if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsEncodedProfile(
                dec, JXL_COLOR_PROFILE_TARGET_DATA, &dataEnc) &&
            dataEnc.color_space != JXL_COLOR_SPACE_UNKNOWN) {
          const auto dataTf = MapJxlTransferFunction(dataEnc.transfer_function);
          const auto dataPr = MapJxlPrimaries(dataEnc.primaries);
          outputTransfer = (dataTf != QuickView::TransferFunction::Unknown)
                               ? dataTf
                               : QuickView::TransferFunction::SRGB;
          outputPrimaries = dataPr;
          outputDataSpace =
              (outputTransfer == QuickView::TransferFunction::PQ ||
               outputTransfer == QuickView::TransferFunction::HLG)
                  ? QuickView::PixelDataSpace::EncodedHdr
                  : (outputTransfer == QuickView::TransferFunction::Linear
                         ? QuickView::PixelDataSpace::SceneLinear
                         : QuickView::PixelDataSpace::EncodedSdr);
        } else {
          outputTransfer = QuickView::TransferFunction::SRGB;
          outputPrimaries = QuickView::ColorPrimaries::SRGB;
          outputDataSpace = QuickView::PixelDataSpace::EncodedSdr;
        }

        size_t dataIccSize = 0;
        if (JXL_DEC_SUCCESS == JxlDecoderGetICCProfileSize(
                dec, JXL_COLOR_PROFILE_TARGET_DATA, &dataIccSize) &&
            dataIccSize > 0) {
          result.metadata.iccProfileData.resize(dataIccSize);
          if (JXL_DEC_SUCCESS == JxlDecoderGetColorAsICCProfile(
                  dec, JXL_COLOR_PROFILE_TARGET_DATA,
                  result.metadata.iccProfileData.data(), dataIccSize)) {
            result.metadata.colorInfo.hasEmbeddedIcc = true;
            std::wstring desc = CImageLoader::ParseICCProfileName(
                result.metadata.iccProfileData.data(), dataIccSize);
            if (!desc.empty())
              result.metadata.ColorSpace = desc;
          } else {
            result.metadata.iccProfileData.clear();
            result.metadata.colorInfo.hasEmbeddedIcc = false;
          }
        } else {
          result.metadata.iccProfileData.clear();
          result.metadata.colorInfo.hasEmbeddedIcc = false;
        }
      };

      useFloat16LinearOutput = false;
      useUint16Output = false;
      if (isHdrTransfer) {
        // Never invoke JxlDecoderSetDesiredIntensityTarget or request libjxl internal linear conversion:
        // libjxl scales relative/PQ linear output by intensity_target (not 80 nits) and ignores
        // SetOutputColorProfile for non-XYB images without CMS. Output native PQ/HLG codewords instead.
        bool outputProfileOk = (info.uses_original_profile == JXL_TRUE);
        if (!info.uses_original_profile) {
          if (encodedColor.color_space == JXL_COLOR_SPACE_RGB) {
            outputProfileOk =
                (JXL_DEC_SUCCESS ==
                 JxlDecoderSetOutputColorProfile(dec, &encodedColor, nullptr, 0));
          } else {
            JxlColorEncoding cicpEnc = {};
            cicpEnc.color_space = JXL_COLOR_SPACE_RGB;
            cicpEnc.white_point = JXL_WHITE_POINT_D65;
            switch (primaries) {
            case QuickView::ColorPrimaries::Rec2020:
              cicpEnc.primaries = JXL_PRIMARIES_2100;
              break;
            case QuickView::ColorPrimaries::DisplayP3:
              cicpEnc.primaries = JXL_PRIMARIES_P3;
              break;
            default:
              cicpEnc.primaries = JXL_PRIMARIES_SRGB;
              break;
            }
            cicpEnc.transfer_function =
                (transfer == QuickView::TransferFunction::PQ)
                    ? JXL_TRANSFER_FUNCTION_PQ
                    : JXL_TRANSFER_FUNCTION_HLG;
            cicpEnc.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
            outputProfileOk =
                (JXL_DEC_SUCCESS ==
                 JxlDecoderSetOutputColorProfile(dec, &cicpEnc, nullptr, 0));
          }
        }

        useUint16Output = !ctx.forcePreview;
        outputDataSpace = QuickView::PixelDataSpace::EncodedHdr;
        outputTransfer = transfer;
        outputPrimaries = primaries;
        if (!info.uses_original_profile && !outputProfileOk) {
          syncFromTargetData();
        }
      } else if (isLinearOrFloat) {
        bool outputProfileOk = (info.uses_original_profile == JXL_TRUE);
        if (!info.uses_original_profile &&
            encodedColor.color_space == JXL_COLOR_SPACE_RGB) {
          outputProfileOk =
              (JXL_DEC_SUCCESS ==
               JxlDecoderSetOutputColorProfile(dec, &encodedColor, nullptr, 0));
        }

        useFloat16LinearOutput = !ctx.forcePreview;
        outputDataSpace = QuickView::PixelDataSpace::SceneLinear;
        outputTransfer = QuickView::TransferFunction::Linear;
        outputPrimaries = primaries;
        if (!info.uses_original_profile && !outputProfileOk) {
          syncFromTargetData();
        }
      } else {
        bool outputProfileMatchedOriginal = (info.uses_original_profile == JXL_TRUE);
        if (!info.uses_original_profile &&
            encodedColor.color_space == JXL_COLOR_SPACE_RGB) {
          outputProfileMatchedOriginal =
              (JXL_DEC_SUCCESS ==
               JxlDecoderSetOutputColorProfile(dec, &encodedColor, nullptr, 0));
        }

        useUint16Output =
            !ctx.forcePreview && !PrefersSdrTarget(ctx) && info.bits_per_sample > 8;
        outputDataSpace = QuickView::PixelDataSpace::EncodedSdr;
        outputTransfer = (transfer != QuickView::TransferFunction::Unknown)
                             ? transfer
                             : QuickView::TransferFunction::SRGB;
        outputPrimaries = primaries;
        if (!info.uses_original_profile && !outputProfileMatchedOriginal) {
          syncFromTargetData();
        }
      }

      result.metadata.colorInfo.transfer = outputTransfer;
      result.metadata.colorInfo.primaries = outputPrimaries;
      result.metadata.colorInfo.nominalBitDepth =
          static_cast<uint8_t>((std::min)(info.bits_per_sample, 255u));
      result.metadata.colorInfo.dataSpace = outputDataSpace;
      result.metadata.hdrMetadata.isValid = true;
      result.metadata.hdrMetadata.transfer = transfer;
      result.metadata.hdrMetadata.primaries = primaries;
      result.metadata.hdrMetadata.isHdr =
          isHdrTransfer || (info.exponent_bits_per_sample > 0);
      result.metadata.hdrMetadata.isSceneLinear =
          (outputDataSpace == QuickView::PixelDataSpace::SceneLinear ||
           outputDataSpace == QuickView::PixelDataSpace::SceneLinearScRgb);

      if (ctx.pMetadata) {
        ctx.pMetadata->HasEmbeddedColorProfile = result.metadata.HasEmbeddedColorProfile;
        ctx.pMetadata->iccProfileData = result.metadata.iccProfileData;
        ctx.pMetadata->ColorSpace = result.metadata.ColorSpace;
        ctx.pMetadata->colorInfo = result.metadata.colorInfo;
        ctx.pMetadata->hdrMetadata = result.metadata.hdrMetadata;
      }
    }

    // [v6.2] Handle EXIF Box
    else if (status == JXL_DEC_BOX) {
      JxlBoxType type;
      if (JXL_DEC_SUCCESS == JxlDecoderGetBoxType(dec, type, JXL_TRUE)) {
        if (memcmp(type, "Exif", 4) == 0 && ctx.pMetadata) {
          uint64_t boxSize = 0;
          if (JXL_DEC_SUCCESS == JxlDecoderGetBoxSizeRaw(dec, &boxSize)) {
            // Header is 4 (size 4) + 4 (type 4) = 8? No, Raw size includes
            // header? JXL API: Raw size is full box size. We need to capture
            // the payload? JxlDecoderSetBoxBuffer captures *payload* if we
            // want? No, it captures remaining data in box. Start position? We
            // use a large buffer to be safe or exact size? Exact size if known.
            // Note: boxSize might be "0" (until end) or 1 (large).
            // Assuming standard box.

            // Safety cap 1MB
            if (boxSize < 1024 * 1024 * 5) { // 5MB limit
              jxlExifBuffer.resize((size_t)boxSize);
              JxlDecoderSetBoxBuffer(dec, jxlExifBuffer.data(),
                                     jxlExifBuffer.size());
            }
          }
        }
      }
    } else if (status == JXL_DEC_FRAME) {
      // Frame info
      JxlFrameHeader frameHeader;
      if (JXL_DEC_SUCCESS == JxlDecoderGetFrameHeader(dec, &frameHeader)) {
        if (wantPreview && frameHeader.is_last) {
          // We wanted preview but this is main?
          // Implicitly handled by event flow.
        }
      }
    } else if (status == JXL_DEC_FRAME_PROGRESSION) {
      // [v8.3] Catch the Rabbit: 1:8 Progressive DC Preview
      // [Fix] Only return DC preview early if forcePreview is set (Titan base
      // layer). For normal SubmitFullDecode, we MUST continue to full decode.
      if (ctx.forcePreview) {
        size_t ratio = JxlDecoderGetIntendedDownsamplingRatio(dec);
        if (ratio >= 4 && ratio <= 16) {
          size_t downW = info.xsize / ratio;
          size_t downH = info.ysize / ratio;
          if (downW == 0)
            downW = 1;
          if (downH == 0)
            downH = 1;

          size_t bufferSize = downW * downH * 4;
          pixels = ctx.allocator(bufferSize);
          if (!pixels) {
            JxlDecoderDestroy(dec);
            return E_OUTOFMEMORY;
          }

          if (JXL_DEC_SUCCESS !=
              JxlDecoderSetImageOutBuffer(dec, &format, pixels, bufferSize)) {
            JxlDecoderDestroy(dec);
            if (ctx.freeFunc && pixels)
              ctx.freeFunc(pixels);
            return E_FAIL;
          }

          if (JXL_DEC_SUCCESS != JxlDecoderFlushImage(dec)) {
            JxlDecoderDestroy(dec);
            if (ctx.freeFunc && pixels)
              ctx.freeFunc(pixels);
            return E_FAIL;
          }

          JxlDecoderDestroy(dec);
          ImageLoaderSimd::SwizzleRGBAToBGRA(pixels, downW * downH);

          result.pixels = pixels;
          result.width = (int)downW;
          result.height = (int)downH;
          result.stride = (int)downW * 4;
          result.format = PixelFormat::BGRA8888;
          result.success = true;

          // Fill metadata
          result.metadata.FormatDetails = L"JXL";
          if (info.have_animation)
            result.metadata.FormatDetails += L" [Anim]";
          result.metadata.LoaderName = L"libjxl (Prog DC)"; // Success marker

          return S_OK;
        }
      }
      // else: not forcePreview, ignore DC event and continue to full decode
    } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
      if (useFloat16LinearOutput) {
        format.data_type = JXL_TYPE_FLOAT16;
      } else if (useUint16Output) {
        format.data_type = JXL_TYPE_UINT16;
      }

      size_t bufferSize = 0;
      if (JXL_DEC_SUCCESS !=
          JxlDecoderImageOutBufferSize(dec, &format, &bufferSize)) {
        JxlDecoderDestroy(dec);
        if (ctx.freeFunc && pixels)
          ctx.freeFunc(pixels);
        return E_FAIL;
      }

      // Determine dimensions for stride
      // JXL doesn't give dimensions in this event easily?
      // It uses BasicInfo OR FrameHeader.
      // Assuming basic info for Full, or separate for Preview.
      // Wait, BasicInfo is for Full. Preview has separate dims.
      // JxlDecoderGetBox? No.
      // In JXL_DEC_FRAME we got header.
      // Simplification: We trust JXLBufferSize.

      // We need width for stride.
      // Re-query basic info or use info?
      // If it's preview, info might be wrong.
      // Actually JxlDecoderGetBasicInfo gives preview dimensions? No.
      // Let's assume packed RGBA (stride = w*4) for JXL default.
      // IF we want aligned stride, we must know Width.

      // NOTE: LibJXL doesn't support custom stride easily in simple API?
      // "The buffer must be at least bufferSize bytes".
      // It writes packed?
      // "align" in JxlPixelFormat. 0 means default (packed?).

      // We will use packed buffer and let Caller handle it (result.stride = 0
      // implies packed or logic? No result.stride must be set) If we don't know
      // Width, we can't set Stride. But we DO know width from BasicInfo (full)
      // or FrameHeader? Let's stick to Packed allocation for JXL.

      // [Fix] Prevent massive memory allocation stalls (e.g. 4.8GB for 1.2
      // GigaPixel JXL) This prevents the OS from thrashing the page file for 15
      // seconds before crashing.
      if (ctx.allowFakeBase &&
          bufferSize > 1024ULL * 1024ULL * 1024ULL) { // 1 GB limit
        QV_LOG("JXL_DC", TraceLoggingString("TooLarge FakeStub", "Action"));
        // We fake a 1x1 transparent pixel to satisfy the pipeline,
        // BUT we return the TRUE image dimensions to out results.
        // This ensures the Tile Engine correctly calculates regions.
        pixels = ctx.allocator(4); // 1 pixel
        if (!pixels) {
          JxlDecoderDestroy(dec);
          return E_OUTOFMEMORY;
        }

        memset(pixels, 0, 4); // Transparent pixel

        JxlDecoderDestroy(dec);

        result.pixels = pixels;
        result.width = 1;
        result.height = 1;
        result.stride = 4;
        result.format = PixelFormat::BGRA8888;
        result.metadata.Width = info.xsize;
        result.metadata.Height = info.ysize;
        result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
        result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
        result.metadata.colorInfo.nominalBitDepth = 8;
        result.metadata.hdrMetadata.isHdr = false;
        result.metadata.hdrMetadata.isSceneLinear = false;
        result.success = true;

        if (result.metadata.Format.empty()) {
          result.metadata.Format = L"JXL";
        }
        result.metadata.FormatDetails = L"JXL";
        if (info.have_animation)
          result.metadata.FormatDetails += L" [Anim]";
        result.metadata.LoaderName = L"libjxl (Fake Base)";

        if (ctx.pMetadata) {
          ctx.pMetadata->Width = info.xsize;
          ctx.pMetadata->Height = info.ysize;
          if (ctx.pMetadata->Format.empty()) {
            ctx.pMetadata->Format = L"JXL";
          }
        }

        return S_OK;
      }

      pixels = ctx.allocator(bufferSize);
      if (!pixels) {
        JxlDecoderDestroy(dec);
        return E_OUTOFMEMORY;
      }

      if (JXL_DEC_SUCCESS !=
          JxlDecoderSetImageOutBuffer(dec, &format, pixels, bufferSize)) {
        JxlDecoderDestroy(dec);
        if (ctx.freeFunc && pixels)
          ctx.freeFunc(pixels);
        return E_FAIL;
      }
    } else if (status == JXL_DEC_FULL_IMAGE ||
               status == JXL_DEC_PREVIEW_IMAGE) {
      // Done?
      // If Preview, we might stop here if wantPreview is true.
      // But we need to know the Width/Height of what we just decoded!
      // JxlDecoderGetBasicInfo only gives Main image.
      // If it was Preview, how to get dims?
      // JxlDecoderGetFrameHeader logic earlier?
      // We should cache frame dims.

      // Fallback: Use info.xsize/ysize for Full.
      finalW = info.xsize;
      finalH = info.ysize;
      // If scaling was supported (not in 0.9 simple API?), we'd check.

      // If this was preview...
      if (status == JXL_DEC_PREVIEW_IMAGE) {
        if (info.have_preview) {
          finalW = info.preview.xsize;
          finalH = info.preview.ysize;
        }
      }

      // Success
      JxlDecoderDestroy(dec);
      result.pixels = pixels;
      result.width = finalW;
      result.height = finalH;
      if (useFloat16LinearOutput) {
        result.stride = finalW * 8;
        result.format = PixelFormat::R16G16B16A16_FLOAT;
        result.metadata.colorInfo.dataSpace = outputDataSpace;
        result.metadata.colorInfo.transfer = outputTransfer;
        result.metadata.colorInfo.primaries = outputPrimaries;
        result.metadata.colorInfo.nominalBitDepth =
            static_cast<uint8_t>((std::min)(info.bits_per_sample, 255u));
        result.metadata.hdrMetadata.isSceneLinear = true;
      } else if (useUint16Output) {
        result.stride = finalW * 8;
        result.format = PixelFormat::R16G16B16A16_UNORM;
        result.metadata.colorInfo.dataSpace = outputDataSpace;
        result.metadata.colorInfo.transfer = outputTransfer;
        result.metadata.colorInfo.primaries = outputPrimaries;
        result.metadata.colorInfo.nominalBitDepth =
            static_cast<uint8_t>((std::min)(info.bits_per_sample, 255u));
        result.metadata.hdrMetadata.isSceneLinear = false;
      } else {
        // [v8.6] Fix: JXL outputs RGBA Straight, D2D needs BGRA Premultiplied.
        ImageLoaderSimd::SwizzleRGBAToBGRA(pixels, (size_t)finalW * finalH);
        result.stride = finalW * 4;
        result.format = PixelFormat::BGRA8888;
        result.metadata.colorInfo.dataSpace = outputDataSpace;
        result.metadata.colorInfo.transfer = outputTransfer;
        result.metadata.colorInfo.primaries = outputPrimaries;
        result.metadata.colorInfo.nominalBitDepth = 8;
        result.metadata.hdrMetadata.isSceneLinear = false;
      }
      result.success = true;

      // [v5.3] Fill metadata directly
      result.metadata.FormatDetails = L"JXL";
      if (status == JXL_DEC_PREVIEW_IMAGE)
        result.metadata.FormatDetails += L" (Preview)";
      if (info.have_animation)
        result.metadata.FormatDetails += L" [Anim]";
      result.metadata.hdrMetadata.isValid = true;
      result.metadata.hdrMetadata.transfer = transfer;
      result.metadata.hdrMetadata.primaries = primaries;
      result.metadata.hdrMetadata.isHdr =
          (transfer == QuickView::TransferFunction::PQ ||
           transfer == QuickView::TransferFunction::HLG ||
           info.exponent_bits_per_sample > 0);

      // [v6.2] Parse Captured EXIF
      if (!jxlExifBuffer.empty() && result.metadata.IsEmpty()) {
        // JXL Exif box usually starts with 4 byte offset? Or straight TIFF?
        // 00 00 00 06 (big endian) + "Exif\0\0" ?
        // Or just Raw TIFF?
        // Spec says "Exif" box contains Exif data.
        // Usually it's: [4 bytes offset] [Exif\0\0] [TIFF...] ?
        // Or just TIFF?
        // EasyExif expects standard Exif header or TIFF.
        // Let's try direct first, then offset.
        easyexif::EXIFInfo exif;
        if (exif.parseFromEXIFSegment(jxlExifBuffer.data(),
                                      (unsigned)jxlExifBuffer.size()) == 0) {
          PopulateMetadataFromEasyExif_Refined(exif, result.metadata);
        } else {
          // Try skipping 4 bytes (offset?)
          if (jxlExifBuffer.size() > 4) {
            if (exif.parseFromEXIFSegment(
                    jxlExifBuffer.data() + 4,
                    (unsigned)(jxlExifBuffer.size() - 4)) == 0) {
              PopulateMetadataFromEasyExif_Refined(exif, result.metadata);
            }
          }
        }
      }

      result.metadata.Width = finalW;
      result.metadata.Height = finalH;
      return S_OK;
    } else if (status == JXL_DEC_FRAME_PROGRESSION) {
      // [Deep Cancel] Progression event triggers loop to CheckCancel
      continue;
    } else if (status == JXL_DEC_SUCCESS) {
      // Finished
      break;
    }
  }

  JxlDecoderDestroy(dec);
  if (ctx.freeFunc && pixels)
    ctx.freeFunc(pixels);
  return E_FAIL;
}

} // namespace JXL

namespace AVIF {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result) {
  avifDecoder *decoder = avifDecoderCreate();
  if (!decoder)
    return E_OUTOFMEMORY;

  decoder->imageContentToDecode |= AVIF_IMAGE_CONTENT_GAIN_MAP;

  decoder->strictFlags = AVIF_STRICT_DISABLED;
  const unsigned int threads = std::thread::hardware_concurrency();
  decoder->maxThreads = threads > 0 ? threads : 4;

  avifResult avifHr = avifDecoderSetIOMemory(decoder, data, size);
  if (avifHr != AVIF_RESULT_OK) {
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  avifHr = avifDecoderParse(decoder);
  if (avifHr != AVIF_RESULT_OK) {
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  avifHr = avifDecoderNextImage(decoder);
  if (avifHr != AVIF_RESULT_OK) {
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  const int origW = decoder->image->width;
  const int origH = decoder->image->height;
  const bool hasAlpha =
      (decoder->image->alphaPlane != nullptr) || (decoder->alphaPresent == AVIF_TRUE);

  // Only scale in YUV space for opaque AVIFs; alpha-bearing AVIFs must be
  // YUV->RGB premultiplied first to avoid chroma/transparent color bleeding.
  if (!hasAlpha && ctx.targetWidth > 0 && ctx.targetHeight > 0 &&
      (origW > ctx.targetWidth || origH > ctx.targetHeight)) {
    const double scale =
        (std::min)(static_cast<double>(ctx.targetWidth) / (std::max)(1, origW),
                   static_cast<double>(ctx.targetHeight) /
                       (std::max)(1, origH));
    if (scale > 0.0 && scale < 1.0) {
      const uint32_t scaledW =
          (std::max)(1u, static_cast<uint32_t>(origW * scale + 0.5));
      const uint32_t scaledH =
          (std::max)(1u, static_cast<uint32_t>(origH * scale + 0.5));
      (void)avifImageScale(decoder->image, scaledW, scaledH, &decoder->diag);
    }
  }

  QuickView::TransferFunction transfer =
      MapAvifTransferFunction(decoder->image->transferCharacteristics);
  QuickView::ColorPrimaries primaries =
      MapAvifPrimaries(decoder->image->colorPrimaries);
  const bool hasIcc =
      (decoder->image->icc.data && decoder->image->icc.size > 0);
  if (hasIcc) {
    result.metadata.iccProfileData.assign(
        decoder->image->icc.data,
        decoder->image->icc.data + decoder->image->icc.size);
    result.metadata.HasEmbeddedColorProfile = true;
    result.metadata.colorInfo.hasEmbeddedIcc = true;
    std::wstring desc = CImageLoader::ParseICCProfileName(
        decoder->image->icc.data, decoder->image->icc.size);
    if (!desc.empty()) {
      result.metadata.ColorSpace = desc;
    }
    QuickView::ColorPrimaries cicpPrimaries = QuickView::ColorPrimaries::Unknown;
    QuickView::TransferFunction cicpTransfer = QuickView::TransferFunction::Unknown;
    if (QuickView::TryParseIccCicp(decoder->image->icc.data,
                                    decoder->image->icc.size,
                                    &cicpPrimaries, &cicpTransfer)) {
      if (transfer == QuickView::TransferFunction::Unknown &&
          cicpTransfer != QuickView::TransferFunction::Unknown) {
        transfer = cicpTransfer;
      }
      if (primaries == QuickView::ColorPrimaries::Unknown &&
          cicpPrimaries != QuickView::ColorPrimaries::Unknown) {
        primaries = cicpPrimaries;
      }
    }
    if (primaries == QuickView::ColorPrimaries::Unknown &&
        !result.metadata.ColorSpace.empty()) {
      primaries = GuessPrimariesFromMetadataColorSpace(result.metadata);
    }
  }

  const bool preferSdrTarget = PrefersSdrTarget(ctx);
  const bool isPureHdrFormat =
      (transfer == QuickView::TransferFunction::Linear ||
       transfer == QuickView::TransferFunction::PQ ||
       transfer == QuickView::TransferFunction::HLG);
  const bool isHighBitDepthSdr =
      (decoder->image->depth > 8) && !isPureHdrFormat && !decoder->image->gainMap;
  const bool useHighBitDepthOutput =
      isPureHdrFormat ||
      (!preferSdrTarget && decoder->image->gainMap != nullptr) ||
      (!preferSdrTarget && isHighBitDepthSdr);

  if (useHighBitDepthOutput) {
    if (decoder->image->gainMap) {
      uint8_t *gainMappedPixels = nullptr;
      int gainMappedWidth = 0;
      int gainMappedHeight = 0;
      int gainMappedStride = 0;
      std::wstring gainMapFormatDetails;
      if (TryDecodeAvifGainMappedLinearRGBA(
              decoder, ctx, &gainMappedPixels, &gainMappedWidth,
              &gainMappedHeight, &gainMappedStride,
              &result.metadata.hdrMetadata, &gainMapFormatDetails)) {
        result.pixels = gainMappedPixels;
        result.width = gainMappedWidth;
        result.height = gainMappedHeight;
        result.stride = gainMappedStride;
        result.format = PixelFormat::R16G16B16A16_FLOAT;
        result.success = true;
        result.metadata.LoaderName = L"libavif (Unified HDR GainMap)";
        result.metadata.Width = origW;
        result.metadata.Height = origH;
        result.metadata.colorInfo.dataSpace =
            QuickView::PixelDataSpace::SceneLinear;
        result.metadata.colorInfo.transfer =
            QuickView::TransferFunction::Linear;
        result.metadata.colorInfo.primaries =
            result.metadata.hdrMetadata.primaries;
        result.metadata.colorInfo.nominalBitDepth = decoder->image->depth;
        // Gain map output is already linearized into alt/base output primaries; clear base SDR ICC to prevent double transform.
        result.metadata.iccProfileData.clear();
        result.metadata.HasEmbeddedColorProfile = false;
        result.metadata.colorInfo.hasEmbeddedIcc = false;
        result.metadata.FormatDetails = gainMapFormatDetails;
        avifDecoderDestroy(decoder);
        return S_OK;
      }
    }

    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, decoder->image);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.depth = 16;
    rgb.alphaPremultiplied = AVIF_FALSE;
    rgb.maxThreads = decoder->maxThreads;

    avifHr = avifRGBImageAllocatePixels(&rgb);
    if (avifHr != AVIF_RESULT_OK) {
      avifDecoderDestroy(decoder);
      return E_OUTOFMEMORY;
    }

    avifHr = avifImageYUVToRGB(decoder->image, &rgb);
    if (avifHr != AVIF_RESULT_OK) {
      avifRGBImageFreePixels(&rgb);
      avifDecoderDestroy(decoder);
      return E_FAIL;
    }

    const int width = rgb.width;
    const int height = rgb.height;
    const int stride = CalculateSIMDAlignedStride(width, 8);
    uint8_t *pixels = ctx.allocator(static_cast<size_t>(stride) * height);
    if (!pixels) {
      avifRGBImageFreePixels(&rgb);
      avifDecoderDestroy(decoder);
      return E_OUTOFMEMORY;
    }

    if (isHighBitDepthSdr) {
// Copy high precision raw pixels without manual CPU linearization to prevent
// double ICC-LUT mismatch
#pragma omp parallel for schedule(static)
      for (int y = 0; y < height; ++y) {
        uint8_t *dst = pixels + static_cast<size_t>(y) * stride;
        const uint8_t *src = rgb.pixels + static_cast<size_t>(y) * rgb.rowBytes;
        memcpy(dst, src,
               static_cast<size_t>(width) *
                   8); // RGBA 16-bit = 8 bytes per pixel
      }
      result.pixels = pixels;
      result.width = width;
      result.height = height;
      result.stride = stride;
      result.format = PixelFormat::R16G16B16A16_UNORM;
      result.success = true;
      result.metadata.LoaderName = L"libavif (Unified SDR HighBitDepth)";
      result.metadata.Width = origW;
      result.metadata.Height = origH;
      result.metadata.colorInfo.dataSpace =
          QuickView::PixelDataSpace::EncodedSdr;
      result.metadata.colorInfo.transfer =
          (transfer != QuickView::TransferFunction::Unknown)
              ? transfer
              : QuickView::TransferFunction::SRGB;
      result.metadata.colorInfo.primaries = primaries;
      result.metadata.colorInfo.nominalBitDepth = decoder->image->depth;
      PopulateAvifHdrStaticMetadata(decoder->image,
                                    &result.metadata.hdrMetadata);
      result.metadata.hdrMetadata.isSceneLinear = false;
      result.metadata.hdrMetadata.isHdr = false;
      wchar_t fmtBuf[128];
      swprintf_s(fmtBuf,
                 hasIcc ? L"%d-bit SDR AVIF [ICC]" : L"%d-bit SDR AVIF",
                 decoder->image->depth);
      result.metadata.FormatDetails = fmtBuf;
      avifRGBImageFreePixels(&rgb);
      avifDecoderDestroy(decoder);
      return S_OK;
    }

    static const auto alphaLut = []() {
      std::vector<uint16_t> arr(65536);
      for (int i = 0; i < 65536; ++i) {
        float v = static_cast<float>(i) / 65535.0f;
        arr[i] = DirectX::PackedVector::XMConvertFloatToHalf(v);
      }
      return arr;
    }();
    const uint16_t *lutAlphaPtr = alphaLut.data();

    if (transfer == QuickView::TransferFunction::HLG) {
      // ITU-R BT.2100 HLG OOTF is luminance-coupled across channels (Ys^0.2).
      const float *hlgInvLut = ColorMath::GetHlg16ToSceneLinearLut();
#pragma omp parallel for schedule(static)
      for (int y = 0; y < height; ++y) {
        uint16_t *dst = reinterpret_cast<uint16_t *>(
            pixels + static_cast<size_t>(y) * stride);
        const uint16_t *src = reinterpret_cast<const uint16_t *>(
            rgb.pixels + static_cast<size_t>(y) * rgb.rowBytes);
        for (int x = 0; x < width; ++x) {
          const float er = hlgInvLut[src[x * 4 + 0]];
          const float eg = hlgInvLut[src[x * 4 + 1]];
          const float eb = hlgInvLut[src[x * 4 + 2]];
          const float ys = 0.2627f * er + 0.6780f * eg + 0.0593f * eb;
          const float gain = (ys > 0.0f) ? (std::pow(ys, 0.2f) * 12.5f) : 0.0f;
          dst[x * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(er * gain);
          dst[x * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(eg * gain);
          dst[x * 4 + 2] = DirectX::PackedVector::XMConvertFloatToHalf(eb * gain);
          dst[x * 4 + 3] = lutAlphaPtr[src[x * 4 + 3]];
        }
      }
    } else {
      // 1. Thread-safe static lookup tables precomputation (Magic Statics)
      const uint16_t *lutColorPtr = nullptr;
      std::vector<uint16_t> localLutColor; // Fallback for rare/custom curves

      if (transfer == QuickView::TransferFunction::PQ) {
        static const auto pqLut = []() {
          std::vector<uint16_t> arr(65536);
          for (int i = 0; i < 65536; ++i) {
            float v = static_cast<float>(i) / 65535.0f;
            float linearColor =
                DecodeTransferToLinear(v, QuickView::TransferFunction::PQ);
            arr[i] = DirectX::PackedVector::XMConvertFloatToHalf(linearColor);
          }
          return arr;
        }();
        lutColorPtr = pqLut.data();
      } else {
        localLutColor.resize(65536);
        for (int i = 0; i < 65536; ++i) {
          float v = static_cast<float>(i) / 65535.0f;
          float linearColor = DecodeTransferToLinear(v, transfer);
          localLutColor[i] =
              DirectX::PackedVector::XMConvertFloatToHalf(linearColor);
        }
        lutColorPtr = localLutColor.data();
      }

// 2. Perform zero-calculation memory-aligned lookup copy
#pragma omp parallel for schedule(static)
      for (int y = 0; y < height; ++y) {
        uint16_t *dst = reinterpret_cast<uint16_t *>(
            pixels + static_cast<size_t>(y) * stride);
        const uint16_t *src = reinterpret_cast<const uint16_t *>(
            rgb.pixels + static_cast<size_t>(y) * rgb.rowBytes);
        for (int x = 0; x < width; ++x) {
          dst[x * 4 + 0] = lutColorPtr[src[x * 4 + 0]];
          dst[x * 4 + 1] = lutColorPtr[src[x * 4 + 1]];
          dst[x * 4 + 2] = lutColorPtr[src[x * 4 + 2]];
          dst[x * 4 + 3] = lutAlphaPtr[src[x * 4 + 3]];
        }
      }
    }

    result.pixels = pixels;
    result.width = width;
    result.height = height;
    result.stride = stride;
    result.format = PixelFormat::R16G16B16A16_FLOAT;
    result.success = true;
    result.metadata.LoaderName = L"libavif (Unified HDR)";
    result.metadata.Width = origW;
    result.metadata.Height = origH;
    result.metadata.colorInfo.dataSpace =
        (transfer == QuickView::TransferFunction::PQ ||
         transfer == QuickView::TransferFunction::HLG)
            ? QuickView::PixelDataSpace::SceneLinearScRgb
            : QuickView::PixelDataSpace::SceneLinear;
    result.metadata.colorInfo.transfer = QuickView::TransferFunction::Linear;
    result.metadata.colorInfo.primaries = primaries;
    result.metadata.colorInfo.nominalBitDepth = decoder->image->depth;
    PopulateAvifHdrStaticMetadata(decoder->image, &result.metadata.hdrMetadata);
    result.metadata.hdrMetadata.transfer = transfer;
    result.metadata.hdrMetadata.primaries = primaries;
    result.metadata.hdrMetadata.isSceneLinear = true;
    result.metadata.hdrMetadata.isHdr =
        (transfer == QuickView::TransferFunction::Linear ||
         transfer == QuickView::TransferFunction::PQ ||
         transfer == QuickView::TransferFunction::HLG ||
         decoder->image->gainMap != nullptr);

    wchar_t fmtBuf[128];
    swprintf_s(fmtBuf, L"%d-bit HDR AVIF", decoder->image->depth);
    result.metadata.FormatDetails = fmtBuf;
    if (decoder->image->clli.maxCLL > 0 || decoder->image->clli.maxPALL > 0) {
      result.metadata.FormatDetails += L" [CLLI]";
    }
    if (decoder->image->gainMap) {
      result.metadata.FormatDetails += L" [GainMap]";
    }

    avifRGBImageFreePixels(&rgb);
    avifDecoderDestroy(decoder);
    return S_OK;
  }

  avifRGBImage rgb;
  avifRGBImageSetDefaults(&rgb, decoder->image);
  rgb.format = AVIF_RGB_FORMAT_BGRA;
  rgb.depth = 8;
  rgb.alphaPremultiplied = AVIF_TRUE;
  rgb.maxThreads = decoder->maxThreads;

  avifHr = avifRGBImageAllocatePixels(&rgb);
  if (avifHr != AVIF_RESULT_OK) {
    avifDecoderDestroy(decoder);
    return E_OUTOFMEMORY;
  }

  avifHr = avifImageYUVToRGB(decoder->image, &rgb);
  if (avifHr != AVIF_RESULT_OK) {
    avifRGBImageFreePixels(&rgb);
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  int width = static_cast<int>(rgb.width);
  int height = static_cast<int>(rgb.height);
  int stride = static_cast<int>(rgb.rowBytes);
  uint8_t *pixels = nullptr;
  if (hasAlpha && ctx.targetWidth > 0 && ctx.targetHeight > 0 &&
      (width > ctx.targetWidth || height > ctx.targetHeight)) {
    const double scale =
        (std::min)(static_cast<double>(ctx.targetWidth) / (std::max)(1, width),
                   static_cast<double>(ctx.targetHeight) / (std::max)(1, height));
    const int scaledW = (std::max)(1, static_cast<int>(width * scale + 0.5));
    const int scaledH = (std::max)(1, static_cast<int>(height * scale + 0.5));
    const int scaledStride = CalculateAlignedStride(scaledW, 4);
    pixels = ctx.allocator(static_cast<size_t>(scaledStride) * scaledH);
    if (!pixels) {
      avifRGBImageFreePixels(&rgb);
      avifDecoderDestroy(decoder);
      return E_OUTOFMEMORY;
    }
    DownscaleBgra8BoxBilinear(rgb.pixels, width, height, stride,
                              pixels, scaledW, scaledH, scaledStride);
    width = scaledW;
    height = scaledH;
    stride = scaledStride;
  } else {
    pixels = ctx.allocator(static_cast<size_t>(stride) * height);
    if (!pixels) {
      avifRGBImageFreePixels(&rgb);
      avifDecoderDestroy(decoder);
      return E_OUTOFMEMORY;
    }
    memcpy(pixels, rgb.pixels, static_cast<size_t>(stride) * height);
  }

  result.pixels = pixels;
  result.width = width;
  result.height = height;
  result.stride = stride;
  result.format = PixelFormat::BGRA8888;
  result.success = true;
  result.metadata.LoaderName = L"libavif (Unified)";
  result.metadata.Width = origW;
  result.metadata.Height = origH;
  PopulateAvifHdrStaticMetadata(decoder->image, &result.metadata.hdrMetadata);
  result.metadata.hdrMetadata.transfer = transfer;
  result.metadata.hdrMetadata.primaries = primaries;
  result.metadata.colorInfo.transfer =
      (transfer != QuickView::TransferFunction::Unknown)
          ? transfer
          : QuickView::TransferFunction::SRGB;
  result.metadata.colorInfo.primaries = primaries;
  result.metadata.colorInfo.nominalBitDepth = static_cast<uint8_t>(
      (std::min)(static_cast<uint32_t>(decoder->image->depth), 255u));
  result.metadata.colorInfo.dataSpace =
      (transfer == QuickView::TransferFunction::PQ ||
       transfer == QuickView::TransferFunction::HLG)
          ? QuickView::PixelDataSpace::EncodedHdr
          : QuickView::PixelDataSpace::EncodedSdr;
  result.metadata.hdrMetadata.isHdr = result.metadata.colorInfo.dataSpace ==
                                      QuickView::PixelDataSpace::EncodedHdr;

  wchar_t fmtBuf[128];
  swprintf_s(fmtBuf, L"%d-bit AVIF", decoder->image->depth);
  result.metadata.FormatDetails = fmtBuf;
  if (decoder->image->clli.maxCLL > 0 || decoder->image->clli.maxPALL > 0) {
    result.metadata.FormatDetails += L" [CLLI]";
  }
  if (decoder->image->gainMap) {
    result.metadata.FormatDetails += L" [GainMap]";
  }

  avifRGBImageFreePixels(&rgb);
  avifDecoderDestroy(decoder);
  return S_OK;
}
} // namespace AVIF

namespace RawCodec {
// [v7.5] Optimized RAW Decoder (LibRaw)
// Strategy: Prio Embedded Preview -> Fallback Half-Size -> Full Size (if
// Forced)
static HRESULT Load(LPCWSTR filePath, const DecodeContext &ctx,
                    DecodeResult &result) {
  // Allocate LibRaw on heap to avoid ~750 KB stack frame overflow
  std::unique_ptr<LibRaw> rawPtr(new (std::nothrow) LibRaw());
  if (!rawPtr)
    return E_OUTOFMEMORY;
  LibRaw &RawProcessor = *rawPtr;

  // Debug: Entry point
  QV_LOG("RawCodec_Load", TraceLoggingString("Enter", "Action"));

  // [v9.3] Use wide-char path directly on Windows (fixes -100009 error)
  // LibRaw on Windows supports open_file(const wchar_t*) overload
#ifdef _WIN32
  int openResult = RawProcessor.open_file(filePath);
#else
  // Fallback to UTF-8 for non-Windows
  std::string pathUtf8;
  int len = WideCharToMultiByte(CP_UTF8, 0, filePath, -1, NULL, 0, NULL, NULL);
  if (len > 0) {
    pathUtf8.resize(len);
    WideCharToMultiByte(CP_UTF8, 0, filePath, -1, &pathUtf8[0], len, NULL,
                        NULL);
    pathUtf8.pop_back();
  }
  int openResult = RawProcessor.open_file(pathUtf8.c_str());
#endif
  if (openResult != LIBRAW_SUCCESS) {
    QV_LOG("RawCodec_Load", TraceLoggingString("OpenFailed", "Action"),
           TraceLoggingInt32(openResult, "Result"));
    return E_FAIL;
  }
  QV_LOG("RawCodec_Load", TraceLoggingString("OpenOK", "Action"));

  // [v10.1] Capture RAW orientation early
  int flip = RawProcessor.imgdata.sizes.flip;
  int exifOrientation = 1;
  // Mapping: LibRaw internal flip enum -> EXIF orientation tag
  if (flip == 3)
    exifOrientation = 3; // 180
  else if (flip == 6)
    exifOrientation = 6; // 90 CW (Rotate 90)
  else if (flip == 5)
    exifOrientation = 8; // 90 CCW (Rotate 270)
  else if (flip == 1)
    exifOrientation = 2; // Flipped
  else if (flip == 2)
    exifOrientation = 4;
  else if (flip == 4)
    exifOrientation = 5;
  else if (flip == 7)
    exifOrientation = 7;
  else
    exifOrientation = 1;

  result.metadata.ExifOrientation = exifOrientation;

  // [v10.1] Force NOT flipping in LibRaw so UI Renderer can handle it with
  // zero-copy/fast-path This ensures consistency with JPEG/WebP/PNG loaders
  // which don't rotate pixels.
  RawProcessor.imgdata.params.user_flip = 0;

  // 2. Strategy Check
  // Force Raw Logic: If enabled, we skip embedded preview and force full
  // process. // [USER REQUEST]
  bool forceRawStart = g_runtime.ForceRawDecode;

  // If NOT forced, prioritize embedded preview extraction
  if (!forceRawStart) {
    int unpackResult = RawProcessor.unpack_thumb();

    // Debug logging
    QV_LOG("RawCodec_Load", TraceLoggingString("UnpackThumb", "Action"),
           TraceLoggingInt32(unpackResult, "Result"));

    if (unpackResult == LIBRAW_SUCCESS) {
      libraw_processed_image_t *thumb = RawProcessor.dcraw_make_mem_thumb();

      QV_LOG("RawCodec_Load", TraceLoggingString("ThumbInfo", "Action"),
             TraceLoggingBool(thumb != nullptr, "HasThumb"),
             TraceLoggingInt32(thumb ? thumb->type : -1, "Type"),
             TraceLoggingInt32(thumb ? thumb->data_size : 0, "Size"));

      if (thumb) {
        if (thumb->type == LIBRAW_IMAGE_JPEG) {
          // Delegate to Codec::JPEG
          HRESULT hr =
              JPEG::Load((uint8_t *)thumb->data, thumb->data_size, ctx, result);
          if (SUCCEEDED(hr)) {
            RawProcessor.dcraw_clear_mem(thumb);
            // Override Metadata
            result.metadata.LoaderName = L"LibRaw (Preview)";
            // We keep the ExifOrientation from JPEG::Load or the one we
            // captured above
            if (result.metadata.ExifOrientation <= 1)
              result.metadata.ExifOrientation = exifOrientation;
            QV_LOG("RawCodec_Load",
                   TraceLoggingString("PreviewJPEG OK", "Action"));
            return S_OK;
          }
          QV_LOG("RawCodec_Load",
                 TraceLoggingString("PreviewJPEG Failed", "Action"));
        } else if (thumb->type == LIBRAW_IMAGE_BITMAP) {
          // RGB Bitmap
          if (thumb->bits == 8 && thumb->colors == 3) {
            int w = thumb->width;
            int h = thumb->height;
            int stride = CalculateSIMDAlignedStride(w, 4);
            size_t totalSize = (size_t)stride * h;

            uint8_t *pixels = ctx.allocator(totalSize);
            if (pixels) {
              uint8_t *src = (uint8_t *)thumb->data;
              uint8_t *dst = pixels;
              ImageLoaderSimd::ConvertRGBToBGRA(src, dst, w, h, stride);

              result.pixels = pixels;
              result.width = w;
              result.height = h;
              result.stride = stride;
              result.format = PixelFormat::BGRA8888;
              result.success = true;
              result.metadata.LoaderName = L"LibRaw (PreviewBmp)";
              result.metadata.FormatDetails = L"Embedded Bitmap";
              result.metadata.Width = w;
              result.metadata.Height = h;
              result.metadata.ExifOrientation =
                  exifOrientation; // [Fix] Preserve orientation

              RawProcessor.dcraw_clear_mem(thumb);
              return S_OK;
            }
          }
        }
        RawProcessor.dcraw_clear_mem(thumb);
      }
    }
  } // End embedded preview attempt

  // 3. Decode Fallback (LibRaw Processing)
  // "Extract failed then half size. Not active full size... unless forced."

  if (ctx.checkCancel && ctx.checkCancel())
    return E_ABORT;

  // 1. Target Color Space & Gamma Mapping
  int outputColor = 1; // Default sRGB
  QuickView::ColorPrimaries outPrimaries = QuickView::ColorPrimaries::SRGB;

  if (ctx.targetPrimaries == QuickView::ColorPrimaries::AdobeRGB) {
    outputColor = 2; // Adobe RGB (1998)
    outPrimaries = QuickView::ColorPrimaries::AdobeRGB;
  } else if (ctx.targetPrimaries == QuickView::ColorPrimaries::DisplayP3) {
    outputColor = 3; // Wide Gamut RGB (covers DCI-P3)
    outPrimaries = QuickView::ColorPrimaries::DisplayP3;
  } else if (ctx.targetPrimaries == QuickView::ColorPrimaries::ProPhotoRGB) {
    outputColor = 4; // ProPhoto RGB (ROMM RGB)
    outPrimaries = QuickView::ColorPrimaries::ProPhotoRGB;
  }

  RawProcessor.imgdata.params.output_color = outputColor;
  RawProcessor.imgdata.params.use_camera_wb = 1;
  RawProcessor.imgdata.params.use_auto_wb = 1; // Fallback to Auto-WB if Camera WB is missing
  RawProcessor.imgdata.params.use_camera_matrix = 3; // Use camera color matrix
  RawProcessor.imgdata.params.no_auto_bright = 1; // Disable auto brightness guessing
  RawProcessor.imgdata.params.highlight = 0; // Natural highlight clip
  RawProcessor.imgdata.params.exp_correc = 0; // Preserve linear dynamic range
  RawProcessor.imgdata.params.exp_shift = 1.0f;
  RawProcessor.imgdata.params.gamm[0] = 1.0 / 2.222; // Standard sRGB/P3 Gamma curve
  RawProcessor.imgdata.params.gamm[1] = 4.5;
  RawProcessor.imgdata.params.output_bps = 8; // Guarantee 8-bit output

  // [v9.9] Optimize demosaic algorithm based on decode mode
  if (g_runtime.ForceRawDecode) {
    // Full Decode: Use AHD for quality
    RawProcessor.imgdata.params.user_qual = 2; // AHD (Standard Quality)
    RawProcessor.imgdata.params.half_size = 0;
  } else {
    // Preview Mode: Use faster Linear demosaic + Half Size
    RawProcessor.imgdata.params.user_qual = 0; // Linear (Fastest)
    RawProcessor.imgdata.params.half_size = 1;
  }

  if (RawProcessor.unpack() != LIBRAW_SUCCESS)
    return E_FAIL;
  if (ctx.checkCancel && ctx.checkCancel())
    return E_ABORT;

  if (RawProcessor.dcraw_process() != LIBRAW_SUCCESS)
    return E_FAIL;
  if (ctx.checkCancel && ctx.checkCancel())
    return E_ABORT;

  libraw_processed_image_t *image = RawProcessor.dcraw_make_mem_image();
  if (!image)
    return E_FAIL;

  HRESULT hr = E_FAIL;

  if (image->type == LIBRAW_IMAGE_BITMAP && image->bits == 8 &&
      image->colors == 3) {
    int w = image->width;
    int h = image->height;
    int stride = CalculateSIMDAlignedStride(w, 4);
    size_t totalSize = (size_t)stride * h;

    uint8_t *pixels = ctx.allocator(totalSize);
    if (!pixels) {
      RawProcessor.dcraw_clear_mem(image);
      return E_OUTOFMEMORY;
    }

    // [v9.9] Convert RGB to BGRA with OpenMP parallelization
    uint8_t *src = (uint8_t *)image->data;
    uint8_t *dst = pixels;
    ImageLoaderSimd::ConvertRGBToBGRA(src, dst, w, h, stride);

    result.pixels = pixels;
    result.width = w;
    result.height = h;
    result.stride = stride;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    result.metadata.colorInfo.primaries = outPrimaries;
    result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
    result.metadata.LoaderName = L"LibRaw";
    result.metadata.IsRawFullDecode = true; // [Compare RAW] mark as full decode
    result.metadata.FormatDetails = L"RAW Developed";
    if (outPrimaries == QuickView::ColorPrimaries::AdobeRGB)
      result.metadata.FormatDetails += L" (AdobeRGB)";
    else if (outPrimaries == QuickView::ColorPrimaries::DisplayP3)
      result.metadata.FormatDetails += L" (Display-P3)";
    else if (outPrimaries == QuickView::ColorPrimaries::ProPhotoRGB)
      result.metadata.FormatDetails += L" (ProPhoto)";
    if (RawProcessor.imgdata.params.half_size)
      result.metadata.FormatDetails += L" (Half)";
    else
      result.metadata.FormatDetails += L" (Full)";

    result.metadata.Width = w;
    result.metadata.Height = h;

    hr = S_OK;
  }

  RawProcessor.dcraw_clear_mem(image);
  return hr;
}
} // namespace RawCodec

// NanoSVG namespace removed

static inline float SanitizeFloatChannelForHdr(const float *ptr,
                                                bool isAlpha) noexcept {
  uint32_t bits = 0;
  std::memcpy(&bits, ptr, sizeof(bits));
  const uint32_t absBits = bits & 0x7FFFFFFFu;
  if (isAlpha) {
    if (absBits > 0x7F800000u)
      return 1.0f;
    if (absBits == 0x7F800000u)
      return (bits & 0x80000000u) ? 0.0f : 1.0f;
    return std::clamp(*ptr, 0.0f, 1.0f);
  }
  if (absBits > 0x7F800000u)
    return 0.0f;
  if (absBits == 0x7F800000u)
    return (bits & 0x80000000u) ? -65504.0f : 65504.0f;
  return std::clamp(*ptr, -65504.0f, 65504.0f);
}

static QuickView::ColorPrimaries MapExrChromaticities(
    const TinyExrLoader::ExrChromaticities &chroma) {
  if (!chroma.valid)
    return QuickView::ColorPrimaries::SRGB;

  auto matches = [&](float rx, float ry, float gx, float gy, float bx,
                     float by) {
    constexpr float kTol = 0.015f;
    return std::abs(chroma.redX - rx) <= kTol &&
           std::abs(chroma.redY - ry) <= kTol &&
           std::abs(chroma.greenX - gx) <= kTol &&
           std::abs(chroma.greenY - gy) <= kTol &&
           std::abs(chroma.blueX - bx) <= kTol &&
           std::abs(chroma.blueY - by) <= kTol;
  };

  if (matches(0.708f, 0.292f, 0.170f, 0.797f, 0.131f, 0.046f))
    return QuickView::ColorPrimaries::Rec2020;
  if (matches(0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f))
    return QuickView::ColorPrimaries::DisplayP3;
  if (matches(0.7347f, 0.2653f, 0.0f, 1.0f, 0.0001f, -0.0770f))
    return QuickView::ColorPrimaries::ACES;
  if (matches(0.640f, 0.330f, 0.300f, 0.600f, 0.150f, 0.060f))
    return QuickView::ColorPrimaries::SRGB;
  return QuickView::ColorPrimaries::SRGB;
}

namespace TinyEXR {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result) {
  int w = 0, h = 0;
  std::vector<float> floatPixels;
  TinyExrLoader::ExrChromaticities exrChroma;

  if (!TinyExrLoader::LoadEXRFromMemory(data, size, &w, &h, floatPixels,
                                        &exrChroma)) {
    return E_FAIL;
  }

  if (w <= 0 || h <= 0 || floatPixels.empty())
    return E_FAIL;

  int outW = w;
  int outH = h;
  if (ctx.targetWidth > 0 || ctx.targetHeight > 0) {
    const double tw = (ctx.targetWidth > 0)
                          ? static_cast<double>(ctx.targetWidth)
                          : static_cast<double>(w);
    const double th = (ctx.targetHeight > 0)
                          ? static_cast<double>(ctx.targetHeight)
                          : static_cast<double>(h);
    double scale =
        (std::min)(tw / static_cast<double>(w), th / static_cast<double>(h));
    if (scale > 1.0)
      scale = 1.0;
    if (scale > 0.0 && scale < 1.0) {
      outW = (std::max)(1, static_cast<int>(w * scale + 0.5));
      outH = (std::max)(1, static_cast<int>(h * scale + 0.5));
    }
  }

  const int bytesPerPixel = 8;
  int stride = CalculateSIMDAlignedStride(outW, bytesPerPixel);
  size_t totalSize = (size_t)stride * outH;
  uint8_t *pixels = ctx.allocator(totalSize);
  if (!pixels)
    return E_OUTOFMEMORY;

  std::vector<int> srcXForOut(outW);
  for (int ox = 0; ox < outW; ++ox) {
    int sx = static_cast<int>((static_cast<int64_t>(ox) * w) / outW);
    if (sx >= w)
      sx = w - 1;
    srcXForOut[ox] = sx;
  }

  std::vector<int> srcYToOut(h, -1);
  for (int oy = 0; oy < outH; ++oy) {
    int sy = static_cast<int>((static_cast<int64_t>(oy) * h) / outH);
    if (sy >= h)
      sy = h - 1;
    srcYToOut[sy] = oy;
  }

#pragma omp parallel for schedule(dynamic, 16)
  for (int oy = 0; oy < outH; ++oy) {
    int sy = static_cast<int>((static_cast<int64_t>(oy) * h) / outH);
    if (sy >= h)
      sy = h - 1;

    uint16_t *rowDst =
        reinterpret_cast<uint16_t *>(pixels + (size_t)oy * stride);
    const float *rowSrc = floatPixels.data() + (size_t)sy * w * 4;

    for (int ox = 0; ox < outW; ++ox) {
      int sx = srcXForOut[ox];
      const float r = SanitizeFloatChannelForHdr(&rowSrc[sx * 4 + 0], false);
      const float g = SanitizeFloatChannelForHdr(&rowSrc[sx * 4 + 1], false);
      const float b = SanitizeFloatChannelForHdr(&rowSrc[sx * 4 + 2], false);
      const float a = SanitizeFloatChannelForHdr(&rowSrc[sx * 4 + 3], true);
      rowDst[ox * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(r);
      rowDst[ox * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(g);
      rowDst[ox * 4 + 2] = DirectX::PackedVector::XMConvertFloatToHalf(b);
      rowDst[ox * 4 + 3] = DirectX::PackedVector::XMConvertFloatToHalf(a);
    }
  }

  const QuickView::ColorPrimaries exrPrimaries =
      MapExrChromaticities(exrChroma);

  result.pixels = pixels;
  result.width = outW;
  result.height = outH;
  result.stride = stride;
  result.metadata.Width = w;
  result.metadata.Height = h;
  result.format = PixelFormat::R16G16B16A16_FLOAT;
  result.success = true;
  result.metadata.LoaderName = L"TinyEXR";
  result.metadata.FormatDetails = L"TinyEXR";
  result.metadata.Width = w;
  result.metadata.Height = h;
  result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
  result.metadata.colorInfo.transfer = QuickView::TransferFunction::Linear;
  result.metadata.colorInfo.primaries = exrPrimaries;
  result.metadata.colorInfo.nominalBitDepth = 16;
  result.metadata.hdrMetadata.isValid = true;
  result.metadata.hdrMetadata.isHdr = true;
  result.metadata.hdrMetadata.isSceneLinear = true;
  result.metadata.hdrMetadata.transfer = QuickView::TransferFunction::Linear;
  result.metadata.hdrMetadata.primaries = exrPrimaries;
  return S_OK;
}
} // namespace TinyEXR

namespace PsdComposite {
struct HeaderInfo {
  uint16_t version = 0; // 1=PSD, 2=PSB
  uint16_t channels = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint16_t depth = 0;       // 8/16/32 supported
  uint16_t colorMode = 0;   // 1=Gray, 3=RGB supported
  uint16_t compression = 0; // 0=Raw, 1=RLE
  size_t imageResOffset = 0;
  uint32_t imageResLen = 0;
  size_t imageDataOffset = 0;
};

static inline uint16_t ReadBE16(const uint8_t *p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

static inline uint32_t ReadBE32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

static inline uint64_t ReadBE64(const uint8_t *p) {
  return (static_cast<uint64_t>(p[0]) << 56) |
         (static_cast<uint64_t>(p[1]) << 48) |
         (static_cast<uint64_t>(p[2]) << 40) |
         (static_cast<uint64_t>(p[3]) << 32) |
         (static_cast<uint64_t>(p[4]) << 24) |
         (static_cast<uint64_t>(p[5]) << 16) |
         (static_cast<uint64_t>(p[6]) << 8) | static_cast<uint64_t>(p[7]);
}

static inline bool FitsRange(size_t offset, size_t need, size_t size) {
  return offset <= size && need <= (size - offset);
}

static bool ParseHeader(const uint8_t *data, size_t size, HeaderInfo &out) {
  if (!data || size < 26)
    return false;
  if (std::memcmp(data, "8BPS", 4) != 0)
    return false;

  out.version = ReadBE16(data + 4);
  if (out.version != 1 && out.version != 2)
    return false;

  out.channels = ReadBE16(data + 12);
  out.height = ReadBE32(data + 14);
  out.width = ReadBE32(data + 18);
  out.depth = ReadBE16(data + 22);
  out.colorMode = ReadBE16(data + 24);

  if (out.channels == 0 || out.width == 0 || out.height == 0)
    return false;

  size_t off = 26;

  if (!FitsRange(off, 4, size))
    return false;
  const uint32_t colorModeLen = ReadBE32(data + off);
  off += 4;
  if (!FitsRange(off, colorModeLen, size))
    return false;
  off += static_cast<size_t>(colorModeLen);

  if (!FitsRange(off, 4, size))
    return false;
  const uint32_t imageResLen = ReadBE32(data + off);
  off += 4;
  if (!FitsRange(off, imageResLen, size))
    return false;
  out.imageResOffset = off;
  out.imageResLen = imageResLen;
  off += static_cast<size_t>(imageResLen);

  uint64_t layerMaskLen = 0;
  if (out.version == 1) {
    if (!FitsRange(off, 4, size))
      return false;
    layerMaskLen = ReadBE32(data + off);
    off += 4;
  } else {
    if (!FitsRange(off, 8, size))
      return false;
    layerMaskLen = ReadBE64(data + off);
    off += 8;
  }

  if (layerMaskLen > static_cast<uint64_t>(size - off))
    return false;
  off += static_cast<size_t>(layerMaskLen);

  if (!FitsRange(off, 2, size))
    return false;
  out.compression = ReadBE16(data + off);
  out.imageDataOffset = off;
  return true;
}



static bool DecodePackBitsRow(const uint8_t *src, size_t srcSize, uint8_t *dst,
                              size_t dstSize) {
  size_t si = 0;
  size_t di = 0;

  while (si < srcSize && di < dstSize) {
    const int8_t n = static_cast<int8_t>(src[si++]);
    if (n >= 0) {
      const size_t count = static_cast<size_t>(n) + 1;
      if (count > srcSize - si || count > dstSize - di)
        return false;
      std::memcpy(dst + di, src + si, count);
      si += count;
      di += count;
    } else if (n >= -127) {
      if (si >= srcSize)
        return false;
      const uint8_t value = src[si++];
      const size_t count = static_cast<size_t>(1 - n);
      if (count > dstSize - di)
        return false;
      std::memset(dst + di, value, count);
      di += count;
    } else {
      // n == -128: no-op
    }
  }

  return di == dstSize;
}

static inline uint8_t Sample16To8Bit(const uint8_t *row, uint32_t srcX) {
  const size_t offset = static_cast<size_t>(srcX) * 2;
  uint32_t val = (static_cast<uint32_t>(row[offset]) << 8) | row[offset + 1];
  if (val > 32768) val = 32768;
  // Map [0, 32768] -> [0, 255] with rounding
  return static_cast<uint8_t>((val * 255 + 16384) / 32768);
}

static void WriteChannelToBgraRow(uint8_t *dstRow,
                                  const std::vector<uint32_t> &srcXForOut,
                                  const uint8_t *srcRow, uint16_t depth,
                                  uint16_t colorMode, uint16_t channelIndex) {
  const size_t outW = srcXForOut.size();
  if (colorMode == 3) {
    if (depth == 16) {
      if (channelIndex == 0) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 2] = Sample16To8Bit(srcRow, srcXForOut[ox]);
      } else if (channelIndex == 1) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 1] = Sample16To8Bit(srcRow, srcXForOut[ox]);
      } else if (channelIndex == 2) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 0] = Sample16To8Bit(srcRow, srcXForOut[ox]);
      } else if (channelIndex == 3) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 3] = Sample16To8Bit(srcRow, srcXForOut[ox]);
      }
    } else {
      if (channelIndex == 0) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 2] = srcRow[srcXForOut[ox]];
      } else if (channelIndex == 1) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 1] = srcRow[srcXForOut[ox]];
      } else if (channelIndex == 2) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 0] = srcRow[srcXForOut[ox]];
      } else if (channelIndex == 3) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 3] = srcRow[srcXForOut[ox]];
      }
    }
  } else if (colorMode == 1) {
    if (depth == 16) {
      if (channelIndex == 0) {
        for (size_t ox = 0; ox < outW; ++ox) {
          uint8_t v = Sample16To8Bit(srcRow, srcXForOut[ox]);
          dstRow[ox * 4 + 0] = v;
          dstRow[ox * 4 + 1] = v;
          dstRow[ox * 4 + 2] = v;
        }
      } else if (channelIndex == 1) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 3] = Sample16To8Bit(srcRow, srcXForOut[ox]);
      }
    } else {
      if (channelIndex == 0) {
        for (size_t ox = 0; ox < outW; ++ox) {
          uint8_t v = srcRow[srcXForOut[ox]];
          dstRow[ox * 4 + 0] = v;
          dstRow[ox * 4 + 1] = v;
          dstRow[ox * 4 + 2] = v;
        }
      } else if (channelIndex == 1) {
        for (size_t ox = 0; ox < outW; ++ox) dstRow[ox * 4 + 3] = srcRow[srcXForOut[ox]];
      }
    }
  }
}

template <typename Vec>
static bool ExtractPsdIccProfile(const uint8_t *data, size_t size,
                                 const HeaderInfo &header,
                                 Vec &outIcc) {
  outIcc.clear();
  if (!data || header.imageResLen == 0 ||
      !FitsRange(header.imageResOffset, header.imageResLen, size)) {
    return false;
  }

  size_t r = header.imageResOffset;
  const size_t end = header.imageResOffset + static_cast<size_t>(header.imageResLen);
  while (r + 12u <= end) {
    if (std::memcmp(data + r, "8BIM", 4) != 0)
      break;
    const uint16_t resId = ReadBE16(data + r + 4);
    const uint8_t nameLen = data[r + 6];
    const size_t paddedNameLen = 1u + static_cast<size_t>(nameLen);
    const size_t nameFieldBytes = (paddedNameLen + 1u) & ~size_t{1u};
    r += 6u;
    if (nameFieldBytes > end - r)
      break;
    r += nameFieldBytes;
    if (4u > end - r)
      break;
    const uint32_t dataLen = ReadBE32(data + r);
    r += 4u;
    if (static_cast<size_t>(dataLen) > end - r)
      break;
    if (resId == 0x040Fu && dataLen > 0) {
      outIcc.assign(data + r, data + r + dataLen);
      return true;
    }
    const size_t paddedDataLen =
        (static_cast<size_t>(dataLen) + 1u) & ~size_t{1u};
    if (paddedDataLen > end - r)
      break;
    r += paddedDataLen;
  }
  return false;
}

static void WriteChannelToFloatRow(float *dstRow,
                                   const std::vector<uint32_t> &srcXForOut,
                                   const uint8_t *srcRow, uint16_t colorMode,
                                   uint16_t channelIndex) {
  const size_t outW = srcXForOut.size();
  auto readSanitized = [&](uint32_t srcX, bool isAlpha) -> float {
    const uint32_t bits =
        ReadBE32(srcRow + static_cast<size_t>(srcX) * 4u);
    float val = 0.0f;
    std::memcpy(&val, &bits, sizeof(val));
    return SanitizeFloatChannelForHdr(&val, isAlpha);
  };

  if (colorMode == 3) {
    if (channelIndex < 3) {
      for (size_t ox = 0; ox < outW; ++ox) {
        dstRow[ox * 4u + channelIndex] = readSanitized(srcXForOut[ox], false);
      }
    } else if (channelIndex == 3) {
      for (size_t ox = 0; ox < outW; ++ox) {
        dstRow[ox * 4u + 3u] = readSanitized(srcXForOut[ox], true);
      }
    }
  } else if (colorMode == 1) {
    if (channelIndex == 0) {
      for (size_t ox = 0; ox < outW; ++ox) {
        const float v = readSanitized(srcXForOut[ox], false);
        dstRow[ox * 4u + 0u] = v;
        dstRow[ox * 4u + 1u] = v;
        dstRow[ox * 4u + 2u] = v;
      }
    } else if (channelIndex == 1) {
      for (size_t ox = 0; ox < outW; ++ox) {
        dstRow[ox * 4u + 3u] = readSanitized(srcXForOut[ox], true);
      }
    }
  }
}

static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result) {
  HeaderInfo header;
  if (!ParseHeader(data, size, header))
    return E_FAIL;

  const bool supportedColorMode =
      (header.colorMode == 3 || header.colorMode == 1);
  const bool supportedDepth =
      (header.depth == 8 || header.depth == 16 || header.depth == 32);
  const bool supportedCompression =
      (header.compression == 0 || header.compression == 1);
  if (!supportedColorMode || !supportedDepth || !supportedCompression)
    return E_NOTIMPL;

  if (header.width == 0 || header.height == 0 ||
      header.width > 300000u || header.height > 300000u)
    return E_FAIL;

  if (header.colorMode == 3 && header.channels < 3)
    return E_FAIL;
  if (header.colorMode == 1 && header.channels < 1)
    return E_FAIL;

  uint32_t outW = header.width;
  uint32_t outH = header.height;
  if (ctx.targetWidth > 0 || ctx.targetHeight > 0) {
    const double tw = (ctx.targetWidth > 0)
                          ? static_cast<double>(ctx.targetWidth)
                          : static_cast<double>(header.width);
    const double th = (ctx.targetHeight > 0)
                          ? static_cast<double>(ctx.targetHeight)
                          : static_cast<double>(header.height);
    double scale = (std::min)(tw / static_cast<double>(header.width),
                              th / static_cast<double>(header.height));
    if (scale > 1.0)
      scale = 1.0;
    if (scale > 0.0 && scale < 1.0) {
      outW = (std::max)(1u, static_cast<uint32_t>(header.width * scale + 0.5));
      outH = (std::max)(1u, static_cast<uint32_t>(header.height * scale + 0.5));
    }
  }

  const bool isFloat32 = (header.depth == 32);
  const int bpp = isFloat32 ? 16 : 4;
  const int stride = CalculateSIMDAlignedStride(static_cast<int>(outW), bpp);
  if (stride <= 0)
    return E_FAIL;

  const size_t totalSize =
      static_cast<size_t>(stride) * static_cast<size_t>(outH);
  uint8_t *pixels = ctx.allocator(totalSize);
  if (!pixels)
    return E_OUTOFMEMORY;

  struct PixelBufferGuard {
    uint8_t *ptr = nullptr;
    const DecodeContext &ctx;
    bool dismissed = false;
    ~PixelBufferGuard() {
      if (!dismissed && ptr && ctx.freeFunc) {
        ctx.freeFunc(ptr);
      }
    }
  } pixelGuard{pixels, ctx, false};

  std::memset(pixels, 0, totalSize);
  if (isFloat32) {
    for (uint32_t y = 0; y < outH; ++y) {
      float *row = reinterpret_cast<float *>(pixels + static_cast<size_t>(y) * stride);
      for (uint32_t x = 0; x < outW; ++x) {
        row[static_cast<size_t>(x) * 4u + 3u] = 1.0f;
      }
    }
  } else {
    for (uint32_t y = 0; y < outH; ++y) {
      uint8_t *row = pixels + static_cast<size_t>(y) * stride;
      for (uint32_t x = 0; x < outW; ++x) {
        row[static_cast<size_t>(x) * 4u + 3u] = 255;
      }
    }
  }

  std::vector<uint32_t> srcXForOut(outW);
  for (uint32_t ox = 0; ox < outW; ++ox) {
    uint32_t sx = static_cast<uint32_t>(
        (static_cast<uint64_t>(ox) * header.width) / outW);
    if (sx >= header.width)
      sx = header.width - 1;
    srcXForOut[ox] = sx;
  }

  std::vector<int32_t> srcYToOut(header.height, -1);
  for (uint32_t oy = 0; oy < outH; ++oy) {
    uint32_t sy = static_cast<uint32_t>(
        (static_cast<uint64_t>(oy) * header.height) / outH);
    if (sy >= header.height)
      sy = header.height - 1;
    srcYToOut[sy] = static_cast<int32_t>(oy);
  }

  const size_t bytesPerChannelSample =
      isFloat32 ? 4u : ((header.depth == 16) ? 2u : 1u);
  const size_t rowBytes =
      static_cast<size_t>(header.width) * bytesPerChannelSample;
  const size_t compressionOffset = header.imageDataOffset + 2;

  const auto isRelevantChannel = [&](uint16_t c) -> bool {
    if (header.colorMode == 3)
      return c < 4; // Always decode alpha to inspect its transparency details at runtime
    if (header.colorMode == 1)
      return c < 2;
    return false;
  };

  if (header.compression == 0) {
    if (!FitsRange(compressionOffset, 0, size))
      return E_FAIL;
    const uint8_t *ptr = data + compressionOffset;
    const uint8_t *end = data + size;

    for (uint16_t c = 0; c < header.channels; ++c) {
      for (uint32_t sy = 0; sy < header.height; ++sy) {
        if (ctx.checkCancel && (sy % 128 == 0) && ctx.checkCancel())
          return E_ABORT;
        if (ptr > end || rowBytes > static_cast<size_t>(end - ptr))
          return E_FAIL;

        const int32_t oy = srcYToOut[sy];
        if (oy >= 0 && isRelevantChannel(c)) {
          uint8_t *dstRow = pixels + static_cast<size_t>(oy) * stride;
          if (isFloat32) {
            WriteChannelToFloatRow(reinterpret_cast<float *>(dstRow),
                                   srcXForOut, ptr, header.colorMode, c);
          } else {
            WriteChannelToBgraRow(dstRow, srcXForOut, ptr, header.depth,
                                  header.colorMode, c);
          }
        }
        ptr += rowBytes;
      }
    }
  } else {
    const uint64_t numRows = static_cast<uint64_t>(header.channels) *
                             static_cast<uint64_t>(header.height);
    const size_t rleLenField = (header.version == 2) ? 4u : 2u;
    if (numRows > (std::numeric_limits<size_t>::max() / rleLenField))
      return E_FAIL;
    const size_t rleTableBytes = static_cast<size_t>(numRows) * rleLenField;
    if (!FitsRange(compressionOffset, rleTableBytes, size))
      return E_FAIL;

    const uint8_t *rleLenTable = data + compressionOffset;
    const uint8_t *compPtr = rleLenTable + rleTableBytes;
    const uint8_t *end = data + size;
    std::vector<uint8_t> decodedRow(rowBytes);

    for (uint16_t c = 0; c < header.channels; ++c) {
      for (uint32_t sy = 0; sy < header.height; ++sy) {
        if (ctx.checkCancel && (sy % 128 == 0) && ctx.checkCancel())
          return E_ABORT;

        const uint64_t idx = static_cast<uint64_t>(c) * header.height + sy;
        const uint8_t *lenPtr =
            rleLenTable + static_cast<size_t>(idx) * rleLenField;
        const uint32_t packedLen =
            (rleLenField == 2) ? ReadBE16(lenPtr) : ReadBE32(lenPtr);

        if (compPtr > end || static_cast<size_t>(packedLen) > static_cast<size_t>(end - compPtr))
          return E_FAIL;

        const int32_t oy = srcYToOut[sy];
        if (oy >= 0 && isRelevantChannel(c)) {
          if (!DecodePackBitsRow(compPtr, packedLen, decodedRow.data(),
                                 rowBytes))
            return E_FAIL;
          uint8_t *dstRow = pixels + static_cast<size_t>(oy) * stride;
          if (isFloat32) {
            WriteChannelToFloatRow(reinterpret_cast<float *>(dstRow),
                                   srcXForOut, decodedRow.data(),
                                   header.colorMode, c);
          } else {
            WriteChannelToBgraRow(dstRow, srcXForOut, decodedRow.data(),
                                  header.depth, header.colorMode, c);
          }
        }

        compPtr += packedLen;
      }
    }
  }

  // Evaluate true transparency using zero-alpha RGB check heuristic for 8/16->8-bit BGRA
  if (!isFloat32 && header.channels >= (header.colorMode == 3 ? 4u : 2u)) {
    size_t zeroAlphaCount = 0;
    size_t zeroAlphaButNotEmptyCount = 0;
    const bool isRgb = (header.colorMode == 3);

    for (uint32_t y = 0; y < outH; ++y) {
      uint8_t *row = pixels + static_cast<size_t>(y) * stride;
      for (uint32_t x = 0; x < outW; ++x) {
        uint8_t a = row[x * 4 + 3];
        if (a == 0) {
          zeroAlphaCount++;
          if (isRgb) {
            if (row[x * 4 + 2] != 255 || row[x * 4 + 1] != 255 ||
                row[x * 4 + 0] != 255) {
              zeroAlphaButNotEmptyCount++;
            }
          } else {
            if (row[x * 4 + 0] != 255) {
              zeroAlphaButNotEmptyCount++;
            }
          }
        }
      }
    }

    bool hasTransparency = false;
    if (zeroAlphaCount > 0) {
      const size_t maxLeak =
          (std::max)(static_cast<size_t>(50), zeroAlphaCount / 50);
      if (zeroAlphaButNotEmptyCount <= maxLeak) {
        hasTransparency = true;
      }
    }

    if (!hasTransparency) {
#pragma omp parallel for schedule(dynamic, 64)
      for (int y = 0; y < static_cast<int>(outH); ++y) {
        uint8_t *row = pixels + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < outW; ++x) {
          row[x * 4 + 3] = 255;
        }
      }
    } else {
      // In-place premultiply straight RGB by Alpha because Direct2D renders
      // BGRA8888 in D2D1_ALPHA_MODE_PREMULTIPLIED mode.
      ImageLoaderSimd::PremultiplyAlpha(pixels, outW, outH, stride);
    }
  } else if (isFloat32 && header.channels >= (header.colorMode == 3 ? 4u : 2u)) {
    // Evaluate true transparency for 32-bit float PSDs so opaque HDR images with
    // an extra selection/alpha channel (initialized to 0.0f) remain visible.
    size_t zeroAlphaCount = 0;
    size_t zeroAlphaButNotEmptyCount = 0;
    const bool isRgb = (header.colorMode == 3);

    for (uint32_t y = 0; y < outH; ++y) {
      const float *row = reinterpret_cast<const float *>(pixels + static_cast<size_t>(y) * stride);
      for (uint32_t x = 0; x < outW; ++x) {
        const float a = row[static_cast<size_t>(x) * 4u + 3u];
        if (a <= 1e-5f) {
          zeroAlphaCount++;
          const float r = row[static_cast<size_t>(x) * 4u + 0u];
          const float g = row[static_cast<size_t>(x) * 4u + 1u];
          const float b = row[static_cast<size_t>(x) * 4u + 2u];
          if (isRgb) {
            const bool isBlack = (std::fabs(r) <= 1e-5f && std::fabs(g) <= 1e-5f && std::fabs(b) <= 1e-5f);
            const bool isWhite = (std::fabs(r - 1.0f) <= 1e-5f && std::fabs(g - 1.0f) <= 1e-5f && std::fabs(b - 1.0f) <= 1e-5f);
            if (!isBlack && !isWhite) {
              zeroAlphaButNotEmptyCount++;
            }
          } else {
            const bool isBlack = (std::fabs(r) <= 1e-5f);
            const bool isWhite = (std::fabs(r - 1.0f) <= 1e-5f);
            if (!isBlack && !isWhite) {
              zeroAlphaButNotEmptyCount++;
            }
          }
        }
      }
    }

    bool hasTransparency = false;
    if (zeroAlphaCount > 0) {
      const size_t maxLeak =
          (std::max)(static_cast<size_t>(50), zeroAlphaCount / 50);
      if (zeroAlphaButNotEmptyCount <= maxLeak) {
        hasTransparency = true;
      }
    }

    if (!hasTransparency) {
#pragma omp parallel for schedule(dynamic, 64)
      for (int y = 0; y < static_cast<int>(outH); ++y) {
        float *row = reinterpret_cast<float *>(pixels + static_cast<size_t>(y) * stride);
        for (uint32_t x = 0; x < outW; ++x) {
          row[static_cast<size_t>(x) * 4u + 3u] = 1.0f;
        }
      }
    }
  }

  pixelGuard.dismissed = true;
  result.pixels = pixels;
  result.width = static_cast<int>(outW);
  result.height = static_cast<int>(outH);
  result.stride = stride;
  result.format =
      isFloat32 ? PixelFormat::R32G32B32A32_FLOAT : PixelFormat::BGRA8888;
  result.success = true;
  result.metadata.Format = (header.version == 2) ? L"PSB" : L"PSD";
  result.metadata.LoaderName =
      (header.version == 2) ? L"PSB Composite" : L"PSD Composite";
  result.metadata.Width = header.width;
  result.metadata.Height = header.height;

  std::wstring details =
      (header.version == 2) ? L"PSB v2 Composite" : L"PSD Composite";
  details += (header.compression == 0) ? L" Raw" : L" RLE";
  if (header.depth == 16)
    details += L" 16bpc";
  else if (header.depth == 32)
    details += L" 32bpc";
  if (outW != header.width || outH != header.height)
    details += L" [Scaled]";
  result.metadata.FormatDetails = details;
  result.metadata.colorInfo.nominalBitDepth = static_cast<uint8_t>(
      (std::min)(header.depth, static_cast<uint16_t>(255)));

  if (ExtractPsdIccProfile(data, size, header, result.metadata.iccProfileData) &&
      !result.metadata.iccProfileData.empty()) {
    result.metadata.HasEmbeddedColorProfile = true;
    result.metadata.colorInfo.hasEmbeddedIcc = true;
    std::wstring parsedName;
    ApplyJpegIccColorMetadata(result.metadata.iccProfileData.data(),
                              result.metadata.iccProfileData.size(),
                              result.metadata.colorInfo,
                              result.metadata.hdrMetadata, &parsedName);
    if (!parsedName.empty()) {
      result.metadata.ColorSpace = parsedName;
    }
  } else {
    result.metadata.HasEmbeddedColorProfile = false;
  }

  if (isFloat32) {
    result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
    result.metadata.colorInfo.transfer = QuickView::TransferFunction::Linear;
    if (result.metadata.colorInfo.primaries == QuickView::ColorPrimaries::Unknown) {
      result.metadata.colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
    }
    result.metadata.hdrMetadata.isValid = true;
    result.metadata.hdrMetadata.isHdr = true;
    result.metadata.hdrMetadata.isSceneLinear = true;
    result.metadata.hdrMetadata.transfer = QuickView::TransferFunction::Linear;
    result.metadata.hdrMetadata.primaries = result.metadata.colorInfo.primaries;
  } else {
    if (result.metadata.colorInfo.dataSpace !=
        QuickView::PixelDataSpace::EncodedHdr) {
      result.metadata.colorInfo.dataSpace =
          QuickView::PixelDataSpace::EncodedSdr;
    }
    if (result.metadata.colorInfo.transfer ==
        QuickView::TransferFunction::Unknown) {
      result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
    }
    result.metadata.hdrMetadata.isHdr =
        (result.metadata.colorInfo.dataSpace ==
         QuickView::PixelDataSpace::EncodedHdr);
    result.metadata.hdrMetadata.isSceneLinear = false;
    result.metadata.hdrMetadata.transfer = result.metadata.colorInfo.transfer;
    result.metadata.hdrMetadata.primaries = result.metadata.colorInfo.primaries;
  }
  return S_OK;
}
} // namespace PsdComposite

namespace Stb {
static HRESULT Load(const uint8_t *data, size_t size, const DecodeContext &ctx,
                    DecodeResult &result) {
  int w = 0, h = 0, c = 0;
  std::pmr::vector<uint8_t> out(std::pmr::get_default_resource());
  // STB uses malloc, we use pmr wrapper
  if (StbLoader::LoadImageFromMemory(data, size, &w, &h, &c, out, false)) {
    // Check if RGB or RGBA? StbLoader wrapper usually forces RGBA (4 channels)
    // if possible or returns raw? Verify StbLoader implementation? It says
    // "LoadImage" - usually wrapping stbi_load_from_memory forcing 4
    // components? Assuming RGBA output from StbLoader wrapper.

    int stride = CalculateSIMDAlignedStride(w, 4);
    size_t totalSize = (size_t)stride * h;
    uint8_t *pixels = ctx.allocator(totalSize);
    if (!pixels)
      return E_OUTOFMEMORY;

    // [v9.9] Copy and Convert RGBA to BGRA with OpenMP parallelization
    uint8_t *src = out.data();

#pragma omp parallel for schedule(dynamic, 32)
    for (int y = 0; y < h; y++) {
      uint32_t *rowDst = (uint32_t *)(pixels + (size_t)y * stride);
      uint8_t *rowSrc = src + (size_t)y * w * 4; // Assuming 4 channels packed

      for (int x = 0; x < w; x++) {
        uint8_t r = rowSrc[x * 4 + 0]; // R
        uint8_t g = rowSrc[x * 4 + 1]; // G
        uint8_t b = rowSrc[x * 4 + 2]; // B
        uint8_t a = rowSrc[x * 4 + 3]; // A

        // BGRA Output
        rowDst[x] =
            ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
      }
    }

    // In-place premultiply straight BGRA by Alpha for Direct2D
    if (c == 4) {
      ImageLoaderSimd::PremultiplyAlpha(pixels, w, h, stride);
    }

    result.pixels = pixels;
    result.width = w;
    result.height = h;
    result.stride = stride;
    result.format = PixelFormat::BGRA8888;
    result.success = true;
    result.metadata.LoaderName = L"StbImage";
    result.metadata.FormatDetails = L"StbImage";
    result.metadata.Width = w;
    result.metadata.Height = h;
    return S_OK;
  }
  return E_FAIL;
}

static HRESULT LoadHdr(const uint8_t *data, size_t size,
                       const DecodeContext &ctx, DecodeResult &result) {
  int w = 0, h = 0, c = 0;
  std::pmr::vector<uint8_t> out(std::pmr::get_default_resource());
  if (!StbLoader::LoadImageFromMemory(data, size, &w, &h, &c, out, true)) {
    return E_FAIL;
  }

  const int bytesPerPixel = 16;
  const int stride = CalculateSIMDAlignedStride(w, bytesPerPixel);
  const size_t totalSize = static_cast<size_t>(stride) * h;
  uint8_t *pixels = ctx.allocator(totalSize);
  if (!pixels)
    return E_OUTOFMEMORY;

  for (int y = 0; y < h; ++y) {
    float *dstRow =
        reinterpret_cast<float *>(pixels + static_cast<size_t>(y) * stride);
    const float *srcRow = reinterpret_cast<const float *>(
        out.data() + static_cast<size_t>(y) * w * bytesPerPixel);
    memcpy(dstRow, srcRow, static_cast<size_t>(w) * bytesPerPixel);
  }

  result.pixels = pixels;
  result.width = w;
  result.height = h;
  result.stride = stride;
  result.format = PixelFormat::R32G32B32A32_FLOAT;
  result.success = true;
  result.metadata.LoaderName = L"StbImage (HDR)";
  result.metadata.FormatDetails = L"Radiance HDR Float";
  result.metadata.Width = w;
  result.metadata.Height = h;
  result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
  result.metadata.colorInfo.transfer = QuickView::TransferFunction::Linear;
  result.metadata.colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
  result.metadata.colorInfo.nominalBitDepth = 32;
  result.metadata.hdrMetadata.isValid = true;
  result.metadata.hdrMetadata.isHdr = true;
  result.metadata.hdrMetadata.isSceneLinear = true;
  result.metadata.hdrMetadata.transfer = QuickView::TransferFunction::Linear;
  return S_OK;
}
} // namespace Stb

} // namespace Codec

namespace Codec {
namespace WIC_HEIC {
static HRESULT Load(LPCWSTR filePath, const DecodeContext &ctx,
                    DecodeResult &result, IWICImagingFactory *factory,
                    std::shared_ptr<QuickView::MappedFile> fileMap) {
  if (!filePath || !factory)
    return E_INVALIDARG;

  if (fileMap && fileMap->IsValid()) {
    ProbeHdrMetadataNative(fileMap->data(), fileMap->size(),
                           &result.metadata.hdrMetadata, &result.metadata);
  } else {
    // Fallback (should not happen in Unified path)
    QuickView::MappedFile mapping(filePath);
    if (mapping.IsValid())
      ProbeHdrMetadataNative(mapping.data(), mapping.size(),
                             &result.metadata.hdrMetadata, &result.metadata);
  }

  ComPtr<IWICBitmapDecoder> decoder;
  HRESULT hr = E_FAIL;
  ComPtr<IWICStream> stream;
  if (fileMap && fileMap->IsValid() && fileMap->size() <= 0xFFFFFFFF) {
    if (SUCCEEDED(factory->CreateStream(&stream))) {
      if (SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(fileMap->data()), static_cast<DWORD>(fileMap->size())))) {
        hr = factory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
      }
    }
  }

  if (FAILED(hr)) {
    hr = factory->CreateDecoderFromFilename(filePath, nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand,
                                            &decoder);
  }
  if (FAILED(hr))
    return hr;

  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(decoder->GetFrame(0, &frame)))
    return E_FAIL;

  WICPixelFormatGUID srcFormat;
  frame->GetPixelFormat(&srcFormat);

  ProbeNativeWicFrameInfo(frame.Get(), factory, &result.metadata);
  PopulateHdrInfoFromWicPixelFormat(srcFormat, &result.metadata);

  const bool isNativeFloatScRgb =
      IsWicFloatOrHalfFormat(srcFormat) || IsWicFixedPointOrXrFormat(srcFormat);
  const bool isIntegerHighBitDepth =
      (srcFormat == GUID_WICPixelFormat64bppRGBA ||
       srcFormat == GUID_WICPixelFormat64bppPRGBA ||
       srcFormat == GUID_WICPixelFormat64bppRGB ||
       srcFormat == GUID_WICPixelFormat48bppRGB ||
       srcFormat == GUID_WICPixelFormat32bppRGBA1010102);
  const bool isHdrPqOrHlgTransfer =
      (result.metadata.hdrMetadata.transfer == QuickView::TransferFunction::PQ ||
       result.metadata.hdrMetadata.transfer == QuickView::TransferFunction::HLG ||
       result.metadata.colorInfo.transfer == QuickView::TransferFunction::PQ ||
       result.metadata.colorInfo.transfer == QuickView::TransferFunction::HLG);
  const bool preferSdrTarget = PrefersSdrTarget(ctx);
  const bool hasGainMap = result.metadata.hdrMetadata.hasGainMap;

  // Get original dimensions (always preserved in metadata)
  UINT origW, origH;
  frame->GetSize(&origW, &origH);
  result.metadata.Width = origW;
  result.metadata.Height = origH;

  // [Perf] IWICBitmapSourceTransform: HEVC decoder supports native 1/2, 1/4,
  // 1/8 IDCT scaling. This reduces 12.2MP (195MB@128bppFloat) to screen-fit
  // (~33MB) at the codec level.
  UINT decodeW = origW, decodeH = origH;
  bool usedNativeScale = false;
  ComPtr<IWICBitmapSource> decodeSource;

  if (ctx.targetWidth > 0 && ctx.targetHeight > 0 &&
      (origW > (UINT)ctx.targetWidth || origH > (UINT)ctx.targetHeight)) {
    // Calculate proportional target size
    float scaleW = (float)ctx.targetWidth / origW;
    float scaleH = (float)ctx.targetHeight / origH;
    float scale = (std::min)(scaleW, scaleH);
    UINT wantW = (std::max)(1U, (UINT)(origW * scale + 0.5f));
    UINT wantH = (std::max)(1U, (UINT)(origH * scale + 0.5f));

    // Try IWICBitmapSourceTransform for codec-level downscale
    ComPtr<IWICBitmapSourceTransform> pTransform;
    if (SUCCEEDED(frame.As(&pTransform))) {
      UINT closestW = wantW, closestH = wantH;
      if (SUCCEEDED(pTransform->GetClosestSize(&closestW, &closestH))) {
        // Only use native scale if it actually reduces size
        if (closestW < origW || closestH < origH) {
          WICPixelFormatGUID nativeFmt = srcFormat;
          pTransform->GetClosestPixelFormat(&nativeFmt);

          ComPtr<IWICBitmap> tempBitmap;
          if (SUCCEEDED(factory->CreateBitmap(closestW, closestH, nativeFmt,
                                              WICBitmapCacheOnDemand,
                                              &tempBitmap))) {
            WICRect rect = {0, 0, (INT)closestW, (INT)closestH};
            ComPtr<IWICBitmapLock> lock;
            if (SUCCEEDED(tempBitmap->Lock(&rect, WICBitmapLockWrite, &lock))) {
              UINT lockStride = 0;
              UINT cbBuf = 0;
              BYTE *pv = nullptr;
              if (SUCCEEDED(lock->GetStride(&lockStride)) &&
                  SUCCEEDED(lock->GetDataPointer(&cbBuf, &pv))) {
                if (SUCCEEDED(pTransform->CopyPixels(
                        nullptr, closestW, closestH, &nativeFmt,
                        WICBitmapTransformRotate0, lockStride, cbBuf, pv))) {
                  lock.Reset(); // Release lock before using bitmap
                  decodeSource = tempBitmap;
                  decodeW = closestW;
                  decodeH = closestH;
                  usedNativeScale = true;
                }
              }
            }
          }
        }
      }
    }
  }

  if (!decodeSource && ctx.targetWidth > 0 && ctx.targetHeight > 0 &&
      (origW > static_cast<UINT>(ctx.targetWidth) || origH > static_cast<UINT>(ctx.targetHeight)) &&
      !isIntegerHighBitDepth && !isNativeFloatScRgb) {
    const float scale = (std::min)(static_cast<float>(ctx.targetWidth) / origW,
                                   static_cast<float>(ctx.targetHeight) / origH);
    const UINT sw = (std::max)(1u, static_cast<UINT>(origW * scale));
    const UINT sh = (std::max)(1u, static_cast<UINT>(origH * scale));
    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
        SUCCEEDED(scaler->Initialize(frame.Get(), sw, sh, WICBitmapInterpolationModeFant))) {
      decodeSource = scaler;
      decodeW = sw;
      decodeH = sh;
    }
  }

  // If native scale was not used, fall back to full-size frame
  if (!decodeSource) {
    decodeSource = frame;
    decodeW = origW;
    decodeH = origH;
  }

  // Format conversion (HDR-aware 4-case routing)
  ComPtr<IWICFormatConverter> converter;
  if (FAILED(factory->CreateFormatConverter(&converter)))
    return E_FAIL;

  WICPixelFormatGUID targetFmt = GUID_WICPixelFormat32bppPBGRA;
  PixelFormat outFormat = PixelFormat::BGRA8888;
  int bpp = 4;

  if (isNativeFloatScRgb && !preferSdrTarget) {
    targetFmt = GUID_WICPixelFormat64bppRGBAHalf;
    outFormat = PixelFormat::R16G16B16A16_FLOAT;
    bpp = 8;
  } else if (!isNativeFloatScRgb && !hasGainMap && isHdrPqOrHlgTransfer) {
    if (isIntegerHighBitDepth) {
      targetFmt = GUID_WICPixelFormat64bppRGBA;
      outFormat = PixelFormat::R16G16B16A16_UNORM;
      bpp = 8;
    }
  } else if (!isNativeFloatScRgb && !hasGainMap && isIntegerHighBitDepth &&
             !preferSdrTarget) {
    targetFmt = GUID_WICPixelFormat64bppRGBA;
    outFormat = PixelFormat::R16G16B16A16_UNORM;
    bpp = 8;
  }

  result.format = outFormat;

  if (FAILED(converter->Initialize(decodeSource.Get(), targetFmt,
                                   WICBitmapDitherTypeNone, nullptr, 0.f,
                                   WICBitmapPaletteTypeMedianCut)))
    return E_FAIL;

  int stride = CalculateSIMDAlignedStride(decodeW, bpp);
  size_t bufSize = (size_t)stride * decodeH;
  uint8_t *pixels = ctx.allocator(bufSize);
  if (!pixels)
    return E_OUTOFMEMORY;

  if (FAILED(converter->CopyPixels(nullptr, stride, (UINT)bufSize, pixels))) {
    if (ctx.freeFunc.pfn) {
      ctx.freeFunc(pixels);
    }
    return E_FAIL;
  }

  result.pixels = pixels;
  result.width = decodeW;
  result.height = decodeH;
  result.stride = stride;
  result.success = true;
  result.metadata.LoaderName = usedNativeScale
                                   ? L"WIC HEIF (Native Transform)"
                                   : L"WIC HEIF (Native Accelerated)";

  const QuickView::ColorPrimaries resolvedPrimaries =
      (result.metadata.colorInfo.primaries != QuickView::ColorPrimaries::Unknown)
          ? result.metadata.colorInfo.primaries
          : result.metadata.hdrMetadata.primaries;

  if (isNativeFloatScRgb && !preferSdrTarget) {
    result.metadata.colorInfo.dataSpace =
        QuickView::PixelDataSpace::SceneLinearScRgb;
    result.metadata.colorInfo.transfer = QuickView::TransferFunction::Linear;
    result.metadata.colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
    result.metadata.colorInfo.nominalBitDepth =
        (srcFormat == GUID_WICPixelFormat64bppRGBAHalf ||
         srcFormat == GUID_WICPixelFormat64bppRGBA)
            ? 16
            : 32;
    result.metadata.hdrMetadata.isValid = true;
    result.metadata.hdrMetadata.isHdr = true;
    result.metadata.hdrMetadata.isSceneLinear = true;
    result.metadata.hdrMetadata.transfer = QuickView::TransferFunction::Linear;
    result.metadata.hdrMetadata.primaries = QuickView::ColorPrimaries::SRGB;
    result.metadata.FormatDetails = L"High Precision HEIF / Linear scRGB";
  } else if (!isNativeFloatScRgb && !hasGainMap && isHdrPqOrHlgTransfer) {
    const QuickView::TransferFunction hdrTransfer =
        (result.metadata.hdrMetadata.transfer == QuickView::TransferFunction::PQ ||
         result.metadata.hdrMetadata.transfer == QuickView::TransferFunction::HLG)
            ? result.metadata.hdrMetadata.transfer
            : result.metadata.colorInfo.transfer;
    result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedHdr;
    result.metadata.colorInfo.transfer = hdrTransfer;
    result.metadata.colorInfo.primaries = resolvedPrimaries;
    result.metadata.colorInfo.nominalBitDepth =
        (outFormat == PixelFormat::R16G16B16A16_UNORM) ? 16 : 8;
    result.metadata.hdrMetadata.isValid = true;
    result.metadata.hdrMetadata.isHdr = true;
    result.metadata.hdrMetadata.isSceneLinear = false;
    result.metadata.hdrMetadata.transfer = hdrTransfer;
    result.metadata.hdrMetadata.primaries = resolvedPrimaries;

    result.metadata.FormatDetails = L"HDR HEIF (Encoded)";
    if (hdrTransfer == QuickView::TransferFunction::PQ)
      result.metadata.FormatDetails += L" / Source PQ";
    else if (hdrTransfer == QuickView::TransferFunction::HLG)
      result.metadata.FormatDetails += L" / Source HLG";
  } else if (hasGainMap && !isNativeFloatScRgb) {
    const QuickView::ColorPrimaries basePrimaries =
        (resolvedPrimaries != QuickView::ColorPrimaries::Unknown)
            ? resolvedPrimaries
            : GuessPrimariesFromMetadataColorSpace(result.metadata);
    result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
    result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
    result.metadata.colorInfo.primaries = basePrimaries;
    result.metadata.colorInfo.nominalBitDepth = 8;
    result.metadata.hdrMetadata.isValid = true;
    result.metadata.hdrMetadata.isHdr = false;
    result.metadata.hdrMetadata.isSceneLinear = false;
    result.metadata.hdrMetadata.transfer = QuickView::TransferFunction::SRGB;
    result.metadata.hdrMetadata.primaries = basePrimaries;
    result.metadata.FormatDetails = L"HEIF [GainMap]";
  } else {
    const QuickView::TransferFunction sdrTransfer =
        (result.metadata.colorInfo.transfer != QuickView::TransferFunction::Unknown &&
         result.metadata.colorInfo.transfer != QuickView::TransferFunction::Linear)
            ? result.metadata.colorInfo.transfer
            : QuickView::TransferFunction::SRGB;
    result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
    result.metadata.colorInfo.transfer = sdrTransfer;
    result.metadata.colorInfo.primaries = resolvedPrimaries;
    result.metadata.colorInfo.nominalBitDepth =
        (outFormat == PixelFormat::R16G16B16A16_UNORM) ? 16 : 8;
    result.metadata.hdrMetadata.isHdr = false;
    result.metadata.hdrMetadata.isSceneLinear = false;
    result.metadata.hdrMetadata.transfer = sdrTransfer;
    result.metadata.hdrMetadata.primaries = resolvedPrimaries;
    result.metadata.FormatDetails =
        (outFormat == PixelFormat::R16G16B16A16_UNORM) ? L"High-Bit SDR HEIF"
                                                       : L"HEIF";
    if (isNativeFloatScRgb &&
        result.metadata.FormatDetails.find(L"SDR Target") == std::wstring::npos) {
      result.metadata.FormatDetails += L" / SDR Target";
    }
  }

  if (result.metadata.hdrMetadata.primaries == QuickView::ColorPrimaries::Rec2020) {
    result.metadata.FormatDetails += L" / Source P2020";
  } else if (result.metadata.hdrMetadata.primaries == QuickView::ColorPrimaries::DisplayP3) {
    result.metadata.FormatDetails += L" / Source P3";
  }
  return S_OK;
}
} // namespace WIC_HEIC
} // namespace Codec
} // namespace QuickView

using namespace QuickView::Codec;

// ============================================================================
// [v4.2] Unified Image Dispatcher
// ============================================================================
#ifndef STATUS_IN_PAGE_ERROR
#define STATUS_IN_PAGE_ERROR ((DWORD)0xC0000006L)
#endif

HRESULT CImageLoader::LoadImageUnified(LPCWSTR filePath,
                                       const DecodeContext &ctx,
                                       DecodeResult &result) {
  __try {
    return LoadImageUnifiedInternal(filePath, ctx, result);
  }
  __except (GetExceptionCode() == STATUS_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    // [Stability Fix] Capture STATUS_IN_PAGE_ERROR (0xc0000006) safely.
    return HRESULT_FROM_WIN32(ERROR_SWAPERROR);
  }
}

namespace {

bool IsNativeHdrContainerFormat(std::wstring_view fmt) noexcept {
  return fmt == L"HEIC" || fmt == L"HEIF" || fmt == L"HIF" ||
         fmt == L"AVIF" || fmt == L"JPEG" || fmt == L"JPG" ||
         fmt == L"JXL"  || fmt == L"PNG";
}

bool FillDecodeResultFromPluginDecoder(
    LPCWSTR actualFilePath,
    QuickView::PluginDecoderResult& dec,
    const QuickView::Codec::DecodeContext& effCtx,
    QuickView::Codec::DecodeResult& result
) {
  if (!dec.pixels || dec.width == 0 || dec.height == 0 || dec.stride == 0) return false;
  const size_t totalBytes = static_cast<size_t>(dec.stride) * dec.height;
  uint8_t* dst = nullptr;
  // Explicit zero-copy opt-in: detach host-allocated 64B-aligned pixels only when caller
  // explicitly accepts _aligned_free ownership (or supplies no custom allocator).
  if (effCtx.allowAlignedHeapDetach || !effCtx.allocator) {
    dst = dec.DetachPixels();
  } else {
    dst = effCtx.allocator(totalBytes);
    if (!dst) return false;
    std::memcpy(dst, dec.pixels, totalBytes);
  }
  result.pixels = dst;
  result.width = static_cast<int>(dec.width);
  result.height = static_cast<int>(dec.height);
  result.stride = static_cast<int>(dec.stride);
  switch (dec.format) {
    case QVX_PIXFMT_BGRX8888:
      result.format = QuickView::PixelFormat::BGRX8888;
      break;
    case QVX_PIXFMT_RGBA16U:
      result.format = QuickView::PixelFormat::R16G16B16A16_UNORM;
      break;
    case QVX_PIXFMT_RGBA16F:
      result.format = QuickView::PixelFormat::R16G16B16A16_FLOAT;
      break;
    case QVX_PIXFMT_RGBA32F:
      result.format = QuickView::PixelFormat::R32G32B32A32_FLOAT;
      break;
    default:
      result.format = QuickView::PixelFormat::BGRA8888;
      break;
  }
  result.success = true;
  result.metadata.hasAlpha = dec.hasAlpha;

  const bool isVectorRoi = (dec.decoderCaps & QVX_DECODER_CAP_VECTOR_ROI) != 0;
  // Preserve native raster source dimensions from explicit v3.1 source_width/source_height fields
  // without overloading logical page_width_dip.
  if (!isVectorRoi && dec.sourceWidth > 0 && dec.sourceHeight > 0) {
    result.metadata.Width = dec.sourceWidth;
    result.metadata.Height = dec.sourceHeight;
  } else {
    result.metadata.Width = dec.width;
    result.metadata.Height = dec.height;
  }
  result.metadata.PageCount = dec.pageCount > 0 ? dec.pageCount : 1u;
  result.metadata.CurrentPage = dec.pageIndex;
  // SupportsVectorRoi is strictly for vector documents (PDF/EPUB); raster huge images use Titan TileManager.
  result.metadata.SupportsVectorRoi = isVectorRoi;
  result.metadata.DecoderPluginId = dec.pluginId;
  if (!dec.formatName.empty()) {
    result.metadata.Format = QuickView::Utf8ToWide(dec.formatName);
  }
  if (!dec.formatDetails.empty()) {
    result.metadata.FormatDetails = QuickView::Utf8ToWide(dec.formatDetails);
  }
  result.metadata.LoaderName = dec.loaderName.empty()
      ? L"QVX Decoder"
      : QuickView::Utf8ToWide(dec.loaderName);

  const bool hasGainMapPixels =
      (dec.gainmapPixels && dec.gainmapWidth > 0 && dec.gainmapHeight > 0 &&
       dec.gainmapStride >= dec.gainmapWidth);

  // On-demand native container HDR/GainMap metadata probe (reuses host's proven parser
  // only when needed, avoiding redundant full-file mmap for unrelated raster plugins).
  const bool needNativeHdrProbe =
      !isVectorRoi &&
      ((hasGainMapPixels && dec.gainmapHeadroom <= 0.0f) ||
       (IsNativeHdrContainerFormat(result.metadata.Format) &&
        (dec.colorPrimaries == QVX_PRIMARIES_UNKNOWN ||
         dec.transferFn == QVX_TRANSFER_UNKNOWN ||
         dec.transferFn == QVX_TRANSFER_PQ ||
         dec.transferFn == QVX_TRANSFER_HLG)));
  if (needNativeHdrProbe) {
    if (effCtx.sourceMmf && effCtx.sourceMmf->IsValid()) {
      ProbeHdrMetadataNative(effCtx.sourceMmf->data(), effCtx.sourceMmf->size(),
                             &result.metadata.hdrMetadata, &result.metadata);
    } else if (actualFilePath && actualFilePath[0] != L'\0') {
      QuickView::MappedFile mapping(actualFilePath);
      if (mapping.IsValid()) {
        ProbeHdrMetadataNative(mapping.data(), mapping.size(),
                               &result.metadata.hdrMetadata, &result.metadata);
      }
    }
  }

  // Map color primaries / transfer characteristics (matching WIC_HEIC::Load 4-case HDR routing)
  auto& ci = result.metadata.colorInfo;
  auto& hm = result.metadata.hdrMetadata;
  if (dec.colorPrimaries != QVX_PRIMARIES_UNKNOWN) {
    switch (dec.colorPrimaries) {
      case QVX_PRIMARIES_DISPLAY_P3: ci.primaries = QuickView::ColorPrimaries::DisplayP3; break;
      case QVX_PRIMARIES_REC2020:    ci.primaries = QuickView::ColorPrimaries::Rec2020; break;
      case QVX_PRIMARIES_ADOBE_RGB:  ci.primaries = QuickView::ColorPrimaries::AdobeRGB; break;
      default:                       ci.primaries = QuickView::ColorPrimaries::SRGB; break;
    }
  } else if (ci.primaries == QuickView::ColorPrimaries::Unknown) {
    ci.primaries = (hm.primaries != QuickView::ColorPrimaries::Unknown)
        ? hm.primaries : QuickView::ColorPrimaries::SRGB;
  }

  if (result.format == QuickView::PixelFormat::R16G16B16A16_FLOAT &&
      dec.transferFn == QVX_TRANSFER_LINEAR) {
    ci.transfer = QuickView::TransferFunction::Linear;
    ci.dataSpace = QuickView::PixelDataSpace::SceneLinearScRgb;
    ci.nominalBitDepth = 16;
    hm.isValid = true;
    hm.isHdr = true;
    hm.isSceneLinear = true;
    hm.transfer = QuickView::TransferFunction::Linear;
    hm.primaries = ci.primaries;
  } else if (!hasGainMapPixels &&
             (dec.transferFn == QVX_TRANSFER_PQ || dec.transferFn == QVX_TRANSFER_HLG)) {
    const auto hdrTransfer = (dec.transferFn == QVX_TRANSFER_PQ)
        ? QuickView::TransferFunction::PQ : QuickView::TransferFunction::HLG;
    ci.transfer = hdrTransfer;
    ci.dataSpace = QuickView::PixelDataSpace::EncodedHdr;
    ci.nominalBitDepth = (result.format == QuickView::PixelFormat::R16G16B16A16_UNORM)
        ? 16u : (dec.nominalBitDepth > 0 ? dec.nominalBitDepth : 8u);
    hm.isValid = true;
    hm.isHdr = true;
    hm.isSceneLinear = false;
    hm.transfer = hdrTransfer;
    hm.primaries = ci.primaries;
  } else {
    ci.transfer = QuickView::TransferFunction::SRGB;
    ci.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
    ci.nominalBitDepth = (result.format == QuickView::PixelFormat::R16G16B16A16_UNORM)
        ? 16u : (dec.nominalBitDepth > 0 ? dec.nominalBitDepth : 8u);
    hm.isHdr = false;
    hm.isSceneLinear = false;
    hm.transfer = QuickView::TransferFunction::SRGB;
    hm.primaries = ci.primaries;
  }

  if (dec.iccData && dec.iccSize > 0) {
    result.metadata.iccProfileData.assign(dec.iccData, dec.iccData + dec.iccSize);
    result.metadata.HasEmbeddedColorProfile = true;
    ci.hasEmbeddedIcc = true;
  }

  // Zero-copy bridge for optional HDR Gain Map auxiliary layer (e.g. Apple/ISO HDR HEIC)
  if (hasGainMapPixels) {
    hm.isValid = true;
    hm.hasGainMap = true;
    if (hm.gainMapAlternateHeadroom <= 0.0f) {
      hm.gainMapAlternateHeadroom = (dec.gainmapHeadroom > 0.0f) ? dec.gainmapHeadroom : 1.5f;
    }
    if (!PrefersSdrTarget(effCtx)) {
      auto aux = std::make_unique<QuickView::AuxLayer>();
      aux->pixels = dec.DetachGainmapPixels();
      aux->width = static_cast<int>(dec.gainmapWidth);
      aux->height = static_cast<int>(dec.gainmapHeight);
      aux->stride = static_cast<int>(dec.gainmapStride);
      aux->bytesPerPixel = 1;
      aux->deleter = QuickView::MemoryDeleter::FromAlignedFree();

      QuickView::GpuShaderPayload payload{};
      const float headroom = hm.gainMapAlternateHeadroom;
      payload.gainMapMin[0] = payload.gainMapMin[1] = payload.gainMapMin[2] = 0.0f;
      payload.gainMapMax[0] = payload.gainMapMax[1] = payload.gainMapMax[2] = headroom;
      payload.gamma[0] = payload.gamma[1] = payload.gamma[2] = 1.0f;
      payload.offsetSdr[0] = payload.offsetSdr[1] = payload.offsetSdr[2] = 0.0f;
      payload.offsetHdr[0] = payload.offsetHdr[1] = payload.offsetHdr[2] = 0.0f;
      payload.hdrCapacityMin = 0.0f;
      payload.hdrCapacityMax = headroom;
      payload.sdrWidth = dec.width;
      payload.sdrHeight = dec.height;

      result.blendOp = QuickView::GpuBlendOp::UltraHdrGainMap;
      result.auxLayer = std::move(aux);
      result.shaderPayload = payload;
    }
  }
  return true;
}

} // namespace

HRESULT CImageLoader::LoadImageUnifiedInternal(LPCWSTR filePath,
                                               const DecodeContext &ctx,
                                               DecodeResult &result) {
  if (!filePath)
    return E_INVALIDARG;

  std::wstring resolvedMultiHost;
  uint32_t resolvedMultiPageIdx = 0;
  const bool isMultiPageVirtual =
      ResolveMultiPageVirtualPath(filePath, resolvedMultiHost, resolvedMultiPageIdx);
  LPCWSTR actualFilePath = isMultiPageVirtual ? resolvedMultiHost.c_str() : filePath;

  const bool hasValidMmf = (ctx.sourceMmf && ctx.sourceMmf->IsValid() &&
                            ctx.sourceMmf->data() && ctx.sourceMmf->size() > 0);

  // [v9.2] Use path-based detection directly (handles RAW extensions properly)
  std::wstring fmt =
      hasValidMmf ? DetectFormatFromHeaderBytes(actualFilePath, ctx.sourceMmf->data(),
                                                ctx.sourceMmf->size())
                  : DetectFormatFromContent(actualFilePath);

  DecodeContext effCtx = ctx;
  if (isMultiPageVirtual) {
    effCtx.pageIndex = resolvedMultiPageIdx;
  }

  // [Fix] Ensure Format is stored in metadata for extension mismatch detection
  // (main.cpp)
  result.metadata.Format = fmt;

  // Single generic QVX Decoder Plugin dispatcher shared by OVERRIDE and FALLBACK phases.
  auto tryDecodeWithPlugin = [&](QVX_DecoderPriority prio) -> HRESULT {
    auto& pluginHost = QuickView::PluginHost::Instance();
    if (prio == QVX_DECODER_PRIORITY_OVERRIDE) {
      if (!pluginHost.HasOverrideDecoderPlugins()) return E_NOTIMPL;
    } else {
      if (!pluginHost.HasAnyDecoderPlugins()) return E_NOTIMPL;
    }
    uint32_t decCaps = 0;
    const std::string pluginId = pluginHost.FindDecoderPluginForPath(actualFilePath, prio, &decCaps);
    if (pluginId.empty()) return E_NOTIMPL;

    const uint32_t pageReq = (effCtx.pageIndex == 0xFFFFu) ? 0u : effCtx.pageIndex;
    uint32_t targetEdge = ((decCaps & QVX_DECODER_CAP_VECTOR_ROI) != 0)
        ? QuickView::PdfDecoder::GetDefaultBaseLongEdge()
        : 0u;
    if (effCtx.targetWidth > 0 || effCtx.targetHeight > 0) {
      targetEdge = static_cast<uint32_t>((std::max)(effCtx.targetWidth, effCtx.targetHeight));
    }
    const bool passMemBuf = hasValidMmf && (!actualFilePath || actualFilePath[0] == L'\0');
    auto qvxCancelFn = [](void* ud) -> bool {
      const auto* pred = static_cast<const QuickView::SimplePredicate*>(ud);
      return pred && (*pred)();
    };
    QuickView::PluginDecoderResult decRes;
    const int32_t hrDec = pluginHost.DecodePluginPage(
        pluginId, actualFilePath, pageReq, targetEdge,
        /*isThumbnail=*/effCtx.forcePreview,
        /*preferHdrFp16=*/!PrefersSdrTarget(effCtx),
        effCtx.checkCancel ? static_cast<QVX_CancelPredicate>(qvxCancelFn) : nullptr,
        effCtx.checkCancel ? const_cast<QuickView::SimplePredicate*>(&effCtx.checkCancel) : nullptr,
        decRes,
        passMemBuf ? effCtx.sourceMmf->data() : nullptr,
        passMemBuf ? effCtx.sourceMmf->size() : 0);
    if (hrDec == QVX_OK && FillDecodeResultFromPluginDecoder(actualFilePath, decRes, effCtx, result)) {
      return S_OK;
    }
    if (hrDec == QVX_E_ABORT) return E_ABORT;
    if (hrDec == QVX_E_PASSWORD) return E_ACCESSDENIED;
    return E_NOTIMPL;
  };

  // 2.5 QVX Override Decoder Plugin Dispatch (zero-overhead atomic short-circuit)
  {
    const HRESULT hrPlug = tryDecodeWithPlugin(QVX_DECODER_PRIORITY_OVERRIDE);
    if (hrPlug == S_OK || hrPlug == E_ABORT || hrPlug == E_ACCESSDENIED) return hrPlug;
  }

  HRESULT deferredCodecErrorHr = E_NOTIMPL;

  // 3. Dispatch

  // --- Stream/File Based Codecs ---
  // [v9.1 Fix] Accept both "Raw" and "RAW" (case insensitive)
  if (fmt == L"Raw" || fmt == L"RAW" || fmt == L"Unknown" || fmt == L"DDS") {
    if (fmt == L"Raw" || fmt == L"RAW") {
      HRESULT hr = RawCodec::Load(actualFilePath, effCtx, result);
      if (SUCCEEDED(hr)) {
        result.metadata.LoaderName = L"LibRaw (Unified)";
        return S_OK;
      }
    }
    // If Unknown or DDS, falls through to WIC/Fallback (E_NOTIMPL -> WIC).
  }

  if (IsMetafileFormat(fmt)) {
    auto fileMap =
        hasValidMmf ? effCtx.sourceMmf : std::make_shared<QuickView::MappedFile>(actualFilePath);
    if (!fileMap->IsValid() || !fileMap->data() || fileMap->size() == 0)
      return E_FAIL;
    return DecodeMetafileBuffer(fileMap->data(), fileMap->size(), fmt, effCtx,
                                result);
  }

  if (fmt == L"PDF") {
    QuickView::PdfDecoder::PdfPageInfo pdfInfo{};
    QuickView::RawImageFrame pdfFrame;
    const uint32_t pageReq = (effCtx.pageIndex == 0xFFFFu) ? 0u : effCtx.pageIndex;
    HRESULT hrPdf = QuickView::PdfDecoder::RenderPage(
        actualFilePath, pageReq,
        QuickView::PdfDecoder::GetDefaultBaseLongEdge(), pdfFrame, &pdfInfo);
    if (FAILED(hrPdf) || !pdfFrame.pixels) {
      return FAILED(hrPdf) ? hrPdf : E_FAIL;
    }
    const size_t totalBytes = static_cast<size_t>(pdfFrame.stride) * pdfFrame.height;
    uint8_t* dst = effCtx.allocator
        ? effCtx.allocator(totalBytes)
        : static_cast<uint8_t*>(_aligned_malloc(totalBytes, 64));
    if (!dst) return E_OUTOFMEMORY;
    std::memcpy(dst, pdfFrame.pixels, totalBytes);
    result.pixels = dst;
    result.width = pdfFrame.width;
    result.height = pdfFrame.height;
    result.stride = pdfFrame.stride;
    result.format = pdfFrame.format;
    result.success = true;
    result.metadata.Format = L"PDF";
    result.metadata.PageCount = pdfInfo.pageCount > 0 ? pdfInfo.pageCount : 1u;
    result.metadata.CurrentPage = (pageReq < result.metadata.PageCount) ? pageReq : 0u;
    result.metadata.SupportsVectorRoi = true;
    result.metadata.LoaderName = L"Windows.Data.Pdf";
    result.metadata.Width = static_cast<UINT>(result.width);
    result.metadata.Height = static_cast<UINT>(result.height);
    wchar_t detailBuf[96]{};
    swprintf_s(detailBuf, L"PDF %u pages (%.0fx%.0f pt)",
               result.metadata.PageCount,
               pdfInfo.pageWidthDip * 72.0f / 96.0f,
               pdfInfo.pageHeightDip * 72.0f / 96.0f);
    result.metadata.FormatDetails = detailBuf;
    result.metadata.colorInfo = pdfFrame.colorInfo;
    return S_OK;
  }

  // --- Buffer Based Codecs ---
  // [v6.7] Expanded: Include ALL integrated specialized formats
  bool isBufferCodec = IsUnifiedBufferCodec(fmt) || fmt == L"HEIC";

  if (isBufferCodec) {
    auto fileMap =
        hasValidMmf ? effCtx.sourceMmf : std::make_shared<QuickView::MappedFile>(actualFilePath);
    if (!fileMap->IsValid())
      return E_FAIL;

    const uint8_t *mappedData = fileMap->data();
    size_t mappedSize = fileMap->size();

    // Dispatch
    if (TryProbeAnimatedBuffer(fileMap, fmt, result, &effCtx)) { // APNG supported by Wuffs
      return S_OK;
    }

    if (fmt == L"HEIC") {
      HRESULT hr =
          WIC_HEIC::Load(actualFilePath, effCtx, result, m_wicFactory.Get(), fileMap);
      if (SUCCEEDED(hr)) {
        // [v10.3] Async Gain Map Decode for HEIC
        if (result.metadata.hdrMetadata.hasGainMap && ctx.onAuxLayerReady &&
            !PrefersSdrTarget(ctx)) {
          float headroom = result.metadata.hdrMetadata.gainMapAlternateHeadroom;
          uint32_t baseWidth = result.width;
          uint32_t baseHeight = result.height;
          auto callback = ctx.onAuxLayerReady;
          ctx.onAuxLayerReady.Clear();

          // Capture fileMap shared_ptr to keep memory alive without copying on
          // main thread
          QuickView::RunDetached([fileMap, headroom, baseWidth, baseHeight, callback]() mutable {
            struct AuxCallbackGuard {
              QuickView::AuxLayerCallback &cb;
              ~AuxCallbackGuard() { cb.DestroyCtx(); }
            } cbGuard{callback};

            HRESULT hrCo = CoInitializeEx(NULL, COINIT_MULTITHREADED);
            if (FAILED(hrCo))
              return;

            Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL,
                                        CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&wicFactory)))) {
              CoUninitialize();
              return;
            }

            uint64_t gmOffset = 0, gmLength = 0;
            uint32_t pitmOffset = 0;
            uint8_t pitmSize = 0;
            uint32_t gmItemID = 0;
            FindHeifGainMapManual(fileMap->data(), fileMap->size(), &gmOffset,
                                  &gmLength, &pitmOffset, &pitmSize, &gmItemID);

            std::unique_ptr<QuickView::AuxLayer> aux;
            QuickView::GpuBlendOp op = QuickView::GpuBlendOp::None;
            QuickView::GpuShaderPayload payload = {};
            bool success = false;

            if (gmItemID != 0 && pitmOffset != 0 && pitmSize != 0 &&
                fileMap->size() > pitmOffset + pitmSize) {
              // Copy ONLY when patching is needed
              std::vector<uint8_t> threadData(
                  fileMap->data(), fileMap->data() + fileMap->size());
              // God Mode: Patch the 'pitm' box to point to the gain map item!
              std::vector<uint8_t> patchedData = std::move(threadData);

              // Patch the primary item ID
              if (pitmSize == 2) {
                patchedData[pitmOffset] = (gmItemID >> 8) & 0xFF;
                patchedData[pitmOffset + 1] = gmItemID & 0xFF;
              } else if (pitmSize == 4) {
                patchedData[pitmOffset] = (gmItemID >> 24) & 0xFF;
                patchedData[pitmOffset + 1] = (gmItemID >> 16) & 0xFF;
                patchedData[pitmOffset + 2] = (gmItemID >> 8) & 0xFF;
                patchedData[pitmOffset + 3] = gmItemID & 0xFF;
              }

              // Decode gain map via WIC using the patched file
              Microsoft::WRL::ComPtr<IStream> gmStream;
              gmStream.Attach(SHCreateMemStream(patchedData.data(),
                                                (UINT)patchedData.size()));
              if (gmStream) {
                Microsoft::WRL::ComPtr<IWICBitmapDecoder> gmDecoder;
                if (SUCCEEDED(wicFactory->CreateDecoderFromStream(
                        gmStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                        &gmDecoder))) {
                  Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> gmFrame;
                  if (SUCCEEDED(gmDecoder->GetFrame(0, &gmFrame))) {
                    UINT gw, gh;
                    gmFrame->GetSize(&gw, &gh);

                    // Convert to 8-bit grayscale
                    Microsoft::WRL::ComPtr<IWICFormatConverter> gmConv;
                    if (SUCCEEDED(wicFactory->CreateFormatConverter(&gmConv)) &&
                        SUCCEEDED(gmConv->Initialize(
                            gmFrame.Get(), GUID_WICPixelFormat8bppGray,
                            WICBitmapDitherTypeNone, nullptr, 0.f,
                            WICBitmapPaletteTypeMedianCut))) {

                      int gmStride = ((int)gw + 15) & ~15; // 16-byte align
                      size_t gmBufSize = (size_t)gmStride * gh;
                      uint8_t *gmPixels =
                          (uint8_t *)_aligned_malloc(gmBufSize, 64);
                      if (gmPixels &&
                          SUCCEEDED(gmConv->CopyPixels(
                              nullptr, gmStride, (UINT)gmBufSize, gmPixels))) {
                        aux = std::make_unique<QuickView::AuxLayer>();
                        aux->pixels = gmPixels;
                        aux->width = (int)gw;
                        aux->height = (int)gh;
                        aux->stride = gmStride;
                        aux->bytesPerPixel = 1;
                        aux->deleter =
                            QuickView::MemoryDeleter::FromAlignedFree();
                        success = true;
                      } else {
                        if (gmPixels)
                          _aligned_free(gmPixels);
                      }
                    }
                  }
                }
              }
            } else if (gmLength > 0) {
              // Fallback
              Microsoft::WRL::ComPtr<IStream> gmStream;
              gmStream.Attach(SHCreateMemStream(fileMap->data() + gmOffset,
                                                (UINT)gmLength));
              if (gmStream) {
                Microsoft::WRL::ComPtr<IWICBitmapDecoder> gmDecoder;
                if (SUCCEEDED(wicFactory->CreateDecoderFromStream(
                        gmStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                        &gmDecoder))) {
                  Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> gmFrame;
                  if (SUCCEEDED(gmDecoder->GetFrame(0, &gmFrame))) {
                    UINT gw, gh;
                    gmFrame->GetSize(&gw, &gh);

                    Microsoft::WRL::ComPtr<IWICFormatConverter> gmConv;
                    if (SUCCEEDED(wicFactory->CreateFormatConverter(&gmConv)) &&
                        SUCCEEDED(gmConv->Initialize(
                            gmFrame.Get(), GUID_WICPixelFormat8bppGray,
                            WICBitmapDitherTypeNone, nullptr, 0.f,
                            WICBitmapPaletteTypeMedianCut))) {

                      int gmStride = ((int)gw + 15) & ~15; // 16-byte align
                      size_t gmBufSize = (size_t)gmStride * gh;
                      uint8_t *gmPixels =
                          (uint8_t *)_aligned_malloc(gmBufSize, 64);
                      if (gmPixels &&
                          SUCCEEDED(gmConv->CopyPixels(
                              nullptr, gmStride, (UINT)gmBufSize, gmPixels))) {
                        aux = std::make_unique<QuickView::AuxLayer>();
                        aux->pixels = gmPixels;
                        aux->width = (int)gw;
                        aux->height = (int)gh;
                        aux->stride = gmStride;
                        aux->bytesPerPixel = 1;
                        aux->deleter =
                            QuickView::MemoryDeleter::FromAlignedFree();
                        success = true;
                      } else {
                        if (gmPixels)
                          _aligned_free(gmPixels);
                      }
                    }
                  }
                }
              }
            }

            if (success && aux) {
              op = QuickView::GpuBlendOp::UltraHdrGainMap;
              float actualHeadroom = headroom <= 0.0f ? 1.5f : headroom;
              payload.gainMapMin[0] = payload.gainMapMin[1] =
                  payload.gainMapMin[2] = 0.0f;
              payload.gainMapMax[0] = payload.gainMapMax[1] =
                  payload.gainMapMax[2] = actualHeadroom;
              payload.gamma[0] = payload.gamma[1] = payload.gamma[2] = 1.0f;
              payload.offsetSdr[0] = payload.offsetSdr[1] =
                  payload.offsetSdr[2] = 0.0f;
              payload.offsetHdr[0] = payload.offsetHdr[1] =
                  payload.offsetHdr[2] = 0.0f;
              payload.hdrCapacityMin = 0.0f;
              payload.hdrCapacityMax = actualHeadroom;
              payload.sdrWidth = baseWidth;
              payload.sdrHeight = baseHeight;

              callback(std::move(aux), op, payload);
            }

            CoUninitialize();
          });
        }
        return S_OK;
      }

      // Remember if WIC failed due to missing HEVC codec
      const HRESULT hrErr = hr;
      const bool hevcMissing = ImageMetadata::IsWicCodecMissing(hrErr);

      // Fallback to AVIF if WIC failed
      hr = AVIF::Load(mappedData, mappedSize, ctx, result);
      if (SUCCEEDED(hr)) {
        result.metadata.LoaderName = L"libavif/HEIF (Unified Fallback)";
        return S_OK;
      }

      // Defer error so the unified QVX FALLBACK dispatcher below gets a chance to decode
      // before surfacing the missing-HEVC prompt.
      deferredCodecErrorHr = hevcMissing ? hrErr : hr;
    } else {
      if (fmt == L"TIFF") {
        HRESULT hr = QuickView::MiniTiff::Load(mappedData, mappedSize, effCtx, result, effCtx.pageIndex);
        if (SUCCEEDED(hr)) {
          return S_OK;
        }
        if (hr == E_OUTOFMEMORY || hr == E_ABORT) {
          return hr;
        }
        return hr; // Returns E_NOTIMPL to fallback, other to fail
      }
      if (fmt == L"ICO" || fmt == L"CUR") {
        std::vector<QuickView::IcoDecoder::IcoEntryInfo> entries;
        if (QuickView::IcoDecoder::ParseDirectory(mappedData, mappedSize, entries) && !entries.empty()) {
          const bool wantOverview = (effCtx.pageIndex == 0xFFFFu && entries.size() > 1);
          QuickView::RawImageFrame icoFrame;
          HRESULT hr = E_FAIL;
          if (wantOverview) {
            hr = QuickView::IcoDecoder::RenderContactSheet(mappedData, mappedSize, entries,
                                                           m_wicFactory.Get(), effCtx.dpiScale, icoFrame);
          } else {
            const size_t idx = (effCtx.pageIndex < entries.size()) ? effCtx.pageIndex : 0;
            hr = QuickView::IcoDecoder::DecodeEntry(mappedData, mappedSize, entries[idx],
                                                    m_wicFactory.Get(), icoFrame);
          }
          if (SUCCEEDED(hr) && icoFrame.pixels) {
            uint8_t* dst = effCtx.allocator ? effCtx.allocator(static_cast<size_t>(icoFrame.stride) * icoFrame.height)
                                         : static_cast<uint8_t*>(_aligned_malloc(static_cast<size_t>(icoFrame.stride) * icoFrame.height, 64));
            if (!dst) return E_OUTOFMEMORY;
            std::memcpy(dst, icoFrame.pixels, static_cast<size_t>(icoFrame.stride) * icoFrame.height);
            result.pixels = dst;
            result.width = icoFrame.width;
            result.height = icoFrame.height;
            result.stride = icoFrame.stride;
            result.format = icoFrame.format;
            result.success = true;
            result.metadata.Format = fmt;
            result.metadata.PageCount = static_cast<uint32_t>(entries.size());
            result.metadata.CurrentPage = wantOverview ? 0u : ((effCtx.pageIndex < entries.size()) ? effCtx.pageIndex : 0u);
            result.metadata.IsIcoOverview = wantOverview;
            result.metadata.IcoFrameSummary = QuickView::IcoDecoder::BuildSummary(entries);
            result.metadata.LoaderName = wantOverview ? L"IcoDecoder (Overview)" : L"IcoDecoder";
            result.metadata.Width = static_cast<UINT>(result.width);
            result.metadata.Height = static_cast<UINT>(result.height);
            result.metadata.FormatDetails = result.metadata.IcoFrameSummary;
            result.metadata.colorInfo = icoFrame.colorInfo;
            return S_OK;
          }
        }
      }
      if (fmt == L"ANI" && m_wicFactory) {
        QuickView::RawImageFrame aniFrame;
        uint32_t totalSteps = 0;
        HRESULT hr = QuickView::AniDecoder::DecodeFirstFrame(
            mappedData, mappedSize, m_wicFactory.Get(), aniFrame, &totalSteps);
        if (SUCCEEDED(hr) && aniFrame.pixels) {
          const size_t totalBytes = static_cast<size_t>(aniFrame.stride) * aniFrame.height;
          uint8_t* dst = effCtx.allocator
              ? effCtx.allocator(totalBytes)
              : static_cast<uint8_t*>(_aligned_malloc(totalBytes, 64));
          if (!dst) return E_OUTOFMEMORY;
          std::memcpy(dst, aniFrame.pixels, totalBytes);
          result.pixels = dst;
          result.width = aniFrame.width;
          result.height = aniFrame.height;
          result.stride = aniFrame.stride;
          result.format = aniFrame.format;
          result.success = true;
          result.metadata.Format = L"ANI";
          result.metadata.LoaderName = L"AniDecoder";
          result.metadata.Width = static_cast<UINT>(result.width);
          result.metadata.Height = static_cast<UINT>(result.height);
          wchar_t detailBuf[64]{};
          swprintf_s(detailBuf, L"ANI %ux%u (%u frame%s)",
                     result.metadata.Width, result.metadata.Height,
                     totalSteps > 0 ? totalSteps : 1u, totalSteps > 1 ? L"s" : L"");
          result.metadata.FormatDetails = detailBuf;
          result.metadata.colorInfo = aniFrame.colorInfo;
          return S_OK;
        }
      }

      HRESULT hr = LoadBufferUnified(mappedData, mappedSize, fmt, effCtx, result);
      if (hr == E_OUTOFMEMORY || hr == E_ABORT)
        return hr;
      if (SUCCEEDED(hr))
        return S_OK;

      // EPS embedded TIFF WIC fallback (when MiniTiff does not support a rare TIFF compression)
      if (fmt == L"EPS" && m_wicFactory) {
        QuickView::EpsPreview::ExtractedPreview epsPrev;
        if (QuickView::EpsPreview::ExtractPreview(mappedData, mappedSize, epsPrev) &&
            epsPrev.kind == QuickView::EpsPreview::PreviewKind::Tiff &&
            epsPrev.length <= 0xFFFFFFFFu) {
          ComPtr<IWICStream> stream;
          ComPtr<IWICBitmapDecoder> dec;
          ComPtr<IWICBitmapFrameDecode> frame;
          ComPtr<IWICFormatConverter> conv;
          UINT w = 0, h = 0;
          if (SUCCEEDED(m_wicFactory->CreateStream(&stream)) &&
              SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(mappedData + epsPrev.offset),
                                                     static_cast<DWORD>(epsPrev.length))) &&
              SUCCEEDED(m_wicFactory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
              SUCCEEDED(dec->GetFrame(0, &frame)) &&
              SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0 &&
              SUCCEEDED(m_wicFactory->CreateFormatConverter(&conv)) &&
              SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                         WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            const int stride = static_cast<int>(w) * 4;
            const size_t totalBytes = static_cast<size_t>(stride) * h;
            uint8_t* dst = effCtx.allocator
                ? effCtx.allocator(totalBytes)
                : static_cast<uint8_t*>(_aligned_malloc(totalBytes, 64));
            if (!dst) return E_OUTOFMEMORY;
            if (SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(totalBytes), dst))) {
              result.pixels = dst;
              result.width = static_cast<int>(w);
              result.height = static_cast<int>(h);
              result.stride = stride;
              result.format = QuickView::PixelFormat::BGRA8888;
              result.success = true;
              result.metadata.Format = L"EPS";
              result.metadata.LoaderName = L"EPS Preview (WIC TIFF)";
              result.metadata.FormatDetails = L"EPS Embedded TIFF Preview";
              result.metadata.Width = w;
              result.metadata.Height = h;
              result.metadata.colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
              result.metadata.colorInfo.transfer = QuickView::TransferFunction::SRGB;
              result.metadata.colorInfo.nominalBitDepth = 8;
              return S_OK;
            }
            if (!effCtx.allocator) _aligned_free(dst);
          }
        }
      }
    }
  }

  // Unified QVX Fallback Decoder Plugin Dispatch (handles both FALLBACK plugins and deferred OVERRIDE plugins)
  {
    const HRESULT hrPlug = tryDecodeWithPlugin(QVX_DECODER_PRIORITY_FALLBACK);
    if (hrPlug == S_OK || hrPlug == E_ABORT || hrPlug == E_ACCESSDENIED) return hrPlug;
  }

  // Fallback or Unknown (propagate deferred built-in codec hint if present)
  return deferredCodecErrorHr;
}

// PMR-Backed Loading (Zero-Copy for Heavy Lane) //
// ============================================================================
HRESULT CImageLoader::LoadToMemoryPMR(LPCWSTR filePath, DecodedImage *pOutput,
                                      std::pmr::memory_resource *pmr,
                                      int targetWidth, int targetHeight,
                                      std::wstring *pLoaderName,
                                      std::stop_token st,
                                      CancelPredicate checkCancel) {
  if (!filePath || !pOutput || !pmr)
    return E_INVALIDARG;

  // Reset output
  pOutput->isValid = false;
  pOutput->pixels =
      std::pmr::vector<uint8_t>(pmr); // Re-bind to provided allocator

  struct CancelWrapperCtx {
    std::stop_token *st;
    CancelPredicate *inner;
  };
  CancelWrapperCtx cwctx = {&st, &checkCancel};
  auto ShouldCancelPfn = [](void *c) -> bool {
    auto *cc = static_cast<CancelWrapperCtx *>(c);
    return cc->st->stop_requested() || (cc->inner && cc->inner->operator()());
  };
  QuickView::SimplePredicate ShouldCancel = {.pfn = ShouldCancelPfn,
                                             .ctx = &cwctx};

  if (ShouldCancel())
    return E_ABORT;

  // 1. Unified Dispatch (Primary Path)
  DecodeContext ctx;
  struct AllocCtx {
    DecodedImage *pOut;
  };
  AllocCtx actx = {pOutput};
  ctx.allocator = {.pfn = [](void *c, size_t s) -> uint8_t * {
                     auto *p = static_cast<AllocCtx *>(c)->pOut;
                     p->pixels.resize(s);
                     return p->pixels.data();
                   },
                   .ctx = &actx};
  ctx.freeFunc = {.pfn =
                      [](void *c, uint8_t *) {
                        static_cast<AllocCtx *>(c)->pOut->pixels.clear();
                      },
                  .ctx = &actx};
  ctx.checkCancel = ShouldCancel;
  ctx.stopToken = st;
  ctx.targetWidth = targetWidth;
  ctx.targetHeight = targetHeight;
  ctx.pLoaderName = pLoaderName;

  std::wstring pmrMultiHost;
  uint32_t pmrMultiPageIdx = 0;
  const bool pmrIsMultiPage =
      ResolveMultiPageVirtualPath(filePath, pmrMultiHost, pmrMultiPageIdx);
  LPCWSTR pmrResolvedPath = pmrIsMultiPage ? pmrMultiHost.c_str() : filePath;
  if (pmrIsMultiPage) {
    ctx.pageIndex = pmrMultiPageIdx;
  } else {
    const std::wstring pmrFmt = DetectFormatFromContent(pmrResolvedPath);
    if (pmrFmt == L"ICO" || pmrFmt == L"CUR") {
      ctx.pageIndex = 0xFFFFu;
    }
  }
  if (targetWidth > 0) {
    ctx.dpiScale = (std::clamp)(static_cast<float>(targetWidth) / 1400.0f, 1.0f, 2.5f);
  }

  DecodeResult res;
  HRESULT hr = LoadImageUnified(pmrResolvedPath, ctx, res);

  if (pLoaderName && !res.metadata.LoaderName.empty()) {
    *pLoaderName = res.metadata.LoaderName;
  } else if (pLoaderName) {
    *pLoaderName = L"WIC (Fallback)";
  }

  // Also set internal pLoaderName if Context had it (Double linking for safety)
  if (ctx.pLoaderName && !res.metadata.LoaderName.empty()) {
    *ctx.pLoaderName = res.metadata.LoaderName;
  }

  if (hr == E_ABORT || hr == E_OUTOFMEMORY)
    return hr;

  // If LoadImageUnified succeeded, we're done.
  if (SUCCEEDED(hr) && res.success) {
    // pOutput->pixels is already populated by ctx.allocator callback
    pOutput->width = res.width;
    pOutput->height = res.height;
    pOutput->stride = res.stride;
    // pOutput->format = res.format; // DecodedImage uses implicit BGRA8888
    // [v5.4] Metadata
    pOutput->FormatDetails = res.metadata.FormatDetails;
    pOutput->isValid = true;
    return S_OK;
  }

  // 2. WIC Fallback (Legacy/Unsupported Formats)
  if (ShouldCancel())
    return E_ABORT;

  ComPtr<IWICBitmap> wicBitmap;
  HRESULT hrWic =
      LoadToMemory(filePath, &wicBitmap, pLoaderName, false, ShouldCancel, targetWidth, targetHeight);
  if (FAILED(hrWic) || !wicBitmap) {
    return (hr != E_NOTIMPL) ? hr : hrWic;
  }

  if (ShouldCancel())
    return E_ABORT;

  // Copy from WIC to PMR
  UINT w = 0, h = 0;
  wicBitmap->GetSize(&w, &h);

  WICPixelFormatGUID srcWicFmt;
  wicBitmap->GetPixelFormat(&srcWicFmt);
  bool isHighBitDepth = IsEqualGUID(srcWicFmt, GUID_WICPixelFormat64bppRGBA);
  int bpp = isHighBitDepth ? 8 : 4;

  UINT stride = w * bpp;
  size_t bufSize = (size_t)stride * h;

  pOutput->pixels.resize(bufSize);

  pOutput->width = w;
  pOutput->height = h;
  pOutput->stride = stride;

  ComPtr<IWICBitmapLock> lock;
  WICRect rcLock = {0, 0, (INT)w, (INT)h};
  if (SUCCEEDED(wicBitmap->Lock(&rcLock, WICBitmapLockRead, &lock))) {
    UINT cbStride = 0;
    UINT cbBufferSize = 0;
    BYTE *pData = nullptr;
    lock->GetStride(&cbStride);
    lock->GetDataPointer(&cbBufferSize, &pData);

    if (pData) {
      if (cbStride == stride) {
        memcpy(pOutput->pixels.data(), pData, bufSize);
      } else {
        for (UINT y = 0; y < h; ++y) {
          memcpy(pOutput->pixels.data() + (size_t)y * stride,
                 pData + (size_t)y * cbStride, w * bpp);
        }
      }
      pOutput->isValid = true;
      return S_OK;
    }
  }
  return E_FAIL;
}

// ============================================================================
// NEW: Fast Header-Only Parsing (< 5ms for most formats)
// ============================================================================
HRESULT CImageLoader::GetImageInfoFast(LPCWSTR filePath, ImageInfo *pInfo) {
  if (!filePath || !pInfo)
    return E_INVALIDARG;
  *pInfo = ImageInfo{}; // Reset

  // 1. Get file size (cheap Win32 GetFileAttributesExW call)
  bool sizeOk = false;
  pInfo->fileSize = QuickView::QueryFileSize(filePath, &sizeOk);
  if (!sizeOk) {
    // Fallback for VFS
    CImageLoader::ImageHeaderInfo vfsPeek = PeekHeader(filePath);
    if (vfsPeek.fileSize > 0)
      pInfo->fileSize = vfsPeek.fileSize;
    else
      return E_FAIL;
  }

  // 2. Read first 64KB for initial detection
  size_t chunkStep = 64 * 1024;
  std::vector<uint8_t> header(chunkStep);

  // Scoped file handle for incremental reading - replaced by PeekHeader
  size_t bytesRead =
      QuickView::Codec::PeekHeader(filePath, header.data(), header.size());

  if (bytesRead < 12)
    return E_FAIL;

  uint64_t savedFileSize = pInfo->fileSize;
  HRESULT hr = GetImageInfoFastFromMemory(header.data(), bytesRead, pInfo, filePath);
  if (SUCCEEDED(hr)) {
    pInfo->fileSize = savedFileSize;
  }
  return hr;
}

HRESULT CImageLoader::GetImageInfoFastFromMemory(const uint8_t *data, size_t size, ImageInfo *pInfo, LPCWSTR filePath) {
  if (!data || size < 12 || !pInfo)
    return E_INVALIDARG;
  *pInfo = ImageInfo{};
  pInfo->fileSize = size;

  // 3. Detect format and parse header

  {
    const uint8_t *mfData = data;
    size_t mfSize = size;
    std::vector<uint8_t> inflated;
    auto mf = QuickView::Metafile::Detect(mfData, mfSize);
    if (mf == QuickView::Metafile::Kind::None && size >= 2 && data[0] == 0x1F &&
        data[1] == 0x8B && InflateGzip(data, size, inflated, false) &&
        !inflated.empty()) {
      mfData = inflated.data();
      mfSize = inflated.size();
      mf = QuickView::Metafile::Detect(mfData, mfSize);
    }
    if (mf != QuickView::Metafile::Kind::None) {
      pInfo->format = QuickView::Metafile::KindName(mf);
      int dpiX = 96, dpiY = 96;
      if (HDC screen = GetDC(nullptr)) {
        dpiX = GetDeviceCaps(screen, LOGPIXELSX);
        dpiY = GetDeviceCaps(screen, LOGPIXELSY);
        ReleaseDC(nullptr, screen);
      }
      auto logical = QuickView::Metafile::MeasureHeader(mfData, mfSize, dpiX, dpiY);
      if (logical.valid) {
        pInfo->width = logical.width;
        pInfo->height = logical.height;
      }
      pInfo->channels = 3;
      pInfo->bitDepth = 8;
      pInfo->hasAlpha = false;
      return S_OK;
    }
  }

  // --- JPEG: Iterative Header Parsing (Streaming) ---
  if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
    pInfo->format = L"JPEG";

    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj)
      return E_FAIL;

    // Try to parse - complex due to potential need for more data
    // For simplicity in Fast Path, if 64KB isn't enough, we might fail or
    // assume default? But let's try strict check on available buffer
    if (tj3DecompressHeader(tj, data, size) == 0) {
      int w = tj3Get(tj, TJPARAM_JPEGWIDTH);
      int h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
      if (w > 0 && h > 0) {
        pInfo->width = w;
        pInfo->height = h;
        pInfo->exifOrientation = ReadJpegExifOrientation(data, size);
        int subsamp = tj3Get(tj, TJPARAM_SUBSAMP);
        pInfo->channels = (subsamp == TJSAMP_GRAY) ? 1 : 3;
        pInfo->bitDepth = 8;
        tj3Destroy(tj);
        return S_OK;
      }
    }
    tj3Destroy(tj);
    // If not found in 64KB, we could loop read more, but let's keep "Fast"
    // fast. Falls back to WIC if Fast fails.
    return E_FAIL;
  }

  // --- PNG ---
  if (size >= 24 && data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E &&
      data[3] == 0x47) {
    pInfo->format = L"PNG";
    if (size >= 24) {
      auto readBE32 = [&](size_t off) {
        return (uint32_t)((data[off] << 24) | (data[off + 1] << 16) |
                          (data[off + 2] << 8) | data[off + 3]);
      };
      pInfo->width = readBE32(16);
      pInfo->height = readBE32(20);
      pInfo->bitDepth = data[24];
      uint8_t colorType = data[25];
      pInfo->hasAlpha = (colorType == 4 || colorType == 6);
      pInfo->channels = (colorType == 0 || colorType == 3) ? 1
                        : (colorType == 4)                 ? 2
                        : (colorType == 2)                 ? 3
                                                           : 4;
    }
    return (pInfo->width > 0) ? S_OK : E_FAIL;
  }

  // --- WebP ---
  if (size >= 30 && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' &&
      data[3] == 'F' && data[8] == 'W' && data[9] == 'E' && data[10] == 'B' &&
      data[11] == 'P') {
    pInfo->format = L"WebP";
    int w = 0, h = 0;
    if (WebPGetInfo(data, size, &w, &h)) {
      pInfo->width = w;
      pInfo->height = h;
      pInfo->bitDepth = 8;
      WebPBitstreamFeatures features;
      if (WebPGetFeatures(data, size, &features) == VP8_STATUS_OK) {
        pInfo->hasAlpha = features.has_alpha;
        pInfo->isAnimated = features.has_animation;
      }
    }
    return (pInfo->width > 0) ? S_OK : E_FAIL;
  }

  // --- AVIF ---
  if (size >= 12 && data[4] == 'f' && data[5] == 't' && data[6] == 'y' &&
      data[7] == 'p') {
    bool isAvif = (data[8] == 'a' && data[9] == 'v' && data[10] == 'i' &&
                   (data[11] == 'f' || data[11] == 's'));
    bool isHeic = (data[8] == 'h' && data[9] == 'e' && data[10] == 'i' &&
                   data[11] == 'c') ||
                  (data[8] == 'm' && data[9] == 'i' && data[10] == 'f' &&
                   data[11] == '1');

    if (isAvif || isHeic) {
      pInfo->format = isAvif ? L"AVIF" : L"HEIC";

      // Try robust box parsing first (use in-memory helpers when no disk re-open is desired).
      uint32_t boxW = 0, boxH = 0;
      if (isAvif && (filePath ? GetAVIFDimensions(filePath, &boxW, &boxH)
                              : GetAVIFDimensionsFromMemory(data, size, &boxW, &boxH))) {
        pInfo->width = boxW;
        pInfo->height = boxH;
        pInfo->bitDepth =
            10; // Conservative default; exact value may require full decode.
        return S_OK;
      }
      if (filePath ? GetISOBMFFDimensions(filePath, &boxW, &boxH)
                   : GetISOBMFFDimensionsFromMemory(data, size, &boxW, &boxH)) {
        pInfo->width = boxW;
        pInfo->height = boxH;
        pInfo->bitDepth = 10;
        return S_OK;
      }

      // [v6.9] Try Parsing AVIF/HEIC Header
      // We give 64KB (caller usually reads 64KB). Often enough for mp4/avif
      // header (moov).
      avifDecoder *decoder = avifDecoderCreate();
      if (decoder) {
        if (avifDecoderSetIOMemory(decoder, data, size) == AVIF_RESULT_OK) {
          if (avifDecoderParse(decoder) == AVIF_RESULT_OK) {
            pInfo->width = decoder->image->width;
            pInfo->height = decoder->image->height;
            pInfo->bitDepth = decoder->image->depth;
            pInfo->hasAlpha =
                decoder->image->alphaPlane != nullptr; // or just assume?
            // Actually decoder->image might not be fully populated until
            // NextImage? avifDecoderParse parses the sequence header. It
            // populates width/height. For alpha, we check if alphaPresent?
            pInfo->hasAlpha = (decoder->alphaPresent == AVIF_TRUE);
            pInfo->isAnimated = (decoder->imageCount > 1);

            avifDecoderDestroy(decoder);
            return S_OK;
          }
        }
        avifDecoderDestroy(decoder);
      }
      // Keep format info even if dimensions are unresolved. Caller can still
      // route to Titan via file-size fallback and/or slow GetImageSize probe.
      return S_OK;
    }
  }

  // --- JXL ---
  bool isJxl = (size >= 2 && data[0] == 0xFF && data[1] == 0x0A) ||
               (size >= 12 && data[0] == 0x00 && data[1] == 0x00 &&
                data[2] == 0x00 && data[3] == 0x0C && data[4] == 'J' &&
                data[5] == 'X' && data[6] == 'L' && data[7] == ' ');
  if (isJxl) {
    pInfo->format = L"JXL";
    JxlDecoder *dec = JxlDecoderCreate(nullptr);
    if (dec) {
      if (JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO) ==
          JXL_DEC_SUCCESS) {
        JxlDecoderSetInput(dec, data, size);
        JxlDecoderStatus status = JxlDecoderProcessInput(dec);
        if (status == JXL_DEC_BASIC_INFO) {
          JxlBasicInfo info;
          if (JxlDecoderGetBasicInfo(dec, &info) == JXL_DEC_SUCCESS) {
            pInfo->width = info.xsize;
            pInfo->height = info.ysize;
            pInfo->bitDepth = info.bits_per_sample;
            pInfo->hasAlpha = info.alpha_bits > 0;
            pInfo->isAnimated = info.have_animation;
          }
        }
      }
      JxlDecoderDestroy(dec);
    }
    return (pInfo->width > 0) ? S_OK : E_FAIL;
  }

  // --- GIF ---
  if (size >= 10 && data[0] == 'G' && data[1] == 'I' && data[2] == 'F' &&
      data[3] == '8') {
    pInfo->format = L"GIF";
    pInfo->width = data[6] | (data[7] << 8);
    pInfo->height = data[8] | (data[9] << 8);
    pInfo->bitDepth = 8;
    pInfo->isAnimated = true;
    return S_OK;
  }

  // --- BMP ---
  if (size >= 26 && data[0] == 'B' && data[1] == 'M') {
    pInfo->format = L"BMP";
    pInfo->width =
        data[18] | (data[19] << 8) | (data[20] << 16) | (data[21] << 24);
    pInfo->height =
        data[22] | (data[23] << 8) | (data[24] << 16) | (data[25] << 24);
    if ((int32_t)pInfo->height < 0)
      pInfo->height = -(int32_t)pInfo->height;
    pInfo->bitDepth = data[28] | (data[29] << 8);
    return S_OK;
  }

  // --- [v6.9.6] TGA (Heuristic) ---
  // Offset 1: ColorMapType (0/1). Offset 2: ImageType.
  if (size >= 18 && (data[1] <= 1) &&
      (data[2] == 1 || data[2] == 2 || data[2] == 3 || data[2] == 9 ||
       data[2] == 10 || data[2] == 11)) {
    // TGA Width at 12, Height at 14 (Little Endian)
    uint16_t w = data[12] | (data[13] << 8);
    uint16_t h = data[14] | (data[15] << 8);
    uint8_t depth = data[16]; // Offset 16

    if (w > 0 && h > 0) {
      pInfo->format = L"TGA";
      pInfo->width = w;
      pInfo->height = h;
      pInfo->bitDepth = depth;
      return S_OK;
    }
  }

  // --- [v6.9.6] WBMP ---
  // Header: Type(0), Fixed(0), Width(MBI), Height(MBI)
  if (size >= 4 && data[0] == 0x00 && data[1] == 0x00) {
    size_t off = 2;
    auto ReadMBI = [&](uint32_t &outVal) -> bool {
      outVal = 0;
      while (off < size) {
        uint8_t byte = data[off++];
        outVal = (outVal << 7) | (byte & 0x7F);
        if ((byte & 0x80) == 0)
          return true;
        if (off >= size)
          return false;
      }
      return false;
    };

    uint32_t w = 0, h = 0;
    if (ReadMBI(w) && ReadMBI(h)) {
      pInfo->format = L"WBMP";
      pInfo->width = w;
      pInfo->height = h;
      pInfo->bitDepth = 1;
      return S_OK;
    }
  }

  // --- [v7.0] PNM/PAM (Netpbm) ---
  // P1-P7 magic bytes. Header is ASCII (except P7 logic).
  // Parsing PNM header is tricky due to whitespace/comments, but usually simple
  // enough for 'Fast' check.
  if (size >= 2 && data[0] == 'P' && data[1] >= '1' && data[1] <= '7') {
    pInfo->format = L"PNM";
    // Simple parser: skip magic, skip whitespace/comments, read width, read
    // height
    size_t i = 2;
    auto skip = [&]() {
      while (i < size) {
        if (isspace(data[i])) {
          i++;
          continue;
        }
        if (data[i] == '#') {
          while (i < size && data[i] != '\n' && data[i] != '\r')
            i++;
          continue;
        }
        break;
      }
    };
    auto readInt = [&]() -> int {
      skip();
      int val = 0;
      bool found = false;
      while (i < size && isdigit(data[i])) {
        val = val * 10 + (data[i] - '0');
        i++;
        found = true;
      }
      return found ? val : -1;
    };

    // P7 (PAM) has diff header: "WIDTH 123\nHEIGHT 456\n..."
    if (data[1] == '7') {
      // Robust Parsing for PAM Header
      // Use simple buffer scan to avoid stream overhead issues
      const char *p = (const char *)data + 2; // Skip P7
      const char *end =
          (const char *)data + std::min(size, (size_t)4096); // Check first 4KB

      auto nextToken = [&](std::string &outToken) -> bool {
        outToken.clear();
        // Skip non-graphical
        while (p < end && (unsigned char)*p <= 32)
          p++;
        // Skip comments
        while (p < end && *p == '#') {
          while (p < end && *p != '\n' && *p != '\r')
            p++;
          while (p < end && (unsigned char)*p <= 32)
            p++;
        }
        if (p >= end)
          return false;

        // Read token
        while (p < end && (unsigned char)*p > 32) {
          outToken += *p++;
        }
        return !outToken.empty();
      };

      int w = 0, h = 0;
      std::string tok;
      while (nextToken(tok)) {
        if (tok == "WIDTH") {
          std::string val;
          if (nextToken(val))
            w = std::atoi(val.c_str());
        } else if (tok == "HEIGHT") {
          std::string val;
          if (nextToken(val))
            h = std::atoi(val.c_str());
        } else if (tok == "ENDHDR") {
          break;
        }
      }

      if (w > 0 && h > 0) {
        pInfo->width = w;
        pInfo->height = h;
        return S_OK;
      }
    } else {
      // P1-P6: width height maxval(for some)
      int w = readInt();
      int h = readInt();
      if (w > 0 && h > 0) {
        pInfo->width = w;
        pInfo->height = h;
        return S_OK;
      }
    }
    // If parsing fails, E_FAIL (will fall back to slow load if configured, or
    // fail)
  }

  // --- [v9.9] QOI (Quite OK Image) ---
  // Magic: "qoif", W at 4-7 (BE), H at 8-11 (BE)
  if (size >= 14 && data[0] == 'q' && data[1] == 'o' && data[2] == 'i' &&
      data[3] == 'f') {
    pInfo->format = L"QOI";
    pInfo->width = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) |
                   ((uint32_t)data[6] << 8) | data[7];
    pInfo->height = ((uint32_t)data[8] << 24) | ((uint32_t)data[9] << 16) |
                    ((uint32_t)data[10] << 8) | data[11];
    pInfo->channels = data[12]; // 3=RGB, 4=RGBA
    pInfo->bitDepth = 8;
    return S_OK;
  }

  // --- [v9.9] PSD/PSB (Photoshop) ---
  // Signature: "8BPS", Version: 1=PSD, 2=PSB
  if (size >= 26 && data[0] == '8' && data[1] == 'B' && data[2] == 'P' &&
      data[3] == 'S') {
    const uint16_t version = (static_cast<uint16_t>(data[4]) << 8) | data[5];
    if (version == 1 || version == 2) {
      // Keep format as PSD for existing dispatch thresholds.
      pInfo->format = L"PSD";
      pInfo->channels = (static_cast<uint16_t>(data[12]) << 8) | data[13];
      pInfo->height = ((uint32_t)data[14] << 24) | ((uint32_t)data[15] << 16) |
                      ((uint32_t)data[16] << 8) | data[17];
      pInfo->width = ((uint32_t)data[18] << 24) | ((uint32_t)data[19] << 16) |
                     ((uint32_t)data[20] << 8) | data[21];
      pInfo->bitDepth = (static_cast<uint16_t>(data[22]) << 8) | data[23];
      pInfo->hasAlpha = (pInfo->channels >= 4);
      return S_OK;
    }
  }

  // --- [v9.9] HDR (Radiance RGBE) ---
  // Magic: "#?RADIANCE" or "#?RGBE", dimensions in ASCII header "-Y H +X W"
  if (size >= 11 && data[0] == '#' && data[1] == '?') {
    pInfo->format = L"HDR";
    // Search for resolution string in first 4KB
    std::string header((const char *)data, std::min(size, (size_t)4096));
    size_t resPos = header.find("-Y ");
    if (resPos != std::string::npos) {
      int h = 0, w = 0;
      if (sscanf_s(header.c_str() + resPos, "-Y %d +X %d", &h, &w) == 2 ||
          sscanf_s(header.c_str() + resPos, "-Y %d -X %d", &h, &w) == 2) {
        pInfo->height = h;
        pInfo->width = w;
        pInfo->bitDepth = 32; // RGBE is 32-bit float equivalent
        return S_OK;
      }
    }
    // Alternate format: "+Y H +X W"
    resPos = header.find("+Y ");
    if (resPos != std::string::npos) {
      int h = 0, w = 0;
      if (sscanf_s(header.c_str() + resPos, "+Y %d +X %d", &h, &w) == 2) {
        pInfo->height = h;
        pInfo->width = w;
        pInfo->bitDepth = 32;
        return S_OK;
      }
    }
    // Parsing failed, return format only
    return S_OK;
  }

  // --- [v9.9] ICO (Icon) ---
  // Magic: 00 00 01 00, ICONDIRENTRY at offset 6, use largest entry
  if (size >= 22 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01 &&
      data[3] == 0x00) {
    pInfo->format = L"ICO";
    uint16_t count = data[4] | ((uint16_t)data[5] << 8);
    int maxW = 0, maxH = 0;
    for (uint16_t i = 0; i < count && (6 + i * 16 + 4) <= size; ++i) {
      size_t off = 6 + i * 16;
      int w = data[off];     // 0 means 256
      int h = data[off + 1]; // 0 means 256
      if (w == 0)
        w = 256;
      if (h == 0)
        h = 256;
      if (w > maxW) {
        maxW = w;
        maxH = h;
      }
    }
    pInfo->width = maxW;
    pInfo->height = maxH;
    return S_OK;
  }

  // --- ANI (Animated Windows Cursor) ---
  if (QuickView::AniDecoder::IsAniMagic(data, size)) {
    pInfo->format = L"ANI";
    uint32_t w = 0, h = 0, steps = 0;
    if (QuickView::AniDecoder::ProbeHeader(data, size, w, h, steps)) {
      pInfo->width = static_cast<int>(w);
      pInfo->height = static_cast<int>(h);
      pInfo->bitDepth = 32;
    }
    return S_OK;
  }

  // --- EPS (Encapsulated PostScript Embedded Preview) ---
  if (QuickView::EpsPreview::IsEpsMagic(data, size)) {
    pInfo->format = L"EPS";
    QuickView::EpsPreview::ExtractedPreview epsPrev;
    if (QuickView::EpsPreview::ExtractPreview(data, size, epsPrev) &&
        epsPrev.kind == QuickView::EpsPreview::PreviewKind::Epsi) {
      pInfo->width = static_cast<int>(epsPrev.epsiWidth);
      pInfo->height = static_cast<int>(epsPrev.epsiHeight);
      pInfo->bitDepth = static_cast<int>(epsPrev.epsiDepth);
    }
    return S_OK;
  }

  // --- RAW ---
  // Fast Pass skips LibRaw (too slow ~10ms).
  // Let WIC or Full Loader handle it.

  // --- [v9.9] TIFF Dimension Extraction (Fast IFD Parse) ---
  // TIFF magic: II (49 49 2A 00) or MM (4D 4D 00 2A)
  bool isTiffLE = (size >= 8 && data[0] == 0x49 && data[1] == 0x49 &&
                   data[2] == 0x2A && data[3] == 0x00);
  bool isTiffBE = (size >= 8 && data[0] == 0x4D && data[1] == 0x4D &&
                   data[2] == 0x00 && data[3] == 0x2A);

  if (isTiffLE || isTiffBE) {
    pInfo->format = L"TIFF";

    auto read16 = [&](size_t off) -> uint16_t {
      if (off + 2 > size)
        return 0;
      if (isTiffLE)
        return data[off] | ((uint16_t)data[off + 1] << 8);
      else
        return ((uint16_t)data[off] << 8) | data[off + 1];
    };

    auto read32 = [&](size_t off) -> uint32_t {
      if (off + 4 > size)
        return 0;
      if (isTiffLE)
        return data[off] | ((uint32_t)data[off + 1] << 8) |
               ((uint32_t)data[off + 2] << 16) |
               ((uint32_t)data[off + 3] << 24);
      else
        return ((uint32_t)data[off] << 24) | ((uint32_t)data[off + 1] << 16) |
               ((uint32_t)data[off + 2] << 8) | data[off + 3];
    };

    // Read IFD0 offset (at byte 4-7)
    uint32_t ifdOffset = read32(4);
    if (ifdOffset > 0) {
      int w = 0, h = 0;
      bool readSuccess = false;

      if (ifdOffset + 2 < size) {
        uint16_t numEntries = read16(ifdOffset);
        for (uint16_t i = 0; i < numEntries && (ifdOffset + 2 + i * 12 + 12) <= size; ++i) {
          size_t entryOff = ifdOffset + 2 + i * 12;
          uint16_t tag = read16(entryOff);
          uint16_t type = read16(entryOff + 2);
          uint32_t count = read32(entryOff + 4);

          uint32_t val = 0;
          if (type == 3 && count == 1) val = read16(entryOff + 8);
          else if (type == 4 && count == 1) val = read32(entryOff + 8);

          if (tag == 256) w = (int)val;
          if (tag == 257) h = (int)val;
          if (w > 0 && h > 0) break;
        }
        readSuccess = true;
      } else {
        // IFD is outside the 64KB chunk. We must open the file and read it.
        FILE* f = nullptr;
        if (filePath && _wfopen_s(&f, filePath, L"rb") == 0 && f != nullptr) {
          _fseeki64(f, ifdOffset, SEEK_SET);
          uint8_t countBuf[2];
          if (fread(countBuf, 1, 2, f) == 2) {
            uint16_t numEntries = isTiffLE ? (countBuf[0] | ((uint16_t)countBuf[1] << 8)) : (((uint16_t)countBuf[0] << 8) | countBuf[1]);
            size_t toRead = static_cast<size_t>(numEntries) * 12;
            // Guard against insane numEntries to prevent OOM
            if (toRead > 0 && toRead < 1024 * 1024) {
              std::vector<uint8_t> ifdBuf(toRead);
              if (fread(ifdBuf.data(), 1, toRead, f) == toRead) {
                readSuccess = true;
                auto read16_ifd = [&](size_t off) -> uint16_t {
                  if (off + 2 > ifdBuf.size()) return 0;
                  return isTiffLE ? (ifdBuf[off] | ((uint16_t)ifdBuf[off + 1] << 8)) : (((uint16_t)ifdBuf[off] << 8) | ifdBuf[off + 1]);
                };
                auto read32_ifd = [&](size_t off) -> uint32_t {
                  if (off + 4 > ifdBuf.size()) return 0;
                  return isTiffLE ? (ifdBuf[off] | ((uint32_t)ifdBuf[off + 1] << 8) | ((uint32_t)ifdBuf[off + 2] << 16) | ((uint32_t)ifdBuf[off + 3] << 24)) :
                                    (((uint32_t)ifdBuf[off] << 24) | ((uint32_t)ifdBuf[off + 1] << 16) | ((uint32_t)ifdBuf[off + 2] << 8) | ifdBuf[off + 3]);
                };

                for (uint16_t i = 0; i < numEntries; ++i) {
                  size_t entryOff = i * 12;
                  if (entryOff + 12 > ifdBuf.size()) break;
                  uint16_t tag = read16_ifd(entryOff);
                  uint16_t type = read16_ifd(entryOff + 2);
                  uint32_t count = read32_ifd(entryOff + 4);

                  uint32_t val = 0;
                  if (type == 3 && count == 1) val = read16_ifd(entryOff + 8);
                  else if (type == 4 && count == 1) val = read32_ifd(entryOff + 8);

                  if (tag == 256) w = (int)val;
                  if (tag == 257) h = (int)val;
                  if (w > 0 && h > 0) break;
                }
              }
            }
          }
          fclose(f);
        }
      }

      if (readSuccess && w > 0 && h > 0) {
        pInfo->width = w;
        pInfo->height = h;
        return S_OK;
      }
    }
    // [Fix] If parsing fails (e.g. IFD is past 64KB), return S_OK with format
    // set to prevent caller from rejecting the entire file. WIC/HeavyLane will
    // figure out dimensions later.
    return S_OK;
  }

  // --- [v9.9] EXR Dimension Extraction (Fast Header Parse) ---
  // EXR magic: 0x76 0x2F 0x31 0x01
  if (size >= 8 && data[0] == 0x76 && data[1] == 0x2F && data[2] == 0x31 &&
      data[3] == 0x01) {
    pInfo->format = L"EXR";
    int w = 0, h = 0;
    if (TinyExrLoader::GetEXRDimensionsFromMemory(data, size, &w, &h)) {
      pInfo->width = w;
      pInfo->height = h;
      pInfo->bitDepth = 16; // EXR typically uses float16/32
      return S_OK;
    }
    // If header parse fails, return with format set but dimensions unknown
    return S_OK; // Will use 0x0, dispatch will treat as "Large"
  }

  // --- [Module B] SVG Detection & Dimensions ---
  auto TryParseSvgLength = [](const std::string &raw, float &out) -> bool {
    std::string s = raw;
    s.erase(0, s.find_first_not_of(" \t\r\n"));
    s.erase(s.find_last_not_of(" \t\r\n") == std::string::npos
                ? 0
                : s.find_last_not_of(" \t\r\n") + 1);
    if (s.empty())
      return false;

    char *endptr = nullptr;
    const float value = strtof(s.c_str(), &endptr);
    if (!endptr || endptr == s.c_str() || !std::isfinite(value))
      return false;

    while (*endptr && isspace((unsigned char)*endptr))
      ++endptr;
    std::string unit(endptr);
    std::transform(unit.begin(), unit.end(), unit.begin(),
                   [](unsigned char ch) { return (char)std::tolower(ch); });

    constexpr float kDipPerInch = 96.0f;
    if (unit.empty() || unit == "px") {
      out = value;
      return true;
    }
    if (unit == "mm") {
      out = value * (kDipPerInch / 25.4f);
      return true;
    }
    if (unit == "cm") {
      out = value * (kDipPerInch / 2.54f);
      return true;
    }
    if (unit == "in") {
      out = value * kDipPerInch;
      return true;
    }
    if (unit == "pt") {
      out = value * (kDipPerInch / 72.0f);
      return true;
    }
    if (unit == "pc") {
      out = value * (kDipPerInch / 6.0f);
      return true;
    }
    if (unit == "q") {
      out = value * (kDipPerInch / 101.6f);
      return true;
    }
    return false;
  };

  auto TryParseSvgViewBoxSize = [&](const std::string &vbStr, float &outW,
                                    float &outH) -> bool {
    if (vbStr.empty())
      return false;
    float values[4] = {};
    const char *cursor = vbStr.c_str();
    char *endptr = nullptr;
    for (int i = 0; i < 4; ++i) {
      while (*cursor && (isspace((unsigned char)*cursor) || *cursor == ','))
        ++cursor;
      if (!*cursor)
        return false;
      values[i] = strtof(cursor, &endptr);
      if (!endptr || endptr == cursor || !std::isfinite(values[i]))
        return false;
      cursor = endptr;
    }
    if (values[2] <= 0.0f || values[3] <= 0.0f)
      return false;
    outW = values[2];
    outH = values[3];
    return true;
  };

  bool isSvgExt = false;
  std::wstring pathStr = filePath ? filePath : L"";
  if (pathStr.length() > 4) {
    std::wstring ext = pathStr.substr(pathStr.length() - 4);
    if (_wcsicmp(ext.c_str(), L".svg") == 0)
      isSvgExt = true;
  }

  // Check content (XML/SVG) or extension
  if (isSvgExt ||
      (size >= 5 && data[0] == '<' && (data[1] == '?' || data[1] == 's'))) {
    pInfo->format = L"SVG";

    // Default size if parsing fails
    pInfo->width = 512;
    pInfo->height = 512;

    // Parse Dimensions (approximate from first 64KB)
    const size_t xmlProbeBytes = (std::min)(size, size_t{ 65536 });
    std::string xml(data, data + xmlProbeBytes);

    {
      float pw = 0, ph = 0;
      std::string wStr = GetSvgRootAttrVal(xml, "width");
      std::string hStr = GetSvgRootAttrVal(xml, "height");
      const bool hasLengthW = TryParseSvgLength(wStr, pw);
      const bool hasLengthH = TryParseSvgLength(hStr, ph);

      if (hasLengthW && hasLengthH && pw > 0.0f && ph > 0.0f) {
        pInfo->width = (int)std::lround(pw);
        pInfo->height = (int)std::lround(ph);
        return S_OK;
      } else {
        std::string vbStr = GetSvgRootAttrVal(xml, "viewBox");
        float vbW = 0.0f, vbH = 0.0f;
        if (TryParseSvgViewBoxSize(vbStr, vbW, vbH)) {
          pInfo->width = (int)std::lround(vbW);
          pInfo->height = (int)std::lround(vbH);
        }
      }
    }
    return S_OK;
  }

  return E_FAIL;
}
HRESULT CImageLoader::GetImageSize(LPCWSTR filePath, UINT *width,
                                   UINT *height) {
  if (!filePath || !width || !height)
    return E_INVALIDARG;
  *width = 0;
  *height = 0;

  // [Phase 6] Use fast header parsing
  ImageInfo info;
  if (SUCCEEDED(GetImageInfoFast(filePath, &info))) {
    if (info.width > 0 && info.height > 0) {
      *width = info.width;
      *height = info.height;
      return S_OK;
    }
  }

  // Fallback: WIC (legacy)
  HRESULT hr = E_FAIL;
  if (m_wicFactory) {
    ComPtr<IWICBitmapDecoder> decoder;
    hr = m_wicFactory->CreateDecoderFromFilename(
        filePath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
        &decoder);
    if (SUCCEEDED(hr)) {
      ComPtr<IWICBitmapFrameDecode> frame;
      hr = decoder->GetFrame(0, &frame);
      if (SUCCEEDED(hr)) {
        hr = frame->GetSize(width, height);
        if (SUCCEEDED(hr) && *width > 0 && *height > 0) {
          return S_OK;
        }
      }
    }
  }

  // Generic QVX Decoder Plugin fallback for single-image / Region dimension queries
  // (warms the 2-slot LRU doc cache for the upcoming decode_page / decode_region call).
  auto& pluginHost = QuickView::PluginHost::Instance();
  if (pluginHost.HasAnyDecoderPlugins()) {
    std::string pluginId = pluginHost.FindDecoderPluginForPath(filePath, QVX_DECODER_PRIORITY_OVERRIDE);
    if (pluginId.empty()) {
      pluginId = pluginHost.FindDecoderPluginForPath(filePath, QVX_DECODER_PRIORITY_FALLBACK);
    }
    if (!pluginId.empty()) {
      QuickView::PluginDecoderPageInfo pageInfo;
      if (pluginHost.QueryPluginPageInfo(pluginId, filePath, 0, pageInfo) == QVX_OK) {
        if (pageInfo.nativeWidth > 0 && pageInfo.nativeHeight > 0) {
          *width = pageInfo.nativeWidth;
          *height = pageInfo.nativeHeight;
          return S_OK;
        }
        if (pageInfo.pageWidthDip > 0.0f && pageInfo.pageHeightDip > 0.0f) {
          *width = static_cast<UINT>(std::lround(pageInfo.pageWidthDip));
          *height = static_cast<UINT>(std::lround(pageInfo.pageHeightDip));
          return S_OK;
        }
      }
    }
  }
  return FAILED(hr) ? hr : E_FAIL;
}

// ----------------------------------------------------------------------------
// Wuffs PNG Decoder (Google's memory-safe decoder)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadPngWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                   CancelPredicate checkCancel) {
  if (!filePath || !ppBitmap)
    return E_POINTER;
  std::vector<uint8_t> pngBuf;
  if (!ReadFileToVector(filePath, pngBuf))
    return E_FAIL;

  uint32_t width = 0, height = 0;
  std::pmr::vector<uint8_t> pixelData;

  if (!WuffsLoader::DecodePNG(pngBuf.data(), pngBuf.size(), &width, &height,
                              pixelData, checkCancel)) {
    return E_FAIL;
  }

  // [v4.0] Native Premul via Wuffs
  // SIMD call removed to avoid double-premul

  size_t stride = width * 4;
  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                                   (UINT)stride, (UINT)pixelData.size(),
                                   pixelData.data(), ppBitmap);
}

// ----------------------------------------------------------------------------
// Wuffs GIF Decoder (First frame only for now)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadGifWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                   CancelPredicate checkCancel) {
  if (!filePath || !ppBitmap)
    return E_POINTER;
  std::vector<uint8_t> gifBuf;
  if (!ReadFileToVector(filePath, gifBuf))
    return E_FAIL;

  uint32_t width = 0, height = 0;
  std::pmr::vector<uint8_t> pixelData;

  if (!WuffsLoader::DecodeGIF(gifBuf.data(), gifBuf.size(), &width, &height,
                              pixelData, checkCancel)) {
    return E_FAIL;
  }

  // [v4.0] Restore SIMD Premultiplication
  // [v4.0] Native Premul

  size_t stride = width * 4;
  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                                   (UINT)stride, (UINT)pixelData.size(),
                                   pixelData.data(), ppBitmap);
}

// ----------------------------------------------------------------------------
// Wuffs BMP Decoder
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadBmpWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                   CancelPredicate checkCancel) {
  if (!filePath || !ppBitmap)
    return E_POINTER;
  std::vector<uint8_t> buf;
  if (!ReadFileToVector(filePath, buf))
    return E_FAIL;

  uint32_t width = 0, height = 0;
  std::pmr::vector<uint8_t> pixelData;

  if (!WuffsLoader::DecodeBMP(buf.data(), buf.size(), &width, &height,
                              pixelData, checkCancel)) {
    return E_FAIL;
  }

  // [v4.0] Restore SIMD Premultiplication
  // [v4.0] Native Premul

  size_t stride = width * 4;
  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                                   (UINT)stride, (UINT)pixelData.size(),
                                   pixelData.data(), ppBitmap);
}

// ----------------------------------------------------------------------------
// Wuffs TGA Decoder
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadTgaWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                   CancelPredicate checkCancel) {
  if (!filePath || !ppBitmap)
    return E_POINTER;
  std::vector<uint8_t> buf;
  if (!ReadFileToVector(filePath, buf))
    return E_FAIL;

  uint32_t width = 0, height = 0;
  std::pmr::vector<uint8_t> pixelData;

  if (!WuffsLoader::DecodeTGA(buf.data(), buf.size(), &width, &height,
                              pixelData, checkCancel)) {
    return E_FAIL;
  }

  // [v4.0] Restore SIMD Premultiplication
  // [v4.0] Native Premul

  size_t stride = width * 4;
  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                                   (UINT)stride, (UINT)pixelData.size(),
                                   pixelData.data(), ppBitmap);
}

// ----------------------------------------------------------------------------
// Wuffs WBMP Decoder
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadWbmpWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                    CancelPredicate checkCancel) {
  if (!filePath || !ppBitmap)
    return E_POINTER;
  std::vector<uint8_t> buf;
  if (!ReadFileToVector(filePath, buf))
    return E_FAIL;

  uint32_t width = 0, height = 0;
  std::pmr::vector<uint8_t> pixelData;

  if (!WuffsLoader::DecodeWBMP(buf.data(), buf.size(), &width, &height,
                               pixelData, checkCancel)) {
    return E_FAIL;
  }

  // [v4.0] Restore SIMD Premultiplication
  // [v4.0] Native Premul

  size_t stride = width * 4;
  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                                   (UINT)stride, (UINT)pixelData.size(),
                                   pixelData.data(), ppBitmap);
}

// ----------------------------------------------------------------------------
// Stb Image Decoder (PSD, HDR, PIC, PNM)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadStbImage(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                   bool floatFormat, ImageMetadata *pMetadata) {
  // Read file to memory first (Solves Windows Unicode Path issues reliably)
  std::pmr::vector<uint8_t> buf(std::pmr::get_default_resource());
  if (!ReadFileToPMR(filePath, buf, {}))
    return E_FAIL;

  int width = 0, height = 0, channels = 0;
  std::pmr::vector<uint8_t> pixelData(std::pmr::get_default_resource());

  // Use Memory Loader
  if (!StbLoader::LoadImageFromMemory(buf.data(), buf.size(), &width, &height,
                                      &channels, pixelData, floatFormat)) {
    return E_FAIL;
  }

  if (pMetadata) {
    if (floatFormat) {
      pMetadata->colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
      pMetadata->colorInfo.transfer = QuickView::TransferFunction::Linear;
      pMetadata->colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
      pMetadata->colorInfo.nominalBitDepth = 16;
    } else {
      pMetadata->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
      pMetadata->colorInfo.transfer = QuickView::TransferFunction::SRGB;
      pMetadata->colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
      pMetadata->colorInfo.nominalBitDepth = 8;
    }

    if (floatFormat) {
      pMetadata->hdrMetadata.isValid = true;
      pMetadata->hdrMetadata.isHdr = true;
      pMetadata->hdrMetadata.isSceneLinear = true;
      pMetadata->hdrMetadata.transfer = QuickView::TransferFunction::Linear;
    }
  }

  if (floatFormat) {
    // HDR: Create float bitmap (128bpp RGBA Float)
    size_t stride = width * 4 * sizeof(float);
    return CreateWICBitmapFromMemory(
        width, height, GUID_WICPixelFormat128bppRGBAFloat, (UINT)stride,
        (UINT)pixelData.size(), (BYTE *)pixelData.data(), ppBitmap);
  } else {
    // Standard 8-bit RGBA
    // WIC prefers BGRA for 32bpp
    // Swap R and B
    uint8_t *p = pixelData.data();
    size_t pixelCount = (size_t)width * height;
    for (size_t i = 0; i < pixelCount; i++) {
      std::swap(p[i * 4], p[i * 4 + 2]); // Swap R and B
    }

    size_t stride = width * 4;
    return CreateWICBitmapFromMemory(
        width, height, GUID_WICPixelFormat32bppBGRA, (UINT)stride,
        (UINT)pixelData.size(), pixelData.data(), ppBitmap);
  }
}

// ----------------------------------------------------------------------------
// TinyEXR Decoder
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadTinyExrImage(LPCWSTR filePath, IWICBitmap **ppBitmap,
                                       ImageMetadata *pMetadata) {
  // Read file to memory (Solves Path and Locking issues)
  std::vector<uint8_t> buf;
  if (!ReadFileToVector(filePath, buf))
    return E_FAIL;

  int width = 0, height = 0;
  std::vector<float> pixelData;

  // Use Memory Loader
  if (!TinyExrLoader::LoadEXRFromMemory(buf.data(), buf.size(), &width, &height,
                                        pixelData)) {
    return E_FAIL;
  }

  if (pMetadata) {
    pMetadata->Width = (uint32_t)width;
    pMetadata->Height = (uint32_t)height;
    pMetadata->Format = L"EXR";
    pMetadata->FormatDetails = L"OpenEXR (Linear Float)";
    pMetadata->colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
    pMetadata->colorInfo.transfer = QuickView::TransferFunction::Linear;
    pMetadata->colorInfo.primaries =
        QuickView::ColorPrimaries::SRGB; // TinyEXR default
    pMetadata->colorInfo.nominalBitDepth =
        16; // Half or Float usually, ScRgb style

    pMetadata->hdrMetadata.isValid = true;
    pMetadata->hdrMetadata.isHdr = true;
    pMetadata->hdrMetadata.isSceneLinear = true;
    pMetadata->hdrMetadata.transfer = QuickView::TransferFunction::Linear;
    pMetadata->hdrMetadata.primaries = QuickView::ColorPrimaries::SRGB;
  }

  // TinyEXR returns RGBA floats.
  // Create WIC Bitmap (128bpp RGBA Float)
  size_t stride = width * 4 * sizeof(float);
  // Note: pixelData.size() is count of floats. Size in bytes is size() *
  // sizeof(float).
  return CreateWICBitmapFromMemory(
      width, height, GUID_WICPixelFormat128bppRGBAFloat, (UINT)stride,
      (UINT)(pixelData.size() * sizeof(float)), (BYTE *)pixelData.data(),
      ppBitmap);
}

// ----------------------------------------------------------------------------
// NanoSVG Decoder (SVG Support)
// ----------------------------------------------------------------------------
// LoadSVG removed (NanoSVG cleanup)

// ----------------------------------------------------------------------------
// Wuffs NetPBM (PAM, PBM, PGM, PPM)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadNetpbmWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap) {
  std::vector<uint8_t> buf;
  if (!ReadFileToVector(filePath, buf))
    return E_FAIL;

  uint32_t width = 0, height = 0;
  std::pmr::vector<uint8_t> pixelData;

  if (!WuffsLoader::DecodeNetpbm(buf.data(), buf.size(), &width, &height,
                                 pixelData)) {
    return E_FAIL;
  }

  // [v4.0] Restore SIMD Premultiplication
  // [v4.0] Native Premul

  size_t stride = width * 4;
  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                                   (UINT)stride, (UINT)(stride * height),
                                   pixelData.data(), ppBitmap);
}

// ----------------------------------------------------------------------------
// Wuffs QOI (Quite OK Image)
// ----------------------------------------------------------------------------
HRESULT CImageLoader::LoadQoiWuffs(LPCWSTR filePath, IWICBitmap **ppBitmap) {
  std::vector<uint8_t> buf;
  if (!ReadFileToVector(filePath, buf))
    return E_FAIL;

  uint32_t width = 0, height = 0;
  std::pmr::vector<uint8_t> pixelData;

  if (!WuffsLoader::DecodeQOI(buf.data(), buf.size(), &width, &height,
                              pixelData)) {
    return E_FAIL;
  }

  // [v4.0] Restore SIMD Premultiplication
  // [v4.0] Native Premul

  size_t stride = width * 4;
  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                                   (UINT)stride, (UINT)(stride * height),
                                   pixelData.data(), ppBitmap);
}

// ----------------------------------------------------------------------------
// Custom PCX Decoder (Since stb_image lacks support)
// ----------------------------------------------------------------------------
#pragma pack(push, 1)
struct PCXHeader {
  uint8_t manufacturer; // 0x0A
  uint8_t version;
  uint8_t encoding; // 1 = RLE
  uint8_t bitsPerPixel;
  uint16_t xmin, ymin, xmax, ymax;
  uint16_t hDpi, vDpi;
  uint8_t palette[48];
  uint8_t reserved;
  uint8_t colorPlanes;
  uint16_t bytesPerLine;
  uint16_t paletteType;
  uint16_t hScreenSize, vScreenSize;
  uint8_t filler[54];
};
#pragma pack(pop)

HRESULT CImageLoader::LoadPCX(LPCWSTR filePath, IWICBitmap **ppBitmap) {
  std::vector<uint8_t> data;
  if (!ReadFileToVector(filePath, data))
    return E_FAIL;

  if (data.size() < sizeof(PCXHeader))
    return E_FAIL;

  const PCXHeader *header = (const PCXHeader *)data.data();
  if (header->manufacturer != 0x0A)
    return E_FAIL;
  if (header->encoding != 1)
    return E_FAIL; // Only RLE supported

  int width = header->xmax - header->xmin + 1;
  int height = header->ymax - header->ymin + 1;
  if (width <= 0 || height <= 0)
    return E_FAIL;
  if (width > 32768 || height > 32768)
    return E_FAIL;

  // Decode RLE
  size_t scanlineBytes = header->bytesPerLine * header->colorPlanes;
  std::vector<uint8_t> decodedBytes(scanlineBytes * height);
  uint8_t *dst = decodedBytes.data();
  uint8_t *dstEnd = dst + decodedBytes.size();

  const uint8_t *ptr = data.data() + 128;
  const uint8_t *end = data.data() + data.size();

  while (dst < dstEnd && ptr < end) {
    uint8_t byte = *ptr++;
    if ((byte & 0xC0) == 0xC0) {
      uint8_t count = byte & 0x3F;
      if (ptr >= end)
        break;
      uint8_t val = *ptr++;
      if (dst + count > dstEnd)
        count = (uint8_t)(dstEnd - dst);
      memset(dst, val, count);
      dst += count;
    } else {
      *dst++ = byte;
    }
  }

  // Convert to RGBA
  std::vector<uint8_t> rgba(width * height * 4);

  if (header->colorPlanes == 3 && header->bitsPerPixel == 8) {
    // 24-bit RGB
    for (int y = 0; y < height; y++) {
      uint8_t *rowSrc = decodedBytes.data() + y * scanlineBytes;
      uint8_t *rSrc = rowSrc;
      uint8_t *gSrc = rowSrc + header->bytesPerLine;
      uint8_t *bSrc = rowSrc + header->bytesPerLine * 2;
      uint8_t *dstRow = rgba.data() + y * width * 4;

      for (int x = 0; x < width; x++) {
        if (x < header->bytesPerLine) {
          dstRow[x * 4 + 0] = rSrc[x];
          dstRow[x * 4 + 1] = gSrc[x];
          dstRow[x * 4 + 2] = bSrc[x];
          dstRow[x * 4 + 3] = 255;
        }
      }
    }
  } else if (header->colorPlanes == 1 && header->bitsPerPixel == 8) {
    // 256 color palette (at end of file)
    if (data.size() < 769)
      return E_FAIL;
    const uint8_t *palPtr = data.data() + data.size() - 768;

    for (int y = 0; y < height; y++) {
      uint8_t *rowSrc = decodedBytes.data() + y * scanlineBytes;
      uint8_t *dstRow = rgba.data() + y * width * 4;
      for (int x = 0; x < width; x++) {
        if (x < header->bytesPerLine) {
          uint8_t idx = rowSrc[x];
          dstRow[x * 4 + 0] = palPtr[idx * 3 + 0];
          dstRow[x * 4 + 1] = palPtr[idx * 3 + 1];
          dstRow[x * 4 + 2] = palPtr[idx * 3 + 2];
          dstRow[x * 4 + 3] = 255;
        }
      }
    }
  } else {
    return E_FAIL; // Unsupported format
  }

  return CreateWICBitmapFromMemory(width, height, GUID_WICPixelFormat32bppRGBA,
                                   width * 4, width * height * 4, rgba.data(),
                                   ppBitmap);
}

// ----------------------------------------------------------------------------
// Metadata Implementation
// ----------------------------------------------------------------------------

#include <cmath>
#include <propsys.h>
#include <propvarutil.h>

#pragma comment(lib, "propsys.lib")

template <bool IsSigned> static double DecodeRationalT(unsigned __int64 val) {
  if constexpr (IsSigned) {
    int32_t num = (int32_t)(val & 0xFFFFFFFF);
    int32_t den = (int32_t)(val >> 32);
    if (den == 0)
      return 0.0;
    return (double)num / (double)den;
  } else {
    uint32_t num = (uint32_t)(val & 0xFFFFFFFF);
    uint32_t den = (uint32_t)(val >> 32);
    if (den == 0)
      return 0.0;
    return (double)num / (double)den;
  }
}

template <bool IsSigned>
static HRESULT GetMetadataRationalT(IWICMetadataQueryReader *reader,
                                    LPCWSTR query, double *out) {
  if (!reader || !out)
    return E_INVALIDARG;
  PROPVARIANT val;
  PropVariantInit(&val);
  HRESULT hr = reader->GetMetadataByName(query, &val);
  if (SUCCEEDED(hr)) {
    if (val.vt == VT_UI8) {
      *out = DecodeRationalT<IsSigned>(val.uhVal.QuadPart);
    } else if (val.vt == VT_I8) {
      *out = DecodeRationalT<IsSigned>((unsigned __int64)val.hVal.QuadPart);
    } else if (val.vt == VT_I4) {
      *out = (double)val.lVal;
    } else if (val.vt == VT_R8) {
      *out = val.dblVal;
    } else if constexpr (!IsSigned) {
      PropVariantToDouble(val, out);
    } else {
      hr = E_FAIL;
    }
    PropVariantClear(&val);
  }
  return hr;
}

static HRESULT GetMetadataRational(IWICMetadataQueryReader *reader,
                                   LPCWSTR query, double *out) {
  return GetMetadataRationalT<false>(reader, query, out);
}

static HRESULT GetMetadataSignedRational(IWICMetadataQueryReader *reader,
                                         LPCWSTR query, double *out) {
  return GetMetadataRationalT<true>(reader, query, out);
}

static HRESULT GetMetadataGPS(IWICMetadataQueryReader *reader,
                              LPCWSTR coordQuery, LPCWSTR refQuery,
                              double *outVal) {
  if (!reader || !outVal)
    return E_INVALIDARG;

  // 1. Read Reference (N/S/E/W)
  WCHAR refBuf[16] = {};
  PROPVARIANT varRef;
  PropVariantInit(&varRef);
  if (SUCCEEDED(reader->GetMetadataByName(refQuery, &varRef))) {
    PropVariantToString(varRef, refBuf, 16);
    PropVariantClear(&varRef);
  }

  // 2. Read Coordinate (Vector of 3 UI8s)
  PROPVARIANT varCoord;
  PropVariantInit(&varCoord);
  HRESULT hr = reader->GetMetadataByName(coordQuery, &varCoord);
  if (FAILED(hr))
    return hr;

  double result = 0.0;

  if (varCoord.vt == (VT_UI8 | VT_VECTOR)) {
    if (varCoord.cauh.cElems == 3) {
      double deg = DecodeRationalT<false>(varCoord.cauh.pElems[0].QuadPart);
      double min = DecodeRationalT<false>(varCoord.cauh.pElems[1].QuadPart);
      double sec = DecodeRationalT<false>(varCoord.cauh.pElems[2].QuadPart);
      result = deg + min / 60.0 + sec / 3600.0;
    }
  }
  PropVariantClear(&varCoord);

  // Apply Ref (S or W means negative)
  if (refBuf[0] == 'S' || refBuf[0] == 's' || refBuf[0] == 'W' ||
      refBuf[0] == 'w') {
    result = -result;
  }

  *outVal = result;
  return S_OK;
}

// [RAW+JPEG Pairing] Capture-time fallback reader for everything easyexif
// (JPEG-only) cannot parse. Dispatches by classification: RAW via a LibRaw
// metadata parse (open_file only, no unpack -- a few ms), anything else
// (HEIF, XMP-only JPEG) via a WIC metadata-only query (the same query paths
// PopulateExifFromQueryReader uses). Registered into FileNavigator at
// startup; it lives here because the unit-test binary links FileNavigator
// without LibRaw/WIC. Returns 0 when unavailable.
int64_t ReadCaptureTimeFallback(const wchar_t *filePath) {
  if (!filePath)
    return 0;

  if (QuickView::IsRawPath(filePath)) {
    // Allocate LibRaw on heap to avoid ~750 KB stack frame overflow
    std::unique_ptr<LibRaw> rawPtr(new (std::nothrow) LibRaw());
    if (!rawPtr)
      return 0;
    LibRaw &RawProcessor = *rawPtr;

#ifdef _WIN32
    if (RawProcessor.open_file(filePath) != LIBRAW_SUCCESS)
      return 0;
#else
    std::string pathUtf8;
    int len = WideCharToMultiByte(CP_UTF8, 0, filePath, -1, NULL, 0, NULL, NULL);
    if (len <= 0)
      return 0;
    pathUtf8.resize(len);
    WideCharToMultiByte(CP_UTF8, 0, filePath, -1, &pathUtf8[0], len, NULL, NULL);
    pathUtf8.pop_back();

    if (RawProcessor.open_file(pathUtf8.c_str()) != LIBRAW_SUCCESS)
      return 0;
#endif
    return (int64_t)RawProcessor.imgdata.other.timestamp;
  }

  // WIC metadata-only read. The verification thread owns no COM apartment,
  // so initialize one locally; scope the COM objects so they release first.
  const HRESULT coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  int64_t result = 0;
  {
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICMetadataQueryReader> reader;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                   CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateDecoderFromFilename(
            filePath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
            &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) &&
        SUCCEEDED(frame->GetMetadataQueryReader(&reader))) {
      static const wchar_t *kDateQueries[] = {
          L"/app1/ifd/exif/{ushort=36867}", L"/ifd/exif/{ushort=36867}",
          L"/xmp/exif:DateTimeOriginal",    L"/app1/ifd/{ushort=306}",
          L"/ifd/{ushort=306}",             L"/xmp/tiff:DateTime",
          L"/xmp/xmp:CreateDate"};
      for (const auto *query : kDateQueries) {
        PROPVARIANT var;
        PropVariantInit(&var);
        if (FAILED(reader->GetMetadataByName(query, &var)))
          continue;
        std::string dateStr;
        if (var.vt == VT_LPSTR && var.pszVal) {
          dateStr = var.pszVal;
        } else if ((var.vt == VT_LPWSTR && var.pwszVal) ||
                   (var.vt == VT_BSTR && var.bstrVal)) {
          // EXIF timestamps are ASCII digits/colons; narrow directly
          const wchar_t *w = (var.vt == VT_LPWSTR) ? var.pwszVal : var.bstrVal;
          for (; *w; ++w)
            dateStr.push_back((char)(*w & 0x7F));
        }
        PropVariantClear(&var);
        if (!dateStr.empty()) {
          result = FileNavigator::ParseExifDateTime(dateStr);
          if (result != 0)
            break;
        }
      }
    }
  }
  if (SUCCEEDED(coInit))
    CoUninitialize();
  return result;
}

// [v5.1] LibRaw Metadata Helper
static HRESULT ReadMetadataLibRaw(LPCWSTR filePath,
                                  CImageLoader::ImageMetadata *pMetadata,
                                  bool markAsRawHdr = true) {
  if (!pMetadata)
    return E_INVALIDARG;

  // Use LibRaw to extract ISO, Shutter, etc. fast.
  // Allocate LibRaw on heap to avoid ~750 KB stack frame overflow
  std::unique_ptr<LibRaw> rawPtr(new (std::nothrow) LibRaw());
  if (!rawPtr)
    return E_OUTOFMEMORY;
  LibRaw &RawProcessor = *rawPtr;

#ifdef _WIN32
  if (RawProcessor.open_file(filePath) != LIBRAW_SUCCESS)
    return E_FAIL;
#else
  // Conversion helper for LibRaw::open_file
  std::string pathUtf8;
  {
    int len =
        WideCharToMultiByte(CP_UTF8, 0, filePath, -1, NULL, 0, NULL, NULL);
    if (len > 0) {
      pathUtf8.resize(len);
      WideCharToMultiByte(CP_UTF8, 0, filePath, -1, &pathUtf8[0], len, NULL,
                          NULL);
      pathUtf8.pop_back(); // Remove null terminator from string size
    }
  }

  if (RawProcessor.open_file(pathUtf8.c_str()) != LIBRAW_SUCCESS)
    return E_FAIL;
#endif

  // [v5.8] Dimensions
  if (RawProcessor.imgdata.sizes.width > 0 &&
      RawProcessor.imgdata.sizes.height > 0) {
    pMetadata->Width = RawProcessor.imgdata.sizes.width;
    pMetadata->Height = RawProcessor.imgdata.sizes.height;
  }

  // ISO
  if (RawProcessor.imgdata.other.iso_speed > 0) {
    pMetadata->ISO = std::to_wstring((int)RawProcessor.imgdata.other.iso_speed);
  }

  // Shutter (Aperture/Shutter in 'other')
  if (RawProcessor.imgdata.other.shutter > 0.0f) {
    float s = RawProcessor.imgdata.other.shutter;
    wchar_t buf[32];
    if (s >= 1.0f)
      swprintf_s(buf, L"%.1fs", s);
    else
      swprintf_s(buf, L"1/%.0fs", 1.0f / s);
    pMetadata->Shutter = buf;
  }

  // Aperture
  if (RawProcessor.imgdata.other.aperture > 0.0f) {
    wchar_t buf[32];
    swprintf_s(buf, L"f/%.1f", RawProcessor.imgdata.other.aperture);
    pMetadata->Aperture = buf;
  }

  // Focal Length
  if (RawProcessor.imgdata.other.focal_len > 0.0f) {
    wchar_t buf[32];
    swprintf_s(buf, L"%.0fmm", RawProcessor.imgdata.other.focal_len);
    pMetadata->Focal = buf;
  }

  // Date
  if (RawProcessor.imgdata.other.timestamp > 0) {
    time_t t = RawProcessor.imgdata.other.timestamp;
    tm tmBuf;
    localtime_s(&tmBuf, &t);
    wchar_t buf[64];
    swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d",
               tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday,
               tmBuf.tm_hour, tmBuf.tm_min);
    pMetadata->Date = buf;
  }

  // Model
  if (RawProcessor.imgdata.idata.model[0] != 0) {
    std::string model = RawProcessor.imgdata.idata.model;
    pMetadata->Model = std::wstring(model.begin(), model.end());
  }

  // Make
  if (RawProcessor.imgdata.idata.make[0] != 0) {
    std::string make = RawProcessor.imgdata.idata.make;
    pMetadata->Make = std::wstring(make.begin(), make.end());
  }

  // [v5.2] Lens Model
  if (RawProcessor.imgdata.lens.Lens[0] != 0) {
    std::string lens = RawProcessor.imgdata.lens.Lens;
    pMetadata->Lens = std::wstring(lens.begin(), lens.end());
  }

  // Software / Firmware
  if (pMetadata->Software.empty() && RawProcessor.imgdata.idata.software[0] != 0) {
    const char *swPtr = RawProcessor.imgdata.idata.software;
    size_t swLen = 0;
    while (swLen < sizeof(RawProcessor.imgdata.idata.software) && swPtr[swLen] != '\0')
      ++swLen;
    pMetadata->Software.assign(swPtr, swPtr + swLen);
  }

  // Metering Mode
  if (pMetadata->MeteringMode.empty()) {
    switch (RawProcessor.imgdata.shootinginfo.MeteringMode) {
    case 1: pMetadata->MeteringMode = L"Average"; break;
    case 2: pMetadata->MeteringMode = L"Center Weighted"; break;
    case 3: pMetadata->MeteringMode = L"Spot"; break;
    case 4: pMetadata->MeteringMode = L"MultiSpot"; break;
    case 5: pMetadata->MeteringMode = L"Pattern"; break;
    case 6: pMetadata->MeteringMode = L"Partial"; break;
    case 255: pMetadata->MeteringMode = L"Other"; break;
    default: break;
    }
  }

  // Exposure Program
  if (pMetadata->ExposureProgram.empty()) {
    switch (RawProcessor.imgdata.shootinginfo.ExposureProgram) {
    case 1: pMetadata->ExposureProgram = L"Manual"; break;
    case 2: pMetadata->ExposureProgram = L"Normal"; break;
    case 3: pMetadata->ExposureProgram = L"Aperture Priority"; break;
    case 4: pMetadata->ExposureProgram = L"Shutter Priority"; break;
    case 5: pMetadata->ExposureProgram = L"Creative"; break;
    case 6: pMetadata->ExposureProgram = L"Action"; break;
    case 7: pMetadata->ExposureProgram = L"Portrait"; break;
    case 8: pMetadata->ExposureProgram = L"Landscape"; break;
    default: break;
    }
  }

  // Color Space
  if (pMetadata->ColorSpace.empty()) {
    switch (RawProcessor.imgdata.makernotes.common.ColorSpace) {
    case 1: pMetadata->ColorSpace = L"sRGB"; break;
    case 2: pMetadata->ColorSpace = L"Adobe RGB"; break;
    case 65535: pMetadata->ColorSpace = L"Uncalibrated"; break;
    default: break;
    }
  }

  // GPS
  if (!pMetadata->HasGPS) {
    const auto &gps = RawProcessor.imgdata.other.parsed_gps;
    if (gps.gpsparsed != 0) {
      double lat = static_cast<double>(gps.latitude[0]) +
                   static_cast<double>(gps.latitude[1]) / 60.0 +
                   static_cast<double>(gps.latitude[2]) / 3600.0;
      if (gps.latref == 'S' || gps.latref == 's')
        lat = -lat;
      double lon = static_cast<double>(gps.longitude[0]) +
                   static_cast<double>(gps.longitude[1]) / 60.0 +
                   static_cast<double>(gps.longitude[2]) / 3600.0;
      if (gps.longref == 'W' || gps.longref == 'w')
        lon = -lon;
      if (lat != 0.0 || lon != 0.0) {
        pMetadata->HasGPS = true;
        pMetadata->Latitude = lat;
        pMetadata->Longitude = lon;
        pMetadata->Altitude = (gps.altref == 1)
                                  ? -static_cast<double>(gps.altitude)
                                  : static_cast<double>(gps.altitude);
      }
    }
  }

  if (markAsRawHdr) {
    // [HDR] RAW files are inherently high dynamic range and scene-linear
    pMetadata->colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
    pMetadata->colorInfo.transfer = QuickView::TransferFunction::Linear;
    pMetadata->colorInfo.nominalBitDepth = 14; // Typical RAW bit depth
    pMetadata->hdrMetadata.isValid = true;
    pMetadata->hdrMetadata.isHdr = true;
    pMetadata->hdrMetadata.isSceneLinear = true;
    pMetadata->hdrMetadata.transfer = QuickView::TransferFunction::Linear;
  }

  return S_OK;
}

// [v5.1] Metadata Dispatcher
// [v5.3] Shared EXIF Extraction logic for WIC (File & Memory)
static void
PopulateExifFromQueryReader(IWICMetadataQueryReader *reader,
                            CImageLoader::ImageMetadata *pMetadata) {
  if (!reader || !pMetadata)
    return;

  PROPVARIANT var;
  PropVariantInit(&var);

  // Helper to try multiple paths
  auto TryGetText = [&](const std::initializer_list<const wchar_t *> &queries,
                        std::wstring &target, bool force = false) {
    if (!target.empty() && !force)
      return;
    for (const auto &q : queries) {
      if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
        if (var.vt == VT_LPSTR && var.pszVal) {
          std::string s = var.pszVal;
          target = std::wstring(s.begin(), s.end());
        } else if (var.vt == VT_LPWSTR && var.pwszVal) {
          target = var.pwszVal;
        } else if (var.vt == VT_BSTR && var.bstrVal) {
          target = var.bstrVal;
        }
        PropVariantClear(&var);
        if (!target.empty())
          break;
      }
    }
  };

  // Make - Try standard EXIF, TIFF, XMP, and root fallbacks
  TryGetText({L"/app1/ifd/{ushort=271}", L"/ifd/{ushort=271}",
              L"/xmp/tiff:Make", L"/{ushort=271}"},
             pMetadata->Make);

  // Model
  TryGetText({L"/app1/ifd/{ushort=272}", L"/ifd/{ushort=272}",
              L"/xmp/tiff:Model", L"/xmp/exif:Model", L"/{ushort=272}"},
             pMetadata->Model);

  // Date (DateTimeOriginal 36867 or DateTime 306)
  // Date (DateTimeOriginal 36867 or DateTime 306) -> FORCE OVERWRITE
  TryGetText({L"/app1/ifd/exif/{ushort=36867}", L"/ifd/exif/{ushort=36867}",
              L"/xmp/exif:DateTimeOriginal", L"/app1/ifd/{ushort=306}",
              L"/ifd/{ushort=306}", L"/xmp/tiff:DateTime",
              L"/xmp/xmp:CreateDate"},
             pMetadata->Date, true);

  // Software
  TryGetText({L"/app1/ifd/{ushort=305}", L"/ifd/{ushort=305}",
              L"/xmp/tiff:Software", L"/xmp/xmp:CreatorTool"},
             pMetadata->Software);

  // ISO
  if (pMetadata->ISO.empty()) {
    const wchar_t *queries[] = {L"/app1/ifd/exif/{ushort=34855}",
                                L"/ifd/exif/{ushort=34855}",
                                L"/xmp/exif:ISOSpeedRatings/xmpSeq:li"};
    for (const auto &q : queries)
      if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
        if (var.vt == VT_UI2)
          pMetadata->ISO = std::to_wstring(var.uiVal);
        else if (var.vt == VT_UI4)
          pMetadata->ISO = std::to_wstring(var.ulVal);
        else if (var.vt == VT_LPSTR && var.pszVal) {
          // XMP often returns string
          std::string s = var.pszVal;
          pMetadata->ISO = std::wstring(s.begin(), s.end());
        } else if (var.vt == VT_LPWSTR && var.pwszVal) {
          pMetadata->ISO = var.pwszVal;
        }
        PropVariantClear(&var);
        break;
      }
  }

  // Shutter (ExposureTime)
  if (pMetadata->Shutter.empty()) {
    double val = 0;
    const wchar_t *queries[] = {L"/app1/ifd/exif/{ushort=33434}",
                                L"/ifd/exif/{ushort=33434}"};
    for (const auto &q : queries)
      if (SUCCEEDED(GetMetadataRational(reader, q, &val))) {
        wchar_t buf[32];
        if (val >= 1.0)
          swprintf_s(buf, L"%.1fs", val);
        else
          swprintf_s(buf, L"1/%.0fs", 1.0 / val);
        pMetadata->Shutter = buf;
        break;
      }
  }

  // Aperture (FNumber)
  if (pMetadata->Aperture.empty()) {
    double val = 0;
    const wchar_t *queries[] = {L"/app1/ifd/exif/{ushort=33437}",
                                L"/ifd/exif/{ushort=33437}"};
    for (const auto &q : queries)
      if (SUCCEEDED(GetMetadataRational(reader, q, &val))) {
        wchar_t buf[32];
        swprintf_s(buf, L"f/%.1f", val);
        pMetadata->Aperture = buf;
        break;
      }
  }

  // Focal Length
  if (pMetadata->Focal.empty()) {
    double val = 0;
    const wchar_t *queries[] = {L"/app1/ifd/exif/{ushort=37386}",
                                L"/ifd/exif/{ushort=37386}"};
    for (const auto &q : queries)
      if (SUCCEEDED(GetMetadataRational(reader, q, &val))) {
        // Try 35mm equivalent
        double val35 = 0;
        const wchar_t *q35[] = {L"/app1/ifd/exif/{ushort=41989}",
                                L"/ifd/exif/{ushort=41989}"};
        bool found35 = false;
        for (const auto &q : q35)
          if (SUCCEEDED(GetMetadataRational(reader, q, &val35)) && val35 > 0) {
            found35 = true;
            break;
          }

        wchar_t buf[64];
        if (found35) {
          swprintf_s(buf, L"%.0fmm (%.0fmm)", val, val35);
          pMetadata->Focal35mm = std::to_wstring((int)val35) + L"mm";
        } else {
          swprintf_s(buf, L"%.0fmm", val);
        }
        pMetadata->Focal = buf;
        break;
      }
  }

  // Exposure Bias
  double bias = 0.0;
  const wchar_t *biasQueries[] = {L"/app1/ifd/exif/{ushort=37380}",
                                  L"/ifd/exif/{ushort=37380}"};
  for (const auto &q : biasQueries)
    if (SUCCEEDED(GetMetadataSignedRational(reader, q, &bias))) {
      if (std::abs(bias) > 0.0001) {
        wchar_t buf[32];
        swprintf_s(buf, L"%+.1f ev", bias);
        pMetadata->ExposureBias = buf;
      }
      break;
    }

  // Flash (Tag 37385 / 0x9209)
  if (pMetadata->Flash.empty()) {
    const wchar_t *flashQueries[] = {L"/app1/ifd/exif/{ushort=37385}",
                                     L"/ifd/exif/{ushort=37385}",
                                     L"/app1/ifd/exif/{ushort=37377}",
                                     L"/ifd/exif/{ushort=37377}"};
    for (const auto &q : flashQueries)
      if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
        UINT fVal =
            (var.vt == VT_UI2) ? var.uiVal : (var.vt == VT_UI4 ? var.ulVal : 0);
        pMetadata->Flash = (fVal & 1) ? L"Flash: On" : L"Flash: Off";
        PropVariantClear(&var);
        break;
      }
  }

  // Lens Model
  TryGetText({L"/app1/ifd/exif/{ushort=42036}", L"/ifd/exif/{ushort=42036}",
              L"/app1/ifd/exif/{ushort=0xA434}", L"/ifd/exif/{ushort=0xA434}",
              L"/xmp/exif:LensModel", L"/xmp/aux:Lens"},
             pMetadata->Lens);

  // [v5.5] White Balance
  if (pMetadata->WhiteBalance.empty()) {
    const wchar_t *queries[] = {L"/app1/ifd/exif/{ushort=41987}",
                                L"/ifd/exif/{ushort=41987}"};
    for (const auto &q : queries)
      if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
        UINT val = (var.vt == VT_UI2) ? var.uiVal
                                      : (var.vt == VT_UI4 ? var.ulVal : 99);
        if (val == 0)
          pMetadata->WhiteBalance = L"Auto";
        else if (val == 1)
          pMetadata->WhiteBalance = L"Manual";
        PropVariantClear(&var);
        break;
      }
  }

  // [v5.5] Metering Mode
  if (pMetadata->MeteringMode.empty()) {
    const wchar_t *queries[] = {L"/app1/ifd/exif/{ushort=37383}",
                                L"/ifd/exif/{ushort=37383}"};
    for (const auto &q : queries)
      if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
        UINT val =
            (var.vt == VT_UI2) ? var.uiVal : (var.vt == VT_UI4 ? var.ulVal : 0);
        switch (val) {
        case 1:
          pMetadata->MeteringMode = L"Average";
          break;
        case 2:
          pMetadata->MeteringMode = L"Center Weighted";
          break;
        case 3:
          pMetadata->MeteringMode = L"Spot";
          break;
        case 4:
          pMetadata->MeteringMode = L"MultiSpot";
          break;
        case 5:
          pMetadata->MeteringMode = L"Pattern";
          break;
        case 6:
          pMetadata->MeteringMode = L"Partial";
          break;
        case 255:
          pMetadata->MeteringMode = L"Other";
          break;
        default:
          break; // Unknown
        }
        PropVariantClear(&var);
        break;
      }
  }

  // [v5.5] Exposure Program
  if (pMetadata->ExposureProgram.empty()) {
    const wchar_t *queries[] = {L"/app1/ifd/exif/{ushort=34850}",
                                L"/ifd/exif/{ushort=34850}"};
    for (const auto &q : queries)
      if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
        UINT val =
            (var.vt == VT_UI2) ? var.uiVal : (var.vt == VT_UI4 ? var.ulVal : 0);
        switch (val) {
        case 1:
          pMetadata->ExposureProgram = L"Manual";
          break;
        case 2:
          pMetadata->ExposureProgram = L"Normal";
          break;
        case 3:
          pMetadata->ExposureProgram = L"Aperture Priority";
          break;
        case 4:
          pMetadata->ExposureProgram = L"Shutter Priority";
          break;
        case 5:
          pMetadata->ExposureProgram = L"Creative";
          break;
        case 6:
          pMetadata->ExposureProgram = L"Action";
          break;
        case 7:
          pMetadata->ExposureProgram = L"Portrait";
          break;
        case 8:
          pMetadata->ExposureProgram = L"Landscape";
          break;
        default:
          break;
        }
        PropVariantClear(&var);
        break;
      }
  }

  // Color Space
  if (pMetadata->ColorSpace.empty()) {
    const wchar_t *csQueries[] = {L"/app1/ifd/exif/{ushort=40961}",
                                  L"/ifd/exif/{ushort=40961}"};
    for (const auto &q : csQueries)
      if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
        UINT csVal =
            (var.vt == VT_UI2) ? var.uiVal : (var.vt == VT_UI4 ? var.ulVal : 0);
        if (csVal == 1)
          pMetadata->ColorSpace = L"sRGB";
        else if (csVal == 2)
          pMetadata->ColorSpace = L"Adobe RGB";
        else if (csVal == 65535)
          pMetadata->ColorSpace = L"Uncalibrated";
        PropVariantClear(&var);
        break;
      }
  }

  // GPS
  double lat = 0, lon = 0;
  bool foundGPS = false;
  if (SUCCEEDED(GetMetadataGPS(reader, L"/app1/ifd/gps/{ushort=2}",
                               L"/app1/ifd/gps/{ushort=1}", &lat)) &&
      SUCCEEDED(GetMetadataGPS(reader, L"/app1/ifd/gps/{ushort=4}",
                               L"/app1/ifd/gps/{ushort=3}", &lon))) {
    foundGPS = true;
  } else if (SUCCEEDED(GetMetadataGPS(reader, L"/ifd/gps/{ushort=2}",
                                      L"/ifd/gps/{ushort=1}", &lat)) &&
             SUCCEEDED(GetMetadataGPS(reader, L"/ifd/gps/{ushort=4}",
                                      L"/ifd/gps/{ushort=3}", &lon))) {
    foundGPS = true;
  }

  if (foundGPS) {
    pMetadata->HasGPS = true;
    pMetadata->Latitude = lat;
    pMetadata->Longitude = lon;

    // Altitude
    double alt = 0;
    const wchar_t *altQueries[] = {L"/app1/ifd/gps/{ushort=6}",
                                   L"/ifd/gps/{ushort=6}"};
    for (const auto &q : altQueries)
      if (SUCCEEDED(GetMetadataRational(reader, q, &alt))) {
        pMetadata->Altitude = alt;
        // Ref
        std::wstring refPath = q;
        size_t pos = refPath.rfind(L"6}");
        if (pos != std::wstring::npos) {
          refPath.replace(pos, 2, L"5}");
          PROPVARIANT rVar;
          PropVariantInit(&rVar);
          if (SUCCEEDED(reader->GetMetadataByName(refPath.c_str(), &rVar))) {
            if (rVar.vt == VT_UI1 && rVar.bVal == 1)
              pMetadata->Altitude = -alt;
            PropVariantClear(&rVar);
          }
        }
        break;
      }
  }
}

// [v5.3] File Stats
static void PopulateFileStats(LPCWSTR filePath,
                              CImageLoader::ImageMetadata *meta) {
  if (!filePath || !meta)
    return;

  // File Size
  bool sizeOk = false;
  uint64_t size = QuickView::QueryFileSize(filePath, &sizeOk);
  if (sizeOk)
    meta->FileSize = size;

  // Date (Fallback to Modify Date) + [v5.3] Timestamps
  HANDLE hFile = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile != INVALID_HANDLE_VALUE) {
    FILETIME ftCreate, ftAccess, ftWrite;
    if (GetFileTime(hFile, &ftCreate, &ftAccess, &ftWrite)) {
      meta->CreationTime = ftCreate;
      meta->LastWriteTime = ftWrite;

      if (meta->Date.empty()) {
        SYSTEMTIME st;
        FileTimeToSystemTime(&ftWrite, &st);
        wchar_t buf[64];
        swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth,
                   st.wDay, st.wHour, st.wMinute, st.wSecond);
        meta->Date = buf;
      }
    }
    CloseHandle(hFile);
  }
}

HRESULT CImageLoader::ReadMetadata(LPCWSTR filePath, ImageMetadata *pMetadata,
                                   bool clear) {
  if (!filePath || !pMetadata)
    return E_INVALIDARG;
  if (clear)
    *pMetadata = {};

  std::wstring physicalPath = filePath;
  uint32_t multiPageIndex = 0;
  const bool isMultiPage = ResolveMultiPageVirtualPath(filePath, physicalPath, multiPageIndex);
  if (isMultiPage) {
    filePath = physicalPath.c_str();
  }

  // [v5.3] Read File Stats (Size/Date) - ALWAYS read this first
  PopulateFileStats(filePath, pMetadata);
  
  // [Titan Perf] Get fast info to fetch alpha status
  ImageInfo fastInfo;
  if (SUCCEEDED(GetImageInfoFast(filePath, &fastInfo))) {
      pMetadata->hasAlpha = fastInfo.hasAlpha;
  }

  // 1. Detect Format (if missing) - Detect first so native probes and WIC fallback know the format
  if (pMetadata->Format.empty()) {
    pMetadata->Format = DetectFormatFromContent(filePath);
  }

  // [v6.0] Try Native parsers first (Faster for JXL/AVIF/HEIC)
  // This populates basic HDR metadata if found.
  {
    QuickView::MappedFile mapping(filePath);
    if (mapping.IsValid()) {
      if (pMetadata->Format == L"JXL") {
        ProbeJxlMetadataNative(mapping.data(), mapping.size(), pMetadata);
      } else {
        ProbeHdrMetadataNative(mapping.data(), mapping.size(),
                               &pMetadata->hdrMetadata, pMetadata);
        if (pMetadata->hdrMetadata.isValid &&
            pMetadata->hdrMetadata.primaries !=
                QuickView::ColorPrimaries::Unknown) {
          pMetadata->ColorSpace =
              QuickView::ToString(pMetadata->hdrMetadata.primaries);
        }
      }
    }
  }

  // File Stats already populated above

  // 2. Dispatch
  if (pMetadata->Format == L"RAW" || pMetadata->Format == L"Raw" ||
      pMetadata->Format == L"Unknown") {
    // Try LibRaw first for metadata (RAW formats plus HEIF, whose embedded
    // EXIF LibRaw also parses)
    if (QuickView::IsRawPath(filePath)) {
      if (SUCCEEDED(ReadMetadataLibRaw(filePath, pMetadata))) {
        // RAW metadata fully parsed via LibRaw; do not fall back to WIC /
        // Windows Raw Image Extension.
        return S_OK;
      }
    } else if (QuickView::IsHeifPath(filePath)) {
      if (SUCCEEDED(ReadMetadataLibRaw(filePath, pMetadata, false))) {
        // LibRaw succeeded for partial EXIF; continue to WIC for full
        // HEIF EXIF/ICC/HDR metadata.
      }
    }
  }

  // 3. WIC Fallback (for JPEG, PNG, or if LibRaw failed/didn't have GPS)
  if (!m_wicFactory)
    return S_OK;

  ComPtr<IWICBitmapDecoder> decoder;
  HRESULT hr = m_wicFactory->CreateDecoderFromFilename(
      filePath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
      &decoder);

  if (FAILED(hr))
    return S_OK;

  // Get Requested Frame
  UINT wicFrameCount = 1;
  decoder->GetFrameCount(&wicFrameCount);
  const UINT safeMetaFrame = (isMultiPage && multiPageIndex < wicFrameCount) ? multiPageIndex : 0;
  if (wicFrameCount > 1 && pMetadata->PageCount <= 1) {
    pMetadata->PageCount = wicFrameCount;
    pMetadata->CurrentPage = safeMetaFrame;
  }
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(decoder->GetFrame(safeMetaFrame, &frame)))
    return S_OK;

  // Dimensions (if missing)
  if (pMetadata->Width == 0 || pMetadata->Height == 0) {
    frame->GetSize(&pMetadata->Width, &pMetadata->Height);
  }

  ProbeNativeWicFrameInfo(frame.Get(), m_wicFactory.Get(), pMetadata);

  if ((pMetadata->Format == L"PSD" || pMetadata->Format == L"PSB") &&
      pMetadata->colorInfo.dataSpace == QuickView::PixelDataSpace::Unknown) {
    std::vector<uint8_t> header;
    header.resize(26);
    if (ReadFileToVector(filePath, header) && header.size() >= 26) {
      PopulateHdrInfoFromPsdHeader(header.data(), header.size(), pMetadata);
    }
  }

  // 4. Metadata Reader (Standard EXIF + GPS)
  ComPtr<IWICMetadataQueryReader> reader;

  // [v6.9.5] Safety: Skip EXIF for BMP/ICO to prevent WIC crashes (unsupported
  // op)
  bool skipExif = (pMetadata->Format == L"BMP" || pMetadata->Format == L"ICO" ||
                   pMetadata->Format == L"CUR" || pMetadata->Format == L"ANI" ||
                   pMetadata->Format == L"EPS");

  if (!skipExif && SUCCEEDED(frame->GetMetadataQueryReader(&reader))) {
    PopulateExifFromQueryReader(reader.Get(), pMetadata);

    // [v6.2] Level 1: EXIF Color Space (Fastest)
    // Check Tag 40961 (ColorSpace)
    if (pMetadata->ColorSpace.empty()) {
      PROPVARIANT csVar;
      PropVariantInit(&csVar);
      const wchar_t *csQueries[] = {L"/app1/ifd/exif/{ushort=40961}",
                                    L"/ifd/exif/{ushort=40961}"};
      for (const auto &q : csQueries) {
        if (SUCCEEDED(reader->GetMetadataByName(q, &csVar))) {
          UINT csVal = 0;
          if (csVar.vt == VT_UI2)
            csVal = csVar.uiVal;
          else if (csVar.vt == VT_UI4)
            csVal = csVar.ulVal;

          if (csVal == 1) {
            pMetadata->ColorSpace = L"sRGB";
            pMetadata->HasEmbeddedColorProfile = false;
            pMetadata->colorInfo.hasEmbeddedIcc = false;
          } else if (csVal == 2)
            pMetadata->ColorSpace = L"Adobe RGB";
          else if (csVal == 65535)
            pMetadata->ColorSpace = L"Uncalibrated";
          PropVariantClear(&csVar);
          break;
        }
      }
    }
  }

  // [v6.2] Level 2: ICC Profile (Most Accurate)
  // Only if ColorSpace is empty or "Uncalibrated"
  if (pMetadata->ColorSpace.empty() ||
      pMetadata->ColorSpace == L"Uncalibrated") {
    UINT count = 0;
    if (SUCCEEDED(frame->GetColorContexts(0, nullptr, &count)) && count > 0) {
      std::vector<ComPtr<IWICColorContext>> contexts(count);
      std::vector<IWICColorContext *> rawContexts(count);
      for (UINT i = 0; i < count; i++) {
        m_wicFactory->CreateColorContext(&contexts[i]);
        rawContexts[i] = contexts[i].Get();
      }

      UINT actual = 0;
      if (SUCCEEDED(
              frame->GetColorContexts(count, rawContexts.data(), &actual))) {
        bool found = false;
        for (UINT i = 0; i < actual; i++) {
          if (!contexts[i] || found)
            continue;
          WICColorContextType type;
          contexts[i]->GetType(&type);
          if (type == WICColorContextExifColorSpace) {
            // WIC's wrapper for EXIF ColorSpace tag - usually redundant with
            // above
            UINT val = 0;
            contexts[i]->GetExifColorSpace(&val);
            if (val == 1) {
              pMetadata->ColorSpace = L"sRGB";
              found = true;
            } else if (val == 2) {
              pMetadata->ColorSpace = L"Adobe RGB";
              found = true;
            }
          } else if (type == WICColorContextProfile) {
            UINT cbProfile = 0;
            contexts[i]->GetProfileBytes(0, nullptr, &cbProfile);
            if (cbProfile > 0) {
              std::vector<BYTE> profile(cbProfile);
              if (SUCCEEDED(contexts[i]->GetProfileBytes(
                      cbProfile, profile.data(), &cbProfile))) {
                std::wstring desc = CImageLoader::ParseICCProfileName(
                    profile.data(), profile.size());

                // Skip WIC-synthesized profiles when native probe already determined the state
                if (pMetadata->HasEmbeddedColorProfile.has_value() && !pMetadata->HasEmbeddedColorProfile.value())
                  continue; // Reject fake ICC from WIC

                if (desc.empty()) {
                  desc = L"Embedded Profile";
                }

                pMetadata->ColorSpace = desc;
                found = true;
                if (!pMetadata->HasEmbeddedColorProfile.has_value())
                  pMetadata->HasEmbeddedColorProfile = true;
                pMetadata->colorInfo.hasEmbeddedIcc = true;
                if (pMetadata->iccProfileData.empty())
                  pMetadata->iccProfileData.assign(profile.begin(), profile.end());
              }
            }
          }
        }
      }
    }
  }

  // [v6.2] Level 3: Implicit (Fallback)
  if (pMetadata->ColorSpace.empty() ||
      pMetadata->ColorSpace == L"Uncalibrated") {
    // Check Channels / Pixel Format
    WICPixelFormatGUID fmt;
    if (SUCCEEDED(frame->GetPixelFormat(&fmt))) {
      if (IsEqualGUID(fmt, GUID_WICPixelFormat16bppGray) ||
          IsEqualGUID(fmt, GUID_WICPixelFormat8bppGray)) {
        pMetadata->ColorSpace = L"Grayscale";
      } else if (IsEqualGUID(fmt, GUID_WICPixelFormat32bppCMYK) ||
                 IsEqualGUID(fmt, GUID_WICPixelFormat64bppCMYK)) {
        pMetadata->ColorSpace = L"CMYK";
      } else {
        // [v6.3] Do NOT label as "Untagged" if we know there is an embedded
        // profile whose name we just couldn't parse.
        if (pMetadata->HasEmbeddedColorProfile.value_or(false)) {
          pMetadata->ColorSpace = L"Embedded Profile";
        } else {
          pMetadata->ColorSpace = L"sRGB";
        }
      }
    }
  }

  // [New] Extract Original Bit-Depth/HDR format
  WICPixelFormatGUID origFmt;
  if (SUCCEEDED(frame->GetPixelFormat(&origFmt))) {
    PopulateHdrInfoFromWicPixelFormat(origFmt, pMetadata);
  }

  // [v6.9.5] Redundant code removed.
  // Exposure, Flash, and GPS are already populated by
  // PopulateExifFromQueryReader above. This avoids crashing when 'reader' is
  // NULL (e.g. BMP/ICO).

  // [Phase 18] Final guarantee: if no probe/decoder determined the embedded
  // profile state, default to false (untagged). This covers ALL formats
  // uniformly (AVIF, HEIC, WebP, PNG, JPEG, TIFF, etc.).
  if (!pMetadata->HasEmbeddedColorProfile.has_value())
    pMetadata->HasEmbeddedColorProfile = false;

  pMetadata->IsFullMetadataLoaded = true;
  return S_OK;
}

HRESULT CImageLoader::ComputeHistogram(IWICBitmapSource *source,
                                       ImageMetadata *pMetadata) {
  if (!source || !pMetadata)
    return E_INVALIDARG;

  UINT width = 0, height = 0;
  source->GetSize(&width, &height);
  if (width == 0 || height == 0)
    return E_FAIL;

  ComPtr<IWICBitmap> pBitmap;
  if (SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&pBitmap)))) {
    WICRect rcLock = {0, 0, (INT)width, (INT)height};
    ComPtr<IWICBitmapLock> pLock;
    if (SUCCEEDED(pBitmap->Lock(&rcLock, WICBitmapLockRead, &pLock))) {
      UINT cbStride = 0;
      UINT cbBufferSize = 0;
      BYTE *pPixels = nullptr;
      pLock->GetStride(&cbStride);
      pLock->GetDataPointer(&cbBufferSize, &pPixels);

      WICPixelFormatGUID format;
      pLock->GetPixelFormat(&format);

      if (IsEqualGUID(format, GUID_WICPixelFormat32bppPBGRA) ||
          IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA)) {
        QuickView::RawImageFrame frame = {};
        frame.pixels = pPixels;
        frame.width = width;
        frame.height = height;
        frame.stride = cbStride;

        ComputeHistogramFromFrame(frame, pMetadata);
        return S_OK;
      }
    }
  }

  // Fallback if not IWICBitmap or not BGRA/PBGRA: Convert to memory and
  // delegate
  ComPtr<IWICFormatConverter> converter;
  if (SUCCEEDED(m_wicFactory->CreateFormatConverter(&converter))) {
    if (SUCCEEDED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.f,
                                        WICBitmapPaletteTypeCustom))) {
      UINT stride = width * 4;
      std::vector<BYTE> buffer(stride * height);
      if (SUCCEEDED(converter->CopyPixels(nullptr, stride, (UINT)buffer.size(),
                                          buffer.data()))) {
        QuickView::RawImageFrame frame = {};
        frame.pixels = buffer.data();
        frame.width = width;
        frame.height = height;
        frame.stride = stride;

        ComputeHistogramFromFrame(frame, pMetadata);
        return S_OK;
      }
    }
  }

  return E_FAIL;
}
// [v5.2] Histogram from RawImageFrame (for HeavyLanePool pipeline)
void CImageLoader::ComputeHistogramFromFrame(
    const QuickView::RawImageFrame &frame, ImageMetadata *pMetadata) {
  if (!frame.pixels || frame.width == 0 || frame.height == 0 || !pMetadata)
    return;

  pMetadata->HistR.assign(256, 0);
  pMetadata->HistG.assign(256, 0);
  pMetadata->HistB.assign(256, 0);
  pMetadata->HistL.assign(256, 0);

  // Skip Sampling (Target ~2MP samples)
  UINT64 totalPixels = (UINT64)frame.width * frame.height;
  UINT stepY = 1;

  if (totalPixels > 2000000) {
    // Calculate step to keep roughly 2M pixels
    // total / step = 2M  => step = total / 2M
    stepY = (UINT)(totalPixels / 2000000);
    if (stepY < 1)
      stepY = 1;
  }

  const uint8_t *ptr = frame.pixels;
  int stride = frame.stride;
  const UINT lapStep = stepY;
  double lapSumSq = 0.0;
  uint64_t lapCount = 0;

  bool isFloat = (frame.format == PixelFormat::R32G32B32A32_FLOAT);

  // [Bug Fix] Capture auxLayer safely to avoid race conditions during async
  // updates
  const QuickView::AuxLayer *pAux = frame.auxLayer.get();
  bool hasGainMap =
      (frame.blendOp == GpuBlendOp::UltraHdrGainMap && pAux && pAux->pixels);
  int auxWidth = hasGainMap ? pAux->width : 0;
  int auxHeight = hasGainMap ? pAux->height : 0;
  int auxStride = hasGainMap ? pAux->stride : 0;
  const uint8_t *auxPixels = hasGainMap ? pAux->pixels : nullptr;

  for (UINT y = 0; y < (UINT)frame.height; y += stepY) {
    const uint8_t *row = ptr + (UINT64)y * stride;

    if (isFloat) {
      float mapRange = 4.0f; // Default 4.0x SDR headroom
      if (frame.hdrMetadata.masteringMaxNits > 80.f) {
        mapRange = frame.hdrMetadata.masteringMaxNits / 80.0f;
      }
      pMetadata->HistMapRange = mapRange;
      ImageLoaderSimd::ComputeHistogramRowFloat(
          (const float *)row, frame.width, mapRange, pMetadata->HistR.data(),
          pMetadata->HistG.data(), pMetadata->HistB.data(),
          pMetadata->HistL.data());
    } else if (hasGainMap) {
      float mapRange = std::exp2(frame.shaderPayload.targetHeadroom);
      pMetadata->HistMapRange = mapRange;
      UINT auxY = (y * auxHeight) / frame.height;
      if (auxY >= (UINT)auxHeight)
        auxY = auxHeight > 0 ? auxHeight - 1 : 0;
      const uint8_t *auxRow = auxPixels + (UINT64)auxY * auxStride;
      ImageLoaderSimd::ComputeHistogramRowGainMap(
          row, auxRow, frame.width, auxWidth, mapRange, frame.shaderPayload,
          pMetadata->HistR.data(), pMetadata->HistG.data(),
          pMetadata->HistB.data(), pMetadata->HistL.data(),
          pAux->bytesPerPixel);
    } else {
      pMetadata->HistMapRange = 1.0f;
      // [Highway] Delegate histogram + luminance computation to dynamic
      // dispatch
      ImageLoaderSimd::ComputeHistogramRow(
          row, frame.width, pMetadata->HistR.data(), pMetadata->HistG.data(),
          pMetadata->HistB.data(), pMetadata->HistL.data());
    }
  }

  // Laplacian Sharpness (sampled with fixed 1-pixel kernel radius)
  if ((UINT)frame.width > 2 && (UINT)frame.height > 2) {
    auto getLumaAt = [&](const uint8_t *rowPtr, UINT x) -> int {
      if (isFloat) {
        const float *px = (const float *)rowPtr + x * 4;
        float r = px[0], g = px[1], b = px[2];
        return (int)std::clamp((r * 0.299f + g * 0.587f + b * 0.114f) * 255.0f,
                               0.0f, 255.0f);
      } else {
        const uint8_t b = rowPtr[x * 4 + 0];
        const uint8_t g = rowPtr[x * 4 + 1];
        const uint8_t r = rowPtr[x * 4 + 2];
        return (int)((54 * r + 183 * g + 19 * b) >> 8);
      }
    };

    UINT sampleStep = std::max(1u, lapStep);
    for (UINT y = 1; y + 1 < (UINT)frame.height; y += sampleStep) {
      const uint8_t *rowPrev = ptr + (UINT64)(y - 1) * stride;
      const uint8_t *rowCurr = ptr + (UINT64)y * stride;
      const uint8_t *rowNext = ptr + (UINT64)(y + 1) * stride;

      for (UINT x = 1; x + 1 < (UINT)frame.width; x += sampleStep) {
        const int center = getLumaAt(rowCurr, x);
        const int left = getLumaAt(rowCurr, x - 1);
        const int right = getLumaAt(rowCurr, x + 1);
        const int up = getLumaAt(rowPrev, x);
        const int down = getLumaAt(rowNext, x);
        const int lap = (up + down + left + right) - 4 * center;
        lapSumSq += (double)lap * (double)lap;
        lapCount++;
      }
    }
  }

  if (lapCount > 0) {
    pMetadata->Sharpness = lapSumSq / (double)lapCount;
    pMetadata->HasSharpness = true;
  } else {
    pMetadata->Sharpness = 0.0;
    pMetadata->HasSharpness = false;
  }

  {
    uint64_t total = 0;
    for (uint32_t v : pMetadata->HistL)
      total += v;
    if (total > 0) {
      double entropy = 0.0;
      const double invTotal = 1.0 / (double)total;
      for (uint32_t v : pMetadata->HistL) {
        if (v == 0)
          continue;
        const double p = (double)v * invTotal;
        entropy -= p * std::log2(p);
      }
      pMetadata->Entropy = entropy;
      pMetadata->HasEntropy = true;
    } else {
      pMetadata->Entropy = 0.0;
      pMetadata->HasEntropy = false;
    }
  }
}

// ============================================================================
// Phase 6: Surgical Format Optimizations
// ============================================================================

HRESULT CImageLoader::LoadThumbAVIF_Proxy(const uint8_t *data, size_t size,
                                          int targetSize, ThumbData *pData,
                                          bool allowSlow,
                                          ImageMetadata *pMetadata) {
  if (!data || size == 0 || !pData)
    return E_POINTER;

  avifDecoder *decoder = avifDecoderCreate();
  if (!decoder)
    return E_OUTOFMEMORY;

  // [v6.9] Robustness: Disable strict compliance checks to accept slightly
  // malformed files
  decoder->strictFlags = AVIF_STRICT_DISABLED;

  // [v6.9.1] Maximize Tolerance
  decoder->ignoreXMP = AVIF_TRUE;
  decoder->ignoreExif = AVIF_TRUE; // We extract Exif via EasyExif later anyway
  decoder->maxThreads = (std::max)(1u, std::thread::hardware_concurrency());
  decoder->imageSizeLimit = 32768ULL * 32768ULL;
  decoder->imageDimensionLimit = 32768;

  // Force Primary Item (Single Image) decoding if possible to avoid complex
  // sequence issues? decoder->requestedSource =
  // AVIF_DECODER_SOURCE_PRIMARY_ITEM; Actually, keep AUTO, as some files might
  // be sequences.

  // 2. Setup IO
  avifResult result = avifDecoderSetIOMemory(decoder, data, size);
  if (result != AVIF_RESULT_OK) {
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  // 3. Parse
  result = avifDecoderParse(decoder);
  // [v6.9.2] Diagnostic Logs CLEANED UP for Production
  if (result != AVIF_RESULT_OK) {
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  // [v6.0] Native EXIF Extraction
  // Extract early (after Parse) to support both FastPath and Main path
  if (pMetadata && decoder->image->exif.data && decoder->image->exif.size > 0) {
    easyexif::EXIFInfo exif;
    if (exif.parseFromEXIFSegment(
            decoder->image->exif.data,
            static_cast<unsigned>(decoder->image->exif.size)) == 0) {
      // QuickView::PopulateMetadataFromEasyExif(exif, *pMetadata);
      PopulateMetadataFromEasyExif_Refined(exif, *pMetadata);
    } else {
      // Try prepend Exif header for raw TIFF payloads
      std::vector<unsigned char> tempBuf(decoder->image->exif.size + 6);
      memcpy(tempBuf.data(), "Exif\0\0", 6);
      memcpy(tempBuf.data() + 6, decoder->image->exif.data,
             decoder->image->exif.size);
      if (exif.parseFromEXIFSegment(
              tempBuf.data(), static_cast<unsigned>(tempBuf.size())) == 0) {
        // QuickView::PopulateMetadataFromEasyExif(exif, *pMetadata);
        PopulateMetadataFromEasyExif_Refined(exif, *pMetadata);
      }
    }
  }

  // [v6.2] AVIF Bit Depth & Details
  if (pMetadata) {
    // AVIF usually 8, 10, or 12.
    // decoder->image->depth is reliable after decoding.
    // Lossless? AVIF doesn't have a simple flag. Assuming Lossy unless user
    // profile overrides? We will default to Lossy for AVIF unless we check
    // qMin/qMax? Too complex. Alpha? yes if decoder->image->alphaPlane != NULL
    // or image->alphaRowBytes > 0
    bool hasAlpha = (decoder->image->alphaPlane != nullptr &&
                     decoder->image->alphaRowBytes > 0);

    // Wait, 'decoder->image' might be null if destroyed? No, we destroy after.

    CImageLoader::PopulateFormatDetails(pMetadata, L"AVIF",
                                        decoder->image->depth,
                                        false, // Assume Lossy for AVIF usually
                                        hasAlpha,
                                        (decoder->imageCount > 1) // Animation
    );

    if (size > 1024 * 1024 * 5)
      pMetadata->FormatDetails += L" (Deep)"; // cosmetic
  }

  // [Success Strategy] "Too Big to Thumb"
  // If image > 50 MP (e.g. 8K x 6K) AND we didn't find Exif thumb above:
  // It will take > 1.0s to decode. The Heavy Lane will ALSO take > 1.0s to
  // decode. If we decode here, we delay Heavy Lane (due to thread
  // contention/memory). Better to RETURN FAILURE (specifically S_FALSE for
  // 'skipped') to let Heavy Lane start immediately. 50MP = 50,000,000 pixels.
  // 9449*9449 = 89MP.
  const uint32_t estBpp = (decoder->image->depth > 8) ? 8u : 4u;
  if (decoder->image->width == 0 || decoder->image->height == 0 ||
      ExceedsThumbFullFrameBudget(decoder->image->width,
                                  decoder->image->height,
                                  estBpp)) {
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }
  uint64_t pixelCount =
      (uint64_t)decoder->image->width * (uint64_t)decoder->image->height;
  if (pixelCount > 40000000 && !allowSlow) { // > 40MP threshold
    avifDecoderDestroy(decoder);
    // Returning E_FAIL would trigger WIC (if we didn't block it in caller).
    // Returning S_OK with invalid pData?
    // Let's return E_ABORT or similar.
    return E_ABORT;
  }

  // 4. Decode Strategy (STE)

  // [STE Level 2] Smart Sampling - Center Tile / Frame
  // If ImageCount > 1, it's either an Animation or a Grid (HEIC/AVIF
  // Collection). Decoding the middle item is often a good representation and
  // faster than stitching.
  if (decoder->imageCount > 1) {
    // Pick middle frame
    // Pick middle frame
    uint32_t midIndex = decoder->imageCount / 2;
    result = avifDecoderNthImage(decoder, midIndex);
    if (result != AVIF_RESULT_OK) {
      avifDecoderDestroy(decoder);
      return E_FAIL;
    }
    // Proceed to Scaling...
  } else {
    // Single Image Logic

    // [STE Level 3] Circuit Breaker (Strict Budget)
    if (targetSize > 0 && !allowSlow) {
      avifDecoderDestroy(decoder);
      return E_ABORT;
    }

    result = avifDecoderNextImage(decoder);
    if (result != AVIF_RESULT_OK) {
      avifDecoderDestroy(decoder);
      return E_FAIL;
    }

    if (decoder->image->icc.size > 0 && pMetadata) {
      std::wstring desc = CImageLoader::ParseICCProfileName(
          decoder->image->icc.data, decoder->image->icc.size);
      if (!desc.empty())
        pMetadata->ColorSpace = desc;
    }

    if (pMetadata) {
      const wchar_t *subsamp = L"";
      switch (decoder->image->yuvFormat) {
      case AVIF_PIXEL_FORMAT_YUV444:
        subsamp = L"4:4:4";
        break;
      case AVIF_PIXEL_FORMAT_YUV422:
        subsamp = L"4:2:2";
        break;
      case AVIF_PIXEL_FORMAT_YUV420:
        subsamp = L"4:2:0";
        break;
      case AVIF_PIXEL_FORMAT_YUV400:
        subsamp = L"Gray";
        break;
      default:
        subsamp = L"";
        break;
      }

      // Heuristic for Lossless: Matrix=Identity (RGB) + 4:4:4 usually implies
      // lossless (or high quality)
      bool isIdentity = (decoder->image->matrixCoefficients ==
                         AVIF_MATRIX_COEFFICIENTS_IDENTITY);
      const wchar_t *coding = isIdentity ? L"RGB" : L"YUV";

      // Animation
      bool isAnim = (decoder->imageCount > 1);

      // Alpha
      bool hasAlpha =
          (decoder->image->alphaPlane != nullptr) || decoder->alphaPresent;

      wchar_t fmtBuf[128];
      // Format: "10-bit YUV 4:2:0 (Alpha) Seq"
      swprintf_s(fmtBuf, L"%d-bit %s%s%s%s%s", decoder->image->depth, coding,
                 (subsamp[0] ? L" " : L""), subsamp,
                 (hasAlpha ? L" (Alpha)" : L""), (isAnim ? L" Seq" : L""));
      pMetadata->FormatDetails = fmtBuf;
    }
  }

  // 5. Scaling Strategy:
  // Opaque AVIFs may downscale in YUV space for speed, while alpha-bearing AVIFs
  // must convert to premultiplied BGRA first to prevent transparent chroma bleed.
  int origW = decoder->image->width;
  int origH = decoder->image->height;
  const bool hasAlpha =
      (decoder->image->alphaPlane != nullptr) || (decoder->alphaPresent == AVIF_TRUE);

  if (!hasAlpha && targetSize > 0 && (origW > targetSize || origH > targetSize)) {
    float ratio = 1.0f;
    if (origW > origH) {
      ratio = (float)targetSize / origW;
    } else {
      ratio = (float)targetSize / origH;
    }

    uint32_t newW = (uint32_t)(origW * ratio);
    uint32_t newH = (uint32_t)(origH * ratio);
    if (newW < 1)
      newW = 1;
    if (newH < 1)
      newH = 1;

    // Perform scaling in YUV domain BEFORE RGB conversion
    result = avifImageScale(decoder->image, newW, newH, &decoder->diag);
    if (result != AVIF_RESULT_OK) {
      // Fallback: Continue with full size if scale fails
    }
  }

  // 6. Convert to RGB (BGRA for Windows)
  avifRGBImage rgb;
  avifRGBImageSetDefaults(&rgb, decoder->image);
  rgb.format = AVIF_RGB_FORMAT_BGRA;
  rgb.depth = 8; // Force 8-bit for display
  rgb.alphaPremultiplied =
      AVIF_TRUE; // [v6.9.3] Fix: Direct2D requires Premultiplied Alpha

  // Use multi-threaded conversion if available
  rgb.maxThreads = decoder->maxThreads;

  result = avifRGBImageAllocatePixels(&rgb);
  if (result != AVIF_RESULT_OK) {
    avifDecoderDestroy(decoder);
    return E_OUTOFMEMORY;
  }

  result = avifImageYUVToRGB(decoder->image, &rgb);
  if (result != AVIF_RESULT_OK) {
    avifRGBImageFreePixels(&rgb);
    avifDecoderDestroy(decoder);
    return E_FAIL;
  }

  // 7. Output to ThumbData
  pData->width = rgb.width;
  pData->height = rgb.height;
  pData->stride = rgb.rowBytes;
  pData->origWidth = origW; // Keep original dims
  pData->origHeight = origH;

  // Copy pixels
  size_t outSize = rgb.rowBytes * rgb.height;
  pData->pixels.assign(rgb.pixels, rgb.pixels + outSize);
  pData->isValid = true;
  pData->isPremultiplied = true;

  // 8. Cleanup
  avifRGBImageFreePixels(&rgb);
  avifDecoderDestroy(decoder);

  if (hasAlpha && targetSize > 0 &&
      (pData->width > targetSize || pData->height > targetSize)) {
    DownscaleThumbDataIfNeeded(pData, targetSize);
  }
  pData->isBlurry = (pData->width < origW || pData->height < origH);

  return S_OK;
}

HRESULT CImageLoader::LoadThumbWebPFromMemory(const uint8_t *data, size_t size,
                                              int targetSize,
                                              ThumbData *pData) {
  if (!data || size == 0 || !pData)
    return E_FAIL;

  // 1. Calculate Scaled Dimensions (Preserve Aspect Ratio)
  int origW = 0, origH = 0;
  if (!WebPGetInfo(data, size, &origW, &origH))
    return E_FAIL;

  int scaledW = origW;
  int scaledH = origH;

  if (targetSize > 0 && (origW > targetSize || origH > targetSize)) {
    float ratio = 1.0f;
    if (origW >= origH)
      ratio = (float)targetSize / origW;
    else
      ratio = (float)targetSize / origH;

    scaledW = (int)(origW * ratio);
    scaledH = (int)(origH * ratio);
    if (scaledW < 1)
      scaledW = 1;
    if (scaledH < 1)
      scaledH = 1;
  }

  // 2. Call Helper

  struct WebPAllocCtx {
    ThumbData *p;
  };
  WebPAllocCtx wactx = {pData};
  auto WebPAllocPfn = [](void *c, size_t s) -> uint8_t * {
    auto *p = static_cast<WebPAllocCtx *>(c)->p;
    p->pixels.resize(s);
    return p->pixels.data();
  };
  QuickView::AllocatorCallback allocate = {.pfn = WebPAllocPfn, .ctx = &wactx};
  auto WebPFreePfn = [](void *c, uint8_t *) {
    static_cast<WebPAllocCtx *>(c)->p->pixels.clear();
  };
  QuickView::FreeCallback freeOnFail = {.pfn = WebPFreePfn, .ctx = &wactx};

  DecodeContext ctx;
  ctx.allocator = allocate;
  ctx.freeFunc = freeOnFail;
  ctx.targetWidth = scaledW;
  ctx.targetHeight = scaledH;

  DecodeResult res;
  HRESULT hr = QuickView::Codec::WebP::Load(data, size, ctx, res);

  if (SUCCEEDED(hr)) {
    pData->width = res.width;
    pData->height = res.height;
    pData->stride = res.stride;
    pData->isValid = true;
    pData->origWidth = origW;
    pData->origHeight = origH;
  }

  return hr;
}

// [v5.0] LoadThumbWebP_Limited Removed

// High-precision float for quality, speed is fine for thumbnail

// [JXL Memory Optimization] Callback REMOVED (Replaced by
// JxlDecoderSetPreferredDownsampling)

HRESULT CImageLoader::LoadThumbJXL_DC(const uint8_t *pFile, size_t fileSize,
                                      ThumbData *pData,
                                      ImageMetadata *pMetadata,
                                      bool allowFakeBase,
                                      bool preserveSourceColor,
                                      CancelPredicate checkCancel) {
  if (!pFile || fileSize == 0 || !pData)
    return E_INVALIDARG;
  if (checkCancel && checkCancel())
    return E_ABORT;

  pData->isValid = false;
  pData->colorMeta.Clear();
  // Default to true. If we fall back to Full Decode (Small), we set it to
  // false.
  pData->isBlurry = true;

  // 1. Create Decoder
  JxlDecoder *dec = JxlDecoderCreate(NULL);
  if (!dec)
    return E_OUTOFMEMORY;

  // [JXL Global Runner] Use singleton instead of creating each time
  void *runner = CImageLoader::GetJxlRunner();
  if (JXL_DEC_SUCCESS !=
      JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, runner)) {
    JxlDecoderDestroy(dec);
    return E_FAIL;
  }

  // RAII Cleanup
  auto cleanup = [&](HRESULT hr) {
    JxlDecoderDestroy(dec);
    return hr;
  };

  // 2. Setup Input
  if (JXL_DEC_SUCCESS != JxlDecoderSetInput(dec, pFile, fileSize))
    return cleanup(E_FAIL);
  JxlDecoderCloseInput(dec);

  // 3. Subscribe Events
  // Must subscribe to FRAME_PROGRESSION to catch 1:8.
  // Also subscribe PREVIEW_IMAGE as fallback when DC is missing.
  int events = JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE |
               JXL_DEC_FRAME | JXL_DEC_FRAME_PROGRESSION |
               JXL_DEC_PREVIEW_IMAGE;
  if (pMetadata)
    events |= JXL_DEC_BOX;

  if (JXL_DEC_SUCCESS != JxlDecoderSubscribeEvents(dec, events))
    return cleanup(E_FAIL);

  // [v8.4] Critical: In libjxl 0.8+, JXL_DEC_DC_IMAGE was removed.
  // We MUST set ProgressiveDetail to kDC to force the decoder to emit
  // JXL_DEC_FRAME_PROGRESSION at the 1:8 DC layer stage!
  JxlDecoderSetProgressiveDetail(dec, JxlProgressiveDetail::kDC);

  JxlBasicInfo info = {};
  JxlPixelFormat format = {4, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0};

  // EXIF State
  std::vector<uint8_t> exifBuffer;
  bool readingExif = false;
  bool foundDC = false; // Flag if we caught the rabbit
  bool isProgressive = false;

  for (;;) {
    if (checkCancel && checkCancel())
      return cleanup(E_ABORT);
    JxlDecoderStatus status = JxlDecoderProcessInput(dec);

    if (status == JXL_DEC_ERROR || status == JXL_DEC_NEED_MORE_INPUT) {
      return cleanup(E_FAIL);
    } else if (status == JXL_DEC_SUCCESS) {
      return cleanup(foundDC ? S_OK : E_FAIL);
    } else if (status == JXL_DEC_BASIC_INFO) {
      if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(dec, &info))
        return cleanup(E_FAIL);
      // Giant Modular lossless JXLs lack a 1:8 DC pass; bail immediately when fake base is disallowed.
      if (!allowFakeBase && info.uses_original_profile && !info.have_preview &&
          ExceedsThumbFullFrameBudget(info.xsize, info.ysize, 8u)) {
        return cleanup(E_FAIL);
      }

      if (!preserveSourceColor) {
        JxlColorEncoding srgbEncoding = {};
        srgbEncoding.color_space = JXL_COLOR_SPACE_RGB;
        srgbEncoding.white_point = JXL_WHITE_POINT_D65;
        srgbEncoding.primaries = JXL_PRIMARIES_SRGB;
        srgbEncoding.transfer_function = JXL_TRANSFER_FUNCTION_SRGB;
        srgbEncoding.rendering_intent = JXL_RENDERING_INTENT_PERCEPTUAL;
        JxlDecoderSetOutputColorProfile(dec, &srgbEncoding, nullptr, 0);
      }

      pData->origWidth = static_cast<int>(info.xsize);
      pData->origHeight = static_cast<int>(info.ysize);

      if (pMetadata) {
        pMetadata->Width = static_cast<int>(info.xsize);
        pMetadata->Height = static_cast<int>(info.ysize);
        wchar_t fmtBuf[64];
        const wchar_t *mode =
            info.uses_original_profile ? L"Lossless" : L"Lossy";
        swprintf_s(fmtBuf, L"%d-bit %s", info.bits_per_sample, mode);
        pMetadata->FormatDetails = fmtBuf;
        if (info.have_animation)
          pMetadata->FormatDetails += L" Anim";
      }

      // [Diagnostic] Log encoding mode to help debug DC detection failures
      {
        QV_LOG("JXL_DC", TraceLoggingUInt32(info.xsize, "Width"),
               TraceLoggingUInt32(info.ysize, "Height"),
               TraceLoggingUInt32(info.bits_per_sample, "Bits"),
               TraceLoggingBool(info.uses_original_profile, "Modular"),
               TraceLoggingBool(info.have_preview, "HavePreview"));
      }
    } else if (status == JXL_DEC_COLOR_ENCODING) {
      ExtractJxlOutputColorMetadata(
          dec, info, preserveSourceColor ? &pData->colorMeta : nullptr, pMetadata);
    } else if (status == JXL_DEC_FRAME_PROGRESSION) {
      isProgressive = true;
      // [v8.3] Catch the Rabbit
      size_t ratio = JxlDecoderGetIntendedDownsamplingRatio(dec);

      if (ratio >= 4 && ratio <= 16) {
        // Caught it!
        size_t downW = info.xsize / ratio;
        size_t downH = info.ysize / ratio;
        if (downW == 0)
          downW = 1;
        if (downH == 0)
          downH = 1;
        if (ExceedsThumbFullFrameBudget(static_cast<uint32_t>(downW),
                                        static_cast<uint32_t>(downH), 4u)) {
          return cleanup(E_FAIL);
        }

        size_t bufferSize = downW * downH * 4;
        pData->pixels.resize(bufferSize);

        pData->width = (UINT)downW;
        pData->height = (UINT)downH;
        pData->stride = (UINT)downW * 4;
        pData->isValid = true;
        pData->loaderName = L"libjxl (Prog DC)"; // Success marker

        if (JXL_DEC_SUCCESS != JxlDecoderSetImageOutBuffer(dec, &format,
                                                           pData->pixels.data(),
                                                           bufferSize)) {
          return cleanup(E_FAIL);
        }

        // Force Flush
        if (JXL_DEC_SUCCESS != JxlDecoderFlushImage(dec)) {
          return cleanup(E_FAIL);
        }

        // Optimized Premultiply & Swizzle (RGBA -> BGRA) using SIMD
        uint8_t *p = pData->pixels.data();
        size_t pxCount = bufferSize / 4;
        ImageLoaderSimd::SwizzleRGBAToBGRA(p, pxCount);

        foundDC = true;
        return cleanup(S_OK); // Success!
      }
    } else if (status == JXL_DEC_BOX) {
      JxlBoxType type;
      if (JXL_DEC_SUCCESS == JxlDecoderGetBoxType(dec, type, JXL_TRUE)) {
        if (memcmp(type, "Exif", 4) == 0 && pMetadata) {
          exifBuffer.resize(256 * 1024);
          JxlDecoderSetBoxBuffer(dec, exifBuffer.data(), exifBuffer.size());
          readingExif = true;
        } else {
          readingExif = false;
        }
      }
    } else if (status == JXL_DEC_BOX_NEED_MORE_OUTPUT) {
      if (readingExif)
        JxlDecoderReleaseBoxBuffer(dec);
    } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
      size_t outSize = 0;
      if (JXL_DEC_SUCCESS !=
          JxlDecoderImageOutBufferSize(dec, &format, &outSize)) {
        return cleanup(E_FAIL);
      }

      // [Fallback A] If no DC found but preview exists, prefer preview over 1x1
      // fake. This improves first-frame latency for large JXL files that ship
      // preview but no 1:8 DC.
      if (!foundDC && info.have_preview) {
        size_t previewSize =
            (size_t)info.preview.xsize * (size_t)info.preview.ysize * 4;
        if (previewSize > 0 && outSize == previewSize) {
          // Safety cap: preview buffer should remain practical for base-layer
          // display.
          const size_t kPreviewCap = 512ULL * 1024ULL * 1024ULL; // 512 MB
          if (previewSize <= kPreviewCap) {
            pData->pixels.resize(previewSize);

            pData->width = (UINT)info.preview.xsize;
            pData->height = (UINT)info.preview.ysize;
            pData->stride = (UINT)info.preview.xsize * 4;
            pData->isValid = true;
            pData->isBlurry = true;
            pData->loaderName = L"libjxl (Preview)";

            if (JXL_DEC_SUCCESS !=
                JxlDecoderSetImageOutBuffer(dec, &format, pData->pixels.data(),
                                            previewSize)) {
              return cleanup(E_FAIL);
            }

            QV_LOG("JXL_DC", TraceLoggingString("PreviewFallback", "Action"),
                   TraceLoggingUInt32(info.preview.xsize, "PreviewW"),
                   TraceLoggingUInt32(info.preview.ysize, "PreviewH"));
            continue;
          }
        }
      }

      // [v8.3] Fallback Logic
      // Reached here means NO 1:8 FRAME_PROGRESSION event occurred.
      // Common reasons:
      //   1. Lossless (uses_original_profile=1) → Modular codec → NO DC layer
      //   exists
      //   2. Non-progressive lossy encoding → No progressive passes at all
      //   3. Progressive but ratio not in [4,16] range
      {
        QV_LOG("JXL_DC", TraceLoggingString("No18DC", "Action"),
               TraceLoggingBool(isProgressive, "Progressive"),
               TraceLoggingBool(info.uses_original_profile, "Modular"),
               TraceLoggingBool(info.have_preview, "HavePreview"),
               TraceLoggingUInt32(info.xsize, "Width"),
               TraceLoggingUInt32(info.ysize, "Height"));
      }

      bool isSmallEnough = ((uint64_t)info.xsize * info.ysize) < 2000000; // 2MP

      // [Fix] Removed `|| forceRenderFull` from this condition.
      // We MUST NOT decode massive JXLs into `std::vector` inside
      // LoadThumbJXL_DC as it causes EXCEPTION_ACCESS_VIOLATION due to
      // allocating double the RAM (e.g., 9.6GB for a 1.2Gpx image). If a
      // massive image needs a full decode, it will fall through to
      // `LoadImageUnified` and use `ctx.allocator` directly safely.
      if (isSmallEnough) {
        // FastLane Full Decode (or HeavyLane forced full decode within
        // reasonable limits)
        size_t stride = info.xsize * 4;
        size_t bufSize = stride * info.ysize;
        pData->pixels.resize(bufSize);

        pData->width = (UINT)info.xsize;
        pData->height = (UINT)info.ysize;
        pData->stride = (UINT)stride;
        pData->isValid = true;
        pData->isBlurry = false; // Full decode is sharp
        pData->loaderName =
            isSmallEnough ? L"libjxl (Fast Full)" : L"libjxl (Heavy Full)";

        JxlDecoderSetImageOutBuffer(dec, &format, pData->pixels.data(),
                                    bufSize);
        // No Flush, just continue loop
      } else if (allowFakeBase) {
        // Too large for FastLane full decode or too massive for HeavyLane CPU
        // decoding. We fake a 1x1 transparent pixel to satisfy the pipeline and
        // unlock Titan Mode.
        QV_LOG("JXL_DC", TraceLoggingString("FakeBase LargeImage", "Action"));

        pData->pixels.assign(
            4, 0); // 1 pixel, 4 channels (RGBA), all 0 (transparent)

        pData->width = 1;
        pData->height = 1;
        pData->stride = 4;
        pData->isValid = true;
        pData->isBlurry = true;
        pData->loaderName =
            isProgressive ? L"libjxl (Fake Base Prog)" : L"libjxl (Fake Base)";

        return cleanup(S_OK);
      } else {
        // Image is massive, AND we are not allowed to fake a 1x1 base (e.g. LOD
        // extraction). We MUST NOT decode it into a std::vector. Abort the DC
        // fast-pass and let the outer `LoadImageUnified` handle the massive
        // Full Decode!
        return cleanup(E_FAIL);
      }
    } else if (status == JXL_DEC_FULL_IMAGE) {
      if (pData->isValid) {
        uint8_t *p = pData->pixels.data();
        size_t pxCount = (size_t)pData->width * pData->height;
        for (size_t i = 0; i < pxCount; ++i) {
          uint8_t r = p[i * 4 + 0];
          uint8_t g = p[i * 4 + 1];
          uint8_t b = p[i * 4 + 2];
          uint8_t a = p[i * 4 + 3];
          if (a < 255 && a > 0) {
            r = (uint8_t)((r * a) / 255);
            g = (uint8_t)((g * a) / 255);
            b = (uint8_t)((b * a) / 255);
          } else if (a == 0)
            r = g = b = 0;
          p[i * 4 + 0] = b;
          p[i * 4 + 1] = g;
          p[i * 4 + 2] = r;
          p[i * 4 + 3] = a;
        }
        return cleanup(S_OK);
      }
    } else if (status == JXL_DEC_PREVIEW_IMAGE) {
      if (pData->isValid) {
        uint8_t *p = pData->pixels.data();
        size_t pxCount = (size_t)pData->width * pData->height;
        for (size_t i = 0; i < pxCount; ++i) {
          uint8_t r = p[i * 4 + 0];
          uint8_t g = p[i * 4 + 1];
          uint8_t b = p[i * 4 + 2];
          uint8_t a = p[i * 4 + 3];
          if (a < 255 && a > 0) {
            r = (uint8_t)((r * a) / 255);
            g = (uint8_t)((g * a) / 255);
            b = (uint8_t)((b * a) / 255);
          } else if (a == 0) {
            r = g = b = 0;
          }
          p[i * 4 + 0] = b;
          p[i * 4 + 1] = g;
          p[i * 4 + 2] = r;
          p[i * 4 + 3] = a;
        }
        return cleanup(S_OK);
      }
    }
    // Exif Box Handling
    if (readingExif && status != JXL_DEC_BOX &&
        status != JXL_DEC_BOX_NEED_MORE_OUTPUT) {
      size_t remaining = JxlDecoderReleaseBoxBuffer(dec);
      size_t validSize = exifBuffer.size() - remaining;
      if (validSize > 0) {
        easyexif::EXIFInfo exif;
        if (exif.parseFromEXIFSegment(exifBuffer.data(),
                                      static_cast<unsigned>(validSize)) == 0) {
          QuickView::PopulateMetadataFromEasyExif(exif, *pMetadata);
        } else {
          std::vector<unsigned char> tmp(validSize + 6);
          memcpy(tmp.data(), "Exif\0\0", 6);
          memcpy(tmp.data() + 6, exifBuffer.data(), validSize);
          if (exif.parseFromEXIFSegment(
                  tmp.data(), static_cast<unsigned>(tmp.size())) == 0) {
            QuickView::PopulateMetadataFromEasyExif(exif, *pMetadata);
          }
        }
      }
      readingExif = false;
    }
  }
}

// [v3.1] Robust TurboJPEG Helper (Replaces elusive LoadThumbJPEG)
// [v3.1] Robust TurboJPEG Helper (Replaces elusive LoadThumbJPEG)
HRESULT CImageLoader::LoadThumbJPEG_Robust(LPCWSTR filePath, int targetSize,
                                           ThumbData *pData) {
  if (!pData)
    return E_INVALIDARG;
  pData->isValid = false;

  // 1. Read File
  std::vector<uint8_t> buf;
  if (!ReadFileToVector(filePath, buf))
    return E_FAIL;

  // 2. Init TJ (Optimized)
  struct TjCtx {
    tjhandle h;
    TjCtx() { h = tj3Init(TJINIT_DECOMPRESS); }
    ~TjCtx() {
      if (h)
        tj3Destroy(h);
    }
  };
  static thread_local TjCtx t_ctx;

  tjhandle tj = t_ctx.h;
  if (!tj)
    return E_FAIL;

  // No Guard needed

  // 3. Parse Header
  if (tj3DecompressHeader(tj, buf.data(), buf.size()) != 0) {
    // Don't destroy handle!
    return E_FAIL;
  }

  int width = tj3Get(tj, TJPARAM_JPEGWIDTH);
  int height = tj3Get(tj, TJPARAM_JPEGHEIGHT);

  // Save original dims
  pData->origWidth = width;
  pData->origHeight = height;

  // 4. Determine Scaling
  tjscalingfactor scaling = {1, 1}; // Default 1:1

  if (targetSize > 0 && targetSize < 60000) {
    // Only scale DOWN if strictly requested and image is larger
    if (width > targetSize || height > targetSize) {
      int numFactors = 0;
      const tjscalingfactor *factors = tj3GetScalingFactors(&numFactors);
      for (int i = 0; i < numFactors; i++) {
        int sw = TJSCALED(width, factors[i]);
        int sh = TJSCALED(height, factors[i]);
        if (sw <= targetSize && sh <= targetSize) {
          scaling = factors[i];
          break;
        }
      }
    }
  }

  if (scaling.num != 1 || scaling.denom != 1) {
    tj3SetScalingFactor(tj, scaling);
    // [v4.1] Optimization: Use FASTDCT only when scaling (Thumbnail/Scout
    // Preview) For full-size small images (FastPass), we prefer higher quality
    // (SlowDCT).
    tj3Set(tj, TJPARAM_FASTDCT, 1);

    width = TJSCALED(width, scaling);
    height = TJSCALED(height, scaling);
  }

  // 5. Allocate Output
  pData->width = width;
  pData->height = height;
  pData->stride = width * 4; // BGRA
  pData->pixels.resize((size_t)pData->stride * height);

  // 6. Decode
  // TJPF_BGRA is safer for Windows (D2D compatible)
  if (tj3Decompress8(tj, buf.data(), buf.size(), pData->pixels.data(),
                     pData->stride, TJPF_BGRA) != 0) {
    tj3Destroy(tj);
    return E_FAIL;
  }

  tj3Destroy(tj);
  pData->isValid = true;
  pData->loaderName = L"TurboJPEG"; // [v3.2] Debug
  return S_OK;
}

// [Module B] Forward Declaration for Regex Helper
static bool GetSvgDimensions(LPCWSTR filePath, uint32_t *width,
                             uint32_t *height);

HRESULT CImageLoader::LoadFastPass(LPCWSTR filePath, ThumbData *pData) {
  if (!pData)
    return E_INVALIDARG;
  pData->isValid = false;
  pData->isBlurry = false; // Fast Pass = Clear

  std::wstring format = DetectFormatFromContent(filePath);
  std::wstring ext = filePath;
  std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);

  // Robust AVIF Detection: Content Magic OR Extension
  if (format == L"AVIF" || format == L"HEIC" ||
      ((format == L"Unknown" || format == L"HEIC") &&
       (ext.ends_with(L".avif") || ext.ends_with(L".avifs")))) {
    std::vector<uint8_t> buf;
    if (!ReadFileToVector(filePath, buf))
      return E_FAIL;
    // Call Proxy with 0 targetSize for FULL RES
    HRESULT hr = LoadThumbAVIF_Proxy(buf.data(), buf.size(), 0, pData);
    if (SUCCEEDED(hr)) {
      pData->isBlurry = false;
      pData->loaderName = L"libavif";
    }
    return hr;
  }

  // [v3.2] JPEG Detection: Content Magic OR Extension (fallback for
  // non-standard files)
  if (format == L"JPEG" ||
      ((format == L"Unknown") &&
       (ext.ends_with(L".jpg") || ext.ends_with(L".jpeg")))) {
    HRESULT hr = LoadThumbJPEG_Robust(filePath, 65535, pData);
    if (SUCCEEDED(hr))
      pData->isBlurry = false;
    return hr;
  } else if (format == L"WebP" ||
             ((format == L"Unknown") && ext.ends_with(L".webp"))) {
    std::vector<uint8_t> buf;
    if (!ReadFileToVector(filePath, buf))
      return E_FAIL;
    HRESULT hr = LoadThumbWebPFromMemory(buf.data(), buf.size(), 65535, pData);
    if (SUCCEEDED(hr)) {
      pData->isBlurry = false;
      pData->loaderName = L"WebP (Fast)";
    }
    return hr;
  } else if (format == L"BMP" || format == L"TGA" || format == L"GIF" ||
             format == L"PNG" || format == L"QOI" || format == L"PNM" ||
             format == L"WBMP") {
    std::vector<uint8_t> buf;
    if (!ReadFileToVector(filePath, buf))
      return E_FAIL;

    uint32_t w, h;
    bool ok = false;
    if (format == L"GIF")
      ok =
          WuffsLoader::DecodeGIF(buf.data(), buf.size(), &w, &h, pData->pixels);
    else if (format == L"BMP")
      ok =
          WuffsLoader::DecodeBMP(buf.data(), buf.size(), &w, &h, pData->pixels);
    else if (format == L"TGA")
      ok =
          WuffsLoader::DecodeTGA(buf.data(), buf.size(), &w, &h, pData->pixels);
    else if (format == L"PNG")
      ok =
          WuffsLoader::DecodePNG(buf.data(), buf.size(), &w, &h, pData->pixels);
    else if (format == L"QOI")
      ok =
          WuffsLoader::DecodeQOI(buf.data(), buf.size(), &w, &h, pData->pixels);
    else if (format == L"PNM")
      ok = WuffsLoader::DecodeNetpbm(buf.data(), buf.size(), &w, &h,
                                     pData->pixels);
    else if (format == L"WBMP")
      ok = WuffsLoader::DecodeWBMP(buf.data(), buf.size(), &w, &h,
                                   pData->pixels);

    if (ok) {
      pData->width = w;
      pData->height = h;
      pData->stride = w * 4;
      pData->origWidth = w;
      pData->origHeight = h;
      pData->isValid = true;
      pData->isBlurry = false;
      pData->loaderName = L"Wuffs";
      return S_OK;
    }
  }

  else if (format == L"JXL" ||
           ((format == L"Unknown") && ext.ends_with(L".jxl"))) {
    // [v4.1] JXL Fast Pass: Use DC-Only Decode (1:8)
    std::vector<uint8_t> buf;
    if (!ReadFileToVector(filePath, buf))
      return E_FAIL;

    // FastPass is user-visible too, so do not allow Titan's fake base here.
    HRESULT hr = LoadThumbJXL_DC(buf.data(), buf.size(), pData, nullptr, false);
    if (SUCCEEDED(hr)) {
      // pData->isBlurry and loaderName already set inside LoadThumbJXL_DC
      // isBlurry=true (DC), Name="libjxl (DC)"
      return S_OK;
    } else {
      // Fallback: If Modular/DC-fail, try existing Full Decode path (up to a
      // limit?) or just fail? User requested: "Immediately degrade to Scout
      // Full Decode (if small enough)" But LoadFastPass IS Scout. So we try
      // Full Decode here if DC failed. Re-using specific logic block for Full
      // Decode: Note: buf is already loaded.
      return E_FAIL; // For now, fail to let Heavy Lane handle it if DC fails.
                     // Or should we implement the fallback here?
                     // Let's implement fallback for < 10MP?
      // Actually, if DC fails, it's likely Modular. Modular decode is fast
      // enough? Implementation Plan said: "Fallback to Full Decode (if small
      // enough)" Let's stick to E_FAIL for safety in first pass. If DC fails,
      // returned invalid.
    }
    return E_FAIL;
  } else if (format == L"RAW") {
    // [v9.0] RAW Fast Pass: Use Embedded Preview
    QuickView::Codec::DecodeContext ctx;
    ctx.forcePreview = true;

    struct RawAllocCtx {
      ThumbData *p;
    };
    RawAllocCtx ractx = {pData};
    ctx.allocator = {.pfn = [](void *c, size_t s) -> uint8_t * {
                       auto *p = static_cast<RawAllocCtx *>(c)->p;
                       p->pixels.resize(s);
                       return p->pixels.data();
                     },
                     .ctx = &ractx};

    QuickView::Codec::DecodeResult res;
    HRESULT hr = QuickView::Codec::RawCodec::Load(filePath, ctx, res);

    if (SUCCEEDED(hr)) {
      pData->width = res.width;
      pData->height = res.height;
      pData->stride = res.stride;
      pData->isValid = true;
      pData->loaderName = res.metadata.LoaderName;
      pData->isBlurry = false; // Previews are reasonably sharp
      return S_OK;
    }
    // If fail, fall through to E_FAIL (HeavyLane will pick it up)
    return E_FAIL;
  }

  // [Module B] Fast SVG Path
  else if (format == L"SVG") {
    using namespace QuickView;
    std::unique_ptr<RawImageFrame> pFrame(new (std::nothrow) RawImageFrame());
    if (!pFrame)
      return E_OUTOFMEMORY;

    // Smart Sizing (Delegate to LoadToFrame logic via -1)

    // We restore w, h variables because they are used later for
    // pData->origWidth
    uint32_t w = 0, h = 0;
    GetSvgDimensions(filePath, &w, &h);

    int targetW = -1;
    int targetH = -1;

    // Use LoadToFrame (Hybrid D2D Path) on Current Thread
    HRESULT hr = LoadToFrame(filePath, pFrame.get(), nullptr, targetW, targetH,
                             &pData->loaderName, {}, nullptr);

    if (SUCCEEDED(hr)) {
      pData->width = pFrame->width;
      pData->height = pFrame->height;
      pData->stride = pFrame->stride;
      pData->origWidth = (w > 0) ? w : pFrame->width;
      pData->origHeight = (h > 0) ? h : pFrame->height;

      size_t size = (size_t)pData->stride * pData->height;
      pData->pixels.resize(size);
      if (pFrame->pixels)
        memcpy(pData->pixels.data(), pFrame->pixels, size);

      // pData->format = DXGI_FORMAT_B8G8R8A8_UNORM; // Not a member

      pData->isValid = true;
      pData->isBlurry = false;
    }

    return hr;
  }

  return E_FAIL;
}

// [Optimization] Fast Multi-Replacement Utility
// Avoids O(N^2) complexity of iterative std::string::replace by using
// single-pass construction
template <typename Container>
static void MultiReplace(std::string &str, const Container &replacements) {
  if (replacements.empty() || str.empty())
    return;

  for (auto const &[oldVal, newVal] : replacements) {
    if (oldVal.empty())
      continue;

    size_t firstMatch = str.find(oldVal);
    if (firstMatch == std::string::npos)
      continue;

    std::string result;
    // Pre-allocate to avoid reallocations
    result.reserve(str.size() + (newVal.size() > oldVal.size() ? 1024 : 0));

    // Append part before first match
    result.append(str, 0, firstMatch);
    result.append(newVal);

    size_t pos = firstMatch + oldVal.length();
    size_t matchPos;
    while ((matchPos = str.find(oldVal, pos)) != std::string::npos) {
      result.append(str, pos, matchPos - pos);
      result.append(newVal);
      pos = matchPos + oldVal.length();
    }

    result.append(str, pos, str.length() - pos);
    str = std::move(result);
  }
}

static std::string_view GetSvgRootTag(std::string_view xml) {
  const size_t svgPos = xml.find("<svg");
  if (svgPos == std::string_view::npos)
    return {};

  size_t pos = svgPos + 4;
  bool inQuote = false;
  char quote = '\0';
  while (pos < xml.size()) {
    const char ch = xml[pos];
    if (inQuote) {
      if (ch == quote) {
        inQuote = false;
      }
    } else {
      if (ch == '"' || ch == '\'') {
        inQuote = true;
        quote = ch;
      } else if (ch == '>') {
        return xml.substr(svgPos, pos - svgPos + 1);
      }
    }
    ++pos;
  }

  return {};
}

static std::string GetSvgAttrVal(const std::string &s, const char *attr) {
  std::string key = attr;
  key += "=\"";
  size_t pos = s.find(key);
  if (pos == std::string::npos)
    return "";
  pos += key.length();
  size_t end = s.find("\"", pos);
  if (end == std::string::npos)
    return "";
  return s.substr(pos, end - pos);
}

static std::string GetSvgRootAttrVal(const std::string &xml, const char *attr) {
  const std::string_view rootTag = GetSvgRootTag(xml);
  if (rootTag.empty())
    return "";
  return GetSvgAttrVal(std::string(rootTag), attr);
}

static bool TryParseSvgLengthToDip(const std::string &raw, float *out) {
  if (!out)
    return false;

  std::string s = raw;
  s.erase(0, s.find_first_not_of(" \t\r\n"));
  s.erase(s.find_last_not_of(" \t\r\n") == std::string::npos
              ? 0
              : s.find_last_not_of(" \t\r\n") + 1);
  if (s.empty())
    return false;

  char *endptr = nullptr;
  const float value = strtof(s.c_str(), &endptr);
  if (!endptr || endptr == s.c_str() || !std::isfinite(value))
    return false;

  while (*endptr && isspace((unsigned char)*endptr))
    ++endptr;
  std::string unit(endptr);
  std::transform(unit.begin(), unit.end(), unit.begin(),
                 [](unsigned char ch) { return (char)std::tolower(ch); });

  constexpr float kDipPerInch = 96.0f;
  if (unit.empty() || unit == "px") {
    *out = value;
    return true;
  }
  if (unit == "mm") {
    *out = value * (kDipPerInch / 25.4f);
    return true;
  }
  if (unit == "cm") {
    *out = value * (kDipPerInch / 2.54f);
    return true;
  }
  if (unit == "in") {
    *out = value * kDipPerInch;
    return true;
  }
  if (unit == "pt") {
    *out = value * (kDipPerInch / 72.0f);
    return true;
  }
  if (unit == "pc") {
    *out = value * (kDipPerInch / 6.0f);
    return true;
  }
  if (unit == "q") {
    *out = value * (kDipPerInch / 101.6f);
    return true;
  }
  return false;
}

static bool TryParseSvgViewBoxSize(const std::string &vbStr, float *outW,
                                   float *outH) {
  if (!outW || !outH || vbStr.empty())
    return false;

  float values[4] = {};
  const char *cursor = vbStr.c_str();
  char *endptr = nullptr;
  for (int i = 0; i < 4; ++i) {
    while (*cursor && (isspace((unsigned char)*cursor) || *cursor == ','))
      ++cursor;
    if (!*cursor)
      return false;
    values[i] = strtof(cursor, &endptr);
    if (!endptr || endptr == cursor || !std::isfinite(values[i]))
      return false;
    cursor = endptr;
  }

  if (values[2] <= 0.0f || values[3] <= 0.0f)
    return false;
  *outW = values[2];
  *outH = values[3];
  return true;
}

// Helper: Parse SVG dimensions from memory buffer (Header only)
static void ParseSvgDimensions(std::string_view svgContent, float &outW, float &outH) {
  outW = 512.0f;
  outH = 512.0f;
  const size_t probeLen = (std::min)(svgContent.size(), static_cast<size_t>(8192));
  const std::string xmlHead(svgContent.data(), probeLen);
  float w = 0.0f, h = 0.0f;
  const std::string wStr = GetSvgRootAttrVal(xmlHead, "width");
  const std::string hStr = GetSvgRootAttrVal(xmlHead, "height");
  const bool hasW = TryParseSvgLengthToDip(wStr, &w);
  const bool hasH = TryParseSvgLengthToDip(hStr, &h);
  if (hasW && hasH && w > 0.0f && h > 0.0f) {
    outW = w;
    outH = h;
    return;
  }
  const std::string vbStr = GetSvgRootAttrVal(xmlHead, "viewBox");
  float vbW = 0.0f, vbH = 0.0f;
  if (TryParseSvgViewBoxSize(vbStr, &vbW, &vbH)) {
    outW = vbW;
    outH = vbH;
  }
}

static bool GetSvgDimensionsFromMemory(const uint8_t *data, size_t size,
                                       uint32_t *width, uint32_t *height) {
  if (!data || size == 0 || !width || !height)
    return false;

  const size_t probeLen = (std::min)(size, static_cast<size_t>(4096));
  std::string header(reinterpret_cast<const char *>(data), probeLen);

  float w = 0, h = 0;
  std::string wStr = GetSvgRootAttrVal(header, "width");
  std::string hStr = GetSvgRootAttrVal(header, "height");
  const bool hasW = TryParseSvgLengthToDip(wStr, &w);
  const bool hasH = TryParseSvgLengthToDip(hStr, &h);

  if (hasW && hasH && w > 0.0f && h > 0.0f) {
    *width = (uint32_t)std::lround(w);
    *height = (uint32_t)std::lround(h);
    return true;
  }

  std::string vbStr = GetSvgRootAttrVal(header, "viewBox");
  float vbW = 0.0f, vbH = 0.0f;
  if (TryParseSvgViewBoxSize(vbStr, &vbW, &vbH)) {
    *width = (uint32_t)std::lround(vbW);
    *height = (uint32_t)std::lround(vbH);
    return true;
  }

  return false;
}

// Helper: Parse SVG dimensions using Regex (Header only)
static bool GetSvgDimensions(LPCWSTR filePath, uint32_t *width,
                             uint32_t *height) {
  if (!width || !height)
    return false;

  // Read first 4KB (usually contains header)
  HANDLE hFile = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return false;

  uint8_t buffer[4096];
  DWORD bytesRead = 0;
  ReadFile(hFile, buffer, sizeof(buffer), &bytesRead, nullptr);
  CloseHandle(hFile);

  return GetSvgDimensionsFromMemory(buffer, bytesRead, width, height);
}

// Helper: Parse AVIF dimensions from memory buffer using libavif (Header only)
static bool GetAVIFDimensionsFromMemory(const uint8_t *data, size_t size,
                                        uint32_t *width, uint32_t *height) {
  if (!data || size < 100 || !width || !height)
    return false;

  avifDecoder *decoder = avifDecoderCreate();
  if (!decoder)
    return false;

  bool success = false;
  if (avifDecoderSetIOMemory(decoder, data, size) == AVIF_RESULT_OK) {
    // [v6.9] Robust Header Parsing
    decoder->strictFlags = AVIF_STRICT_DISABLED;
    decoder->ignoreXMP = AVIF_TRUE;
    decoder->ignoreExif = AVIF_TRUE;

    if (avifDecoderParse(decoder) == AVIF_RESULT_OK) {
      *width = decoder->image->width;
      *height = decoder->image->height;
      success = true;
    }
  }
  avifDecoderDestroy(decoder);
  return success;
}

// Helper: Parse AVIF dimensions using libavif (Header only)
static bool GetAVIFDimensions(LPCWSTR filePath, uint32_t *width,
                              uint32_t *height) {
  if (!width || !height)
    return false;

  // [v6.9.4] Robust Probe: Read FULL file if small (<1MB) to ensure
  // 'moov'/'meta' are found. Otherwise read 64KB probe (increased from 16KB).
  HANDLE hFile = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return false;

  LARGE_INTEGER fileSize;
  if (!GetFileSizeEx(hFile, &fileSize)) {
    CloseHandle(hFile);
    return false;
  }

  DWORD bytesToRead = 65536; // Default Probe 64KB
  if (fileSize.QuadPart < 1024 * 1024) {
    bytesToRead = (DWORD)fileSize.QuadPart;
  }

  std::vector<uint8_t> buffer(bytesToRead);
  DWORD bytesRead = 0;
  ReadFile(hFile, buffer.data(), bytesToRead, &bytesRead, nullptr);
  CloseHandle(hFile);

  return GetAVIFDimensionsFromMemory(buffer.data(), bytesRead, width, height);
}

// Helper: Read Big-Endian uint32
static uint32_t ReadBE32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// Helper: Parse ISOBMFF from memory buffer to find HEIC/AVIF dimensions (ispe box)
static bool GetISOBMFFDimensionsFromMemory(const uint8_t *data, size_t size,
                                           uint32_t *width, uint32_t *height) {
  if (!data || size < 12 || !width || !height)
    return false;

  const size_t probeLen = (std::min)(size, static_cast<size_t>(65536));
  const uint8_t *p = data;
  const uint8_t *end = p + probeLen;

  // Simple robust scan: Look for 'meta' -> 'iprp' -> 'ipco' -> 'ispe'
  // Recursive scanning is best, but for 64KB head, we can just linear scan
  // top-level and recurse or Flatten. For simplicity and robustness against
  // malformed offsets, we will look for 'ipco' then 'ispe'. Actually, simply
  // scanning for ALL 'ispe' boxes within the buffer is fairly safe because
  // 'ispe' shouldn't appear randomly. But to be correct, let's parse boxes.

  // Helper to peek boxes
  uint64_t maxPixels = 0;
  uint32_t maxW = 0;
  uint32_t maxH = 0;

  auto parse_boxes = [&](auto &&self, const uint8_t *start,
                         const uint8_t *end) -> void {
    const uint8_t *curr = start;
    while (curr + 8 <= end) {
      uint32_t size = ReadBE32(curr);
      uint32_t type = ReadBE32(curr + 4);

      if (size == 1) { // 64-bit large size
        if (curr + 16 > end)
          break;
        uint64_t largeSize =
            ((uint64_t)ReadBE32(curr + 8) << 32) | ReadBE32(curr + 12);
        // We can't really skip vast sizes in a 64KB buffer, so we treat it as
        // container boundary or skip. For header parsing, we usually don't need
        // 64-bit boxes unless it's mdat. Just check type.
        if (type == 0x6970636f) { // ipco
          self(self, curr + 16,
               end); // Recurse into body (truncated to buffer end)
        } else if (type == 0x6d657461 || type == 0x69707270) { // meta, iprp
          self(self, curr + 16, end);
        }
        // Skip
        curr += (largeSize > 0xFFFFFFFF) ? 0xFFFFFFFF : (size_t)largeSize;
        // (Actually pointer math might wrap/overflow if wrong, but we check
        // bounds in loop)
        continue; // Break inner loop if overflow?
      } else if (size < 8)
        break; // Invalid

      // Boundary check
      if (curr + size > end) {
        // Partial box? If it's a container we care about, we might still parse
        // what we have. If it's ipco/meta/iprp, proceed.
        if (type == 0x6970636f || type == 0x6d657461 || type == 0x69707270) {
          // Recurse into the rest of buffer
          self(self, curr + 8, end);
        }
        break;
      }

      if (type == 0x69737065) { // ispe
        if (size >= 20) {
          uint32_t w = ReadBE32(curr + 12);
          uint32_t h = ReadBE32(curr + 16);
          uint64_t px = (uint64_t)w * h;
          if (px > maxPixels) {
            maxPixels = px;
            maxW = w;
            maxH = h;
          }
        }
      } else if (type == 0x6d657461) { // meta
        self(self, curr + 8 + 4,
             curr + size); // meta often has 4 byte version/flags after header
      } else if (type == 0x69707270 || type == 0x6970636f) { // iprp, ipco
        self(self, curr + 8, curr + size);
      }

      curr += size;
    }
  };

  parse_boxes(parse_boxes, p, end);

  if (maxPixels > 0) {
    *width = maxW;
    *height = maxH;
    return true;
  }

  return false;
}

static bool GetISOBMFFDimensions(LPCWSTR filePath, uint32_t *width,
                                 uint32_t *height) {
  if (!width || !height)
    return false;

  HANDLE hFile = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return false;

  DWORD bytesToRead = 65536;
  std::vector<uint8_t> buffer(bytesToRead);
  DWORD bytesRead = 0;

  const BOOL ok = ReadFile(hFile, buffer.data(), bytesToRead, &bytesRead, nullptr);
  CloseHandle(hFile);
  if (!ok)
    return false;

  return GetISOBMFFDimensionsFromMemory(buffer.data(), bytesRead, width, height);
}

static void ClassifyImageHeader(CImageLoader &loader, LPCWSTR filePath,
                                const uint8_t *memoryData, size_t memorySize,
                                CImageLoader::ImageHeaderInfo &result) {
  using ImageType = CImageLoader::ImageType;

  // Check for embedded thumbnail (RAW files always have, JPEG may have)
  result.hasEmbeddedThumb =
      (result.format == L"RAW" || result.format == L"TIFF");
  if (result.format == L"JPEG" && result.fileSize > 100 * 1024) {
    result.hasEmbeddedThumb = true;
  }

  // === Classification Matrix (v3.2) ===
  int64_t pixels = result.GetPixelCount();

  if (result.format == L"JXL") {
    bool isSmall = (result.fileSize < 1048576) && (pixels < 2000000);
    result.type = isSmall ? ImageType::TypeA_Sprint : ImageType::TypeB_Heavy;
  } else if (result.format == L"JPEG" || result.format == L"BMP") {
    result.type = (pixels > 0 && pixels <= 8500000) ? ImageType::TypeA_Sprint
                                                    : ImageType::TypeB_Heavy;
  } else if (result.format == L"PNG" || result.format == L"WebP" ||
             result.format == L"GIF") {
    result.type = (pixels <= 4000000) ? ImageType::TypeA_Sprint
                                      : ImageType::TypeB_Heavy;
  } else if (result.format == L"RAW" || result.format == L"TIFF") {
    result.hasEmbeddedThumb = true;
    int previewW = 0, previewH = 0;
    if (SUCCEEDED(loader.GetEmbeddedPreviewInfo(filePath, &previewW, &previewH))) {
      result.embeddedPreviewWidth = previewW;
      result.embeddedPreviewHeight = previewH;
      result.embeddedPreviewIsJpeg = true;

      int64_t previewPixels = (int64_t)previewW * previewH;
      result.type = (previewPixels > 0 && previewPixels < 2'000'000)
                        ? ImageType::TypeA_Sprint
                        : ImageType::TypeB_Heavy;
    } else {
      result.type = ImageType::TypeB_Heavy;
    }
  } else if (result.format == L"AVIF" || result.format == L"HEIC") {
    result.type = (pixels > 0 && pixels <= 4000000) ? ImageType::TypeA_Sprint
                                                    : ImageType::TypeB_Heavy;
  } else if (result.format == L"SVG") {
    uint32_t w = 0, h = 0;
    bool gotDims = (memoryData && memorySize > 0)
                       ? GetSvgDimensionsFromMemory(memoryData, memorySize, &w, &h)
                       : GetSvgDimensions(filePath, &w, &h);
    if (gotDims) {
      result.width = w;
      result.height = h;
    } else {
      result.width = 512;
      result.height = 512;
    }
    result.type = (result.fileSize <= 512 * 1024) ? ImageType::TypeA_Sprint
                                                  : ImageType::TypeB_Heavy;
  } else {
    if (result.fileSize < 2 * 1024 * 1024 && pixels < 2100000) {
      result.type = ImageType::TypeA_Sprint;
    } else if (result.width > 0) {
      result.type = ImageType::TypeB_Heavy;
    }
  }

  if (result.width > static_cast<int>(QuickView::kMaxProbeStandardAxisLimit) ||
      result.height > static_cast<int>(QuickView::kMaxProbeStandardAxisLimit)) {
    result.type = ImageType::TypeB_Heavy;
  }
}

// ============================================================================
// Pre-flight Check (v3.1) - Fast header classification
// ============================================================================
CImageLoader::ImageHeaderInfo CImageLoader::PeekHeaderFromMemory(
    LPCWSTR filePath, const uint8_t *data, size_t size) {
  ImageHeaderInfo result;
  if (!filePath)
    return result;

  if (!data || size == 0 || wcschr(filePath, L'|') != nullptr) {
    return PeekHeader(filePath);
  }

  result.fileSize = size;
  result.format = DetectFormatFromHeaderBytes(filePath, data, size);
  if (result.format == L"Unknown")
    return result;

  if (result.format == L"RAW") {
    return PeekHeader(filePath);
  }

  ImageInfo info;
  if (SUCCEEDED(GetImageInfoFastFromMemory(data, size, &info, nullptr))) {
    result.width = info.width;
    result.height = info.height;
    result.exifOrientation = info.exifOrientation;
  }

  if (result.width == 0) {
    if (result.format == L"AVIF") {
      uint32_t w = 0, h = 0;
      if (GetAVIFDimensionsFromMemory(data, size, &w, &h) ||
          GetISOBMFFDimensionsFromMemory(data, size, &w, &h)) {
        result.width = w;
        result.height = h;
      }
    } else if (result.format == L"HEIC") {
      uint32_t w = 0, h = 0;
      if (GetISOBMFFDimensionsFromMemory(data, size, &w, &h)) {
        result.width = w;
        result.height = h;
      }
    }
  }

  ClassifyImageHeader(*this, filePath, data, size, result);
  return result;
}

CImageLoader::ImageHeaderInfo CImageLoader::PeekHeader(LPCWSTR filePath) {
  ImageHeaderInfo result;
  if (!filePath)
    return result;

  std::wstring physicalPath = filePath;
  uint32_t multiPageIndex = 0;
  bool isMultiPageVirtual = ResolveMultiPageVirtualPath(filePath, physicalPath, multiPageIndex);
  if (isMultiPageVirtual) {
    result.type = ImageType::TypeA_Sprint;
    result.fileSize = QuickView::QueryFileSize(physicalPath.c_str());
    result.format = DetectFormatFromContent(physicalPath.c_str());
    result.width = 1693;
    result.height = 2472;
    return result;
  }

  // === Archive VFS Support ===
  std::wstring pathStr(filePath);
  if (pathStr.find(L"|") != std::wstring::npos) {
    result.type = ImageType::TypeA_Sprint; // VFS entries route through memory
                                           // decoder usually small enough

    std::wstring archivePath;
    size_t entryIndex;
    if (FileNavigator::ParseVirtualPath(pathStr, archivePath, entryIndex)) {
      QuickView::IArchive *archive = g_navigator.GetArchive();
      // Thread-safety: Reading from already valid archive metadata is generally
      // safe
      if (archive && archive->IsValid() &&
          archivePath == g_navigator.m_archivePath) {
        if (entryIndex < archive->GetEntryCount()) {
          result.fileSize = archive->GetEntry(entryIndex).uncompSize;
        }
      }
    }

    // Zero-allocation extension extraction for format guessing
    size_t lastDot = pathStr.find_last_of(L".");
    if (lastDot != std::wstring::npos) {
      std::wstring ext = pathStr.substr(lastDot);
      std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
      if (ext == L".png" || ext == L".apng")
        result.format = L"PNG";
      else if (ext == L".gif")
        result.format = L"GIF";
      else if (ext == L".webp")
        result.format = L"WEBP";
      else if (ext == L".avif" || ext == L".avifs")
        result.format = L"AVIF";
      else if (ext == L".jxl")
        result.format = L"JXL";
      else if (ext == L".emf" || ext == L".emz")
        result.format = L"EMF";
      else if (ext == L".wmf" || ext == L".wmz")
        result.format = L"WMF";
      else
        result.format = L"JPEG"; // Fallback
    } else {
      result.format = L"JPEG";
    }

    // [v6.0.8] Set minimum dimensions to prevent Layout/Titan logic from
    // stalling on 0x0
    result.width = 1693; // Assume typical smartphone photo for layout hint
    result.height = 2472;

    return result;
  }

  // Get file size
  result.fileSize = QuickView::QueryFileSize(filePath);

  // [v9.3] Use extension-first format detection (handles RAW correctly)
  result.format = DetectFormatFromContent(filePath);
  if (result.format == L"Unknown")
    return result;

  // Try to get dimensions from fast header parsing
  ImageInfo info;
  if (SUCCEEDED(GetImageInfoFast(filePath, &info))) {
    result.width = info.width;
    result.height = info.height;
    result.exifOrientation = info.exifOrientation;
  }

  // [v6.6 Fix] AVIF/HEIC: Try to get real dimensions using libavif (for AVIF)
  // or ISOBMFF parser (for HEIC)
  if (result.width == 0) {
    if (result.format == L"AVIF") {
      uint32_t w = 0, h = 0;
      if (GetAVIFDimensions(filePath, &w, &h) ||
          GetISOBMFFDimensions(filePath, &w, &h)) {
        result.width = w;
        result.height = h;
      }
    } else if (result.format == L"HEIC") {
      uint32_t w = 0, h = 0;
      if (GetISOBMFFDimensions(filePath, &w, &h)) {
        result.width = w;
        result.height = h;
      }
    }
  }

  ClassifyImageHeader(*this, filePath, nullptr, 0, result);
  return result;
}

// ============================================================================
// [Direct D2D] Zero-Copy Loading Implementation
// ============================================================================
// This is the new primary loading API for the Direct D2D rendering pipeline.
// It decodes images directly to RawImageFrame, bypassing WIC where possible.
// ============================================================================

// Removed from here - moved to top of file
// #include "FileNavigator.h" // For ParseVirtualPath
// extern FileNavigator g_navigator;

HRESULT CImageLoader::LoadToFrame(
    LPCWSTR filePath, QuickView::RawImageFrame *outFrame, QuantumArena *arena,
    int targetWidth, int targetHeight, std::wstring *pLoaderName,
    CancelPredicate checkCancel, ImageMetadata *pMetadata, bool allowFakeBase,
    bool isTitanMode, float targetHdrHeadroomStops,
    QuickView::ColorPrimaries targetPrimaries,
    std::shared_ptr<QuickView::MappedFile> existingMmf,
    bool preserveFloat) {
  using namespace QuickView;

  if (!filePath || !outFrame)
    return E_INVALIDARG;

  DecodeContext ctx;
  ctx.onAuxLayerReady = outFrame->onAuxLayerReady;
  outFrame->onAuxLayerReady.Clear();
  struct AuxLayerCtxGuard {
    QuickView::AuxLayerCallback &cb;
    ~AuxLayerCtxGuard() { cb.DestroyCtx(); }
  } auxLayerGuard{ctx.onAuxLayerReady};

  // Reset output frame
  outFrame->Release();

  // Helper: Allocate memory (Always aligned)
  auto AllocateBuffer = [&](size_t size) -> uint8_t * {
    if (arena) {
      uint8_t *ptr = static_cast<uint8_t *>(arena->Allocate(size, 64));
      // Note: Arena::Allocate uses _aligned_malloc on overflow.
      return ptr;
    } else {
      return static_cast<uint8_t *>(_aligned_malloc(size, 64));
    }
  };

  // === Archive VFS Support & Multi-page Virtual Paths ===
  std::wstring pathStr(filePath);
  std::wstring multiPageHost;
  uint32_t multiPageIdx = 0;
  const bool isMultiPageVirtual = ResolveMultiPageVirtualPath(filePath, multiPageHost, multiPageIdx);
  if (pathStr.find(L"|") != std::wstring::npos && !isMultiPageVirtual) {
    std::wstring archivePath;
    size_t entryIndex;
    if (FileNavigator::ParseVirtualPath(pathStr, archivePath, entryIndex)) {
      QV_LOG("LoadToFrame_Archive",
             TraceLoggingWideString(archivePath.c_str(), "Archive"),
             TraceLoggingUInt64(entryIndex, "Index"));
      QuickView::IArchive *archive = g_navigator.GetArchive();
      std::shared_ptr<QuickView::IArchive> cachedArchive;
      if (!archive || archivePath != g_navigator.m_archivePath) {
        cachedArchive = QuickView::IArchive::OpenCached(archivePath);
        archive = cachedArchive.get();
      }

      if (archive && archive->IsValid() &&
          entryIndex < archive->GetEntryCount()) {
        const QuickView::ArchiveEntry &entry = archive->GetEntry(entryIndex);
        size_t rawSize = entry.uncompSize;

        // Zero-allocation buffer provisioning (No new/delete needed here)
        uint8_t *rawData = AllocateBuffer(rawSize);

        size_t written = archive->ExtractEntry(entryIndex, rawData, rawSize);
        if (rawData && written > 0) {
          QV_LOG("LoadToFrame_Extracted", TraceLoggingUInt64(written, "Size"));
          const std::wstring entryName = archive->GetEntryName(entryIndex);
          HRESULT hr = LoadToFrameFromMemory(
              rawData, written, outFrame, arena, targetWidth, targetHeight,
              pLoaderName, pMetadata, targetHdrHeadroomStops, nullptr, preserveFloat,
              entryName.empty() ? nullptr : entryName.c_str());
          // rawData lifecycle is managed by LoadToFrameFromMemory or the Arena.
          // No manual delete here!
          if (!arena)
            _aligned_free(rawData); // Fallback free if arena was null
          return hr;
        } else {
        }
        if (!arena && rawData)
          _aligned_free(rawData);
      }
      return E_FAIL;
    }
  }
  // ===========================

  LPCWSTR physicalFilePath = isMultiPageVirtual ? multiPageHost.c_str() : filePath;
  const bool hasValidMmf = (existingMmf && existingMmf->IsValid() &&
                            existingMmf->data() && existingMmf->size() > 0);

  // Detect format from magic bytes (reusing existing MMF if available)
  std::wstring format =
      hasValidMmf ? DetectFormatFromHeaderBytes(physicalFilePath, existingMmf->data(),
                                                existingMmf->size())
                  : DetectFormatFromContent(physicalFilePath);

  // Helper: Setup deleter based on allocation source
  auto SetupDeleter = [&](uint8_t *ptr) {
    if (arena && arena->Owns(ptr)) {
      // Arena memory - no explicit free needed (Arena manages lifecycle)
      outFrame->memoryDeleter.Clear();
    } else {
      // Heap memory (either from Arena overflow or direct _aligned_malloc)
      // MUST use _aligned_free
      outFrame->memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
    }
  };

  // [v4.2] Unified Codec Dispatch
  ctx.allowAlignedHeapDetach = (arena == nullptr);
  ctx.allocator.ctx = arena;
  ctx.allocator.pfn = [](void *c, size_t s) -> uint8_t * {
    auto *a = static_cast<QuantumArena *>(c);
    if (a)
      return static_cast<uint8_t *>(a->Allocate(s, 64));
    return static_cast<uint8_t *>(_aligned_malloc(s, 64));
  };
  ctx.freeFunc.ctx = arena;
  ctx.freeFunc.pfn = [](void *c, uint8_t *p) {
    if (!p)
      return;
    auto *a = static_cast<QuantumArena *>(c);
    if (a && a->Owns(p))
      return;
    _aligned_free(p);
  };
  ctx.checkCancel = checkCancel;
  ctx.targetWidth = targetWidth; // Pass scaling request
  ctx.targetHeight = targetHeight;
  ctx.pLoaderName = pLoaderName;
  ctx.pMetadata =
      pMetadata; // [v5.3] Pass metadata pointer to Collect Metadata directly
  ctx.forceRenderFull = true; // [v10] Ensure HeavyLane base layer decode does
                              // not abort for large non-DC JXLs
  ctx.allowFakeBase =
      allowFakeBase; // [v10.1] Pass the fallback behavior override
  ctx.isTitanMode = isTitanMode;
  ctx.preserveFloat = preserveFloat;
  ctx.targetHdrHeadroomStops = targetHdrHeadroomStops;
  ctx.targetPrimaries = targetPrimaries;
  ctx.sourceMmf = std::move(existingMmf);
  if (isMultiPageVirtual) {
    ctx.pageIndex = multiPageIdx;
  } else if (format == L"ICO") {
    ctx.pageIndex = 0xFFFFu; // Default multi-size ICO to Contact Sheet overview
  }
  if (targetWidth > 0) {
    ctx.dpiScale = (std::clamp)(static_cast<float>(targetWidth) / 1400.0f, 1.0f, 2.5f);
  }

  DecodeResult res;
  HRESULT hrUnified = LoadImageUnified(physicalFilePath, ctx, res);

  if (hrUnified == E_ABORT || hrUnified == E_OUTOFMEMORY)
    return hrUnified;
  if (SUCCEEDED(hrUnified)) {
    // [v5.0] Extract loader name from unified result
    if (pLoaderName && !res.metadata.LoaderName.empty()) {
      *pLoaderName = res.metadata.LoaderName;
    }

    // [v10.5] Animation Support
    if (res.animator) {
      outFrame->animator = std::move(res.animator);
      outFrame->frameMeta = res.frameMeta;
    }

    if (pMetadata) {
      *pMetadata = res.metadata;
      // [v5.3 Fix] Ensure FileSize is populated for Info Panel "Disk" row
      if (pMetadata->FileSize == 0) {
        PopulateFileStats(physicalFilePath, pMetadata);
      }
      // [Fix] Final Guarantee: Format must not be empty for extension mismatch
      // check
      if (pMetadata->Format.empty()) {
        pMetadata->Format = format;
      }
    }

    // [Fix] Software Downscale if Unified Codec ignored target dimensions
    if ((res.format == PixelFormat::BGRA8888 || res.format == PixelFormat::BGRX8888) &&
        targetWidth > 0 && targetHeight > 0 &&
        ((int)res.width > targetWidth || (int)res.height > targetHeight)) {

      // Calculate proportional scale to fit within target
      float scaleW = (float)targetWidth / res.width;
      float scaleH = (float)targetHeight / res.height;
      float scale = (std::min)(scaleW, scaleH);

      int finalW = (int)(res.width * scale + 0.5f);
      int finalH = (int)(res.height * scale + 0.5f);
      if (finalW < 1)
        finalW = 1;
      if (finalH < 1)
        finalH = 1;

      int finalStride = CalculateAlignedStride(finalW, 4);
      size_t finalSize = (size_t)finalStride * finalH;
      uint8_t *resizedPixels = AllocateBuffer(finalSize);

      if (resizedPixels) {
        // Perform Resize
        ImageLoaderSimd::ResizeBilinear(res.pixels, res.width, res.height,
                                        res.stride, resizedPixels, finalW,
                                        finalH, finalStride);

        // Free the original huge buffer
        if (arena && arena->Owns(res.pixels)) {
          // It will be reclaimed when arena resets
        } else {
          _aligned_free(res.pixels);
        }

        res.pixels = resizedPixels;
        res.width = finalW;
        res.height = finalH;
        res.stride = finalStride;
        // res.metadata.FormatDetails += L" (SwRescaled)";
      }
    }

    outFrame->pixels = res.pixels;
    outFrame->width = res.width;
    outFrame->height = res.height;
    outFrame->stride = res.stride;
    outFrame->format = res.format;
    // [v5.4] Metadata
    outFrame->formatDetails = res.metadata.FormatDetails;
    outFrame->exifOrientation =
        res.metadata.ExifOrientation; // [v8.7] Propagate Orientation
    outFrame->iccProfile.assign(res.metadata.iccProfileData.begin(),
                                res.metadata.iccProfileData.end());

    outFrame->colorInfo = res.metadata.colorInfo;
    outFrame->hdrMetadata = res.metadata.hdrMetadata;

    // [v10.1] Always preserve source dimensions so Cache-First can distinguish full vs scaled hits
    outFrame->srcWidth = (res.metadata.Width > 0) ? static_cast<int>(res.metadata.Width) : outFrame->width;
    outFrame->srcHeight = (res.metadata.Height > 0) ? static_cast<int>(res.metadata.Height) : outFrame->height;
    outFrame->dpiX = res.metadata.DpiX;
    outFrame->dpiY = res.metadata.DpiY;
    outFrame->pageCount = res.metadata.PageCount;
    outFrame->currentPage = res.metadata.CurrentPage;
    outFrame->supportsVectorRoi = res.metadata.SupportsVectorRoi;
    outFrame->decoderPluginId = res.metadata.DecoderPluginId;
    outFrame->isIcoOverview = res.metadata.IsIcoOverview;
    outFrame->icoFrameSummary = res.metadata.IcoFrameSummary;

    // [GPU Pipeline] Bridge multi-layer composition data
    if (res.blendOp != GpuBlendOp::None && res.auxLayer) {
      outFrame->blendOp = res.blendOp;
      outFrame->shaderPayload = res.shaderPayload;
      // Setup deleter for aux layer pixel data
      if (res.auxLayer->pixels) {
        uint8_t *auxPtr = res.auxLayer->pixels;
        if (arena && arena->Owns(auxPtr)) {
          res.auxLayer->deleter = {};
        } else {
          res.auxLayer->deleter = QuickView::MemoryDeleter::FromAlignedFree();
        }
      }
      outFrame->auxLayer = std::move(res.auxLayer);
    }

    SetupDeleter(res.pixels);
    return S_OK;
  }
  // Fall through to SVG or WIC Fallback

  // ========================================================================
  // SVG Path (NanoSVG) - Re-Rasterization Support
  // ========================================================================
  // SVG is special: vector format, can rasterize at ANY target resolution.
  // This enables "lossless zoom" - re-rasterize when user zooms in.
  // ========================================================================
  if (format == L"SVG" || format == L"Unknown") {
    // Check file extension for SVG/SVGZ (magic detection might fail for XML)
    const std::wstring_view svgExt = QuickView::ExtensionOf(filePath);
    const bool isSvg = QuickView::ExtEqualsIgnoreCase(svgExt, L".svg") ||
                       QuickView::ExtEqualsIgnoreCase(svgExt, L".svgz");

    if (isSvg) {
      std::vector<uint8_t> fileData;
      if (!ReadFileToVector(filePath, fileData))
        return E_FAIL;

      if (checkCancel && checkCancel())
        return E_ABORT;

      // Inflate gzip-compressed SVGZ streams before sanitization
      if (fileData.size() >= 2 && fileData[0] == 0x1F && fileData[1] == 0x8B) {
        std::vector<uint8_t> inflated;
        if (!InflateGzip(fileData.data(), fileData.size(), inflated) ||
            inflated.empty()) {
          return E_FAIL;
        }
        fileData = std::move(inflated);
      }

      // Unwrap single-image <pattern><image/></pattern> wrappers into direct <image>
      // so static raster-wrapped SVGs (e.g. Figma/MasterGo exports) hit D2D fast-track.
      if (!fileData.empty()) {
        const std::string_view rawSvg(
            reinterpret_cast<const char *>(fileData.data()), fileData.size());
        if (auto unwrapped =
                QuickView::OffscreenWebView2::TryUnwrapSimplePatternImageSvg(rawSvg)) {
          fileData.assign(unwrapped->begin(), unwrapped->end());
        }
      }

      // Check WebView2 routing BEFORE D2D-specific XML sanitization/style inlining
      // so complex/animated/<pattern> SVGs keep their original XML untouched.
      if (!fileData.empty()) {
        const std::string_view rawSvg(
            reinterpret_cast<const char *>(fileData.data()), fileData.size());
        if (QuickView::OffscreenWebView2::NeedsFallback(rawSvg)) {
          float svgW = 512.0f;
          float svgH = 512.0f;
          ParseSvgDimensions(rawSvg, svgW, svgH);
          if (svgW <= 0.0f)
            svgW = 512.0f;
          if (svgH <= 0.0f)
            svgH = 512.0f;

          outFrame->format = PixelFormat::SVG_WEBVIEW;
          outFrame->width = static_cast<int>(std::lround(svgW));
          outFrame->height = static_cast<int>(std::lround(svgH));
          outFrame->stride = 0; // No pixels -- WebView2 renders via DComp composition
          outFrame->pixels = nullptr;

          outFrame->svg = std::make_unique<RawImageFrame::SvgData>();
          outFrame->svg->xmlData = std::move(fileData);
          outFrame->svg->viewBoxW = svgW;
          outFrame->svg->viewBoxH = svgH;

          if (pLoaderName)
            *pLoaderName = L"SVG (WebView2 DComp)";
          if (pMetadata) {
            pMetadata->LoaderName = L"SVG (WebView2 DComp)";
            pMetadata->Format = L"SVG";
            pMetadata->FormatDetails = L"Complex Vector (DComp)";
            pMetadata->Width = static_cast<UINT>(svgW);
            pMetadata->Height = static_cast<UINT>(svgH);
          }
          outFrame->formatDetails = L"Complex SVG";
          return S_OK;
        }
      }

      // Hybrid D2D SVG Path (D3D11 WARP Device Architecture)
      // Debugging: Added detailed HRESULT logs.

      // [Fix] Universal SVG Sanitizer & Style Inliner
      // Issues:
      // 1. Direct2D fails on non-ASCII IDs (Paint Server Resolution Failure).
      // 2. Direct2D ignores <style> in <defs>, causing missing fills (Black
      // Silhouette/Invisibility).
      if (!fileData.empty()) {
        std::string svgContent(fileData.begin(), fileData.end());

        // =========================================================
        // PHASE 1: ID SANITIZATION (Fix Broken Links)
        // =========================================================
        {
          std::vector<std::pair<std::string, std::string>> replacements;
          int count = 0;

          size_t pos_id = 0;
          while ((pos_id = svgContent.find("id=\"", pos_id)) !=
                 std::string::npos) {
            pos_id += 4;
            size_t end_id = svgContent.find("\"", pos_id);
            if (end_id == std::string::npos)
              break;

            std::string val = svgContent.substr(pos_id, end_id - pos_id);
            pos_id = end_id + 1;

            bool unsafe = false;
            for (unsigned char c : val) {
              if (c > 127) {
                unsafe = true;
                break;
              }
            }
            // Also consider spaces or weird symbols as unsafe for D2D
            // validation
            if (!unsafe && val.find_first_not_of(
                               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTU"
                               "VWXYZ0123456789_-.") != std::string::npos) {
              unsafe = true;
            }

            if (unsafe) {
              bool dup = false;
              for (const auto& [k, v] : replacements) {
                if (k == val) {
                  dup = true;
                  break;
                }
              }
              if (!dup) {
                char buf[64];
                sprintf_s(buf, "qv_fix_%d", count++);
                replacements.emplace_back(std::move(val), std::string(buf));
              }
            }
          }

          // Apply ID Replacements
          if (!replacements.empty()) {
            MultiReplace(svgContent, replacements);
            QV_LOG("SVG_Sanitize", TraceLoggingString("IDsSanitized", "Action"),
                   TraceLoggingInt32((int)replacements.size(), "Count"));
          }
        }

        // =========================================================
        // PHASE 2: STYLE INLINER (Fix Black Silhouette)
        // =========================================================
        // D2D ignores <style> in <defs>. We extract CSS rules from
        // <style> blocks and inline fill/stroke directly onto elements.
        // Uses string_view zero-copy parsing. No std::regex.
        // =========================================================
        {
          int inlinedCount = 0;

          // --- Utility lambdas (string_view based) ---
          auto SkipWS = [](std::string_view sv, size_t p) -> size_t {
            while (p < sv.size() && (sv[p] == ' ' || sv[p] == '\t' ||
                                     sv[p] == '\n' || sv[p] == '\r'))
              ++p;
            return p;
          };
          auto TrimSV = [](std::string_view sv) -> std::string_view {
            size_t s = 0, e = sv.size();
            while (s < e && (sv[s] == ' ' || sv[s] == '\t' || sv[s] == '\n' ||
                             sv[s] == '\r'))
              ++s;
            while (e > s && (sv[e - 1] == ' ' || sv[e - 1] == '\t' ||
                             sv[e - 1] == '\n' || sv[e - 1] == '\r'))
              --e;
            return sv.substr(s, e - s);
          };
          // Extract "prop: value" from a CSS body string_view
          auto ExtractCSSProp = [&](std::string_view body,
                                    const char *prop) -> std::string_view {
            size_t propLen = strlen(prop);
            size_t p = 0;
            while (p < body.size()) {
              size_t found = body.find(prop, p);
              if (found == std::string_view::npos)
                return {};
              // Ensure it's at property boundary (start of body or after ; or
              // whitespace)
              bool atBound = (found == 0) || body[found - 1] == ';' ||
                             body[found - 1] == ' ' ||
                             body[found - 1] == '\t' ||
                             body[found - 1] == '\n' ||
                             body[found - 1] == '\r' || body[found - 1] == '{';
              size_t afterKey = found + propLen;
              if (atBound && afterKey < body.size() && body[afterKey] == ':') {
                size_t valStart = afterKey + 1;
                // Skip whitespace after ':'
                while (valStart < body.size() &&
                       (body[valStart] == ' ' || body[valStart] == '\t'))
                  ++valStart;
                size_t valEnd = body.find(';', valStart);
                if (valEnd == std::string_view::npos)
                  valEnd = body.size();
                return TrimSV(body.substr(valStart, valEnd - valStart));
              }
              p = found + 1;
            }
            return {};
          };
          // Check if a multi-class attribute value contains a specific class
          // token
          auto HasClassToken = [](std::string_view classVal,
                                  std::string_view token) -> bool {
            size_t p = 0;
            while (p < classVal.size()) {
              // Skip leading whitespace
              while (p < classVal.size() &&
                     (classVal[p] == ' ' || classVal[p] == '\t'))
                ++p;
              if (p >= classVal.size())
                return false;
              size_t end = p;
              while (end < classVal.size() && classVal[end] != ' ' &&
                     classVal[end] != '\t')
                ++end;
              if (classVal.substr(p, end - p) == token)
                return true;
              p = end;
            }
            return false;
          };

          // Collected CSS rules: className -> {fill, stroke}
          struct CSSRule {
            std::string className;
            std::string fill;
            std::string stroke;
          };
          std::vector<CSSRule> cssRules;

          // --- Pass 1: Parse all <style> blocks ---
          size_t styleSearch = 0;
          while (true) {
            size_t styleStart = svgContent.find("<style", styleSearch);
            if (styleStart == std::string::npos)
              break;
            // Find end of opening tag '>'
            size_t tagClose = svgContent.find('>', styleStart);
            if (tagClose == std::string::npos)
              break;
            size_t contentStart = tagClose + 1;
            size_t styleEnd = svgContent.find("</style>", contentStart);
            if (styleEnd == std::string::npos)
              styleEnd = svgContent.find("</style", contentStart);
            if (styleEnd == std::string::npos)
              break;

            std::string_view styleBlock(svgContent.data() + contentStart,
                                        styleEnd - contentStart);

            // Parse CSS rules within this <style> block
            size_t rp = 0;
            while (rp < styleBlock.size()) {
              // Find '.' that starts a class selector
              size_t dot = styleBlock.find('.', rp);
              if (dot == std::string_view::npos)
                break;

              size_t nameStart = dot + 1;
              if (nameStart >= styleBlock.size())
                break;

              // Validate: class name must start with letter, underscore, or
              // hyphen
              char firstCh = styleBlock[nameStart];
              if (!isalpha((unsigned char)firstCh) && firstCh != '_' &&
                  firstCh != '-') {
                rp = nameStart;
                continue;
              }

              // Read class name (alphanumeric, underscore, hyphen)
              size_t nameEnd = nameStart;
              while (nameEnd < styleBlock.size()) {
                char c = styleBlock[nameEnd];
                if (isalnum((unsigned char)c) || c == '_' || c == '-')
                  ++nameEnd;
                else
                  break;
              }
              if (nameEnd == nameStart) {
                rp = nameEnd;
                continue;
              }

              std::string_view clsName =
                  styleBlock.substr(nameStart, nameEnd - nameStart);

              // Find opening brace
              size_t bo = styleBlock.find('{', nameEnd);
              if (bo == std::string_view::npos)
                break;
              size_t bc = styleBlock.find('}', bo);
              if (bc == std::string_view::npos)
                break;

              std::string_view body = styleBlock.substr(bo + 1, bc - bo - 1);

              // Extract fill and stroke
              std::string_view fillSV = ExtractCSSProp(body, "fill");
              std::string_view strokeSV = ExtractCSSProp(body, "stroke");

              if (!fillSV.empty() || !strokeSV.empty()) {
                CSSRule *rulePtr = nullptr;
                for (auto &existing : cssRules) {
                  if (existing.className == clsName) {
                    rulePtr = &existing;
                    break;
                  }
                }
                if (!rulePtr) {
                  cssRules.push_back(CSSRule{std::string(clsName), {}, {}});
                  rulePtr = &cssRules.back();
                }
                if (!fillSV.empty() && rulePtr->fill.empty())
                  rulePtr->fill = std::string(fillSV);
                if (!strokeSV.empty() && rulePtr->stroke.empty())
                  rulePtr->stroke = std::string(strokeSV);
              }

              rp = bc + 1;
            }

            styleSearch = styleEnd + 8; // skip "</style>"
          }

          // --- Pass 2: Inline extracted rules onto elements ---
          if (!cssRules.empty()) {
            // Build injection map: for each class, build the attribute prefix
            // string e.g. fill="url(#ID)" stroke="#000"
            struct Injection {
              std::string className;
              std::string attrPrefix;
            };
            std::vector<Injection> injections;
            injections.reserve(cssRules.size());
            for (const auto &rule : cssRules) {
              std::string prefix;
              if (!rule.fill.empty()) {
                prefix += "fill=\"";
                prefix += rule.fill;
                prefix += "\" ";
              }
              if (!rule.stroke.empty()) {
                prefix += "stroke=\"";
                prefix += rule.stroke;
                prefix += "\" ";
              }
              if (!prefix.empty()) {
                injections.push_back({rule.className, std::move(prefix)});
              }
            }

            // Scan for class= attributes and inject
            // We rebuild the string once, processing all class= occurrences
            std::string result;
            result.reserve(svgContent.size() + svgContent.size() / 8);
            size_t lastCopy = 0;
            size_t scanPos = 0;

            while (scanPos < svgContent.size()) {
              // Find "class" keyword
              size_t classPos = svgContent.find("class", scanPos);
              if (classPos == std::string::npos)
                break;

              // Skip whitespace and '='
              size_t eq = SkipWS(svgContent, classPos + 5);
              if (eq >= svgContent.size() || svgContent[eq] != '=') {
                scanPos = classPos + 5;
                continue;
              }
              size_t qStart = SkipWS(svgContent, eq + 1);
              if (qStart >= svgContent.size())
                break;

              // Determine quote character (" or ' or none)
              char quote = svgContent[qStart];
              size_t valStart, valEnd;
              if (quote == '"' || quote == '\'') {
                valStart = qStart + 1;
                valEnd = svgContent.find(quote, valStart);
                if (valEnd == std::string::npos) {
                  scanPos = valStart;
                  continue;
                }
              } else {
                // No quote: value runs until whitespace or '>' or '/'
                valStart = qStart;
                valEnd = valStart;
                while (
                    valEnd < svgContent.size() && svgContent[valEnd] != ' ' &&
                    svgContent[valEnd] != '\t' && svgContent[valEnd] != '>' &&
                    svgContent[valEnd] != '/' && svgContent[valEnd] != '\n')
                  ++valEnd;
              }

              std::string_view classVal(svgContent.data() + valStart,
                                        valEnd - valStart);

              // Check each injection rule
              std::string prefixToInject;
              for (auto &inj : injections) {
                if (HasClassToken(classVal, inj.className)) {
                  prefixToInject += inj.attrPrefix;
                  inlinedCount++;
                }
              }

              if (!prefixToInject.empty()) {
                // Copy everything up to "class", inject prefix, then continue
                result.append(svgContent, lastCopy, classPos - lastCopy);
                result.append(prefixToInject);
                // Copy the class attribute itself unchanged
                size_t attrEnd =
                    (quote == '"' || quote == '\'') ? valEnd + 1 : valEnd;
                result.append(svgContent, classPos, attrEnd - classPos);
                lastCopy = attrEnd;
              }

              scanPos = (quote == '"' || quote == '\'') ? valEnd + 1 : valEnd;
            }

            if (inlinedCount > 0) {
              result.append(svgContent, lastCopy, svgContent.size() - lastCopy);
              svgContent = std::move(result);
            }
          }

          if (inlinedCount > 0) {
            QV_LOG("SVG_Style", TraceLoggingString("Inlined", "Action"),
                   TraceLoggingInt32(inlinedCount, "Count"));
          }
        }

        // =========================================================
        // PHASE 3: CURRENTCOLOR RESOLUTION (Fix Modern Icon Sets)
        // =========================================================
        // Direct2D SVG parser fails or renders transparent on CSS 'currentColor'.
        // Modern icon libraries (e.g. Fluent UI system icons) use fill="currentColor".
        // Replace with a concrete theme-aware contrast color.
        {
          auto CiFind = [](std::string_view haystack, std::string_view needle, size_t start = 0) -> size_t {
            if (needle.empty() || haystack.size() < needle.size()) return std::string_view::npos;
            for (size_t i = start; i + needle.size() <= haystack.size(); ++i) {
              bool match = true;
              for (size_t j = 0; j < needle.size(); ++j) {
                if (::tolower(static_cast<unsigned char>(haystack[i + j])) != ::tolower(static_cast<unsigned char>(needle[j]))) {
                  match = false;
                  break;
                }
              }
              if (match) return i;
            }
            return std::string_view::npos;
          };

          const bool isLight = IsLightThemeActive();
          const std::string contrastReplacement = isLight ? "#212121" : "#F0F0F0";

          auto replaceAllCi = [&](std::string &text, std::string_view from, std::string_view to) {
            size_t pos = CiFind(text, from, 0);
            if (pos == std::string_view::npos) return;
            std::string rebuilt;
            rebuilt.reserve(text.size());
            size_t prev = 0;
            while (pos != std::string_view::npos) {
              rebuilt.append(text, prev, pos - prev);
              rebuilt.append(to);
              prev = pos + from.size();
              pos = CiFind(text, from, prev);
            }
            rebuilt.append(text, prev, text.size() - prev);
            text = std::move(rebuilt);
          };

          // 1. currentColor replacement (single linear pass)
          replaceAllCi(svgContent, "currentColor", contrastReplacement);

          // 2. Dark theme fill replacement for dark icon sets (#212121, #242424, etc.)
          if (!isLight) {
            constexpr std::string_view kDarkFills[] = { "#212121", "#242424", "#202020", "#1f1f1f" };
            for (const auto& darkFill : kDarkFills) {
              replaceAllCi(svgContent, darkFill, "#F0F0F0");
            }
          }
        }

        // Commit changes
        fileData.assign(svgContent.begin(), svgContent.end());
      }

      // [D2D Native] Simplified Loading: Store XML only
      // =========================================================
      // No rendering here! We just pass the sanitized XML to UI thread.
      // =========================================================

      // 2. Parse Dimensions (Manual Search)
      float svgW = 512.0f;
      float svgH = 512.0f;

      std::string svgContent(fileData.begin(), fileData.end());

      {
        float pw = 0, ph = 0;
        std::string wStr = GetSvgRootAttrVal(svgContent, "width");
        std::string hStr = GetSvgRootAttrVal(svgContent, "height");
        const bool hasW = TryParseSvgLengthToDip(wStr, &pw);
        const bool hasH = TryParseSvgLengthToDip(hStr, &ph);

        if (hasW && hasH && pw > 0.0f && ph > 0.0f) {
          svgW = pw;
          svgH = ph;
        } else {
          std::string vbStr = GetSvgRootAttrVal(svgContent, "viewBox");
          float vbW = 0.0f, vbH = 0.0f;
          if (TryParseSvgViewBoxSize(vbStr, &vbW, &vbH)) {
            svgW = vbW;
            svgH = vbH;
          }
        }
      }

      if (svgW <= 0)
        svgW = 512;
      if (svgH <= 0)
        svgH = 512;

      // 3. Native Direct2D SVG Fast-Track
      outFrame->format = PixelFormat::SVG_XML;
      outFrame->width = (int)std::lround(svgW);
      outFrame->height = (int)std::lround(svgH);
      outFrame->stride = 0; // No pixels
      outFrame->pixels = nullptr;

      // Allocate SvgData
      outFrame->svg = std::make_unique<RawImageFrame::SvgData>();
      outFrame->svg->xmlData.assign(svgContent.begin(), svgContent.end());
      outFrame->svg->viewBoxW = svgW;
      outFrame->svg->viewBoxH = svgH;

      if (pLoaderName)
        *pLoaderName = L"SVG XML";
      if (pMetadata) {
        pMetadata->LoaderName = L"SVG XML";
        pMetadata->Format =
            L"SVG"; // [Fix] Transparency detection depends on this!
        pMetadata->FormatDetails = L"Vector (Native)";
        pMetadata->Width = (UINT)svgW;
        pMetadata->Height = (UINT)svgH;
      }
      outFrame->formatDetails =
          L"SVG"; // [Fix] Ensure frame carries this info too

      return S_OK;
    } // End if (isSvg)
  }

  // WebP/Wuffs/JXL Codecs handled recursively or by Unified Dispatch above.
  // If they failed, we fall through to WIC.

  // ========================================================================
  // Fallback: Use existing WIC path and convert to RawImageFrame
  // ========================================================================
  // This is a temporary bridge until all decoders are ported.
  // It has one extra memory copy but maintains compatibility.
  // ========================================================================

  ComPtr<IWICBitmap> wicBitmap;
  std::wstring loaderName;
  uint32_t wicFrameCount = 1;
  HRESULT hr = LoadToMemory(filePath, &wicBitmap, &loaderName, false,
                            checkCancel, targetWidth, targetHeight,
                            isMultiPageVirtual ? multiPageIdx : 0u, &wicFrameCount);
  if (FAILED(hr))
    return hr;

  if (pLoaderName)
    *pLoaderName = loaderName;

  // Get dimensions
  UINT wicWidth = 0, wicHeight = 0;
  hr = wicBitmap->GetSize(&wicWidth, &wicHeight);
  if (FAILED(hr) || wicWidth == 0 || wicHeight == 0)
    return E_FAIL;

  // Lock and copy pixels
  WICRect lockRect = {0, 0, (INT)wicWidth, (INT)wicHeight};
  ComPtr<IWICBitmapLock> lock;
  hr = wicBitmap->Lock(&lockRect, WICBitmapLockRead, &lock);
  if (FAILED(hr))
    return hr;

  UINT wicStride = 0;
  hr = lock->GetStride(&wicStride);
  if (FAILED(hr))
    return hr;

  UINT bufferSize = 0;
  BYTE *wicData = nullptr;
  hr = lock->GetDataPointer(&bufferSize, &wicData);
  if (FAILED(hr) || !wicData)
    return hr;

  // [Fix] WIC Fallback Software Downscale
  bool needWicResize =
      targetWidth > 0 && targetHeight > 0 &&
      ((int)wicWidth > targetWidth || (int)wicHeight > targetHeight);

  int finalW = (int)wicWidth;
  int finalH = (int)wicHeight;

  if (needWicResize) {
    float scaleW = (float)targetWidth / wicWidth;
    float scaleH = (float)targetHeight / wicHeight;
    float scale = (std::min)(scaleW, scaleH);

    finalW = (int)(wicWidth * scale + 0.5f);
    finalH = (int)(wicHeight * scale + 0.5f);
    if (finalW < 1)
      finalW = 1;
    if (finalH < 1)
      finalH = 1;
  }

  WICPixelFormatGUID outWicFormat;
  wicBitmap->GetPixelFormat(&outWicFormat);
  bool isFloat = IsEqualGUID(outWicFormat, GUID_WICPixelFormat128bppRGBAFloat);
  bool isHalfFloat =
      IsEqualGUID(outWicFormat, GUID_WICPixelFormat64bppRGBAHalf);
  bool isHighBitDepth =
      IsEqualGUID(outWicFormat, GUID_WICPixelFormat64bppRGBA) ||
      IsEqualGUID(outWicFormat, GUID_WICPixelFormat64bppPRGBA);
  int bpp = isFloat ? 16 : (isHighBitDepth || isHalfFloat ? 8 : 4);
  QuickView::PixelFormat outPixelFormat =
      isFloat ? QuickView::PixelFormat::R32G32B32A32_FLOAT
              : (isHalfFloat ? QuickView::PixelFormat::R16G16B16A16_FLOAT
                             : (isHighBitDepth
                                    ? QuickView::PixelFormat::R16G16B16A16_UNORM
                                    : QuickView::PixelFormat::BGRA8888));

  // Allocate output buffer with aligned stride
  int outStride = CalculateSIMDAlignedStride(finalW, bpp);
  size_t outSize = static_cast<size_t>(outStride) * finalH;
  uint8_t *pixels = AllocateBuffer(outSize);
  if (!pixels)
    return E_OUTOFMEMORY;

  if (needWicResize) {
    // Resize directly from WIC memory lock
    if (isFloat) {
      // Very simple fallback for resizing float buffers if needed.
      // Ideally ImageLoaderSimd should support it, but for WIC fallback resize
      // we can just nearest-neighbor or skip. Using a simple row/col mapping
      // for floats:
      float *dst = (float *)pixels;
      float *src = (float *)wicData;
      for (int y = 0; y < finalH; ++y) {
        int srcY = y * wicHeight / finalH;
        for (int x = 0; x < finalW; ++x) {
          int srcX = x * wicWidth / finalW;
          int dstIdx = y * (outStride / 4) + x * 4;
          int srcIdx = srcY * (wicStride / 4) + srcX * 4;
          dst[dstIdx + 0] = src[srcIdx + 0];
          dst[dstIdx + 1] = src[srcIdx + 1];
          dst[dstIdx + 2] = src[srcIdx + 2];
          dst[dstIdx + 3] = src[srcIdx + 3];
        }
      }
    } else if (bpp == 8) {
      // Safe nearest-neighbor downscaling for 64bpp (8 bytes/pixel, including
      // HalfFloat or R16G16B16A16_UNORM)
      uint64_t *dst = (uint64_t *)pixels;
      uint64_t *src = (uint64_t *)wicData;
      for (int y = 0; y < finalH; ++y) {
        int srcY = y * wicHeight / finalH;
        for (int x = 0; x < finalW; ++x) {
          int srcX = x * wicWidth / finalW;
          int dstIdx = y * (outStride / 8) + x;
          int srcIdx = srcY * (wicStride / 8) + srcX;
          dst[dstIdx] = src[srcIdx];
        }
      }
    } else {
      ImageLoaderSimd::ResizeBilinear(wicData, wicWidth, wicHeight, wicStride,
                                      pixels, finalW, finalH, outStride);
    }
  } else {
    // Copy row by row (handles stride mismatch)
    for (UINT y = 0; y < wicHeight; ++y) {
      memcpy(pixels + y * outStride, wicData + y * wicStride, wicWidth * bpp);
    }
  }

  // Fill output frame
  outFrame->pixels = pixels;
  outFrame->width = finalW;
  outFrame->height = finalH;
  outFrame->stride = outStride;
  outFrame->format = outPixelFormat; // Handle float correctly
  SetupDeleter(pixels);

  // [v5.3] WIC Fallback Metadata Population
  ImageMetadata localMeta;
  ImageMetadata *metaTarget = pMetadata ? pMetadata : &localMeta;
  ReadMetadata(physicalFilePath, metaTarget);
  if (wicFrameCount > 1) {
    metaTarget->PageCount = wicFrameCount;
    metaTarget->CurrentPage = (multiPageIdx < wicFrameCount) ? multiPageIdx : 0u;
  }
  metaTarget->LoaderName = loaderName;
  // Removed: PopulateHdrInfoFromWicPixelFormat(outWicFormat, metaTarget); to
  // preserve orig format from ReadMetadata
  if (metaTarget->FormatDetails.empty())
    metaTarget->FormatDetails = L"Legacy WIC";
  if (isFloat || isHalfFloat) {
    // Output pixel buffer is already linearized FP16/FP32 from WIC/EXR/HDR.
    if (!metaTarget->colorInfo.IsSceneLinear()) {
      metaTarget->colorInfo.dataSpace = QuickView::PixelDataSpace::SceneLinear;
    }
    metaTarget->colorInfo.transfer = QuickView::TransferFunction::Linear;
    if (metaTarget->colorInfo.primaries == QuickView::ColorPrimaries::Unknown) {
      metaTarget->colorInfo.primaries =
          GuessPrimariesFromMetadataColorSpace(*metaTarget);
      if (metaTarget->colorInfo.primaries == QuickView::ColorPrimaries::Unknown) {
        metaTarget->colorInfo.primaries = QuickView::ColorPrimaries::SRGB;
      }
    }
    if (metaTarget->colorInfo.nominalBitDepth == 0) {
      metaTarget->colorInfo.nominalBitDepth = isFloat ? 32 : 16;
    }
    metaTarget->hdrMetadata.isValid = true;
    metaTarget->hdrMetadata.isSceneLinear = true;
    metaTarget->hdrMetadata.transfer = QuickView::TransferFunction::Linear;
    if (metaTarget->hdrMetadata.primaries == QuickView::ColorPrimaries::Unknown) {
      metaTarget->hdrMetadata.primaries = metaTarget->colorInfo.primaries;
    }
  } else {
    // Ensure basic hdrMetadata is always valid for Info Panel display while preserving
    // Unknown primaries on untagged SDR images so CmsDefaultFallback stays active.
    if (!metaTarget->hdrMetadata.isValid) {
      metaTarget->hdrMetadata.isValid = true;
      metaTarget->hdrMetadata.transfer = QuickView::TransferFunction::SRGB;
      metaTarget->hdrMetadata.primaries = metaTarget->colorInfo.primaries;
      metaTarget->hdrMetadata.isHdr = false;
      metaTarget->hdrMetadata.isSceneLinear = false;
      if (metaTarget->colorInfo.dataSpace == QuickView::PixelDataSpace::Unknown) {
        metaTarget->colorInfo.dataSpace = QuickView::PixelDataSpace::EncodedSdr;
      }
    }
    if (metaTarget->colorInfo.nominalBitDepth == 0) {
      metaTarget->colorInfo.nominalBitDepth = isHighBitDepth ? 16 : 8;
    }
    if (metaTarget->colorInfo.transfer == QuickView::TransferFunction::Unknown) {
      metaTarget->colorInfo.transfer = QuickView::TransferFunction::SRGB;
    }
  }

  outFrame->iccProfile.assign(metaTarget->iccProfileData.begin(),
                              metaTarget->iccProfileData.end());
  outFrame->colorInfo = metaTarget->colorInfo;
  if (!outFrame->iccProfile.empty()) {
    outFrame->colorInfo.hasEmbeddedIcc = true;
  }
  outFrame->hdrMetadata = metaTarget->hdrMetadata;
  if (metaTarget->ExifOrientation >= 1 && metaTarget->ExifOrientation <= 8) {
    outFrame->exifOrientation = metaTarget->ExifOrientation;
  }
  if (metaTarget->Width > 0 && metaTarget->Height > 0) {
    outFrame->srcWidth = static_cast<int>(metaTarget->Width);
    outFrame->srcHeight = static_cast<int>(metaTarget->Height);
  }
  outFrame->pageCount = metaTarget->PageCount;
  outFrame->currentPage = metaTarget->CurrentPage;
  outFrame->isIcoOverview = metaTarget->IsIcoOverview;
  outFrame->icoFrameSummary = metaTarget->IcoFrameSummary;

  return S_OK;
}

// ============================================================================
// [v6.2] Static Helper Implementations
// ============================================================================

// Helper: Big-Endian to Native
inline uint32_t ReadU32BE(const uint8_t *ptr) {
  return (ptr[0] << 24) | (ptr[1] << 16) | (ptr[2] << 8) | ptr[3];
}

static std::wstring CleanColorProfileName(std::wstring_view name) {
  if (name == L"RGB_D65_SRG_Rel_SRG") return L"sRGB";
  if (name == L"RGB_D65_SRG_Rel_Lin") return L"sRGB (Linear)";
  if (name == L"RGB_D65_P3_Rel_SRG" || name == L"RGB_D65_P3_Rel_2a2") return L"Display P3";
  if (name == L"RGB_D65_P3_Rel_Lin") return L"Display P3 (Linear)";
  if (name == L"RGB_D65_202_Rel_Lin") return L"Rec.2020 (Linear)";
  if (name == L"RGB_D65_202_Rel_PQ" || name == L"RGB_D65_202_Rel_PeQ") return L"Rec.2020 (PQ)";
  if (name == L"RGB_D65_202_Rel_HLG") return L"Rec.2020 (HLG)";
  if (name == L"RGB_D50_AD2_Rel_SRG" || name == L"RGB_D50_AD2_Rel_2a2") return L"Adobe RGB";
  
  if (name.rfind(L"RGB_", 0) == 0 || name.rfind(L"GRA_", 0) == 0) {
    std::wstring_view primaries;
    std::wstring_view transfer;
    
    std::wstring_view tokens[10];
    size_t count = 0;
    size_t start = 0, end = 0;
    while (count < 10 && (end = name.find(L'_', start)) != std::wstring_view::npos) {
      tokens[count++] = name.substr(start, end - start);
      start = end + 1;
    }
    if (count < 10 && start <= name.size()) {
      tokens[count++] = name.substr(start);
    }
    
    if (count >= 5) {
      if (tokens[2] == L"SRG") primaries = L"sRGB";
      else if (tokens[2] == L"P3") primaries = L"Display P3";
      else if (tokens[2] == L"202") primaries = L"Rec.2020";
      else if (tokens[2] == L"AD2") primaries = L"Adobe RGB";
      
      if (tokens[4] == L"Lin") transfer = L"Linear";
      else if (tokens[4] == L"PQ" || tokens[4] == L"PeQ") transfer = L"PQ";
      else if (tokens[4] == L"HLG") transfer = L"HLG";
      else if (tokens[4] == L"SRG") transfer = L"sRGB";
      
      if (!primaries.empty()) {
        if (transfer == L"sRGB" || transfer.empty()) {
          return std::wstring(primaries);
        } else {
          return std::wstring(primaries) + L" (" + std::wstring(transfer) + L")";
        }
      }
    }
  }
  
  return std::wstring(name);
}

std::wstring CImageLoader::ParseICCProfileName(const uint8_t *data,
                                               size_t size) {
  if (!data || size < 128)
    return L"";

  // 1. Signature Check "acsp" at offset 36
  if (size > 40 && memcmp(data + 36, "acsp", 4) != 0)
    return L"";

  // 2. Tag Count at offset 128
  uint32_t tagCount = ReadU32BE(data + 128);
  if (128 + 4 + tagCount * 12 > size)
    return L"";

  // 3. Scan Tags
  const uint8_t *tags = data + 132;

  for (uint32_t i = 0; i < tagCount; ++i) {
    const uint8_t *entry = tags + i * 12;

    // Look for 'desc'
    if (memcmp(entry, "desc", 4) == 0) {
      uint32_t offset = ReadU32BE(entry + 4);
      uint32_t length = ReadU32BE(entry + 8);

      if (offset + length > size || length < 8)
        continue;

      const uint8_t *tagData = data + offset;

      // Handle 'mluc' type (Multi-localized Unicode)
      if (length >= 16 && memcmp(tagData, "mluc", 4) == 0) {
        uint32_t numRecords = ReadU32BE(tagData + 8);
        uint32_t recordSize = ReadU32BE(tagData + 12);
        if (recordSize == 12 && 16 + numRecords * 12 <= length) {
          // Look at first name record (usually English, or the only record)
          uint32_t nameLen = ReadU32BE(tagData + 20); // UTF-16 characters length in bytes
          uint32_t nameOffset = ReadU32BE(tagData + 24);
          if (nameOffset + nameLen <= length) {
            std::wstring ws;
            ws.reserve(nameLen / 2);
            for (uint32_t j = 0; j + 1 < nameLen; j += 2) {
              uint16_t ch = ((uint16_t)tagData[nameOffset + j] << 8) | tagData[nameOffset + j + 1];
              ws.push_back((wchar_t)ch);
            }
            // Remove nulls
            ws.erase(std::remove(ws.begin(), ws.end(), L'\0'), ws.end());
            if (!ws.empty()) return CleanColorProfileName(ws);
          }
        }
      }
      // Handle 'desc' type (Text Description Type)
      else if (length >= 12 && memcmp(tagData, "desc", 4) == 0) {
        uint32_t asciiLen = ReadU32BE(tagData + 8);
        if (asciiLen > 0 && asciiLen < length && 12 + asciiLen <= length) {
          std::string ascii((const char *)(tagData + 12), asciiLen);
          ascii.erase(std::remove(ascii.begin(), ascii.end(), '\0'), ascii.end());
          return CleanColorProfileName(std::wstring(ascii.begin(), ascii.end()));
        }
      }
      // Handle 'text' type (Simple Text)
      else if (length > 8 && memcmp(tagData, "text", 4) == 0) {
        std::string ascii((const char *)(tagData + 8), length - 8);
        ascii.erase(std::remove(ascii.begin(), ascii.end(), '\0'), ascii.end());
        return CleanColorProfileName(std::wstring(ascii.begin(), ascii.end()));
      }
    }
  }

  return L""; // Not found
}

static QuickView::TransferFunction
MapJxlTransferFunction(JxlTransferFunction tf) {
  switch (tf) {
  case JXL_TRANSFER_FUNCTION_SRGB:
    return QuickView::TransferFunction::SRGB;
  case JXL_TRANSFER_FUNCTION_LINEAR:
    return QuickView::TransferFunction::Linear;
  case JXL_TRANSFER_FUNCTION_PQ:
    return QuickView::TransferFunction::PQ;
  case JXL_TRANSFER_FUNCTION_HLG:
    return QuickView::TransferFunction::HLG;
  case JXL_TRANSFER_FUNCTION_709:
    return QuickView::TransferFunction::Rec709;
  default:
    return QuickView::TransferFunction::Unknown;
  }
}

static QuickView::ColorPrimaries MapJxlPrimaries(JxlPrimaries primaries) {
  switch (primaries) {
  case JXL_PRIMARIES_SRGB:
    return QuickView::ColorPrimaries::SRGB;
  case JXL_PRIMARIES_P3:
    return QuickView::ColorPrimaries::DisplayP3;
  case JXL_PRIMARIES_2100:
    return QuickView::ColorPrimaries::Rec2020;
  default:
    return QuickView::ColorPrimaries::Unknown;
  }
}

static QuickView::TransferFunction MapAvifTransferFunction(uint8_t tf) {
  switch (tf) {
  case AVIF_TRANSFER_CHARACTERISTICS_SRGB:
    return QuickView::TransferFunction::SRGB;
  case AVIF_TRANSFER_CHARACTERISTICS_LINEAR:
    return QuickView::TransferFunction::Linear;
  case AVIF_TRANSFER_CHARACTERISTICS_PQ:
    return QuickView::TransferFunction::PQ;
  case AVIF_TRANSFER_CHARACTERISTICS_HLG:
    return QuickView::TransferFunction::HLG;
  case AVIF_TRANSFER_CHARACTERISTICS_BT709:
    return QuickView::TransferFunction::Rec709;
  default:
    return QuickView::TransferFunction::Unknown;
  }
}

static QuickView::ColorPrimaries MapAvifPrimaries(uint16_t primaries) {
  switch (primaries) {
  case AVIF_COLOR_PRIMARIES_BT709:
    return QuickView::ColorPrimaries::SRGB;
  case AVIF_COLOR_PRIMARIES_BT2020:
    return QuickView::ColorPrimaries::Rec2020;
  case AVIF_COLOR_PRIMARIES_SMPTE432:
    return QuickView::ColorPrimaries::DisplayP3;
  default:
    return QuickView::ColorPrimaries::Unknown;
  }
}

static float DecodePqToLinearScRgb(float value) {
  value = (std::clamp)(value, 0.0f, 1.0f);
  static constexpr float m1 = 2610.0f / 16384.0f;
  static constexpr float m2 = 2523.0f / 32.0f;
  static constexpr float c1 = 3424.0f / 4096.0f;
  static constexpr float c2 = 2413.0f / 128.0f;
  static constexpr float c3 = 2392.0f / 128.0f;

  const float vp = powf(value, 1.0f / m2);
  const float num = (std::max)(vp - c1, 0.0f);
  const float den = c2 - c3 * vp;
  if (den <= 0.0f)
    return 0.0f;
  const float nits = 10000.0f * powf(num / den, 1.0f / m1);
  return nits / 80.0f;
}

static float DecodeSrgbToLinear(float value) {
  value = (std::clamp)(value, 0.0f, 1.0f);
  if (value <= 0.04045f)
    return value / 12.92f;
  return powf((value + 0.055f) / 1.055f, 2.4f);
}

static float DecodeRec709ToLinear(float value) {
  value = (std::clamp)(value, 0.0f, 1.0f);
  if (value < 0.081f)
    return value / 4.5f;
  return powf((value + 0.099f) / 1.099f, 1.0f / 0.45f);
}

static float AvifUnsignedFractionToFloat(const avifUnsignedFraction &value,
                                         float fallback = 0.0f) {
  if (value.d == 0)
    return fallback;
  return static_cast<float>(value.n) / static_cast<float>(value.d);
}

static avifColorPrimaries
GetAvifGainMapOutputPrimaries(const avifImage *image) {
  if (!image || !image->gainMap) {
    return image ? image->colorPrimaries : AVIF_COLOR_PRIMARIES_UNSPECIFIED;
  }

  if (image->gainMap->useBaseColorSpace ||
      image->gainMap->altColorPrimaries == AVIF_COLOR_PRIMARIES_UNSPECIFIED) {
    return image->colorPrimaries;
  }
  return image->gainMap->altColorPrimaries;
}

static float GetAvifGainMapAlternateHeadroom(const avifImage *image) {
  if (!image || !image->gainMap)
    return 0.0f;
  return AvifUnsignedFractionToFloat(image->gainMap->alternateHdrHeadroom);
}

static float GetAvifGainMapBaseHeadroom(const avifImage *image) {
  if (!image || !image->gainMap)
    return 0.0f;
  return AvifUnsignedFractionToFloat(image->gainMap->baseHdrHeadroom);
}

static float ResolveAvifGainMapTargetHeadroom(const avifImage *image,
                                              float requestedHeadroom) {
  const float baseHeadroom = GetAvifGainMapBaseHeadroom(image);
  const float alternateHeadroom = GetAvifGainMapAlternateHeadroom(image);

  if (requestedHeadroom >= 0.0f) {
    return requestedHeadroom;
  }
  if (alternateHeadroom > 0.0f) {
    return alternateHeadroom;
  }
  return (std::max)(baseHeadroom, 0.0f);
}

static bool TryDecodeAvifGainMappedLinearRGBA(
    avifDecoder *decoder, const QuickView::Codec::DecodeContext &ctx,
    uint8_t **outPixels, int *outWidth, int *outHeight, int *outStride,
    QuickView::HdrStaticMetadata *hdrMetadata, std::wstring *formatDetails) {
  if (!decoder || !decoder->image || !decoder->image->gainMap || !outPixels ||
      !outWidth || !outHeight || !outStride) {
    return false;
  }

  const float hdrHeadroom = ResolveAvifGainMapTargetHeadroom(
      decoder->image, ctx.targetHdrHeadroomStops);
  if (hdrHeadroom < 0.0f) {
    return false;
  }

  avifRGBImage toneMappedRgb;
  avifRGBImageSetDefaults(&toneMappedRgb, decoder->image);
  toneMappedRgb.format = AVIF_RGB_FORMAT_RGBA;
  toneMappedRgb.depth = 16;
  toneMappedRgb.isFloat = AVIF_TRUE;
  toneMappedRgb.alphaPremultiplied = AVIF_FALSE;
  toneMappedRgb.maxThreads = decoder->maxThreads;

  avifResult avifHr = avifRGBImageAllocatePixels(&toneMappedRgb);
  if (avifHr != AVIF_RESULT_OK) {
    return false;
  }

  avifContentLightLevelInformationBox gainMapClli = {};
  avifHr = avifImageApplyGainMap(decoder->image, decoder->image->gainMap,
                                 hdrHeadroom,
                                 GetAvifGainMapOutputPrimaries(decoder->image),
                                 AVIF_TRANSFER_CHARACTERISTICS_LINEAR,
                                 &toneMappedRgb, &gainMapClli, &decoder->diag);

  if (avifHr != AVIF_RESULT_OK) {
    avifRGBImageFreePixels(&toneMappedRgb);
    return false;
  }

  const int width = static_cast<int>(toneMappedRgb.width);
  const int height = static_cast<int>(toneMappedRgb.height);
  const int stride = CalculateSIMDAlignedStride(width, 8);
  uint8_t *pixels = ctx.allocator(static_cast<size_t>(stride) * height);
  if (!pixels) {
    avifRGBImageFreePixels(&toneMappedRgb);
    return false;
  }

  for (int y = 0; y < height; ++y) {
    uint8_t *dst = pixels + static_cast<size_t>(y) * stride;
    const uint8_t *src =
        toneMappedRgb.pixels + static_cast<size_t>(y) * toneMappedRgb.rowBytes;
    memcpy(dst, src, static_cast<size_t>(width) * 8);
  }

  if (hdrMetadata) {
    PopulateAvifHdrStaticMetadata(decoder->image, hdrMetadata);
    hdrMetadata->isValid = true;
    hdrMetadata->isHdr = (hdrHeadroom > 0.01f);
    hdrMetadata->isSceneLinear = true;
    hdrMetadata->gainMapApplied = true;
    hdrMetadata->gainMapAppliedHeadroom = hdrHeadroom;
    hdrMetadata->transfer = QuickView::TransferFunction::Linear;
    hdrMetadata->primaries =
        MapAvifPrimaries(GetAvifGainMapOutputPrimaries(decoder->image));
    if (gainMapClli.maxCLL > 0 || gainMapClli.maxPALL > 0) {
      hdrMetadata->hasNitsMetadata = true;
      hdrMetadata->maxCLLNits = static_cast<float>(gainMapClli.maxCLL);
      hdrMetadata->maxFALLNits = static_cast<float>(gainMapClli.maxPALL);
    }
  }

  if (formatDetails) {
    wchar_t fmtBuf[160];
    swprintf_s(fmtBuf, L"%d-bit HDR AVIF [GainMap Applied]",
               decoder->image->depth);
    *formatDetails = fmtBuf;
    if (gainMapClli.maxCLL > 0 || gainMapClli.maxPALL > 0) {
      *formatDetails += L" [CLLI]";
    }
  }

  *outPixels = pixels;
  *outWidth = width;
  *outHeight = height;
  *outStride = stride;
  avifRGBImageFreePixels(&toneMappedRgb);
  return true;
}

static void
PopulateAvifHdrStaticMetadata(const avifImage *image,
                              QuickView::HdrStaticMetadata *hdrMetadata) {
  if (!image || !hdrMetadata)
    return;

  hdrMetadata->isValid = true;
  hdrMetadata->transfer =
      MapAvifTransferFunction(image->transferCharacteristics);
  hdrMetadata->primaries = MapAvifPrimaries(image->colorPrimaries);
  if (image->icc.data && image->icc.size > 0 &&
      (hdrMetadata->transfer == QuickView::TransferFunction::Unknown ||
       hdrMetadata->primaries == QuickView::ColorPrimaries::Unknown)) {
    QuickView::ColorPrimaries cicpPrimaries = QuickView::ColorPrimaries::Unknown;
    QuickView::TransferFunction cicpTransfer = QuickView::TransferFunction::Unknown;
    if (QuickView::TryParseIccCicp(image->icc.data, image->icc.size,
                                    &cicpPrimaries, &cicpTransfer)) {
      if (hdrMetadata->transfer == QuickView::TransferFunction::Unknown &&
          cicpTransfer != QuickView::TransferFunction::Unknown) {
        hdrMetadata->transfer = cicpTransfer;
      }
      if (hdrMetadata->primaries == QuickView::ColorPrimaries::Unknown &&
          cicpPrimaries != QuickView::ColorPrimaries::Unknown) {
        hdrMetadata->primaries = cicpPrimaries;
      }
    }
  }
  hdrMetadata->isSceneLinear =
      (hdrMetadata->transfer == QuickView::TransferFunction::Linear);
  hdrMetadata->isHdr =
      hdrMetadata->transfer == QuickView::TransferFunction::PQ ||
      hdrMetadata->transfer == QuickView::TransferFunction::HLG;
  hdrMetadata->hasGainMap = (image->gainMap != nullptr);
  hdrMetadata->gainMapApplied = false;
  hdrMetadata->gainMapAppliedHeadroom = 0.0f;

  if (image->gainMap) {
    hdrMetadata->gainMapBaseHeadroom = GetAvifGainMapBaseHeadroom(image);
    hdrMetadata->gainMapAlternateHeadroom =
        GetAvifGainMapAlternateHeadroom(image);
  }

  if (image->clli.maxCLL > 0 || image->clli.maxPALL > 0) {
    hdrMetadata->hasNitsMetadata = true;
    hdrMetadata->maxCLLNits = static_cast<float>(image->clli.maxCLL);
    hdrMetadata->maxFALLNits = static_cast<float>(image->clli.maxPALL);
  }

  if (!hdrMetadata->hasNitsMetadata && image->gainMap) {
    const auto &altCLLI = image->gainMap->altCLLI;
    if (altCLLI.maxCLL > 0 || altCLLI.maxPALL > 0) {
      hdrMetadata->hasNitsMetadata = true;
      hdrMetadata->maxCLLNits = static_cast<float>(altCLLI.maxCLL);
      hdrMetadata->maxFALLNits = static_cast<float>(altCLLI.maxPALL);
    }
  }
}

static float
DecodeTransferToLinear(float value, QuickView::TransferFunction tf) {
  switch (tf) {
  case QuickView::TransferFunction::Linear:
    return value;
  case QuickView::TransferFunction::PQ:
    return DecodePqToLinearScRgb(value);
  case QuickView::TransferFunction::HLG: {
    const float e = ColorMath::HlgChannelInverseOetf(value);
    return (e > 0.0f) ? (powf(e, 1.2f) * 12.5f) : 0.0f;
  }
  case QuickView::TransferFunction::Gamma22:
    return (value > 0.0f) ? powf((std::clamp)(value, 0.0f, 1.0f), 2.2f) : 0.0f;
  case QuickView::TransferFunction::Gamma28:
    return (value > 0.0f) ? powf((std::clamp)(value, 0.0f, 1.0f), 2.8f) : 0.0f;
  case QuickView::TransferFunction::Rec709:
    return DecodeRec709ToLinear(value);
  case QuickView::TransferFunction::SRGB:
  default:
    return DecodeSrgbToLinear(value);
  }
}

// ============================================================================

void CImageLoader::PopulateFormatDetails(struct ImageMetadata *meta,
                                         const wchar_t *formatName,
                                         int bitDepth, bool isLossless,
                                         bool hasAlpha, bool isAnim) {
  if (!meta)
    return;

  wchar_t buf[128];
  meta->FormatDetails = L"";

  // Bit Depth
  if (bitDepth > 0) {
    swprintf_s(buf, L"%d-bit ", bitDepth);
    meta->FormatDetails += buf;
  }

  // Name
  meta->FormatDetails += formatName;

  // Lossless/Lossy
  if (isLossless)
    meta->FormatDetails += L" Lossless";
  // else meta->FormatDetails += L" Lossy"; // Optional: Don't show "Lossy" for
  // standard JPG? User asked for ALL formats.
  else if (_wcsicmp(formatName, L"JPG") != 0 &&
           _wcsicmp(formatName, L"JPEG") != 0) {
    // Show Lossy for non-JPGs (AVIF, WebP, JXL)
    // For JPG it's implied? User said "in ALL supported formats... show
    // Lossy/Lossless".
    meta->FormatDetails += L" Lossy";
  } else {
    // For JPG, maybe Q-value covers it?
    // Let's explicitly add "Lossy" to satisfy "ALL formats" request.
    meta->FormatDetails += L" Lossy";
  }

  // Alpha
  if (hasAlpha)
    meta->FormatDetails += L" Alpha";

  // Anim
  if (isAnim)
    meta->FormatDetails += L" Anim";
}
// [v6.5 Recursor] Get Embedded Thumbnail/Preview dimensions for RAW files
HRESULT CImageLoader::GetEmbeddedPreviewInfo(LPCWSTR filePath, int *width,
                                             int *height) {
  if (!filePath || !width || !height)
    return E_INVALIDARG;
  *width = 0;
  *height = 0;

  // Use LibRaw to extract thumbnail Dimensions FAST.
  // Allocate LibRaw on heap to avoid ~750 KB stack frame overflow
  std::unique_ptr<LibRaw> rawPtr(new (std::nothrow) LibRaw());
  if (!rawPtr)
    return E_OUTOFMEMORY;
  LibRaw &RawProcessor = *rawPtr;

#ifdef _WIN32
  if (RawProcessor.open_file(filePath) != LIBRAW_SUCCESS)
    return E_FAIL;
#else
  // Conversion helper (same as ReadMetadataLibRaw)
  std::string pathUtf8;
  {
    int len =
        WideCharToMultiByte(CP_UTF8, 0, filePath, -1, NULL, 0, NULL, NULL);
    if (len > 0) {
      pathUtf8.resize(len);
      WideCharToMultiByte(CP_UTF8, 0, filePath, -1, &pathUtf8[0], len, NULL,
                          NULL);
      pathUtf8.pop_back();
    }
  }

  if (RawProcessor.open_file(pathUtf8.c_str()) != LIBRAW_SUCCESS)
    return E_FAIL;
#endif

  // Try unpack_thumb to get dimensions (unfortunately needed for some formats)
  // Optimization: Check if sizes are already available in imgdata.thumbnail
  // without unpack? Usually twidth/theight are 0 until unpack_thumb.
  if (RawProcessor.unpack_thumb() != LIBRAW_SUCCESS)
    return E_FAIL;

  *width = RawProcessor.imgdata.thumbnail.twidth;
  *height = RawProcessor.imgdata.thumbnail.theight;

  return S_OK;
}
