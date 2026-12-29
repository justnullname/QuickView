#include "pch.h"
#include "LocalizedText.h"
#include "ExportPanel.h"
#include "AppStrings.h"
#include "ImageExporter.h"
#include "UIRenderer.h"
#include "AppContext.h"
#include "CompareController.h"
#include "CompositionEngine.h"
#include "EditState.h"
#include "HeavyLanePool.h"
#include "GeekWidgets.h"
#include "ThemePalette.h"
#include "ImageLoader.h"
#include "RenderEngine.h"
#include <commdlg.h>
#include <shlwapi.h>
#include <cwchar>
#include <algorithm>

#include "PaneContext.h"
#include "ImageEngine.h"
#include <thread>
#include "AsyncJob.h"

extern std::unique_ptr<ImageEngine> g_imageEngine;

extern float g_uiScale;
extern CropState g_cropState;
extern RuntimeConfig g_runtime;
extern AppConfig g_config;
extern std::unique_ptr<UIRenderer> g_uiRenderer;
extern CompositionEngine* g_compEngine;
extern void TryExitCropMode(HWND hwnd, bool forceQuit = false);
extern void Navigate(HWND hwnd, int direction);
extern void RequestRepaint(QuickView::PaintLayer layer);
extern void DiscardChanges();
extern void ReloadCurrentImage(HWND hwnd);
extern void ReleaseImageResources();
extern HCURSOR g_currentCursor;
extern void AdjustWindowForOverlay(HWND hwnd, bool isClosed);
extern CRenderEngine* g_pRenderEngine;
extern int GetEffectiveExifOrientation(int baseExif, const EditState& editState);

namespace {
inline float MeasureStringWidth(const wchar_t* text, float fontSize) {
    if (!text || !*text) return 0.0f;
    float w = 0.0f;
    for (const wchar_t* p = text; *p; ++p) {
        w += (*p > 127) ? (fontSize * 0.95f) : (fontSize * 0.55f);
    }
    return w;
}
}
extern bool IsImageModified();
extern bool IsCompareModeActive();
extern std::vector<std::wstring>& GetSystemIccProfiles();

