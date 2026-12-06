#include "pch.h"
#include "AppStrings.h"
#include "GalleryOverlay.h"
#include "RatingStore.h"
#include "Toolbar.h"
#include "ThumbnailManager.h"
#include "ImageTypes.h"
#include "FileNavigator.h"
#include "EditState.h"
#include "GeekContextMenu.h"
#include "UIRenderer.h"
#include "ThemePalette.h"
#include "GeekWidgets.h"
#include "AsyncJob.h"
#include <wincodec.h>
#include <shlwapi.h>
#include <algorithm>
#include <bit>
#include <cmath>

extern void RequestRepaint(QuickView::PaintLayer layerMask);
extern AppConfig g_config;
extern HWND g_mainHwnd;
extern bool IsLightThemeActive();
extern float g_uiScale;
extern RatingStore g_ratingStore;
extern Toolbar g_toolbar;
extern RuntimeConfig g_runtime;
extern std::wstring& g_imagePath;
extern void SaveConfig();
extern D2D1_SIZE_F GetVisualImageSize();
extern CropState g_cropState;


// Helper to center crop
static D2D1_RECT_F GetCenterCropRect(D2D1_SIZE_F imgSize, D2D1_RECT_F destRect) {
    float imgRatio = imgSize.width / imgSize.height;
    float destW = destRect.right - destRect.left;
    float destH = destRect.bottom - destRect.top;
    float destRatio = destW / destH;
    
    D2D1_RECT_F srcRect;
    if (imgRatio > destRatio) {
        float scale = imgSize.height / destH;
        float cropW = destW * scale;
        float offset = (imgSize.width - cropW) / 2.0f;
        srcRect = D2D1::RectF(offset, 0, offset + cropW, imgSize.height);
    } else {
        float scale = imgSize.width / destW;
        float cropH = destH * scale;
        float offset = (imgSize.height - cropH) / 2.0f;
        srcRect = D2D1::RectF(0, offset, imgSize.width, offset + cropH);
    }
    return srcRect;
}

static inline bool PtInRectF(const D2D1_RECT_F& r, float x, float y) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

static std::wstring FormatTailEllipsisPath(
    std::wstring_view path,
    float maxWidth,
    IDWriteTextFormat* fmt,
    IDWriteFactory* factory
) {
    if (path.empty() || maxWidth <= 0.0f || !fmt || !factory) {
        return std::wstring(path);
    }
    auto measureWidth = [&](std::wstring_view s) -> float {
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(factory->CreateTextLayout(s.data(), static_cast<UINT32>(s.length()), fmt, 4096.0f, 64.0f, &layout)) && layout) {
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(layout->GetMetrics(&m))) return m.width;
        }
        return 0.0f;
    };
    if (measureWidth(path) <= maxWidth) {
        return std::wstring(path);
    }

    size_t lo = 1;
    size_t hi = path.length();
    size_t bestLen = 1;
    std::wstring candidate;
    while (lo <= hi) {
        const size_t mid = lo + (hi - lo) / 2;
        candidate.assign(L"...");
        candidate.append(path.substr(path.length() - mid));
        if (measureWidth(candidate) <= maxWidth) {
            bestLen = mid;
            lo = mid + 1;
        } else {
            if (mid == 0) break;
            hi = mid - 1;
        }
    }

    std::wstring_view tail = path.substr(path.length() - bestLen);
    const size_t slashScanMax = (tail.length() * 3u) / 10u;
    for (size_t k = 0; k < slashScanMax; ++k) {
        if (tail[k] == L'\\' || tail[k] == L'/') {
            tail = tail.substr(k);
            break;
        }
    }
    std::wstring out = L"...";
    out.append(tail);
    return out;
}

GalleryOverlay::GalleryOverlay() {}

GalleryOverlay::~GalleryOverlay() {
    if (m_detailMetaState) {
        m_detailMetaState->shuttingDown.store(true, std::memory_order_release);
    }
}

float GalleryOverlay::TwoColumnMinClientWidth(float uiScale) {
    const float s = uiScale > 0.0f ? uiScale : 1.0f;
    constexpr float kMinThumb = 80.0f;
    constexpr float kGapRatio = 0.10f;
    return 2.0f * PADDING * s + kMinThumb * s * (2.0f + kGapRatio);
}

void GalleryOverlay::GetMinSizeSliderRange(HWND hwnd, float uiScale, float& outMin, float& outMax) {
    float border = 16.0f;
    if (hwnd) {
        RECT wr{}, cr{};
        if (GetWindowRect(hwnd, &wr) && GetClientRect(hwnd, &cr)) {
            const int bw = (wr.right - wr.left) - (cr.right - cr.left);
            if (bw > 0) border = (float)bw;
        }
    }
    outMin = TwoColumnMinClientWidth(uiScale) + border;

    RECT work{ 0, 0, 1920, 1080 };
    const HMONITOR mon = hwnd
        ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfo(mon, &mi)) work = mi.rcWork;
    const int ww = work.right - work.left;
    const int wh = work.bottom - work.top;
    outMax = (float)((std::max)(ww, wh));
    if (outMax < outMin) outMax = outMin;
}

float GalleryOverlay::ClampMinSize(float value, HWND hwnd, float uiScale) {
    float mn = 0.0f, mx = 0.0f;
    GetMinSizeSliderRange(hwnd, uiScale, mn, mx);
    if (value <= 0.0f) value = 600.0f;
    return std::clamp(value, mn, mx);
}

float GalleryOverlay::GetFilmCellSize() const {
    float preferredH = g_config.GalleryFilmstripHeight;
    
    if (GetItemCount() == 0) return preferredH;
    
    // Get visual size of current image
    D2D1_SIZE_F imgSize = GetVisualImageSize();
    if (imgSize.width <= 0.0f || imgSize.height <= 0.0f) return preferredH;
    
    // Read window size from current context
    float winW = m_lastSize.width;
    float winH = m_lastSize.height;
    if (winW <= 0.0f || winH <= 0.0f) return preferredH;
    
    float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    float gapRatio = 0.10f;
    float extraPad = 3.0f * scale;
    float preferredStripH = (preferredH * (1.0f + 2.0f * gapRatio)) * scale + 2.0f * extraPad;
    
    float effWinH = winH - preferredStripH;
    if (effWinH < 1.0f) effWinH = 1.0f;
    
    float scaleW = winW / imgSize.width;
    float scaleH = effWinH / imgSize.height;
    
    // Only yield if height-constrained (narrow image)
    if (scaleH < scaleW) {
        // We want the image to occupy at least 55% of winH if possible
        float targetImgH = winH * 0.55f;
        // The remaining height for the filmstrip is winH - targetImgH
        float maxAllowedStripH = winH - targetImgH;
        
        // Convert to cell size
        float maxAllowedCellH = ((maxAllowedStripH - 2.0f * extraPad) / scale) / (1.0f + 2.0f * gapRatio);
        
        // Clamp between physical limit (80px) and preferred height
        float adaptiveH = (std::max)(80.0f, (std::min)(preferredH, maxAllowedCellH));
        return adaptiveH;
    }
    
    return preferredH;
}

void GalleryOverlay::Initialize(ThumbnailManager* pThumbMgr, FileNavigator* pNav) {
    m_pThumbMgr = pThumbMgr;
    m_pNav = pNav;
    // Restore persistent thumbnail size from config
    if (g_config.GalleryThumbnailSize > 0)
        m_preferredCellWidth = (float)std::clamp(g_config.GalleryThumbnailSize, 80, 300);
}

size_t GalleryOverlay::GetItemCount() const {
    if (m_customMode) return m_customItems.size();
    return m_pNav ? m_pNav->Count() : 0;
}

ImageID GalleryOverlay::GetItemImageID(int index) const {
    if (m_customMode) {
        if (index >= 0 && index < (int)m_customItems.size()) return m_customItems[index].imageId;
        return 0;
    }
    return m_pNav ? m_pNav->GetImageID(index) : 0;
}

const std::wstring& GalleryOverlay::GetItemFilePath(int index) const {
    static const std::wstring kEmpty;
    if (m_customMode) {
        if (index >= 0 && index < (int)m_customItems.size()) return m_customItems[index].filePath;
        return kEmpty;
    }
    return m_pNav ? m_pNav->TryGetCachedFile(index) : kEmpty;
}

bool GalleryOverlay::IsDetailViewActive() const {
    return (m_gridProgress > 0.5f && g_config.GalleryViewStyle == 1);
}

size_t GalleryOverlay::GetMultiSelectedCount() const {
    size_t cnt = 0;
    for (uint8_t f : m_multiSelected) {
        if (f) ++cnt;
    }
    return cnt;
}

bool GalleryOverlay::IsItemMultiSelected(int index) const {
    if (index < 0 || index >= (int)m_multiSelected.size()) return false;
    return m_multiSelected[index] != 0;
}

std::vector<int> GalleryOverlay::GetMultiSelectedIndices() const {
    std::vector<int> out;
    const size_t total = GetItemCount();
    const size_t lim = (std::min)(total, m_multiSelected.size());
    for (size_t i = 0; i < lim; ++i) {
        if (m_multiSelected[i]) out.push_back(static_cast<int>(i));
    }
    return out;
}

void GalleryOverlay::SelectAllItems() {
    const size_t total = GetItemCount();
    m_multiSelected.assign(total, 1);
    m_multiAnchor = (total > 0) ? 0 : -1;
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::ClearMultiSelection() {
    m_multiSelected.clear();
    m_savedMultiSelectPaths.clear();
    m_multiAnchor = -1;
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

bool GalleryOverlay::HasGroupedCustomItems() const {
    if (!m_customMode) return false;
    for (const auto& item : m_customItems) {
        if (item.groupId > 0) return true;
    }
    return false;
}

void GalleryOverlay::SelectDuplicateCopies() {
    const size_t total = GetItemCount();
    m_multiSelected.assign(total, 0);
    m_multiAnchor = -1;
    if (m_customMode) {
        uint32_t lastGid = 0;
        bool seenFirstInGroup = false;
        for (size_t i = 0; i < m_customItems.size(); ++i) {
            const uint32_t gid = m_customItems[i].groupId;
            if (gid == 0) continue;
            if (gid != lastGid) {
                lastGid = gid;
                seenFirstInGroup = true; // Keep first item of each group
            } else if (seenFirstInGroup) {
                m_multiSelected[i] = 1;
                if (m_multiAnchor < 0) m_multiAnchor = static_cast<int>(i);
            }
        }
    }
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::RemoveCustomIndices(const std::vector<int>& indices) {
    if (!m_customMode || indices.empty()) return;
    std::vector<uint8_t> removeMask(m_customItems.size(), 0);
    for (int idx : indices) {
        if (idx >= 0 && idx < (int)m_customItems.size()) {
            removeMask[static_cast<size_t>(idx)] = 1;
        }
    }
    std::vector<GalleryCustomItem> kept;
    kept.reserve(m_customItems.size());
    for (size_t i = 0; i < m_customItems.size(); ++i) {
        if (!removeMask[i]) kept.push_back(std::move(m_customItems[i]));
    }
    m_customItems = std::move(kept);
    std::erase_if(m_collapsedGroups, [this](uint32_t gid) {
        return GetGroupTotalCount(gid) < 2u;
    });
    m_multiSelected.clear();
    m_savedMultiSelectPaths.clear();
    m_multiAnchor = -1;
    m_hoverIndex = -1;
    RebuildVisibleIndices();
    if (m_customItems.empty()) {
        Close(false);
        return;
    }
    if (m_selectedIndex >= (int)m_customItems.size()) {
        m_selectedIndex = (int)m_customItems.size() - 1;
    }
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

bool GalleryOverlay::IsGroupCollapsed(uint32_t groupId) const {
    if (groupId == 0) return false;
    return std::find(m_collapsedGroups.begin(), m_collapsedGroups.end(), groupId) != m_collapsedGroups.end();
}

uint32_t GalleryOverlay::GetGroupTotalCount(uint32_t groupId) const {
    if (!m_customMode || groupId == 0) return 0;
    uint32_t cnt = 0;
    for (const auto& it : m_customItems) {
        if (it.groupId == groupId) ++cnt;
    }
    return cnt;
}

bool GalleryOverlay::IsGroupHead(int realIdx) const {
    if (!m_customMode || realIdx < 0 || realIdx >= (int)m_customItems.size()) return false;
    const uint32_t gid = m_customItems[realIdx].groupId;
    if (gid == 0) return false;
    return (realIdx == 0) || (m_customItems[realIdx - 1].groupId != gid);
}

void GalleryOverlay::RebuildVisibleIndices() {
    m_visibleIndices.clear();
    m_layoutDirty = true;
    if (!m_customMode) return;
    m_visibleIndices.reserve(m_customItems.size());
    uint32_t prevGid = 0;
    bool prevCollapsed = false;
    for (size_t i = 0; i < m_customItems.size(); ++i) {
        const uint32_t gid = m_customItems[i].groupId;
        const bool isHead = (gid == 0) || (i == 0) || (gid != prevGid);
        if (isHead) {
            prevGid = gid;
            prevCollapsed = (gid > 0) && IsGroupCollapsed(gid);
            m_visibleIndices.push_back(static_cast<int>(i));
        } else if (!prevCollapsed) {
            m_visibleIndices.push_back(static_cast<int>(i));
        }
    }
}

void GalleryOverlay::EnsureVisibleGridLayout(int gridCols) const {
    const size_t visCount = GetVisibleItemCount();
    const int cols = (std::max)(1, gridCols);
    if (!m_layoutDirty && m_cachedLayoutCols == cols && m_visibleGridPos.size() == visCount) {
        return;
    }
    m_visibleGridPos.resize(visCount);
    if (!m_customMode) {
        for (size_t v = 0; v < visCount; ++v) {
            m_visibleGridPos[v] = { static_cast<int>(v % static_cast<size_t>(cols)),
                                    static_cast<int>(v / static_cast<size_t>(cols)) };
        }
        m_visibleTotalRows = static_cast<int>((visCount + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols));
    } else {
        int curCol = 0;
        int curRow = 0;
        uint32_t prevGid = 0;
        bool prevGroupCollapsed = false;
        for (size_t v = 0; v < visCount; ++v) {
            const int realIdx = m_visibleIndices[v];
            const uint32_t gid = (realIdx >= 0 && realIdx < static_cast<int>(m_customItems.size()))
                ? m_customItems[static_cast<size_t>(realIdx)].groupId : 0u;
            const bool curCollapsed = (gid > 0) && IsGroupCollapsed(gid);
            if (v > 0 && gid > 0 && gid != prevGid && curCol != 0 && !(prevGroupCollapsed && curCollapsed)) {
                ++curRow;
                curCol = 0;
            }
            m_visibleGridPos[v] = { curCol, curRow };
            prevGid = gid;
            prevGroupCollapsed = curCollapsed;
            if (++curCol >= cols) {
                curCol = 0;
                ++curRow;
            }
        }
        m_visibleTotalRows = (visCount == 0) ? 0 : (m_visibleGridPos.back().row + 1);
    }
    m_cachedLayoutCols = cols;
    m_layoutDirty = false;
}

size_t GalleryOverlay::GetVisibleItemCount() const {
    if (m_customMode) {
        return m_visibleIndices.size();
    }
    return GetItemCount();
}

int GalleryOverlay::VisibleToRealIndex(int visIdx) const {
    if (m_customMode) {
        if (visIdx >= 0 && visIdx < (int)m_visibleIndices.size()) {
            return m_visibleIndices[static_cast<size_t>(visIdx)];
        }
        return -1;
    }
    return visIdx;
}

int GalleryOverlay::RealToVisibleIndex(int realIdx) const {
    if (!m_customMode) return realIdx;
    for (size_t v = 0; v < m_visibleIndices.size(); ++v) {
        if (m_visibleIndices[v] == realIdx) return static_cast<int>(v);
    }
    if (realIdx >= 0 && realIdx < (int)m_customItems.size() && m_customItems[realIdx].groupId > 0) {
        const uint32_t gid = m_customItems[realIdx].groupId;
        for (size_t v = 0; v < m_visibleIndices.size(); ++v) {
            const int ri = m_visibleIndices[v];
            if (ri >= 0 && ri < (int)m_customItems.size() && m_customItems[ri].groupId == gid) {
                return static_cast<int>(v);
            }
        }
    }
    return m_visibleIndices.empty() ? -1 : 0;
}

void GalleryOverlay::ToggleGroupCollapse(uint32_t groupId) {
    if (!m_customMode || groupId == 0) return;
    auto it = std::find(m_collapsedGroups.begin(), m_collapsedGroups.end(), groupId);
    if (it != m_collapsedGroups.end()) {
        m_collapsedGroups.erase(it);
    } else {
        m_collapsedGroups.push_back(groupId);
    }
    RebuildVisibleIndices();
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::CollapseAllGroups() {
    if (!m_customMode || m_customItems.empty()) return;
    m_collapsedGroups.clear();
    for (size_t i = 0; i < m_customItems.size(); ++i) {
        const uint32_t gid = m_customItems[i].groupId;
        if (gid > 0 && IsGroupHead(static_cast<int>(i)) && GetGroupTotalCount(gid) >= 2) {
            if (std::find(m_collapsedGroups.begin(), m_collapsedGroups.end(), gid) == m_collapsedGroups.end()) {
                m_collapsedGroups.push_back(gid);
            }
        }
    }
    RebuildVisibleIndices();
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::ExpandAllGroups() {
    if (!m_customMode || m_collapsedGroups.empty()) return;
    m_collapsedGroups.clear();
    RebuildVisibleIndices();
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

int GalleryOverlay::GetDetailColumnCount(float availWidth, float scale) const {
    const uint32_t mask = g_config.GalleryDetailColumnsMask & 0x3Fu;
    const int bitCount = std::popcount(mask);
    float minColW = 320.0f * scale;
    if (bitCount >= 5) minColW = 480.0f * scale;
    else if (bitCount >= 3) minColW = 400.0f * scale;
    return std::clamp(static_cast<int>(availWidth / (minColW + 1e-5f)), 1, 4);
}

GalleryOverlay::DetailCardLayout GalleryOverlay::ComputeDetailCardLayout(const D2D1_RECT_F& cellRect, int realIdx, float scale) const {
    DetailCardLayout out;
    const uint32_t gid = (m_customMode && realIdx >= 0 && realIdx < (int)m_customItems.size())
        ? m_customItems[static_cast<size_t>(realIdx)].groupId : 0u;
    const bool isHead = (gid > 0) && IsGroupHead(realIdx);
    out.hasCollapse = isHead && (GetGroupTotalCount(gid) >= 2);
    const float memberIndent = (m_customMode && gid > 0 && !isHead) ? (14.0f * scale) : 0.0f;
    out.cardRect = D2D1::RectF(cellRect.left + memberIndent, cellRect.top, cellRect.right, cellRect.bottom);

    float x = out.cardRect.left + (gid > 0 ? 5.0f * scale : 2.0f * scale);
    if (out.hasCollapse) {
        out.collapseRect = D2D1::RectF(x, out.cardRect.top + 3.0f * scale, x + 34.0f * scale, out.cardRect.bottom - 3.0f * scale);
        x = out.collapseRect.right + 2.0f * scale;
    }
    out.checkboxHitRect = D2D1::RectF(x, out.cardRect.top, x + 26.0f * scale, out.cardRect.bottom);
    x = out.checkboxHitRect.right + 4.0f * scale;

    const float rowH = out.cardRect.bottom - out.cardRect.top;
    const float thumbPad = 6.0f * scale;
    const float thumbSide = (std::max)(24.0f * scale, rowH - thumbPad * 2.0f);
    out.thumbRect = D2D1::RectF(
        std::round(x),
        std::round(out.cardRect.top + thumbPad),
        std::round(x + thumbSide),
        std::round(out.cardRect.top + thumbPad + thumbSide));
    out.infoLeft = out.thumbRect.right + 12.0f * scale;
    out.infoRight = out.cardRect.right - 12.0f * scale;
    return out;
}

GalleryOverlay::GridCardLayout GalleryOverlay::ComputeGridCardLayout(const D2D1_RECT_F& cellRect, int realIdx, float scale) const {
    GridCardLayout out;
    out.checkboxHitRect = D2D1::RectF(cellRect.left, cellRect.top, cellRect.left + 26.0f * scale, cellRect.top + 28.0f * scale);

    const uint32_t gid = (m_customMode && realIdx >= 0 && realIdx < (int)m_customItems.size())
        ? m_customItems[static_cast<size_t>(realIdx)].groupId : 0u;
    const bool isHead = (gid > 0) && IsGroupHead(realIdx);
    const uint32_t groupTotal = isHead ? GetGroupTotalCount(gid) : 0u;
    out.hasCollapse = isHead && (groupTotal >= 2);
    if (out.hasCollapse) {
        const bool collapsed = IsGroupCollapsed(gid);
        wchar_t labelBuf[32]{};
        if (collapsed) {
            swprintf_s(labelBuf, L"\u25B8 #%u (+%u)", gid, groupTotal - 1);
        } else {
            swprintf_s(labelBuf, L"\u25BE #%u", gid);
        }
        const float chipLeft = cellRect.left + 26.0f * scale;
        const float chipTop = cellRect.top + 6.0f * scale;
        const float chipH = 16.0f * scale;
        const size_t labelLen = wcslen(labelBuf);
        float desiredW = (8.0f + 4.8f * static_cast<float>(labelLen)) * scale;
        if (m_dwriteFactory && m_textFormatBadge) {
            const DWRITE_WORD_WRAPPING prevWrap = m_textFormatBadge->GetWordWrapping();
            m_textFormatBadge->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                    labelBuf, static_cast<UINT32>(labelLen), m_textFormatBadge.Get(),
                    400.0f * scale, chipH, &layout)) && layout) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m)) && m.width > 0.0f) {
                    desiredW = std::ceil(m.width) + 8.0f * scale;
                }
            }
            m_textFormatBadge->SetWordWrapping(prevWrap);
        }
        const float maxW = (std::max)(24.0f * scale, (cellRect.right - 6.0f * scale) - chipLeft);
        const float chipW = (std::min)(desiredW, maxW);
        out.collapseVisualRect = D2D1::RectF(chipLeft, chipTop, chipLeft + chipW, chipTop + chipH);
        out.collapseHitRect = D2D1::RectF(
            chipLeft,
            cellRect.top,
            (std::min)(cellRect.right, chipLeft + chipW + 6.0f * scale),
            chipTop + chipH + 6.0f * scale);
    }

    const float btnSz = 24.0f * scale;
    const float mR = 6.0f * scale;
    const float mB = 8.0f * scale;
    out.previewBtnRect = D2D1::RectF(cellRect.right - mR - btnSz, cellRect.bottom - mB - btnSz, cellRect.right - mR, cellRect.bottom - mB);
    out.previewHitRect = D2D1::RectF(out.previewBtnRect.left - 4.0f * scale, out.previewBtnRect.top - 4.0f * scale, cellRect.right, cellRect.bottom);
    return out;
}

