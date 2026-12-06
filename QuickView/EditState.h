#pragma once
#include "pch.h"
#include <string>
#include <cwchar>
#include <type_traits>
#include <vector>
#include <memory>
#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include "LosslessTransform.h" // For EditQuality enum
#include <d2d1.h>
#include "ImageTypes.h"
#include "ToolbarConfig.h"
#include "ContextMenuConfig.h"

// EditQuality enum definition moved to LosslessTransform.h

/// <summary>
/// Current edit state for non-destructive editing
/// </summary>

extern HCURSOR g_currentCursor;

// Dihedral Group D4 2D Rigid Transformation for precise EXIF & Edit composition
// Convention: Horizontal Flip (FlipH) FIRST, then Clockwise Rotation (Rotation).
// Under this convention:
//   EXIF 5 (Transpose: (x,y)->(y,x))      = FlipH then Rot270CW
//   EXIF 7 (Transverse: (x,y)->(H-y,W-x)) = FlipH then Rot90CW
// This matches GetVisualState(), GetEffectiveExifOrientation(), and LosslessTransform::TransformJPEG().
struct Transform2D {
    int Rotation = 0;   // 0, 90, 180, 270 CW
    bool FlipH = false; // Horizontal Flip applied BEFORE Rotation

    static constexpr Transform2D FromExif(int exifOrientation) {
        switch (exifOrientation) {
            case 1: return { 0,   false };
            case 2: return { 0,   true  };
            case 3: return { 180, false };
            case 4: return { 180, true  };
            case 5: return { 270, true  };
            case 6: return { 90,  false };
            case 7: return { 90,  true  };
            case 8: return { 270, false };
            default: return { 0,  false };
        }
    }

    static constexpr Transform2D Combine(Transform2D exif, Transform2D edit) {
        Transform2D result;
        if (!edit.FlipH) {
            result.Rotation = (exif.Rotation + edit.Rotation) % 360;
            result.FlipH = exif.FlipH;
        } else {
            result.Rotation = (edit.Rotation - exif.Rotation + 360) % 360;
            result.FlipH = !exif.FlipH;
        }
        return result;
    }

    // Converts FlipH-first (R_rot * F_H) plus optional post-rotation Visual FlipV
    // into WIC IWICBitmapFlipRotator order (Rotate first, then Flip).
    constexpr void ToRotateFirstParams(bool visualFlipV, int& outRotCW, bool& outFlipH, bool& outFlipV) const {
        const int r = ((Rotation % 360) + 360) % 360;
        if (FlipH && visualFlipV) {
            // F_V * R_r * F_H = R_{180 - r} (no flip)
            outRotCW = ((180 - r) % 360 + 360) % 360;
            outFlipH = false;
            outFlipV = false;
        } else if (FlipH) {
            // R_r * F_H = F_H * R_{-r}
            outRotCW = ((360 - r) % 360 + 360) % 360;
            outFlipH = true;
            outFlipV = false;
        } else {
            // R_r (followed by optional F_V)
            outRotCW = r;
            outFlipH = false;
            outFlipV = visualFlipV;
        }
    }
};

struct ImageDisplayMetrics {
    float imgDrawX = 0.0f;
    float imgDrawY = 0.0f;
    float totalScale = 1.0f;
    float visualW = 0.0f;
    float visualH = 0.0f;
    float winW = 0.0f;
    float winH = 0.0f;
    float effWinH = 0.0f;
    float galleryH = 0.0f;
    bool valid = false;
};

struct InitialWindowMetrics {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

inline float ComputeSmallImageUpscaleGuardThreshold(float uiScale) {
    const float safeScale = (uiScale > 0.0f) ? uiScale : 1.0f;
    return (std::max)(200.0f, 4.0f * 38.0f * safeScale);
}

inline bool ShouldGuardSmallImageUpscale(float imgW, float imgH, bool isVector, float uiScale) {
    const float threshold = ComputeSmallImageUpscaleGuardThreshold(uiScale);
    return !isVector && imgW < threshold && imgH < threshold;
}

inline InitialWindowMetrics ComputeInitialWindowMetrics(
    int imgWidth, int imgHeight, float initScale, const RECT& workArea,
    float windowMaxSizePercent, float windowMinSize) {
    InitialWindowMetrics metrics;

    float maxSizePercent = windowMaxSizePercent / 100.0f;
    if (maxSizePercent <= 0.0f) maxSizePercent = 0.9f;
    const int boundsW = workArea.right - workArea.left;
    const int boundsH = workArea.bottom - workArea.top;
    const int maxWinW = (std::max)(100, static_cast<int>(boundsW * maxSizePercent));
    const int maxWinH = (std::max)(100, static_cast<int>(boundsH * maxSizePercent));

    int windowW = (std::max)(1, imgWidth);
    int windowH = (std::max)(1, imgHeight);

    if (windowW > maxWinW || windowH > maxWinH) {
        const float ratio = (std::min)(
            static_cast<float>(maxWinW) / static_cast<float>(windowW),
            static_cast<float>(maxWinH) / static_cast<float>(windowH));
        windowW = (std::max)(1, static_cast<int>(windowW * ratio));
        windowH = (std::max)(1, static_cast<int>(windowH * ratio));
    }

    const float defaultMin = 4.0f * 38.0f * initScale;
    const float minLimit = (std::max)(defaultMin, windowMinSize);
    const int minW = static_cast<int>(std::lround(minLimit));
    const int minH = static_cast<int>(std::lround(minLimit));

    // Clamp each axis independently so thin strip images keep natural proportions.
    if (windowW < minW) windowW = minW;
    if (windowH < minH) windowH = minH;

    windowW = (std::min)(windowW, boundsW);
    windowH = (std::min)(windowH, boundsH);

    metrics.width = windowW;
    metrics.height = windowH;
    metrics.x = workArea.left + (boundsW - windowW) / 2;
    metrics.y = workArea.top + (boundsH - windowH) / 2;
    return metrics;
}

// Inverse-maps a rectangle in 1x visual (post-Flip*Rotate) space [0..visualW, 0..visualH]
// back to 1x physical (pre-Flip*Rotate) space [0..physSize.width, 0..physSize.height].
inline D2D1_RECT_F MapVisualRectToPhysicalRect(
    const D2D1_RECT_F& visualRect,
    const D2D1_SIZE_F& uncroppedPhysicalSize,
    int totalRotationCW,
    bool physicalFlipX,
    bool physicalFlipY) {
    const float physW = uncroppedPhysicalSize.width;
    const float physH = uncroppedPhysicalSize.height;
    if (physW <= 0.0f || physH <= 0.0f) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    int rot = ((totalRotationCW % 360) + 360) % 360;
    const bool swapped = (rot == 90 || rot == 270);
    const float visW = swapped ? physH : physW;
    const float visH = swapped ? physW : physH;

    const float fx = physicalFlipX ? -1.0f : 1.0f;
    const float fy = physicalFlipY ? -1.0f : 1.0f;

    auto mapPt = [&](float vx, float vy) -> D2D1_POINT_2F {
        const float dx = vx - visW * 0.5f;
        const float dy = vy - visH * 0.5f;
        float rx = dx;
        float ry = dy;
        switch (rot) {
            case 90:  rx = dy;  ry = -dx; break;
            case 180: rx = -dx; ry = -dy; break;
            case 270: rx = -dy; ry = dx;  break;
            default:  break;
        }
        return D2D1::Point2F(fx * rx + physW * 0.5f, fy * ry + physH * 0.5f);
    };

    const D2D1_POINT_2F p0 = mapPt(visualRect.left, visualRect.top);
    const D2D1_POINT_2F p1 = mapPt(visualRect.right, visualRect.bottom);
    const float l = std::clamp((std::min)(p0.x, p1.x), 0.0f, physW);
    const float t = std::clamp((std::min)(p0.y, p1.y), 0.0f, physH);
    const float r = std::clamp((std::max)(p0.x, p1.x), l, physW);
    const float b = std::clamp((std::max)(p0.y, p1.y), t, physH);
    return D2D1::RectF(l, t, r, b);
}


struct EditState {
    bool IsDirty = false;               // Has unsaved changes
    std::wstring TempFilePath;          // Temp file path
    std::wstring OriginalFilePath;      // Original file path
    EditQuality Quality = EditQuality::Lossless;
    int TotalRotation = 0;              // Cumulative rotation (0/90/180/270)
    bool FlippedH = false;              // Horizontal flip state
    bool FlippedV = false;              // Vertical flip state
    bool HasModifiedFrame = false;      // True when currentFrame holds an in-memory generated/modified image (e.g. AI action)
    
    // [Visual Rotation] Queue of pending operations to be applied on Save
    std::vector<TransformType> PendingTransforms;

    bool HasCrop = false;
    int CropLeft = 0;
    int CropTop = 0;
    int CropRight = 0;
    int CropBottom = 0;

    void Reset() {
        IsDirty = false;
        TempFilePath.clear();
        OriginalFilePath.clear(); // Fix: Clear original path on reset
        TotalRotation = 0;
        FlippedH = false;
        FlippedV = false;
        HasModifiedFrame = false;
        Quality = EditQuality::Lossless;
        PendingTransforms.clear();
        HasCrop = false;
        CropLeft = CropTop = CropRight = CropBottom = 0;
    }
    
    /// <summary>
    /// Get color for OSD based on edit quality
    /// </summary>
    D2D1_COLOR_F GetQualityColor() const {
        switch (Quality) {
            case EditQuality::Lossless:
            case EditQuality::LosslessReenc:
                return D2D1::ColorF(0.1f, 0.6f, 0.1f, 0.9f);  // Green
            case EditQuality::EdgeAdapted:
                return D2D1::ColorF(0.7f, 0.5f, 0.0f, 0.9f);  // Yellow/Orange
            case EditQuality::Lossy:
                return D2D1::ColorF(0.7f, 0.2f, 0.1f, 0.9f);  // Red
            default:
                return D2D1::ColorF(0.3f, 0.3f, 0.3f, 0.9f);  // Gray
        }
    }
    
    /// <summary>
    /// Get quality description for OSD
    /// </summary>
    const wchar_t* GetQualityText() const {
        switch (Quality) {
            case EditQuality::Lossless:      return L"Lossless";
            case EditQuality::LosslessReenc: return L"Re-encoded (Lossless)";
            case EditQuality::EdgeAdapted:   return L"Edge Adapted";
            case EditQuality::Lossy:         return L"Re-encoded";
            default:                         return L"";
        }
    }
};

enum class MouseAction {
    None, WindowDrag, PanImage, ExitApp, FitWindow
};

// ============================================================================
// Mouse Gesture & Input Action System
// ============================================================================
enum class MouseModifier : uint8_t {
    None = 0,
    Ctrl = 1,
    Shift = 2,
    Alt = 3,
    HoldLeft = 4,
    HoldRight = 5,
    HoldMiddle = 6,
    HoldXButton1 = 7,
    HoldXButton2 = 8,
    Count
};

namespace MouseModMask {
    constexpr uint8_t None       = 0;
    constexpr uint8_t Ctrl       = 1 << 0; // 1
    constexpr uint8_t Shift      = 1 << 1; // 2
    constexpr uint8_t Alt        = 1 << 2; // 4
    constexpr uint8_t HoldLeft   = 1 << 3; // 8
    constexpr uint8_t HoldRight  = 1 << 4; // 16
    constexpr uint8_t HoldMiddle = 1 << 5; // 32
    constexpr uint8_t HoldX1     = 1 << 6; // 64
    constexpr uint8_t HoldX2     = 1 << 7; // 128
    constexpr uint8_t HoldAnyMouseButton = HoldLeft | HoldRight | HoldMiddle | HoldX1 | HoldX2;
}

enum class MouseTrigger : uint8_t {
    LeftDrag = 0,
    MiddleDrag,
    RightDrag,
    LeftDblClick,
    MiddleClick,
    RightClick,
    XButton1Click,   // Mouse Back (Button 4)
    XButton2Click,   // Mouse Forward (Button 5)
    VerticalWheel,   // Standard Wheel
    HorizontalWheel, // Tilt / Thumb Wheel
    RightHoldWheel,  // Legacy compatibility -> normalized to HoldRight + VerticalWheel
    LeftClick,       // Left single click (used with modifiers, e.g., HoldRight + LeftClick)
    XButton1Drag,    // Mouse Back button drag
    XButton2Drag,    // Mouse Forward button drag
    LeftRightChord,  // Simultaneous Left + Right button press
    Count
};

enum class MouseActionTarget : int {
    None = 0,
    WindowDrag,          // Drag Window
    PanImage,            // Pan Image
    Zoom,                // Zoom (Drag or Wheel depending on trigger)
    ZoomDrag = Zoom,     // Backward compatibility alias
    ZoomWheel = Zoom,    // Backward compatibility alias
    ContextMenu,         // Show Context Menu
    ExitApp,             // Exit QuickView
    SmartZoom,           // Smart Zoom (Fit / 100%)
    Navigate,            // Navigate Next/Prev (Wheel or Button)
    NavWheel = Navigate, // Backward compatibility alias
    LockWindowZoomWheel, // Zoom while locking window size
    AdjustZoomSpeedWheel,// Scroll to adjust zoom speed
    CropRegionDrag,      // Define/drag crop region
    
