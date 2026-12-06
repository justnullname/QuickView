#pragma once

#include <windows.h>
#include <d2d1_2.h>
#include <array>
#include <string>
#include <vector>
#include <chrono>
#include "QuickView.h"
#include "PaneTypes.h"

// --- Dialog Definitions ---
enum class DialogResult { None, Yes, No, Cancel, Custom1, Custom2, Custom3, Custom4, Custom5, Custom6, Custom7, Custom8, Custom9, Custom10 };

struct DialogButton {
    DialogResult Result;
    std::wstring Text;
    bool IsDefault;
    DialogButton(DialogResult r, const wchar_t* t, bool d = false) : Result(r), Text(t), IsDefault(d) {}
    DialogButton(const DialogButton&) = default;
    DialogButton(DialogButton&&) = default;
    DialogButton& operator=(const DialogButton&) = default;
    DialogButton& operator=(DialogButton&&) = default;
};

struct DialogLayout {
    D2D1_RECT_F Box;
    D2D1_RECT_F Checkbox;
    D2D1_RECT_F Checkbox2;
    D2D1_RECT_F Input; 
    D2D1_RECT_F Choice;
    D2D1_RECT_F ChoicePopup;
    std::vector<D2D1_RECT_F> ChoiceItemRects;
    std::vector<D2D1_RECT_F> Buttons;
};

struct DialogState {
    bool IsVisible = false;
    std::wstring Title;
    std::wstring Message;
    std::wstring QualityText; 
    D2D1_COLOR_F AccentColor = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f);
    std::vector<DialogButton> Buttons;
    int SelectedButtonIndex = 0;
    bool HasCheckbox = false;
    std::wstring CheckboxText;
    bool IsChecked = false;

    bool HasCheckbox2 = false;
    std::wstring Checkbox2Text;
    bool IsChecked2 = false;
    
    // [Input Mode]
    bool HasInput = false;
    bool IsMultiLineInput = false;
    std::wstring InputText;
    HWND hEdit = nullptr;
    HWND hInputHost = nullptr; 
    WNDPROC oldEditProc = nullptr;
    HFONT hFont = nullptr;

    // [Choice / ComboBox Mode]
    bool HasChoice = false;
    std::vector<std::wstring> ChoiceOptions;
    int SelectedChoiceIndex = 0;
    bool IsChoiceDropdownOpen = false;
    int HoverChoiceIndex = -1;
    bool IsChoiceHovered = false;

    DialogResult FinalResult = DialogResult::None;
    bool UseCustomCenter = false;
    D2D1_POINT_2F CustomCenter = D2D1::Point2F(0.0f, 0.0f);

    /// Resets per-dialog content, mode flags, and interaction state (preserving UseCustomCenter/CustomCenter set prior to Show*).
    void ResetModeState() {
        Title.clear();
        Message.clear();
        QualityText.clear();
        Buttons.clear();
        SelectedButtonIndex = 0;
        HasCheckbox = false;
        CheckboxText.clear();
        IsChecked = false;
        HasCheckbox2 = false;
        Checkbox2Text.clear();
        IsChecked2 = false;
        HasInput = false;
        IsMultiLineInput = false;
        InputText.clear();
        hEdit = nullptr;
        hInputHost = nullptr;
        oldEditProc = nullptr;
        hFont = nullptr;
        HasChoice = false;
        ChoiceOptions.clear();
        SelectedChoiceIndex = 0;
        IsChoiceDropdownOpen = false;
        HoverChoiceIndex = -1;
        IsChoiceHovered = false;
        FinalResult = DialogResult::None;
    }
};

// --- Smooth Zoom Definitions ---
struct SmoothZoomState {
    bool Active = false;
    uint64_t ImageId = 0;
    bool AnimateWindow = false;
    bool HasAnchor = false;
    POINT AnchorScreenPt = { 0, 0 };
    RECT SourceWindowRect = { 0, 0, 0, 0 };
    RECT TargetWindowRect = { 0, 0, 0, 0 };
    float SourceZoom = 1.0f;
    float CurrentZoom = 1.0f;
    float CurrentPanX = 0.0f;
    float CurrentPanY = 0.0f;
    float TargetZoom = 1.0f;
    float TargetPanX = 0.0f;
    float TargetPanY = 0.0f;
    float AnchorImageX = 0.0f;
    float AnchorImageY = 0.0f;
    float LastWinW = 0.0f;
    float LastWinH = 0.0f;
    ULONGLONG LastTick = 0;

