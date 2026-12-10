#include "qv_ui/info_panel.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

namespace {

float MeasureUtf8WidthLocal(std::string_view text, float font_size_dip,
                            const qv::rhi::ISdfUiBatcher* batcher) noexcept {
    if (text.empty()) return 0.0f;
    if (batcher) return batcher->MeasureTextWidthPx(text, font_size_dip);
    float units = 0.0f;
    for (size_t i = 0; i < text.size();) {
        const uint8_t b = static_cast<uint8_t>(text[i]);
        if (b < 0x80u) {
            units += (b == ' ' || b == '.' || b == ':' || b == '/' || b == 'i' || b == 'l') ? 0.34f : 0.56f;
            i += 1u;
        } else if ((b & 0xE0u) == 0xC0u) {
            units += 0.62f;
            i += 2u;
        } else if ((b & 0xF0u) == 0xE0u) {
            units += 1.0f;
            i += 3u;
        } else {
            units += 1.0f;
            i += 4u;
        }
    }
    return units * font_size_dip;
}

std::vector<size_t> CollectUtf8Bounds(std::string_view s) {
    std::vector<size_t> pos;
    pos.reserve(s.size() + 1u);
    for (size_t i = 0; i < s.size();) {
        pos.push_back(i);
        const uint8_t b = static_cast<uint8_t>(s[i]);
        if (b < 0x80u) i += 1u;
        else if ((b & 0xE0u) == 0xC0u) i += std::min<size_t>(2u, s.size() - i);
        else if ((b & 0xF0u) == 0xE0u) i += std::min<size_t>(3u, s.size() - i);
        else i += std::min<size_t>(4u, s.size() - i);
    }
    pos.push_back(s.size());
    return pos;
}

std::string EndEllipsizeUtf8Local(std::string_view utf8, float max_w_px, float font_size_dip,
                                  const qv::rhi::ISdfUiBatcher* batcher, bool& out_truncated) {
    out_truncated = false;
    if (utf8.empty() || max_w_px <= 1.0f) return std::string(utf8);
    if (MeasureUtf8WidthLocal(utf8, font_size_dip, batcher) <= max_w_px) {
        return std::string(utf8);
    }
    out_truncated = true;
    const auto bounds = CollectUtf8Bounds(utf8);
    if (bounds.size() <= 2u) return "...";
    size_t lo = 0u;
    size_t hi = bounds.size() - 1u;
    std::string best = "...";
    while (lo < hi) {
        const size_t mid = (lo + hi + 1u) / 2u;
        std::string cand(utf8.substr(0u, bounds[mid]));
        cand += "...";
        if (MeasureUtf8WidthLocal(cand, font_size_dip, batcher) <= max_w_px) {
            best = std::move(cand);
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    return best;
}

inline void BlendOverStraight(uint8_t* px, float sr, float sg, float sb, float sa) noexcept {
    const float da = static_cast<float>(px[3]) * (1.0f / 255.0f);
    const float out_a = sa + da * (1.0f - sa);
    if (out_a <= 1e-5f) return;
    const float dr = static_cast<float>(px[0]) * (1.0f / 255.0f);
    const float dg = static_cast<float>(px[1]) * (1.0f / 255.0f);
    const float db = static_cast<float>(px[2]) * (1.0f / 255.0f);
    const float inv_a = 1.0f / out_a;
    const float rr = (sr * sa + dr * da * (1.0f - sa)) * inv_a;
    const float rg = (sg * sa + dg * da * (1.0f - sa)) * inv_a;
    const float rb = (sb * sa + db * da * (1.0f - sa)) * inv_a;
    px[0] = static_cast<uint8_t>(std::clamp(std::lround(rr * 255.0f), 0l, 255l));
    px[1] = static_cast<uint8_t>(std::clamp(std::lround(rg * 255.0f), 0l, 255l));
    px[2] = static_cast<uint8_t>(std::clamp(std::lround(rb * 255.0f), 0l, 255l));
    px[3] = static_cast<uint8_t>(std::clamp(std::lround(out_a * 255.0f), 0l, 255l));
}

} // namespace

std::string InfoPanel::MiddleEllipsizeUtf8(std::string_view utf8,
                                           float max_w_px,
                                           float font_size_dip,
                                           const qv::rhi::ISdfUiBatcher* batcher) noexcept {
    if (utf8.empty() || max_w_px <= 1.0f) return std::string(utf8);
    if (MeasureUtf8WidthLocal(utf8, font_size_dip, batcher) <= max_w_px) {
        return std::string(utf8);
    }
    const auto bounds = CollectUtf8Bounds(utf8);
    const size_t cp_count = bounds.size() > 0u ? (bounds.size() - 1u) : 0u;
    if (cp_count <= 4u) return "...";

    size_t lo = 1u;
    size_t hi = cp_count / 2u;
    std::string best = "...";
    while (lo <= hi) {
        const size_t keep = (lo + hi) / 2u;
        const size_t left_cps = keep;
        const size_t right_cps = std::max<size_t>(1u, keep);
        if (left_cps + right_cps >= cp_count) break;
        std::string cand;
        cand.append(utf8.substr(0u, bounds[left_cps]));
        cand.append("...");
        cand.append(utf8.substr(bounds[cp_count - right_cps]));
        if (MeasureUtf8WidthLocal(cand, font_size_dip, batcher) <= max_w_px) {
            best = std::move(cand);
            lo = keep + 1u;
        } else {
            if (keep == 0u) break;
            hi = keep - 1u;
        }
    }
    return best;
}

std::string InfoPanel::FormatByteSize(uint64_t bytes) noexcept {
    char buf[48]{};
    if (bytes >= (1024ull * 1024ull * 1024ull)) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= (1024ull * 1024ull)) {
        std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return std::string(buf);
}

void InfoPanel::BuildRows(const InfoPanelData& data,
                          float value_max_w_px,
                          float font_size_dip,
                          const qv::rhi::ISdfUiBatcher* batcher) const {
    rows_.clear();
    auto push_row = [&](std::string_view label, std::string value,
                        std::string copy_payload = {}, std::string copy_label = {}) {
        if (value.empty()) return;
        InfoPanelRow r{};
        r.label.assign(label);
        r.copy_payload = copy_payload.empty() ? value : std::move(copy_payload);
        r.copy_label = copy_label.empty() ? r.label : std::move(copy_label);
        if (label == "File" && value_max_w_px > 10.0f) {
            r.display_value = MiddleEllipsizeUtf8(value, value_max_w_px, font_size_dip, batcher);
            r.truncated = (r.display_value != value);
        } else {
            r.display_value = EndEllipsizeUtf8Local(value, value_max_w_px, font_size_dip, batcher, r.truncated);
        }
        r.value = std::move(value);
        rows_.push_back(std::move(r));
    };

    if (!data.file_name_utf8.empty()) {
        push_row("File", data.file_name_utf8,
                 data.full_path_utf8.empty() ? data.file_name_utf8 : data.full_path_utf8,
                 "File Path");
    }
    if (data.queue_total > 0u) {
        char buf[64]{};
        if (data.page_total > 1u) {
            std::snprintf(buf, sizeof(buf), "%u / %u (Page %u/%u)",
                          static_cast<unsigned>(data.queue_index), static_cast<unsigned>(data.queue_total),
                          static_cast<unsigned>(data.page_index), static_cast<unsigned>(data.page_total));
        } else {
            std::snprintf(buf, sizeof(buf), "%u / %u",
                          static_cast<unsigned>(data.queue_index), static_cast<unsigned>(data.queue_total));
        }
        push_row("Index", buf);
    }
    if (data.image_width > 0u && data.image_height > 0u) {
        char buf[64]{};
        const int pct = std::max(1, static_cast<int>(std::lround(data.zoom_scale * 100.0f)));
        std::snprintf(buf, sizeof(buf), "%u x %u (%d%%)",
                      static_cast<unsigned>(data.image_width), static_cast<unsigned>(data.image_height), pct);
        push_row("Size", buf);
    }
    if (data.file_size_bytes > 0u) {
        push_row("Disk", FormatByteSize(data.file_size_bytes));
    }
    if (!data.camera_utf8.empty()) push_row("Camera", data.camera_utf8);
    if (!data.exposure_utf8.empty()) push_row("Exposure", data.exposure_utf8);
    if (!data.date_taken_utf8.empty()) push_row("Date", data.date_taken_utf8);
    if (!data.color_profile_utf8.empty()) push_row("Color", data.color_profile_utf8);
    if (!data.hdr_summary_utf8.empty()) push_row("HDR", data.hdr_summary_utf8);
    if (!data.format_details_utf8.empty()) push_row("Format", data.format_details_utf8);
}

void BuildRgbHistogramRgba8(const uint32_t hist_r[256],
                            const uint32_t hist_g[256],
                            const uint32_t hist_b[256],
                            float hdr_map_range,
                            bool is_dark,
                            uint32_t out_w,
                            uint32_t out_h,
                            std::vector<uint8_t>& out_rgba8) {
    out_rgba8.assign(static_cast<size_t>(out_w) * out_h * 4u, 0u);
    if (out_w == 0u || out_h == 0u || !hist_r || !hist_g || !hist_b) return;

    uint32_t max_val = 1u;
    for (int i = 0; i < 256; ++i) {
        if (hist_r[i] > max_val) max_val = hist_r[i];
        if (hist_g[i] > max_val) max_val = hist_g[i];
        if (hist_b[i] > max_val) max_val = hist_b[i];
    }
    const float inv_max = 1.0f / static_cast<float>(max_val);

    // Subtle quartile vertical guide lines (25%, 50%, 75%)
    const float gc = is_dark ? 1.0f : 0.10f;
    for (uint32_t q = 1u; q <= 3u; ++q) {
        const uint32_t gx = (out_w * q) / 4u;
        if (gx < out_w) {
            for (uint32_t y = 0u; y < out_h; ++y) {
                BlendOverStraight(&out_rgba8[(static_cast<size_t>(y) * out_w + gx) * 4u], gc, gc, gc, 0.08f);
            }
        }
    }

    // v6 UIRenderer::DrawHistogram channel order & colors: Blue -> Green -> Red
    auto raster_channel = [&](const uint32_t hist[256], float cr, float cg, float cb) noexcept {
        for (uint32_t x = 0u; x < out_w; ++x) {
            const uint32_t bin = std::min<uint32_t>(255u, (x * 256u) / out_w);
            if (hist[bin] == 0u) continue;
            const uint32_t col_h = std::clamp<uint32_t>(
                static_cast<uint32_t>(std::lround((static_cast<float>(hist[bin]) * inv_max) * static_cast<float>(out_h))),
                1u, out_h);
            const uint32_t y_top = out_h - col_h;
            for (uint32_t y = y_top; y < out_h; ++y) {
                const float a = (y == y_top) ? 0.78f : 0.42f;
                BlendOverStraight(&out_rgba8[(static_cast<size_t>(y) * out_w + x) * 4u], cr, cg, cb, a);
            }
        }
    };

    raster_channel(hist_b, 0.05f, 0.42f, 1.00f);
    raster_channel(hist_g, 0.20f, 0.90f, 0.32f);
    raster_channel(hist_r, 1.00f, 0.30f, 0.30f);

    // Subtle bottom baseline
    for (uint32_t x = 0u; x < out_w; ++x) {
        BlendOverStraight(&out_rgba8[(static_cast<size_t>(out_h - 1u) * out_w + x) * 4u], gc, gc, gc, 0.18f);
    }

    // HDR SDR-white threshold dashed marker at 1.0 / range when range > 1.001f
    if (hdr_map_range > 1.001f) {
        const float ratio = std::clamp(1.0f / hdr_map_range, 0.02f, 0.98f);
        const uint32_t mx = std::min<uint32_t>(out_w - 1u, static_cast<uint32_t>(std::lround(ratio * static_cast<float>(out_w - 1u))));
        for (uint32_t y = 0u; y < out_h; ++y) {
            if (((y / 3u) & 1u) == 0u) {
                BlendOverStraight(&out_rgba8[(static_cast<size_t>(y) * out_w + mx) * 4u], gc, gc, gc, 0.65f);
            }
        }
    }
}

void EmitRgbHistogram256(qv::rhi::ISdfUiBatcher& batcher,
                         const UiTokens& tokens,
                         const Rect& rect_px,
                         qv::rhi::RhiTextureHandle hist_tex,
                         const uint32_t hist_r[256],
                         const uint32_t hist_g[256],
                         const uint32_t hist_b[256],
                         float hdr_map_range,
                         float opacity) noexcept {
    if (rect_px.Empty() || opacity <= 0.005f) return;

    // Subtle SubCard plot backdrop via M3-B1 unified surface channel (zero shadow).
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::SubCard, rect_px,
                         DpToPx(4.0f, tokens.dpi_scale), opacity);

    const float pad = DpToPx(3.0f, tokens.dpi_scale);
    const Rect plot = Inset(rect_px, pad);
    if (plot.w < 16.0f || plot.h < 8.0f) return;

    // Fast path: single 256x64 RGBA8 texture draw (1 GPU quad, < 0.02ms).
    if (hist_tex != qv::rhi::kInvalidTexture) {
        qv::rhi::UiTexturedQuad q{};
        q.texture_handle = hist_tex;
        plot.ToArray(q.dst_rect);
        rect_px.ToArray(q.clip_rect);
        q.corner_radius_px = DpToPx(2.0f, tokens.dpi_scale);
        q.opacity = opacity;
        batcher.PushTexturedQuad(q);
        return;
    }

    // CPU-only unit-test fallback when no RHI texture handle is supplied: 16 coarse bins + HDR marker.
    if (!hist_r || !hist_g || !hist_b) return;
    uint32_t max_val = 1u;
    for (int i = 0; i < 256; ++i) {
        max_val = std::max({max_val, hist_r[i], hist_g[i], hist_b[i]});
    }
    const float inv_max = 1.0f / static_cast<float>(max_val);
    const float group_w = plot.w / 16.0f;
    const float bottom = plot.Bottom();
    auto emit_coarse = [&](const uint32_t hist[256], uint32_t argb8) noexcept {
        qv::rhi::SdfPrimitive bar{};
        bar.fill_rgba8 = ScaleColorAlpha(argb8, opacity);
        bar.squircle_n = 2.0f;
        plot.ToBoundsArray(bar.clip_rect);
        for (int g = 0; g < 16; ++g) {
            uint32_t peak = 0u;
            for (int k = 0; k < 16; ++k) peak = std::max(peak, hist[g * 16 + k]);
            if (peak == 0u) continue;
            const float bh = std::max(1.0f, std::floor((static_cast<float>(peak) * inv_max) * plot.h + 0.5f));
            bar.rect[0] = plot.x + static_cast<float>(g) * group_w;
            bar.rect[1] = bottom - bh;
            bar.rect[2] = std::max(1.0f, group_w);
            bar.rect[3] = bh;
            batcher.PushPrimitive(bar);
        }
    };
    emit_coarse(hist_b, 0x661A66FFu);
    emit_coarse(hist_g, 0x6633E64Du);
    emit_coarse(hist_r, 0x66FF4D4Du);

    if (hdr_map_range > 1.001f) {
        const float ratio = std::clamp(1.0f / hdr_map_range, 0.02f, 0.98f);
        qv::rhi::SdfPrimitive line{};
        line.rect[0] = std::floor(plot.x + ratio * plot.w + 0.5f);
        line.rect[1] = plot.y;
        line.rect[2] = std::max(1.0f, DpToPx(1.0f, tokens.dpi_scale));
        line.rect[3] = plot.h;
        line.fill_rgba8 = ScaleColorAlpha(tokens.is_dark ? 0x99FFFFFFu : 0x9914171Cu, opacity);
        batcher.PushPrimitive(line);
    }
}

} // namespace qv::ui