    // Command Shortcuts (Aligned with HotkeyAction)
    NavNext,             // Next Image
    NavPrev,             // Previous Image
    NavFirst,            // First Image
    NavLast,             // Last Image
    ZoomIn,              // Zoom In
    ZoomOut,             // Zoom Out
    Zoom100,             // Zoom 100%
    ZoomFit,             // Zoom to Fit
    ZoomFitWindow,       // Zoom Fit (Keep Window)
    ZoomFill,            // Zoom Fill (Keep Window)
    RotateCW,            // Rotate 90 CW
    RotateCCW,           // Rotate 90 CCW
    FlipH,               // Flip Horizontal
    FlipV,               // Flip Vertical
    ToggleFullscreen,    // Toggle Fullscreen
    ToggleGallery,       // Toggle Gallery
    ToggleFilmstrip,     // Toggle Filmstrip
    ToggleInfoPanel,     // Toggle Info Panel
    ToggleExifPanel,     // Toggle EXIF Panel
    ToggleCompare,       // Toggle Compare Mode
    OpenFile,            // Open File
    EditFile,            // Edit in external editor
    CopyPixels,          // Copy Pixels to Clipboard
    CopyFilePath,        // Copy File Path
    ShowInExplorer,      // Reveal in Explorer
    EnterCropMode,       // Enter Crop Mode
    Loupe,               // Magnifier Loupe
    ToggleWheelSwapMode, // Wheel Mode 1: Swap main & thumb wheel actions
    ToggleWheelPanMode,  // Wheel Mode 2: Toggle wheel pan mode
    PanVertical,         // Vertical pan image (wheel triggers)
    PanHorizontal,       // Horizontal pan image (wheel triggers)
    ViewPan,             // RTS-style View Pan mode (drag triggers; bound under Mouse Gestures)
    NextFrameOrPage,     // Next animation frame or document/ICO page
    PrevFrameOrPage,     // Previous animation frame or document/ICO page
    ToggleBookMode,      // Toggle multi-page/comic book mode
    OcrText,             // Recognize Text (OCR)
    IndexerRelated,      // Find Similar / Related Images
    // Appended strictly before Count to preserve integer serialization in INI configs
    ZoomInFine,          // Zoom In (Fine)
    ZoomOutFine,         // Zoom Out (Fine)
    ToggleAnimation,     // Play/Pause Animation
    AlwaysOnTop,         // Toggle Always on Top
    RenderRaw,           // Toggle RAW decode / switch to paired RAW
    ToggleMinimap,       // Toggle Minimap visibility
    ToggleSpan,          // Toggle Span Displays
    ToggleSlideshow,     // Toggle Slideshow Mode
    ToggleSettings,      // Toggle Settings Overlay
    DeleteFile,          // Delete File Dialog
    RenameFile,          // Rename File Dialog
    CopyFileItem,        // Copy File to Clipboard
    SaveAs,              // Save As / Export Image
    Undo,                // Undo last operation
    ComparePair,         // Compare rendered vs RAW side by side
    ToggleOverlay,       // Toggle Tracing Mode (Overlay Mode)
    SuperResolution,     // AI Super-Resolution
    AiAction,            // AI Actions Palette & Execution
    SplitClickNav,       // Navigate Prev/Next by left/right half of viewport
    NavNextFolder,       // Next Sibling Folder / Archive (Click/Button)
    NavPrevFolder,       // Previous Sibling Folder / Archive (Click/Button)
    NavigateFolder,      // Navigate Next/Prev Sibling Folder (Wheel)
    GestureWheel,        // Radial 4/8-direction mouse gesture wheel (drag triggers)
    Count
};

// Check whether a modifier and a mouse trigger can physically coexist without self-conflict
inline bool IsMouseModifierTriggerCompatible(uint8_t mod, MouseTrigger trig) noexcept {
    switch (static_cast<MouseModifier>(mod)) {
    case MouseModifier::HoldLeft:
        return trig != MouseTrigger::LeftDrag &&
               trig != MouseTrigger::LeftDblClick &&
               trig != MouseTrigger::LeftClick &&
               trig != MouseTrigger::LeftRightChord;
    case MouseModifier::HoldRight:
        return trig != MouseTrigger::RightDrag &&
               trig != MouseTrigger::RightClick &&
               trig != MouseTrigger::LeftRightChord &&
               trig != MouseTrigger::RightHoldWheel;
    case MouseModifier::HoldMiddle:
        return trig != MouseTrigger::MiddleDrag &&
               trig != MouseTrigger::MiddleClick;
    case MouseModifier::HoldXButton1:
        return trig != MouseTrigger::XButton1Drag &&
               trig != MouseTrigger::XButton1Click;
    case MouseModifier::HoldXButton2:
        return trig != MouseTrigger::XButton2Drag &&
               trig != MouseTrigger::XButton2Click;
    default:
        return true;
    }
}

// Matrix guard: determines whether a MouseActionTarget can be meaningfully executed by a MouseTrigger
inline bool IsMouseTriggerActionCompatible(MouseTrigger trig, MouseActionTarget act) noexcept {
    if (act == MouseActionTarget::None) return true;

    const bool isDrag = (trig == MouseTrigger::LeftDrag ||
                         trig == MouseTrigger::MiddleDrag ||
                         trig == MouseTrigger::RightDrag ||
                         trig == MouseTrigger::XButton1Drag ||
                         trig == MouseTrigger::XButton2Drag);
    const bool isWheel = (trig == MouseTrigger::VerticalWheel ||
                          trig == MouseTrigger::HorizontalWheel ||
                          trig == MouseTrigger::RightHoldWheel);

    if (isDrag) {
        switch (act) {
        case MouseActionTarget::WindowDrag:
        case MouseActionTarget::PanImage:
        case MouseActionTarget::Zoom:
        case MouseActionTarget::CropRegionDrag:
        case MouseActionTarget::Loupe:
        case MouseActionTarget::ViewPan:
        case MouseActionTarget::GestureWheel:
            return true;
        default:
            return false;
        }
    }

    if (isWheel) {
        switch (act) {
        case MouseActionTarget::PanImage:
        case MouseActionTarget::PanVertical:
        case MouseActionTarget::PanHorizontal:
        case MouseActionTarget::Zoom:
        case MouseActionTarget::LockWindowZoomWheel:
        case MouseActionTarget::AdjustZoomSpeedWheel:
        case MouseActionTarget::Navigate:
        case MouseActionTarget::NavigateFolder:
        case MouseActionTarget::NextFrameOrPage:
        case MouseActionTarget::PrevFrameOrPage:
            return true;
        default:
            return false;
        }
    }

    // Click / DoubleClick / Chord triggers
    switch (act) {
    case MouseActionTarget::WindowDrag:
    case MouseActionTarget::PanImage:
    case MouseActionTarget::PanVertical:
    case MouseActionTarget::PanHorizontal:
    case MouseActionTarget::Zoom:
    case MouseActionTarget::Navigate:
    case MouseActionTarget::NavigateFolder:
    case MouseActionTarget::LockWindowZoomWheel:
    case MouseActionTarget::AdjustZoomSpeedWheel:
    case MouseActionTarget::CropRegionDrag:
    case MouseActionTarget::Loupe:
    case MouseActionTarget::GestureWheel:
        return false;
    case MouseActionTarget::ViewPan:
        return (trig == MouseTrigger::LeftClick ||
                trig == MouseTrigger::MiddleClick ||
                trig == MouseTrigger::RightClick ||
                trig == MouseTrigger::XButton1Click ||
                trig == MouseTrigger::XButton2Click);
    default:
        return true;
    }
}

struct MouseGestureRule {
    uint8_t mod1 = 0;    // MouseModifier
    uint8_t mod2 = 0;    // MouseModifier
    uint8_t trigger = 0; // MouseTrigger
    int action = 0;      // MouseActionTarget

    bool operator==(const MouseGestureRule& other) const noexcept = default;

    static constexpr uint8_t ModifierToMask(uint8_t v) noexcept {
        switch (static_cast<MouseModifier>(v)) {
            case MouseModifier::Ctrl:         return MouseModMask::Ctrl;
            case MouseModifier::Shift:        return MouseModMask::Shift;
            case MouseModifier::Alt:          return MouseModMask::Alt;
            case MouseModifier::HoldLeft:     return MouseModMask::HoldLeft;
            case MouseModifier::HoldRight:    return MouseModMask::HoldRight;
            case MouseModifier::HoldMiddle:   return MouseModMask::HoldMiddle;
            case MouseModifier::HoldXButton1: return MouseModMask::HoldX1;
            case MouseModifier::HoldXButton2: return MouseModMask::HoldX2;
            default:                          return MouseModMask::None;
        }
    }

    uint8_t GetModifiers() const noexcept {
        return ModifierToMask(mod1) | ModifierToMask(mod2);
    }

    // Canonical identity for conflict comparison (treats legacy RightHoldWheel as HoldRight + VerticalWheel)
    void GetCanonicalKey(uint8_t& outMods, uint8_t& outTrigger) const noexcept {
        outMods = GetModifiers();
        outTrigger = trigger;
        if (trigger == static_cast<uint8_t>(MouseTrigger::RightHoldWheel)) {
            outMods |= MouseModMask::HoldRight;
            outTrigger = static_cast<uint8_t>(MouseTrigger::VerticalWheel);
        }
    }