namespace QuickView {

PanelLayout ExportPanel::ComputeLayout(float canvasWidth, float canvasHeight) const {
    PanelLayout l;
    float s = m_uiScale;

    // Determine active format capabilities
    bool supportsLossless = false;
    bool supportsQuality = false;
    if (!m_availableFormats.empty() && m_selectedFormatIndex >= 0 && m_selectedFormatIndex < (int)m_availableFormats.size()) {
        supportsLossless = m_availableFormats[m_selectedFormatIndex].SupportsLosslessSwitch;
        supportsQuality = m_availableFormats[m_selectedFormatIndex].SupportsQuality;
    }

    bool showLossless = supportsLossless;
    bool showQuality = supportsQuality && !m_isLossless;

    float panelWidth = 440.0f * s;
    float padX = 28.0f * s;
    float contentW = panelWidth - padX * 2.0f;

    // Dynamic panel height computation:
    // TopPadding (20) + Title (26) + Gap (12) + WH (28) + Gap (12) + Format (28) + [Lossless/Quality (36)] + [SR Checkbox (32)] + ICC (24) + Gap (16) + Buttons (36) + BottomPadding (18)
    float baseHeight = 232.0f * s;
    if (showLossless || showQuality) {
        baseHeight += 36.0f * s;
    }
    if (m_hasSrBitmap) {
        baseHeight += 32.0f * s;
    }

    float panelHeight = baseHeight;

    float startX = (canvasWidth - panelWidth) * 0.5f;
    float startY = (canvasHeight - panelHeight) * 0.5f;

    l.panelRect = D2D1::RectF(startX, startY, startX + panelWidth, startY + panelHeight);

    float curY = startY + 58.0f * s;

    // 1. Width & Height Capsules with Reset Buttons (Layout: [↺] [Width] [🔒] [Height] [↺])
    float capW = 126.0f * s;
    float btnSize = 24.0f * s;
    float tightGap = 4.0f * s;
    float groupWidth = btnSize + tightGap + capW; // 154 * s
    float majorGap = (contentW - 2.0f * groupWidth - btnSize) * 0.5f; // 26 * s

    float leftX = startX + padX;
    l.widthResetRect = D2D1::RectF(leftX, curY + 2.0f * s, leftX + btnSize, curY + 26.0f * s);
    leftX = l.widthResetRect.right + tightGap;
    l.widthRect = D2D1::RectF(leftX, curY, leftX + capW, curY + 28.0f * s);
    leftX = l.widthRect.right + majorGap;
    l.lockRect = D2D1::RectF(leftX, curY + 2.0f * s, leftX + btnSize, curY + 26.0f * s);
    leftX = l.lockRect.right + majorGap;
    l.heightRect = D2D1::RectF(leftX, curY, leftX + capW, curY + 28.0f * s);
    leftX = l.heightRect.right + tightGap;
    l.heightResetRect = D2D1::RectF(leftX, curY + 2.0f * s, leftX + btnSize, curY + 26.0f * s);

    // 2. Format Selection Dropdown (Full Width contentW)
    curY += 40.0f * s;
    l.formatDropdownRect = D2D1::RectF(startX + padX, curY, startX + panelWidth - padX, curY + 28.0f * s);

    // 3. Lossless & Quality Controls (Same Row if both supported, or single row)
    if (showLossless && showQuality) {
        curY += 36.0f * s;
        l.showLosslessCheckbox = true;
        l.showQualitySlider = true;

        l.losslessCheckboxRect = D2D1::RectF(startX + padX, curY + 2.0f * s, startX + padX + 130.0f * s, curY + 26.0f * s);
        l.qualityRect = D2D1::RectF(startX + padX + 135.0f * s, curY, startX + panelWidth - padX, curY + 28.0f * s);
        l.qualityTrackRect = l.qualityRect;
    } else if (showLossless) {
        curY += 36.0f * s;
        l.showLosslessCheckbox = true;
        l.showQualitySlider = false;
        l.losslessCheckboxRect = D2D1::RectF(startX + padX, curY + 2.0f * s, startX + panelWidth - padX, curY + 26.0f * s);
    } else if (showQuality) {
        curY += 36.0f * s;
        l.showLosslessCheckbox = false;
        l.showQualitySlider = true;
        l.qualityRect = D2D1::RectF(startX + padX, curY, startX + panelWidth - padX, curY + 28.0f * s);
        l.qualityTrackRect = l.qualityRect;
    } else {
        l.showLosslessCheckbox = false;
        l.showQualitySlider = false;
    }

    // 3.5 Super-Resolution Checkbox (Conditional)
    if (m_hasSrBitmap) {
        curY += 32.0f * s;
        l.showSrCheckbox = true;
        l.srCheckboxRect = D2D1::RectF(startX + padX, curY + 2.0f * s, startX + panelWidth - padX, curY + 26.0f * s);
    } else {
        l.showSrCheckbox = false;
    }

    // 4. Preserve EXIF Checkbox & Embed ICC Checkbox & Dropdown & Size Label (Multi-language Dynamic Flow Layout)
    curY += 38.0f * s;
    float boxSize = 16.0f * s;
    float textMargin = 5.0f * s;

    // 4.1 Preserve EXIF Checkbox
    float exifTextW = MeasureStringWidth(L"EXIF", 13.0f * s);
    float exifTotalW = boxSize + textMargin + exifTextW;
    l.preserveMetadataCheckboxRect = D2D1::RectF(startX + padX, curY, startX + padX + exifTotalW, curY + 24.0f * s);

    // 4.2 Embed ICC Checkbox (8px gap after EXIF)
    float gap1 = 8.0f * s;
    float iccLeft = l.preserveMetadataCheckboxRect.right + gap1;
    const wchar_t* embedIccStr = (AppStrings::g.Dialog_EmbedICC && *AppStrings::g.Dialog_EmbedICC) ? AppStrings::g.Dialog_EmbedICC : L"Embed ICC";
    float iccTextW = MeasureStringWidth(embedIccStr, 13.0f * s);
    float iccTotalW = boxSize + textMargin + iccTextW;
    l.checkboxRect = D2D1::RectF(iccLeft, curY, iccLeft + iccTotalW, curY + 24.0f * s);

    // 4.3 Size Estimate Label (Positioned from right edge towards left)
    float rowRight = startX + panelWidth - padX;
    float sizeTextW = MeasureStringWidth(m_estimatedSizeStr.empty() ? L"~999.9 MB" : m_estimatedSizeStr.c_str(), 13.0f * s) + 6.0f * s;
    if (sizeTextW < 65.0f * s) sizeTextW = 65.0f * s;
    l.sizeRect = D2D1::RectF(rowRight - sizeTextW, curY, rowRight, curY + 24.0f * s);

    // 4.4 ICC Dropdown (Occupies remaining space between Checkbox and Size label with 6px margins)
    float dropdownLeft = l.checkboxRect.right + 6.0f * s;
    float dropdownRight = l.sizeRect.left - 6.0f * s;
    if (dropdownRight < dropdownLeft + 50.0f * s) {
        dropdownRight = dropdownLeft + 50.0f * s;
    }
    l.iccDropdownRect = D2D1::RectF(dropdownLeft, curY + 1.0f * s, dropdownRight, curY + 23.0f * s);

    // 5. Bottom Action Row Buttons
    curY += 40.0f * s;
    bool canOverwrite = CanOverwriteOriginal();
    bool isUnsavedLeave = (m_exportMode == ExportMode::UnsavedLeave);

    float btnGap = 10.0f * s;
    if (isUnsavedLeave) {
        if (canOverwrite) {
            float btnW = (contentW - 2.0f * btnGap) / 3.0f;
            l.overwriteRect = D2D1::RectF(startX + padX, curY, startX + padX + btnW, curY + 36.0f * s);
            l.saveAsRect = D2D1::RectF(l.overwriteRect.right + btnGap, curY, l.overwriteRect.right + btnGap + btnW, curY + 36.0f * s);
            l.discardRect = D2D1::RectF(l.saveAsRect.right + btnGap, curY, startX + panelWidth - padX, curY + 36.0f * s);
        } else {
            float btnW = (contentW - btnGap) / 2.0f;
            l.saveAsRect = D2D1::RectF(startX + padX, curY, startX + padX + btnW, curY + 36.0f * s);
            l.discardRect = D2D1::RectF(l.saveAsRect.right + btnGap, curY, startX + panelWidth - padX, curY + 36.0f * s);
        }
    } else {
        if (canOverwrite) {
            float btnW = (contentW - 2.0f * btnGap) / 3.0f;
            l.overwriteRect = D2D1::RectF(startX + padX, curY, startX + padX + btnW, curY + 36.0f * s);
            l.saveAsRect = D2D1::RectF(l.overwriteRect.right + btnGap, curY, l.overwriteRect.right + btnGap + btnW, curY + 36.0f * s);
            l.cancelRect = D2D1::RectF(l.saveAsRect.right + btnGap, curY, startX + panelWidth - padX, curY + 36.0f * s);
        } else {
            float btnW = (contentW - btnGap) / 2.0f;
            l.saveAsRect = D2D1::RectF(startX + padX, curY, startX + padX + btnW, curY + 36.0f * s);
            l.cancelRect = D2D1::RectF(l.saveAsRect.right + padX, curY, startX + panelWidth - padX, curY + 36.0f * s);
        }
    }

    // 6. Format Popup Geometry (Pops DOWNWARDS from dropdown button)
    int fmtCount = (int)m_availableFormats.size();
    l.visibleFormatCount = (std::min)(fmtCount, 10);
    l.formatItemH = 26.0f * s;
    float fmtPopupH = l.visibleFormatCount * l.formatItemH;
    l.formatPopupY = l.formatDropdownRect.bottom + 2.0f * s;
    l.formatPopupRect = D2D1::RectF(l.formatDropdownRect.left, l.formatPopupY, l.formatDropdownRect.right, l.formatPopupY + fmtPopupH);

    // 7. ICC Popup Geometry (Pops UPWARDS from dropdown button)
    int count = (int)m_iccProfiles.size();
    l.visibleIccCount = (std::min)(count, 8);
    l.itemH = 24.0f * s;
    float popupH = l.visibleIccCount * l.itemH;
    float popupW = 170.0f * s;

    l.popupY = (l.iccDropdownRect.bottom + popupH > l.panelRect.bottom - 6.0f * s)
             ? (l.iccDropdownRect.top - popupH - 2.0f * s)
             : (l.iccDropdownRect.bottom + 2.0f * s);
    l.iccPopupRect = D2D1::RectF(l.iccDropdownRect.left, l.popupY, l.iccDropdownRect.left + popupW, l.popupY + popupH);

    return l;
}

void ExportPanel::Show(HWND hwnd, int initialWidth, int initialHeight, const std::wstring& originalPath, 
                       PendingAction pending, PaneSlot targetSlot, std::shared_ptr<RawImageFrame> sourceFrame,
                       ExportMode mode) {
    m_hwnd = hwnd;
    m_isVisible = true;
    m_pendingAction = pending;
    m_targetSlot = targetSlot;
    m_customSourceFrame = sourceFrame;

    auto& targetPane = GetPaneContext(m_targetSlot);
    if (!m_customSourceFrame && targetPane.editState.HasModifiedFrame && targetPane.currentFrame) {
        m_customSourceFrame = targetPane.currentFrame;
    }
    m_isModified = IsImageModified() || targetPane.editState.IsDirty || (m_customSourceFrame != nullptr) || targetPane.editState.HasModifiedFrame;
    m_exportMode = (mode == ExportMode::UnsavedLeave || pending != PendingAction::None) ? ExportMode::UnsavedLeave : ExportMode::NormalExport;

    // Only fall back to in-memory source frame dimensions if caller did not provide valid visual dimensions
    if ((initialWidth <= 0 || initialHeight <= 0) && m_customSourceFrame && m_customSourceFrame->width > 0 && m_customSourceFrame->height > 0) {
        int rot = 0;
        bool fh = false, fv = false;
        CalculateNetTransform(rot, fh, fv);
        bool isRot90 = (rot == 90 || rot == 270);
        initialWidth = static_cast<int>(isRot90 ? m_customSourceFrame->height : m_customSourceFrame->width);
        initialHeight = static_cast<int>(isRot90 ? m_customSourceFrame->width : m_customSourceFrame->height);
    }

    m_cropWidth = initialWidth;
    m_cropHeight = initialHeight;
    m_targetWidth = initialWidth;
    m_targetHeight = initialHeight;
    m_originalPath = originalPath;
    m_hoverState = HoverState::None;
    m_focusedState = HoverState::None;
    m_inputStarted = false;
    m_lockAspectRatio = true;

    // Check if target viewport has active super-resolution bitmap
    m_hasSrBitmap = (targetPane.resource.promotedSrBitmap != nullptr || 
                     targetPane.resource.promotedSrTexture != nullptr || 
                     targetPane.resource.currentSrLevel > 1.0f ||
                     targetPane.metadata.HasSr);
    if (m_hasSrBitmap) {
        m_exportSr = true;
        m_isModified = true; // [QVX-SR] Super-resolution content can overwrite original or be saved as new
        
        float actualScale = 1.0f;
        if (targetPane.resource.promotedSrScale > 1.0f) {
            actualScale = targetPane.resource.promotedSrScale;
        } else if (targetPane.metadata.SrScale > 1.0f) {
            actualScale = targetPane.metadata.SrScale;
        } else if (targetPane.resource.srScale > 1.0f) {
            actualScale = targetPane.resource.srScale;
        } else if (targetPane.resource.currentSrLevel > 1.0f) {
            actualScale = targetPane.resource.currentSrLevel;
        }
        if (actualScale <= 1.0f) actualScale = 2.0f;
        m_srScale = actualScale;

        m_targetWidth = (int)std::round(m_cropWidth * m_srScale);
        m_targetHeight = (int)std::round(m_cropHeight * m_srScale);
    } else {
        m_exportSr = false;
        m_srScale = 1.0f;
    }
    
    // Expand window if needed to accommodate ExportPanel
    if (m_hwnd) {
        AdjustWindowForOverlay(m_hwnd, false);
    }

    // Initialize WIC Formats (Sorted Alphabetically)
    m_availableFormats = ImageExporter::GetSupportedExportFormats();
    m_selectedFormatIndex = 0;
    m_formatDropdownOpen = false;
    m_hoverFormatItemIndex = -1;
    m_isLossless = false;

    bool matchedExt = false;
    if (!originalPath.empty()) {
        const wchar_t* origExt = PathFindExtensionW(originalPath.c_str());
        if (origExt && *origExt) {
            for (size_t i = 0; i < m_availableFormats.size(); ++i) {
                if (_wcsicmp(m_availableFormats[i].Ext.c_str(), origExt) == 0) {
                    m_selectedFormatIndex = (int)i;
                    matchedExt = true;
                    break;
                }
            }
        }
    }

    if (!matchedExt) {
        for (size_t i = 0; i < m_availableFormats.size(); ++i) {
            if (_wcsicmp(m_availableFormats[i].Ext.c_str(), L".jpg") == 0 ||
                _wcsicmp(m_availableFormats[i].Ext.c_str(), L".jpeg") == 0) {
                m_selectedFormatIndex = (int)i;
                break;
            }
        }
    }

    if (m_selectedFormatIndex >= 0 && m_selectedFormatIndex < (int)m_availableFormats.size()) {
        if (!m_availableFormats[m_selectedFormatIndex].SupportsLosslessSwitch) {
            m_isLossless = false;
        }
    }

    m_estimatedSizeStr = AppStrings::ZhCN(L"Size: Estimating...", L"大小：估算中…");

    // 1. Initialize ICC Profiles List
    m_iccProfiles.clear();
    m_selectedIccIndex = 0;
    m_iccDropdownOpen = false;
    m_hoverIccItemIndex = -1;

    // A. Check Embedded ICC in original file
    const auto& primaryMetadata = GetPaneContext(PaneSlot::Primary).metadata;
    bool hasEmbeddedIcc = !primaryMetadata.iccProfileData.empty();
    int embeddedItemIndex = -1;

    if (hasEmbeddedIcc) {
        IccProfileItem item;
        std::wstring parsedName = primaryMetadata.ColorSpace;
        
        bool hdrLikeContent = primaryMetadata.hdrMetadata.hasGainMap ||
                              primaryMetadata.colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr ||
                              primaryMetadata.colorInfo.IsSceneLinear() ||
                              (primaryMetadata.hdrMetadata.isHdr && primaryMetadata.hdrMetadata.isValid);

        if (hdrLikeContent && (parsedName.empty() || parsedName == L"sRGB" || parsedName == L"Embedded Profile" || parsedName == L"Uncalibrated")) {
            const wchar_t* primaries = QuickView::ToString(
                primaryMetadata.colorInfo.primaries != QuickView::ColorPrimaries::Unknown
                    ? primaryMetadata.colorInfo.primaries
                    : primaryMetadata.hdrMetadata.primaries);
            if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                parsedName = primaries;
            }
        }
        
        if (parsedName.empty() || parsedName == L"Embedded Profile") {
            parsedName = CImageLoader::ParseICCProfileName(primaryMetadata.iccProfileData.data(), primaryMetadata.iccProfileData.size());
        }

        if (parsedName.empty() || parsedName == L"Embedded Profile") {
            parsedName = AppStrings::ZhCN(L"Emb ICC", L"内嵌 ICC");
        } else {
            if (parsedName.length() > 12) {
                parsedName = AppStrings::ZhCN(L"Emb (", L"内嵌 (") + parsedName.substr(0, 9) + L"...)";
            } else {
                parsedName = AppStrings::ZhCN(L"Emb (", L"内嵌 (") + parsedName + L")";
            }
        }
        item.displayName = parsedName;
        item.iccData.assign(primaryMetadata.iccProfileData.begin(), primaryMetadata.iccProfileData.end());
        item.primaryEnum = -1;
        m_iccProfiles.push_back(std::move(item));
        embeddedItemIndex = 0;
    }

    // B. Built-in Standard ICC Profiles
    int srgbIndex = -1, p3Index = -1, adobeRgbIndex = -1, proPhotoIndex = -1;
    
    // sRGB
    {
        IccProfileItem item;
        item.displayName = L"sRGB IEC61966-2.1";
        ::TryLoadProfileBytesForPrimaries(QuickView::ColorPrimaries::SRGB, &item.iccData);
        item.primaryEnum = 2;
        srgbIndex = (int)m_iccProfiles.size();
        m_iccProfiles.push_back(std::move(item));
    }
    // Display P3
    {
        IccProfileItem item;
        item.displayName = L"Display P3";
        ::TryLoadProfileBytesForPrimaries(QuickView::ColorPrimaries::DisplayP3, &item.iccData);
        item.primaryEnum = 3;
        p3Index = (int)m_iccProfiles.size();
        m_iccProfiles.push_back(std::move(item));
    }
    // Adobe RGB
    {
        IccProfileItem item;
        item.displayName = L"Adobe RGB (1998)";
        ::TryLoadProfileBytesForPrimaries(QuickView::ColorPrimaries::AdobeRGB, &item.iccData);
        item.primaryEnum = 4;
        adobeRgbIndex = (int)m_iccProfiles.size();
        m_iccProfiles.push_back(std::move(item));
    }
    // ProPhoto RGB
    {
        IccProfileItem item;
        item.displayName = L"ProPhoto RGB";
        ::TryLoadProfileBytesForPrimaries(QuickView::ColorPrimaries::ProPhotoRGB, &item.iccData);
        item.primaryEnum = 6;
        proPhotoIndex = (int)m_iccProfiles.size();
        m_iccProfiles.push_back(std::move(item));
    }

