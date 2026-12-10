#include "qv_rhi/sdf_ui.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace qv::rhi {

namespace {

struct Edge {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    int   dir = 1;
};

void SkipSeparators(std::string_view s, size_t& i) noexcept {
    while (i < s.size()) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',') {
            ++i;
        } else {
            break;
        }
    }
}

bool HasNumberAhead(std::string_view s, size_t i) noexcept {
    SkipSeparators(s, i);
    if (i >= s.size()) return false;
    const char c = s[i];
    return (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.';
}

bool ParseFloat(std::string_view s, size_t& i, float& out) noexcept {
    SkipSeparators(s, i);
    if (i >= s.size()) return false;
    const size_t start = i;
    if (s[i] == '+' || s[i] == '-') ++i;
    bool has_digit = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        has_digit = true;
        ++i;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            has_digit = true;
            ++i;
        }
    }
    if (!has_digit) {
        i = start;
        return false;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        size_t exp_pos = i + 1;
        if (exp_pos < s.size() && (s[exp_pos] == '+' || s[exp_pos] == '-')) ++exp_pos;
        size_t digits_start = exp_pos;
        while (exp_pos < s.size() && s[exp_pos] >= '0' && s[exp_pos] <= '9') ++exp_pos;
        if (exp_pos > digits_start) i = exp_pos;
    }

    char buf[64]{};
    const size_t len = std::min<size_t>(i - start, sizeof(buf) - 1);
    for (size_t k = 0; k < len; ++k) buf[k] = s[start + k];
    out = std::strtof(buf, nullptr);
    return true;
}

void AddEdge(std::vector<Edge>& edges, float x0, float y0, float x1, float y1) {
    if (std::fabs(y1 - y0) < 1e-5f) return;
    Edge e{};
    if (y0 < y1) {
        e.x0 = x0; e.y0 = y0; e.x1 = x1; e.y1 = y1; e.dir = 1;
    } else {
        e.x0 = x1; e.y0 = y1; e.x1 = x0; e.y1 = y0; e.dir = -1;
    }
    edges.push_back(e);
}

void FlattenQuadBezier(std::vector<Edge>& edges,
                       float x0, float y0, float x1, float y1, float x2, float y2,
                       int depth = 0) {
    const float mx = 0.5f * (x0 + x2);
    const float my = 0.5f * (y0 + y2);
    const float dx = x1 - mx;
    const float dy = y1 - my;
    if (depth >= 6 || (dx * dx + dy * dy) <= 0.04f) {
        AddEdge(edges, x0, y0, x2, y2);
        return;
    }
    const float x01 = 0.5f * (x0 + x1);
    const float y01 = 0.5f * (y0 + y1);
    const float x12 = 0.5f * (x1 + x2);
    const float y12 = 0.5f * (y1 + y2);
    const float x012 = 0.5f * (x01 + x12);
    const float y012 = 0.5f * (y01 + y12);
    FlattenQuadBezier(edges, x0, y0, x01, y01, x012, y012, depth + 1);
    FlattenQuadBezier(edges, x012, y012, x12, y12, x2, y2, depth + 1);
}

void FlattenCubicBezier(std::vector<Edge>& edges,
                        float x0, float y0, float x1, float y1,
                        float x2, float y2, float x3, float y3,
                        int depth = 0) {
    const float d1x = x1 - (2.0f * x0 + x3) / 3.0f;
    const float d1y = y1 - (2.0f * y0 + y3) / 3.0f;
    const float d2x = x2 - (x0 + 2.0f * x3) / 3.0f;
    const float d2y = y2 - (y0 + 2.0f * y3) / 3.0f;
    const float err2 = std::max(d1x * d1x + d1y * d1y, d2x * d2x + d2y * d2y);
    if (depth >= 6 || err2 <= 0.04f) {
        AddEdge(edges, x0, y0, x3, y3);
        return;
    }
    const float x01 = 0.5f * (x0 + x1), y01 = 0.5f * (y0 + y1);
    const float x12 = 0.5f * (x1 + x2), y12 = 0.5f * (y1 + y2);
    const float x23 = 0.5f * (x2 + x3), y23 = 0.5f * (y2 + y3);
    const float x012 = 0.5f * (x01 + x12), y012 = 0.5f * (y01 + y12);
    const float x123 = 0.5f * (x12 + x23), y123 = 0.5f * (y12 + y23);
    const float x0123 = 0.5f * (x012 + x123), y0123 = 0.5f * (y012 + y123);
    FlattenCubicBezier(edges, x0, y0, x01, y01, x012, y012, x0123, y0123, depth + 1);
    FlattenCubicBezier(edges, x0123, y0123, x123, y123, x23, y23, x3, y3, depth + 1);
}

} // namespace