    static void ModifiersToMods(uint8_t mask, uint8_t& m1, uint8_t& m2) noexcept {
        m1 = 0;
        m2 = 0;
        static constexpr std::pair<uint8_t, MouseModifier> kModOrder[] = {
            { MouseModMask::Ctrl,       MouseModifier::Ctrl },
            { MouseModMask::Shift,      MouseModifier::Shift },
            { MouseModMask::Alt,        MouseModifier::Alt },
            { MouseModMask::HoldLeft,   MouseModifier::HoldLeft },
            { MouseModMask::HoldRight,  MouseModifier::HoldRight },
            { MouseModMask::HoldMiddle, MouseModifier::HoldMiddle },
            { MouseModMask::HoldX1,     MouseModifier::HoldXButton1 },
            { MouseModMask::HoldX2,     MouseModifier::HoldXButton2 },
        };
        for (const auto& [bit, mod] : kModOrder) {
            if ((mask & bit) != 0) {
                uint8_t val = static_cast<uint8_t>(mod);
                if (m1 == 0) {
                    m1 = val;
                } else if (m2 == 0) {
                    m2 = val;
                    break;
                }
            }
        }
    }
};

inline std::vector<MouseGestureRule> GetDefaultMouseGestures() {
    return {
        // Default unmodified operations (100% QuickView signature feel)
        { 0, 0, (uint8_t)MouseTrigger::LeftDrag,        (int)MouseActionTarget::WindowDrag },
        { 0, 0, (uint8_t)MouseTrigger::MiddleDrag,      (int)MouseActionTarget::PanImage },
        { 0, 0, (uint8_t)MouseTrigger::RightDrag,       (int)MouseActionTarget::GestureWheel },
        { 0, 0, (uint8_t)MouseTrigger::LeftDblClick,    (int)MouseActionTarget::SmartZoom },
        { 0, 0, (uint8_t)MouseTrigger::MiddleClick,     (int)MouseActionTarget::ExitApp },
        { 0, 0, (uint8_t)MouseTrigger::RightClick,      (int)MouseActionTarget::ContextMenu },
        { 0, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::Zoom },
        { 0, 0, (uint8_t)MouseTrigger::HorizontalWheel, (int)MouseActionTarget::Navigate },
        { 0, 0, (uint8_t)MouseTrigger::XButton1Click,   (int)MouseActionTarget::NavPrev },
        { 0, 0, (uint8_t)MouseTrigger::XButton2Click,   (int)MouseActionTarget::NavNext },
        
        // Modifier gestures (Resolve historical conflicts cleanly)
        { 1, 0, (uint8_t)MouseTrigger::LeftDrag,        (int)MouseActionTarget::CropRegionDrag },
        { 1, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::LockWindowZoomWheel },
        { 2, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::Navigate },
        { 3, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::AdjustZoomSpeedWheel },
    };
}

inline std::vector<MouseGestureRule> GetStandardViewerMouseGestures() {
    return {
        { 0, 0, (uint8_t)MouseTrigger::LeftDrag,        (int)MouseActionTarget::PanImage },
        { 0, 0, (uint8_t)MouseTrigger::MiddleDrag,      (int)MouseActionTarget::WindowDrag },
        { 0, 0, (uint8_t)MouseTrigger::RightDrag,       (int)MouseActionTarget::Zoom },
        { 0, 0, (uint8_t)MouseTrigger::LeftDblClick,    (int)MouseActionTarget::ToggleFullscreen },
        { 0, 0, (uint8_t)MouseTrigger::MiddleClick,     (int)MouseActionTarget::ZoomFit },
        { 0, 0, (uint8_t)MouseTrigger::RightClick,      (int)MouseActionTarget::ContextMenu },
        { 0, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::Navigate },
        { 0, 0, (uint8_t)MouseTrigger::HorizontalWheel, (int)MouseActionTarget::Navigate },
        { 0, 0, (uint8_t)MouseTrigger::XButton1Click,   (int)MouseActionTarget::NavPrev },
        { 0, 0, (uint8_t)MouseTrigger::XButton2Click,   (int)MouseActionTarget::NavNext },
        { 1, 0, (uint8_t)MouseTrigger::LeftDrag,        (int)MouseActionTarget::CropRegionDrag },
        { 1, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::Zoom },
        { 2, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::Zoom },
    };
}

inline std::vector<MouseGestureRule> GetMinimalBrowserMouseGestures() {
    return {
        { 0, 0, (uint8_t)MouseTrigger::LeftDrag,        (int)MouseActionTarget::PanImage },
        { 0, 0, (uint8_t)MouseTrigger::MiddleDrag,      (int)MouseActionTarget::WindowDrag },
        { 0, 0, (uint8_t)MouseTrigger::RightDrag,       (int)MouseActionTarget::Zoom },
        { 0, 0, (uint8_t)MouseTrigger::LeftDblClick,    (int)MouseActionTarget::SmartZoom },
        { 0, 0, (uint8_t)MouseTrigger::MiddleClick,     (int)MouseActionTarget::ExitApp },
        { 0, 0, (uint8_t)MouseTrigger::RightClick,      (int)MouseActionTarget::ContextMenu },
        { 0, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::Navigate },
        { 0, 0, (uint8_t)MouseTrigger::HorizontalWheel, (int)MouseActionTarget::Navigate },
        { 0, 0, (uint8_t)MouseTrigger::XButton1Click,   (int)MouseActionTarget::NavPrev },
        { 0, 0, (uint8_t)MouseTrigger::XButton2Click,   (int)MouseActionTarget::NavNext },
        { 1, 0, (uint8_t)MouseTrigger::VerticalWheel,   (int)MouseActionTarget::Zoom },
    };
}

// Overlay (Tracing) Mode state machine
enum class OverlayState {
    Normal,                 // Standard image viewing
    Overlay_Interactive,    // Transparent + topmost, mouse still operates on image
    Overlay_Passthrough     // Transparent + topmost, mouse clicks pass through to underlying windows
};

enum class ColorSpaceMode {
    Unmanaged = 0,
    Auto = 1,
    sRGB = 2,
    DisplayP3 = 3
};

// ============================================================================
// Theme Preset System — Preset-Driven Glass Material Configuration
// ============================================================================
struct ThemePreset {
    D2D1_COLOR_F tintColor;     // Base glass tint color
    D2D1_COLOR_F textColor;     // Primary UI text color
    D2D1_COLOR_F accentColor;    // Theme accent color
    float tintAlpha;            // Tint layer opacity
    float blurSigma;            // Blur radius in pixels
    float specularOpacity;      // Diagonal highlight intensity (0.0 - 1.0)
    float shadowOpacity;        // Drop shadow intensity (0.0 - 1.0)
    float osdOpacity;           // OSD Level (0-100)
    float panelsOpacity;        // Panels Level (0-100)
    float modalsOpacity;        // Modals Level (0-100)
    float menusOpacity;         // Menus Level (0-100)
};

// Built-in presets (Synchronized defaults: Blur 3px, Tint 65%, Spec 15%, Shadow 45%, OSD 30%)
inline constexpr ThemePreset PRESET_DARK  = { {0.06f, 0.06f, 0.08f, 1.0f}, {0.92f, 0.92f, 0.95f, 1.0f}, {0.0f, 0.6f, 1.0f, 1.0f},  0.65f, 3.0f, 0.15f, 0.45f, 30.0f, 45.0f, 55.0f, 15.0f };
inline constexpr ThemePreset PRESET_LIGHT = { {0.95f, 0.95f, 0.97f, 1.0f}, {0.1f, 0.1f, 0.12f, 1.0f},  {0.0f, 0.45f, 0.9f, 1.0f}, 0.65f, 3.0f, 0.15f, 0.45f, 30.0f, 40.0f, 40.0f, 15.0f };

// ============================================================================
// Hotkey Customization System
// ============================================================================
enum class HotkeyAction : uint8_t {
    None = 0,
    NavNext,           // Next Image
    NavPrev,           // Previous Image
    NavFirst,          // First Image
    NavLast,           // Last Image
    NavNextFolder,     // Next Sibling Folder / Archive
    NavPrevFolder,     // Previous Sibling Folder / Archive
    ZoomIn,            // Zoom In
    ZoomInFine,        // Zoom In Fine
    ZoomOut,           // Zoom Out
    ZoomOutFine,       // Zoom Out Fine
    Zoom100,           // Zoom 100% / Restore
    ZoomFit,           // Zoom Fit / Restore
    ZoomFitWindow,     // Zoom Fit Window (Without Resizing Window)
    ZoomFill,          // Zoom Fill (Without Resizing Window)
    SmartZoom,         // Smart Zoom (Fit / 100%)
    Loupe,             // Hold to show the magnifier (loupe)
    RotateCW,          // Rotate 90 CW
    RotateCCW,         // Rotate 90 CCW
    FlipH,             // Flip Horizontal
    FlipV,             // Flip Vertical
    ToggleAnimation,   // Play/Pause Animation
    AnimNextFrame,     // Animation Next Frame / Page
    AnimPrevFrame,     // Animation Previous Frame / Page
    ToggleBookMode,    // Toggle Book Mode (Multi-page / Archive)
    ToggleGallery,     // Toggle Gallery Overlay
    ToggleFilmstrip,   // Toggle Filmstrip Gallery
    ToggleInfoPanel,   // Toggle Info Panel (Lite)
    ToggleExifPanel,   // Toggle Exif Panel (Full)
    ToggleMinimap,     // Toggle Minimap visibility (Hotkey M)
    ToggleFullscreen,  // Toggle Fullscreen
    ToggleSpan,        // Toggle Span Displays
    ToggleSlideshow,   // Toggle Slideshow Mode
    ToggleSettings,    // Toggle Settings Overlay (Hotkey S)
    RenderRaw,         // Toggle RAW decode / switch to the paired RAW
    Rate0,             // Clear the star rating
    Rate1,             // Rate the photo 1..5 stars
    Rate2,
    Rate3,
    Rate4,
    Rate5,
    OpenFile,          // Open File Dialog
    EditFile,          // Edit with External Editor
    RenameFile,        // Rename File Dialog
    DeleteFile,        // Delete File Dialog
    CopyPixels,        // Copy Pixels to Clipboard (Ctrl+C)
    CopyFileItem,      // Copy File to Clipboard (Ctrl+Shift+C)
    CopyPath,          // Copy Path to Clipboard (Ctrl+Alt+C)
    ShowInExplorer,    // Show in File Explorer
    ToggleCompare,     // Toggle Compare Mode
    ComparePair,       // Compare a pair: rendered vs RAW side by side
    AlwaysOnTop,       // Toggle Always on Top
    ToggleDebugHud,    // Toggle Debug Performance HUD
    Print,             // Print Image
    EnterCropMode,     // Enter Crop Mode
    SaveAs,            // Save As / Export Image (Ctrl+S)
    ToggleOverlay,     // Toggle Tracing Mode (Overlay Mode)
    OverlayAlphaUp,    // Adjust Overlay Alpha Up
    OverlayAlphaDown,  // Adjust Overlay Alpha Down
    OverlayTogglePassthrough, // Toggle Passthrough Mode
    Help,              // Toggle Help Overlay
    SuperResolution,   // AI Super-Resolution (Default: Shift+S)
    AiAction,          // AI Actions Palette & Execution (Default: A)
    OcrText,           // OCR Text Recognition Overlay (Default: Alt+O)
    IndexerRelated,    // Find Similar / Related Images (Default: Alt+D)
    Exit,              // Close Window / Exit App
    Undo,              // Undo last operation (Ctrl+Z)
    PanUp,
    PanDown,
    PanLeft,
    PanRight,
    PanUpFast,
    PanDownFast,
    PanLeftFast,
    PanRightFast,
    ToggleWheelSwapMode,
    ToggleWheelPanMode,
    QuickWheel,
    Count              // Sentinel
};

// Hotkey bindings array declaration

inline std::wstring_view HotkeyActionToString(HotkeyAction action) noexcept {
    switch (action) {
        case HotkeyAction::NavNext: return L"NavNext";
        case HotkeyAction::NavPrev: return L"NavPrev";
        case HotkeyAction::NavFirst: return L"NavFirst";
        case HotkeyAction::NavLast: return L"NavLast";
        case HotkeyAction::NavNextFolder: return L"NavNextFolder";
        case HotkeyAction::NavPrevFolder: return L"NavPrevFolder";
        case HotkeyAction::ZoomIn: return L"ZoomIn";
        case HotkeyAction::ZoomInFine: return L"ZoomInFine";
        case HotkeyAction::ZoomOut: return L"ZoomOut";
        case HotkeyAction::ZoomOutFine: return L"ZoomOutFine";
        case HotkeyAction::Zoom100: return L"Zoom100";
        case HotkeyAction::ZoomFit: return L"ZoomFit";
        case HotkeyAction::ZoomFitWindow: return L"ZoomFitWindow";
        case HotkeyAction::ZoomFill: return L"ZoomFill";
        case HotkeyAction::SmartZoom: return L"SmartZoom";
        case HotkeyAction::RotateCW: return L"RotateCW";
        case HotkeyAction::RotateCCW: return L"RotateCCW";
        case HotkeyAction::FlipH: return L"FlipH";
        case HotkeyAction::FlipV: return L"FlipV";
        case HotkeyAction::RenderRaw: return L"RenderRaw";
        case HotkeyAction::ToggleAnimation: return L"ToggleAnimation";
        case HotkeyAction::AnimNextFrame: return L"AnimNextFrame";
        case HotkeyAction::AnimPrevFrame: return L"AnimPrevFrame";
        case HotkeyAction::ToggleBookMode: return L"ToggleBookMode";
        case HotkeyAction::ToggleGallery: return L"ToggleGallery";
        case HotkeyAction::ToggleFilmstrip: return L"ToggleFilmstrip";
        case HotkeyAction::ToggleInfoPanel: return L"ToggleInfoPanel";
        case HotkeyAction::ToggleExifPanel: return L"ToggleExifPanel";
        case HotkeyAction::ToggleMinimap: return L"ToggleMinimap";
        case HotkeyAction::ToggleFullscreen: return L"ToggleFullscreen";
        case HotkeyAction::ToggleSpan: return L"ToggleSpan";
        case HotkeyAction::OpenFile: return L"OpenFile";
        case HotkeyAction::EditFile: return L"EditFile";
        case HotkeyAction::RenameFile: return L"RenameFile";
        case HotkeyAction::DeleteFile: return L"DeleteFile";
        case HotkeyAction::CopyPixels: return L"CopyPixels";
        case HotkeyAction::CopyFileItem: return L"CopyFile";
        case HotkeyAction::CopyPath: return L"CopyPath";
        case HotkeyAction::ShowInExplorer: return L"ShowInExplorer";
        case HotkeyAction::ToggleCompare: return L"ToggleCompare";
        case HotkeyAction::ComparePair: return L"ComparePair";
        case HotkeyAction::Rate0: return L"Rate0";
        case HotkeyAction::Rate1: return L"Rate1";
        case HotkeyAction::Rate2: return L"Rate2";
        case HotkeyAction::Rate3: return L"Rate3";
        case HotkeyAction::Rate4: return L"Rate4";
        case HotkeyAction::Rate5: return L"Rate5";
        case HotkeyAction::AlwaysOnTop: return L"AlwaysOnTop";
        case HotkeyAction::ToggleDebugHud: return L"ToggleDebugHud";
        case HotkeyAction::Print: return L"Print";
        case HotkeyAction::EnterCropMode: return L"EnterCropMode";
        case HotkeyAction::SaveAs: return L"SaveAs";
        case HotkeyAction::ToggleOverlay: return L"ToggleOverlay";
        case HotkeyAction::OverlayAlphaUp: return L"OverlayAlphaUp";
        case HotkeyAction::OverlayAlphaDown: return L"OverlayAlphaDown";
        case HotkeyAction::OverlayTogglePassthrough: return L"OverlayTogglePassthrough";
        case HotkeyAction::Help: return L"Help";
        case HotkeyAction::SuperResolution: return L"SuperResolution";
        case HotkeyAction::AiAction: return L"AiAction";
        case HotkeyAction::OcrText: return L"OcrText";
        case HotkeyAction::IndexerRelated: return L"IndexerRelated";
        case HotkeyAction::ToggleSlideshow: return L"ToggleSlideshow";
        case HotkeyAction::ToggleSettings: return L"ToggleSettings";
        case HotkeyAction::Exit: return L"Exit";
        case HotkeyAction::Loupe: return L"Loupe";
        case HotkeyAction::Undo: return L"Undo";
        case HotkeyAction::PanUp: return L"PanUp";
        case HotkeyAction::PanDown: return L"PanDown";
        case HotkeyAction::PanLeft: return L"PanLeft";
        case HotkeyAction::PanRight: return L"PanRight";
        case HotkeyAction::PanUpFast: return L"PanUpFast";
        case HotkeyAction::PanDownFast: return L"PanDownFast";
        case HotkeyAction::PanLeftFast: return L"PanLeftFast";
        case HotkeyAction::PanRightFast: return L"PanRightFast";
        case HotkeyAction::ToggleWheelSwapMode: return L"ToggleWheelSwapMode";
        case HotkeyAction::ToggleWheelPanMode: return L"ToggleWheelPanMode";
        case HotkeyAction::QuickWheel: return L"QuickWheel";
        default: return L"None";
    }
}

inline HotkeyAction StringToHotkeyAction(std::wstring_view sv) noexcept {
    if (sv == L"NavNext") return HotkeyAction::NavNext;
    if (sv == L"NavPrev") return HotkeyAction::NavPrev;
    if (sv == L"NavFirst") return HotkeyAction::NavFirst;
    if (sv == L"NavLast") return HotkeyAction::NavLast;
    if (sv == L"NavNextFolder" || sv == L"NextFolder") return HotkeyAction::NavNextFolder;
    if (sv == L"NavPrevFolder" || sv == L"PrevFolder") return HotkeyAction::NavPrevFolder;
    if (sv == L"ZoomIn") return HotkeyAction::ZoomIn;
    if (sv == L"ZoomInFine") return HotkeyAction::ZoomInFine;
    if (sv == L"ZoomOut") return HotkeyAction::ZoomOut;
    if (sv == L"ZoomOutFine") return HotkeyAction::ZoomOutFine;
    if (sv == L"Zoom100") return HotkeyAction::Zoom100;
    if (sv == L"ZoomFit") return HotkeyAction::ZoomFit;
    if (sv == L"ZoomFitWindow") return HotkeyAction::ZoomFitWindow;
    if (sv == L"ZoomFill") return HotkeyAction::ZoomFill;
    if (sv == L"SmartZoom") return HotkeyAction::SmartZoom;
    if (sv == L"RotateCW") return HotkeyAction::RotateCW;
    if (sv == L"RotateCCW") return HotkeyAction::RotateCCW;
    if (sv == L"FlipH") return HotkeyAction::FlipH;
    if (sv == L"FlipV") return HotkeyAction::FlipV;
    if (sv == L"RenderRaw") return HotkeyAction::RenderRaw;
    if (sv == L"ToggleAnimation") return HotkeyAction::ToggleAnimation;
    if (sv == L"AnimNextFrame") return HotkeyAction::AnimNextFrame;
    if (sv == L"AnimPrevFrame") return HotkeyAction::AnimPrevFrame;
    if (sv == L"ToggleBookMode") return HotkeyAction::ToggleBookMode;
    if (sv == L"ToggleGallery") return HotkeyAction::ToggleGallery;
    if (sv == L"ToggleFilmstrip") return HotkeyAction::ToggleFilmstrip;
    if (sv == L"ToggleInfoPanel") return HotkeyAction::ToggleInfoPanel;
    if (sv == L"ToggleExifPanel") return HotkeyAction::ToggleExifPanel;
    if (sv == L"ToggleMinimap") return HotkeyAction::ToggleMinimap;
    if (sv == L"ToggleFullscreen") return HotkeyAction::ToggleFullscreen;
    if (sv == L"ToggleSpan") return HotkeyAction::ToggleSpan;
    if (sv == L"OpenFile") return HotkeyAction::OpenFile;
    if (sv == L"EditFile") return HotkeyAction::EditFile;
    if (sv == L"RenameFile") return HotkeyAction::RenameFile;
    if (sv == L"DeleteFile") return HotkeyAction::DeleteFile;
    if (sv == L"CopyPixels" || sv == L"CopyImage") return HotkeyAction::CopyPixels;
    if (sv == L"CopyFile" || sv == L"CopyFileItem") return HotkeyAction::CopyFileItem;
    if (sv == L"CopyPath") return HotkeyAction::CopyPath;
    if (sv == L"ShowInExplorer") return HotkeyAction::ShowInExplorer;
    if (sv == L"ToggleCompare") return HotkeyAction::ToggleCompare;
    if (sv == L"ComparePair") return HotkeyAction::ComparePair;
    if (sv == L"SuperResolution") return HotkeyAction::SuperResolution;
    if (sv == L"AiAction") return HotkeyAction::AiAction;
    if (sv == L"OcrText") return HotkeyAction::OcrText;
    if (sv == L"IndexerRelated") return HotkeyAction::IndexerRelated;
    if (sv == L"Rate0") return HotkeyAction::Rate0;
    if (sv == L"Rate1") return HotkeyAction::Rate1;
    if (sv == L"Rate2") return HotkeyAction::Rate2;
    if (sv == L"Rate3") return HotkeyAction::Rate3;
    if (sv == L"Rate4") return HotkeyAction::Rate4;
    if (sv == L"Rate5") return HotkeyAction::Rate5;
    if (sv == L"AlwaysOnTop") return HotkeyAction::AlwaysOnTop;
    if (sv == L"ToggleDebugHud") return HotkeyAction::ToggleDebugHud;
    if (sv == L"Print") return HotkeyAction::Print;
    if (sv == L"EnterCropMode") return HotkeyAction::EnterCropMode;
    if (sv == L"SaveAs") return HotkeyAction::SaveAs;
    if (sv == L"ToggleOverlay") return HotkeyAction::ToggleOverlay;
    if (sv == L"OverlayAlphaUp") return HotkeyAction::OverlayAlphaUp;
    if (sv == L"OverlayAlphaDown") return HotkeyAction::OverlayAlphaDown;
    if (sv == L"OverlayTogglePassthrough") return HotkeyAction::OverlayTogglePassthrough;
    if (sv == L"Help") return HotkeyAction::Help;
    if (sv == L"ToggleSlideshow") return HotkeyAction::ToggleSlideshow;
    if (sv == L"ToggleSettings" || sv == L"Settings") return HotkeyAction::ToggleSettings;
    if (sv == L"Exit") return HotkeyAction::Exit;
    if (sv == L"Loupe") return HotkeyAction::Loupe;
    if (sv == L"Undo") return HotkeyAction::Undo;
    if (sv == L"PanUp") return HotkeyAction::PanUp;
    if (sv == L"PanDown") return HotkeyAction::PanDown;
    if (sv == L"PanLeft") return HotkeyAction::PanLeft;
    if (sv == L"PanRight") return HotkeyAction::PanRight;
    if (sv == L"PanUpFast") return HotkeyAction::PanUpFast;
    if (sv == L"PanDownFast") return HotkeyAction::PanDownFast;
    if (sv == L"PanLeftFast") return HotkeyAction::PanLeftFast;
    if (sv == L"PanRightFast") return HotkeyAction::PanRightFast;
    if (sv == L"ToggleWheelSwapMode") return HotkeyAction::ToggleWheelSwapMode;
    if (sv == L"ToggleWheelPanMode") return HotkeyAction::ToggleWheelPanMode;
    if (sv == L"QuickWheel") return HotkeyAction::QuickWheel;
    return HotkeyAction::None;
}

// Single source of truth mapping shared mouse gesture targets to their corresponding HotkeyAction.
// Returns HotkeyAction::None for mouse-exclusive actions (drag/wheel/context-menu/direct-exit).
constexpr HotkeyAction MouseActionToHotkeyAction(MouseActionTarget act) noexcept {
    switch (act) {
        case MouseActionTarget::SmartZoom:           return HotkeyAction::SmartZoom;
        case MouseActionTarget::NavNext:             return HotkeyAction::NavNext;
        case MouseActionTarget::NavPrev:             return HotkeyAction::NavPrev;
        case MouseActionTarget::NavFirst:            return HotkeyAction::NavFirst;
        case MouseActionTarget::NavLast:             return HotkeyAction::NavLast;
        case MouseActionTarget::NavNextFolder:       return HotkeyAction::NavNextFolder;
        case MouseActionTarget::NavPrevFolder:       return HotkeyAction::NavPrevFolder;
        case MouseActionTarget::ZoomIn:              return HotkeyAction::ZoomIn;
        case MouseActionTarget::ZoomInFine:          return HotkeyAction::ZoomInFine;
        case MouseActionTarget::ZoomOut:             return HotkeyAction::ZoomOut;
        case MouseActionTarget::ZoomOutFine:         return HotkeyAction::ZoomOutFine;
        case MouseActionTarget::Zoom100:             return HotkeyAction::Zoom100;
        case MouseActionTarget::ZoomFit:             return HotkeyAction::ZoomFit;
        case MouseActionTarget::ZoomFitWindow:       return HotkeyAction::ZoomFitWindow;
        case MouseActionTarget::ZoomFill:            return HotkeyAction::ZoomFill;
        case MouseActionTarget::Loupe:               return HotkeyAction::Loupe;
        case MouseActionTarget::RotateCW:            return HotkeyAction::RotateCW;
        case MouseActionTarget::RotateCCW:           return HotkeyAction::RotateCCW;
        case MouseActionTarget::FlipH:               return HotkeyAction::FlipH;
        case MouseActionTarget::FlipV:               return HotkeyAction::FlipV;
        case MouseActionTarget::ToggleAnimation:     return HotkeyAction::ToggleAnimation;
        case MouseActionTarget::NextFrameOrPage:     return HotkeyAction::AnimNextFrame;
        case MouseActionTarget::PrevFrameOrPage:     return HotkeyAction::AnimPrevFrame;
        case MouseActionTarget::ToggleBookMode:      return HotkeyAction::ToggleBookMode;
        case MouseActionTarget::ToggleFullscreen:    return HotkeyAction::ToggleFullscreen;
        case MouseActionTarget::ToggleGallery:       return HotkeyAction::ToggleGallery;
        case MouseActionTarget::ToggleFilmstrip:     return HotkeyAction::ToggleFilmstrip;
        case MouseActionTarget::ToggleInfoPanel:     return HotkeyAction::ToggleInfoPanel;
        case MouseActionTarget::ToggleExifPanel:     return HotkeyAction::ToggleExifPanel;
        case MouseActionTarget::ToggleMinimap:       return HotkeyAction::ToggleMinimap;
        case MouseActionTarget::ToggleSpan:          return HotkeyAction::ToggleSpan;
        case MouseActionTarget::ToggleSlideshow:     return HotkeyAction::ToggleSlideshow;
        case MouseActionTarget::ToggleSettings:      return HotkeyAction::ToggleSettings;
        case MouseActionTarget::RenderRaw:           return HotkeyAction::RenderRaw;
        case MouseActionTarget::ToggleCompare:       return HotkeyAction::ToggleCompare;
        case MouseActionTarget::ComparePair:         return HotkeyAction::ComparePair;
        case MouseActionTarget::AlwaysOnTop:         return HotkeyAction::AlwaysOnTop;
        case MouseActionTarget::OpenFile:            return HotkeyAction::OpenFile;
        case MouseActionTarget::EditFile:            return HotkeyAction::EditFile;
        case MouseActionTarget::RenameFile:          return HotkeyAction::RenameFile;
        case MouseActionTarget::DeleteFile:          return HotkeyAction::DeleteFile;
        case MouseActionTarget::CopyPixels:          return HotkeyAction::CopyPixels;
        case MouseActionTarget::CopyFileItem:        return HotkeyAction::CopyFileItem;
        case MouseActionTarget::CopyFilePath:        return HotkeyAction::CopyPath;
        case MouseActionTarget::ShowInExplorer:      return HotkeyAction::ShowInExplorer;
        case MouseActionTarget::EnterCropMode:       return HotkeyAction::EnterCropMode;
        case MouseActionTarget::SaveAs:              return HotkeyAction::SaveAs;
        case MouseActionTarget::Undo:                return HotkeyAction::Undo;
        case MouseActionTarget::ToggleOverlay:       return HotkeyAction::ToggleOverlay;
        case MouseActionTarget::SuperResolution:     return HotkeyAction::SuperResolution;
        case MouseActionTarget::AiAction:            return HotkeyAction::AiAction;
        case MouseActionTarget::OcrText:             return HotkeyAction::OcrText;
        case MouseActionTarget::IndexerRelated:      return HotkeyAction::IndexerRelated;
        case MouseActionTarget::ToggleWheelSwapMode: return HotkeyAction::ToggleWheelSwapMode;
        case MouseActionTarget::ToggleWheelPanMode:  return HotkeyAction::ToggleWheelPanMode;
        default:                                     return HotkeyAction::None;
    }
}

enum class GestureWheelTrigger : int {
    Release = 0,
    Crossing = 1
};

// Determines whether a MouseActionTarget is valid inside a Gesture Wheel sector slot.
// Excludes continuous drag/wheel actions and self-recursion.
constexpr bool IsGestureWheelSlotActionAllowed(MouseActionTarget act) noexcept {
    switch (act) {
        case MouseActionTarget::None:
        case MouseActionTarget::ContextMenu:
        case MouseActionTarget::ExitApp:
        case MouseActionTarget::SmartZoom:
        case MouseActionTarget::ViewPan:
            return true;
        case MouseActionTarget::Loupe:
        case MouseActionTarget::GestureWheel:
        case MouseActionTarget::WindowDrag:
        case MouseActionTarget::PanImage:
        case MouseActionTarget::PanVertical:
        case MouseActionTarget::PanHorizontal:
        case MouseActionTarget::Zoom:
        case MouseActionTarget::Navigate:
        case MouseActionTarget::NavigateFolder:
        case MouseActionTarget::LockWindowZoomWheel:
        case MouseActionTarget::AdjustZoomSpeedWheel:
        case MouseActionTarget::CropRegionDrag:
        case MouseActionTarget::SplitClickNav:
            return false;
        default:
            return MouseActionToHotkeyAction(act) != HotkeyAction::None;
    }
}

// Default 4-way quick wheel slots: Up, Right, Down, Left (clockwise from top).
inline constexpr std::array<int, 4> GetDefaultGestureWheelActions4() noexcept {
    return {
        static_cast<int>(MouseActionTarget::ToggleFullscreen),
        static_cast<int>(MouseActionTarget::NavNext),
        static_cast<int>(MouseActionTarget::ToggleGallery),
        static_cast<int>(MouseActionTarget::NavPrev),
    };
}

// Default 8-way quick wheel slots: orthogonal inheritance on cardinals + symmetrical tools on diagonals.
inline constexpr std::array<int, 8> GetDefaultGestureWheelActions8() noexcept {
    return {
        static_cast<int>(MouseActionTarget::ToggleFullscreen),
        static_cast<int>(MouseActionTarget::RotateCW),
        static_cast<int>(MouseActionTarget::NavNext),
        static_cast<int>(MouseActionTarget::OcrText),
        static_cast<int>(MouseActionTarget::ToggleGallery),
        static_cast<int>(MouseActionTarget::CopyPixels),
        static_cast<int>(MouseActionTarget::NavPrev),
        static_cast<int>(MouseActionTarget::RotateCCW),
    };
}

struct KeyCombo {
    uint16_t virtualKey = 0;
    uint8_t modifiers = 0; // Bit 0: Ctrl, Bit 1: Shift, Bit 2: Alt, Bit 3: Win