    // C. System Installed ICC Profiles
    const auto& sysProfiles = ::GetSystemIccProfiles();
    for (const auto& path : sysProfiles) {
        wchar_t fname[MAX_PATH];
        wcscpy_s(fname, PathFindFileNameW(path.c_str()));
        IccProfileItem item;
        item.displayName = fname;
        item.filePath = path;
        item.primaryEnum = -1;
        m_iccProfiles.push_back(std::move(item));
    }

    // Determine HasEmbedded / Tagged Profile State
    bool isTaggedProfile = primaryMetadata.HasEmbeddedColorProfile.value_or(false) ||
                           primaryMetadata.colorInfo.hasEmbeddedIcc ||
                           !primaryMetadata.iccProfileData.empty();
                          
    if (!isTaggedProfile && !primaryMetadata.ColorSpace.empty() &&
        primaryMetadata.ColorSpace != L"sRGB" && primaryMetadata.ColorSpace != L"Uncalibrated") {
        isTaggedProfile = true;
    }

    // Find best matching profile index when raw ICC payload is missing but ColorSpace/Primaries are known
    int autoMatchedIndex = -1;
    if (embeddedItemIndex != -1) {
        autoMatchedIndex = embeddedItemIndex;
    } else {
        // [User Request] Use exactly the same parameter resolution as Info Panel (UIRenderer::DrawInfoPanel)
        std::wstring_view colorText = primaryMetadata.ColorSpace;
        if (colorText.empty() || colorText == L"Uncalibrated") {
            const wchar_t* primaries = QuickView::ToString(primaryMetadata.colorInfo.primaries);
            if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                colorText = primaries;
            }
        }
        if (colorText.empty() || colorText == L"Uncalibrated") {
            const wchar_t* primaries = QuickView::ToString(primaryMetadata.hdrMetadata.primaries);
            if (primaries && wcscmp(primaries, L"Unknown") != 0) {
                colorText = primaries;
            }
        }

        if (colorText.find(L"Display P3") != std::wstring_view::npos || colorText.find(L"P3") != std::wstring_view::npos) {
            autoMatchedIndex = p3Index;
        } else if (colorText.find(L"Adobe") != std::wstring_view::npos) {
            autoMatchedIndex = adobeRgbIndex;
        } else if (colorText.find(L"ProPhoto") != std::wstring_view::npos) {
            autoMatchedIndex = proPhotoIndex;
        } else if (colorText.find(L"sRGB") != std::wstring_view::npos) {
            autoMatchedIndex = srgbIndex;
        }
    }

    // 2. Automated decision logic
    int cmsMode = GetPaneContext(PaneSlot::Primary).CmsModeOverride;
    if (cmsMode == -1) cmsMode = g_runtime.CmsModeOverride;
    bool hasManualCms = (cmsMode != -1 && cmsMode != 1 && cmsMode != 0);

    if (hasManualCms) {
        m_embedIcc = true;
        int targetIdx = -1;
        if (cmsMode == 2) targetIdx = srgbIndex;
        else if (cmsMode == 3) targetIdx = p3Index;
        else if (cmsMode == 4) targetIdx = adobeRgbIndex;
        else if (cmsMode == 6) targetIdx = proPhotoIndex;
        
        m_selectedIccIndex = (targetIdx != -1) ? targetIdx : (srgbIndex != -1 ? srgbIndex : 0);
    } else if (isTaggedProfile) {
        m_embedIcc = true;
        m_selectedIccIndex = (autoMatchedIndex != -1) ? autoMatchedIndex : (srgbIndex != -1 ? srgbIndex : 0);
    } else {
        m_embedIcc = false;
        m_selectedIccIndex = (srgbIndex != -1) ? srgbIndex : 0;
    }

    OnFormatChanged();
}

void ExportPanel::OnFormatChanged() {
    if (m_availableFormats.empty() || m_selectedFormatIndex < 0 || m_selectedFormatIndex >= (int)m_availableFormats.size()) {
        return;
    }
    const auto& fmt = m_availableFormats[m_selectedFormatIndex];
    if (!fmt.SupportsLosslessSwitch) {
        m_isLossless = false;
    }
    if (!fmt.SupportsQuality) {
        m_jpegQuality = 90;
    }
    TriggerAsyncEstimate();
}

void ExportPanel::Hide() {
    m_isVisible = false;
    m_focusedState = HoverState::None;
    m_inputStarted = false;
    m_iccDropdownOpen = false;
    m_formatDropdownOpen = false;
    ++m_estimateGeneration; // Cancel any running background estimate

    // Restore/shrink window if needed when closing ExportPanel
    if (m_hwnd) {
        AdjustWindowForOverlay(m_hwnd, true);
    }
}

bool ExportPanel::CanOverwriteOriginal() const {
    if (m_originalPath.empty()) return false;
    
    bool hasModifications = m_isModified || (m_exportSr && m_hasSrBitmap);
    if (!hasModifications) return false;
    
    DWORD attr = GetFileAttributesW(m_originalPath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_READONLY)) return false;

    return CheckWritePermission(m_originalPath);
}

void ExportPanel::CalculateNetTransform(int& outRotation, bool& outFlipH, bool& outFlipV) const {
    const auto& targetPane = GetPaneContext(m_targetSlot);
    int effExif = GetEffectiveExifOrientation(targetPane.view.ExifOrientation, targetPane.editState);
    Transform2D t = Transform2D::FromExif(effExif);
    outRotation = t.Rotation;
    outFlipH = t.FlipH;
    outFlipV = false;
}

void ExportPanel::TriggerAsyncEstimate() {
    if (!m_isVisible) return; // Only estimate when ExportPanel is visible!

    m_estimatedSizeStr = AppStrings::g.Dialog_SizeEstimating;
    uint64_t currentGen = ++m_estimateGeneration;
    
    ExportOptions opts;
    opts.InputPath = m_originalPath;
    CalculateNetTransform(opts.Rotation, opts.FlipH, opts.FlipV);

    const auto& targetPane = GetPaneContext(m_targetSlot);
    if (m_customSourceFrame && m_customSourceFrame->pixels && m_customSourceFrame->width > 0) {
        opts.SourceFrame = m_customSourceFrame;
    } else if (targetPane.editState.HasModifiedFrame && targetPane.currentFrame && targetPane.currentFrame->pixels && targetPane.currentFrame->width > 0) {
        opts.SourceFrame = targetPane.currentFrame;
    }

    // TriggerAsyncEstimate decodes the 1x source (disk file or 1x modified frame),
    // never the GPU SR texture; crop coordinates must stay in 1x visual pixel space.
    constexpr float srScale = 1.0f;

    if (g_cropState.IsActive) {
        opts.CropX = (int)std::round(g_cropState.CropLeft * srScale);
        opts.CropY = (int)std::round(g_cropState.CropTop * srScale);
        opts.CropWidth = (int)std::round((g_cropState.CropRight - g_cropState.CropLeft) * srScale);
        opts.CropHeight = (int)std::round((g_cropState.CropBottom - g_cropState.CropTop) * srScale);
    } else if (targetPane.editState.HasCrop) {
        opts.CropX = (int)std::round(targetPane.editState.CropLeft * srScale);
        opts.CropY = (int)std::round(targetPane.editState.CropTop * srScale);
        opts.CropWidth = (int)std::round((targetPane.editState.CropRight - targetPane.editState.CropLeft) * srScale);
        opts.CropHeight = (int)std::round((targetPane.editState.CropBottom - targetPane.editState.CropTop) * srScale);
    } else {
        opts.CropX = 0;
        opts.CropY = 0;
        opts.CropWidth = 0;
        opts.CropHeight = 0;
    }

    opts.TargetWidth = m_targetWidth;
    opts.TargetHeight = m_targetHeight;
    opts.JpegQuality = m_jpegQuality;
    opts.Lossless = m_isLossless;
    opts.PreserveMetadata = m_preserveMetadata;

    if (m_embedIcc && m_selectedIccIndex >= 0 && m_selectedIccIndex < (int)m_iccProfiles.size()) {
        const auto& item = m_iccProfiles[m_selectedIccIndex];
        opts.EmbedIcc = true;
        opts.IccProfilePath = item.filePath;
        opts.CustomIccData = item.iccData;
    } else {
        opts.EmbedIcc = false;
    }
    
    if (!m_availableFormats.empty() && m_selectedFormatIndex >= 0 && m_selectedFormatIndex < (int)m_availableFormats.size()) {
        opts.OutputPath = L"dummy" + m_availableFormats[m_selectedFormatIndex].Ext;
    } else {
        opts.OutputPath = L"dummy.jpg";
    }

    QuickView::PostThreadPool([opts, currentGen, hwnd = m_hwnd, pThis = this]() {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        
        if (pThis->m_estimateGeneration.load() != currentGen) {
            if (SUCCEEDED(hrCo)) CoUninitialize();
            return; // Abort early
        }

        auto res = ImageExporter::EstimateSize(opts);

        if (pThis->m_estimateGeneration.load() != currentGen) {
            if (SUCCEEDED(hrCo)) CoUninitialize();
            return; // Abort early
        }

        uint64_t bytes = res.value_or(0);
        PostMessageW(hwnd, WM_APP_ESTIMATE_READY, (WPARAM)currentGen, (LPARAM)bytes);
        
        if (SUCCEEDED(hrCo)) CoUninitialize();
    });
}

void ExportPanel::OnEstimateReady(uint64_t gen, uint64_t bytes) {
    if (m_estimateGeneration.load() != gen || !m_isVisible) return; // Ignore stale results

    wchar_t buf[64];
    if (bytes == 0) {
        swprintf_s(buf, AppStrings::ZhCN(L"Size: ~ N/A", L"大小：未知"));
    } else if (bytes < 1024 * 1024) {
        swprintf_s(buf, AppStrings::ZhCN(L"Size: ~ %.1f KB", L"大小：约 %.1f KB"), (float)bytes / 1024.0f);
    } else {
        swprintf_s(buf, AppStrings::ZhCN(L"Size: ~ %.2f MB", L"大小：约 %.2f MB"), (float)bytes / (1024.0f * 1024.0f));
    }
    
    m_estimatedSizeStr = std::wstring(buf);
    m_estimatedSizeBytes = bytes;
    RequestRepaint(PaintLayer::All);
}