void GalleryOverlay::ToggleMultiSelect(int index, bool shiftRange) {
    const size_t total = GetItemCount();
    if (index < 0 || index >= (int)total) return;
    if (m_multiSelected.size() != total) {
        m_multiSelected.resize(total, 0);
    }
    if (shiftRange && m_multiAnchor >= 0 && m_multiAnchor < (int)total) {
        if (m_customMode) {
            const int visA = RealToVisibleIndex(m_multiAnchor);
            const int visB = RealToVisibleIndex(index);
            if (visA >= 0 && visB >= 0 && !m_visibleIndices.empty()) {
                const int loV = (std::min)(visA, visB);
                const int hiV = (std::min)((std::max)(visA, visB), static_cast<int>(m_visibleIndices.size()) - 1);
                for (int v = loV; v <= hiV; ++v) {
                    const int ri = m_visibleIndices[static_cast<size_t>(v)];
                    if (ri >= 0 && ri < (int)total) {
                        m_multiSelected[static_cast<size_t>(ri)] = 1;
                    }
                }
            } else {
                // Anchor was hidden (e.g. collapsed group); fall back to selecting clicked item and resetting anchor
                m_multiSelected[static_cast<size_t>(index)] = 1;
                m_multiAnchor = index;
            }
        } else {
            const int lo = (std::min)(m_multiAnchor, index);
            const int hi = (std::max)(m_multiAnchor, index);
            for (int k = lo; k <= hi; ++k) {
                m_multiSelected[static_cast<size_t>(k)] = 1;
            }
        }
    } else {
        m_multiSelected[static_cast<size_t>(index)] = m_multiSelected[static_cast<size_t>(index)] ? 0 : 1;
        m_multiAnchor = index;
    }
    m_selectedIndex = index;
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

static bool ComputeWicDimAndEntropy(
    const std::wstring& path,
    bool needDim,
    bool needEntropy,
    uint32_t& outW,
    uint32_t& outH,
    double& outEntropy
) {
    if (path.empty() || path.find(L'|') != std::wstring::npos) return false;
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = SUCCEEDED(hrCo);
    struct CoGuard { bool active; ~CoGuard() { if (active) CoUninitialize(); } } coGuard{ didInit };

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) {
        return false;
    }
    if (needDim) {
        outW = w;
        outH = h;
    }
    if (needEntropy) {
        ComPtr<IWICBitmapSource> src = frame;
        constexpr UINT kMaxEdge = 192;
        UINT sw = w, sh = h;
        if (w > kMaxEdge || h > kMaxEdge) {
            if (w >= h) {
                sw = kMaxEdge;
                sh = (std::max)(1u, static_cast<UINT>((static_cast<uint64_t>(h) * kMaxEdge) / w));
            } else {
                sh = kMaxEdge;
                sw = (std::max)(1u, static_cast<UINT>((static_cast<uint64_t>(w) * kMaxEdge) / h));
            }
            ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
                SUCCEEDED(scaler->Initialize(src.Get(), sw, sh, WICBitmapInterpolationModeLinear))) {
                src = scaler;
            } else {
                sw = w;
                sh = h;
            }
        }
        ComPtr<IWICFormatConverter> conv;
        if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv &&
            SUCCEEDED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            const UINT stride = sw * 4;
            std::vector<uint8_t> pixels(static_cast<size_t>(stride) * sh);
            if (SUCCEEDED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) {
                uint32_t hist[256]{};
                const uint64_t total = static_cast<uint64_t>(sw) * sh;
                for (UINT y = 0; y < sh; ++y) {
                    const uint8_t* row = pixels.data() + static_cast<size_t>(y) * stride;
                    for (UINT x = 0; x < sw; ++x) {
                        const uint32_t b = row[x * 4 + 0];
                        const uint32_t g = row[x * 4 + 1];
                        const uint32_t r = row[x * 4 + 2];
                        const uint32_t lum = (77u * r + 150u * g + 29u * b) >> 8;
                        ++hist[lum & 0xFFu];
                    }
                }
                if (total > 0) {
                    double ent = 0.0;
                    const double invTotal = 1.0 / static_cast<double>(total);
                    for (uint32_t c : hist) {
                        if (c == 0) continue;
                        const double p = static_cast<double>(c) * invTotal;
                        ent -= p * std::log2(p);
                    }
                    outEntropy = ent;
                }
            }
        }
    }
    return true;
}

GalleryOverlay::DetailMetaEntry GalleryOverlay::GetOrQueueDetailMeta(
    int, const std::wstring& path, ImageID imgId, bool wantEntropy
) const {
    DetailMetaEntry result;
    if (path.empty()) return result;

    bool needWorker = false;
    bool workerNeedBasic = false;
    bool workerNeedDim = false;
    bool workerNeedEntropy = false;

    const auto state = m_detailMetaState;
    if (!state) return result;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        DetailMetaEntry* found = nullptr;
        for (auto& e : state->cache) {
            if (_wcsicmp(e.path.c_str(), path.c_str()) == 0) {
                found = &e;
                break;
            }
        }
        if (!found) {
            if (state->cache.size() > 1024) {
                state->cache.erase(state->cache.begin(), state->cache.begin() + 256);
            }
            DetailMetaEntry entry;
            entry.path = path;
            const size_t slash = path.find_last_of(L"\\/");
            if (slash != std::wstring::npos && slash > 0) {
                entry.dirText = path.substr(0, slash);
            }
            if (const wchar_t* ext = PathFindExtensionW(path.c_str()); ext && ext[0] == L'.' && ext[1] != L'\0') {
                std::wstring fmt(ext + 1);
                for (wchar_t& ch : fmt) ch = towupper(ch);
                entry.formatText = std::move(fmt);
            }
            if (path.find(L'|') != std::wstring::npos) {
                entry.basicReady = true;
            }
            state->cache.push_back(std::move(entry));
            found = &state->cache.back();
        }

        if (!found->dimReady && !found->failed && m_pThumbMgr) {
            const auto info = m_pThumbMgr->GetImageInfo(imgId);
            if (info.isValid && !info.isFailed && info.origWidth > 0 && info.origHeight > 0) {
                found->width = static_cast<uint32_t>(info.origWidth);
                found->height = static_cast<uint32_t>(info.origHeight);
                if (found->fileSize == 0 && info.fileSize > 0) found->fileSize = info.fileSize;
                found->dimReady = true;
            }
        }

        workerNeedBasic = !found->basicReady && !found->failed;
        workerNeedDim = !found->dimReady && !found->failed;
        workerNeedEntropy = wantEntropy && !found->entropyReady && !found->failed;
        if ((workerNeedBasic || workerNeedDim || workerNeedEntropy) && !found->entropyQueued) {
            found->entropyQueued = true;
            needWorker = true;
        }
        result = *found;
    }

    if (needWorker && !state->shuttingDown.load(std::memory_order_acquire)) {
        QuickView::PostThreadPool([state, path, workerNeedBasic, workerNeedDim, workerNeedEntropy]() {
            if (state->shuttingDown.load(std::memory_order_acquire)) return;
            uint64_t basicFileSize = 0;
            bool hasBasicFileSize = false;
            std::wstring modifiedText;
            if (workerNeedBasic && path.find(L'|') == std::wstring::npos) {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
                    basicFileSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                    hasBasicFileSize = true;
                    FILETIME localFt{};
                    SYSTEMTIME st{};
                    if (FileTimeToLocalFileTime(&fad.ftLastWriteTime, &localFt) && FileTimeToSystemTime(&localFt, &st)) {
                        wchar_t dtBuf[32]{};
                        swprintf_s(dtBuf, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
                        modifiedText = dtBuf;
                    }
                }
            }

            uint32_t w = 0, h = 0;
            double ent = 0.0;
            bool wicOk = true;
            if (workerNeedDim || workerNeedEntropy) {
                wicOk = ComputeWicDimAndEntropy(path, workerNeedDim, workerNeedEntropy, w, h, ent);
            }
            if (state->shuttingDown.load(std::memory_order_acquire)) return;
            const bool wicFailed = (workerNeedDim || workerNeedEntropy) && (!wicOk || (workerNeedDim && (w == 0 || h == 0)));
            bool updated = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                for (auto& e : state->cache) {
                    if (_wcsicmp(e.path.c_str(), path.c_str()) == 0) {
                        e.entropyQueued = false;
                        if (workerNeedBasic) {
                            if (hasBasicFileSize && (e.fileSize == 0 || basicFileSize > 0)) {
                                e.fileSize = basicFileSize;
                            }
                            if (!modifiedText.empty()) {
                                e.modifiedText = std::move(modifiedText);
                            }
                            e.basicReady = true;
                            updated = true;
                        }
                        if (wicFailed) {
                            e.failed = true;
                        } else {
                            if (workerNeedDim && w > 0 && h > 0) {
                                e.width = w;
                                e.height = h;
                                e.dimReady = true;
                                updated = true;
                            }
                            if (workerNeedEntropy) {
                                e.entropy = ent;
                                e.entropyReady = true;
                                updated = true;
                            }
                        }
                        break;
                    }
                }
            }
            if (updated && !state->shuttingDown.load(std::memory_order_acquire)) {
                RequestRepaint(QuickView::PaintLayer::Gallery);
                const HWND targetHwnd = g_mainHwnd;
                if (targetHwnd && ::IsWindow(targetHwnd)) {
                    ::PostMessageW(targetHwnd, WM_APP + 4, 0, 0);
                }
            }
        });
    }

    return result;
}

