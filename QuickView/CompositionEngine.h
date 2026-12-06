#pragma once
#include "pch.h"
#include <dcomp.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <wrl/client.h>
#include "QuickView.h" // For VisualState
#include "DisplayColorInfo.h"
#include <algorithm>
#include "TileTypes.h" // Resolve QuickView namespace

namespace QuickView { class TileManager; }

#pragma comment(lib, "dcomp.lib")

using Microsoft::WRL::ComPtr;

// ============================================================================
// CompositionEngine - DirectComposition Visual Ping-Pong Architecture
// ============================================================================
// Visual Tree (Z-Order from back to front):
//   Root Visual
//     ├── ImageContainer (Scale/Translate Transforms)
//     │     ├── TileVisual (Bottom - Titan Tiled Layer)
//     │     ├── ImageVisual B (Pong - Hidden/Pending)
//     │     └── ImageVisual A (Ping - Visible/Active)
//     │     └── ImageOverlayVisual (Gamut mask, inherits image transform)
//     ├── Gallery Visual  - Gallery Overlay
//     ├── Static Visual   - Toolbar, Window Controls
//     └── Dynamic Visual  - HUD, OSD, Tooltip
// ============================================================================

enum class UILayer {
    Static,   // Toolbar, Window Controls, Info Panel, Settings
    Dynamic,  // Debug HUD, OSD, Tooltip, Dialog
    Gallery   // Gallery Overlay (Independent scrolling/animation)
};

class CompositionEngine {
public:
    CompositionEngine() = default;
    ~CompositionEngine();

    // Initialize DComp device and Visual tree
    HRESULT Initialize(HWND hwnd, ID3D11Device* d3dDevice, ID2D1Device* d2dDevice);
    
    // ===== Visual Ping-Pong Image Layer =====
    // BeginPendingUpdate: Get D2D context for the hidden (pending) layer
    // Call this to draw a new image. Surface is auto-created/resized as needed.
    ID2D1DeviceContext* BeginPendingUpdate(UINT width, UINT height, bool isTitan = false, UINT fullWidth = 0, UINT fullHeight = 0, bool allowOversizedStandard = false, DXGI_FORMAT surfaceFormatOverride = DXGI_FORMAT_UNKNOWN, bool hasAlpha = true);
    HRESULT EndPendingUpdate();
    
    // SwapLayers: Instantly swap Active and Pending layers (0ms GPU layer swap, zero crossfade latency).
    HRESULT SwapLayers();
    
    // HideActiveImage: Instantly set all image layer opacities to 0.0f and commit, used during transitions.
    HRESULT HideActiveImage();

    // ReleaseImageSurfaces: Release ping-pong image & overlay GPU surfaces while keeping DComp/D3D device warm.
    HRESULT ReleaseImageSurfaces();
    
    // [Infinity Engine] Cascade Rendering
    // Draws visible tiles into the context, falling back to lower LODs if needed.
    HRESULT DrawTiles(ID2D1DeviceContext* pContext, 
                      const D2D1_RECT_F& viewport, 
                      float zoom, 
                      const D2D1_POINT_2F& offset, 
                      QuickView::TileManager* tileManager,
                      bool showDebugGrid = false);

    // [Smart Dispatch] Update Virtual Tiles on the ACTIVE layer
    // No transform args needed - we draw into the image's coordinate space directly!
    HRESULT UpdateVirtualTiles(QuickView::TileManager* tileManager, bool showDebugGrid, const D2D1_RECT_F* visibleRect = nullptr);

    // AlignActiveLayer: Center the active layer in window
    HRESULT AlignActiveLayer(float windowW, float windowH);
    

    
    // [New] Virtual Canvas Matrix Chain (T-R-S-T)
    // Unifies Rotation, Scale, and Pan into a single logic flow.
    // vs: VisualState (contains Physical Size + Total Rotation)
    // zoom: Output Scale factor
    // winW/H: Window Viewport Size
    // panX/Y: Screen Space Panning Offsets
    HRESULT UpdateTransformMatrix(VisualState vs, float winW, float winH, float zoom, float panX, float panY);
    