bool ExportPanel::OnLButtonDown(float x, float y) {
    if (!m_isVisible) return false;

    RECT rc; GetClientRect(m_hwnd, &rc);
    PanelLayout layout = ComputeLayout((float)(rc.right - rc.left), (float)(rc.bottom - rc.top));

    auto hit = [x, y](const D2D1_RECT_F& r) {
        return r.right > r.left && x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    };

    // 1. Check open popup menus FIRST (Z-Order Topmost, can float beyond panel bounds)
    if (m_formatDropdownOpen && hit(layout.formatPopupRect)) {
        if (m_hoverFormatItemIndex >= 0 && m_hoverFormatItemIndex < (int)m_availableFormats.size()) {
            m_selectedFormatIndex = m_hoverFormatItemIndex;
            OnFormatChanged();
        }
        m_formatDropdownOpen = false;
        m_focusedState = HoverState::None;
        RequestRepaint(PaintLayer::All);
        return true;
    }

    if (m_iccDropdownOpen && hit(layout.iccPopupRect)) {
        if (m_hoverIccItemIndex >= 0 && m_hoverIccItemIndex < (int)m_iccProfiles.size()) {
            m_selectedIccIndex = m_hoverIccItemIndex;
            TriggerAsyncEstimate();
        }
        m_iccDropdownOpen = false;
        m_focusedState = HoverState::None;
        RequestRepaint(PaintLayer::All);
        return true;
    }

    if (hit(layout.panelRect)) {
        m_focusedState = m_hoverState;

        if (m_focusedState == HoverState::FormatDropdownBtn || hit(layout.formatDropdownRect)) {
            m_formatDropdownOpen = !m_formatDropdownOpen;
            m_iccDropdownOpen = false;
            m_focusedState = HoverState::None;
        } else if (layout.showLosslessCheckbox && (m_focusedState == HoverState::LosslessCheckbox || hit(layout.losslessCheckboxRect))) {
            m_isLossless = !m_isLossless;
            TriggerAsyncEstimate();
            m_focusedState = HoverState::None;
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (layout.showQualitySlider && (m_focusedState == HoverState::QualitySlider || hit(layout.qualityRect))) {
            auto subPart = QuickView::UI::GeekWidgets::HitTestSliderPill(layout.qualityRect, x, y, m_uiScale);
            if (subPart == QuickView::UI::GeekWidgets::SliderSubPart::LeftStepper) {
                // Left stepper (-)
                m_jpegQuality = std::max(1, m_jpegQuality - 1);
                TriggerAsyncEstimate();
                m_focusedState = HoverState::None;
                ::KillTimer(m_hwnd, 991);
            } else if (subPart == QuickView::UI::GeekWidgets::SliderSubPart::RightStepper) {
                // Right stepper (+)
                m_jpegQuality = std::min(100, m_jpegQuality + 1);
                TriggerAsyncEstimate();
                m_focusedState = HoverState::None;
                ::KillTimer(m_hwnd, 991);
            } else {
                // Main body: Start Dragging (if user moves) or activate input (if user clicks in-place)
                m_isDraggingQuality = true;
                m_qualityDragStartX = x;
                m_qualityDragStartVal = m_jpegQuality;
                m_qualityDragged = false;
                if (m_focusedState != HoverState::QualityInput) {
                    m_focusedState = HoverState::None;
                    ::KillTimer(m_hwnd, 991);
                }
            }
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (m_focusedState == HoverState::WidthResetBtn || hit(layout.widthResetRect)) {
            m_targetWidth = m_cropWidth;
            if (m_lockAspectRatio && m_cropWidth > 0 && m_cropHeight > 0) {
                float aspect = (float)m_cropWidth / (float)m_cropHeight;
                m_targetHeight = (int)std::round((float)m_targetWidth / aspect);
            }
            TriggerAsyncEstimate();
            m_focusedState = HoverState::None;
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (m_focusedState == HoverState::HeightResetBtn || hit(layout.heightResetRect)) {
            m_targetHeight = m_cropHeight;
            if (m_lockAspectRatio && m_cropWidth > 0 && m_cropHeight > 0) {
                float aspect = (float)m_cropWidth / (float)m_cropHeight;
                m_targetWidth = (int)std::round((float)m_targetHeight * aspect);
            }
            TriggerAsyncEstimate();
            m_focusedState = HoverState::None;
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (m_focusedState == HoverState::WidthCapsule || m_focusedState == HoverState::HeightCapsule) {
            m_inputStarted = true;
            m_inputLen = 0;
            m_inputBuf[0] = L'\0';
            
            int val = (m_focusedState == HoverState::WidthCapsule) ? m_targetWidth : m_targetHeight;
            swprintf_s(m_inputBuf, L"%d", val);
            m_inputLen = (int)wcslen(m_inputBuf);
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
            ::SetTimer(m_hwnd, 991, 500, nullptr);
        } else if (m_focusedState == HoverState::LockBtn) {
            m_lockAspectRatio = !m_lockAspectRatio;
            m_focusedState = HoverState::None;
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (m_focusedState == HoverState::EmbedIccCheckbox) {
            m_embedIcc = !m_embedIcc;
            TriggerAsyncEstimate();
            m_focusedState = HoverState::None;
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (layout.showSrCheckbox && (m_focusedState == HoverState::SrCheckbox || hit(layout.srCheckboxRect))) {
            m_exportSr = !m_exportSr;
            if (m_exportSr) {
                m_targetWidth = (int)std::round(m_cropWidth * m_srScale);
                m_targetHeight = (int)std::round(m_cropHeight * m_srScale);
                m_isModified = true;
            } else {
                m_targetWidth = m_cropWidth;
                m_targetHeight = m_cropHeight;
                m_isModified = IsImageModified();
            }
            TriggerAsyncEstimate();
            m_focusedState = HoverState::None;
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (m_focusedState == HoverState::PreserveMetadataCheckbox) {
            m_preserveMetadata = !m_preserveMetadata;
            TriggerAsyncEstimate();
            m_focusedState = HoverState::None;
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        } else if (m_focusedState == HoverState::IccDropdownBtn) {
            m_iccDropdownOpen = !m_iccDropdownOpen;
            m_formatDropdownOpen = false;
            m_focusedState = HoverState::None;
        } else if (m_focusedState == HoverState::OverwriteBtn) {
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
            CommitSave(true);
        } else if (m_focusedState == HoverState::SaveAsBtn) {
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
            CommitSave(false);
        } else if (m_focusedState == HoverState::CancelBtn) {
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
            m_pendingAction = PendingAction::None;
            Hide();
            ::RequestRepaint(PaintLayer::All);
        } else if (m_focusedState == HoverState::DiscardBtn) {
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
            Hide();
            ::TryExitCropMode(m_hwnd, true);
            ::DiscardChanges();
            ExecutePendingAction();
            ::RequestRepaint(PaintLayer::All);
        } else {
            m_formatDropdownOpen = false;
            m_iccDropdownOpen = false;
        }
        
        RequestRepaint(PaintLayer::All);
        return true;
    }

    if (m_focusedState == HoverState::WidthCapsule || m_focusedState == HoverState::HeightCapsule || m_iccDropdownOpen || m_formatDropdownOpen) {
        m_focusedState = HoverState::None;
        m_inputStarted = false;
        m_iccDropdownOpen = false;
        m_formatDropdownOpen = false;
        RequestRepaint(PaintLayer::All);
    }
    
    return true; // Modal overlay — consume all mouse events
}

bool ExportPanel::OnLButtonUp(float x, float y) {
    (void)y;
    if (!m_isVisible) return false;
    
    if (m_isDraggingQuality) {
        m_isDraggingQuality = false;
        if (!m_qualityDragged && std::abs(x - m_qualityDragStartX) < 3.0f * m_uiScale) {
            // In-place click on slider main body -> Activate text input
            m_focusedState = HoverState::QualityInput;
            m_inputStarted = true;
            swprintf_s(m_inputBuf, L"%d", m_jpegQuality);
            m_inputLen = (int)wcslen(m_inputBuf);
            ::SetTimer(m_hwnd, 991, 500, nullptr);
            g_currentCursor = ::LoadCursor(nullptr, IDC_IBEAM);
            ::SetCursor(g_currentCursor);
            RequestRepaint(PaintLayer::All);
        } else if (m_qualityDragged) {
            // Drag finished -> Submit and trigger async file size estimate calculation once
            TriggerAsyncEstimate();
        }
    }
    return true; // Modal overlay — consume all mouse events
}

bool ExportPanel::OnMouseMove(float x, float y) {
    if (!m_isVisible) return false;

    RECT rc; GetClientRect(m_hwnd, &rc);
    PanelLayout layout = ComputeLayout((float)(rc.right - rc.left), (float)(rc.bottom - rc.top));

    if (m_isDraggingQuality && layout.showQualitySlider && layout.qualityRect.right > layout.qualityRect.left) {
        float dx = x - m_qualityDragStartX;
        if (std::abs(dx) >= 3.0f * m_uiScale) {
            m_qualityDragged = true;
            // Drag step: 1% per 2.5px drag sensitivity
            float pixelsPerUnit = 2.5f * m_uiScale;
            int deltaVal = (int)std::round(dx / pixelsPerUnit);
            int newQ = std::clamp(m_qualityDragStartVal + deltaVal, 1, 100);
            if (newQ != m_jpegQuality) {
                m_jpegQuality = newQ;
                // Instant smooth visual update during drag (estimate is triggered on mouse up)
                RequestRepaint(PaintLayer::All);
            }
        }
        ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
        return true;
    }

    HoverState newState = HoverState::None;
    int newHoverIccIndex = -1;
    int newHoverFormatIndex = -1;
    QuickView::UI::GeekWidgets::SliderSubPart qualitySubPart = QuickView::UI::GeekWidgets::SliderSubPart::None;

    auto hit = [x, y](const D2D1_RECT_F& r) {
        return r.right > r.left && x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    };

    bool hitPopup = false;

    if (m_formatDropdownOpen && !m_availableFormats.empty() && hit(layout.formatPopupRect)) {
        newState = HoverState::FormatDropdownItem;
        int idx = (int)((y - layout.formatPopupY) / layout.formatItemH);
        if (idx < 0) idx = 0;
        if (idx >= layout.visibleFormatCount) idx = layout.visibleFormatCount - 1;
        newHoverFormatIndex = idx;
        hitPopup = true;
    } else if (m_iccDropdownOpen && !m_iccProfiles.empty() && hit(layout.iccPopupRect)) {
        newState = HoverState::IccDropdownItem;
        int idx = (int)((y - layout.popupY) / layout.itemH);
        if (idx < 0) idx = 0;
        if (idx >= layout.visibleIccCount) idx = layout.visibleIccCount - 1;
        newHoverIccIndex = idx;
        hitPopup = true;
    }

    bool hitInsidePanel = hit(layout.panelRect);

    if (hitInsidePanel && !hitPopup) {
        if (hit(layout.widthRect)) newState = HoverState::WidthCapsule;
        else if (hit(layout.widthResetRect)) newState = HoverState::WidthResetBtn;
        else if (hit(layout.heightRect)) newState = HoverState::HeightCapsule;
        else if (hit(layout.heightResetRect)) newState = HoverState::HeightResetBtn;
        else if (hit(layout.lockRect)) newState = HoverState::LockBtn;
        else if (hit(layout.formatDropdownRect)) newState = HoverState::FormatDropdownBtn;
        else if (layout.showLosslessCheckbox && hit(layout.losslessCheckboxRect)) newState = HoverState::LosslessCheckbox;
        else if (layout.showSrCheckbox && hit(layout.srCheckboxRect)) newState = HoverState::SrCheckbox;
        else if (layout.showQualitySlider && hit(layout.qualityRect)) {
            newState = HoverState::QualitySlider;
            qualitySubPart = QuickView::UI::GeekWidgets::HitTestSliderPill(layout.qualityRect, x, y, m_uiScale);
        }
        else if (hit(layout.checkboxRect)) newState = HoverState::EmbedIccCheckbox;
        else if (hit(layout.iccDropdownRect)) newState = HoverState::IccDropdownBtn;
        else if (hit(layout.preserveMetadataCheckboxRect)) newState = HoverState::PreserveMetadataCheckbox;
        else if (hit(layout.overwriteRect)) newState = HoverState::OverwriteBtn;
        else if (hit(layout.saveAsRect)) newState = HoverState::SaveAsBtn;
        else if (hit(layout.cancelRect)) newState = HoverState::CancelBtn;
        else if (hit(layout.discardRect)) newState = HoverState::DiscardBtn;
    }

    // Mouse Cursor Management for ExportPanel (Coordinate with WM_SETCURSOR via g_currentCursor)
    HCURSOR targetCursor = nullptr;
    if (newState == HoverState::WidthCapsule || newState == HoverState::HeightCapsule) {
        targetCursor = ::LoadCursor(nullptr, IDC_IBEAM);
    } else if (newState == HoverState::QualitySlider) {
        targetCursor = QuickView::UI::GeekWidgets::GetSliderCursor(qualitySubPart, m_focusedState == HoverState::QualityInput);
    } else if (newState != HoverState::None) {
        targetCursor = ::LoadCursor(nullptr, IDC_HAND);
    } else {
        targetCursor = ::LoadCursor(nullptr, IDC_ARROW);
    }

    g_currentCursor = targetCursor;
    ::SetCursor(g_currentCursor);

    // Trigger repaint instantly on state, subPart, OR hovered item index change for dynamic response
    if (m_hoverState != newState || 
        m_hoverIccItemIndex != newHoverIccIndex || 
        m_hoverFormatItemIndex != newHoverFormatIndex ||
        m_qualitySliderSubPart != qualitySubPart) {
        m_hoverState = newState;
        m_hoverIccItemIndex = newHoverIccIndex;
        m_hoverFormatItemIndex = newHoverFormatIndex;
        m_qualitySliderSubPart = qualitySubPart;
        RequestRepaint(PaintLayer::All);
    }

    return hitInsidePanel || hitPopup;
}

bool ExportPanel::OnMouseWheel(short delta) {
    if (!m_isVisible) return false;

    POINT pt; GetCursorPos(&pt);
    if (m_hwnd) ScreenToClient(m_hwnd, &pt);

    RECT rc; if (m_hwnd) GetClientRect(m_hwnd, &rc); else { rc.right = 1920; rc.bottom = 1080; }
    PanelLayout layout = ComputeLayout((float)(rc.right - rc.left), (float)(rc.bottom - rc.top));

    // Allow scrolling if cursor is inside panel
    if ((float)pt.x >= layout.panelRect.left && (float)pt.x <= layout.panelRect.right &&
        (float)pt.y >= layout.panelRect.top && (float)pt.y <= layout.panelRect.bottom) {
        
        if (layout.showQualitySlider) {
            int step = (delta > 0) ? 1 : -1;
            int oldQ = m_jpegQuality;
            m_jpegQuality = std::clamp(m_jpegQuality + step, 1, 100);
            if (m_jpegQuality != oldQ) {
                TriggerAsyncEstimate();
                RequestRepaint(PaintLayer::All);
            }
            return true;
        }
    }
    return false;
}

bool ExportPanel::OnKeyDown(WPARAM wParam) {
    if (!m_isVisible) return false;

    if (wParam == VK_ESCAPE) {
        if (m_focusedState != HoverState::None) {
            m_focusedState = HoverState::None;
            m_inputStarted = false;
            ::KillTimer(m_hwnd, 991);
        } else {
            m_pendingAction = PendingAction::None;
            Hide();
            ::RequestRepaint(PaintLayer::All);
        }
        RequestRepaint(PaintLayer::All);
        return true;
    }

    if (m_focusedState != HoverState::WidthCapsule && 
        m_focusedState != HoverState::HeightCapsule &&
        m_focusedState != HoverState::QualityInput) return false;

    if (wParam == VK_BACK) {
        if (m_inputLen > 0) {
            m_inputLen--;
            m_inputBuf[m_inputLen] = L'\0';
            ApplyInput();
            TriggerAsyncEstimate();
            RequestRepaint(PaintLayer::All);
        }
        return true;
    } else if (wParam == VK_RETURN) {
        m_focusedState = HoverState::None;
        m_inputStarted = false;
        ::KillTimer(m_hwnd, 991);
        RequestRepaint(PaintLayer::All);
        return true;
    }

    return false;
}

bool ExportPanel::OnChar(WPARAM wParam) {
    if (!m_isVisible || (m_focusedState != HoverState::WidthCapsule && 
                         m_focusedState != HoverState::HeightCapsule &&
                         m_focusedState != HoverState::QualityInput)) return false;

    wchar_t c = (wchar_t)wParam;
    if (c >= L'0' && c <= L'9') {
        if (m_inputStarted) {
            m_inputBuf[0] = c;
            m_inputBuf[1] = L'\0';
            m_inputLen = 1;
            m_inputStarted = false;
        } else if (m_inputLen < 15) {
            m_inputBuf[m_inputLen++] = c;
            m_inputBuf[m_inputLen] = L'\0';
        }
        ApplyInput();
        TriggerAsyncEstimate();
        RequestRepaint(PaintLayer::All);
        return true;
    }
    return false;
}

void ExportPanel::ApplyInput() {
    int val = 0;
    char narrowBuf[16] = {};
    for (int i = 0; i < m_inputLen && i < 15; ++i) {
        narrowBuf[i] = (char)m_inputBuf[i];
    }
    auto result = std::from_chars(narrowBuf, narrowBuf + m_inputLen, val);
    if (result.ec != std::errc() || val <= 0) val = 1;

    if (m_focusedState == HoverState::WidthCapsule) {
        m_targetWidth = val;
        if (m_lockAspectRatio && m_cropWidth > 0) {
            m_targetHeight = (int)std::round((float)m_targetWidth * m_cropHeight / m_cropWidth);
        }
    } else if (m_focusedState == HoverState::HeightCapsule) {
        m_targetHeight = val;
        if (m_lockAspectRatio && m_cropHeight > 0) {
            m_targetWidth = (int)std::round((float)m_targetHeight * m_cropWidth / m_cropHeight);
        }
    } else if (m_focusedState == HoverState::QualityInput) {
        m_jpegQuality = std::clamp(val, 1, 100);
    }
}

void ExportPanel::CommitSave(bool overwrite) {
  if (m_isExporting.load())
    return; // Reject double-click while export in progress

  ++m_estimateGeneration; // Cancel any running background estimate so real save
                          // gets 100% CPU & IO

  auto& targetPane = GetPaneContext(m_targetSlot);

  // [QVX-SR / AI] Extract in-memory source frame BEFORE ReleaseImageResources() destroys resources
  std::shared_ptr<RawImageFrame> capturedFrame = nullptr;
  bool isSrExtracted = false;

  if (m_exportSr && m_hasSrBitmap) {
      capturedFrame = std::make_shared<RawImageFrame>();
      HRESULT hrExtract = E_FAIL;
      if (g_pRenderEngine) {
          if (targetPane.resource.promotedSrTexture) {
              hrExtract = g_pRenderEngine->ExtractTexturePixels(targetPane.resource.promotedSrTexture.Get(), capturedFrame.get());
          } else if (targetPane.resource.promotedSrBitmap) {
              hrExtract = g_pRenderEngine->ExtractBitmapPixels(targetPane.resource.promotedSrBitmap.Get(), capturedFrame.get());
          }
      }
      if (SUCCEEDED(hrExtract) && capturedFrame->pixels && capturedFrame->width > 0) {
          isSrExtracted = true;
      } else {
          capturedFrame.reset(); // Extraction failed; fall back to normal path
      }
  }

  if (!capturedFrame) {
      if (m_customSourceFrame && m_customSourceFrame->pixels && m_customSourceFrame->width > 0) {
          capturedFrame = m_customSourceFrame;
      } else if (targetPane.editState.HasModifiedFrame && targetPane.currentFrame && targetPane.currentFrame->pixels && targetPane.currentFrame->width > 0) {
          capturedFrame = targetPane.currentFrame;
      } else if (targetPane.editState.HasModifiedFrame && targetPane.resource.bitmap) {
          capturedFrame = std::make_shared<RawImageFrame>();
          if (!(g_pRenderEngine && SUCCEEDED(g_pRenderEngine->ExtractBitmapPixels(targetPane.resource.bitmap.Get(), capturedFrame.get())) && capturedFrame->pixels)) {
              capturedFrame.reset();
          }
      }
  }

  // Release image locks and clear engine caches BEFORE export thread runs
  ::ReleaseImageResources();
  if (g_imageEngine && !m_originalPath.empty()) {
      g_imageEngine->InvalidateCache(m_originalPath);
  }

  ExportOptions opts;
  opts.InputPath = m_originalPath;
  CalculateNetTransform(opts.Rotation, opts.FlipH, opts.FlipV);

  float srScale = isSrExtracted ? m_srScale : 1.0f;

  if (g_cropState.IsActive) {
    opts.CropX = (int)std::round(g_cropState.CropLeft * srScale);
    opts.CropY = (int)std::round(g_cropState.CropTop * srScale);
    opts.CropWidth = (int)std::round((g_cropState.CropRight - g_cropState.CropLeft) * srScale);
    opts.CropHeight = (int)std::round((g_cropState.CropBottom - g_cropState.CropTop) * srScale);
  } else if (targetPane.editState.HasCrop) {
    opts.CropX = (int)std::round(targetPane.editState.CropLeft * srScale);
    opts.CropY = (int)std::round(targetPane.editState.CropTop * srScale);
    opts.CropWidth = (int)std::round((targetPane.editState.CropRight - targetPane.editState.CropLeft) * srScale);
    opts.CropHeight = (int)std::round((targetPane.editState.CropBottom - targetPane.editState.CropTop) * srScale);
  } else {
    opts.CropX = 0;
    opts.CropY = 0;
    opts.CropWidth = 0;
    opts.CropHeight = 0;
  }

  // Apply captured in-memory frame (AI generated frame or SR frame)
  if (capturedFrame && capturedFrame->pixels && capturedFrame->width > 0) {
      opts.SourceFrame = capturedFrame;
      
      // Calculate true visual dimensions of the captured frame after rotation
      bool isRot90 = (opts.Rotation == 90 || opts.Rotation == 270);
      int frameVisualW = isRot90 ? (int)capturedFrame->height : (int)capturedFrame->width;
      int frameVisualH = isRot90 ? (int)capturedFrame->width : (int)capturedFrame->height;

      int expectedVisualW = (opts.CropWidth > 0) ? opts.CropWidth : frameVisualW;
      int expectedVisualH = (opts.CropHeight > 0) ? opts.CropHeight : frameVisualH;

      if (m_targetWidth == expectedVisualW && m_targetHeight == expectedVisualH) {
          opts.TargetWidth = 0;
          opts.TargetHeight = 0;
      } else {
          opts.TargetWidth = m_targetWidth;
          opts.TargetHeight = m_targetHeight;
      }
  } else {
      if (m_targetWidth == m_cropWidth && m_targetHeight == m_cropHeight) {
          opts.TargetWidth = 0;
          opts.TargetHeight = 0;
      } else {
          opts.TargetWidth = m_targetWidth;
          opts.TargetHeight = m_targetHeight;
      }
  }

  opts.JpegQuality = m_jpegQuality;
  opts.Lossless = m_isLossless;
  opts.PreserveMetadata = m_preserveMetadata;

    if (m_embedIcc && m_selectedIccIndex >= 0 && m_selectedIccIndex < (int)m_iccProfiles.size()) {
        const auto& item = m_iccProfiles[m_selectedIccIndex];
        opts.EmbedIcc = true;
        opts.IccProfilePath = item.filePath;
        opts.CustomIccData = item.iccData;
    } else {
        opts.EmbedIcc = false;
    }

    // Resolve output path on UI thread (Save As dialog is modal and requires
    // message pump)
    std::wstring savePath;
    if (overwrite) {
      savePath = m_originalPath;
      opts.OutputPath = m_originalPath;
    } else {
        OPENFILENAMEW ofn = {};
        wchar_t szFile[MAX_PATH] = {0};

        if (!m_originalPath.empty()) {
            const wchar_t* pFileName = PathFindFileNameW(m_originalPath.c_str());
            if (pFileName && *pFileName) {
                wcscpy_s(szFile, pFileName);
                PathRemoveExtensionW(szFile);
                if (!m_availableFormats.empty() && m_selectedFormatIndex >= 0 && m_selectedFormatIndex < (int)m_availableFormats.size()) {
                    wcscat_s(szFile, m_availableFormats[m_selectedFormatIndex].Ext.c_str());
                } else {
                    wcscat_s(szFile, L".jpg");
                }
            }
        }

        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = m_hwnd;
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = sizeof(szFile) / sizeof(wchar_t);

        std::wstring filterStr;
        if (!m_availableFormats.empty() && m_selectedFormatIndex >= 0 && m_selectedFormatIndex < (int)m_availableFormats.size()) {
            const auto& sel = m_availableFormats[m_selectedFormatIndex];
            filterStr += AppStrings::ExportFormat(sel.DisplayName);
            filterStr.append(L"\0*", 2).append(sel.Ext).push_back(L'\0');
            ofn.lpstrDefExt = sel.Ext.c_str() + 1;
        }

        for (const auto& fmt : m_availableFormats) {
            filterStr += AppStrings::ExportFormat(fmt.DisplayName);
            filterStr.append(L"\0*", 2).append(fmt.Ext).push_back(L'\0');
        }
        filterStr += AppStrings::ZhCN(L"All Files", L"所有文件");
        filterStr.append(L"\0*.*\0\0", 6);

        std::vector<wchar_t> filterBuf(filterStr.begin(), filterStr.end());
        filterBuf.push_back(L'\0');

        ofn.lpstrFilter = filterBuf.data();
        ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT;

        if (!GetSaveFileNameW(&ofn)) {
          return; // User cancelled Save As dialog
        }
        savePath = szFile;
        opts.OutputPath = szFile;
    }

    // Enter "exporting" state — UI shows "Saving..." and buttons are disabled
    m_isExporting.store(true);
    m_exportSavePath = savePath;
    m_exportTempPath.clear();

    // Track .tmp path for cleanup if Export creates one (overwrite mode)
    if (!opts.InputPath.empty() &&
        _wcsicmp(opts.OutputPath.c_str(), opts.InputPath.c_str()) == 0) {
      m_exportTempPath = opts.OutputPath + L".tmp";
    }

    m_estimatedSizeStr =
        AppStrings::g.Dialog_SizeEstimating; // Reuse as "Saving..." indicator
    RequestRepaint(PaintLayer::All);

    // Dispatch export to background worker thread
    HWND hwnd = m_hwnd;
    m_exportThread =
        std::jthread([opts = std::move(opts), savePath, hwnd](std::stop_token) {
          // COM must be initialized per-thread for WIC
          CoInitializeEx(nullptr, COINIT_MULTITHREADED);

          auto res = ImageExporter::Export(opts);
          bool ok = res.has_value();
          std::wstring err = ok ? L"" : res.error();

          CoUninitialize();

          // Heap-allocate result for cross-thread PostMessage (main thread
          // takes ownership)
          auto *r = new ExportPanel::ExportResult{ok, std::move(err), savePath};
          if (!PostMessageW(hwnd, WM_APP_EXPORT_DONE, 0,
                            reinterpret_cast<LPARAM>(r))) {
            delete r;
          }
        });
}

void ExportPanel::OnExportDone(bool success, const std::wstring &errorMsg,
                               const std::wstring &savePath) {
  // Join the export thread (it already finished, join is instant)
  if (m_exportThread.joinable()) {
    m_exportThread.join();
  }

  m_isExporting.store(false);
  m_exportTempPath.clear();

  if (success) {
    auto &primaryPane = GetPaneContext(PaneSlot::Primary);
    Hide();
    TryExitCropMode(m_hwnd, true);
    primaryPane.editState.IsDirty = false;
    primaryPane.editState.HasCrop = false;
    primaryPane.editState.HasModifiedFrame = false;
    primaryPane.editState.PendingTransforms.clear();
    primaryPane.editState.TotalRotation = 0;
    primaryPane.editState.FlippedH = false;
    primaryPane.editState.FlippedV = false;
    primaryPane.metadata.ExifOrientation = 1;
    primaryPane.view.ExifOrientation = 1;

    if (g_imageEngine) {
      g_imageEngine->InvalidateCache(savePath);
    }
    primaryPane.editState.HasCrop = false;

    bool isOverwrite = (!m_originalPath.empty() && _wcsicmp(savePath.c_str(), m_originalPath.c_str()) == 0);

    if (IsCompareModeActive()) {
        if (isOverwrite) {
            // Overwriting the original replaces the file -> exit compare mode to view single image
            if (AppContext::GetInstance().CompareCtrl) {
                AppContext::GetInstance().CompareCtrl->ExitMode(m_hwnd);
            }
        } else {
            // Save As creates a new file -> KEEP compare mode active (Left = original, Right = new SR image)
            GetPaneContext(PaneSlot::Left).view.Zoom = 1.0f;
            GetPaneContext(PaneSlot::Left).view.PanX = 0.0f;
            GetPaneContext(PaneSlot::Left).view.PanY = 0.0f;
            primaryPane.view.Zoom = 1.0f;
            primaryPane.view.PanX = 0.0f;
            primaryPane.view.PanY = 0.0f;
            if (AppContext::GetInstance().CompareCtrl) {
                AppContext::GetInstance().CompareCtrl->MarkDirty();
            }
        }
    }

    if (!savePath.empty()) {
      primaryPane.path = savePath;
      ::ReloadCurrentImage(m_hwnd);
    }
    ::RequestRepaint(PaintLayer::All);
    ExecutePendingAction();
  } else {
    // Export failed — show error, remain on ExportPanel for retry
    m_estimatedSizeStr = AppStrings::ZhCN(L"Size: Error", L"大小：估算失败");
    MessageBoxW(m_hwnd, AppStrings::ExportError(errorMsg.c_str()), AppStrings::ZhCN(L"Export Error", L"导出出错"),
                MB_OK | MB_ICONERROR);
    TriggerAsyncEstimate(); // Re-estimate for retry
    RequestRepaint(PaintLayer::All);
  }
}

void ExportPanel::ForceAbortExport() {
  if (!m_isExporting.load())
    return;

  // Detach the export thread — it will be killed by OS process teardown.
  // WIC WriteSource is not interruptible, so we can't cancel mid-write.
  if (m_exportThread.joinable()) {
    m_exportThread.detach();
  }

  // Clean up .tmp file if one was created (original file is always safe)
  if (!m_exportTempPath.empty()) {
    DeleteFileW(m_exportTempPath.c_str());
    m_exportTempPath.clear();
  }

  m_isExporting.store(false);
}

void ExportPanel::Render(ID2D1DeviceContext* dc, float width, float height, IDWriteTextFormat* textFormat, IDWriteFactory* dwriteFactory) {
    if (!m_isVisible || !dc) return;
    m_dwriteFactory = dwriteFactory;

    m_uiScale = g_uiScale;
    float s = m_uiScale;

    PanelLayout layout = ComputeLayout(width, height);
    m_panelRect = layout.panelRect;

    bool isLight = IsLightThemeActive();

    // 1. Modal Dimmer Background Overlay (Same as DialogController)
    ComPtr<ID2D1SolidColorBrush> pDimmerBrush;
    D2D1_COLOR_F dimmerClr = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 0.4f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.4f);
    dc->CreateSolidColorBrush(dimmerClr, &pDimmerBrush);
    dc->FillRectangle(D2D1::RectF(0, 0, width, height), pDimmerBrush.Get());

    // 2. Shared GeekGlass Panel Engine ("Dialog_Main") & Material Boost
    bool useGlass = g_uiRenderer && g_uiRenderer->GetBackgroundCommandList();
    if (useGlass) {
        auto& geekGlass = g_uiRenderer->GetGlassEngine("Dialog_Main");
        geekGlass.InitializeResources(dc);
        QuickView::UI::GeekGlass::GeekGlassConfig config;
        config.theme = isLight ? QuickView::UI::GeekGlass::ThemeMode::Light : QuickView::UI::GeekGlass::ThemeMode::Dark;
        config.panelBounds = m_panelRect;
        config.cornerRadius = 10.0f * s;
        config.enableGeekGlass = g_config.EnableGeekGlass;
        config.shadowOpacity = g_config.GlassShadowOpacity;
        config.blurStandardDeviation = g_config.GlassBlurSigma * s;
        config.opacity = g_config.GlassModalsOpacity / 100.0f;
        config.tintProfile = g_config.GlassTintProfile;
        config.customTintColor = D2D1::ColorF(g_config.GlassCustomTintR, g_config.GlassCustomTintG, g_config.GlassCustomTintB, g_config.GlassTintAlpha);
        config.tintAlpha = g_config.GlassTintAlpha;
        config.specularOpacity = g_config.GlassSpecularOpacity;
        config.pBackgroundCommandList = g_uiRenderer->GetBackgroundCommandList();
        config.backgroundTransform = g_compEngine ? g_compEngine->GetScreenTransform() : D2D1::Matrix3x2F::Identity();
        
        geekGlass.DrawGeekGlassPanel(dc, config);

        float masterOpacity = g_config.GlassModalsOpacity / 100.0f;
        ComPtr<ID2D1SolidColorBrush> materialBrush;
        D2D1_COLOR_F fillerColor = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
        dc->CreateSolidColorBrush(fillerColor, &materialBrush);
        if (materialBrush) {
            materialBrush->SetOpacity(masterOpacity);
            dc->FillRoundedRectangle(D2D1::RoundedRect(m_panelRect, 10.0f * s, 10.0f * s), materialBrush.Get());
        }

        geekGlass.DrawGeekGlassToppings(dc, config);
    } else {
        ComPtr<ID2D1SolidColorBrush> pBgBrush;
        D2D1_COLOR_F bgClr = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f);
        dc->CreateSolidColorBrush(D2D1::ColorF(bgClr.r, bgClr.g, bgClr.b, g_config.GlassModalsOpacity / 100.0f), &pBgBrush);
        dc->FillRoundedRectangle(D2D1::RoundedRect(m_panelRect, 10.0f * s, 10.0f * s), pBgBrush.Get());
    }

    // 3. Accent Color Border Outline
    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    D2D1_COLOR_F accentClr = tp.accentFill;
    ComPtr<ID2D1SolidColorBrush> pBorderBrush;
    dc->CreateSolidColorBrush(accentClr, &pBorderBrush);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(m_panelRect, 10.0f * s, 10.0f * s), pBorderBrush.Get(), 2.0f * s);

    // 4. Panel Title (Bold & Larger Font)
    float curY = m_panelRect.top + 20.0f * s;
    std::wstring titleText;
    if (m_exportMode == ExportMode::UnsavedLeave) {
        titleText = AppStrings::g.Dialog_CropUnsavedTitle;
    } else if (!m_isModified) {
        titleText = AppStrings::g.Dialog_SaveAsTitle;
    } else {
        titleText = AppStrings::g.Dialog_ExportTitle;
    }

    if (textFormat) {
        ComPtr<ID2D1SolidColorBrush> titleBrush;
        dc->CreateSolidColorBrush(isLight ? D2D1::ColorF(0.12f, 0.12f, 0.15f, 1.0f) : D2D1::ColorF(0.95f, 0.95f, 0.98f, 1.0f), &titleBrush);
        D2D1_RECT_F titleRect = { m_panelRect.left + 28.0f*s, curY, m_panelRect.right - 28.0f*s, curY + 26.0f*s };
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        dc->DrawText(titleText.c_str(), (UINT32)titleText.length(), textFormat, titleRect, titleBrush.Get());
    }

    QuickView::UI::WidgetPalette widgetPal = {};
    widgetPal.accent = accentClr;
    widgetPal.controlBg = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f);
    widgetPal.border = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.15f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f);
    widgetPal.text = isLight ? D2D1::ColorF(0.12f, 0.12f, 0.15f) : D2D1::ColorF(0.95f, 0.95f, 0.98f);
    widgetPal.textDim = isLight ? D2D1::ColorF(0.35f, 0.35f, 0.40f) : D2D1::ColorF(0.75f, 0.75f, 0.80f);
    widgetPal.white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    widgetPal.onAccentText = tp.onAccentText;

    // 5. Width & Height Capsules + Reset Buttons ([↺] [W] [🔒] [H] [↺])
    QuickView::UI::GeekWidgets::DrawResetButton(dc, layout.widthResetRect, m_hoverState == HoverState::WidthResetBtn, textFormat, s, widgetPal);

    DrawCapsule(dc, layout.widthRect, AppStrings::ZhCN(L"W", L"宽"),
        (m_focusedState == HoverState::WidthCapsule) ? m_inputBuf : std::to_wstring(m_targetWidth), 
        HoverState::WidthCapsule, textFormat);

    // Lock button: Pure vector lock icon
    {
        bool isLockHovered = (m_hoverState == HoverState::LockBtn);
        ComPtr<ID2D1SolidColorBrush> lockIconBrush;
        D2D1_COLOR_F lockClr = m_lockAspectRatio ? accentClr : 
            (isLockHovered ? (isLight ? D2D1::ColorF(0.1f, 0.1f, 0.1f, 1.0f) : D2D1::ColorF(0.9f, 0.9f, 0.9f, 1.0f))
                           : (isLight ? D2D1::ColorF(0.4f, 0.4f, 0.45f, 0.9f) : D2D1::ColorF(0.65f, 0.65f, 0.70f, 0.9f)));
        dc->CreateSolidColorBrush(lockClr, &lockIconBrush);

        QuickView::UI::GeekWidgets::DrawLockIcon(dc, layout.lockRect, m_lockAspectRatio, lockIconBrush.Get(), s);
    }

    DrawCapsule(dc, layout.heightRect, AppStrings::ZhCN(L"H", L"高"),
        (m_focusedState == HoverState::HeightCapsule) ? m_inputBuf : std::to_wstring(m_targetHeight), 
        HoverState::HeightCapsule, textFormat);

    QuickView::UI::GeekWidgets::DrawResetButton(dc, layout.heightResetRect, m_hoverState == HoverState::HeightResetBtn, textFormat, s, widgetPal);

    // 6. Format Selection Dropdown
    DrawFormatDropdown(dc, layout.formatDropdownRect, layout, textFormat);

    // 6.2 Lossless Checkbox (Conditional)
    if (layout.showLosslessCheckbox) {
        DrawCheckbox(dc, layout.losslessCheckboxRect, AppStrings::ZhCN(L"Save Lossless", L"无损保存"), m_isLossless, HoverState::LosslessCheckbox, textFormat);
    }

    // 6.5 Quality Slider (Conditional)
    if (layout.showQualitySlider) {
        DrawQualitySlider(dc, layout.qualityRect, layout.qualityTrackRect, textFormat);
    }

    // 6.8 Super-Resolution Checkbox (Conditional)
    if (layout.showSrCheckbox) {
        DrawCheckbox(dc, layout.srCheckboxRect, AppStrings::g.Export_Checkbox_SuperResolution, m_exportSr, HoverState::SrCheckbox, textFormat);
    }

    // 7. Preserve EXIF Checkbox & Embed ICC Checkbox & ICC Dropdown & Size
    DrawCheckbox(dc, layout.preserveMetadataCheckboxRect, L"EXIF", m_preserveMetadata, HoverState::PreserveMetadataCheckbox, textFormat);
    DrawCheckbox(dc, layout.checkboxRect, AppStrings::g.Dialog_EmbedICC,
                 m_embedIcc, HoverState::EmbedIccCheckbox, textFormat);

    ComPtr<ID2D1SolidColorBrush> dimTextBrush;
    dc->CreateSolidColorBrush(isLight ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.75f, 0.75f, 0.80f, 1.0f), &dimTextBrush);
    if (textFormat) {
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        dc->DrawText(m_estimatedSizeStr.c_str(), (UINT32)m_estimatedSizeStr.length(), textFormat, layout.sizeRect, dimTextBrush.Get());
    }

    // 8. Bottom Action Buttons
    D2D1_COLOR_F primaryBtnColor = accentClr;
    D2D1_COLOR_F overwriteBtnColor = isLight ? D2D1::ColorF(0.16f, 0.58f, 0.32f, 1.0f) : D2D1::ColorF(0.20f, 0.65f, 0.36f, 1.0f);
    D2D1_COLOR_F discardBtnColor = isLight ? D2D1::ColorF(0.80f, 0.20f, 0.20f, 1.0f) : D2D1::ColorF(0.85f, 0.25f, 0.25f, 1.0f);
    D2D1_COLOR_F secondaryBtnColor = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f);

    if (layout.overwriteRect.right > layout.overwriteRect.left) {
        DrawButton(dc, layout.overwriteRect, AppStrings::g.Dialog_ButtonOverwrite, HoverState::OverwriteBtn, overwriteBtnColor, textFormat);
    }
    if (layout.saveAsRect.right > layout.saveAsRect.left) {
        DrawButton(dc, layout.saveAsRect, AppStrings::g.Dialog_ButtonSaveAs, HoverState::SaveAsBtn, primaryBtnColor, textFormat);
    }
    if (layout.cancelRect.right > layout.cancelRect.left) {
        DrawButton(dc, layout.cancelRect, AppStrings::g.Dialog_Cancel, HoverState::CancelBtn, secondaryBtnColor, textFormat);
    }
    if (layout.discardRect.right > layout.discardRect.left) {
        DrawButton(dc, layout.discardRect, AppStrings::g.Dialog_ButtonDiscard, HoverState::DiscardBtn, discardBtnColor, textFormat);
    }

    // 9. Floating Dropdown Popups (Render active popup LAST for topmost Z-order)
    if (m_iccDropdownOpen) {
        DrawFormatDropdown(dc, layout.formatDropdownRect, layout, textFormat);
        DrawIccDropdown(dc, layout.iccDropdownRect, layout, textFormat);
    } else {
        DrawIccDropdown(dc, layout.iccDropdownRect, layout, textFormat);
        DrawFormatDropdown(dc, layout.formatDropdownRect, layout, textFormat);
    }

    if (textFormat) {
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
}

void ExportPanel::DrawCapsule(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, [[maybe_unused]] const std::wstring& label, const std::wstring& value, HoverState id, IDWriteTextFormat* textFormat) {
    if (!dc) return;
    float s = m_uiScale;
    bool isHovered = (m_hoverState == id);
    bool isFocused = (m_focusedState == id);
    bool isLight = IsLightThemeActive();

    D2D1_COLOR_F accentClr = QuickView::UI::Theme::GetThemePalette().accentFill;

    float pillRadius = (rect.bottom - rect.top) * 0.5f;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(isLight ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f) : D2D1::ColorF(0.12f, 0.12f, 0.14f, 1.0f), &brush))) return;

    // 1. Background Fill
    dc->FillRoundedRectangle(D2D1::RoundedRect(rect, pillRadius, pillRadius), brush.Get());

    // 2. Border
    if (isFocused) {
        brush->SetColor(accentClr);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(rect, pillRadius, pillRadius), brush.Get(), 1.5f * s);
    } else if (isHovered) {
        brush->SetColor(isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.40f) : D2D1::ColorF(0.6f, 0.6f, 0.6f, 1.0f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(rect, pillRadius, pillRadius), brush.Get(), 1.0f * s);
    } else {
        brush->SetColor(isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.20f) : D2D1::ColorF(0.35f, 0.35f, 0.35f, 1.0f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(rect, pillRadius, pillRadius), brush.Get(), 1.0f * s);
    }

    // 3. Value Text
    if (textFormat) {
        wchar_t displayBuf[32];
        if (isFocused && ((GetTickCount64() / 500) % 2 == 0)) {
            swprintf_s(displayBuf, L"%s|", value.c_str());
        } else {
            swprintf_s(displayBuf, L"%s", value.c_str());
        }
        brush->SetColor(isLight ? D2D1::ColorF(0.12f, 0.12f, 0.15f) : D2D1::ColorF(0.95f, 0.95f, 0.98f));
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        dc->DrawText(displayBuf, static_cast<UINT32>(wcslen(displayBuf)), textFormat, rect, brush.Get());
    }
}