    void Reset();
};

// --- Compare Mode Definitions ---
enum class ViewMode {
    Single = 0,
    CompareSideBySide,
    CompareWipe
};

enum class ComparePane {
    Left = 0,
    Right
};


#include "EditState.h"

using CompareView = ViewState;

struct CompareState {
    ViewMode mode = ViewMode::Single;
    float splitRatio = 0.5f;
    bool syncZoom = true;
    bool syncPan = true;
    bool draggingDivider = false;
    ComparePane activePane = ComparePane::Right;
    ComparePane contextPane = ComparePane::Right;
    ComparePane selectedPane = ComparePane::Right;
    bool dirty = false;
    bool autoExpandedWindow = false;
    bool pendingSnap = false;
    float dividerOpacity = 0.0f;
    bool showDividerHandle = false;
};

// --- Loupe Definitions ---
// A press-and-hold magnifier that pops up under the cursor and shows the local
// region at actual pixels (e.g. for quickly confirming focus while culling).
// Activated by holding the HotkeyAction::Loupe key (rebindable, default 'L');
// follows the cursor while held and disappears on release. Works in Compare
// mode too (the same image location is magnified on both panes).
struct LoupeState {
    bool active = false;
    POINT cursorClient = { 0, 0 }; // current cursor position in client coords
    bool sizeChanged = false;      // wheel resized the loupe this session -> persist on release
    bool isViewportMode = false;   // Whole-image/viewport magnification mode (LoupeShape == 2)
    ViewState baselineView;        // Snapshot of view state prior to activating viewport loupe
    uint32_t triggerMouseBtn = 0;  // 0 for keyboard, VK_LBUTTON/VK_RBUTTON/VK_MBUTTON for mouse gesture
};

// --- Auto Pan Vector Anchor Overlay ---
struct AutoPanOverlayState {
    bool active = false;
    POINT anchorClient = { 0, 0 };
    POINT cursorClient = { 0, 0 };
    float deadzonePx = 12.0f;
};

// --- Radial Gesture Wheel Overlay ---
struct GestureWheelOverlayState {
    bool active = false;
    int sectorCount = 4;               // 4 or 8
    int activeSector = -1;             // -1 = inside cancel deadzone
    D2D1_POINT_2F centerClient = {};   // Clamped visual center in client DIP/px
    D2D1_POINT_2F cursorOffset = {};   // (cursor - origin) offset in client px
    float innerRadiusPx = 28.0f;
    float outerRadiusPx = 114.0f;
    float triggerRadiusPx = 120.0f;
    bool crossingMode = false;
    std::array<MouseActionTarget, 8> slotActions = {};
};

enum class MinimapOverride : uint8_t {
    Auto = 0, // Follow default configuration rules
    Show = 1, // Runtime manual force-show (hotkey M)
    Hide = 2  // Runtime manual force-hide (close button or hotkey M)
};

struct MinimapState {
    MinimapOverride overrideState = MinimapOverride::Auto;
    bool closedByUser = false;
    bool isDraggingWindow = false;
    bool isDraggingView = false;
    bool isEdgeHovered = false;
    bool isCloseHovered = false;
    POINT dragAnchor = { 0, 0 };
    float dragStartOffsetX = 0.0f;
    float dragStartOffsetY = 0.0f;
    float dragStartMinimapX = 0.0f;
    float dragStartMinimapY = 0.0f;
    float dragStartPanX = 0.0f;
    float dragStartPanY = 0.0f;
    D2D1_RECT_F layoutRect = { 0.0f, 0.0f, 0.0f, 0.0f };
    D2D1_RECT_F closeBtnRect = { 0.0f, 0.0f, 0.0f, 0.0f };
    D2D1_RECT_F innerRect = { 0.0f, 0.0f, 0.0f, 0.0f };

    void ClearRects() {
        layoutRect = { 0.0f, 0.0f, 0.0f, 0.0f };
        closeBtnRect = { 0.0f, 0.0f, 0.0f, 0.0f };
        innerRect = { 0.0f, 0.0f, 0.0f, 0.0f };
    }

    void ResetLayout() {
        overrideState = MinimapOverride::Auto;
        closedByUser = false;
        isDraggingWindow = false;
        isDraggingView = false;
        isEdgeHovered = false;
        isCloseHovered = false;
        ClearRects();
    }
};