    // ===== UI Layer Drawing =====
    ID2D1DeviceContext* BeginLayerUpdate(UILayer layer, const RECT* dirtyRect = nullptr);
    HRESULT EndLayerUpdate(UILayer layer);

    // Image-space overlay. The surface is mask-sized, then scaled inside ImageContainer
    // so it follows zoom/pan/rotation exactly without repainting UI layers.
    ID2D1DeviceContext* BeginImageOverlayUpdate(UINT sourceWidth, UINT sourceHeight, UINT maskWidth, UINT maskHeight);
    HRESULT EndImageOverlayUpdate(bool visible);
    HRESULT ClearImageOverlay();

    // Viewport-space high-DPI PDF ROI overlay (sits above ImageContainer, below UI layers).
    HRESULT UpdatePdfRoiOverlay(const QuickView::RawImageFrame& frame,
                                float screenX, float screenY,
                                float screenW, float screenH,
                                float rotationDeg, bool flipH, bool flipV);
    void HidePdfRoiOverlay(bool releaseSurface = false);
    
    // [WebView2 DComp] Mount/Unmount external WebView2 visual into ImageContainer
    // The mounted visual inherits all hardware transforms (scale/translate/rotate)
    HRESULT MountWebViewVisual(IDCompositionVisual2* webviewVisual);
    HRESULT UnmountWebViewVisual();
    // Remove from the tree without leaving WebView mode (idle rebase cover).
    HRESULT DetachWebViewVisual();
    
    // [WebView2 DComp] Toggle between bitmap mode and WebView mode
    // In WebView mode: image layers hidden, WebView visual visible
    // In Bitmap mode: image layers visible, WebView visual hidden
    HRESULT SetWebViewMode(bool enabled);
    bool IsWebViewMode() const { return m_webviewModeActive; }
    
    // [Feature] Set proxy layer opacity explicitly
    void SetWebViewProxyOpacity(float opacity);
    
    // Background management
    HRESULT UpdateBackground(float width, float height, const D2D1_COLOR_F& bgColor, bool showGrid);
    
    // Legacy compatibility
    ID2D1DeviceContext* BeginUIUpdate(const RECT* dirtyRect = nullptr) {
        return BeginLayerUpdate(UILayer::Dynamic, dirtyRect);
    }
    HRESULT EndUIUpdate() { return EndLayerUpdate(UILayer::Dynamic); }
    
    // Gallery scroll control (uses DComp SetOffset)
    HRESULT SetGalleryOffset(float offsetX, float offsetY);
    
    // Update interpolation mode based on config and state
    void SetImageInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE mode);

    // Resize (recreates UI surfaces, NOT image surfaces)
    HRESULT Resize(UINT width, UINT height);
    
    // [Fix] Resize Surfaces ONLY (Do not touch Layout/Transforms)
    // Used by main.cpp when explicit SyncDCompState is handled externally
    HRESULT ResizeSurfaces(UINT width, UINT height);
    
    // Commit composition
    HRESULT Commit();
    
    // State
    bool IsInitialized() const { return m_device != nullptr; }
    UINT GetWidth() const { return m_width; }
    UINT GetHeight() const { return m_height; }
    bool IsAdvancedColor() const { return m_isAdvancedColor; }
    bool SetAdvancedColorEnabled(bool enabled);
    const QuickView::DisplayColorState& GetDisplayColorState() const { return m_displayColorInfo.GetState(); }
    bool RefreshDisplayColorState(bool forceHdrSimulation = false);
    
    // Debug accessors
    int GetActiveLayerIndex() const { return m_activeLayerIndex; }
    bool IsActiveLayerTitan() const { return (m_activeLayerIndex == 0) ? m_imageA.isTitan : m_imageB.isTitan; }
    void GetLayerSpecs(int index, UINT* w, UINT* h) const {
        const auto& layer = (index == 0) ? m_imageA : m_imageB;
        if (w) *w = layer.width;
        if (h) *h = layer.height;
    }

    // [Geek Glass] Returns the complete screen-space transform matrix applied to the image by DComp
    D2D1_MATRIX_3X2_F GetScreenTransform() const;

    // [Overlay Mode] Root visual opacity for window transparency
    // Uses DComp native SetOpacity() — never use SetLayeredWindowAttributes with DComp!
    HRESULT SetRootOpacity(float opacity);
    float GetRootOpacity() const { return m_rootOpacity; }

    // [Accessors for external windows like GeekContextMenu]
    IDCompositionDesktopDevice* GetDevice() const { return m_device.Get(); }
    ID2D1Device* GetD2DDevice() const { return m_d2dDevice.Get(); }
    UINT GetMaxStandardSurfaceSize() const { return m_maxStandardSurfaceSize; }