namespace {
void DrawDropdownPopupInternal(
    ID2D1DeviceContext* dc,
    const D2D1_RECT_F& popupRect,
    float popupY,
    float itemH,
    int visibleCount,
    int selectedIndex,
    int hoverIndex,
    const std::vector<std::wstring>& itemNames,
    float s,
    bool isLight,
    IDWriteTextFormat* textFormat) {
    if (!dc || visibleCount <= 0) return;

    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(isLight ? D2D1::ColorF(0.98f, 0.98f, 1.0f, 0.98f) : D2D1::ColorF(0.12f, 0.12f, 0.15f, 0.98f), &brush))) return;

    // Background & Border
    dc->FillRoundedRectangle(D2D1::RoundedRect(popupRect, 6.0f * s, 6.0f * s), brush.Get());
    brush->SetColor(isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.20f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(popupRect, 6.0f * s, 6.0f * s), brush.Get(), 1.0f * s);

    if (textFormat) {
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    for (int i = 0; i < visibleCount && i < static_cast<int>(itemNames.size()); ++i) {
        D2D1_RECT_F itemRect = { popupRect.left + 2.0f * s, popupY + i * itemH, popupRect.right - 2.0f * s, popupY + (i + 1) * itemH };

        if (i == hoverIndex) {
            brush->SetColor(D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, isLight ? 0.18f : 0.35f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(itemRect, 4.0f * s, 4.0f * s), brush.Get());
        } else if (i == selectedIndex) {
            brush->SetColor(D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, isLight ? 0.08f : 0.18f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(itemRect, 4.0f * s, 4.0f * s), brush.Get());
        }

        if (textFormat) {
            D2D1_RECT_F textRect = { itemRect.left + 8.0f * s, itemRect.top, itemRect.right - 4.0f * s, itemRect.bottom };
            wchar_t itemBuf[128];
            if (i == selectedIndex) {
                swprintf_s(itemBuf, L"✓ %s", itemNames[i].c_str());
            } else {
                swprintf_s(itemBuf, L"%s", itemNames[i].c_str());
            }
            brush->SetColor(isLight ? D2D1::ColorF(0.15f, 0.15f, 0.18f, 1.0f) : D2D1::ColorF(0.88f, 0.88f, 0.92f, 1.0f));
            dc->DrawText(itemBuf, static_cast<UINT32>(wcslen(itemBuf)), textFormat, textRect, brush.Get());
        }
    }
}
} // namespace