struct NavigatorPaneMetrics {
    D2D1_RECT_F vpRect = { 0.0f, 0.0f, 0.0f, 0.0f };
    float effVpW = 0.0f;
    float effVpH = 0.0f;
    D2D1_SIZE_F orientedSize = { 0.0f, 0.0f };
    float fitScale = 1.0f;
    float totalScale = 1.0f;
    float panX = 0.0f;
    float panY = 0.0f;
    float scaledW = 0.0f;
    float scaledH = 0.0f;
    bool isOverflow = false;
    bool shouldShowByDefault = false;
    bool valid = false;
};

struct MinimapGeometry {
    float fitScale = 1.0f;
    float drawW = 0.0f;
    float drawH = 0.0f;
    float imgDrawX = 0.0f;
    float imgDrawY = 0.0f;
};

// Calculate isotropic scaling and centered drawing bounds for the thumbnail inside minimap container.
inline MinimapGeometry CalculateMinimapGeometry(D2D1_RECT_F innerRect, D2D1_SIZE_F orientedSize) {
    MinimapGeometry geo;
    if (orientedSize.width <= 0.0f || orientedSize.height <= 0.0f) return geo;

    const float minimapW = innerRect.right - innerRect.left;
    const float minimapH = innerRect.bottom - innerRect.top;
    if (minimapW <= 0.0f || minimapH <= 0.0f) return geo;

    const float scaleX = minimapW / orientedSize.width;
    const float scaleY = minimapH / orientedSize.height;
    geo.fitScale = (std::min)(scaleX, scaleY);

    geo.drawW = orientedSize.width * geo.fitScale;
    geo.drawH = orientedSize.height * geo.fitScale;

    const float centerX = (innerRect.left + innerRect.right) * 0.5f;
    const float centerY = (innerRect.top + innerRect.bottom) * 0.5f;
    geo.imgDrawX = centerX - geo.drawW * 0.5f;
    geo.imgDrawY = centerY - geo.drawH * 0.5f;

    return geo;
}


// --- Global App Context ---
// Using a Singleton for stage 1 refactoring, easy to migrate to DI later.
#include <memory>
class CompareController;
class DialogController;
class SmoothZoomController;

class AppContext {
public:
    static AppContext& GetInstance();

    DialogState Dialog;
    SmoothZoomState SmoothZoom;
    CompareState Compare;
    LoupeState Loupe;
    AutoPanOverlayState AutoPan;
    GestureWheelOverlayState GestureWheel;
    MinimapState Minimaps[2];

    std::unique_ptr<CompareController> CompareCtrl;
    std::unique_ptr<DialogController> DialogCtrl;
    std::unique_ptr<SmoothZoomController> ZoomAnimCtrl;

    bool IsFullScreen = false;
    bool IsDraggingAnimSeek = false;
    bool WindowSizeRestoredFromConfig = false;
    WINDOWPLACEMENT SavedWindowPlacement = { sizeof(WINDOWPLACEMENT), 0, 0, {0,0}, {0,0}, {0,0,0,0} };

    bool ShowDebugHUD = false;
    bool ShowTileGrid = false;
    float FPS = 0.0f;

    bool ProgrammaticResize = false;
    bool DeferProgrammaticZoomResizeSync = false;

    // Additional generic app flags that clutter main.cpp
    bool IsLoading = false;
    bool IsImageScaled = false;
    bool AnimPlaying = true;
    int AnimInspectorFrame = -1;
    bool ShowAnimDirtyRect = false;

private:
    AppContext();
    ~AppContext();

    AppContext(const AppContext&) = delete;
    AppContext& operator=(const AppContext&) = delete;
};

class Toolbar;
extern Toolbar g_toolbar;

class UIRenderer;
class CImageLoader;
extern std::unique_ptr<UIRenderer> g_uiRenderer;
extern std::unique_ptr<CImageLoader> g_imageLoader;
extern float g_uiScale;

namespace QuickView { enum class PaintLayer : uint32_t; }
void RequestRepaint(QuickView::PaintLayer layer);
void EnsureWindowSizeForDialog(HWND hwnd);

#define g_isFullScreen AppContext::GetInstance().IsFullScreen
#define g_isLoading AppContext::GetInstance().IsLoading

