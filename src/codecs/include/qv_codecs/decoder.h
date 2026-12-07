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

struct ProbeInfo {
    std::string_view format_name{};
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

uint32_t GetCodecsLayerVersion() noexcept;

} // namespace qv::codecs