void ExportPanel::DrawFormatDropdown(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, const PanelLayout& layout, IDWriteTextFormat* textFormat) {
    if (!dc) return;
    float s = m_uiScale;
    bool isLight = IsLightThemeActive();

    // 1. Draw Closed Dropdown Pill using GeekWidgets
    std::wstring label = AppStrings::ZhCN(L"JPEG Image (*.jpg)", L"JPEG 图像 (*.jpg)");
    if (m_selectedFormatIndex >= 0 && m_selectedFormatIndex < (int)m_availableFormats.size()) {
        label = AppStrings::ExportFormat(m_availableFormats[m_selectedFormatIndex].DisplayName);
    }

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    QuickView::UI::WidgetPalette pal = {};
    pal.accent = tp.accentFill;
    pal.onAccentText = tp.onAccentText;
    pal.controlBg = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f);
    pal.border = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f);
    pal.text = isLight ? D2D1::ColorF(0.15f, 0.15f, 0.18f, 1.0f) : D2D1::ColorF(0.88f, 0.88f, 0.92f, 1.0f);
    pal.textDim = isLight ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.75f, 0.75f, 0.80f, 1.0f);

    QuickView::UI::GeekWidgets::DrawPillComboBox(
        dc, rect, label, m_formatDropdownOpen, (m_hoverState == HoverState::FormatDropdownBtn), false,
        textFormat, s, pal, m_dwriteFactory);

    // 2. Draw Floating Popup if Opened
    if (m_formatDropdownOpen && !m_availableFormats.empty()) {
        std::vector<std::wstring> names;
        names.reserve(layout.visibleFormatCount);
        for (int i = 0; i < layout.visibleFormatCount && i < static_cast<int>(m_availableFormats.size()); ++i) {
            names.push_back(AppStrings::ExportFormat(m_availableFormats[i].DisplayName));
        }
        int hoverIdx = (m_hoverState == HoverState::FormatDropdownItem) ? m_hoverFormatItemIndex : -1;
        DrawDropdownPopupInternal(dc, layout.formatPopupRect, layout.formatPopupY, layout.formatItemH,
                                 layout.visibleFormatCount, m_selectedFormatIndex, hoverIdx, names, s, isLight, textFormat);
    }
}