    bool IsEmpty() const noexcept {
        return virtualKey == 0 ||
               virtualKey == VK_CONTROL ||
               virtualKey == VK_SHIFT ||
               virtualKey == VK_MENU ||
               virtualKey == VK_LCONTROL ||
               virtualKey == VK_RCONTROL ||
               virtualKey == VK_LSHIFT ||
               virtualKey == VK_RSHIFT ||
               virtualKey == VK_LMENU ||
               virtualKey == VK_RMENU ||
               virtualKey == VK_LWIN ||
               virtualKey == VK_RWIN;
    }

    bool operator==(const KeyCombo& other) const noexcept {
        return virtualKey == other.virtualKey && modifiers == other.modifiers;
    }
};

inline constexpr uint32_t KeyComboModsToWin32Mods(uint8_t comboMods) noexcept {
    uint32_t m = 0u;
    if (comboMods & 1u) m |= MOD_CONTROL;
    if (comboMods & 2u) m |= MOD_SHIFT;
    if (comboMods & 4u) m |= MOD_ALT;
    if (comboMods & 8u) m |= MOD_WIN;
    return m;
}

inline constexpr uint8_t Win32ModsToKeyComboMods(uint32_t win32Mods) noexcept {
    uint8_t m = 0u;
    if (win32Mods & MOD_CONTROL) m |= 1u;
    if (win32Mods & MOD_SHIFT)   m |= 2u;
    if (win32Mods & MOD_ALT)     m |= 4u;
    if (win32Mods & MOD_WIN)     m |= 8u;
    return m;
}

struct HotkeyBinding {
    HotkeyAction action;
    KeyCombo combo;
    KeyCombo defaultCombo;
};

extern std::array<HotkeyBinding, static_cast<size_t>(HotkeyAction::Count)> g_hotkeys;

inline std::wstring_view VKToString(uint16_t vk) noexcept {
    if (vk >= 'A' && vk <= 'Z') {
        static const wchar_t chars[] = {
            L'A', L'B', L'C', L'D', L'E', L'F', L'G', L'H', L'I', L'J', L'K', L'L', L'M',
            L'N', L'O', L'P', L'Q', L'R', L'S', L'T', L'U', L'V', L'W', L'X', L'Y', L'Z'
        };
        return std::wstring_view(&chars[vk - 'A'], 1);
    }
    if (vk >= '0' && vk <= '9') {
        static const wchar_t digits[] = { L'0', L'1', L'2', L'3', L'4', L'5', L'6', L'7', L'8', L'9' };
        return std::wstring_view(&digits[vk - '0'], 1);
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        static const std::wstring_view numpads[] = {
            L"Numpad0", L"Numpad1", L"Numpad2", L"Numpad3", L"Numpad4", L"Numpad5", L"Numpad6", L"Numpad7", L"Numpad8", L"Numpad9"
        };
        return numpads[vk - VK_NUMPAD0];
    }
    if (vk >= VK_F1 && vk <= VK_F12) {
        static const std::wstring_view fkeys[] = {
            L"F1", L"F2", L"F3", L"F4", L"F5", L"F6", L"F7", L"F8", L"F9", L"F10", L"F11", L"F12"
        };
        return fkeys[vk - VK_F1];
    }
    switch (vk) {
        case VK_LEFT: return L"Left";
        case VK_RIGHT: return L"Right";
        case VK_UP: return L"Up";
        case VK_DOWN: return L"Down";
        case VK_SPACE: return L"Space";
        case VK_RETURN: return L"Enter";
        case VK_ESCAPE: return L"Esc";
        case VK_TAB: return L"Tab";
        case VK_BACK: return L"Backspace";
        case VK_DELETE: return L"Delete";
        case VK_INSERT: return L"Insert";
        case VK_HOME: return L"Home";
        case VK_END: return L"End";
        case VK_PRIOR: return L"PageUp";
        case VK_NEXT: return L"PageDown";
        case VK_OEM_PLUS: return L"+";
        case VK_OEM_MINUS: return L"-";
        case VK_OEM_COMMA: return L",";
        case VK_OEM_PERIOD: return L".";
        case VK_OEM_1: return L";";
        case VK_OEM_2: return L"/";
        case VK_OEM_3: return L"`";
        case VK_OEM_4: return L"[";
        case VK_OEM_5: return L"\\";
        case VK_OEM_6: return L"]";
        case VK_OEM_7: return L"'";
        case VK_ADD: return L"Numpad+";
        case VK_SUBTRACT: return L"Numpad-";
        case VK_MULTIPLY: return L"Numpad*";
        case VK_DIVIDE: return L"Numpad/";
        case VK_MBUTTON: return L"MButton";
        case VK_XBUTTON1: return L"XButton1";
        case VK_XBUTTON2: return L"XButton2";
        default: return L"";
    }
}

inline uint16_t StringToVK(std::wstring_view sv) noexcept {
    if (sv.length() == 1) {
        wchar_t c = sv[0];
        if (c >= L'A' && c <= L'Z') return c;
        if (c >= L'0' && c <= L'9') return c;
        if (c == L'+') return VK_OEM_PLUS;
        if (c == L'-') return VK_OEM_MINUS;
        if (c == L',') return VK_OEM_COMMA;
        if (c == L'.') return VK_OEM_PERIOD;
        if (c == L'[') return VK_OEM_4;
        if (c == L']') return VK_OEM_6;
    }
    if (sv.starts_with(L"F") && sv.length() > 1) {
        std::wstring_view num = sv.substr(1);
        if (num == L"1") return VK_F1;
        if (num == L"2") return VK_F2;
        if (num == L"3") return VK_F3;
        if (num == L"4") return VK_F4;
        if (num == L"5") return VK_F5;
        if (num == L"6") return VK_F6;
        if (num == L"7") return VK_F7;
        if (num == L"8") return VK_F8;
        if (num == L"9") return VK_F9;
        if (num == L"10") return VK_F10;
        if (num == L"11") return VK_F11;
        if (num == L"12") return VK_F12;
    }
    if (sv.starts_with(L"Numpad")) {
        std::wstring_view num = sv.substr(6);
        if (num == L"0") return VK_NUMPAD0;
        if (num == L"1") return VK_NUMPAD1;
        if (num == L"2") return VK_NUMPAD2;
        if (num == L"3") return VK_NUMPAD3;
        if (num == L"4") return VK_NUMPAD4;
        if (num == L"5") return VK_NUMPAD5;
        if (num == L"6") return VK_NUMPAD6;
        if (num == L"7") return VK_NUMPAD7;
        if (num == L"8") return VK_NUMPAD8;
        if (num == L"9") return VK_NUMPAD9;
        if (num == L"+") return VK_ADD;
        if (num == L"-") return VK_SUBTRACT;
        if (num == L"*") return VK_MULTIPLY;
        if (num == L"/") return VK_DIVIDE;
    }
    if (sv.starts_with(L"0x") || sv.starts_with(L"0X")) {
        uint16_t val = 0;
        for (size_t i = 2; i < sv.length(); ++i) {
            wchar_t c = sv[i];
            val *= 16;
            if (c >= L'0' && c <= L'9') val += (c - L'0');
            else if (c >= L'A' && c <= L'F') val += (10 + (c - L'A'));
            else if (c >= L'a' && c <= L'f') val += (10 + (c - L'a'));
            else return 0;
        }
        return val;
    }
    if (sv == L"Left") return VK_LEFT;
    if (sv == L"Right") return VK_RIGHT;
    if (sv == L"Up") return VK_UP;
    if (sv == L"Down") return VK_DOWN;
    if (sv == L"Space") return VK_SPACE;
    if (sv == L"Enter") return VK_RETURN;
    if (sv == L"Esc" || sv == L"Escape") return VK_ESCAPE;
    if (sv == L"Tab") return VK_TAB;
    if (sv == L"Backspace") return VK_BACK;
    if (sv == L"Delete" || sv == L"Del") return VK_DELETE;
    if (sv == L"Insert") return VK_INSERT;
    if (sv == L"Home") return VK_HOME;
    if (sv == L"End") return VK_END;
    if (sv == L"PageUp" || sv == L"PgUp") return VK_PRIOR;
    if (sv == L"PageDown" || sv == L"PgDn") return VK_NEXT;
    if (sv == L"MButton" || sv == L"MiddleClick" || sv == L"MiddleButton" || sv == L"Middle") return VK_MBUTTON;
    if (sv == L"XButton1" || sv == L"MouseBack" || sv == L"Back") return VK_XBUTTON1;
    if (sv == L"XButton2" || sv == L"MouseForward" || sv == L"Forward") return VK_XBUTTON2;
    return 0;
}

inline KeyCombo StringToKeyCombo(std::wstring_view sv) noexcept {
    KeyCombo combo;
    while (!sv.empty()) {
        if (sv.starts_with(L"Win+")) {
            combo.modifiers |= 8;
            sv.remove_prefix(4);
        } else if (sv.starts_with(L"Ctrl+")) {
            combo.modifiers |= 1;
            sv.remove_prefix(5);
        } else if (sv.starts_with(L"Shift+")) {
            combo.modifiers |= 2;
            sv.remove_prefix(6);
        } else if (sv.starts_with(L"Alt+")) {
            combo.modifiers |= 4;
            sv.remove_prefix(4);
        } else {
            break;
        }
    }
    combo.virtualKey = StringToVK(sv);
    return combo;
}

inline std::wstring KeyComboToString(const KeyCombo& combo) {
    if (combo.IsEmpty()) return L"None";
    std::wstring s;
    if (combo.modifiers & 8) s += L"Win+";
    if (combo.modifiers & 1) s += L"Ctrl+";
    if (combo.modifiers & 2) s += L"Shift+";
    if (combo.modifiers & 4) s += L"Alt+";
    
    std::wstring_view vkStr = VKToString(combo.virtualKey);
    if (!vkStr.empty()) {
        s.append(vkStr.data(), vkStr.length());
    } else {
        wchar_t buf[16];
        swprintf_s(buf, L"0x%X", combo.virtualKey);
        s += buf;
    }
    return s;
}

struct HotkeyRule {
    HotkeyAction action = HotkeyAction::None;
    KeyCombo combo = { 0, 0 };