bool RasterizeSvgPathAlpha(std::string_view svg_path_d,
                           float viewbox_size,
                           uint32_t out_w,
                           uint32_t out_h,
                           uint32_t supersample,
                           std::vector<uint8_t>& out_alpha) {
    out_alpha.clear();
    if (svg_path_d.empty() || out_w == 0 || out_h == 0 || viewbox_size <= 0.0f) {
        return false;
    }

    const uint32_t ss = (supersample >= 4u) ? 4u : ((supersample >= 2u) ? 2u : 1u);
    const float sx = static_cast<float>(out_w * ss) / viewbox_size;
    const float sy = static_cast<float>(out_h * ss) / viewbox_size;

    std::vector<Edge> edges;
    edges.reserve(64);

    size_t i = 0;
    char cmd = 0;
    float cx = 0.0f, cy = 0.0f;
    float sub_x = 0.0f, sub_y = 0.0f;

    while (i < svg_path_d.size()) {
        SkipSeparators(svg_path_d, i);
        if (i >= svg_path_d.size()) break;

        const char ch = svg_path_d[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
            cmd = ch;
            ++i;
        } else if (cmd == 0) {
            break;
        }

        if (cmd == 'Z' || cmd == 'z') {
            AddEdge(edges, cx * sx, cy * sy, sub_x * sx, sub_y * sy);
            cx = sub_x;
            cy = sub_y;
            cmd = 0;
            continue;
        }

        const bool rel = (cmd >= 'a' && cmd <= 'z');
        const char ucmd = rel ? static_cast<char>(cmd - 32) : cmd;

        if (ucmd == 'M') {
            float x = 0.0f, y = 0.0f;
            if (!ParseFloat(svg_path_d, i, x) || !ParseFloat(svg_path_d, i, y)) break;
            if (rel) { x += cx; y += cy; }
            cx = x; cy = y;
            sub_x = x; sub_y = y;
            cmd = rel ? 'l' : 'L';
        } else if (ucmd == 'L') {
            float x = 0.0f, y = 0.0f;
            if (!ParseFloat(svg_path_d, i, x) || !ParseFloat(svg_path_d, i, y)) break;
            if (rel) { x += cx; y += cy; }
            AddEdge(edges, cx * sx, cy * sy, x * sx, y * sy);
            cx = x; cy = y;
        } else if (ucmd == 'H') {
            float x = 0.0f;
            if (!ParseFloat(svg_path_d, i, x)) break;
            if (rel) x += cx;
            AddEdge(edges, cx * sx, cy * sy, x * sx, cy * sy);
            cx = x;
        } else if (ucmd == 'V') {
            float y = 0.0f;
            if (!ParseFloat(svg_path_d, i, y)) break;
            if (rel) y += cy;
            AddEdge(edges, cx * sx, cy * sy, cx * sx, y * sy);
            cy = y;
        } else if (ucmd == 'Q') {
            float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
            if (!ParseFloat(svg_path_d, i, x1) || !ParseFloat(svg_path_d, i, y1) ||
                !ParseFloat(svg_path_d, i, x2) || !ParseFloat(svg_path_d, i, y2)) break;
            if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; }
            FlattenQuadBezier(edges, cx * sx, cy * sy, x1 * sx, y1 * sy, x2 * sx, y2 * sy);
            cx = x2; cy = y2;
        } else if (ucmd == 'C') {
            float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f, x3 = 0.0f, y3 = 0.0f;
            if (!ParseFloat(svg_path_d, i, x1) || !ParseFloat(svg_path_d, i, y1) ||
                !ParseFloat(svg_path_d, i, x2) || !ParseFloat(svg_path_d, i, y2) ||
                !ParseFloat(svg_path_d, i, x3) || !ParseFloat(svg_path_d, i, y3)) break;
            if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; x3 += cx; y3 += cy; }
            FlattenCubicBezier(edges, cx * sx, cy * sy, x1 * sx, y1 * sy, x2 * sx, y2 * sy, x3 * sx, y3 * sy);
            cx = x3; cy = y3;
        } else {
            // Skip unknown command arguments safely
            float dummy = 0.0f;
            if (!HasNumberAhead(svg_path_d, i) || !ParseFloat(svg_path_d, i, dummy)) {
                cmd = 0;
            }
        }
    }

    if (edges.empty()) return false;

    const uint32_t hi_w = out_w * ss;
    const uint32_t hi_h = out_h * ss;
    std::vector<uint32_t> accum(static_cast<size_t>(out_w) * out_h, 0u);

    struct Crossing {
        float x;
        int   dir;
    };
    std::vector<Crossing> crossings;
    crossings.reserve(32);

    for (uint32_t y = 0; y < hi_h; ++y) {
        const float yf = static_cast<float>(y) + 0.5f;
        crossings.clear();
        for (const auto& e : edges) {
            if (yf >= e.y0 && yf < e.y1) {
                const float t = (yf - e.y0) / (e.y1 - e.y0);
                crossings.push_back(Crossing{e.x0 + t * (e.x1 - e.x0), e.dir});
            }
        }
        if (crossings.empty()) continue;

        std::sort(crossings.begin(), crossings.end(),
                  [](const Crossing& a, const Crossing& b) { return a.x < b.x; });

        const uint32_t dst_y = y / ss;
        uint32_t* dst_row = accum.data() + static_cast<size_t>(dst_y) * out_w;
        // Use even-odd parity fill rule (matching v6 D2D1_FILL_MODE_ALTERNATE) so hollow
        // cutouts in pre-outlined vector icons punch out crisply, with exact subpixel-center
        // coverage (x + 0.5 in [x_left, x_right)) to preserve crisp thin strokes.
        for (size_t k = 0; k + 1 < crossings.size(); k += 2u) {
            const int x_start = std::clamp<int>(
                static_cast<int>(std::ceil(crossings[k].x - 0.5f)), 0, static_cast<int>(hi_w));
            const int x_end = std::clamp<int>(
                static_cast<int>(std::ceil(crossings[k + 1].x - 0.5f)), 0, static_cast<int>(hi_w));
            for (int x = x_start; x < x_end; ++x) {
                dst_row[static_cast<uint32_t>(x) / ss] += 1u;
            }
        }
    }

    const uint32_t max_samples = ss * ss;
    out_alpha.resize(static_cast<size_t>(out_w) * out_h, 0u);
    for (size_t idx = 0; idx < accum.size(); ++idx) {
        const uint32_t v = std::min(accum[idx], max_samples);
        out_alpha[idx] = static_cast<uint8_t>((v * 255u + (max_samples / 2u)) / max_samples);
    }
    return true;
}

} // namespace qv::rhi