void ExportPanel::DrawIccDropdown(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, const PanelLayout& layout, IDWriteTextFormat* textFormat) {
    if (!dc) return;
    float s = m_uiScale;
    bool isLight = IsLightThemeActive();

    // 1. Draw Closed Dropdown Pill using GeekWidgets
    std::wstring label = L"sRGB";
    if (m_selectedIccIndex >= 0 && m_selectedIccIndex < (int)m_iccProfiles.size()) {
        label = m_iccProfiles[m_selectedIccIndex].displayName;
    }

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    QuickView::UI::WidgetPalette pal = {};
    pal.accent = tp.accentFill;
    pal.onAccentText = tp.onAccentText;
    pal.controlBg = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f);
    pal.border = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f);
    pal.text = isLight ? D2D1::ColorF(0.15f, 0.15f, 0.18f, 1.0f) : D2D1::ColorF(0.88f, 0.88f, 0.92f, 1.0f);
    pal.textDim = isLight ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.75f, 0.75f, 0.80f, 1.0f);

    QuickView::UI::GeekWidgets::DrawPillComboBox(
        dc, rect, label, m_iccDropdownOpen, (m_hoverState == HoverState::IccDropdownBtn), false,
        textFormat, s, pal, m_dwriteFactory);

    // 2. Draw Floating Popup if Opened
    if (m_iccDropdownOpen && !m_iccProfiles.empty()) {
        std::vector<std::wstring> names;
        names.reserve(layout.visibleIccCount);
        for (int i = 0; i < layout.visibleIccCount && i < static_cast<int>(m_iccProfiles.size()); ++i) {
            names.push_back(m_iccProfiles[i].displayName);
        }
        int hoverIdx = (m_hoverState == HoverState::IccDropdownItem) ? m_hoverIccItemIndex : -1;
        DrawDropdownPopupInternal(dc, layout.iccPopupRect, layout.popupY, layout.itemH,
                                 layout.visibleIccCount, m_selectedIccIndex, hoverIdx, names, s, isLight, textFormat);
    }
}