    bool operator==(const HotkeyRule& other) const noexcept {
        return action == other.action && combo == other.combo;
    }
};

enum class KeyDispatchRoute : uint8_t {
    DirectExitWindow,
    SystemAltF4Passthrough,
    PureEscapeDismiss,
    NormalDispatch
};

struct KeyDispatchContext {
    bool isSysKeyDown = false;
    bool hasInlineInputFocus = false;
};

[[nodiscard]] inline bool IsPureEscapeCombo(const KeyCombo& combo) noexcept {
    return combo.virtualKey == VK_ESCAPE && combo.modifiers == 0;
}

[[nodiscard]] inline bool HasPureEscapeExitBinding(const std::vector<HotkeyRule>& rules) noexcept {
    for (const auto& rule : rules) {
        if (rule.action == HotkeyAction::Exit && IsPureEscapeCombo(rule.combo)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool ShouldEscBypassFullscreenDismiss(
    const std::vector<HotkeyRule>& rules,
    bool escExitInFullscreen) noexcept {
    return escExitInFullscreen && HasPureEscapeExitBinding(rules);
}

[[nodiscard]] inline HotkeyAction FindMatchingHotkeyAction(
    const std::vector<HotkeyRule>& rules,
    const KeyCombo& pressed) noexcept {
    if (pressed.IsEmpty()) return HotkeyAction::None;
    for (const auto& rule : rules) {
        if (!rule.combo.IsEmpty() && rule.combo == pressed) {
            return rule.action;
        }
    }
    return HotkeyAction::None;
}

// Pure ESC cancels hotkey capture unless binding Exit when it does not yet have an ESC rule
[[nodiscard]] inline bool ShouldCancelHotkeyCaptureOnCombo(
    const std::vector<HotkeyRule>& rules,
    HotkeyAction capturingAction,
    const KeyCombo& combo) noexcept {
    if (!IsPureEscapeCombo(combo)) return false;

    return capturingAction != HotkeyAction::Exit || HasPureEscapeExitBinding(rules);
}

// Separate pure-ESC layered dismissal from direct window-close shortcuts (Ctrl+W, Alt+F4, etc.)
[[nodiscard]] inline KeyDispatchRoute ResolveKeyDispatchRoute(
    const std::vector<HotkeyRule>& rules,
    const KeyCombo& pressed,
    const KeyDispatchContext& ctx) noexcept {
    if (IsPureEscapeCombo(pressed)) {
        return KeyDispatchRoute::PureEscapeDismiss;
    }

    const HotkeyAction matched = FindMatchingHotkeyAction(rules, pressed);
    if (matched == HotkeyAction::Exit) {
        // Protect active inline text/numeric inputs against unmodified or Shift-only close hotkeys (e.g. 'Q')
        if (ctx.hasInlineInputFocus && (pressed.modifiers & (1 | 4)) == 0) {
            return KeyDispatchRoute::NormalDispatch;
        }
        return KeyDispatchRoute::DirectExitWindow;
    }

    if (ctx.isSysKeyDown && pressed.virtualKey == VK_F4 && pressed.modifiers == 4 &&
        matched == HotkeyAction::None) {
        return KeyDispatchRoute::SystemAltF4Passthrough;
    }

    return KeyDispatchRoute::NormalDispatch;
}

inline std::vector<HotkeyRule> GetDefaultHotkeyRules() {
    return {
        // Exit (Preserve Esc, and add issue requested modern combos: Ctrl+W, Alt+F4, MButton)
        { HotkeyAction::Exit,                     { VK_ESCAPE, 0 } },
        { HotkeyAction::Exit,                     { 'W', 1 /* Ctrl */ } },
        { HotkeyAction::Exit,                     { VK_F4, 4 /* Alt */ } },
        { HotkeyAction::Exit,                     { VK_MBUTTON, 0 } },

        // Navigation (Strictly match b2d9198: Right/Left arrow, PageDown/PageUp, Home/End, ]/[ for sibling folders)
        { HotkeyAction::NavNext,                  { VK_RIGHT, 0 } },
        { HotkeyAction::NavNext,                  { VK_NEXT, 0 /* PageDown */ } },
        { HotkeyAction::NavPrev,                  { VK_LEFT, 0 } },
        { HotkeyAction::NavPrev,                  { VK_PRIOR, 0 /* PageUp */ } },
        { HotkeyAction::NavFirst,                 { VK_HOME, 0 } },
        { HotkeyAction::NavLast,                  { VK_END, 0 } },
        { HotkeyAction::NavNextFolder,            { VK_OEM_6, 0 /* ']' */ } },
        { HotkeyAction::NavPrevFolder,            { VK_OEM_4, 0 /* '[' */ } },

        // Zoom (Strictly match b2d9198: +/-, Numpad +/-, Up/Down, Z for 100%, F for Fit)
        { HotkeyAction::ZoomIn,                   { VK_OEM_PLUS, 0 } },
        { HotkeyAction::ZoomIn,                   { VK_ADD, 0 } },
        { HotkeyAction::ZoomIn,                   { VK_UP, 0 } },
        { HotkeyAction::ZoomInFine,               { VK_OEM_PLUS, 1 /* Ctrl */ } },
        { HotkeyAction::ZoomOut,                  { VK_OEM_MINUS, 0 } },
        { HotkeyAction::ZoomOut,                  { VK_SUBTRACT, 0 } },
        { HotkeyAction::ZoomOut,                  { VK_DOWN, 0 } },
        { HotkeyAction::ZoomOutFine,              { VK_OEM_MINUS, 1 /* Ctrl */ } },
        { HotkeyAction::Zoom100,                  { 'Z', 0 } },
        { HotkeyAction::ZoomFit,                  { 'F', 0 } },
        { HotkeyAction::ZoomFitWindow,            { 0, 0 } },
        { HotkeyAction::ZoomFill,                 { 0, 0 } },
        { HotkeyAction::SmartZoom,                { 0, 0 } },
        { HotkeyAction::Loupe,                    { 'L', 0 } },

        // Transform (Strictly match b2d9198: R, Shift+R, H, V)
        { HotkeyAction::RotateCW,                 { 'R', 0 } },
        { HotkeyAction::RotateCCW,                { 'R', 2 /* Shift */ } },
        { HotkeyAction::FlipH,                    { 'H', 0 } },
        { HotkeyAction::FlipV,                    { 'V', 0 } },

        // Animation / Multi-page (Space, Alt+Right, Alt+Left, Backspace)
        { HotkeyAction::ToggleAnimation,          { VK_SPACE, 0 } },
        { HotkeyAction::AnimNextFrame,            { VK_RIGHT, 4 /* Alt */ } },
        { HotkeyAction::AnimPrevFrame,            { VK_LEFT, 4 /* Alt */ } },
        { HotkeyAction::ToggleBookMode,           { VK_BACK, 0 } },

        // View Modes (Strictly match b2d9198: T, Shift+T, Tab, I, M, F11, Ctrl+F11, F10, S, D)
        { HotkeyAction::ToggleGallery,            { 'T', 0 } },
        { HotkeyAction::ToggleFilmstrip,          { 'T', 2 /* Shift */ } },
        { HotkeyAction::ToggleInfoPanel,          { VK_TAB, 0 } },
        { HotkeyAction::ToggleExifPanel,          { 'I', 0 } },
        { HotkeyAction::ToggleMinimap,            { 'M', 0 } },
        { HotkeyAction::ToggleFullscreen,         { VK_F11, 0 } },
        { HotkeyAction::ToggleSpan,               { VK_F11, 1 /* Ctrl */ } },
        { HotkeyAction::ToggleSlideshow,          { VK_F10, 0 } },
        { HotkeyAction::ToggleSettings,           { 'S', 0 } },
        { HotkeyAction::RenderRaw,                { 'D', 0 } },

        // Ratings (Numpad 0..5 and Main Keyboard 0..5)
        { HotkeyAction::Rate0,                    { VK_NUMPAD0, 0 } },
        { HotkeyAction::Rate1,                    { VK_NUMPAD1, 0 } },
        { HotkeyAction::Rate2,                    { VK_NUMPAD2, 0 } },
        { HotkeyAction::Rate3,                    { VK_NUMPAD3, 0 } },
        { HotkeyAction::Rate4,                    { VK_NUMPAD4, 0 } },
        { HotkeyAction::Rate5,                    { VK_NUMPAD5, 0 } },
        { HotkeyAction::Rate0,                    { '0', 0 } },
        { HotkeyAction::Rate1,                    { '1', 0 } },
        { HotkeyAction::Rate2,                    { '2', 0 } },
        { HotkeyAction::Rate3,                    { '3', 0 } },
        { HotkeyAction::Rate4,                    { '4', 0 } },
        { HotkeyAction::Rate5,                    { '5', 0 } },

        // File Operations (Strictly match b2d9198: O, E, F2, Del, Ctrl+C, Ctrl+Shift+C, Ctrl+Alt+C, Ctrl+Enter, Ctrl+S, Ctrl+P, Ctrl+Z)
        { HotkeyAction::OpenFile,                 { 'O', 0 } },
        { HotkeyAction::EditFile,                 { 'E', 0 } },
        { HotkeyAction::RenameFile,               { VK_F2, 0 } },
        { HotkeyAction::DeleteFile,               { VK_DELETE, 0 } },
        { HotkeyAction::CopyPixels,               { 'C', 1 /* Ctrl */ } },
        { HotkeyAction::CopyFileItem,             { 'C', 3 /* Ctrl+Shift */ } },
        { HotkeyAction::CopyPath,                 { 'C', 5 /* Ctrl+Alt */ } },
        { HotkeyAction::ShowInExplorer,           { VK_RETURN, 1 /* Ctrl */ } },
        { HotkeyAction::SaveAs,                   { 'S', 1 /* Ctrl */ } },
        { HotkeyAction::Print,                    { 'P', 1 /* Ctrl */ } },
        { HotkeyAction::Undo,                     { 'Z', 1 /* Ctrl */ } },

        // Crop, Tools, Plugins (Strictly match b2d9198: X, C, Shift+C, Ctrl+T, F1, Shift+S, A)
        { HotkeyAction::EnterCropMode,            { 'X', 0 } },
        { HotkeyAction::ToggleCompare,            { 'C', 0 } },
        { HotkeyAction::ComparePair,              { 'C', 2 /* Shift */ } },
        { HotkeyAction::AlwaysOnTop,              { 'T', 1 /* Ctrl */ } },
        { HotkeyAction::ToggleDebugHud,           { VK_F12, 0 } },
        { HotkeyAction::ToggleOverlay,            { 'O', 3 /* Ctrl+Shift */ } },
        { HotkeyAction::OverlayAlphaUp,           { VK_UP, 4 /* Alt */ } },
        { HotkeyAction::OverlayAlphaDown,         { VK_DOWN, 4 /* Alt */ } },
        { HotkeyAction::OverlayTogglePassthrough, { VK_ESCAPE, 2 /* Shift */ } },
        { HotkeyAction::Help,                     { VK_F1, 0 } },
        { HotkeyAction::SuperResolution,          { 'S', 2 /* Shift */ } },
        { HotkeyAction::AiAction,                 { 'A', 0 } },
        { HotkeyAction::OcrText,                  { 'O', 4 /* Alt */ } },
        { HotkeyAction::IndexerRelated,           { 'D', 4 /* Alt */ } },

        // Panning (Strictly match b2d9198: Ctrl + Arrows, Ctrl+Shift + Arrows)
        { HotkeyAction::PanUp,                    { VK_UP, 1 /* Ctrl */ } },
        { HotkeyAction::PanDown,                  { VK_DOWN, 1 /* Ctrl */ } },
        { HotkeyAction::PanLeft,                  { VK_LEFT, 1 /* Ctrl */ } },
        { HotkeyAction::PanRight,                 { VK_RIGHT, 1 /* Ctrl */ } },
        { HotkeyAction::PanUpFast,                { VK_UP, 3 /* Ctrl+Shift */ } },
        { HotkeyAction::PanDownFast,              { VK_DOWN, 3 /* Ctrl+Shift */ } },
        { HotkeyAction::PanLeftFast,              { VK_LEFT, 3 /* Ctrl+Shift */ } },
        { HotkeyAction::PanRightFast,             { VK_RIGHT, 3 /* Ctrl+Shift */ } },
    };
}

[[nodiscard]] constexpr bool IsMouseHotkeyVK(uint16_t vk) noexcept {
    return vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2;
}

[[nodiscard]] inline bool IsDefaultHotkeyRule(HotkeyAction action, const KeyCombo& combo) noexcept {
    static const std::vector<HotkeyRule> kDefaultRules = GetDefaultHotkeyRules();
    for (const auto& r : kDefaultRules) {
        if (r.action == action && r.combo == combo) return true;
    }
    return false;
}

// Formats a concise context menu shortcut label from live HotkeyRules.
// Prefers user-customized bindings over default bindings when multiple rules exist,
// and combines a mouse binding with a keyboard binding (e.g. "MButton/Ctrl+Q").
[[nodiscard]] inline std::wstring FormatMenuShortcut(
    std::span<const HotkeyRule> rules,
    HotkeyAction action) {
    if (action == HotkeyAction::None) return {};

    KeyCombo defaultKeyboard{};
    KeyCombo customKeyboard{};
    KeyCombo defaultMouse{};
    KeyCombo customMouse{};

    for (const auto& r : rules) {
        if (r.action != action || r.combo.IsEmpty()) continue;
        const bool isDefault = IsDefaultHotkeyRule(action, r.combo);
        if (IsMouseHotkeyVK(r.combo.virtualKey)) {
            if (!isDefault) {
                if (customMouse.IsEmpty()) customMouse = r.combo;
            } else {
                if (defaultMouse.IsEmpty()) defaultMouse = r.combo;
            }
        } else {
            if (!isDefault) {
                if (customKeyboard.IsEmpty()) customKeyboard = r.combo;
            } else {
                if (defaultKeyboard.IsEmpty()) defaultKeyboard = r.combo;
            }
        }
    }

    const KeyCombo bestMouse = !customMouse.IsEmpty() ? customMouse : defaultMouse;
    const KeyCombo bestKey   = !customKeyboard.IsEmpty() ? customKeyboard : defaultKeyboard;

    if (!bestMouse.IsEmpty() && !bestKey.IsEmpty()) {
        std::wstring res = KeyComboToString(bestMouse);
        res += L'/';
        res += KeyComboToString(bestKey);
        return res;
    }
    if (!bestKey.IsEmpty()) return KeyComboToString(bestKey);
    if (!bestMouse.IsEmpty()) return KeyComboToString(bestMouse);
    return {};
}

/// <summary>
/// Application configuration (for future settings menu)
/// </summary>
struct AppConfig {
    // --- General ---
    int Language = 0;                   // 0=Auto, 1=EN, 2=CN
    bool SingleInstance = false;
    bool CheckUpdates = true;
    int UpdateChannel = 0;              // 0=Stable, 1=Pre-release
    std::wstring LastUpdateChannelCheckVer; // App version calibrated against remote channels
    bool AutoUpdatePlugins = false;     // Optional silent background update for installed plugins
    std::wstring LastPluginCheckAppVer; // App version at last plugin update check (for post-upgrade notice)
    bool NavLoop = true;                // Loop at limits (Global or Folder)
    bool NavTraverse = false;           // Traverse into subfolders & archives within current folder
    bool NavCrossSibling = false;       // Auto-switch to adjacent sibling folder/archive at playlist boundary
    int SortOrder = 0;                  // 0=Auto(Name), 1=Name, 2=Modified, 3=DateTaken, 4=Size, 5=Type
    bool SortDescending = false;
    bool SortArchivesByNameAscending = true;
    bool ConfirmDelete = true;
    bool PortableMode = false;
    int UIScalePreset = 0;               // 0=Auto(DPI), 1=75%, 2=90%, 3=100%, 4=110%, 5=125%, 6=150%, 7=175%, 8=200%, 9=225%, 10=250%, 11=300%

    // --- View ---
    int ThemeMode = 0;                  // 0=Auto, 1=Dark, 2=Light
    int AccentMode = 0;                 // 0=System, 1=Custom
    int WindowBorderAccentMode = 0;     // 0=Follow System (ColorPrevalence), 1=Follow Theme Accent, 2=Off (Gray)
    float ThemeCustomAccentR = 0.00f;   // Custom Accent Color (used when AccentMode == 1)
    float ThemeCustomAccentG = 0.47f;
    float ThemeCustomAccentB = 0.84f;
    float ThemeCustomTextR = 1.0f;      // Legacy Custom Text Color (kept for .ini/.qvtheme migration)
    float ThemeCustomTextG = 1.0f;
    float ThemeCustomTextB = 1.0f;
    int MenuBackdropStyle = 0;          // 0=Acrylic, 1=Mica, 2=Mica Alt

    // --- Geek Glass Pipeline ---
    bool GlassShowBorders = true;         // Global toggle for UI Borders
    bool EnableGeekGlass = true;           // Master switch (fallback to pure colors)
    bool GlassUIAnimations = true;         // UI animations (0ms hard cut if false)
    float GlassBlurSigma = 3.0f;           // Blur radius (5.0f to 40.0f)
    float GlassTintAlpha = 0.65f;          // Tint layer opacity (0.05 - 1.0, floor at 5% for safety)
    float GlassSpecularOpacity = 0.15f;    // Diagonal highlight intensity (0.0 - 0.5)
    float GlassShadowOpacity = 0.45f;      // Drop shadow intensity (0.0 - 1.0)
    float GlassOsdOpacity = 30.0f;         // OSD Level (0-100 %)
    float GlassPanelsOpacity = 45.0f;      // Toolbar & Panels Level (0-100 %)
    float GlassModalsOpacity = 55.0f;      // Modals & Settings Level (0-100 %)
    float GlassMenusOpacity = 15.0f;       // Context Menus Level (0-100 %)
    int GlassVectorStrokeWeightIndex = 1;  // 0: Standard (1.5px), 1: Fine (1.0px)

    // --- Backup for Glass Toggling ---
    float GlassBlurSigmaBackup = 3.0f;
    float GlassTintAlphaBackup = 0.65f;
    float GlassSpecularOpacityBackup = 0.15f;
    float GlassShadowOpacityBackup = 0.45f;
    float GlassOsdOpacityBackup = 30.0f;
    float GlassPanelsOpacityBackup = 45.0f;
    float GlassModalsOpacityBackup = 55.0f;
    float GlassMenusOpacityBackup = 15.0f;

    // --- Geek Glass Tint Customization ---
    int GlassTintProfile = 0;              // 0=Auto, 1=Custom
    float GlassCustomTintR = 0.5f;
    float GlassCustomTintG = 0.5f;
    float GlassCustomTintB = 0.5f;

    int CanvasColor = 2;                // 0=Black, 1=White, 2=Grid, 3=Custom, 4=Effects
    int CanvasEffectStyle = 0;          // 0=Mica, 1=Mica Alt, 2=Acrylic
    float CanvasCustomR = 0.2f;         // Custom color RGB (0.0-1.0)
    float CanvasCustomG = 0.2f;
    float CanvasCustomB = 0.2f;
    bool CanvasShowGrid = false; // Overlay grid
    bool AlwaysOnTop = false;
    int OpenFullScreenMode = 0;         // 0=Off, 1=Large Only, 2=All
    bool LockWindowSize = false;
    bool ShowOSD = true;
    bool AutoHideWindowControls = true;
    bool LockBottomToolbar = false;
    bool EnableCrossMonitor = false; // [Phase 2] Cross-Monitor Spanning
    int ExifPanelMode = 0;              // 0=Off, 1=Lite, 2=Full (startup default)
    int ToolbarInfoDefault = 0;         // 0=Lite, 1=Full (toolbar button default)
    wchar_t CustomLiteTags[256] = L"ISO, Aperture, Shutter, Date"; // Using array for easier serialization or wstring
    bool RoundedCorners = true; // [v3.1.2] Toggle rounded corners
    bool EnableAmbientDimmer = true;    // [v9.0] Toggle background overlay for modals
    int FullScreenZoomMode = 1;         // 0=Fit, 1=Auto, 2=Fill, 3=Actual 100%, 4=Keep Zoom (Fullscreen/Maximized/Slideshow/Locked Window)

    // --- Window Size Limits ---
    float WindowMinSize = 0.0f;         // Minimum window size (0 means auto-calculate from UI controls)
    float WindowMaxSizePercent = 80.0f; // Maximum window size percentage relative to monitor (default 80%)

    // --- Window Lock Behaviors ---
    bool KeepWindowSizeOnNav = false;
    bool RememberLastWindowSizeAndPosition = false;

    // Derived from FullScreenZoomMode (Fit=0 or Fill=2 allow upscaling small images in locked windows)
    [[nodiscard]] constexpr bool AllowUpscaleSmallImagesWhenLocked() const noexcept {
        return FullScreenZoomMode == 0 || FullScreenZoomMode == 2;
    }

    int ShowBorderIndicator = 1; // 0=Off, 1=Accent (Follow Theme Accent), 2=Custom Color
    float BorderIndicatorCustomR = 0.20f;
    float BorderIndicatorCustomG = 0.60f;
    float BorderIndicatorCustomB = 1.00f;
    int ShowNavigator = 0; // 0=Auto, 1=On, 2=Off
    float NavigatorOffsetX = 12.0f;
    float NavigatorOffsetY = 44.0f;
    int NavigatorAlignX = 1; // 0=Left, 1=Right
    int NavigatorAlignY = 0; // 0=Top, 1=Bottom

    // --- Info Panel Position ---
    float InfoPanelX = 16.0f;
    float InfoPanelY = 32.0f;
    int InfoPanelAlignX = 0; // 0=Left, 1=Right
    int InfoPanelAlignY = 0; // 0=Top, 1=Bottom

    // --- Control ---
    int ZoomModeIn = 0;                 // 0=Auto, 1=Linear, 2=Nearest, 3=High Quality Cubic, 4=AMD FSR 1.0
    int ZoomModeOut = 0;                // 0=Auto, 1=Linear, 2=Nearest, 3=High Quality Cubic
    float FsrSharpness = 0.20f;         // 0.0f to 1.0f (RCAS sharpness for AMD FSR 1.0)
    int SrDebounceDelayMs = 3000;       // 0ms to 5000ms delay after zoom settle before neural SR triggers (Default 3s)
    float SrAutoTriggerMaxSourceMp = 1.0f; // 0.1MP to 16.0MP max source image size for auto SR trigger (16.0 = unlimited, Default 1.0MP)
    int SrAutoTriggerMaxWidth = 1080;      // 0 to 8192 px max source width for auto SR trigger (0 = unlimited, Default 1080)
    int SrAutoTriggerMaxHeight = 1080;     // 0 to 8192 px max source height for auto SR trigger (0 = unlimited, Default 1080)
    bool InvertWheel = false;
    bool BookModeWheelNavigate = false; // Auto-map unmodified vertical wheel to page-flip in Book/Comic mode
    int WheelActionMode = 0;            // 0=Zoom, 1=Navigate
    int ThumbWheelMode = 0;             // 0=Navigate, 1=Zoom
    int DoubleClickMode = 0;            // 0=Smart, 1=WheelMode1, 2=WheelMode2, 3=None
    bool InvertXButton = false;          // Invert mouse forward/back buttons for navigation
    bool MouseAnchoredWindowZoom = false; // Expand window toward the mouse position during zoom
    bool RightButtonDragZoom = true;      // Hold right button and drag vertically to zoom
    float WheelZoomSpeed = 10.0f;         // 5.0f to 50.0f (percentage)
    float RightDragZoomSpeed = 1.0f;      // 0.1f to 3.0f (multiplier)

    // --- Loupe (hold-key magnifier; e.g. for checking focus while culling) ---
    // The activation key is the rebindable HotkeyAction::Loupe binding.
    bool LoupeEnabled = true;             // Master toggle for the loupe
    int LoupeShape = 0;                   // Magnifier shape: 0 = Square (with rounded corners), 1 = Circle, 2 = Whole Viewport
    float LoupeSizeRatio = 0.25f;         // Loupe box edge as a fraction of the viewport's short side (resolution-adaptive)
    float LoupeZoom = 1.0f;               // Magnification vs actual image pixels (1.0 = 100%)
    MouseAction LeftDragAction = MouseAction::WindowDrag;
    MouseAction MiddleDragAction = MouseAction::PanImage;
    MouseAction MiddleClickAction = MouseAction::ExitApp;

    // --- Mouse Gesture Rules Customization ---
    std::vector<MouseGestureRule> MouseGestures = GetDefaultMouseGestures();

    // --- Radial Gesture Wheel Customization ---
    int GestureWheelMode = 0;         // 0 = 4-way, 1 = 8-way
    int GestureWheelTriggerMode = 0;  // 0 = Release, 1 = Crossing
    std::array<int, 4> GestureWheelActions4 = GetDefaultGestureWheelActions4();
    std::array<int, 8> GestureWheelActions8 = GetDefaultGestureWheelActions8();

    int GetGestureWheelSectorCount() const noexcept {
        return (GestureWheelMode == 1) ? 8 : 4;
    }

    MouseActionTarget GetGestureWheelSlotAction(int sectorIndex) const noexcept {
        if (GestureWheelMode == 1) {
            if (sectorIndex < 0 || sectorIndex >= 8) return MouseActionTarget::None;
            const auto act = static_cast<MouseActionTarget>(GestureWheelActions8[static_cast<size_t>(sectorIndex)]);
            return IsGestureWheelSlotActionAllowed(act) ? act : MouseActionTarget::None;
        }
        if (sectorIndex < 0 || sectorIndex >= 4) return MouseActionTarget::None;
        const auto act = static_cast<MouseActionTarget>(GestureWheelActions4[static_cast<size_t>(sectorIndex)]);
        return IsGestureWheelSlotActionAllowed(act) ? act : MouseActionTarget::None;
    }

    void SetGestureWheelSlotAction(int sectorIndex, MouseActionTarget act) noexcept {
        const int sanitized = IsGestureWheelSlotActionAllowed(act)
            ? static_cast<int>(act)
            : static_cast<int>(MouseActionTarget::None);
        if (GestureWheelMode == 1) {
            if (sectorIndex >= 0 && sectorIndex < 8) {
                GestureWheelActions8[static_cast<size_t>(sectorIndex)] = sanitized;
            }
        } else {
            if (sectorIndex >= 0 && sectorIndex < 4) {
                GestureWheelActions4[static_cast<size_t>(sectorIndex)] = sanitized;
            }
        }
    }

    void ResetGestureWheelToDefault() noexcept {
        GestureWheelActions4 = GetDefaultGestureWheelActions4();
        GestureWheelActions8 = GetDefaultGestureWheelActions8();
    }

    const MouseGestureRule* FindMouseGesture(uint8_t modifiers, MouseTrigger trigger) const noexcept {
        uint8_t targetTrig = static_cast<uint8_t>(trigger);
        uint8_t targetMods = modifiers;
        if (trigger == MouseTrigger::RightHoldWheel) {
            targetMods |= MouseModMask::HoldRight;
            targetTrig = static_cast<uint8_t>(MouseTrigger::VerticalWheel);
        }
        for (const auto& rule : MouseGestures) {
            uint8_t rMods = 0;
            uint8_t rTrig = 0;
            rule.GetCanonicalKey(rMods, rTrig);
            if (rTrig == targetTrig && rMods == targetMods) {
                return &rule;
            }
        }
        return nullptr;
    }

    MouseActionTarget GetMouseGestureAction(uint8_t modifiers, MouseTrigger trigger) const noexcept {
        const auto* rule = FindMouseGesture(modifiers, trigger);
        return rule ? static_cast<MouseActionTarget>(rule->action) : MouseActionTarget::None;
    }

    bool HasAnyActiveMouseModMask(uint8_t modMask) const noexcept {
        for (const auto& rule : MouseGestures) {
            if (rule.action == static_cast<int>(MouseActionTarget::None)) continue;
            uint8_t rMods = 0;
            uint8_t rTrig = 0;
            rule.GetCanonicalKey(rMods, rTrig);
            if ((rMods & modMask) != 0) return true;
        }
        return false;
    }

    bool HasActiveMouseTrigger(MouseTrigger trigger) const noexcept {
        uint8_t targetTrig = static_cast<uint8_t>(trigger);
        for (const auto& rule : MouseGestures) {
            if (rule.action == static_cast<int>(MouseActionTarget::None)) continue;
            uint8_t rMods = 0;
            uint8_t rTrig = 0;
            rule.GetCanonicalKey(rMods, rTrig);
            if (rTrig == targetTrig) return true;
        }
        return false;
    }

    void NormalizeMouseGestures() {
        for (auto& rule : MouseGestures) {
            if (rule.trigger == static_cast<uint8_t>(MouseTrigger::RightHoldWheel)) {
                uint8_t holdR = static_cast<uint8_t>(MouseModifier::HoldRight);
                if (rule.mod1 == 0) {
                    rule.mod1 = holdR;
                    rule.trigger = static_cast<uint8_t>(MouseTrigger::VerticalWheel);
                } else if (rule.mod2 == 0) {
                    rule.mod2 = holdR;
                    rule.trigger = static_cast<uint8_t>(MouseTrigger::VerticalWheel);
                } else if (rule.mod1 == holdR || rule.mod2 == holdR) {
                    rule.trigger = static_cast<uint8_t>(MouseTrigger::VerticalWheel);
                }
            }
        }
    }

    std::vector<MouseGestureRule> GetGesturesForAction(MouseActionTarget act) const {
        std::vector<MouseGestureRule> res;
        for (const auto& r : MouseGestures) {
            if (r.action == static_cast<int>(act)) res.push_back(r);
        }
        return res;
    }

    void SetMouseGesture(uint8_t mod1, uint8_t mod2, MouseTrigger trigger, MouseActionTarget action) {
        MouseGestureRule newRule{ mod1, mod2, static_cast<uint8_t>(trigger), static_cast<int>(action) };
        uint8_t newMods = 0;
        uint8_t newTrig = 0;
        newRule.GetCanonicalKey(newMods, newTrig);
        for (auto& r : MouseGestures) {
            uint8_t rMods = 0;
            uint8_t rTrig = 0;
            r.GetCanonicalKey(rMods, rTrig);
            if (rTrig == newTrig && rMods == newMods) {
                r = newRule;
                return;
            }
        }
        MouseGestures.push_back(newRule);
    }

    void ResetMouseGesturesToDefault() {
        MouseGestures = GetDefaultMouseGestures();
    }

    void LoadMouseGesturePreset(int presetIndex) {
        if (presetIndex == 1) {
            MouseGestures = GetStandardViewerMouseGestures();
        } else if (presetIndex == 2) {
            MouseGestures = GetMinimalBrowserMouseGestures();
        } else {
            MouseGestures = GetDefaultMouseGestures();
        }
    }

    // --- Dynamic Multi-Binding Hotkey Rules Customization ---
    static constexpr int kCurrentHotkeyRulesMigrationVer = 1;
    int HotkeyRulesMigrationVer = kCurrentHotkeyRulesMigrationVer;
    std::vector<HotkeyRule> HotkeyRules = GetDefaultHotkeyRules();

    // One-time migration for existing INI configs when new default hotkeys are introduced.
    // Respects user removals once migrated and never steals combos already bound elsewhere.
    static bool ApplyHotkeyRulesMigrations(std::vector<HotkeyRule>& rules, int& migrationVer) {
        bool changed = false;
        auto addIfFree = [&](HotkeyAction act, const KeyCombo& combo) {
            for (const auto& r : rules) {
                if (r.action == act || r.combo == combo) return;
            }
            rules.push_back({ act, combo });
            changed = true;
        };
        if (migrationVer < 1) {
            addIfFree(HotkeyAction::NavNextFolder, { VK_OEM_6, 0 });
            addIfFree(HotkeyAction::NavPrevFolder, { VK_OEM_4, 0 });
            migrationVer = 1;
        }
        return changed;
    }

    std::vector<KeyCombo> GetCombosForAction(HotkeyAction act) const {
        std::vector<KeyCombo> res;
        for (const auto& r : HotkeyRules) {
            if (r.action == act && !r.combo.IsEmpty()) res.push_back(r.combo);
        }
        return res;
    }

    void AddHotkeyRule(HotkeyAction act, const KeyCombo& combo) {
        if (combo.IsEmpty()) return;
        for (const auto& r : HotkeyRules) {
            if (r.action == act && r.combo == combo) return; // Already exists
        }
        HotkeyRules.push_back({ act, combo });
    }

    void RemoveHotkeyRule(HotkeyAction act, const KeyCombo& combo) {
        for (auto it = HotkeyRules.begin(); it != HotkeyRules.end(); ) {
            if (it->action == act && it->combo == combo) {
                it = HotkeyRules.erase(it);
            } else {
                ++it;
            }
        }
    }

    void ResetHotkeyRulesToDefault() {
        HotkeyRules = GetDefaultHotkeyRules();
        HotkeyRulesMigrationVer = kCurrentHotkeyRulesMigrationVer;
    }

    bool HasMouseGesture(uint8_t modifiers, MouseTrigger trigger) const noexcept {
        return FindMouseGesture(modifiers, trigger) != nullptr;
    }

    template <typename HotkeysArray>
    void SyncLegacyHotkeysArray(HotkeysArray& hotkeys) const noexcept {
        for (size_t i = 1; i < hotkeys.size(); ++i) {
            HotkeyAction act = hotkeys[i].action;
            KeyCombo first{};
            for (const auto& r : HotkeyRules) {
                if (r.action == act && !r.combo.IsEmpty()) {
                    first = r.combo;
                    break;
                }
            }
            hotkeys[i].combo = first;
        }
    }

    void SyncMiddleClickHotkeyFromGestures() {
        // Keep Exit VK_MBUTTON hotkey rule synchronized with unmodified MiddleClick mouse gesture
        const auto* mClick = FindMouseGesture(MouseModMask::None, MouseTrigger::MiddleClick);
        if (mClick && mClick->action == static_cast<int>(MouseActionTarget::ExitApp)) {
            AddHotkeyRule(HotkeyAction::Exit, { VK_MBUTTON, 0 });
        } else {
            RemoveHotkeyRule(HotkeyAction::Exit, { VK_MBUTTON, 0 });
        }
    }
    bool EdgeNavClick = false;
    bool EscExitInFullscreen = false;   // Allow pure ESC to exit app directly in fullscreen when ESC is bound to Exit
    int ClickNavZone = 0;               // 0=Edge, 1=SplitHalf (left/right half of viewport)
    int SplitNavDblClickDelayMs = 220;  // 100~500ms deferred arbitration delay when LeftDblClick is bound
    bool DisableEdgeNavInCompare = true;
    int NavIndicator = 0;               // 0=Arrow, 1=Cursor, 2=None
    int GalleryTriggerMode = 1;         // 0=Hover Auto, 1=Hover Hotspot Delay, 2=Click Hotspot
    bool AlwaysShowFilmstrip = false;  // Keep top filmstrip permanently pinned/visible on startup and image open
    bool GalleryExpandOnClickOnly = true; // Require click on expand arrow to avoid accidental hover
    bool GalleryKeepVisibleOnThumbnailClick = false;
    float GalleryTriggerAreaHeight = 20.0f; // Auto hover trigger zone height in logical pixels (5 ~ 100)
    float GalleryDwellTime = 0.18f;        // Dwell time for hotspot hover / expand hotspot in seconds (0.05 ~ 2.0)
    float GalleryExitDelay = 0.80f;        // Exit dismissal delay in seconds (0.10 ~ 3.0)
    int GalleryThumbnailSize = 0;       // 0=Auto(140px), 80~300=explicit pixel size
    float GalleryFilmstripHeight = 140.0f; // Preferred height of filmstrip in logical pixels
    float GalleryMinSize = 600.0f;      // FullGrid expand target, physical window px (2-col min … work-area max)
    int GalleryViewStyle = 0;           // 0=Grid, 1=Detail
    float GalleryBackdropOpacity = 0.0f;// 0.0=Follow global, 10.0~100.0=Explicit percentage
    uint32_t GalleryDetailColumnsMask = 0x3Fu; // bit0:Res, bit1:Size, bit2:Format, bit3:Location, bit4:Modified, bit5:Entropy
    int PrefetchGear = 1;               // 0=Off, 1=Auto, 2=Eco, 3=Balanced, 4=Ultra
    int MemoryReclaimStrategy = 0;      // 0=Smart, 1=Aggressive, 2=OnDemand
    
    // --- Slideshow ---
    int SlideshowIntervalMs = 3000;      // Default 3s
    int SlideshowImmersiveMode = 1;      // 0=Normal Fullscreen, 1=Picasa Spotlight
    int SlideshowTransitionMode = 1;     // 0=None, 1=Alpha Fade, 2=Zoom In
    
    // --- Image & Edit ---
    bool AutoRotate = true;
    bool ColorManagement = true;         // Master toggle for Color Management System
    int CmsRenderingIntent = 1;          // 0=Perceptual, 1=Relative Colorimetric
    int HdrToneMappingMode = 0;          // 0=Spline, 1=Colorimetric, 2=Legacy Reinhard
    float HdrSplineKnee = 0.0f;          // 0 = Auto. Configurable knee point for Spline mode.
    float HdrPeakNitsOverride = 0.0f;    // 0 = Auto. >0 overrides display peak luminance.
    float HdrPeakPercentile = 100.0f;    // 100.0 = Absolute Peak. 99.995 = discard top 0.005% of pixels.
    int AdvancedColorMode = 2;           // 0=Off, 1=On, 2=Auto (HDR / FP16 scRGB pipeline)
    float Exposure = 1.0f;               // Exposure Compensation (0.18 - 10.0)
    float HdrDesatThreshold = 0.18f;     // Highlight Desaturation Threshold (0.0 - 1.0)
    float HdrMaxDesat = 0.75f;           // Maximum Desaturation Strength (0.0 - 1.0)
    int CmsDefaultFallback = 0;          // Fallback for untagged images: 0=sRGB, 1=P3, 2=AdobeRGB, 3=ProPhoto
    std::wstring CustomSoftProofProfile; // Path to user-selected ICC file for soft proofing
    int GamutWarningMode = 1;             // 0=Off, 1=SoftProof, 2=All (Default: 1)
    bool GamutWarningAutoPrompt = true;  // Auto show overlay + blink when overflow is detected
    float GamutWarningColorR = 1.0f;
    float GamutWarningColorG = 0.12f;
    float GamutWarningColorB = 0.12f;
    std::wstring CustomEditorPath;       // Path to user-selected custom image editor executable
    bool EnableDebugFeatures = false; // Master switch for Debug HUD & Metrics (Zero Overhead when false)
    bool ShowDirtyRectButton = false; // [v3.5] Toggle visibility of the dirty rect debug button in animation mode
    
    // --- Fixed Zoom Levels ---
    bool UseFixedZoom = false;           // Fixed Zoom option
    std::wstring FixedZoomLevels = L"0.05,0.1,0.125,0.166,0.25,0.333,0.5,0.66,1,1.5,2,3,4,5,6,7,8,12,16,32,64,128";
    
    // --- Customizable Info Panel Lite ---
    std::wstring InfoPanelLiteItemsNormal = L"Zoom,Position,File,Size,Disk,Format";
    std::wstring InfoPanelLiteItemsCompare = L"File,Size,Disk,Sharp,Ent,BPP,Date";
    std::wstring InfoPanelFullItemsNormal = L"Histogram,File,Position,RAW,Rating,Size,Disk,Date,Camera,Exp,Lens,Focal,Profile,HDR,Flash,W.Bal,Meter,Prog,Program,Format,GPS";
    std::wstring InfoPanelFullItemsCompare = L"Histogram,File,RAW,Rating,Size,Disk,Date,Camera,Exp,Lens,Focal,Profile,HDR,Flash,W.Bal,Meter,Prog,Program,Format,Sharp,Ent,BPP,GPS";
    int InfoPanelScale = 0; // 0=Global, 1=100%, 2=125%, 3=150%, 4=175%, 5=200%
    std::wstring InfoPanelLiteSeparator = L" \u00b7 ";
    QuickView::ToolbarLayoutConfig ToolbarLayouts{};
    QuickView::ContextMenuLayoutConfig ContextMenuLayout{};
    
    // --- File Association & Registry Maintenance ---
    std::wstring LastRegisteredVersion;
    std::wstring LastRegisteredPath;
    std::wstring LastRegisteredAssocHash;
    bool FileAssocInitialized = false;
    std::wstring FileAssocExts;
    int FileAssocIconStyle = 0;         // 0=SystemNative, 1=QuickViewLogo
    bool FileAssocContextMenu = false;
    bool FileAssocAutoRepair = true;


    // Existing / Internal (Defaults for Runtime)
    bool AutoSaveOnSwitch = false;       
    bool AlwaysSaveLossless = false;     
    bool AlwaysSaveEdgeAdapted = false;  
    bool AlwaysSaveLossy = false;        
    bool ShowSavePrompt = true;          
    
    // Default States (User Preference)
    bool ShowInfoPanel = false;          
    bool InfoPanelExpanded = false;      
    bool ForceRawDecode = false;
    bool RenderRAW = false;
    float PanStepNormal = 20.0f;
    float PanStepFast = 100.0f;
    
    // [RAW+JPEG Pairing] Merge a same-name RAW + rendered preview image into
    // one logical photo (the RAW is hidden from the list). Default off so
    // behavior is identical to stock unless the user opts in.
    bool PairRawJpeg = false;
    std::wstring PairRawExtensions = L".jpg,.jpeg,.heic,.heif,.hif";
    int PairRawVerifyMode = 0;  // 0=Strict, 1=Relaxed (allow missing EXIF), 2=NameOnly
    int PairRawMultiMatch = 0;  // 0=StrictSingle (1:1 only), 1=PickByPriority

    // [OCR / Live Text]
    bool OcrAutoLiveText = false;
    bool DocumentSilentTextSelect = false;
    std::string OcrPreferredEngine;
    /// <summary>
    bool IsAdvancedColorEnabled(bool isSystemHdrActive) const {
        return AdvancedColorMode == 1 || (AdvancedColorMode == 2 && isSystemHdrActive);
    }

    /// <summary>
    /// Should auto-save for given quality?
    /// </summary>
    bool ShouldAutoSave(EditQuality quality) const {
        if (AutoSaveOnSwitch) return true;
        switch (quality) {
            case EditQuality::Lossless:
            case EditQuality::LosslessReenc:
                return AlwaysSaveLossless;
            case EditQuality::EdgeAdapted:
                return AlwaysSaveEdgeAdapted;
            case EditQuality::Lossy:
                return AlwaysSaveLossy;
            default:
                return false;
        }
    }

    /// <summary>
    /// Apply a theme preset: reset glass material parameters without overwriting accent color.
    /// </summary>
    void ApplyThemePreset(const ThemePreset& preset) {
        GlassBlurSigma = preset.blurSigma;
        GlassTintAlpha = preset.tintAlpha;
        GlassSpecularOpacity = preset.specularOpacity;
        GlassShadowOpacity = preset.shadowOpacity;
        GlassOsdOpacity = preset.osdOpacity;
        GlassPanelsOpacity = preset.panelsOpacity;
        GlassModalsOpacity = preset.modalsOpacity;
        GlassMenusOpacity = preset.menusOpacity;

        // Force reset the tint profile to Auto when resetting glass material
        GlassTintProfile = 0;
        GlassCustomTintR = preset.tintColor.r;
        GlassCustomTintG = preset.tintColor.g;
        GlassCustomTintB = preset.tintColor.b;
    }

    /// <summary>
    /// Clamp GlassTintAlpha to safety floor (5% minimum to prevent invisible menus).
    /// </summary>
    void EnforceGlassSafetyLimits() {
        GlassTintAlpha = (std::max)(0.01f, (std::min)(1.0f, GlassTintAlpha));
        GlassSpecularOpacity = (std::max)(0.0f, (std::min)(0.50f, GlassSpecularOpacity));
        GlassShadowOpacity = (std::max)(0.0f, (std::min)(1.0f, GlassShadowOpacity));
        GlassBlurSigma = (std::max)(1.0f, (std::min)(40.0f, GlassBlurSigma));
    }

    /// <summary>
    /// Helper to get the actual float value for vector stroke weight.
    /// </summary>
    float GetVectorStrokeWeight() const {
        return (GlassVectorStrokeWeightIndex == 1) ? 1.0f : 1.5f;
    }
};

// ============================================================================
// Crop & Region Selection State (6.31.0)
// ============================================================================
enum class RegionInteractionMode : uint8_t {
    Crop = 0,     // Physical crop mode (C key, green checkmark on toolbar)
    AiInpaint     // AI selection inpainting mode (No destructive crop, AI capsule)
};

struct CropState {
    RegionInteractionMode Mode = RegionInteractionMode::Crop;
    bool IsActive = false;
    bool IsDragging = false;
    bool IsQuickActionVisible = false;
    bool IsInputInvalid = false;
    
    // Coordinates in FULL IMAGE pixel space
    int CropLeft = 0;
    int CropTop = 0;
    int CropRight = 0;
    int CropBottom = 0;
    
    // UI Interaction states
    int ActiveHandle = -1; // -1: None, 0: TopLeft, 1: TopRight, 2: BottomLeft, 3: BottomRight, 4: Center (Move), 5: Top, 6: Bottom, 7: Left, 8: Right
    POINT DragStartMousePos = { 0, 0 };
    int DragStartCropLeft = 0;
    int DragStartCropTop = 0;
    int DragStartCropRight = 0;
    int DragStartCropBottom = 0;

    enum class InputField { None, Width, Height };
    InputField FocusedField = InputField::None;
    InputField HoverField = InputField::None;
    wchar_t InputBuffer[16] = { 0 };
    int InputLen = 0;
    D2D1_RECT_F WidthCapsuleRect = {};
    D2D1_RECT_F HeightCapsuleRect = {};

    // AI Inpaint Interactive Capsule states
    bool InpaintHoverExecute = false;
    bool InpaintHoverCancel = false;
    D2D1_RECT_F InpaintCapsuleRect = {};
    D2D1_RECT_F InpaintExecuteBtnRect = {};
    D2D1_RECT_F InpaintCancelBtnRect = {};

    // Pending Action Context when inpaint selection is triggered for a specific action
    std::string PendingActionId;
    std::wstring PendingCustomPrompt;

    bool ReachedEdgeX = false;
    bool ReachedEdgeY = false;

    // Preserved previous committed crop when re-entering Crop Mode for adjustment
    bool RestoresPriorEditCrop = false;
    float PriorEditCropLeft = 0.0f;
    float PriorEditCropTop = 0.0f;
    float PriorEditCropRight = 0.0f;
    float PriorEditCropBottom = 0.0f;

    void Reset() {
        Mode = RegionInteractionMode::Crop;
        IsActive = false;
        IsDragging = false;
        IsQuickActionVisible = false;
        IsInputInvalid = false;
        ReachedEdgeX = false;
        ReachedEdgeY = false;
        RestoresPriorEditCrop = false;
        PriorEditCropLeft = PriorEditCropTop = PriorEditCropRight = PriorEditCropBottom = 0.0f;
        CropLeft = CropTop = CropRight = CropBottom = 0;
        DragStartCropLeft = DragStartCropTop = DragStartCropRight = DragStartCropBottom = 0;
        DragStartMousePos = { 0, 0 };
        ActiveHandle = -1;
        FocusedField = InputField::None;
        HoverField = InputField::None;
        InputLen = 0;
        InputBuffer[0] = L'\0';
        WidthCapsuleRect = {};
        HeightCapsuleRect = {};

        InpaintHoverExecute = false;
        InpaintHoverCancel = false;
        InpaintCapsuleRect = {};
        InpaintExecuteBtnRect = {};
        InpaintCancelBtnRect = {};
        PendingActionId.clear();
        PendingCustomPrompt.clear();
    }
};

extern CropState g_cropState;

/// <summary>
/// View State (Zoom, Pan, Interaction)
/// </summary>
struct ViewState {
    float Zoom = 1.0f;
    float PanX = 0.0f;
    float PanY = 0.0f;
    bool IsDragging = false;
    bool IsInteracting = false;  // True during drag/zoom/resize for dynamic interpolation
    bool IsMiddleDragWindow = false;  // True when middle button is dragging window
    bool IsRightButtonDragZoom = false; // True when right button vertical drag is zooming
    bool IsRightButtonDown = false;     // Track pending right-click vs drag-zoom
    POINT LastMousePos = { 0, 0 };
    POINT DragStartPos = { 0, 0 };  // For click vs drag detection
    POINT RightDragZoomStartScreenPos = { 0, 0 }; // Stable screen-space anchor for right-drag zoom
    DWORD DragStartTime = 0;        // For click vs drag detection
    float RightDragZoomStartTotalScale = 1.0f;
    float RightDragZoomStartComparePrimaryZoom = 1.0f;
    float RightDragZoomStartCompareSecondaryZoom = 1.0f;
    POINT WindowDragStart = { 0, 0 }; // Window position at drag start
    POINT CursorDragStart = { 0, 0 }; // Cursor screen position at drag start
    int EdgeHoverState = 0; // -1=Left, 0=None, 1=Right
    int EdgeHoverLeft = 0;  // Compare: -1=Left, 0=None, 1=Right
    int EdgeHoverRight = 0; // Compare: -1=Left, 0=None, 1=Right
    float CompareSplitRatio = 0.5f;
    bool CompareActive = false;
    int ExifOrientation = 1; // EXIF Orientation (1-8, 1=Normal)
    bool IsPendingFullscreenExitDrag = false; // [Requirement] Exit fullscreen on drag
    bool IsDraggingInfoPanel = false;
    POINT InfoPanelDragAnchor = { 0, 0 };

    void Reset() {
        Zoom = 1.0f;
        PanX = 0.0f;
        PanY = 0.0f;
        IsDragging = false;
        IsInteracting = false;
        IsMiddleDragWindow = false;
        IsRightButtonDragZoom = false;
        IsRightButtonDown = false;
        RightDragZoomStartScreenPos = { 0, 0 };
        RightDragZoomStartTotalScale = 1.0f;
        RightDragZoomStartComparePrimaryZoom = 1.0f;
        RightDragZoomStartCompareSecondaryZoom = 1.0f;
        EdgeHoverState = 0;
        EdgeHoverLeft = 0;
        EdgeHoverRight = 0;
        CompareSplitRatio = 0.5f;
        CompareActive = false;
        ExifOrientation = 1;
        IsPendingFullscreenExitDrag = false;
        IsDraggingInfoPanel = false;
        InfoPanelDragAnchor = { 0, 0 };
    }
};

// Animation state
struct AnimationPlaybackState {
    bool IsAnimated = false;          
    bool IsPlaying = true;            
    bool InspectorMode = false;     // Professional Tools
    bool ShowDirtyRect = false;

    // System
    uint32_t CurrentFrameIndex = 0;
    uint32_t TotalFrames = 1;
    uint32_t CurrentFrameDelayTime = 0;
    QuickView::FrameDisposalMode CurrentDisposal = QuickView::FrameDisposalMode::Keep;
    
    bool IsScrubbing = false;
    float ScrubberHoverPercent = -1.0f;
    
    // Dirty rect in image-space coordinates
    int DirtyRcLeft = 0, DirtyRcTop = 0, DirtyRcRight = 0, DirtyRcBottom = 0;
    bool HasDirtyRect = false;
    
    // Image-to-screen transform (for dirty rect overlay)
    float FitScale = 1.0f;
    float FitOffsetX = 0.0f;
    float FitOffsetY = 0.0f;
    
    // Original dimensions for DComp projection mapping
    float ImageWidth = 0.0f;
    float ImageHeight = 0.0f;
    float WindowWidth = 0.0f;
    float WindowHeight = 0.0f;
    
    void Reset() {
        IsAnimated = false;
        IsPlaying = true;
        InspectorMode = false;
        ShowDirtyRect = false;
        TotalFrames = 1;
        CurrentFrameIndex = 0;
        CurrentFrameDelayTime = 0;
        CurrentDisposal = QuickView::FrameDisposalMode::Keep;
        IsScrubbing = false;
        ScrubberHoverPercent = -1.0f;
        DirtyRcLeft = DirtyRcTop = DirtyRcRight = DirtyRcBottom = 0;
        HasDirtyRect = false;

        FitScale = 1.0f;
        FitOffsetX = FitOffsetY = 0.0f;
        ImageWidth = ImageHeight = WindowWidth = WindowHeight = 0.0f;
        }
};
extern AnimationPlaybackState g_animationState;

// Timer IDs
inline constexpr UINT_PTR IDT_ANIMATION = 105;
inline constexpr UINT_PTR IDT_SLIDESHOW = 106;
inline constexpr UINT_PTR IDT_ANIMATION_LEFT = 107;

// Slideshow state
struct SlideshowState {
    bool IsActive = false;
    bool IsPlaying = false;
    bool HasTimer = false;
    bool WasGalleryPinned = false;
    UINT_PTR TimerId = 0;
    
    // Cross-fade animation state
    bool IsFading = false;
    float FadeAlpha = 1.0f;        // 0.0 -> 1.0 during transition
    DWORD FadeStartTime = 0;
    std::wstring PrevImagePath;    // For cross-fading from previous image
    
    void Reset() {
        IsActive = false;
        IsPlaying = false;
        HasTimer = false;
        WasGalleryPinned = false;
        TimerId = 0;
        IsFading = false;
        FadeAlpha = 1.0f;
        FadeStartTime = 0;
        PrevImagePath.clear();
    }
};
extern SlideshowState g_slideshowState;

// Runtime State (Reset on Restart)
struct RuntimeConfig {
    bool LockWindowSize = false;
    bool ShowInfoPanel = false;
    bool InfoPanelExpanded = false;  // false=Lite, true=Full
    bool ShowHdrDetailsExpanded = false;
    bool ShowCompareInfo = false;
    int CompareHudMode = 1; // 0=Lite, 1=Normal (fold identical & optics), 2=Full
    bool ForceRawDecode = false;
    bool RenderRAW = false;

    // Feature Toggles (Temporary Session Flags)
    int PixelArtModeOverride = 0; // 0=None, 1=Force ON, 2=Force OFF
    int CmsModeOverride = -1;     // -1=Auto, 0=Unmanaged, 1=Auto(Explicit), 2=sRGB, 3=P3, etc

    // Navigation & Sort Session Overrides
    bool NavLoop = true;          // Sync from AppConfig
    bool NavTraverse = false;     // Sync from AppConfig
    bool NavCrossSibling = false; // Sync from AppConfig
    int SortOrder = 0;            // Sync from AppConfig
    bool SortDescending = false;  // Sync from AppConfig

    // Soft Proofing (Temporary Session Flags)
    bool EnableSoftProofing = false;
    std::wstring SoftProofProfilePath; // Currently active proofing ICC path
    bool ShowGamutWarningOverlay = false;

    float InfoPanelX = 16.0f;
    float InfoPanelY = 32.0f;
    int InfoPanelAlignX = 0; // 0=Left, 1=Right
    int InfoPanelAlignY = 0; // 0=Top, 1=Bottom

    // Overlay (Tracing) Mode
    OverlayState OverlayModeState = OverlayState::Normal;
    BYTE OverlayAlpha = 128;           // Current opacity (0-255), default ~50%
    bool WasAlwaysOnTopBeforeOverlay = false; // Restore topmost state on exit

    // Verification Flags (Phase 5)
    bool EnableScout = true;
    bool EnableHeavy = true;
    bool ForceHdrSimulation = false; // [ctl5] Force HDR composition on SDR display
    
    // [Phase 7] Fit Stage - Screen Dimensions
    int screenWidth = 0;  // 0 = full decode (no scaling)
    int screenHeight = 0;
    
    // [Phase 2] Cross-Monitor Runtime State
    bool CrossMonitorMode = false;

    // [HUD V4] Pipeline Status
    bool LastFrameGpuToneMapped = false;
    std::vector<float> ParsedFixedZoomLevels = {};
    
    // CMS Helper
    int GetEffectiveCmsMode(bool masterToggle) const {
        if (CmsModeOverride != -1) return CmsModeOverride;
        return masterToggle ? 1 : 0; // Default to Auto (1) if master is on, else Unmanaged (0)
    }

    // Sync Helper
    void SyncFrom(const AppConfig& cfg) {
        LockWindowSize = cfg.LockWindowSize;
        ShowInfoPanel = (cfg.ExifPanelMode > 0); // 0=Off, 1=Lite, 2=Full
        InfoPanelExpanded = (cfg.ExifPanelMode == 2); // 2=Full
        ForceRawDecode = cfg.ForceRawDecode;
        RenderRAW = cfg.RenderRAW;
        CrossMonitorMode = cfg.EnableCrossMonitor; // Init from config
        NavLoop = cfg.NavLoop;
        NavTraverse = cfg.NavTraverse;
        NavCrossSibling = cfg.NavCrossSibling;
        SortOrder = cfg.SortOrder;
        SortDescending = cfg.SortDescending;
        InfoPanelX = cfg.InfoPanelX;
        InfoPanelY = cfg.InfoPanelY;
        InfoPanelAlignX = cfg.InfoPanelAlignX;
        InfoPanelAlignY = cfg.InfoPanelAlignY;
    }
};

extern RuntimeConfig g_runtime;
bool CheckWritePermission(const std::wstring& dir);
std::wstring GetConfigPath(bool forcePortableCheck = false);
void SaveConfig(); // Ensure visible
void SaveConfigSync();
void SaveMouseGesturesConfig();
void SaveHotkeysConfig();
void DeactivateLoupe();
void LoadConfig(); // Ensure visible
void ApplySortPreferences(int sortOrder, bool sortDescending, HWND hwnd);
void ParseFixedZoomLevels(); // Parse comma-separated fixed zoom levels
bool IsSystemLightTheme();
bool IsLightThemeActive();
void ApplyWindowTheme(HWND hwnd);
void SyncWindowDwmFrameAttributes(HWND hwnd, int activeOverride = -1);
void SyncWindowDwmTransitions(HWND hwnd);

// ============================================================================
// Contrast Compensation — Automatic dim text brightness adaptation
// ============================================================================
// When the glass background is extremely dark, secondary text (file paths,
// version numbers, hint text) needs a brightness boost to remain legible.
// Uses perceptual luminance: L = 0.2126R + 0.7152G + 0.0722B
inline float ComputePerceptualLuminance(const D2D1_COLOR_F& c) {
    return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
}

// Returns an appropriate dim text brightness (0.0-1.0) given the background luminance.
// Dark backgrounds → brighter dim text (up to 0.90), Light backgrounds → darker dim text (down to 0.40).
inline float GetContrastDimBrightness(float bgLuminance) {
    // Linear remap: [0.05, 0.20] → dim from 0.90 to 0.55
    constexpr float kLow = 0.05f;
    constexpr float kHigh = 0.20f;
    constexpr float kBrightDim = 0.90f; // Maximum brightness for dim text on ultra-dark
    constexpr float kNormalDim = 0.55f;  // Standard brightness for dim text

    if (bgLuminance < kLow) return kBrightDim;
    if (bgLuminance > kHigh) return kNormalDim;
    float t = (bgLuminance - kLow) / (kHigh - kLow);
    return kBrightDim + (kNormalDim - kBrightDim) * t;
}
