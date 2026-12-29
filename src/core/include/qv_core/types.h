#pragma once
#include <cstdint>

namespace qv::core {

using GenerationId = uint64_t;
inline constexpr GenerationId kInvalidGeneration = 0;

struct PointF {
    float x = 0.0f;
    float y = 0.0f;
};

struct SizeU {
    uint32_t width = 0;
    uint32_t height = 0;
};

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct RgbaF {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;
};

enum class ErrorCode : uint16_t {
    Ok = 0,
    InvalidArgument,
    NotFound,
    IoFailure,
    ParseError,
    OutOfMemory,
    BudgetExceeded,
    Cancelled,
    Unsupported,
    AccessDenied,
};

enum class CursorShape : uint8_t {
    Default = 0,
    Hand = 1,
    SizeAll = 2,
    SizeNS = 3,
    IBeam = 4,
    SizeWE = 5,
    Crosshair = 6,
};

} // namespace qv::core