private:
    HRESULT CreateLayerSurface(UILayer layer, UINT width, UINT height);
    HRESULT CreateAllSurfaces(UINT width, UINT height);
    
    // UI Layer data
    struct LayerData {
        ComPtr<IDCompositionVisual2> visual;
        ComPtr<IDCompositionSurface> surface;
        ComPtr<ID2D1DeviceContext> context;
        ComPtr<ID2D1Bitmap1> target;
        bool isDrawing = false;
        POINT drawOffset = {};
        UINT width = 0;
        UINT height = 0;
        UINT allocatedWidth = 0;
        UINT allocatedHeight = 0;
    };
    
    // Image Layer data (Ping-Pong) -> Supports Smart Dispatch (Standard vs Titan)
    struct ImageLayer {
        // [Common] The main visual node.
        // In Standard Mode: Contains content directly (SetContent).
        // In Titan Mode: Acts as a CONTAINER (AddVisual).
        ComPtr<IDCompositionVisual2> visual;
        
        // [Standard Mode]
        ComPtr<IDCompositionSurface> surface;
        
        // [Titan Mode - Dual Layer Strategy]
        bool isTitan = false;
        // Layer 1: Base (Thumbnail stretched)
        ComPtr<IDCompositionVisual2> baseVisual; 
        ComPtr<IDCompositionSurface> baseSurface;
        
        // [Fix17a] Layer 2: Cascaded Virtual Surfaces (LOD 0 to MAX_LOD_LEVELS)
        ComPtr<IDCompositionVisual2> lodVisuals[QuickView::MAX_LOD_LEVELS + 1];
        ComPtr<IDCompositionVirtualSurface> virtualSurfaces[QuickView::MAX_LOD_LEVELS + 1];
        
        // Cache used width/height to avoid resizing if not needed
        UINT width = 0;
        UINT height = 0;
        DXGI_FORMAT surfaceFormat = DXGI_FORMAT_UNKNOWN;
        bool hasAlpha = true;
    };
    
    // [Helper] Extract D2D context from DComp Surface
    ID2D1DeviceContext* BeginDrawHelper(IDCompositionSurface* surface, DXGI_FORMAT surfaceFormat);
    
    LayerData& GetLayer(UILayer layer);

    HWND m_hwnd = nullptr;
    UINT m_width = 0;
    UINT m_height = 0;

    // DComp Device (V2 for Visual3 support)
    ComPtr<IDCompositionDesktopDevice> m_device;
    ComPtr<IDCompositionTarget> m_target;
    
    // Visual Tree
    ComPtr<IDCompositionVisual2> m_rootVisual;
    ComPtr<IDCompositionVisual2> m_imageContainer; // Parent for image layers, holds transforms
    ComPtr<IDCompositionVisual2> m_imageOverlayVisual;
    
    // Image Layers (Ping-Pong)
    // Image Layers (Ping-Pong)
    ImageLayer m_imageA;
    ImageLayer m_imageB;
    // [Refactor] TileLayer removed. Titan mode uses m_imageA/B internal structure.
    int m_activeLayerIndex = 0; // 0 = A is active, 1 = B is active
    
    // Shared D2D context for image rendering
    ComPtr<ID2D1DeviceContext> m_pendingContext;

    // Cached scRGB color context for HDR surfaces
    ComPtr<ID2D1ColorContext> m_scRgbContext;

    // Gamut warning image-space overlay
    ComPtr<IDCompositionSurface> m_imageOverlaySurface;
    ComPtr<ID2D1DeviceContext> m_imageOverlayContext;
    ComPtr<ID2D1Bitmap1> m_imageOverlayTarget;
    ComPtr<IDCompositionScaleTransform> m_imageOverlayScaleTransform;
    bool m_imageOverlayDrawing = false;
    POINT m_imageOverlayDrawOffset = {};
    UINT m_imageOverlayMaskWidth = 0;
    UINT m_imageOverlayMaskHeight = 0;

    // Viewport-space PDF ROI high-DPI overlay
    ComPtr<IDCompositionVisual2> m_pdfRoiVisual;
    ComPtr<IDCompositionSurface> m_pdfRoiSurface;
    ComPtr<ID2D1DeviceContext> m_pdfRoiContext;
    UINT m_pdfRoiWidth = 0;
    UINT m_pdfRoiHeight = 0;
    
    // [WebView2 DComp] External WebView visual mounted in ImageContainer
    IDCompositionVisual2* m_webviewVisual = nullptr; // Non-owning, lifecycle managed by WebContentHost
    bool m_webviewModeActive = false;
    
    // Hardware Transforms (applied to m_imageContainer)
    ComPtr<IDCompositionScaleTransform> m_scaleTransform;
    ComPtr<IDCompositionTranslateTransform> m_translateTransform;
    ComPtr<IDCompositionMatrixTransform> m_modelTransform; // [Visual Rotation]
    ComPtr<IDCompositionTransform> m_transformGroup;
    
    // UI Layers
    LayerData m_backgroundLayer; // [New] Bottom-most layer for background color/grid
    LayerData m_staticLayer;
    LayerData m_dynamicLayer;
    LayerData m_galleryLayer;
    
    // D2D Device
    ComPtr<ID2D1Device> m_d2dDevice;

    // Advanced Color (HDR) Support
    bool m_allowAdvancedColor = true;
    bool m_isAdvancedColor = false;
    DXGI_FORMAT m_surfaceFormat = DXGI_FORMAT_B8G8R8A8_UNORM;      // Image layers (FP16 in HDR mode)
    // UI layers always use SDR format - DWM handles SDR→HDR boost automatically
    static constexpr DXGI_FORMAT kUiSurfaceFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    QuickView::DisplayColorInfo m_displayColorInfo;

    // Background State Tracking (to avoid redundant redraws)
    D2D1_COLOR_F m_lastBgColor = { -1.0f, -1.0f, -1.0f, -1.0f };
    bool m_lastBgGrid = false;
    UINT m_lastBgW = 0;
    UINT m_lastBgH = 0;
    float m_lastGalleryH = -1.0f;
    bool m_lastSpotlight = false;

    // State tracking for Drift Compensation and Glass rendering
    float m_currentScale = 1.0f;
    float m_currentPanX = 0.0f;
    float m_currentPanY = 0.0f;
    float m_currentCompScaleX = 1.0f;
    float m_currentCompScaleY = 1.0f;
    D2D1_MATRIX_3X2_F m_currentModelMatrix = D2D1::Matrix3x2F::Identity();

    // [Overlay Mode] Root visual opacity (1.0 = fully opaque)
    float m_rootOpacity = 1.0f;
    UINT m_maxStandardSurfaceSize = QuickView::kDefaultStandardAxisLimit;
};