void ExportPanel::DrawCheckbox(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, const std::wstring& label, bool checked, HoverState id, IDWriteTextFormat* textFormat) {
    float s = m_uiScale;
    bool isHovered = (m_hoverState == id);
    bool isLight = IsLightThemeActive();

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    QuickView::UI::WidgetPalette pal = {};
    pal.accent = tp.accentFill;
    pal.onAccentText = tp.onAccentText;
    pal.controlBg = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f);
    pal.border = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.35f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f);
    pal.text = isLight ? D2D1::ColorF(0.15f, 0.15f, 0.18f, 1.0f) : D2D1::ColorF(0.92f, 0.92f, 0.95f, 1.0f);
    pal.textDim = isLight ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.75f, 0.75f, 0.80f, 1.0f);
    pal.white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);

    QuickView::UI::GeekWidgets::DrawCircleCheckbox(
        dc, rect, label, checked, isHovered, false,
        textFormat, s, pal);
}

void ExportPanel::DrawButton(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, const std::wstring& text, HoverState id, D2D1_COLOR_F baseColor, IDWriteTextFormat* textFormat) {
    float s = m_uiScale;
    bool isHovered = (m_hoverState == id);
    bool isFocused = (m_focusedState == id);

    using namespace QuickView::UI;
    ButtonStyle style = (baseColor.a > 0.6f) ? ButtonStyle::Primary : ButtonStyle::Secondary;
    ButtonState state = (isHovered || isFocused) ? ButtonState::Hovered : ButtonState::Normal;

    WidgetPalette pal = {};
    pal.accent = baseColor;
    pal.onAccentText = QuickView::UI::Theme::ComputeOnAccentText(baseColor);
    pal.controlBg = baseColor;
    pal.border = IsLightThemeActive() ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.15f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f);
    pal.text = IsLightThemeActive() ? D2D1::ColorF(0.12f, 0.12f, 0.15f) : D2D1::ColorF(0.95f, 0.95f, 0.98f);
    pal.textDim = pal.text;
    pal.white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);

    GeekWidgets::DrawPillButton(dc, rect, text, style, state, textFormat, s, pal);
}

void ExportPanel::ExecutePendingAction() {
    PendingAction act = m_pendingAction;
    m_pendingAction = PendingAction::None;
    
    if (act == PendingAction::NavigateNext) {
        ::Navigate(m_hwnd, 1);
    } else if (act == PendingAction::NavigatePrev) {
        ::Navigate(m_hwnd, -1);
    } else if (act == PendingAction::ExitCropMode) {
        ::TryExitCropMode(m_hwnd, true);
    } else if (act == PendingAction::CloseApp) {
        ::PostMessage(m_hwnd, WM_CLOSE, 0, 0);
    }
}

void ExportPanel::DrawQualitySlider(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, const D2D1_RECT_F& trackRect, IDWriteTextFormat* textFormat) {
    (void)trackRect;
    if (rect.right <= rect.left || !dc) return;
    float s = m_uiScale;
    bool isLight = IsLightThemeActive();

    float fillRatio = (float)(m_jpegQuality - 1) / 99.0f;
    fillRatio = std::clamp(fillRatio, 0.0f, 1.0f);

    wchar_t dispBuf[32];
    bool isInputMode = (m_focusedState == HoverState::QualityInput);
    if (isInputMode) {
        uint64_t ms = GetTickCount64();
        bool showCaret = ((ms / 500) % 2 == 0);
        swprintf_s(dispBuf, L"%s%s", m_inputBuf, showCaret ? L"|" : L"");
    } else {
        swprintf_s(dispBuf, AppStrings::ZhCN(L"Quality: %d%%", L"质量：%d%%"), m_jpegQuality);
    }

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    QuickView::UI::WidgetPalette pal = {};
    pal.accent = tp.accentFill;
    pal.onAccentText = tp.onAccentText;
    pal.controlBg = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f);
    pal.border = isLight ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f);
    pal.text = isLight ? D2D1::ColorF(0.15f, 0.15f, 0.18f, 1.0f) : D2D1::ColorF(0.88f, 0.88f, 0.92f, 1.0f);
    pal.textDim = isLight ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.75f, 0.75f, 0.80f, 1.0f);
    pal.white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);

    bool isHovered = (m_hoverState == HoverState::QualitySlider || m_isDraggingQuality);

    QuickView::UI::GeekWidgets::DrawPillSlider(
        dc, rect, fillRatio, dispBuf,
        isHovered, m_qualitySliderSubPart, isInputMode, false, false,
        textFormat, s, pal);
}

} // namespace QuickView