void GalleryOverlay::Open(int currentIndex, GalleryMode targetMode, bool freezeDismissal) {
    m_customMode = false;
    m_customItems.clear();
    m_customTitle.clear();
    m_multiSelected.clear();
    m_collapsedGroups.clear();
    m_visibleIndices.clear();
    m_multiAnchor = -1;
    if (m_pNav) {
        m_pNav->EnsureMaterialized(true);
    }
    if (!m_pNav || m_pNav->Count() == 0) return;
    if (currentIndex < 0 || currentIndex >= (int)m_pNav->Count()) {
        currentIndex = (std::max)(m_pNav->Index(), 0);
    }
    
    m_mode = targetMode;
    m_targetProgress = 1.0f;
    m_targetGridProgress = (targetMode == GalleryMode::FullGrid) ? 1.0f : 0.0f;
    m_selectedIndex = currentIndex;
    m_lastSyncedNavIndex = -2;
    m_layoutDirty = true;
    
    // Save and hide Info Panel (Only for FullGrid, keep open for Filmstrip)
    if (targetMode == GalleryMode::FullGrid && g_runtime.ShowInfoPanel) {
        m_restoreInfoPanel = true;
        g_runtime.ShowInfoPanel = false;
        g_toolbar.SetExifState(false);
        RequestRepaint(QuickView::PaintLayer::Static);
    }
    
    // Reset transient states
    m_scrollTop = 0.0f;
    m_scrollLeft = 0.0f;
    m_targetScrollLeft = -1.0f;
    m_hoverIndex = -1;
    m_velocityX = 0.0f;
    m_lastUserScrollTime = 0;
    m_recenterPending = false;
    m_needsEnsureVisible = true;
    m_dragYOffset = 0.0f;
    m_dismissalTimer = 0.0f;
    m_hoverDelayTimer = 0.0f;
    m_expandHoverTimer = 0.0f;
    m_isLButtonDown = false;
    m_dragMode = DragMode::None;
    m_freezeDismissalUntilEnter = freezeDismissal;

    m_appliedThumbTier = (m_preferredCellWidth >= 210.0f) ? 512 : 320;
    if (m_pThumbMgr) {
        m_pThumbMgr->SetTargetSize(m_appliedThumbTier);
    }
    
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::OpenCustomItems(std::vector<GalleryCustomItem> items, std::wstring headerTitle, GalleryMode targetMode) {
    if (items.empty()) return;
    m_customMode = true;
    m_customItems = std::move(items);
    m_customTitle = std::move(headerTitle);
    m_multiSelected.clear();
    m_multiAnchor = -1;

    // Session persistence: restore previously checked paths & collapse/scroll state when re-entering
    if (!m_savedMultiSelectPaths.empty()) {
        size_t matched = 0;
        std::vector<uint8_t> restored(m_customItems.size(), 0);
        for (size_t i = 0; i < m_customItems.size(); ++i) {
            for (const auto& savedP : m_savedMultiSelectPaths) {
                if (_wcsicmp(m_customItems[i].filePath.c_str(), savedP.c_str()) == 0) {
                    restored[i] = 1;
                    ++matched;
                    if (m_multiAnchor < 0) m_multiAnchor = static_cast<int>(i);
                    break;
                }
            }
        }
        if (matched > 0) {
            m_multiSelected = std::move(restored);
        } else {
            m_savedMultiSelectPaths.clear();
        }
    }

    const bool sameSession = (!m_savedCustomTitle.empty() && m_customTitle == m_savedCustomTitle);
    m_collapsedGroups.clear();
    if (sameSession && !m_savedCollapsedGroupKeys.empty()) {
        for (const auto& item : m_customItems) {
            if (item.groupId == 0 || GetGroupTotalCount(item.groupId) < 2u) continue;
            if (std::find(m_collapsedGroups.begin(), m_collapsedGroups.end(), item.groupId) != m_collapsedGroups.end()) {
                continue;
            }
            for (const auto& savedPath : m_savedCollapsedGroupKeys) {
                if (_wcsicmp(item.filePath.c_str(), savedPath.c_str()) == 0) {
                    m_collapsedGroups.push_back(item.groupId);
                    break;
                }
            }
        }
    }
    RebuildVisibleIndices();

    m_mode = targetMode;
    m_targetProgress = 1.0f;
    m_targetGridProgress = (targetMode == GalleryMode::FullGrid) ? 1.0f : 0.0f;
    m_selectedIndex = 0;
    m_lastSyncedNavIndex = -2;

    if (targetMode == GalleryMode::FullGrid && g_runtime.ShowInfoPanel) {
        m_restoreInfoPanel = true;
        g_runtime.ShowInfoPanel = false;
        g_toolbar.SetExifState(false);
        RequestRepaint(QuickView::PaintLayer::Static);
    }

    m_scrollTop = sameSession ? m_savedCustomScrollTop : 0.0f;
    m_scrollLeft = 0.0f;
    m_targetScrollLeft = -1.0f;
    m_hoverIndex = -1;
    m_velocityX = 0.0f;
    m_lastUserScrollTime = 0;
    m_recenterPending = false;
    m_needsEnsureVisible = !sameSession;
    m_dragYOffset = 0.0f;
    m_dismissalTimer = 0.0f;
    m_hoverDelayTimer = 0.0f;
    m_expandHoverTimer = 0.0f;
    m_isLButtonDown = false;
    m_dragMode = DragMode::None;
    m_freezeDismissalUntilEnter = false;

    m_appliedThumbTier = (m_preferredCellWidth >= 210.0f) ? 512 : 320;
    if (m_pThumbMgr) {
        m_pThumbMgr->SetTargetSize(m_appliedThumbTier);
    }

    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::Close(bool keepSelection) {
    if (m_customMode && !m_customItems.empty()) {
        m_savedCustomTitle = m_customTitle;
        m_savedCollapsedGroupKeys.clear();
        for (const auto& item : m_customItems) {
            if (item.groupId != 0 && IsGroupCollapsed(item.groupId)) {
                m_savedCollapsedGroupKeys.push_back(item.filePath);
            }
        }
        m_savedCustomScrollTop = m_scrollTop;
        m_savedMultiSelectPaths.clear();
        for (size_t i = 0; i < (std::min)(m_customItems.size(), m_multiSelected.size()); ++i) {
            if (m_multiSelected[i]) {
                m_savedMultiSelectPaths.push_back(m_customItems[i].filePath);
            }
        }
    }

    m_targetProgress = 0.0f;
    m_targetGridProgress = 0.0f;
    m_mode = GalleryMode::Hidden;
    m_expandHoverTimer = 0.0f;
    m_gridSliderDragging = false;
    m_freezeDismissalUntilEnter = false;
    if (!keepSelection) {
        m_selectedIndex = -1;
        m_customMode = false;
        m_customItems.clear();
        m_customTitle.clear();
        m_multiSelected.clear();
        m_collapsedGroups.clear();
        m_savedCollapsedGroupKeys.clear();
        m_savedMultiSelectPaths.clear();
        m_savedCustomTitle.clear();
        m_visibleIndices.clear();
        m_visibleGridPos.clear();
        m_visibleTotalRows = 0;
        m_layoutDirty = true;
        m_multiAnchor = -1;
        if (m_detailMetaState) {
            std::lock_guard<std::mutex> lock(m_detailMetaState->mutex);
            m_detailMetaState->cache.clear();
        }
    }
    if (m_pThumbMgr) m_pThumbMgr->ClearQueue();
    
    // Restore Info Panel if it was hidden on Open
    if (m_restoreInfoPanel) {
        g_runtime.ShowInfoPanel = true;
        m_restoreInfoPanel = false;
        g_toolbar.SetExifState(true);
        RequestRepaint(QuickView::PaintLayer::Static);
    }
    
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::SetMode(GalleryMode mode) {
    if (m_mode == mode) return;
    m_mode = mode;
    m_targetGridProgress = (mode == GalleryMode::FullGrid) ? 1.0f : 0.0f;
    m_expandHoverTimer = 0.0f;
    m_bottomHintHover = false;
    RequestRepaint(QuickView::PaintLayer::Gallery);
}

void GalleryOverlay::Update(float deltaTime, HWND hwnd) {
    m_hwnd = hwnd;
    bool repaintNeeded = false;
    const float dt = std::max(0.0f, deltaTime);
    auto dampAlpha = [dt](float speed) -> float {
        return 1.0f - std::exp(-speed * dt);
    };
    
    // 1. Transition Progress interpolation (Hidden <-> Filmstrip)
    if (fabsf(m_transitionProgress - m_targetProgress) > 0.001f) {
        if (!g_config.GlassUIAnimations) {
            m_transitionProgress = m_targetProgress;
        } else {
            m_transitionProgress += (m_targetProgress - m_transitionProgress) * dampAlpha(12.0f);
            if (fabsf(m_transitionProgress - m_targetProgress) <= 0.001f) m_transitionProgress = m_targetProgress;
        }
        repaintNeeded = true;
    }
    
    // 2. Grid Progress interpolation (Filmstrip <-> FullGrid)
    if (fabsf(m_gridProgress - m_targetGridProgress) > 0.001f) {
        if (!g_config.GlassUIAnimations) {
            m_gridProgress = m_targetGridProgress;
        } else {
            m_gridProgress += (m_targetGridProgress - m_gridProgress) * dampAlpha(10.0f);
            if (fabsf(m_gridProgress - m_targetGridProgress) <= 0.001f) m_gridProgress = m_targetGridProgress;
        }
        repaintNeeded = true;
    }
    
    // 3. Physical Inertia for Horizontal Scroll
    if (!m_isLButtonDown && fabsf(m_velocityX) > 0.1f) {
        m_scrollLeft -= m_velocityX * dt;
        m_velocityX *= powf(m_friction, dt * 60.0f);
        
        if (m_scrollLeft < 0.0f) {
            m_scrollLeft = 0.0f;
            m_velocityX = 0.0f;
        }
        if (m_scrollLeft > m_maxScrollLeft) {
            m_scrollLeft = m_maxScrollLeft;
            m_velocityX = 0.0f;
        }
        m_targetScrollLeft = m_scrollLeft;
        repaintNeeded = true;
    } else if (m_gridProgress < 0.2f && !m_isLButtonDown) {
        // Smooth scroll interpolation for Filmstrip horizontal scrolling
        if (m_targetScrollLeft < 0.0f) {
            m_targetScrollLeft = m_scrollLeft;
        }
        if (fabsf(m_scrollLeft - m_targetScrollLeft) > 0.1f) {
            if (!g_config.GlassUIAnimations) {
                m_scrollLeft = std::clamp(m_targetScrollLeft, 0.0f, m_maxScrollLeft);
            } else {
                m_scrollLeft += (m_targetScrollLeft - m_scrollLeft) * dampAlpha(12.0f);
                m_scrollLeft = std::clamp(m_scrollLeft, 0.0f, m_maxScrollLeft);
            }
            repaintNeeded = true;
        }
    } else {
        // Under manual dragging or non-filmstrip mode, keep target in sync
        m_targetScrollLeft = m_scrollLeft;
    }
    
    // 4. Alpha Transitions for Arrows & Visual Cues
    float targetLeftArrowAlpha = (m_arrowLeftHover && m_gridProgress < 0.2f) ? 1.0f : 0.0f;
    if (fabsf(m_arrowLeftAlpha - targetLeftArrowAlpha) > 0.01f) {
        m_arrowLeftAlpha = g_config.GlassUIAnimations
            ? (m_arrowLeftAlpha + (targetLeftArrowAlpha - m_arrowLeftAlpha) * dampAlpha(12.0f))
            : targetLeftArrowAlpha;
        repaintNeeded = true;
    }
    
    float targetRightArrowAlpha = (m_arrowRightHover && m_gridProgress < 0.2f) ? 1.0f : 0.0f;
    if (fabsf(m_arrowRightAlpha - targetRightArrowAlpha) > 0.01f) {
        m_arrowRightAlpha = g_config.GlassUIAnimations
            ? (m_arrowRightAlpha + (targetRightArrowAlpha - m_arrowRightAlpha) * dampAlpha(12.0f))
            : targetRightArrowAlpha;
        repaintNeeded = true;
    }
    
    float targetHintAlpha = m_bottomHintHover ? 1.0f : 0.35f;
    if (fabsf(m_bottomHintAlpha - targetHintAlpha) > 0.01f) {
        m_bottomHintAlpha = g_config.GlassUIAnimations
            ? (m_bottomHintAlpha + (targetHintAlpha - m_bottomHintAlpha) * dampAlpha(10.0f))
            : targetHintAlpha;
        repaintNeeded = true;
    }
    
    // 5. Grid columns zoom debounce
    if (m_isZooming) {
        m_zoomDebounceTimer -= deltaTime;
        if (m_zoomDebounceTimer <= 0.0f) {
            m_isZooming = false;
            repaintNeeded = true;
            const int desiredTier = (m_preferredCellWidth >= 210.0f) ? 512 : 320;
            if (desiredTier != m_appliedThumbTier) {
                m_appliedThumbTier = desiredTier;
                if (m_pThumbMgr) {
                    m_pThumbMgr->SetTargetSize(m_appliedThumbTier);
                }
            }
            SaveConfig(); // Persist changes once the user stops zooming
        }
        if (m_cols != m_targetCols) {
            m_cols = m_targetCols;
            repaintNeeded = true;
        }
    }
    
    // 6. Hover Hotspot Delay Timer (Trigger Mode 1)
    if (g_cropState.IsActive) {
        if (m_hoveringHotspot || m_hoverDelayTimer > 0.0f) {
            m_hoveringHotspot = false;
            m_hoverDelayTimer = 0.0f;
            repaintNeeded = true;
        }
    } else if (g_config.GalleryTriggerMode == 1 && m_hoveringHotspot && m_mode == GalleryMode::Hidden) {
        m_hoverDelayTimer += deltaTime;
        if (m_hoverDelayTimer >= g_config.GalleryDwellTime) { // Configurable dwell time
            int initialIdx = (m_selectedIndex >= 0)
                ? m_selectedIndex
                : ((m_pNav && m_pNav->Index() >= 0) ? m_pNav->Index() : 0);
            Open(initialIdx, GalleryMode::Filmstrip);
            if (hwnd) {
                SetTimer(hwnd, 998, 16, nullptr);
            }
            m_hoverDelayTimer = 0.0f;
            m_hoveringHotspot = false;
        }
        repaintNeeded = true;
    } else if (!m_hoveringHotspot && m_hoverDelayTimer > 0.0f) {
        m_hoverDelayTimer -= deltaTime * 2.0f;
        if (m_hoverDelayTimer < 0.0f) m_hoverDelayTimer = 0.0f;
        repaintNeeded = true;
    }
    
    // 6c. Hover Expand logic (when GalleryExpandOnClickOnly is false and not disabled)
    if (!g_config.GalleryExpandOnClickOnly && g_config.GalleryTriggerMode != 3 && 
        m_mode == GalleryMode::Filmstrip && m_bottomHintHover && m_gridProgress < 0.01f) {
        m_expandHoverTimer += deltaTime;
        const float dwellTime = (g_config.GalleryDwellTime > 0.01f) ? g_config.GalleryDwellTime : 0.25f;
        if (m_expandHoverTimer >= dwellTime) { // Configurable dwell time for expand hotspot
            SetMode(GalleryMode::FullGrid);
            m_expandHoverTimer = 0.0f;
        }
        repaintNeeded = true;
    } else {
        m_expandHoverTimer = 0.0f;
    }
    
    // 7. Auto Dismissal Delay Timer with global physical cursor polling & tolerance
    if (m_mode != GalleryMode::Hidden) {
        float width = m_lastSize.width;
        float height = m_lastSize.height;
        if (width <= 0.0f) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            width = (float)(rc.right - rc.left);
            height = (float)(rc.bottom - rc.top);
        }
        
        float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
        float filmCellSize = GetFilmCellSize() * scale;
        float filmGap = filmCellSize * 0.10f;
        float filmPadding = filmGap + 3.0f * scale;
        float targetH = (m_mode == GalleryMode::FullGrid || m_targetGridProgress > 0.5f)
            ? height
            : (filmCellSize + 2.0f * filmPadding);
            
        float tolerance = 40.0f * scale;
            
        POINT screenPt;
        if (GetCursorPos(&screenPt)) {
            POINT clientPt = screenPt;
            ScreenToClient(hwnd, &clientPt);
            
            RECT rcClient;
            GetClientRect(hwnd, &rcClient);
            bool inClient = (clientPt.x >= 0 && clientPt.x <= (rcClient.right - rcClient.left) &&
                             clientPt.y >= 0 && clientPt.y <= (rcClient.bottom - rcClient.top));
            
            // Tolerance margins scaled by DPI around all sides of the gallery bounds, only active if mouse is still in the client area
            bool mouseInside = inClient && (clientPt.x >= -(int)tolerance && clientPt.x <= (int)(width + tolerance) &&
                                            clientPt.y >= -(int)tolerance && clientPt.y <= (int)(targetH + tolerance));
            if (mouseInside) {
                m_mouseInGallery = true;
                m_freezeDismissalUntilEnter = false;
                m_dismissalTimer = 0.0f;
            } else {
                m_mouseInGallery = false;
            }
        }
        
        // [Fix] When a context menu popup is active, freeze auto-dismiss entirely.
        // Running the fade-out animation while a DComp popup is open wastes GPU frames
        // and destabilizes the popup's DWM Acrylic/Mica backdrop composition.
        const bool menuOpen = QuickView::UI::Menu::GeekContextMenu::IsMenuOpen();
        if (menuOpen) {
            m_dismissalTimer = 0.0f;
            // Snap any in-progress fade to its target so we stop driving repaints.
            if (fabsf(m_transitionProgress - m_targetProgress) > 0.001f) {
                m_transitionProgress = m_targetProgress;
                m_gridProgress = m_targetGridProgress;
                repaintNeeded = true;
            }
        }

        extern bool g_isDraggingFilmstrip;
        if (!menuOpen && !m_mouseInGallery && !m_isPinned && !m_freezeDismissalUntilEnter && !g_isDraggingFilmstrip && !g_imagePath.empty() && m_mode != GalleryMode::FullGrid && m_targetGridProgress < 0.5f) {
            m_dismissalTimer += deltaTime;
            if (m_dismissalTimer >= g_config.GalleryExitDelay) {
                Close(true);
                m_dismissalTimer = 0.0f;
            }
            repaintNeeded = true;
        }

        // 8. User scroll cooldown check (robust against idle demand-driven rendering)
        if (m_recenterPending && (GetTickCount() - m_lastUserScrollTime >= 3000)) {
            EnsureVisible(m_selectedIndex, m_lastSize, true);
            m_recenterPending = false;
            repaintNeeded = true;
        }

        // Follow navigator index only when it *changes* (and is valid). A directory
        // Initialize leaves Index() == -1; do not clobber arrow-key selection every tick.
        if (!m_customMode && m_pNav) {
            int navIdx = m_pNav->Index();
            if (navIdx != m_lastSyncedNavIndex) {
                m_lastSyncedNavIndex = navIdx;
                if (navIdx >= 0 && m_selectedIndex != navIdx) {
                    m_selectedIndex = navIdx;
                    if (GetTickCount() - m_lastUserScrollTime >= 3000) {
                        EnsureVisible(m_selectedIndex, m_lastSize, true);
                        m_recenterPending = false;
                    } else {
                        m_recenterPending = true;
                    }
                    repaintNeeded = true;
                }
            }
        }
    }
    
    if (repaintNeeded) {
        RequestRepaint(QuickView::PaintLayer::Gallery);
        if (fabsf(m_transitionProgress - m_targetProgress) > 0.001f ||
            fabsf(m_gridProgress - m_targetGridProgress) > 0.001f) {
            RequestRepaint(QuickView::PaintLayer::Static);
        }
        if (m_mode == GalleryMode::Hidden) {
            RequestRepaint(QuickView::PaintLayer::Dynamic);
        }
        if (g_mainHwnd) {
            ::PostMessageW(g_mainHwnd, WM_APP + 4, 0, 0); // WM_DEFERRED_REPAINT
        }
    }
}

float GalleryOverlay::GetVisualHeight(float winH) const {
    float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    float cellSize = GetFilmCellSize() * scale;
    float filmGap = cellSize * 0.10f;
    float filmPadding = filmGap + 3.0f * scale;
    float filmstripH = cellSize + 2.0f * filmPadding;
    float gridH = winH;
    float currentH = filmstripH + (gridH - filmstripH) * m_gridProgress;
    return currentH * m_transitionProgress;
}

bool GalleryOverlay::HitTestArea(int x, int y, float winW, float winH) const {
    if (!IsVisible()) return false;
    float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    float cellSize = GetFilmCellSize() * scale;
    float filmGap = cellSize * 0.10f;
    float filmPadding = filmGap + 3.0f * scale;
    float targetH = (m_mode == GalleryMode::FullGrid || m_targetGridProgress > 0.5f)
        ? winH
        : (cellSize + 2.0f * filmPadding);
    // Outer bounds tolerance zone scaled by DPI to prevent mistriggering auto-hide at edges
    float tolerance = 40.0f * scale;
    return (x >= -(int)tolerance && x <= (int)(winW + tolerance) && y >= -(int)tolerance && y <= (int)(targetH + tolerance));
}

void GalleryOverlay::CreateDeviceResources(ID2D1RenderTarget* pDC) {
    if (!pDC) return;
    if (!m_brushBg) pDC->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &m_brushBg);
    if (!m_brushSelection) pDC->CreateSolidColorBrush(QuickView::UI::Theme::GetThemePalette().accentFill, &m_brushSelection);
    if (!m_brushText) pDC->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &m_brushText);
    if (!m_brushOverlay) pDC->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.5f), &m_brushOverlay);
}

void GalleryOverlay::DiscardDeviceResources() {
    m_brushBg.Reset();
    m_brushSelection.Reset();
    m_brushText.Reset();
    m_brushOverlay.Reset();
    m_brushPinnedGradient.Reset();
    m_pinnedGradientStops.Reset();
}

