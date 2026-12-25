#include "qv_pal/platform.h"
#include "pal_internal.h"
#include <windows.h>
#include <algorithm>
#include <cmath>

namespace qv::pal::detail {

void ApplyMinTrackSize(HWND, int32_t min_w, int32_t min_h, void* lparam_mmi) noexcept {
    if (!lparam_mmi || (min_w <= 0 && min_h <= 0)) return;
    auto* mmi = static_cast<MINMAXINFO*>(lparam_mmi);
    if (min_w > 0) mmi->ptMinTrackSize.x = std::max<LONG>(mmi->ptMinTrackSize.x, min_w);
    if (min_h > 0) mmi->ptMinTrackSize.y = std::max<LONG>(mmi->ptMinTrackSize.y, min_h);
}

} // namespace qv::pal::detail

namespace qv::pal {

int32_t QueryLocalUtcOffsetMinutes() noexcept {
    TIME_ZONE_INFORMATION tzi{};
    const DWORD mode = ::GetTimeZoneInformation(&tzi);
    LONG total_bias = tzi.Bias;
    if (mode == TIME_ZONE_ID_DAYLIGHT) {
        total_bias += tzi.DaylightBias;
    } else if (mode == TIME_ZONE_ID_STANDARD) {
        total_bias += tzi.StandardBias;
    }
    // Windows Bias is defined as UTC = local + Bias, so local = UTC - Bias.
    return -static_cast<int32_t>(total_bias);
}

void ComputeFullGridMinClientSizePx(float min_size_dp, float dpi_scale,
                                    const int32_t work_area[4],
                                    int32_t& out_w, int32_t& out_h) noexcept {
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    // Matches v6 GalleryOverlay TwoColumnMinClientWidth floor (two columns + padding + scrollbar).
    const int32_t floor_w = static_cast<int32_t>(std::lround(340.0f * s));
    const int32_t floor_h = static_cast<int32_t>(std::lround(260.0f * s));
    const float req = (min_size_dp > 0.0f) ? min_size_dp : 600.0f;
    int32_t req_w = std::max(floor_w, static_cast<int32_t>(std::lround(req * s)));
    int32_t req_h = std::max(floor_h, static_cast<int32_t>(std::lround(req * 0.75f * s)));
    if (work_area && work_area[2] > 0 && work_area[3] > 0) {
        req_w = std::min(req_w, work_area[2]);
        req_h = std::min(req_h, work_area[3]);
    }
    out_w = req_w;
    out_h = req_h;
}

} // namespace qv::pal
