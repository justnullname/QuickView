#pragma once
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include <cstdint>
#include <expected>
#include <memory>
#include <string_view>

namespace qv::codecs {

enum class DecodeError : uint8_t {
    Ok = 0,
    UnsupportedFormat,
    CorruptData,
    OutOfMemory,
    BudgetExceeded,
    Cancelled,
    PasswordRequired,
    MissingSystemCodec,
    Declined
};

enum class FormatKind : uint8_t {
    Unknown = 0,
    Jpeg,
    Png,
    Gif,
    Bmp,
    WebP,
    Avif,
    Heif,
    Jxl,
    Tiff,
    Ico,
    Cur,
    Ani,
    Psd,
    Exr,
    Hdr,
    Dds,
    Jxr,
    Tga,
    Qoi,
    Pcx,
    Pnm,
    Wbmp,
    Svg,
    Emf,
    Wmf,
    Eps,
    Pdf,
    Raw
};

enum class DecodeLane : uint8_t {
    Fast = 0,
    Heavy = 1
};

struct ProbeInfo {
    std::string_view format_name{};
    FormatKind       format = FormatKind::Unknown;
    uint32_t         width = 0;
    uint32_t         height = 0;
    uint32_t         page_count = 1;
    uint8_t          exif_orientation = 1;
    bool             is_animated = false;
    bool             is_vector = false;
    bool             has_embedded_preview = false;
    bool             prefer_yuv_direct = false;
};

struct DecodeRequest {
    uint32_t    target_max_edge = 0;
    uint32_t    page_index = 0;
    bool        is_thumbnail = false;
    bool        fast_first_frame_preview = false;
    bool        allow_yuv_output = true;
    bool        force_full_raw = false;
    bool        prefer_hdr_fp16 = false;
    float       hdr_headroom_stops = 0.0f;
    const bool* cancel_flag = nullptr;
};

struct RegionRequest {
    uint32_t    page_index = 0;
    float       norm_rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    uint32_t    dst_width = 0;
    uint32_t    dst_height = 0;
    const bool* cancel_flag = nullptr;
};

class IDecoder {
public:
    virtual ~IDecoder() = default;
    virtual std::string_view Name() const noexcept = 0;
    virtual bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) {
        (void)src;
        (void)req;
        return std::unexpected(DecodeError::UnsupportedFormat);
    }
};

class CodecRegistry {
public:
    virtual ~CodecRegistry() = default;
    virtual void RegisterDecoder(std::unique_ptr<IDecoder> decoder, int priority) = 0;
    virtual ProbeInfo DetectAndProbe(qv::core::IByteSource& src, std::string_view ext_utf8) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> DecodeAuto(
        qv::core::IByteSource& src, std::string_view ext_utf8, const DecodeRequest& req) = 0;
};

// 3-step priority format detection (RAW/vector ext -> 64B magic w/ ICO/TGA/WBMP guards -> ext fallback).
FormatKind DetectFormat(qv::core::IByteSource& src, std::string_view ext_utf8) noexcept;
std::string_view FormatKindName(FormatKind kind) noexcept;

// Fast vs Heavy lane pre-check based on format, resolution, and file size.
DecodeLane ClassifyDecodeLane(const ProbeInfo& info, uint64_t file_size_bytes) noexcept;

// Built-in decoder factories.
std::unique_ptr<IDecoder> CreateJpegDecoder();
std::unique_ptr<IDecoder> CreateWuffsDecoder();
std::unique_ptr<IDecoder> CreateWebPDecoder();
std::unique_ptr<IDecoder> CreateTiffDecoder();
std::unique_ptr<IDecoder> CreatePsdDecoder();
std::unique_ptr<IDecoder> CreateExrHdrDecoder();
std::unique_ptr<IDecoder> CreateIcoAniDecoder();
std::unique_ptr<IDecoder> CreateStbEpsTgaDecoder();
std::unique_ptr<IDecoder> CreateRawDecoder();
std::unique_ptr<CodecRegistry> CreateDefaultCodecRegistry();

uint32_t GetCodecsLayerVersion() noexcept;

} // namespace qv::codecs