void GalleryOverlay::Render(ID2D1DeviceContext *pDC, const D2D1_SIZE_F &size,
                             ID2D1CommandList *pBgCmdList,
                             const D2D1_MATRIX_3X2_F &bgTransform) {
    if (!pDC || GetItemCount() == 0) return;
    if (m_mode == GalleryMode::Hidden && m_transitionProgress <= 0.001f) return;

    // Ensure all D2D device brushes are initialized atomically regardless of render branches
    CreateDeviceResources(pDC);
    if (!IsVisible() || !m_pThumbMgr || (!m_customMode && !m_pNav)) return;
    
    // Dynamic columns calculation based on preferred thumbnail size and available width
    float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    float currentPadding = PADDING * scale;
    float availWidth = size.width - currentPadding * 2;
    float gapRatio = 0.10f;
    float prefCellW = m_preferredCellWidth * scale;
    
    // Dynamic column limits to allow reaching physical min (80px) and max (300px) at all aspect ratios / resolutions
    int minCols = std::clamp((int)(availWidth / (300.0f * scale + 1e-5f)), 2, 12);
    int maxCols = std::clamp((int)(availWidth / (80.0f * scale + 1e-5f)), minCols, 32);
    
    m_cols = std::clamp((int)std::round((availWidth / prefCellW + gapRatio) / (1.0f + gapRatio)), minCols, maxCols);
    m_targetCols = m_cols;
    
    bool sizeChanged = (m_lastSize.width != size.width || m_lastSize.height != size.height);
    m_lastSize = size;
    if (sizeChanged && m_selectedIndex >= 0) {
        EnsureVisible(m_selectedIndex, size);
    }
    
    float galleryH = GetVisualHeight(size.height);
    if (galleryH <= 0.0f) return;
    
    D2D1_RECT_F panelRect = D2D1::RectF(0.0f, 0.0f, size.width, galleryH);
    
    // 1. D2D GeekGlass Background Rendering
    m_geekGlass.InitializeResources(pDC);
    QuickView::UI::GeekGlass::GeekGlassConfig glassConfig;
    glassConfig.panelBounds = panelRect;
    glassConfig.cornerRadius = 0.0f;
    glassConfig.enableGeekGlass = g_config.EnableGeekGlass;
    glassConfig.theme = IsLightThemeActive() ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
    glassConfig.tintProfile = g_config.GlassTintProfile;
    
    // Boost gallery background opacity by a coefficient (e.g. 1.3x), or honor explicit GalleryBackdropOpacity setting.
    float galleryOpacityCoeff = 1.30f; 
    float boostedTintAlpha = (std::min)(1.0f, g_config.GlassTintAlpha * galleryOpacityCoeff);
    float boostedOpacity = (g_config.GalleryBackdropOpacity >= 10.0f)
        ? std::clamp(g_config.GalleryBackdropOpacity / 100.0f, 0.10f, 1.0f)
        : (std::min)(1.0f, (g_config.GlassPanelsOpacity / 100.0f) * galleryOpacityCoeff);

    glassConfig.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, boostedTintAlpha);
    glassConfig.tintAlpha = boostedTintAlpha;
    glassConfig.specularOpacity = g_config.GlassSpecularOpacity;
    glassConfig.blurStandardDeviation = g_config.GlassBlurSigma * g_uiScale * m_transitionProgress;
    glassConfig.opacity = boostedOpacity * m_transitionProgress;
    glassConfig.strokeWeight = g_config.GetVectorStrokeWeight();
    glassConfig.shadowOpacity = g_config.GlassShadowOpacity;
    glassConfig.pBackgroundCommandList = pBgCmdList;
    glassConfig.backgroundTransform = bgTransform;
    
    bool isPinnedFilmstrip = (m_isPinned && m_mode == GalleryMode::Filmstrip);
    bool isLight = IsLightThemeActive();

    if (isPinnedFilmstrip) {
        // [Pinned Filmstrip Mode] Ambient Cyber Gradient Injection (3% Cold Slate / Cyber Blue Mist)
        // When pinned, the main image shifts down below galleryH, leaving a black void in pBgCmdList.
        // Instead of sampling the black void which turns the glass dark/dirty, we render a high-end ambient gradient base.
        if (!m_brushPinnedGradient || m_pinnedGradientIsLight != isLight || fabsf(m_pinnedGradientHeight - galleryH) > 1.0f) {
            m_pinnedGradientStops.Reset();
            m_brushPinnedGradient.Reset();

            D2D1_GRADIENT_STOP stops[3];
            if (isLight) {
                // [High-End Cyber-Mica 3-Stop Gradient - Light Mode] Glacier Aurora Crystal
                // Top: Crisp Glacier Specular Shine (99% White with subtle ice tint)
                stops[0].position = 0.0f;
                stops[0].color = D2D1::ColorF(0.990f, 0.992f, 1.000f, 1.0f);
                // Middle: Refined Cool Cyber-Slate Glass Core
                stops[1].position = 0.42f;
                stops[1].color = D2D1::ColorF(0.915f, 0.935f, 0.970f, 1.0f);
                // Bottom: Deep Structural Cyan-Titanium Edge providing noticeable 3D levitation
                stops[2].position = 1.0f;
                stops[2].color = D2D1::ColorF(0.825f, 0.855f, 0.910f, 1.0f);
            } else {
                // [High-End Cyber-Mica 3-Stop Gradient - Dark Mode] Midnight Titanium Cyber-Mica
                // Top: Cyan-Titanium Crest reflecting top ambient lighting
                stops[0].position = 0.0f;
                stops[0].color = D2D1::ColorF(0.145f, 0.165f, 0.220f, 1.0f);
                // Middle: Deep Cyber-Blue Obsidian Core (atmospheric & durable)
                stops[1].position = 0.38f;
                stops[1].color = D2D1::ColorF(0.088f, 0.105f, 0.150f, 1.0f);
                // Bottom: Heavy Deep Space Void anchoring the suspended top band
                stops[2].position = 1.0f;
                stops[2].color = D2D1::ColorF(0.035f, 0.040f, 0.060f, 1.0f);
            }

            pDC->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &m_pinnedGradientStops);
            if (m_pinnedGradientStops) {
                pDC->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, galleryH)),
                    D2D1::BrushProperties(),
                    m_pinnedGradientStops.Get(),
                    &m_brushPinnedGradient
                );
                m_pinnedGradientIsLight = isLight;
                m_pinnedGradientHeight = galleryH;
            }
        }

        if (m_brushPinnedGradient) {
            m_brushPinnedGradient->SetOpacity(m_transitionProgress);
            pDC->FillRectangle(panelRect, m_brushPinnedGradient.Get());
        }

        // Apply GeekGlass toppings (specular border, vector stroke, lighting reflections) on top of the ambient gradient
        if (g_config.EnableGeekGlass) {
            m_geekGlass.DrawGeekGlassToppings(pDC, glassConfig);
        }
    } else {
        // [Floating Mode] Normal GeekGlass sampling from background image
        m_geekGlass.DrawGeekGlassPanel(pDC, glassConfig);
        
        // Setup brushes
        if (!m_brushBg) pDC->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &m_brushBg);
        
        D2D1_COLOR_F bgClr = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
        
        // Material Boost Fill - only if GeekGlass is enabled (matches InfoPanel and Toolbar)
        if (g_config.EnableGeekGlass) {
            m_brushBg->SetColor(bgClr);
            m_brushBg->SetOpacity(glassConfig.opacity);
            pDC->FillRectangle(panelRect, m_brushBg.Get());
            
            m_geekGlass.DrawGeekGlassToppings(pDC, glassConfig);
        }
    }

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    if (!m_brushSelection) pDC->CreateSolidColorBrush(tp.accentFill, &m_brushSelection);
    if (!m_brushText) pDC->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &m_brushText);
    if (!m_brushOverlay) pDC->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.5f), &m_brushOverlay);

    bool isLightForText = tp.isLight;
    D2D1_COLOR_F txtClr = isLightForText ? D2D1::ColorF(0.12f, 0.12f, 0.15f, 1.0f) : D2D1::ColorF(D2D1::ColorF::White);
    D2D1_COLOR_F accClr = tp.accentText;

    m_brushSelection->SetColor(tp.accentFill);
    m_brushText->SetColor(txtClr);
    
    // 2. Text Format Initialization
    static float lastScale = 0.0f;
    if (fabsf(lastScale - g_uiScale) >= 0.001f) {
        m_textFormat.Reset();
        m_textFormatStats.Reset();
        m_textFormatOSD.Reset();
        m_textFormatBadge.Reset();
        lastScale = g_uiScale;
    }
    if (!m_dwriteFactory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf()));
    }
    if (m_dwriteFactory && !m_textFormat) {
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f * g_uiScale, AppStrings::g.CurrentLocale, &m_textFormat);
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 10.0f * g_uiScale, AppStrings::g.CurrentLocale, &m_textFormatStats);
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 20.0f * g_uiScale, AppStrings::g.CurrentLocale, &m_textFormatOSD);
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 9.0f * g_uiScale, AppStrings::g.CurrentLocale, &m_textFormatBadge);
        if (m_textFormatBadge) {
            m_textFormatBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_textFormatBadge->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    
    size_t count = GetItemCount();
    if (count == 0) return;
    const size_t visCount = GetVisibleItemCount();
    if (visCount == 0) return;
    
    // Save state
    D2D1_MATRIX_3X2_F originalTransform;
    pDC->GetTransform(&originalTransform);
    
    // 3. Layout calculation & Interpolation
    const bool isDetailView = IsDetailViewActive();
    const int detailCols = isDetailView ? GetDetailColumnCount(availWidth, scale) : 1;
    int gridCols = isDetailView ? detailCols : (std::max)(1, m_cols);
    const float detailHGap = 10.0f * scale;
    const float detailVGap = 8.0f * scale;
    
    // Dynamic GAP based on cell size to maintain spatial feel during zoom
    float gridCellW = isDetailView
        ? (availWidth - (detailCols - 1) * detailHGap) / static_cast<float>(detailCols)
        : (availWidth / (gridCols + (gridCols - 1) * gapRatio));
    float gridGap = isDetailView ? detailVGap : (gridCellW * gapRatio);
    
    float filmCellW = GetFilmCellSize() * scale;
    float filmGap = filmCellW * gapRatio;
    
    float currentGap = isDetailView ? gridGap : (filmGap + (gridGap - filmGap) * m_gridProgress);
    float gridCellH = isDetailView ? (std::clamp(m_preferredCellWidth * 0.54f, 62.0f, 118.0f) * scale) : gridCellW;
    m_cellHeight = gridCellH;
    
    EnsureVisibleGridLayout(gridCols);
    int gridRows = m_visibleTotalRows;
    float barPadding = (m_gridProgress > 0.5f) ? BOTTOM_BAR_HEIGHT * scale : 0.0f;
    m_maxScroll = std::max(0.0f, currentPadding * 2 + gridRows * (gridCellH + currentGap) - currentGap + barPadding - size.height);
    
    float filmLeftMargin = FILM_LEFT_MARGIN * scale;
    m_maxScrollLeft = std::max(0.0f, filmLeftMargin * 2.0f + visCount * (filmCellW + currentGap) - currentGap - size.width);
    
    // If newly opened or size changed, ensure selection is visible (centered)
    if (m_needsEnsureVisible && m_selectedIndex >= 0) {
        EnsureVisible(m_selectedIndex, size, false);
        m_needsEnsureVisible = false;
    }
    
    // Keep scroll offsets in bounds
    m_scrollTop = std::clamp(m_scrollTop, 0.0f, m_maxScroll);
    m_scrollLeft = std::clamp(m_scrollLeft, 0.0f, m_maxScrollLeft);
    
    // Virtualization / visible range check (Frustum Culling)
    int startIdx = 0;
    int endIdx = (int)visCount - 1;
    int centerIdx = RealToVisibleIndex((int)m_selectedIndex);
    if (centerIdx < 0) centerIdx = 0;
    
    // Prioritize thumbnail loading around visible center index
    m_pThumbMgr->UpdateOptimizedPriority(startIdx, endIdx, centerIdx);
    
    // Clip drawing area to the visual panel area
    pDC->PushAxisAlignedClip(panelRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    
    // Clip thumbnails to scrollable region (to avoid overlapping Pin button and arrows)
    // Add scaled buffer on left/right to ensure selection DodgerBlue outline is not clipped
    float currentLeftMargin = filmLeftMargin + (currentPadding - filmLeftMargin) * m_gridProgress;
    D2D1_RECT_F thumbsClip = D2D1::RectF(currentLeftMargin - 6.0f * scale, 0.0f, size.width - currentLeftMargin + 6.0f * scale, galleryH);
    pDC->PushAxisAlignedClip(thumbsClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    
    const D2D1_COLOR_F starAccentColor = QuickView::UI::Theme::ClampCustomAccentText(
        tp.isLight ? tp.accentFill : tp.accentText, false);
    const size_t multiSelectedCount = GetMultiSelectedCount();
    const bool hasMultiMode = (multiSelectedCount > 0);
    const uint32_t colMask = g_config.GalleryDetailColumnsMask;

    static constexpr D2D1_COLOR_F kGroupPalette[4] = {
        { 0.25f, 0.65f, 1.00f, 1.0f },
        { 0.18f, 0.80f, 0.56f, 1.0f },
        { 0.96f, 0.66f, 0.22f, 1.0f },
        { 0.72f, 0.48f, 0.98f, 1.0f }
    };

    auto drawThumbImageToRect = [&](const D2D1_RECT_F& targetRect, float cornerR, ImageID imgId, const std::wstring& path, int idx) {
        auto bmp = m_pThumbMgr->GetThumbnail(imgId, path.c_str(), pDC);
        if (bmp && !m_isZooming && !m_gridSliderDragging && m_pThumbMgr->NeedsUpgrade(imgId)) {
            int prio = std::abs(idx - centerIdx);
            m_pThumbMgr->QueueRequest(imgId, path.c_str(), prio);
        }
        if (bmp) {
            ComPtr<ID2D1BitmapBrush> bmpBrush;
            HRESULT hr = pDC->CreateBitmapBrush(bmp.Get(), &bmpBrush);
            if (SUCCEEDED(hr) && bmpBrush) {
                bmpBrush->SetExtendModeX(D2D1_EXTEND_MODE_CLAMP);
                bmpBrush->SetExtendModeY(D2D1_EXTEND_MODE_CLAMP);
                bmpBrush->SetInterpolationMode(D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

                D2D1_SIZE_F bmpSize = bmp->GetSize();
                D2D1_RECT_F src = GetCenterCropRect(bmpSize, targetRect);
                float scaleX = (targetRect.right - targetRect.left) / (src.right - src.left);
                float scaleY = (targetRect.bottom - targetRect.top) / (src.bottom - src.top);
                D2D1_MATRIX_3X2_F trans = D2D1::Matrix3x2F::Scale(scaleX, scaleY) *
                                          D2D1::Matrix3x2F::Translation(targetRect.left - src.left * scaleX, targetRect.top - src.top * scaleY);
                bmpBrush->SetTransform(trans);

                pDC->FillRoundedRectangle(D2D1::RoundedRect(targetRect, cornerR, cornerR), bmpBrush.Get());
                return;
            }
        }
        if (m_brushBg) {
            D2D1_COLOR_F phBase = isLight ? D2D1::ColorF(0.85f, 0.85f, 0.85f, 1.0f) : D2D1::ColorF(0.2f, 0.2f, 0.2f, 1.0f);
            phBase.a *= m_transitionProgress;
            m_brushBg->SetColor(phBase);
            m_brushBg->SetOpacity(1.0f);
            pDC->FillRoundedRectangle(D2D1::RoundedRect(targetRect, cornerR, cornerR), m_brushBg.Get());
        }
        if (!bmp && !m_isZooming) {
            int prio = std::abs(idx - centerIdx);
            m_pThumbMgr->QueueRequest(imgId, path.c_str(), prio);
        }
    };

    auto drawCheckbox = [&](const D2D1_RECT_F& hostRect, bool checked) {
        const float boxSz = 16.0f * scale;
        const float pad = 6.0f * scale;
        D2D1_RECT_F cb = D2D1::RectF(hostRect.left + pad, hostRect.top + pad, hostRect.left + pad + boxSz, hostRect.top + pad + boxSz);
        const float cbR = 4.0f * scale;
        if (checked) {
            m_brushSelection->SetColor(tp.accentFill);
            m_brushSelection->SetOpacity(m_transitionProgress);
            pDC->FillRoundedRectangle(D2D1::RoundedRect(cb, cbR, cbR), m_brushSelection.Get());
            if (m_brushText) {
                D2D1_COLOR_F oldC = m_brushText->GetColor();
                m_brushText->SetColor(D2D1::ColorF(D2D1::ColorF::White));
                m_brushText->SetOpacity(m_transitionProgress);
                D2D1_RECT_F chkR = D2D1::RectF(cb.left + 3.0f * scale, cb.top + 3.0f * scale, cb.right - 3.0f * scale, cb.bottom - 3.0f * scale);
                QuickView::UI::GeekIconRenderer::DrawVectorIcon(pDC, GeekIcons::CheckVector, chkR, m_brushText.Get());
                m_brushText->SetColor(oldC);
                m_brushText->SetOpacity(1.0f);
            }
        } else {
            m_brushBg->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f));
            m_brushBg->SetOpacity(m_transitionProgress);
            pDC->FillRoundedRectangle(D2D1::RoundedRect(cb, cbR, cbR), m_brushBg.Get());
            D2D1_COLOR_F oldC = m_brushText->GetColor();
            m_brushText->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f));
            m_brushText->SetOpacity(m_transitionProgress);
            pDC->DrawRoundedRectangle(D2D1::RoundedRect(cb, cbR, cbR), m_brushText.Get(), 1.2f * scale);
            m_brushText->SetColor(oldC);
            m_brushText->SetOpacity(1.0f);
        }
    };

    auto drawCollapseChip = [&](const D2D1_RECT_F& chipRect, uint32_t gid, bool darkPill, bool singleLine) {
        if (!m_brushText || !m_textFormatBadge || gid == 0) return;
        const bool collapsed = IsGroupCollapsed(gid);
        const uint32_t groupTotal = GetGroupTotalCount(gid);
        const float r = 4.0f * scale;
        const D2D1_COLOR_F gc = kGroupPalette[(gid - 1u) % 4u];
        if (m_brushBg) {
            D2D1_COLOR_F bg = darkPill
                ? (collapsed
                    ? D2D1::ColorF(gc.r, gc.g, gc.b, 0.88f)
                    : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.58f))
                : (isLight
                    ? D2D1::ColorF(0.0f, 0.0f, 0.0f, collapsed ? 0.09f : 0.05f)
                    : D2D1::ColorF(1.0f, 1.0f, 1.0f, collapsed ? 0.11f : 0.06f));
            m_brushBg->SetColor(bg);
            m_brushBg->SetOpacity(m_transitionProgress);
            pDC->FillRoundedRectangle(D2D1::RoundedRect(chipRect, r, r), m_brushBg.Get());
        }
        if (!darkPill && m_brushOverlay) {
            D2D1_COLOR_F bc = gc;
            bc.a = m_transitionProgress * (collapsed ? 0.90f : 0.45f);
            m_brushOverlay->SetColor(bc);
            m_brushOverlay->SetOpacity(1.0f);
            pDC->DrawRoundedRectangle(D2D1::RoundedRect(chipRect, r, r), m_brushOverlay.Get(), collapsed ? 1.25f * scale : 1.0f * scale);
        }
        wchar_t label[48]{};
        if (singleLine) {
            if (collapsed) {
                swprintf_s(label, L"\u25B8 #%u (+%u)", gid, groupTotal > 1 ? (groupTotal - 1) : 0u);
            } else {
                swprintf_s(label, L"\u25BE #%u", gid);
            }
        } else {
            if (collapsed) {
                swprintf_s(label, L"\u25B8\n#%u\n(+%u)", gid, groupTotal > 1 ? (groupTotal - 1) : 0u);
            } else {
                swprintf_s(label, L"\u25BE\n#%u", gid);
            }
        }
        const D2D1_COLOR_F prevTxt = m_brushText->GetColor();
        const DWRITE_WORD_WRAPPING prevWrap = m_textFormatBadge->GetWordWrapping();
        m_textFormatBadge->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        m_brushText->SetColor(darkPill ? D2D1::ColorF(D2D1::ColorF::White) : (collapsed ? starAccentColor : txtClr));
        m_brushText->SetOpacity(m_transitionProgress * (darkPill && collapsed ? 1.0f : 0.95f));
        pDC->PushAxisAlignedClip(chipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        pDC->DrawText(label, static_cast<UINT32>(wcslen(label)), m_textFormatBadge.Get(), chipRect, m_brushText.Get());
        pDC->PopAxisAlignedClip();
        m_textFormatBadge->SetWordWrapping(prevWrap);
        m_brushText->SetColor(prevTxt);
        m_brushText->SetOpacity(1.0f);
    };

    auto buildCustomBadgeLabel = [&](int realIdx, uint32_t itemGroupId) -> std::wstring {
        if (m_customMode && realIdx >= 0 && realIdx < (int)m_customItems.size()) {
            const auto& customBadge = m_customItems[static_cast<size_t>(realIdx)].badgeText;
            if (itemGroupId > 0) {
                const bool isHead = IsGroupHead(realIdx);
                const uint32_t groupTotal = GetGroupTotalCount(itemGroupId);
                if (isHead && groupTotal >= 2) {
                    return customBadge;
                }
                if (!customBadge.empty()) {
                    wchar_t gb[64]{};
                    swprintf_s(gb, L"#%u · %s", itemGroupId, customBadge.c_str());
                    return gb;
                }
                wchar_t gb[32]{};
                swprintf_s(gb, L"#%u", itemGroupId);
                return gb;
            }
            return customBadge;
        }
        return {};
    };

    // Single item draw lambda to keep Z-Order multipass loops clean and hyper-efficient
    auto drawItem = [&](int visIdx) {
        const int i = VisibleToRealIndex(visIdx);
        if (i < 0) return;
        D2D1_RECT_F cellRect = GetItemRect(visIdx, size.width);
        
        // Frustum Culling check
        if (cellRect.right < 0.0f || cellRect.left > size.width || cellRect.bottom < 0.0f || cellRect.top > galleryH) {
            return; // Skip out of bounds thumbnails
        }

        const bool isMultiChecked = IsItemMultiSelected(i);
        const uint32_t itemGroupId = (m_customMode && i >= 0 && i < (int)m_customItems.size()) ? m_customItems[i].groupId : 0u;
        ImageID imgId = GetItemImageID(i);
        const std::wstring& path = GetItemFilePath(i);

        if (isDetailView) {
            const DetailCardLayout dlay = ComputeDetailCardLayout(cellRect, i, scale);
            const D2D1_RECT_F cardRect = dlay.cardRect;
            const float rowR = 7.0f * scale;
            const bool hovered = (i == m_hoverIndex);
            D2D1_COLOR_F cardBg = isLight
                ? D2D1::ColorF(0.0f, 0.0f, 0.0f, isMultiChecked ? 0.10f : (hovered ? 0.07f : 0.035f))
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, isMultiChecked ? 0.13f : (hovered ? 0.09f : 0.045f));
            if (m_brushBg) {
                m_brushBg->SetColor(cardBg);
                m_brushBg->SetOpacity(m_transitionProgress);
                pDC->FillRoundedRectangle(D2D1::RoundedRect(cardRect, rowR, rowR), m_brushBg.Get());
            }

            if (itemGroupId > 0) {
                D2D1_COLOR_F gc = kGroupPalette[(itemGroupId - 1u) % 4u];
                gc.a = m_transitionProgress * 0.90f;
                m_brushOverlay->SetColor(gc);
                m_brushOverlay->SetOpacity(1.0f);
                D2D1_RECT_F gBar = D2D1::RectF(cardRect.left, cardRect.top + 6.0f * scale, cardRect.left + 3.0f * scale, cardRect.bottom - 6.0f * scale);
                pDC->FillRoundedRectangle(D2D1::RoundedRect(gBar, 1.5f * scale, 1.5f * scale), m_brushOverlay.Get());
                if (dlay.hasCollapse && IsGroupCollapsed(itemGroupId)) {
                    D2D1_COLOR_F stackC = gc;
                    stackC.a = m_transitionProgress * 0.55f;
                    m_brushOverlay->SetColor(stackC);
                    D2D1_RECT_F stackBar = D2D1::RectF(cardRect.left + 12.0f * scale, cardRect.bottom - 2.0f * scale, cardRect.right - 12.0f * scale, cardRect.bottom);
                    pDC->FillRoundedRectangle(D2D1::RoundedRect(stackBar, 1.0f * scale, 1.0f * scale), m_brushOverlay.Get());
                }
            }

            if (isMultiChecked || i == m_selectedIndex) {
                m_brushSelection->SetColor(tp.accentFill);
                m_brushSelection->SetOpacity(m_transitionProgress * (isMultiChecked ? 0.95f : 0.65f));
                pDC->DrawRoundedRectangle(D2D1::RoundedRect(cardRect, rowR, rowR), m_brushSelection.Get(), isMultiChecked ? 2.0f * scale : 1.25f * scale);
                m_brushSelection->SetOpacity(1.0f);
            }

            if (dlay.hasCollapse) {
                drawCollapseChip(dlay.collapseRect, itemGroupId, false, false);
            }

            const float rowH = cardRect.bottom - cardRect.top;
            const D2D1_RECT_F thumbRect = dlay.thumbRect;
            const float thumbR = std::round(5.0f * scale);
            drawThumbImageToRect(thumbRect, thumbR, imgId, path, visIdx);

            if (isMultiChecked || hovered || hasMultiMode) {
                D2D1_RECT_F cbZone = D2D1::RectF(
                    dlay.checkboxHitRect.left - 1.0f * scale,
                    cardRect.top + (rowH - 28.0f * scale) * 0.5f,
                    dlay.checkboxHitRect.right + 2.0f * scale,
                    cardRect.top + (rowH + 28.0f * scale) * 0.5f);
                drawCheckbox(cbZone, isMultiChecked);
            }

            // Right-side metadata block
            const float infoLeft = dlay.infoLeft;
            const float infoRight = dlay.infoRight;
            if (infoRight > infoLeft + 20.0f * scale && m_textFormat && m_textFormatStats && m_brushText) {
                const bool wantEntropy = (colMask & (1u << 5)) != 0;
                DetailMetaEntry meta = GetOrQueueDetailMeta(i, path, imgId, wantEntropy);

                const size_t slashPos = path.find_last_of(L"\\/");
                std::wstring_view fileName = (slashPos != std::wstring::npos) ? std::wstring_view(path).substr(slashPos + 1) : std::wstring_view(path);

                std::wstring badgeLabel = m_customMode
                    ? buildCustomBadgeLabel(i, itemGroupId)
                    : ((m_pNav && m_pNav->GetPairedRaw(imgId)) ? FileNavigator::PairedRawLabel(*m_pNav->GetPairedRaw(imgId)) : std::wstring{});

                float badgeSpace = 0.0f;
                if (!badgeLabel.empty() && m_textFormatBadge && m_brushBg) {
                    const float bw = (12.0f + 6.5f * static_cast<float>(badgeLabel.length())) * scale;
                    const float bh = 16.0f * scale;
                    D2D1_RECT_F bRect = D2D1::RectF(infoRight - bw, cardRect.top + 8.0f * scale, infoRight, cardRect.top + 8.0f * scale + bh);
                    m_brushBg->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f));
                    m_brushBg->SetOpacity(m_transitionProgress);
                    pDC->FillRoundedRectangle(D2D1::RoundedRect(bRect, 4.0f * scale, 4.0f * scale), m_brushBg.Get());

                    D2D1_COLOR_F prevTxt = m_brushText->GetColor();
                    m_brushText->SetColor(D2D1::ColorF(D2D1::ColorF::White));
                    m_brushText->SetOpacity(m_transitionProgress * 0.95f);
                    pDC->DrawText(badgeLabel.c_str(), static_cast<UINT32>(badgeLabel.length()), m_textFormatBadge.Get(), bRect, m_brushText.Get());
                    m_brushText->SetColor(prevTxt);
                    m_brushText->SetOpacity(1.0f);
                    badgeSpace = bw + 8.0f * scale;
                }

                const DWRITE_WORD_WRAPPING wrap1 = m_textFormat->GetWordWrapping();
                const DWRITE_WORD_WRAPPING wrap2 = m_textFormatStats->GetWordWrapping();
                m_textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                m_textFormatStats->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                m_textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                m_textFormatStats->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

                D2D1_RECT_F titleClip = D2D1::RectF(infoLeft, cardRect.top + 6.0f * scale, (std::max)(infoLeft + 10.0f * scale, infoRight - badgeSpace), cardRect.top + 25.0f * scale);
                pDC->PushAxisAlignedClip(titleClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                m_brushText->SetColor(txtClr);
                m_brushText->SetOpacity(m_transitionProgress);
                pDC->DrawText(fileName.data(), static_cast<UINT32>(fileName.length()), m_textFormat.Get(), titleClip, m_brushText.Get());
                pDC->PopAxisAlignedClip();

                // Build metrics line according to GalleryDetailColumnsMask
                std::wstring metricsLine;
                auto appendMetric = [&](std::wstring_view seg) {
                    if (seg.empty()) return;
                    if (!metricsLine.empty()) metricsLine.append(L"  |  ");
                    metricsLine.append(seg);
                };
                if ((colMask & (1u << 0)) && meta.dimReady) {
                    wchar_t dimBuf[40]{};
                    swprintf_s(dimBuf, L"%u × %u", meta.width, meta.height);
                    appendMetric(dimBuf);
                }
                if ((colMask & (1u << 1)) && meta.fileSize > 0) {
                    wchar_t szBuf[40]{};
                    if (meta.fileSize >= 1024ULL * 1024ULL) {
                        swprintf_s(szBuf, L"%.2f MB", static_cast<double>(meta.fileSize) / (1024.0 * 1024.0));
                    } else {
                        swprintf_s(szBuf, L"%llu KB", (std::max)(1ULL, meta.fileSize / 1024ULL));
                    }
                    appendMetric(szBuf);
                }
                if ((colMask & (1u << 2)) && !meta.formatText.empty()) {
                    appendMetric(meta.formatText);
                }
                if ((colMask & (1u << 4)) && !meta.modifiedText.empty()) {
                    appendMetric(meta.modifiedText);
                }
                if (colMask & (1u << 5)) {
                    if (meta.entropyReady) {
                        wchar_t entBuf[32]{};
                        swprintf_s(entBuf, L"Ent: %.2f", meta.entropy);
                        appendMetric(entBuf);
                    } else {
                        appendMetric(L"Ent: ...");
                    }
                }

                if (!metricsLine.empty()) {
                    D2D1_RECT_F mClip = D2D1::RectF(infoLeft, cardRect.top + 27.0f * scale, infoRight, cardRect.top + 43.0f * scale);
                    pDC->PushAxisAlignedClip(mClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                    m_brushText->SetOpacity(m_transitionProgress * 0.78f);
                    pDC->DrawText(metricsLine.c_str(), static_cast<UINT32>(metricsLine.length()), m_textFormatStats.Get(), mClip, m_brushText.Get());
                    pDC->PopAxisAlignedClip();
                }

                if ((colMask & (1u << 3)) && rowH >= 60.0f * scale) {
                    std::wstring_view locView = (!m_customMode || m_customItems[i].subtitleText.empty())
                        ? std::wstring_view(meta.dirText)
                        : std::wstring_view(m_customItems[i].subtitleText);
                    if (!locView.empty()) {
                        D2D1_RECT_F locClip = D2D1::RectF(infoLeft, cardRect.top + 43.0f * scale, infoRight, cardRect.bottom - 5.0f * scale);
                        m_brushText->SetColor(txtClr);
                        m_brushText->SetOpacity(m_transitionProgress * 0.58f);
                        if (hovered) {
                            QuickView::UI::GeekWidgets::DrawMarqueeText(
                                pDC, locClip, locView, true, false, m_textFormatStats.Get(), m_brushText.Get(), scale, m_dwriteFactory.Get());
                        } else {
                            const std::wstring tailText = FormatTailEllipsisPath(
                                locView, (std::max)(16.0f * scale, locClip.right - locClip.left), m_textFormatStats.Get(), m_dwriteFactory.Get());
                            pDC->PushAxisAlignedClip(locClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                            pDC->DrawText(tailText.c_str(), static_cast<UINT32>(tailText.length()), m_textFormatStats.Get(), locClip, m_brushText.Get());
                            pDC->PopAxisAlignedClip();
                        }
                    }
                }

                m_brushText->SetOpacity(1.0f);
                m_textFormat->SetWordWrapping(wrap1);
                m_textFormatStats->SetWordWrapping(wrap2);
            }
            return;
        }
        
        // Adaptive non-linear hover/selection expansion:
        // Capping the maximum physical expansion pixels prevents giant thumbnails from ballooning and overlapping neighbors excessively
        float cw = cellRect.right - cellRect.left;
        float ch = cellRect.bottom - cellRect.top;
        float expandW = 0.0f;
        float expandH = 0.0f;
        
        if (i == m_hoverIndex) {
            // Dynamic cap based on gap to prevent overlapping adjacent thumbnails
            float maxExpand = currentGap * 0.45f; 
            expandW = (std::min)(cw * 0.05f, maxExpand);
            expandH = (std::min)(ch * 0.05f, maxExpand);
        } else if (i == m_selectedIndex) {
            float maxExpandSelected = currentGap * 0.15f; 
            expandW = (std::min)(cw * 0.02f, maxExpandSelected);
            expandH = (std::min)(ch * 0.02f, maxExpandSelected);
        }
        
        if (expandW > 0.0f || expandH > 0.0f) {
            cellRect.left -= expandW;
            cellRect.top -= expandH;
            cellRect.right += expandW;
            cellRect.bottom += expandH;
        }
        

        // Pixel-align thumbnail bounding box and compute concentric geometry
        cellRect.left = std::round(cellRect.left);
        cellRect.top = std::round(cellRect.top);
        cellRect.right = std::round(cellRect.right);
        cellRect.bottom = std::round(cellRect.bottom);
        const float thumbCornerRadius = std::round(6.0f * scale);
        
        // Draw thumbnail
        drawThumbImageToRect(cellRect, thumbCornerRadius, imgId, path, visIdx);

        const GridCardLayout glay = ComputeGridCardLayout(cellRect, i, scale);

        // Group indicator stripe for custom grouped views
        if (itemGroupId > 0) {
            D2D1_COLOR_F gc = kGroupPalette[(itemGroupId - 1u) % 4u];
            gc.a = m_transitionProgress * 0.90f;
            m_brushOverlay->SetColor(gc);
            m_brushOverlay->SetOpacity(1.0f);
            D2D1_RECT_F gStrip = D2D1::RectF(cellRect.left + 2.0f * scale, cellRect.bottom - 5.0f * scale, cellRect.right - 2.0f * scale, cellRect.bottom - 2.0f * scale);
            pDC->FillRoundedRectangle(D2D1::RoundedRect(gStrip, 1.5f * scale, 1.5f * scale), m_brushOverlay.Get());
            if (glay.hasCollapse && IsGroupCollapsed(itemGroupId)) {
                D2D1_COLOR_F stackC = gc;
                stackC.a = m_transitionProgress * 0.55f;
                m_brushOverlay->SetColor(stackC);
                D2D1_RECT_F gStack = D2D1::RectF(cellRect.left + 8.0f * scale, cellRect.bottom - 8.5f * scale, cellRect.right - 8.0f * scale, cellRect.bottom - 6.5f * scale);
                pDC->FillRoundedRectangle(D2D1::RoundedRect(gStack, 1.0f * scale, 1.0f * scale), m_brushOverlay.Get());
            }
        }

        // Group head collapse/expand fusion pill (top-left next to checkbox)
        if (m_gridProgress > 0.5f && glay.hasCollapse) {
            drawCollapseChip(glay.collapseVisualRect, itemGroupId, true, true);
        }

        // Multi-select checkbox (top-left, visible when checked, hovered, or in active multi-select)
        if (m_gridProgress > 0.5f && (isMultiChecked || i == m_hoverIndex || hasMultiMode)) {
            drawCheckbox(cellRect, isMultiChecked);
        }

        // Hover preview button (bottom-right) in Grid multi-select mode so single-click opens image cleanly
        if (m_gridProgress > 0.5f && hasMultiMode && i == m_hoverIndex && m_brushBg && m_brushText) {
            const float pr = 5.0f * scale;
            m_brushBg->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.68f));
            m_brushBg->SetOpacity(m_transitionProgress);
            pDC->FillRoundedRectangle(D2D1::RoundedRect(glay.previewBtnRect, pr, pr), m_brushBg.Get());
            const D2D1_COLOR_F oldC = m_brushText->GetColor();
            m_brushText->SetColor(D2D1::ColorF(D2D1::ColorF::White));
            m_brushText->SetOpacity(m_transitionProgress * 0.95f);
            const D2D1_RECT_F iconR = D2D1::RectF(
                glay.previewBtnRect.left + 4.0f * scale,
                glay.previewBtnRect.top + 4.0f * scale,
                glay.previewBtnRect.right - 4.0f * scale,
                glay.previewBtnRect.bottom - 4.0f * scale);
            QuickView::UI::GeekIconRenderer::DrawVectorIcon(pDC, GeekIcons::ZoomInVector, iconR, m_brushText.Get());
            m_brushText->SetColor(oldC);
            m_brushText->SetOpacity(1.0f);
        }

        // Selection border (drawn on top of thumbnail, perfectly concentric with zero gap, sharp 2px/4px)
        if (i == m_selectedIndex || isMultiChecked) {
            const float borderWidth = (scale >= 1.5f) ? 4.0f : 2.0f;
            const float borderOffset = borderWidth * 0.5f;
            const float borderRadius = thumbCornerRadius + borderOffset;
            m_brushSelection->SetColor(tp.accentFill);
            m_brushSelection->SetOpacity(1.0f * m_transitionProgress);
            pDC->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cellRect.left - borderOffset, cellRect.top - borderOffset, cellRect.right + borderOffset, cellRect.bottom + borderOffset), borderRadius, borderRadius),
                m_brushSelection.Get(), borderWidth);
            m_brushSelection->SetOpacity(1.0f);
        }
        // [Ratings] Filled stars in the opposite corner from the RAW badge.
        // The read is queued lazily, riding the same visibility pass as the
        // thumbnails; an unrated photo gets no chip, so a folder nobody has
        // rated stays exactly as quiet as before.
        {
            std::optional<QuickView::Rating::Resolved> rating;
            if (m_isZooming) {
                rating = g_ratingStore.TryGet(imgId);
            } else {
                const FileNavigator::PairedRaw* ratingRaw = (!m_customMode && m_pNav) ? m_pNav->GetPairedRaw(imgId) : nullptr;
                rating = g_ratingStore.TryGetOrQueueRead(
                    imgId, path,
                    ratingRaw ? std::wstring_view(ratingRaw->path) : std::wstring_view{});
            }
            if (rating && rating->stars > 0 && m_brushBg && m_brushText && m_textFormatBadge) {
                static constexpr std::wstring_view SOLID_STARS[] = {
                    L"", L"\u2605", L"\u2605\u2605", L"\u2605\u2605\u2605", L"\u2605\u2605\u2605\u2605", L"\u2605\u2605\u2605\u2605\u2605"
                };
                const int starCount = std::clamp(rating->stars, 1, 5);
                const std::wstring_view stars = SOLID_STARS[starCount];

                const float bw = (8.0f + 7.5f * (float)stars.length()) * g_uiScale;
                const float bh = 15.0f * g_uiScale;
                const float bm = 5.0f * g_uiScale;
                const float br = 3.5f * g_uiScale;
                D2D1_RECT_F badge = D2D1::RectF(cellRect.left + bm, cellRect.bottom - bm - bh,
                                                cellRect.left + bm + bw, cellRect.bottom - bm);
                m_brushBg->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f));
                m_brushBg->SetOpacity(m_transitionProgress);
                pDC->FillRoundedRectangle(D2D1::RoundedRect(badge, br, br), m_brushBg.Get());

                D2D1_COLOR_F prevStarTxt = m_brushText->GetColor();
                m_brushText->SetColor(starAccentColor);
                m_brushText->SetOpacity(m_transitionProgress * 0.95f);
                pDC->DrawText(stars.data(), (UINT32)stars.length(), m_textFormatBadge.Get(), badge, m_brushText.Get());
                m_brushText->SetColor(prevStarTxt);
                m_brushText->SetOpacity(1.0f);
            }
        }

        // [RAW+JPEG Pairing / Custom Item Badge] Theme-independent dark chip so it reads on any photo content.
        if (m_brushBg && m_brushText && m_textFormatBadge) {
            std::wstring badgeText = m_customMode
                ? buildCustomBadgeLabel(i, itemGroupId)
                : ((m_pNav && m_pNav->GetPairedRaw(imgId)) ? FileNavigator::PairedRawLabel(*m_pNav->GetPairedRaw(imgId)) : std::wstring{});
            if (!badgeText.empty()) {
                const float bw = (8.0f + 6.5f * (float)badgeText.length()) * g_uiScale;
                const float bh = 15.0f * g_uiScale;
                const float bm = 5.0f * g_uiScale;
                const float br = 3.5f * g_uiScale;
                D2D1_RECT_F badge = D2D1::RectF(cellRect.right - bm - bw, cellRect.top + bm, cellRect.right - bm, cellRect.top + bm + bh);
                m_brushBg->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f));
                m_brushBg->SetOpacity(m_transitionProgress);
                pDC->FillRoundedRectangle(D2D1::RoundedRect(badge, br, br), m_brushBg.Get());

                D2D1_COLOR_F prevBadgeTxt = m_brushText->GetColor();
                m_brushText->SetColor(D2D1::ColorF(D2D1::ColorF::White));
                m_brushText->SetOpacity(m_transitionProgress * 0.95f);
                pDC->DrawText(badgeText.c_str(), (UINT32)badgeText.length(), m_textFormatBadge.Get(), badge, m_brushText.Get());
                m_brushText->SetColor(prevBadgeTxt);
                m_brushText->SetOpacity(1.0f);
            }
        }
    };
    
    const int selVisIdx = RealToVisibleIndex(m_selectedIndex);
    const int hoverVisIdx = RealToVisibleIndex(m_hoverIndex);

    // Phase 1: Draw all standard (non-selected, non-hovered) thumbnails first
    for (int vis = 0; vis < (int)visCount; ++vis) {
        if (vis != selVisIdx && vis != hoverVisIdx) {
            drawItem(vis);
        }
    }
    
    // Phase 2: Draw the selected item above normal items
    if (selVisIdx >= 0 && selVisIdx < (int)visCount && selVisIdx != hoverVisIdx) {
        drawItem(selVisIdx);
    }
    
    // Phase 3: Draw the hovered (enlarged) item on TOP of everything to guarantee it overlaps adjacent items without cutoff
    if (hoverVisIdx >= 0 && hoverVisIdx < (int)visCount) {
        drawItem(hoverVisIdx);
    }
    
    pDC->PopAxisAlignedClip(); // Pop thumbsClip
    
    // 4. Hover Tooltip Rendering (suppressed in Detail view where metrics render inline)
    if (!isDetailView && hoverVisIdx >= 0 && m_hoverIndex >= 0 && m_hoverIndex < (int)count) {
        D2D1_RECT_F cellRect = GetItemRect(hoverVisIdx, size.width);
        
        if (cellRect.right >= 0.0f && cellRect.left <= size.width && cellRect.bottom >= 0.0f && cellRect.top <= galleryH) {
            ImageID imgId = GetItemImageID(m_hoverIndex);
            ThumbnailManager::ImageInfo info = m_pThumbMgr->GetImageInfo(imgId);
            const std::wstring& path = GetItemFilePath(m_hoverIndex);
            size_t lastSlash = path.find_last_of(L"\\/");
            std::wstring_view filename = (lastSlash != std::wstring::npos) ? std::wstring_view(path).substr(lastSlash + 1) : std::wstring_view(path);
            
            std::wstring filenameStr(filename);
            wchar_t statsBuf[128];
            if (info.isValid) {
                if (info.isFailed) {
                    swprintf_s(statsBuf, L"Failed to load");
                } else {
                    swprintf_s(statsBuf, L"%d x %d  •  %I64u KB", info.origWidth, info.origHeight, info.fileSize / 1024);
                }
            } else {
                swprintf_s(statsBuf, L"Loading...");
            }
            // [RAW+JPEG Pairing] Flag the hidden RAW in the hover stats
            if (!m_customMode && m_pNav) {
                if (const FileNavigator::PairedRaw* pairedRaw = m_pNav->GetPairedRaw(imgId); pairedRaw && !info.isFailed) {
                    wcscat_s(statsBuf, L"  •  ");
                    wcscat_s(statsBuf, FileNavigator::PairedRawLabel(*pairedRaw).c_str());
                }
            }

            // [UX Fix] Auto-fit width based on content (filename and info text) using DWrite text layout measurements
            float wName = 0.0f;
            float wStats = 0.0f;
            if (m_dwriteFactory) {
                ComPtr<IDWriteTextLayout> layoutName, layoutStats;
                if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(filenameStr.c_str(), (UINT32)filenameStr.length(), m_textFormat.Get(), 1000.0f * g_uiScale, 100.0f * g_uiScale, &layoutName))) {
                    DWRITE_TEXT_METRICS m = {};
                    if (SUCCEEDED(layoutName->GetMetrics(&m))) wName = m.width;
                }
                if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(statsBuf, (UINT32)wcslen(statsBuf), m_textFormatStats.Get(), 1000.0f * g_uiScale, 100.0f * g_uiScale, &layoutStats))) {
                    DWRITE_TEXT_METRICS m = {};
                    if (SUCCEEDED(layoutStats->GetMetrics(&m))) wStats = m.width;
                }
            }
            if (wName <= 0.0f) wName = filenameStr.length() * 8.0f * g_uiScale;
            if (wStats <= 0.0f) wStats = wcslen(statsBuf) * 7.0f * g_uiScale;

            float maxTooltipW = 240.0f * g_uiScale;
            float textPadding = 24.0f * g_uiScale; // 12px padding on each side
            float measuredW = (std::max)(wName, wStats) + textPadding;
            float tooltipW = (std::min)(maxTooltipW, measuredW);
            float tooltipH = 54.0f * g_uiScale;

            extern std::unique_ptr<UIRenderer> g_uiRenderer;
            if (g_uiRenderer) {
                filenameStr = g_uiRenderer->MakeMiddleEllipsis(tooltipW - 20.0f * g_uiScale, filenameStr, m_textFormat.Get());
            }

            // Layout calculation based on Grid/Filmstrip mode
            bool isFilmstrip = (m_gridProgress < 0.5f);
            float tooltipX = 0.0f;
            float tooltipY = 0.0f;
            bool placeLeft = false;
            bool placeAbove = false;
            float arrowSizeVal = 5.0f * g_uiScale;

            if (isFilmstrip) {
                // Filmstrip mode: place on the left or right of the thumbnail
                float cellMidX = cellRect.left + (cellRect.right - cellRect.left) * 0.5f;
                placeLeft = (cellMidX > size.width * 0.5f);
                
                if (placeLeft) {
                    tooltipX = cellRect.left - tooltipW - arrowSizeVal - 3.0f * g_uiScale;
                } else {
                    tooltipX = cellRect.right + arrowSizeVal + 3.0f * g_uiScale;
                }
                
                // Center vertically
                tooltipY = cellRect.top + (cellRect.bottom - cellRect.top - tooltipH) * 0.5f;
                
                // Clamp vertically
                float topSafety = 12.0f * g_uiScale;
                float bottomSafety = galleryH - 12.0f * g_uiScale;
                if (tooltipY < topSafety) tooltipY = topSafety;
                if (tooltipY + tooltipH > bottomSafety) tooltipY = bottomSafety - tooltipH;
            } else {
                // Grid mode: place below or above
                tooltipX = cellRect.left + (cellRect.right - cellRect.left - tooltipW) * 0.5f;
                tooltipY = cellRect.bottom + arrowSizeVal + 3.0f * g_uiScale;
                
                if (tooltipY + tooltipH > galleryH - 12.0f * g_uiScale) {
                    tooltipY = cellRect.top - tooltipH - arrowSizeVal - 3.0f * g_uiScale;
                    placeAbove = true;
                    if (tooltipY < 12.0f * g_uiScale) {
                        tooltipY = 12.0f * g_uiScale;
                    }
                }
            }

            // Keep horizontally within bounds
            float rightSafetyMargin = 12.0f * g_uiScale;
            if (tooltipX + tooltipW > size.width - rightSafetyMargin) {
                tooltipX = size.width - rightSafetyMargin - tooltipW;
            }
            if (tooltipX < 8.0f * g_uiScale) {
                tooltipX = 8.0f * g_uiScale;
            }

            D2D1_RECT_F tooltipRect = D2D1::RectF(tooltipX, tooltipY, tooltipX + tooltipW, tooltipY + tooltipH);

            // Compute arrow triangle vertices (Width: 12px, Height: 6px for elegant 2:1 ratio)
            D2D1_POINT_2F tipPoint = {};
            D2D1_POINT_2F base1 = {};
            D2D1_POINT_2F base2 = {};
            float overlap = 1.0f; // 1px overlap to cover the rounded rectangle's border

            if (isFilmstrip) {
                float arrowCenterY = cellRect.top + (cellRect.bottom - cellRect.top) * 0.5f;
                arrowCenterY = std::clamp(arrowCenterY, tooltipY + 10.0f * g_uiScale, tooltipY + tooltipH - 10.0f * g_uiScale);
                
                if (placeLeft) {
                    tipPoint = D2D1::Point2F(cellRect.left - 2.0f * g_uiScale, arrowCenterY);
                    base1 = D2D1::Point2F(tooltipX + tooltipW - overlap, arrowCenterY - 6.0f * g_uiScale);
                    base2 = D2D1::Point2F(tooltipX + tooltipW - overlap, arrowCenterY + 6.0f * g_uiScale);
                } else {
                    tipPoint = D2D1::Point2F(cellRect.right + 2.0f * g_uiScale, arrowCenterY);
                    base1 = D2D1::Point2F(tooltipX + overlap, arrowCenterY - 6.0f * g_uiScale);
                    base2 = D2D1::Point2F(tooltipX + overlap, arrowCenterY + 6.0f * g_uiScale);
                }
            } else {
                float arrowCenterX = cellRect.left + (cellRect.right - cellRect.left) * 0.5f;
                arrowCenterX = std::clamp(arrowCenterX, tooltipX + 10.0f * g_uiScale, tooltipX + tooltipW - 10.0f * g_uiScale);
                
                if (placeAbove) {
                    tipPoint = D2D1::Point2F(arrowCenterX, cellRect.top - 2.0f * g_uiScale);
                    base1 = D2D1::Point2F(arrowCenterX - 6.0f * g_uiScale, tooltipY + tooltipH - overlap);
                    base2 = D2D1::Point2F(arrowCenterX + 6.0f * g_uiScale, tooltipY + tooltipH - overlap);
                } else {
                    tipPoint = D2D1::Point2F(arrowCenterX, cellRect.bottom + 2.0f * g_uiScale);
                    base1 = D2D1::Point2F(arrowCenterX - 6.0f * g_uiScale, tooltipY + overlap);
                    base2 = D2D1::Point2F(arrowCenterX + 6.0f * g_uiScale, tooltipY + overlap);
                }
            }

            // [UX Design] Readability ceiling: we want 100% full opacity at 100% panels concentration,
            // while retaining 60% minimum opacity at 0% panels concentration to protect text contrast.
            float panelsOpacity = g_config.GlassPanelsOpacity / 100.0f;
            float protectedOpacity = 0.60f + panelsOpacity * 0.40f;
            float finalAlpha = protectedOpacity * m_transitionProgress;
            
            D2D1_COLOR_F tipBgClr = isLight 
                ? D2D1::ColorF(0.96f, 0.96f, 0.98f, finalAlpha) 
                : D2D1::ColorF(0.11f, 0.11f, 0.13f, finalAlpha);
                
            m_brushOverlay->SetColor(tipBgClr);
            m_brushOverlay->SetOpacity(1.0f);
            
            // 1. Fill body
            pDC->FillRoundedRectangle(D2D1::RoundedRect(tooltipRect, 6.0f * g_uiScale, 6.0f * g_uiScale), m_brushOverlay.Get());

            // 2. Draw body border
            D2D1_COLOR_F tipBorderClr = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f);
            m_brushBg->SetColor(tipBorderClr);
            m_brushBg->SetOpacity(m_transitionProgress);
            pDC->DrawRoundedRectangle(D2D1::RoundedRect(tooltipRect, 6.0f * g_uiScale, 6.0f * g_uiScale), m_brushBg.Get(), 1.0f);

            // 3. Fill triangle pointer ON TOP of body border to erase the base border line segment
            ComPtr<ID2D1PathGeometry> pathGeometry;
            ComPtr<ID2D1Factory> factory;
            pDC->GetFactory(&factory);
            if (SUCCEEDED(factory->CreatePathGeometry(&pathGeometry))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(pathGeometry->Open(&sink))) {
                    sink->BeginFigure(tipPoint, D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(base1);
                    sink->AddLine(base2);
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    
                    pDC->FillGeometry(pathGeometry.Get(), m_brushOverlay.Get());
                }
            }
            
            // 4. Draw triangle pointer borders (only the two outer diagonal edges)
            pDC->DrawLine(tipPoint, base1, m_brushBg.Get(), 1.0f);
            pDC->DrawLine(tipPoint, base2, m_brushBg.Get(), 1.0f);
            
            // Draw title (filename)
            D2D1_COLOR_F tipTxtClr = isLight ? D2D1::ColorF(0.12f, 0.12f, 0.15f) : D2D1::ColorF(D2D1::ColorF::White);
            D2D1_COLOR_F oldTextClr = m_brushText->GetColor();
            m_brushText->SetColor(tipTxtClr);
            m_brushText->SetOpacity(m_transitionProgress);
            pDC->DrawText(filenameStr.c_str(), (UINT32)filenameStr.length(), m_textFormat.Get(),
                D2D1::RectF(tooltipRect.left + 10.0f * g_uiScale, tooltipRect.top + 8.0f * g_uiScale, tooltipRect.right - 10.0f * g_uiScale, tooltipRect.top + 26.0f * g_uiScale),
                m_brushText.Get());
            
            // Draw subtitle (stats)
            m_brushText->SetOpacity(m_transitionProgress * 0.65f);
            pDC->DrawText(statsBuf, (UINT32)wcslen(statsBuf), m_textFormatStats.Get(),
                D2D1::RectF(tooltipRect.left + 10.0f * g_uiScale, tooltipRect.top + 28.0f * g_uiScale, tooltipRect.right - 10.0f * g_uiScale, tooltipRect.bottom - 6.0f * g_uiScale),
                m_brushText.Get());
                
            m_brushText->SetColor(oldTextClr);
            m_brushText->SetOpacity(1.0f);
        }
    }
    
    // 5. Left/Right Navigation Arrows Rendering (Circle-less Slim Tall Vector Arrows with Accent Color Highlight)
    if (m_gridProgress < 0.2f && g_config.NavIndicator == 0) {
        float strokeW = 1.75f * g_uiScale;
        float filmLeftMargin = FILM_LEFT_MARGIN * scale;
        float filmCellSize = GetFilmCellSize() * scale;
        float filmGap = filmCellSize * 0.10f;
        float filmPadding = filmGap + 3.0f * scale;
        float arrowCy = filmPadding + filmCellSize / 2.0f;
        
        // Slim-tall arrow coordinates (~6px width x ~23px height)
        float dx = 2.5f * g_uiScale;
        float dy = 11.5f * g_uiScale;
        float tipDx = 3.5f * g_uiScale;

        // Left Arrow
        if (m_arrowLeftAlpha > 0.01f) {
            float cx = filmLeftMargin / 2.0f;
            float cy = arrowCy;
            
            m_brushSelection->SetOpacity(m_arrowLeftAlpha * m_transitionProgress);
            pDC->DrawLine(D2D1::Point2F(cx + dx, cy - dy), D2D1::Point2F(cx - tipDx, cy), m_brushSelection.Get(), strokeW);
            pDC->DrawLine(D2D1::Point2F(cx - tipDx, cy), D2D1::Point2F(cx + dx, cy + dy), m_brushSelection.Get(), strokeW);
        }
        
        // Right Arrow
        if (m_arrowRightAlpha > 0.01f) {
            float cx = size.width - filmLeftMargin / 2.0f;
            float cy = arrowCy;
            
            m_brushSelection->SetOpacity(m_arrowRightAlpha * m_transitionProgress);
            pDC->DrawLine(D2D1::Point2F(cx - dx, cy - dy), D2D1::Point2F(cx + tipDx, cy), m_brushSelection.Get(), strokeW);
            pDC->DrawLine(D2D1::Point2F(cx + tipDx, cy), D2D1::Point2F(cx - dx, cy + dy), m_brushSelection.Get(), strokeW);
        }
        
        m_brushSelection->SetOpacity(1.0f); // Reset opacity
    }
    
    // 6a. Pin button (top-left corner of filmstrip) - only visible in filmstrip mode
    if (m_gridProgress < 0.2f) {
        float pinSize = 12.0f * g_uiScale;
        float pinX = 14.0f * g_uiScale;
        float pinY = 14.0f * g_uiScale;
        D2D1_RECT_F pinRect = D2D1::RectF(pinX, pinY, pinX + pinSize, pinY + pinSize);
        
        ID2D1SolidColorBrush* pPinBrush = nullptr;
        if (m_pinHover) {
            m_brushSelection->SetOpacity(m_transitionProgress * (1.0f - m_gridProgress / 0.2f) * 0.95f);
            pPinBrush = m_brushSelection.Get();
        } else if (m_isPinned) {
            // Pinned state should stand out with active accent selection color, just like the toolbar
            m_brushSelection->SetOpacity(m_transitionProgress * (1.0f - m_gridProgress / 0.2f) * 1.0f);
            pPinBrush = m_brushSelection.Get();
        } else {
            // Unpinned and not hovered: make it clear and visible but not overwhelming (increased contrast to 0.85)
            D2D1_COLOR_F pinClr = isLight ? D2D1::ColorF(0.12f, 0.12f, 0.15f, 0.85f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f);
            m_brushBg->SetColor(pinClr);
            m_brushBg->SetOpacity(m_transitionProgress * (1.0f - m_gridProgress / 0.2f));
            pPinBrush = m_brushBg.Get();
        }
        if (pPinBrush) {
            const auto& icon = m_isPinned ? GeekIcons::UnpinVector : GeekIcons::PinVector;
            QuickView::UI::GeekIconRenderer::DrawVectorIcon(pDC, icon, pinRect, pPinBrush);
        }
        m_brushSelection->SetOpacity(1.0f); // Reset opacity
    }
    
    // 7. FullGrid bottom toolbar (thumbnail size slider + close button)
    if (m_gridProgress > 0.5f) {
        float barH = BOTTOM_BAR_HEIGHT * scale;
        float barY = galleryH - barH;
        float barAlpha = (m_gridProgress - 0.5f) * 2.0f; // Fade in as grid expands (0.5→1.0 → 0→1)
        D2D1_RECT_F barRect = D2D1::RectF(0.0f, barY, size.width, galleryH);
        
        // Bar background
        D2D1_COLOR_F barBgClr = isLight
            ? D2D1::ColorF(0.96f, 0.96f, 0.98f, 0.88f)
            : D2D1::ColorF(0.06f, 0.06f, 0.08f, 0.88f);
        m_brushBg->SetColor(barBgClr);
        m_brushBg->SetOpacity(barAlpha * m_transitionProgress);
        pDC->FillRectangle(barRect, m_brushBg.Get());
        
        // Top separator line
        D2D1_COLOR_F sepClr = isLight
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f);
        m_brushOverlay->SetColor(sepClr);
        m_brushOverlay->SetOpacity(barAlpha * m_transitionProgress);
        pDC->DrawLine(D2D1::Point2F(0.0f, barY), D2D1::Point2F(size.width, barY), m_brushOverlay.Get(), 1.0f);
        
        float barCenterY = barY + barH / 2.0f;
        float opacityFinal = barAlpha * m_transitionProgress;
        
        // --- Slider ---
        float sliderW = 120.0f * scale;
        float sliderCx = size.width / 2.0f;
        float sliderLeft = sliderCx - sliderW / 2.0f;
        float sliderRight = sliderCx + sliderW / 2.0f;
        float trackH = 2.0f * scale;
        
        // Thumb position: map m_preferredCellWidth strictly to [80px, 300px] using discrete snapping
        bool isAutoMode = (g_config.GalleryThumbnailSize == 0);
        
        // Recalculate columns dynamic limits in Render Bottom Bar
        int minCols = std::clamp((int)(availWidth / (300.0f * scale + 1e-5f)), 2, 12);
        int maxCols = std::clamp((int)(availWidth / (80.0f * scale + 1e-5f)), minCols, 32);
        
        float normalized = 0.5f;
        if (maxCols > minCols) {
            normalized = std::clamp((float)(maxCols - m_cols) / (float)(maxCols - minCols), 0.0f, 1.0f);
        }
        
        float thumbX = sliderLeft + normalized * sliderW;
        float thumbR = (m_gridSliderHover || m_gridSliderDragging) ? 6.5f * scale : 5.5f * scale;
        
        // Draw track background
        D2D1_COLOR_F trackBgClr = isLight
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f);
        m_brushOverlay->SetColor(trackBgClr);
        m_brushOverlay->SetOpacity(opacityFinal);
        D2D1_RECT_F trackRect = D2D1::RectF(sliderLeft, barCenterY - trackH / 2.0f, sliderRight, barCenterY + trackH / 2.0f);
        pDC->FillRoundedRectangle(D2D1::RoundedRect(trackRect, trackH / 2.0f, trackH / 2.0f), m_brushOverlay.Get());
        
        // Draw filled portion (accent tint) - only in manual mode
        if (!isAutoMode && normalized > 0.001f) {
            D2D1_RECT_F filledRect = D2D1::RectF(sliderLeft, barCenterY - trackH / 2.0f, thumbX, barCenterY + trackH / 2.0f);
            m_brushSelection->SetOpacity(opacityFinal * 0.5f);
            pDC->FillRoundedRectangle(D2D1::RoundedRect(filledRect, trackH / 2.0f, trackH / 2.0f), m_brushSelection.Get());
        }
        
        // Draw thumb circle (gray in auto mode, accent high-light in manual mode)
        D2D1_COLOR_F thumbClr = isAutoMode ? txtClr : accClr;
        float thumbOpacity = isAutoMode ? 0.35f : 1.0f;
        m_brushText->SetColor(thumbClr);
        m_brushText->SetOpacity(opacityFinal * thumbOpacity);
        pDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, barCenterY), thumbR, thumbR), m_brushText.Get());
        
        // "auto" label button at left end of slider (accent in auto mode, gray and interactive in manual mode)
        if (m_textFormatStats) {
            float labelOpacity = isAutoMode ? 1.0f : (m_gridAutoHover ? 0.75f : 0.45f); // Interactive hover state feedback
            D2D1_COLOR_F labelClr = isAutoMode ? accClr : txtClr;
            m_brushText->SetColor(labelClr);
            m_brushText->SetOpacity(opacityFinal * labelOpacity);
            
            // Set trailing alignment for perfect right-alignment matching the slider gap
            m_textFormatStats->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            
            D2D1_RECT_F labelRect = D2D1::RectF(sliderLeft - 100.0f * scale, barCenterY - 8.0f * scale, sliderLeft - 8.0f * scale, barCenterY + 8.0f * scale);
            pDC->DrawText(L"auto", 4, m_textFormatStats.Get(), labelRect, m_brushText.Get(),
                D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
                
            // Restore default leading alignment
            m_textFormatStats->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        
        // "+" label at right end of slider
        if (m_textFormatStats) {
            m_brushText->SetColor(txtClr);
            m_brushText->SetOpacity(opacityFinal * 0.45f);
            
            // Make sure leading alignment is active for the "+" label
            m_textFormatStats->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            
            D2D1_RECT_F plusRect = D2D1::RectF(sliderRight + 8.0f * scale, barCenterY - 8.0f * scale, sliderRight + 108.0f * scale, barCenterY + 8.0f * scale);
            pDC->DrawText(L"+", 1, m_textFormatStats.Get(), plusRect, m_brushText.Get(),
                D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
        }
        
        // --- Left: Minimalist Grid / Detail View Toggle Icons (no text buttons) ---
        {
            const float iconSz = 16.0f * scale;
            const float iconY = barCenterY - iconSz * 0.5f;
            const float gridBtnX = 18.0f * scale;
            const float detailBtnX = gridBtnX + iconSz + 14.0f * scale;
            D2D1_RECT_F gridBtnRect = D2D1::RectF(gridBtnX, iconY, gridBtnX + iconSz, iconY + iconSz);
            D2D1_RECT_F detailBtnRect = D2D1::RectF(detailBtnX, iconY, detailBtnX + iconSz, iconY + iconSz);

            auto drawViewBtn = [&](const D2D1_RECT_F& r, const GeekIcons::VectorIcon& icon, bool active, bool hovered) {
                if (active) {
                    m_brushSelection->SetColor(accClr);
                    m_brushSelection->SetOpacity(opacityFinal);
                    QuickView::UI::GeekIconRenderer::DrawVectorIcon(pDC, icon, r, m_brushSelection.Get());
                } else {
                    m_brushText->SetColor(txtClr);
                    m_brushText->SetOpacity(opacityFinal * (hovered ? 0.90f : 0.45f));
                    QuickView::UI::GeekIconRenderer::DrawVectorIcon(pDC, icon, r, m_brushText.Get());
                }
            };
            drawViewBtn(gridBtnRect, GeekIcons::GalleryVector, g_config.GalleryViewStyle == 0, m_gridViewBtnHover);
            drawViewBtn(detailBtnRect, GeekIcons::GalleryDetailVector, g_config.GalleryViewStyle == 1, m_detailViewBtnHover);
        }

        // --- Close button ---
        float closeSize = 14.0f * scale;
        float closeX = size.width - 20.0f * scale - closeSize;
        float closeY = barCenterY - closeSize / 2.0f;
        D2D1_RECT_F closeRect = D2D1::RectF(closeX, closeY, closeX + closeSize, closeY + closeSize);

        // --- Bottom-right selected count text (no action buttons) ---
        if (multiSelectedCount > 0 && m_textFormatStats) {
            const bool isZh = (AppStrings::g.CurrentLocale && wcsncmp(AppStrings::g.CurrentLocale, L"zh", 2) == 0);
            wchar_t selBuf[64]{};
            swprintf_s(selBuf, isZh ? L"已选 %zu 张" : L"%zu selected", multiSelectedCount);
            m_brushText->SetColor(accClr);
            m_brushText->SetOpacity(opacityFinal * 0.95f);
            m_textFormatStats->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            m_textFormatStats->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            D2D1_RECT_F selRect = D2D1::RectF(sliderRight + 24.0f * scale, barY, closeX - 16.0f * scale, barY + barH);
            if (selRect.right > selRect.left + 20.0f * scale) {
                pDC->DrawText(selBuf, static_cast<UINT32>(wcslen(selBuf)), m_textFormatStats.Get(), selRect, m_brushText.Get(),
                    D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
            }
            m_textFormatStats->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        
        if (m_gridCloseHover) {
            m_brushSelection->SetOpacity(opacityFinal);
            QuickView::UI::GeekIconRenderer::DrawVectorIcon(pDC, GeekIcons::CloseVector, closeRect, m_brushSelection.Get());
        } else {
            D2D1_COLOR_F closeClr = isLight ? D2D1::ColorF(0.12f, 0.12f, 0.15f, 0.65f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.65f);
            m_brushText->SetColor(closeClr);
            m_brushText->SetOpacity(opacityFinal);
            QuickView::UI::GeekIconRenderer::DrawVectorIcon(pDC, GeekIcons::CloseVector, closeRect, m_brushText.Get());
        }
        
        // Reset brush states
        m_brushText->SetColor(txtClr);
        m_brushText->SetOpacity(1.0f);
        m_brushSelection->SetOpacity(1.0f);
    }
    
    pDC->PopAxisAlignedClip(); // Pop panelRect
    
    // 6b. Bottom drag indicator / visual cue (handle strip)
    // Draw OUTSIDE clip area so it renders below the filmstrip edge
    {
        float handleW = 32.0f * g_uiScale;
        float handleH = 1.5f * g_uiScale;
        float cx = size.width / 2.0f;
        float cy = galleryH + 5.0f * g_uiScale; // Below filmstrip edge
        
        // Reusing m_brushOverlay for shadow brush
        m_brushOverlay->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
        m_brushOverlay->SetOpacity(m_transitionProgress * 0.35f);
        
        ID2D1SolidColorBrush* pHandleBrush = nullptr;
        if (m_bottomHintHover) {
            m_brushSelection->SetOpacity(m_transitionProgress);
            pHandleBrush = m_brushSelection.Get();
        } else {
            D2D1_COLOR_F handleClr = isLight ? D2D1::ColorF(0.12f, 0.12f, 0.15f) : D2D1::ColorF(0.90f, 0.90f, 0.92f);
            m_brushBg->SetColor(handleClr);
            m_brushBg->SetOpacity(m_transitionProgress);
            pHandleBrush = m_brushBg.Get();
        }
        
        if (pHandleBrush && m_brushOverlay) {
            // 1. Draw 1px Bottom Drop Shadow (Single-Edge displacement)
            if (m_gridProgress < 0.2f) {
                // [UX Design] Light theme uses white bottom-glow to contrast on dark backgrounds.
                // Dark theme uses black shadow to contrast on light backgrounds.
                // [UX Polish] Boost shadow opacities to ensure legibility on noisy background details.
                D2D1_COLOR_F strokeClr = isLight ? D2D1::ColorF(1.0f, 1.0f, 1.0f) : D2D1::ColorF(0.0f, 0.0f, 0.0f);
                float shadowOpacityMultiplier = isLight ? 0.75f : 0.60f;
                m_brushOverlay->SetColor(strokeClr);
                m_brushOverlay->SetOpacity(m_transitionProgress * shadowOpacityMultiplier);

                // Handle Shadow (shifted down by 1px)
                D2D1_RECT_F handleShadowRect = D2D1::RectF(
                    cx - handleW / 2.0f, cy - handleH / 2.0f + 1.0f * g_uiScale,
                    cx + handleW / 2.0f, cy + handleH / 2.0f + 1.0f * g_uiScale);
                pDC->FillRoundedRectangle(D2D1::RoundedRect(handleShadowRect, handleH / 2.0f, handleH / 2.0f), m_brushOverlay.Get());
                
                // Chevron Shadow (shifted down by 1px)
                float chevronSize = 4.5f * g_uiScale;
                float chevronY = cy + 4.0f * g_uiScale;
                float shadowY = chevronY + 1.0f * g_uiScale;
                pDC->DrawLine(D2D1::Point2F(cx - chevronSize, shadowY - chevronSize / 2.0f), D2D1::Point2F(cx, shadowY + chevronSize / 2.0f), m_brushOverlay.Get(), 1.2f * g_uiScale);
                pDC->DrawLine(D2D1::Point2F(cx, shadowY + chevronSize / 2.0f), D2D1::Point2F(cx + chevronSize, shadowY - chevronSize / 2.0f), m_brushOverlay.Get(), 1.2f * g_uiScale);
            }
            
            // 2. Draw Foreground (White/Light/Hover Solid)
            if (m_gridProgress < 0.2f) {
                D2D1_RECT_F handleRect = D2D1::RectF(cx - handleW / 2.0f, cy - handleH / 2.0f, cx + handleW / 2.0f, cy + handleH / 2.0f);
                pDC->FillRoundedRectangle(D2D1::RoundedRect(handleRect, handleH / 2.0f, handleH / 2.0f), pHandleBrush);
                
                // Chevron Foreground
                float chevronSize = 4.5f * g_uiScale;
                float chevronY = cy + 4.0f * g_uiScale;
                pDC->DrawLine(D2D1::Point2F(cx - chevronSize, chevronY - chevronSize / 2.0f), D2D1::Point2F(cx, chevronY + chevronSize / 2.0f), pHandleBrush, 1.2f * g_uiScale);
                pDC->DrawLine(D2D1::Point2F(cx, chevronY + chevronSize / 2.0f), D2D1::Point2F(cx + chevronSize, chevronY - chevronSize / 2.0f), pHandleBrush, 1.2f * g_uiScale);
            }
        }
        
        m_brushSelection->SetOpacity(1.0f); // Reset opacity
    }
    
    pDC->SetTransform(originalTransform);
}

bool GalleryOverlay::OnKeyDown(UINT key) {
    if (m_mode == GalleryMode::Hidden) return false;
    
    switch (key) {
        case VK_ESCAPE:
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 ||
                (GetKeyState(VK_SHIFT) & 0x8000) != 0 ||
                (GetKeyState(VK_MENU) & 0x8000) != 0) {
                return false;
            }
            if (m_mode == GalleryMode::FullGrid && m_isPinned && !m_customMode) {
                SetMode(GalleryMode::Filmstrip);
                return true;
            }
            if (m_mode == GalleryMode::Filmstrip && m_isPinned) {
                return false;
            }
            Close();
            return true;
            
        case VK_RETURN:
            if (m_selectedIndex >= 0) {
                CommitSelectionState();
            }
            return true;
            
        case VK_LEFT: {
            if (m_isPinned && m_mode == GalleryMode::Filmstrip) return false;
            const int visCount = static_cast<int>(GetVisibleItemCount());
            if (visCount <= 0) return true;
            int curVis = RealToVisibleIndex(m_selectedIndex);
            if (curVis < 0) curVis = 0;
            const int nextVis = (std::max)(0, curVis - 1);
            m_selectedIndex = VisibleToRealIndex(nextVis);
            EnsureVisible(m_selectedIndex, m_lastSize, true);
            break;
        }
        case VK_RIGHT: {
            if (m_isPinned && m_mode == GalleryMode::Filmstrip) return false;
            const int visCount = static_cast<int>(GetVisibleItemCount());
            if (visCount <= 0) return true;
            int curVis = RealToVisibleIndex(m_selectedIndex);
            if (curVis < 0) curVis = 0;
            const int nextVis = (std::min)(visCount - 1, curVis + 1);
            m_selectedIndex = VisibleToRealIndex(nextVis);
            EnsureVisible(m_selectedIndex, m_lastSize, true);
            break;
        }
        case VK_UP:
        case VK_DOWN: {
            if (m_mode != GalleryMode::FullGrid) return false;
            const int visCount = static_cast<int>(GetVisibleItemCount());
            if (visCount <= 0) return true;
            int curVis = RealToVisibleIndex(m_selectedIndex);
            if (curVis < 0) curVis = 0;

            const float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
            const float availWidth = (std::max)(1.0f, m_lastSize.width - PADDING * scale * 2.0f);
            const int cols = IsDetailViewActive()
                ? GetDetailColumnCount(availWidth, scale)
                : (std::max)(1, m_cols);
            EnsureVisibleGridLayout(cols);

            const int dir = (key == VK_UP) ? -1 : 1;
            int nextVis = curVis;
            if (curVis < static_cast<int>(m_visibleGridPos.size())) {
                const int curCol = m_visibleGridPos[static_cast<size_t>(curVis)].col;
                const int targetRow = m_visibleGridPos[static_cast<size_t>(curVis)].row + dir;
                if (targetRow >= 0 && targetRow < m_visibleTotalRows) {
                    int bestDist = 0x7fffffff;
                    for (int v = 0; v < visCount && v < static_cast<int>(m_visibleGridPos.size()); ++v) {
                        if (m_visibleGridPos[static_cast<size_t>(v)].row == targetRow) {
                            const int dist = std::abs(m_visibleGridPos[static_cast<size_t>(v)].col - curCol);
                            if (dist < bestDist) {
                                bestDist = dist;
                                nextVis = v;
                            }
                        }
                    }
                }
            } else {
                nextVis = std::clamp(curVis + dir * cols, 0, visCount - 1);
            }
            m_selectedIndex = VisibleToRealIndex(nextVis);
            EnsureVisible(m_selectedIndex, m_lastSize, true);
            break;
        }

        default:
            return false;
    }
    
    RequestRepaint(QuickView::PaintLayer::Gallery);
    return true;
}

bool GalleryOverlay::OnMouseWheel(int delta) {
    if (!IsVisible()) return false;
    
    bool isCtrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    
    if (isCtrl && m_gridProgress > 0.5f) {
        // Ctrl+Wheel: zoom preferred cell size
        float step = 15.0f; // 15 logical pixels per wheel notch
        m_preferredCellWidth = std::clamp(m_preferredCellWidth + (delta > 0 ? step : -step), 80.0f, 300.0f);
        
        // Cancel Auto mode on scroll zoom and persist immediately
        g_config.GalleryThumbnailSize = std::clamp((int)m_preferredCellWidth, 80, 300);
        SaveConfig();
        
        m_isZooming = true;
        m_zoomDebounceTimer = 0.15f; // 150ms debounce
        return true;
    }
    
    // Horizontal scroll in filmstrip / vertical scroll in grid
    const float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    const float notches = static_cast<float>(delta) / 120.0f;
    if (m_gridProgress < 0.5f) {
        // Scroll at least ~1.25 thumbnail cells (cell width + 10% gap) per wheel notch
        const float cellStep = GetFilmCellSize() * scale * 1.10f * 1.25f;
        m_scrollLeft -= notches * cellStep;
        m_scrollLeft = std::clamp(m_scrollLeft, 0.0f, m_maxScrollLeft);
        m_targetScrollLeft = m_scrollLeft; // Sync target to prevent smooth-scroll snap-back
        m_velocityX = 0.0f;               // Kill any residual inertia
        m_lastUserScrollTime = GetTickCount(); // Suppress auto-centering while user browses
        m_recenterPending = true;
    } else {
        const float rowStep = (m_cellHeight > 0.0f) ? (m_cellHeight * 1.10f) : (160.0f * scale);
        m_scrollTop -= notches * rowStep;
        m_scrollTop = std::clamp(m_scrollTop, 0.0f, m_maxScroll);
    }
    return true;
}

bool GalleryOverlay::OnLButtonDown(int x, int y) {
    if (!IsVisible()) return false;
    
    float fx = (float)x;
    float fy = (float)y;
    float galleryH = GetVisualHeight(m_lastSize.height);
    
    // Outside gallery area — ignore (including bottom handle zone)
    if (fy > galleryH + 16.0f * g_uiScale) return false;
    
    // Check Pin button click (top-left corner) - only in filmstrip mode
    if (m_gridProgress < 0.2f) {
        float pinSize = 16.0f * g_uiScale;
        float pinX = 16.0f * g_uiScale;
        float pinY = 16.0f * g_uiScale;
        if (fx >= pinX && fx <= pinX + pinSize && fy >= pinY && fy <= pinY + pinSize) {
            TogglePin();
            RequestRepaint(QuickView::PaintLayer::Gallery);
            return true;
        }
    }
    
    // Check filmstrip left/right arrows
    if (m_gridProgress < 0.2f) {
        float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
        float filmLeftMargin = FILM_LEFT_MARGIN * scale;
        float galleryH = GetVisualHeight(m_lastSize.height);
        bool isLeftPinZone = (fx >= 6.0f * scale && fx <= 30.0f * scale && fy >= 6.0f * scale && fy <= 30.0f * scale);
        bool inYRange = (fy >= 2.0f * scale && fy <= galleryH - 2.0f * scale);
        
        if (inYRange && (fx >= 2.0f * scale && fx <= filmLeftMargin - 2.0f * scale) && !isLeftPinZone) {
            if (m_targetScrollLeft < 0.0f) m_targetScrollLeft = m_scrollLeft;
            m_targetScrollLeft = std::max(0.0f, m_targetScrollLeft - 300.0f);
            RequestRepaint(QuickView::PaintLayer::Gallery);
            return true;
        }
        if (inYRange && (fx >= m_lastSize.width - filmLeftMargin + 2.0f * scale && fx <= m_lastSize.width - 2.0f * scale)) {
            if (m_targetScrollLeft < 0.0f) m_targetScrollLeft = m_scrollLeft;
            m_targetScrollLeft = std::min(m_maxScrollLeft, m_targetScrollLeft + 300.0f);
            RequestRepaint(QuickView::PaintLayer::Gallery);
            return true;
        }
    }
    
    // Check bottom handle click → expand to FullGrid
    {
        float handleCx = m_lastSize.width / 2.0f;
        float handleCy = galleryH + 5.0f * g_uiScale; // Outside clip edge (matches cy = galleryH + 5.0f * g_uiScale)
        float hitW = 40.0f * g_uiScale;
        float hitH = 12.0f * g_uiScale;
        if (fabsf(fx - handleCx) < hitW && fabsf(fy - handleCy) < hitH && m_gridProgress < 0.2f) {
            SetMode(GalleryMode::FullGrid);
            return true;
        }
    }
    
    // FullGrid bottom bar interaction (close + slider)
    if (m_gridProgress > 0.5f) {
        float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
        float barH = BOTTOM_BAR_HEIGHT * scale;
        float barY = galleryH - barH;
        
        if (fy >= barY) {
            // Left: Grid / Detail View Toggle Buttons
            {
                const float iconSz = 16.0f * scale;
                const float gridBtnCx = 18.0f * scale + iconSz * 0.5f;
                const float detailBtnCx = 18.0f * scale + iconSz + 14.0f * scale + iconSz * 0.5f;
                const float btnCy = barY + barH * 0.5f;
                const float hitR = 14.0f * scale;
                if (fabsf(fx - gridBtnCx) <= hitR && fabsf(fy - btnCy) <= hitR) {
                    if (g_config.GalleryViewStyle != 0) {
                        g_config.GalleryViewStyle = 0;
                        m_needsEnsureVisible = true;
                        SaveConfig();
                        RequestRepaint(QuickView::PaintLayer::Gallery);
                    }
                    return true;
                }
                if (fabsf(fx - detailBtnCx) <= hitR && fabsf(fy - btnCy) <= hitR) {
                    if (g_config.GalleryViewStyle != 1) {
                        g_config.GalleryViewStyle = 1;
                        m_needsEnsureVisible = true;
                        SaveConfig();
                        RequestRepaint(QuickView::PaintLayer::Gallery);
                    }
                    return true;
                }
            }

            // Close button
            float closeSize = 14.0f * scale;
            float closeX = m_lastSize.width - 20.0f * scale - closeSize;
            float closeCY = barY + barH / 2.0f;
            float closeHitR = 16.0f * scale;
            if (fabsf(fx - (closeX + closeSize / 2.0f)) < closeHitR && fabsf(fy - closeCY) < closeHitR) {
                Close();
                return true;
            }
            
            // Slider: click-to-jump or drag start
            float sliderW = 120.0f * scale;
            float sliderCx = m_lastSize.width / 2.0f;
            float sliderLeft = sliderCx - sliderW / 2.0f;
            float sliderRight = sliderCx + sliderW / 2.0f;
            float sliderHitH = 14.0f * scale; // Generous vertical hit area
            float barCenterY = barY + barH / 2.0f;
            
            // 1. Check auto button hit (independent of slider bounds check)
            float autoLeft = sliderLeft - 42.0f * scale;
            float autoRight = sliderLeft - 8.0f * scale;
            if (fx >= autoLeft && fx <= autoRight && fabsf(fy - barCenterY) < 10.0f * scale) {
                bool isAuto = (g_config.GalleryThumbnailSize == 0);
                if (isAuto) {
                    // Switch to manual mode
                    g_config.GalleryThumbnailSize = std::clamp((int)m_preferredCellWidth, 80, 300);
                } else {
                    // Switch to auto mode
                    g_config.GalleryThumbnailSize = 0;
                    m_preferredCellWidth = 140.0f;
                    m_appliedThumbTier = 320;
                    if (m_pThumbMgr) m_pThumbMgr->SetTargetSize(320);
                }
                SaveConfig();
                RequestRepaint(QuickView::PaintLayer::Gallery);
                return true;
            }
            
            // 2. Check slider hit (discrete snap mapping 80px ~ 300px)
            if (fx >= sliderLeft - 8.0f * scale && fx <= sliderRight + 8.0f * scale &&
                fabsf(fy - barCenterY) < sliderHitH) {
                m_gridSliderDragging = true;
                
                float currentPadding = PADDING * scale;
                float availWidth = m_lastSize.width - currentPadding * 2;
                int minCols = std::clamp((int)(availWidth / (300.0f * scale + 1e-5f)), 2, 12);
                int maxCols = std::clamp((int)(availWidth / (80.0f * scale + 1e-5f)), minCols, 32);
                
                float t = std::clamp((fx - sliderLeft) / sliderW, 0.0f, 1.0f);
                int cols = maxCols;
                if (maxCols > minCols) {
                    cols = maxCols - (int)std::round(t * (maxCols - minCols));
                }
                m_preferredCellWidth = (availWidth / (cols * 1.10f - 0.10f)) / scale;
                
                // Clicking the slider cancels Auto mode
                g_config.GalleryThumbnailSize = std::clamp((int)m_preferredCellWidth, 80, 300);
                
                m_isZooming = true;
                m_zoomDebounceTimer = 0.15f;
                RequestRepaint(QuickView::PaintLayer::Gallery);
                return true;
            }
            
            return false; // Empty bottom bar space can pass through to WindowDrag
        }
    }
    
    // Clicking blank background in FullGrid / Detail passes through to WindowDrag
    if (m_gridProgress > 0.5f && HitTest(fx, fy) < 0) {
        return false;
    }

    // Begin drag (axis undecided until slop threshold)
    m_isLButtonDown = true;
    m_dragMode = DragMode::None;
    m_dragStartX = fx;
    m_dragStartY = fy;
    m_dragStartScrollLeft = m_scrollLeft;
    m_dragStartScrollTop = m_scrollTop;
    m_dragYOffset = 0.0f;
    m_velocityX = 0.0f;
    m_lastMousePos = { x, y };
    m_lastMouseMoveTime = GetTickCount();
    
    return true;
}

bool GalleryOverlay::OnMouseMove(int x, int y) {
    if (!IsVisible()) return false;
    
    float fx = (float)x;
    float fy = (float)y;
    bool changed = false;
    
    // Update arrow hover states (filmstrip mode)
    if (m_gridProgress < 0.2f) {
        float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
        float filmLeftMargin = FILM_LEFT_MARGIN * scale;
        float galleryH = GetVisualHeight(m_lastSize.height);
        bool isLeftPinZone = (fx >= 6.0f * scale && fx <= 30.0f * scale && fy >= 6.0f * scale && fy <= 30.0f * scale);
        bool inYRange = (fy >= 2.0f * scale && fy <= galleryH - 2.0f * scale);
        bool leftHover = inYRange && (fx >= 2.0f * scale && fx <= filmLeftMargin - 2.0f * scale) && !isLeftPinZone;
        bool rightHover = inYRange && (fx >= m_lastSize.width - filmLeftMargin + 2.0f * scale && fx <= m_lastSize.width - 2.0f * scale);
        if (leftHover != m_arrowLeftHover || rightHover != m_arrowRightHover) {
            m_arrowLeftHover = leftHover;
            m_arrowRightHover = rightHover;
            changed = true;
        }
    }
    
    // Pin button hover - only in filmstrip mode
    {
        float pinSize = 12.0f * g_uiScale;
        float pinX = 14.0f * g_uiScale;
        float pinY = 14.0f * g_uiScale;
        bool pinHover = (m_gridProgress < 0.2f) && (fx >= pinX && fx <= pinX + pinSize && fy >= pinY && fy <= pinY + pinSize);
        if (pinHover != m_pinHover) {
            m_pinHover = pinHover;
            changed = true;
        }
    }
    
    // Bottom hint hover (outside clip edge)
    {
        float galleryH = GetVisualHeight(m_lastSize.height);
        float handleCx = m_lastSize.width / 2.0f;
        float handleCy = galleryH + 5.0f * g_uiScale; // Match new position
        float hitW = 40.0f * g_uiScale;
        float hitH = 12.0f * g_uiScale;
        bool hintHover = (fabsf(fx - handleCx) < hitW && fabsf(fy - handleCy) < hitH);
        if (hintHover != m_bottomHintHover) {
            m_bottomHintHover = hintHover;
            changed = true;
        }
    }
    
    // FullGrid bottom bar hover + slider drag
    if (m_gridProgress > 0.5f) {
        float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
        float galleryH = GetVisualHeight(m_lastSize.height);
        float barH = BOTTOM_BAR_HEIGHT * scale;
        float barY = galleryH - barH;
        float barCenterY = barY + barH / 2.0f;
        
        // Left view toggle icons hover
        {
            const float iconSz = 16.0f * scale;
            const float gridBtnCx = 18.0f * scale + iconSz * 0.5f;
            const float detailBtnCx = 18.0f * scale + iconSz + 14.0f * scale + iconSz * 0.5f;
            const float hitR = 14.0f * scale;
            const bool gridBtnHover = (fy >= barY && fabsf(fx - gridBtnCx) <= hitR && fabsf(fy - barCenterY) <= hitR);
            const bool detailBtnHover = (fy >= barY && fabsf(fx - detailBtnCx) <= hitR && fabsf(fy - barCenterY) <= hitR);
            if (gridBtnHover != m_gridViewBtnHover || detailBtnHover != m_detailViewBtnHover) {
                m_gridViewBtnHover = gridBtnHover;
                m_detailViewBtnHover = detailBtnHover;
                changed = true;
            }
        }

        // Close button hover
        float closeSize = 14.0f * scale;
        float closeX = m_lastSize.width - 20.0f * scale - closeSize;
        float closeHitR = 16.0f * scale;
        bool closeHover = (fabsf(fx - (closeX + closeSize / 2.0f)) < closeHitR && fabsf(fy - barCenterY) < closeHitR && fy >= barY);
        if (closeHover != m_gridCloseHover) {
            m_gridCloseHover = closeHover;
            changed = true;
        }
        
        // Slider hover
        float sliderW = 120.0f * scale;
        float sliderCx = m_lastSize.width / 2.0f;
        float sliderLeft = sliderCx - sliderW / 2.0f;
        float sliderRight = sliderCx + sliderW / 2.0f;
        float sliderHitH = 14.0f * scale;
        bool sliderHover = (fx >= sliderLeft - 10.0f * scale && fx <= sliderRight + 10.0f * scale && fabsf(fy - barCenterY) < sliderHitH && fy >= barY);
        if (sliderHover != m_gridSliderHover) {
            m_gridSliderHover = sliderHover;
            changed = true;
        }
        
        // Auto button hover
        float autoLeft = sliderLeft - 42.0f * scale;
        float autoRight = sliderLeft - 8.0f * scale;
        bool autoHover = (fx >= autoLeft && fx <= autoRight && fabsf(fy - barCenterY) < 10.0f * scale && fy >= barY);
        if (autoHover != m_gridAutoHover) {
            m_gridAutoHover = autoHover;
            changed = true;
        }
        
        // Slider drag tracking
        if (m_gridSliderDragging) {
            float t = std::clamp((fx - sliderLeft) / sliderW, 0.0f, 1.0f);
            
            float currentPadding = PADDING * scale;
            float availWidth = m_lastSize.width - currentPadding * 2;
            int minCols = std::clamp((int)(availWidth / (300.0f * scale + 1e-5f)), 2, 12);
            int maxCols = std::clamp((int)(availWidth / (80.0f * scale + 1e-5f)), minCols, 32);
            
            int cols = maxCols;
            if (maxCols > minCols) {
                cols = maxCols - (int)std::round(t * (maxCols - minCols));
            }
            m_preferredCellWidth = (availWidth / (cols * 1.10f - 0.10f)) / scale;
            
            // Dragging the slider cancels Auto mode
            g_config.GalleryThumbnailSize = std::clamp((int)m_preferredCellWidth, 80, 300);
            
            m_isZooming = true;
            m_zoomDebounceTimer = 0.15f;
            changed = true;
        }
    } else {
        // Reset hover states when not in FullGrid
        if (m_gridCloseHover || m_gridSliderHover || m_gridAutoHover || m_gridViewBtnHover || m_detailViewBtnHover) {
            m_gridCloseHover = false;
            m_gridSliderHover = false;
            m_gridAutoHover = false;
            m_gridViewBtnHover = false;
            m_detailViewBtnHover = false;
            changed = true;
        }
    }
    
    // Drag handling with axis-locking slop
    if (m_isLButtonDown) {
        float dx = fx - m_dragStartX;
        float dy = fy - m_dragStartY;
        
        // Axis locking: decide on first significant movement (8px slop)
        if (m_dragMode == DragMode::None) {
            float dist = sqrtf(dx * dx + dy * dy);
            if (dist > 8.0f) {
                m_dragMode = (fabsf(dx) > fabsf(dy)) ? DragMode::Horizontal : DragMode::Vertical;
            }
        }
        
        if (m_dragMode == DragMode::Horizontal) {
            m_scrollLeft = m_dragStartScrollLeft - dx;
            m_scrollLeft = std::clamp(m_scrollLeft, 0.0f, m_maxScrollLeft);
            m_lastUserScrollTime = GetTickCount(); // Suppress auto-centering while user drags
            m_recenterPending = true;
            
            // Track velocity for inertia
            DWORD now = GetTickCount();
            float dt = (now - m_lastMouseMoveTime) / 1000.0f;
            if (dt > 0.001f && dt < 0.1f) {
                float moveX = (float)(x - m_lastMousePos.x);
                m_velocityX = moveX / dt;
            }
            changed = true;
        } else if (m_dragMode == DragMode::Vertical) {
            if (m_gridProgress < 0.5f) {
                // Pull down to expand: track vertical offset
                m_dragYOffset = std::max(0.0f, dy);
                if (m_dragYOffset > 50.0f) {
                    SetMode(GalleryMode::FullGrid);
                    m_isLButtonDown = false;
                    m_dragMode = DragMode::None;
                }
            } else {
                // In grid mode: vertical scroll
                m_scrollTop = m_dragStartScrollTop - dy;
                m_scrollTop = std::clamp(m_scrollTop, 0.0f, m_maxScroll);
            }
            changed = true;
        }
        
        m_lastMousePos = { x, y };
        m_lastMouseMoveTime = GetTickCount();
    } else {
        // Hover hit test
        int newHover = HitTest(fx, fy);
        if (newHover != m_hoverIndex) {
            m_hoverIndex = newHover;
            changed = true;
        }
    }
    
    return changed;
}

bool GalleryOverlay::OnLButtonUp(int x, int y, int& outSelectedIndex) {
    if (!IsVisible()) return false;
    
    // Finalize slider drag → persist to config
    if (m_gridSliderDragging) {
        m_gridSliderDragging = false;
        const int desiredTier = (m_preferredCellWidth >= 210.0f) ? 512 : 320;
        if (desiredTier != m_appliedThumbTier) {
            m_appliedThumbTier = desiredTier;
            if (m_pThumbMgr) {
                m_pThumbMgr->SetTargetSize(m_appliedThumbTier);
            }
        }
        // Persistence was already updated continuously in OnMouseMove / OnLButtonDown.
        // We now just finalize by calling SaveConfig() on mouse release.
        SaveConfig();
        RequestRepaint(QuickView::PaintLayer::Gallery);
        return true;
    }
    
    bool wasDragging = m_isLButtonDown;
    m_isLButtonDown = false;
    
    // Always reset dragging modes on release
    m_dragYOffset = 0.0f;
    m_dragMode = DragMode::None;
    
    if (!wasDragging) return false;
    
    float dx = (float)x - m_dragStartX;
    float dy = (float)y - m_dragStartY;
    float dist = sqrtf(dx * dx + dy * dy);
    const float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    
    // If no significant movement (< slop threshold) → treat as click-to-select
    if (dist < 8.0f * scale) {
        int idx = HitTest((float)x, (float)y);
        if (idx >= 0) {
            if (m_gridProgress > 0.5f) {
                const float fx = static_cast<float>(x);
                const float fy = static_cast<float>(y);
                const int visIdx = RealToVisibleIndex(idx);
                const D2D1_RECT_F cellRect = GetItemRect(visIdx, m_lastSize.width);
                const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool multiModeActive = (GetMultiSelectedCount() > 0);
                const uint32_t gid = (m_customMode && idx < (int)m_customItems.size())
                    ? m_customItems[static_cast<size_t>(idx)].groupId : 0u;

                if (IsDetailViewActive()) {
                    const DetailCardLayout dlay = ComputeDetailCardLayout(cellRect, idx, scale);
                    if (dlay.hasCollapse && PtInRectF(dlay.collapseRect, fx, fy)) {
                        ToggleGroupCollapse(gid);
                        m_lastSingleClickToggledIdx = -1;
                        outSelectedIndex = -1;
                        return true;
                    }
                    if (!ctrlDown && !shiftDown && PtInRectF(dlay.thumbRect, fx, fy)) {
                        m_lastSingleClickToggledIdx = -1;
                        m_selectedIndex = idx;
                        outSelectedIndex = idx;
                        CommitSelectionState();
                        return true;
                    }
                    m_lastSingleClickToggledIdx = -1;
                    ToggleMultiSelect(idx, shiftDown);
                    outSelectedIndex = -1;
                    return true;
                } else {
                    const GridCardLayout glay = ComputeGridCardLayout(cellRect, idx, scale);
                    if (glay.hasCollapse && PtInRectF(glay.collapseHitRect, fx, fy)) {
                        ToggleGroupCollapse(gid);
                        m_lastSingleClickToggledIdx = -1;
                        outSelectedIndex = -1;
                        return true;
                    }
                    if (multiModeActive && !ctrlDown && !shiftDown && PtInRectF(glay.previewHitRect, fx, fy)) {
                        m_lastSingleClickToggledIdx = -1;
                        m_selectedIndex = idx;
                        outSelectedIndex = idx;
                        CommitSelectionState();
                        return true;
                    }
                    if (PtInRectF(glay.checkboxHitRect, fx, fy) || ctrlDown || shiftDown) {
                        m_lastSingleClickToggledIdx = -1;
                        ToggleMultiSelect(idx, shiftDown);
                        outSelectedIndex = -1;
                        return true;
                    }
                    if (multiModeActive) {
                        const uint8_t prevState = IsItemMultiSelected(idx) ? 1 : 0;
                        ToggleMultiSelect(idx, false);
                        m_lastSingleClickToggledIdx = idx;
                        m_lastSingleClickPrevState = prevState;
                        m_lastSingleClickTickMs = GetTickCount64();
                        outSelectedIndex = -1;
                        return true;
                    }
                }
            }
            m_lastSingleClickToggledIdx = -1;
            m_selectedIndex = idx;
            outSelectedIndex = idx;
            CommitSelectionState();
            return true; // Clicked and selected a cell
        }
    }
    
    return false; // Did not select a cell (it was a drag release)
}

bool GalleryOverlay::OnLButtonDblClk(int x, int y, int& outSelectedIndex) {
    outSelectedIndex = -1;
    if (!IsVisible() || m_gridProgress <= 0.5f) return false;
    const float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float galleryH = GetVisualHeight(m_lastSize.height);
    if (fy >= galleryH - BOTTOM_BAR_HEIGHT * scale) return false;

    const int idx = HitTest(fx, fy);
    if (idx < 0) return false;

    const int visIdx = RealToVisibleIndex(idx);
    const D2D1_RECT_F cellRect = GetItemRect(visIdx, m_lastSize.width);
    if (IsDetailViewActive()) {
        const DetailCardLayout dlay = ComputeDetailCardLayout(cellRect, idx, scale);
        if ((dlay.hasCollapse && PtInRectF(dlay.collapseRect, fx, fy)) ||
            PtInRectF(dlay.checkboxHitRect, fx, fy)) {
            return false;
        }
    } else {
        const GridCardLayout glay = ComputeGridCardLayout(cellRect, idx, scale);
        if ((glay.hasCollapse && PtInRectF(glay.collapseHitRect, fx, fy)) ||
            PtInRectF(glay.checkboxHitRect, fx, fy)) {
            return false;
        }
        // Revert the accidental toggle performed by the first click of this double-click
        if (idx == m_lastSingleClickToggledIdx &&
            (GetTickCount64() - m_lastSingleClickTickMs) <= static_cast<ULONGLONG>(GetDoubleClickTime()) + 100ULL &&
            idx < static_cast<int>(m_multiSelected.size())) {
            m_multiSelected[static_cast<size_t>(idx)] = m_lastSingleClickPrevState;
        }
    }
    m_lastSingleClickToggledIdx = -1;

    m_selectedIndex = idx;
    outSelectedIndex = idx;
    CommitSelectionState();
    return true;
}


void GalleryOverlay::EnsureVisible(int index, const D2D1_SIZE_F& size, bool smooth) {
    const int visIndex = RealToVisibleIndex(index);
    if (visIndex < 0) return;
    
    float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    float currentPadding = PADDING * scale;
    
    float availWidth = size.width - currentPadding * 2;
    float gapRatio = 0.10f;
    float gridCellW = availWidth / (m_cols + (m_cols - 1) * gapRatio);
    float gridGap = gridCellW * gapRatio;
    
    float filmCellW = GetFilmCellSize() * scale;
    float filmGap = filmCellW * gapRatio;
    
    float currentGap = filmGap + (gridGap - filmGap) * m_gridProgress;
    
    if (m_mode == GalleryMode::FullGrid) {
        if (m_cellHeight <= 0.0f) return;
        const bool isDetail = IsDetailViewActive();
        const int cols = isDetail ? GetDetailColumnCount(availWidth, scale) : (std::max)(1, m_cols);
        const float gap = isDetail ? (8.0f * scale) : currentGap;
        EnsureVisibleGridLayout(cols);
        int row = (visIndex < static_cast<int>(m_visibleGridPos.size()))
            ? m_visibleGridPos[static_cast<size_t>(visIndex)].row
            : (visIndex / cols);
        float itemTop = currentPadding + row * (m_cellHeight + gap);
        float itemBottom = itemTop + m_cellHeight;
        
        if (itemTop < m_scrollTop) {
            m_scrollTop = itemTop;
        } else if (itemBottom > m_scrollTop + size.height - BOTTOM_BAR_HEIGHT * scale) {
            m_scrollTop = (std::max)(0.0f, itemBottom - (size.height - BOTTOM_BAR_HEIGHT * scale));
        }
    } else {
        float cellW = GetFilmCellSize() * scale;
        float filmLeftMargin = FILM_LEFT_MARGIN * scale;
        float itemLeft = filmLeftMargin + visIndex * (cellW + currentGap);
        
        float itemCenter = itemLeft + cellW * 0.5f;
        float target = itemCenter - size.width * 0.5f;
        float clampedTarget = std::clamp(target, 0.0f, m_maxScrollLeft);
        
        m_targetScrollLeft = clampedTarget;
        if (!smooth || !g_config.GlassUIAnimations) {
            m_scrollLeft = clampedTarget;
        }
    }
}

int GalleryOverlay::HitTestClient(int x, int y) {
    if (!IsVisible()) return -1;
    return HitTest((float)x, (float)y);
}

D2D1_RECT_F GalleryOverlay::GetItemRect(int index, float winW) const {
    float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
    float gridPadding = PADDING * scale;
    float availWidth = winW - gridPadding * 2;
    const bool isDetail = IsDetailViewActive();
    const int detailCols = isDetail ? GetDetailColumnCount(availWidth, scale) : 1;
    int gridCols = isDetail ? detailCols : (std::max)(1, m_cols);
    const float detailHGap = 10.0f * scale;
    const float detailVGap = 8.0f * scale;
    
    float gapRatio = 0.10f;
    float gridCellW = isDetail
        ? (availWidth - (detailCols - 1) * detailHGap) / static_cast<float>(detailCols)
        : (availWidth / (gridCols + (gridCols - 1) * gapRatio));
    float gridGap = isDetail ? detailVGap : (gridCellW * gapRatio);
    
    float filmCellW = GetFilmCellSize() * scale;
    float filmGap = filmCellW * gapRatio;
    
    float currentGap = isDetail ? gridGap : (filmGap + (gridGap - filmGap) * m_gridProgress);
    
    float gridCellH = isDetail ? (std::clamp(m_preferredCellWidth * 0.54f, 62.0f, 118.0f) * scale) : gridCellW;
    
    float filmCellH = GetFilmCellSize() * scale;
    float filmLeftMargin = FILM_LEFT_MARGIN * scale;
    
    float fx = filmLeftMargin + index * (filmCellW + currentGap) - m_scrollLeft;
    float filmPadding = filmGap + 3.0f * scale;
    float fy = filmPadding + (gridPadding - filmPadding) * m_gridProgress;
    
    EnsureVisibleGridLayout(gridCols);
    int col = index % gridCols;
    int row = index / gridCols;
    if (index >= 0 && index < static_cast<int>(m_visibleGridPos.size())) {
        col = m_visibleGridPos[static_cast<size_t>(index)].col;
        row = m_visibleGridPos[static_cast<size_t>(index)].row;
    }
    float gx = isDetail
        ? (gridPadding + col * (gridCellW + detailHGap))
        : (gridPadding + col * (gridCellW + currentGap));
    float gy = gridPadding + row * (gridCellH + currentGap) - m_scrollTop;
    
    float cx = fx + (gx - fx) * m_gridProgress;
    float cy = fy + (gy - fy) * m_gridProgress;
    float cw = filmCellW + (gridCellW - filmCellW) * m_gridProgress;
    float ch = filmCellH + (gridCellH - filmCellH) * m_gridProgress;
    
    return D2D1::RectF(cx, cy, cx + cw, cy + ch);
}

int GalleryOverlay::HitTest(float x, float y) {
    size_t visCount = GetVisibleItemCount();
    if (visCount == 0) return -1;
    
    if (m_gridProgress < 0.2f) {
        float scale = g_uiScale > 0.0f ? g_uiScale : 1.0f;
        float filmLeftMargin = FILM_LEFT_MARGIN * scale;
        if (x < filmLeftMargin || x > m_lastSize.width - filmLeftMargin) {
            return -1;
        }
    }

    for (size_t v = 0; v < visCount; ++v) {
        D2D1_RECT_F rect = GetItemRect((int)v, m_lastSize.width);
        if (x >= rect.left && x <= rect.right && y >= rect.top && y <= rect.bottom) {
            return VisibleToRealIndex((int)v);
        }
    }
    return -1;
}

void GalleryOverlay::SetMouseInGallery(bool inGallery) {
    if (inGallery) {
        m_freezeDismissalUntilEnter = false;
    }
    if (m_mouseInGallery != inGallery) {
        m_mouseInGallery = inGallery;
        if (inGallery) {
            m_dismissalTimer = 0.0f;
        } else {
            // Trigger a repaint to start the auto-dismissal timer loop in Update()
            if (m_mode != GalleryMode::Hidden && !m_isPinned) {
                RequestRepaint(QuickView::PaintLayer::Gallery);
                if (g_mainHwnd) {
                    ::PostMessageW(g_mainHwnd, WM_APP + 4, 0, 0); // WM_DEFERRED_REPAINT
                }
            }
        }
    }
}

void GalleryOverlay::CommitSelectionState() {
    if (m_mode == GalleryMode::FullGrid) {
        // In FullGrid mode, committing a thumbnail selection means the user wants to view the image
        // in full canvas, so directly dismiss the gallery unless pinned to filmstrip.
        if (m_isPinned) {
            SetMode(GalleryMode::Filmstrip);
        } else {
            Close(true);
        }
    } else if (!m_isPinned && !g_config.GalleryKeepVisibleOnThumbnailClick) {
        // Keep-visible semantics only apply to Filmstrip mode.
        Close(true);
    }
}


