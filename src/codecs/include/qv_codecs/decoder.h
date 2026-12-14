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
    bool        allow_giant_master = false;
    uint8_t     max_decode_threads = 0; // 0 = decoder auto; >0 overrides parallel thread cap
    float       hdr_headroom_stops = 0.0f;
    const bool* cancel_flag = nullptr;
    bool (*memory_guard_fn)(void* ctx) = nullptr;
    void*       memory_guard_ctx = nullptr;
    void (*flush_range_fn)(void* ctx, void* addr, size_t bytes) = nullptr;
    void*       flush_range_ctx = nullptr;
    void (*progress_fn)(void* ctx, float ratio_01) = nullptr;
    void*       progress_ctx = nullptr;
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

class IAnimationDecoder {
public:
    virtual ~IAnimationDecoder() = default;
    virtual uint32_t TotalFrames() const noexcept = 0;
    virtual uint32_t LoopCount() const noexcept = 0; // 0 = infinite loop
    virtual uint32_t FrameDelayMs(uint32_t frame_index) const noexcept = 0; // Guaranteed >= 10ms fallback->100ms
    virtual uint8_t FrameDisposalMode(uint32_t frame_index) const noexcept {
        (void)frame_index;
        return 0u; // 0=Keep, 1=RestoreBackground, 2=RestorePrevious
    }
    virtual std::expected<qv::core::PixelFrame, DecodeError> DecodeNextFrame(const bool* cancel_flag) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> SeekToFrame(
        uint32_t frame_index, const bool* cancel_flag) = 0;
};

class CodecRegistry {
public:
    virtual ~CodecRegistry() = default;
    virtual void RegisterDecoder(std::unique_ptr<IDecoder> decoder, int priority) = 0;
    virtual ProbeInfo DetectAndProbe(qv::core::IByteSource& src, std::string_view ext_utf8) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> DecodeAuto(
        qv::core::IByteSource& src, std::string_view ext_utf8, const DecodeRequest& req) = 0;
    virtual std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateAnimationDecoder(
        qv::core::IByteSource& src, std::string_view ext_utf8) = 0;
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
std::unique_ptr<IDecoder> CreateJxlDecoder();
std::unique_ptr<IDecoder> CreateGuardedJxlDecoder(std::unique_ptr<IDecoder> inner = nullptr);
std::unique_ptr<IDecoder> CreateAvifDecoder();
std::unique_ptr<IDecoder> CreateTiffDecoder();
std::unique_ptr<IDecoder> CreatePsdDecoder();
std::unique_ptr<IDecoder> CreateExrHdrDecoder();
std::unique_ptr<IDecoder> CreateIcoAniDecoder();
std::unique_ptr<IDecoder> CreateStbEpsTgaDecoder();
std::unique_ptr<IDecoder> CreateRawDecoder();
std::unique_ptr<IDecoder> CreateSvgDecoder();

// Built-in animation decoder factories.
std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateWebPAnimationDecoder(
    qv::core::IByteSource& src);
std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateAvifAnimationDecoder(
    qv::core::IByteSource& src);
std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateJxlAnimationDecoder(
    qv::core::IByteSource& src);
std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateGifAnimationDecoder(
    qv::core::IByteSource& src);
std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateApngAnimationDecoder(
    qv::core::IByteSource& src);
std::expected<std::unique_ptr<IAnimationDecoder>, DecodeError> CreateAniAnimationDecoder(
    qv::core::IByteSource& src);

std::unique_ptr<CodecRegistry> CreateDefaultCodecRegistry();

uint32_t GetCodecsLayerVersion() noexcept;

// Maps ISO/IEC 23008-12 irot (CCW 90*angle) + imir (axis 0=vertical, 1=horizontal) to EXIF 1..8.
uint8_t MapAvifTransformToExifOrientation(
    bool has_irot, uint8_t irot_angle, bool has_imir, uint8_t imir_axis) noexcept;

} // namespace qv::codecs
