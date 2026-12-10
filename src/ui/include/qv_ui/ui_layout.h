#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>

namespace qv::ui {

struct Rect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    constexpr float Right() const noexcept { return x + w; }
    constexpr float Bottom() const noexcept { return y + h; }
    constexpr float CenterX() const noexcept { return x + w * 0.5f; }
    constexpr float CenterY() const noexcept { return y + h * 0.5f; }
    constexpr bool Empty() const noexcept { return w <= 0.0f || h <= 0.0f; }

    constexpr bool Contains(float px, float py) const noexcept {
        return !Empty() && px >= x && px <= (x + w) && py >= y && py <= (y + h);
    }

    constexpr void ToArray(float out[4]) const noexcept {
        out[0] = x;
        out[1] = y;
        out[2] = w;
        out[3] = h;
    }

    // [x0, y0, x1, y1] bounds convention required by SdfPrimitive::clip_rect in HLSL.
    constexpr void ToBoundsArray(float out[4]) const noexcept {
        out[0] = x;
        out[1] = y;
        out[2] = x + w;
        out[3] = y + h;
    }
};

inline float DpToPx(float dp, float dpi_scale) noexcept {
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    return std::floor(dp * s + 0.5f);
}

inline Rect Inset(const Rect& r, float left, float top, float right, float bottom) noexcept {
    const float nw = std::max(0.0f, r.w - left - right);
    const float nh = std::max(0.0f, r.h - top - bottom);
    return Rect{r.x + left, r.y + top, nw, nh};
}

inline Rect Inset(const Rect& r, float pad) noexcept {
    return Inset(r, pad, pad, pad, pad);
}

inline Rect InsetXY(const Rect& r, float pad_x, float pad_y) noexcept {
    return Inset(r, pad_x, pad_y, pad_x, pad_y);
}

inline Rect CutTop(Rect& io_rect, float height, float gap = 0.0f) noexcept {
    const float h = std::clamp(height, 0.0f, io_rect.h);
    const Rect slice{io_rect.x, io_rect.y, io_rect.w, h};
    const float step = std::min(io_rect.h, h + std::max(0.0f, gap));
    io_rect.y += step;
    io_rect.h = std::max(0.0f, io_rect.h - step);
    return slice;
}

inline Rect CutBottom(Rect& io_rect, float height, float gap = 0.0f) noexcept {
    const float h = std::clamp(height, 0.0f, io_rect.h);
    const Rect slice{io_rect.x, io_rect.y + (io_rect.h - h), io_rect.w, h};
    const float step = std::min(io_rect.h, h + std::max(0.0f, gap));
    io_rect.h = std::max(0.0f, io_rect.h - step);
    return slice;
}

inline Rect CutLeft(Rect& io_rect, float width, float gap = 0.0f) noexcept {
    const float w = std::clamp(width, 0.0f, io_rect.w);
    const Rect slice{io_rect.x, io_rect.y, w, io_rect.h};
    const float step = std::min(io_rect.w, w + std::max(0.0f, gap));
    io_rect.x += step;
    io_rect.w = std::max(0.0f, io_rect.w - step);
    return slice;
}

inline Rect CutRight(Rect& io_rect, float width, float gap = 0.0f) noexcept {
    const float w = std::clamp(width, 0.0f, io_rect.w);
    const Rect slice{io_rect.x + (io_rect.w - w), io_rect.y, w, io_rect.h};
    const float step = std::min(io_rect.w, w + std::max(0.0f, gap));
    io_rect.w = std::max(0.0f, io_rect.w - step);
    return slice;
}

inline size_t SplitRow(const Rect& r, size_t count, float gap, std::span<Rect> out_rects) noexcept {
    if (count == 0 || out_rects.empty()) return 0;
    const size_t n = std::min(count, out_rects.size());
    const float total_gap = (n > 1) ? gap * static_cast<float>(n - 1) : 0.0f;
    const float cell_w = std::max(0.0f, (r.w - total_gap) / static_cast<float>(n));
    for (size_t i = 0; i < n; ++i) {
        out_rects[i] = Rect{
            r.x + static_cast<float>(i) * (cell_w + gap),
            r.y,
            cell_w,
            r.h
        };
    }
    return n;
}

inline Rect CenterIn(const Rect& outer, float w, float h) noexcept {
    const float cw = std::max(0.0f, w);
    const float ch = std::max(0.0f, h);
    return Rect{
        outer.x + std::floor((outer.w - cw) * 0.5f + 0.5f),
        outer.y + std::floor((outer.h - ch) * 0.5f + 0.5f),
        cw,
        ch
    };
}

} // namespace qv::ui
