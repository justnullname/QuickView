#include "rhi_internal.h"
#include <d3d10.h>

namespace qv::rhi {

namespace {

constexpr UINT kWmAppGpuReady = WM_APP + 1u;

class D3D11RhiDevice final : public IRhiDevice {
public:
    explicit D3D11RhiDevice(qv::core::MemoryBudgetGovernor* governor) noexcept
        : governor_(governor),
          tex_pool_(governor),
          tile_atlas_(governor) {}

    ~D3D11RhiDevice() override {
        JoinInitThread();
        ShutdownGpuLocked();
    }

    bool PresentFrame0Gdi(const Frame0BlitDesc& desc) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        return presenter_.PrepareFrame0Dib(desc);
    }

    void OnWindowPaint(void* native_hwnd) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        presenter_.OnWindowPaint(static_cast<HWND>(native_hwnd));
    }

    void OnWindowDestroyed(void* native_hwnd) noexcept override {
        if (!native_hwnd) return;
        HWND hwnd = static_cast<HWND>(native_hwnd);
        gpu_ready_broadcaster_.RemoveWindow(hwnd);
        std::lock_guard<std::mutex> lk(mtx_);
        if (active_frame_hwnd_ == hwnd) active_frame_hwnd_ = nullptr;
        window_state_.RemoveWindow(hwnd);
        ui_batcher_.RemoveWindow(hwnd);
        presenter_.RemoveWindow(dcomp_device_.Get(), context_.Get(), hwnd);
    }

    bool BeginAsyncInit(void* native_hwnd, bool prefer_low_power_gpu) override {
        HWND hwnd = static_cast<HWND>(native_hwnd);
        if (gpu_ready_broadcaster_.RegisterOrShouldPostNow(hwnd, gpu_ready_)) {
            ::PostMessageW(hwnd, kWmAppGpuReady, 0, 0);
            return true;
        }
        bool expected = false;
        if (!init_started_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return true;
        }

        prefer_low_power_ = prefer_low_power_gpu;
        init_thread_ = std::thread([this, prefer_low_power_gpu]() {
            if (InitializeGpuCore(prefer_low_power_gpu)) {
                gpu_ready_broadcaster_.BroadcastReady(kWmAppGpuReady);
            }
        });
        return true;
    }

    bool IsGpuReady() const noexcept override {
        return gpu_ready_.load(std::memory_order_acquire);
    }

    bool IsTakeoverCommitted(void* native_hwnd) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        return presenter_.IsTakeoverCommitted(static_cast<HWND>(native_hwnd));
    }

    bool CommitAtomicTakeover(void* native_hwnd) noexcept override {
        if (!IsGpuReady() || !native_hwnd) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        HWND hwnd = static_cast<HWND>(native_hwnd);
        RECT rc{};
        ::GetClientRect(hwnd, &rc);
        const uint32_t w = static_cast<uint32_t>((rc.right > rc.left) ? (rc.right - rc.left) : 1);
        const uint32_t h = static_cast<uint32_t>((rc.bottom > rc.top) ? (rc.bottom - rc.top) : 1);
        if (!presenter_.EnsureSwapChain(factory_.Get(), device_.Get(), hwnd, w, h, false)) {
            return false;
        }
        return presenter_.CommitAtomicTakeover(dcomp_device_.Get(), hwnd);
    }

    void ResizeWindow(void* native_hwnd, uint32_t width, uint32_t height, bool hdr_scrgb) override {
        if (!IsGpuReady() || !native_hwnd || width == 0 || height == 0) return;
        std::lock_guard<std::mutex> lk(mtx_);
        if (context_) context_->OMSetRenderTargets(0, nullptr, nullptr);
        (void)presenter_.EnsureSwapChain(
            factory_.Get(), device_.Get(), static_cast<HWND>(native_hwnd), width, height, hdr_scrgb);
        if (context_) context_->Flush();
        pending_release_flush_ = false;
        if (dcomp_device_ && presenter_.IsDCompDirty() && SUCCEEDED(dcomp_device_->Commit())) presenter_.ClearDCompDirty();
    }

    bool IsSwapChainHdrScRgb(void* native_hwnd) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        return presenter_.IsSwapChainHdrScRgb(static_cast<HWND>(native_hwnd));
    }

    void SetTransparentBackdrop(void* native_hwnd, bool transparent) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        presenter_.SetTransparentBackdrop(static_cast<HWND>(native_hwnd), transparent);
    }

    void SetRootOpacity(void* native_hwnd, float opacity) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        presenter_.SetRootOpacity(dcomp_device_.Get(), static_cast<HWND>(native_hwnd), opacity);
    }

    void* GetOrCreateWebViewVisual(void* native_hwnd) noexcept override {
        if (!IsGpuReady() || !native_hwnd) return nullptr;
        std::lock_guard<std::mutex> lk(mtx_);
        return presenter_.GetOrCreateWebViewVisual(dcomp_device_.Get(), static_cast<HWND>(native_hwnd));
    }

    void SetWebViewVisualTransform(void* native_hwnd, bool visible,
                                   float offset_x, float offset_y,
                                   float scale_x, float scale_y,
                                   float clip_w, float clip_h,
                                   uint32_t backdrop_rgba8) noexcept override {
        if (!IsGpuReady() || !native_hwnd) return;
        std::lock_guard<std::mutex> lk(mtx_);
        presenter_.SetWebViewVisualTransform(
            dcomp_device_.Get(), context_.Get(), static_cast<HWND>(native_hwnd),
            visible, offset_x, offset_y, scale_x, scale_y, clip_w, clip_h, backdrop_rgba8);
    }

    uint32_t MaxTextureExtent() const noexcept override {
        return max_tex_extent_.load(std::memory_order_relaxed);
    }

    bool IsTexturePremultiplied(RhiTextureHandle handle) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        const auto* e = tex_pool_.Find(handle);
        return e ? e->is_premultiplied : false;
    }

    RhiTextureHandle UploadPixelFrame(const qv::core::PixelFrame& frame, bool gen_mips) override {
        if (!IsGpuReady()) return kInvalidTexture;
        std::lock_guard<std::mutex> lk(mtx_);
        FlushPendingReleasesLocked();
        return tex_pool_.UploadFrame(device_.Get(), context_.Get(), MaxTextureExtent(), frame, gen_mips);
    }

    RhiTextureHandle CreateOrUpdateLut3D(uint32_t dim, const uint16_t* rgba16f) override {
        if (!IsGpuReady()) return kInvalidTexture;
        std::lock_guard<std::mutex> lk(mtx_);
        FlushPendingReleasesLocked();
        return tex_pool_.CreateOrUpdateLut3D(device_.Get(), dim, rgba16f);
    }

    qv::core::TileAtlasSlot UploadTileToAtlas(
        const qv::core::PixelFrame& tile_frame, qv::core::TileKey key, uint64_t owner_id) override {
        if (!IsGpuReady()) return qv::core::TileAtlasSlot{};
        std::lock_guard<std::mutex> lk(mtx_);
        const auto slot = tile_atlas_.UploadTile(device_.Get(), context_.Get(), tile_frame, key, owner_id);
        if (slot.valid) window_state_.BumpAllCanvasEpochs();
        return slot;
    }

    void EvictTileSlot(qv::core::TileAtlasSlot slot) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        tile_atlas_.EvictSlot(slot);
        if (slot.valid) window_state_.BumpAllCanvasEpochs();
    }

    TileIndirectionView UpdateTileIndirection(
        uint32_t logical_w, uint32_t logical_h, uint8_t base_min_lod,
        const qv::core::MipPyramid& pyramid, uint64_t owner_id) override {
        if (!IsGpuReady()) return TileIndirectionView{};
        std::lock_guard<std::mutex> lk(mtx_);
        const auto view = tile_atlas_.UpdateIndirection(
            device_.Get(), context_.Get(), logical_w, logical_h, base_min_lod, pyramid, owner_id);
        if (view.indirection_lut_tex != kInvalidTexture) window_state_.BumpAllCanvasEpochs();
        return view;
    }

    void ReleaseTileIndirection(uint64_t owner_id) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (tile_atlas_.ReleaseIndirection(owner_id)) {
            window_state_.BumpAllCanvasEpochs();
            if (context_) context_->Flush();
        }
    }

    uint32_t TileAtlasCapacity() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        return tile_atlas_.Capacity();
    }

    void ReleaseTileAtlas() noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        tile_atlas_.ReleaseAll();
        window_state_.BumpAllCanvasEpochs();
        if (context_) context_->Flush();
        pending_release_flush_ = false;
    }

    void ReleaseTexture(RhiTextureHandle handle) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (tex_pool_.Release(handle)) {
            pending_release_flush_ = true;
        }
    }

    void BeginFrame(void* native_hwnd, uint32_t clear_rgba8) override {
        if (!IsGpuReady() || !native_hwnd) return;
        std::lock_guard<std::mutex> lk(mtx_);
        HWND hwnd = static_cast<HWND>(native_hwnd);
        active_frame_hwnd_ = hwnd;
        window_state_.OnBeginFrame(hwnd, clear_rgba8);
        if (presenter_.BeginFrame(factory_.Get(), device_.Get(), context_.Get(), hwnd, clear_rgba8)) {
            gpu_timer_.BeginFrame(context_.Get());
        }
    }

    void DrawCanvas(RhiTextureHandle primary_tex, RhiTextureHandle secondary_tex,
                    RhiTextureHandle lut3d_tex,
                    const TileIndirectionView* tile_view,
                    const UberCanvasUniforms& u) override {
        if (!IsGpuReady()) return;
        std::lock_guard<std::mutex> lk(mtx_);
        UberCanvasUniforms eff = u;
        if (debug_tile_borders_override_) {
            eff.flags |= UBER_FLAG_DEBUG_TILE_BORDERS;
        }
        RhiTextureHandle eff_sec = (secondary_tex == kInvalidTexture && canvas_ov_sec_ != kInvalidTexture && canvas_ov_split_ >= 0.0f) ? canvas_ov_sec_ : secondary_tex;
        if (eff_sec != secondary_tex) eff.split_ratio = canvas_ov_split_;
        if (canvas_ov_filt_ >= 0 && eff.zoom_scale > 1.001f) eff.filter_mode = static_cast<uint32_t>(canvas_ov_filt_);
        const uint64_t sig = detail::RhiWindowStateTable::ComputeCanvasSignature(primary_tex, eff_sec, lut3d_tex, tile_view, eff);
        window_state_.OnDrawCanvas(active_frame_hwnd_, sig);
        canvas_pass_.Draw(context_.Get(), tex_pool_.Find(primary_tex), tex_pool_.Find(eff_sec), tex_pool_.Find(lut3d_tex), tile_view, &tile_atlas_, eff);
    }

    void EndFrameAndPresent(void* native_hwnd, bool vsync) override {
        if (!IsGpuReady() || !native_hwnd) return;
        HWND hwnd = static_cast<HWND>(native_hwnd);
        UiOverlayCallbackFn overlay_cb = nullptr;
        void* overlay_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            gpu_timer_.MarkCanvasEnd(context_.Get());
            ui_batcher_.ResetFrame();
            window_state_.GetUiOverlayCallback(hwnd, overlay_cb, overlay_ctx);
        }
        // Invoke external UI overlay callback without holding mtx_ to avoid self-deadlock
        // when the callback queries GetLastGpuFrameTimings() or IsSwapChainHdrScRgb().
        if (overlay_cb) {
            overlay_cb(overlay_ctx, native_hwnd, ui_batcher_);
        }
        std::lock_guard<std::mutex> lk(mtx_);
        if (!IsGpuReady()) return;
        const uint64_t epoch = window_state_.FinalizeFrameAndGetEpoch(hwnd);
        if (active_frame_hwnd_ == hwnd) active_frame_hwnd_ = nullptr;
        uint32_t sc_w = 0, sc_h = 0;
        bool sc_hdr = false;
        if (presenter_.GetSwapChainInfo(hwnd, sc_w, sc_h, sc_hdr)) {
            ui_batcher_.ExecutePasses(
                hwnd, device_.Get(), context_.Get(),
                presenter_.GetBackBufferTex(hwnd), presenter_.GetRtv(hwnd),
                sc_w, sc_h, sc_hdr, epoch, &gpu_timer_, &tex_pool_);
        }
        gpu_timer_.EndFrameAndPoll(context_.Get(), last_gpu_timings_);

        if (!presenter_.EndFrameAndPresent(context_.Get(), hwnd, vsync)) {
            if (device_ && FAILED(device_->GetDeviceRemovedReason())) {
                RecoverFromDeviceLostLocked(hwnd);
            }
        }
        pending_release_flush_ = false;
        if (dcomp_device_ && presenter_.IsTakeoverCommitted(hwnd) && presenter_.IsDCompDirty()) {
            if (SUCCEEDED(dcomp_device_->Commit())) presenter_.ClearDCompDirty();
        }
    }

    ImageAnalysisResult RunImageAnalysis(RhiTextureHandle primary_tex,
                                         RhiTextureHandle lut3d_tex,
                                         bool run_gamut_check) override {
        if (!IsGpuReady()) return ImageAnalysisResult{};
        std::lock_guard<std::mutex> lk(mtx_);
        const auto* primary = tex_pool_.Find(primary_tex);
        const auto* lut3d = tex_pool_.Find(lut3d_tex);
        return analysis_pass_.Run(device_.Get(), context_.Get(), primary, lut3d, run_gamut_check);
    }

    bool RenderCanvasToRgba8ForTesting(uint32_t dst_w, uint32_t dst_h,
                                       RhiTextureHandle primary_tex,
                                       RhiTextureHandle secondary_tex,
                                       RhiTextureHandle lut3d_tex,
                                       const TileIndirectionView* tile_view,
                                       const UberCanvasUniforms& u,
                                       uint8_t* out_rgba8) override {
        if (!IsGpuReady() || !out_rgba8 || dst_w == 0 || dst_h == 0) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = dst_w;
        td.Height = dst_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        detail::ComRef<ID3D11Texture2D> rt_tex;
        detail::ComRef<ID3D11RenderTargetView> rtv;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, rt_tex.Put())) ||
            FAILED(device_->CreateRenderTargetView(rt_tex.Get(), nullptr, rtv.Put()))) {
            return false;
        }

        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        detail::ComRef<ID3D11Texture2D> stg_tex;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, stg_tex.Put()))) {
            return false;
        }

        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        context_->OMSetRenderTargets(1, rtvs, nullptr);
        const float clear_col[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context_->ClearRenderTargetView(rtv.Get(), clear_col);
        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dst_w), static_cast<float>(dst_h), 0.0f, 1.0f};
        context_->RSSetViewports(1, &vp);

        const auto* primary = tex_pool_.Find(primary_tex);
        const auto* secondary = tex_pool_.Find(secondary_tex);
        const auto* lut3d = tex_pool_.Find(lut3d_tex);
        canvas_pass_.Draw(context_.Get(), primary, secondary, lut3d, tile_view, &tile_atlas_, u);

        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->CopyResource(stg_tex.Get(), rt_tex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(stg_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }
        const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
        for (uint32_t y = 0; y < dst_h; ++y) {
            std::memcpy(out_rgba8 + static_cast<size_t>(y) * dst_w * 4u,
                        src + static_cast<size_t>(y) * mapped.RowPitch,
                        static_cast<size_t>(dst_w) * 4u);
        }
        context_->Unmap(stg_tex.Get(), 0);
        return true;
    }

    bool SimulateDeviceLostForTesting(void* native_hwnd) override {
        JoinInitThread();
        std::lock_guard<std::mutex> lk(mtx_);
        return RecoverFromDeviceLostLocked(static_cast<HWND>(native_hwnd));
    }

    void SetGlyphRasterizer(IGlyphRasterizer* rasterizer) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_); ui_batcher_.SetGlyphRasterizer(rasterizer);
    }
    void SetUiOverlayCallback(void* native_hwnd, UiOverlayCallbackFn fn, void* ctx) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        window_state_.SetUiOverlayCallback(static_cast<HWND>(native_hwnd), fn, ctx);
    }
    void SetDebugTileBordersOverride(bool enabled) noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (debug_tile_borders_override_ != enabled) {
            debug_tile_borders_override_ = enabled;
            window_state_.BumpAllCanvasEpochs();
        }
    }
    bool GetDebugTileBordersOverride() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_); return debug_tile_borders_override_;
    }
    void InvalidateBlurSnapshot() noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        window_state_.BumpAllCanvasEpochs();
        ui_batcher_.InvalidateBlurSnapshot();
    }
    GpuFrameTimings GetLastGpuFrameTimings() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_); return last_gpu_timings_;
    }
    void* NativeD3D11Device() const noexcept override { std::lock_guard<std::mutex> lk(mtx_); return device_.Get(); }
    RhiTextureHandle RunGpuImageProcessor(RhiTextureHandle in_tex, uint32_t out_w, uint32_t out_h, bool hdr_fp16, GpuProcessInvokeFn fn, void* ctx) override { if (!IsGpuReady()) return kInvalidTexture; std::unique_lock<std::mutex> lk(mtx_); FlushPendingReleasesLocked(); return detail::RunGpuImageProcessorImpl(lk, device_.Get(), context_.Get(), tex_pool_, canvas_pass_, in_tex, out_w, out_h, hdr_fp16, fn, ctx); }
    bool ReadbackTextureToBgra8(RhiTextureHandle tex, uint32_t max_edge, qv::core::PixelFrame& out_bgra) override { if (!IsGpuReady()) return false; std::lock_guard<std::mutex> lk(mtx_); return detail::ReadbackTextureToBgra8Impl(device_.Get(), context_.Get(), tex_pool_, canvas_pass_, tex, max_edge, out_bgra); }
    void SetCanvasComposeOverride(RhiTextureHandle sec, float split, int32_t filt) noexcept override { std::lock_guard<std::mutex> lk(mtx_); canvas_ov_sec_ = sec; canvas_ov_split_ = split; canvas_ov_filt_ = filt; window_state_.BumpAllCanvasEpochs(); }
    ISdfUiBatcher* UiBatcher() noexcept override { return &ui_batcher_; }

private:
    void JoinInitThread() noexcept {
        if (init_thread_.joinable()) {
            init_thread_.join();
        }
    }

    void FlushPendingReleasesLocked() noexcept {
        if (pending_release_flush_) {
            if (context_) context_->Flush();
            pending_release_flush_ = false;
        }
    }

    void ShutdownGpuLocked() noexcept {
        gpu_ready_.store(false, std::memory_order_release);
        active_frame_hwnd_ = nullptr;
        pending_release_flush_ = false;
        window_state_.ResetCanvasTrackingForAll();
        gpu_timer_.Shutdown();
        ui_batcher_.Shutdown();
        tile_atlas_.ReleaseAll();
        tex_pool_.ReleaseAll();
        analysis_pass_.Shutdown();
        canvas_pass_.Shutdown();
        presenter_.ResetGpuResources();
        dcomp_device_.Reset();
        context_.Reset();
        device_.Reset();
        factory_.Reset();
    }

    bool RecoverFromDeviceLostLocked(HWND hwnd) noexcept {
        ShutdownGpuLocked();
        if (!InitializeGpuCoreLocked(prefer_low_power_)) {
            return false;
        }
        if (hwnd && ::IsWindow(hwnd)) {
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            const uint32_t w = static_cast<uint32_t>((rc.right > rc.left) ? (rc.right - rc.left) : 1);
            const uint32_t h = static_cast<uint32_t>((rc.bottom > rc.top) ? (rc.bottom - rc.top) : 1);
            if (!presenter_.EnsureSwapChain(factory_.Get(), device_.Get(), hwnd, w, h, false)) {
                return false;
            }
            if (!presenter_.CommitAtomicTakeover(dcomp_device_.Get(), hwnd)) {
                return false;
            }
        }
        return true;
    }

    bool InitializeGpuCore(bool prefer_low_power) noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        return InitializeGpuCoreLocked(prefer_low_power);
    }

    bool InitializeGpuCoreLocked(bool prefer_low_power) noexcept {
        const auto& api = detail::GetRhiDynamicApi();
        if (!api.loaded) return false;

        if (FAILED(api.CreateDxgiFactory1(__uuidof(IDXGIFactory2),
                                          reinterpret_cast<void**>(factory_.Put())))) {
            return false;
        }

        // Prefer MINIMUM_POWER integrated GPU on hybrid Optimus systems to avoid ~300ms dGPU wake-up!
        detail::ComRef<IDXGIAdapter1> chosen_adapter;
        detail::ComRef<IDXGIFactory6> factory6;
        if (SUCCEEDED(factory_->QueryInterface(__uuidof(IDXGIFactory6),
                                               reinterpret_cast<void**>(factory6.Put())))) {
            const DXGI_GPU_PREFERENCE pref = prefer_low_power
                                                 ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                                                 : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            for (UINT idx = 0;; ++idx) {
                detail::ComRef<IDXGIAdapter1> cand;
                if (FAILED(factory6->EnumAdapterByGpuPreference(
                        idx, pref, __uuidof(IDXGIAdapter1),
                        reinterpret_cast<void**>(cand.Put())))) {
                    break;
                }
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(cand->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                    chosen_adapter = std::move(cand);
                    break;
                }
            }
        }

        const D3D_FEATURE_LEVEL levels[3] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
        };
        D3D_FEATURE_LEVEL actual_fl = D3D_FEATURE_LEVEL_11_0;
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

        HRESULT hr = E_FAIL;
        if (chosen_adapter) {
            hr = api.CreateD3D11Device(chosen_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                                       nullptr, flags, levels, 3, D3D11_SDK_VERSION,
                                       device_.Put(), &actual_fl, context_.Put());
        }
        if (FAILED(hr)) {
            hr = api.CreateD3D11Device(nullptr, D3D_DRIVER_TYPE_HARDWARE,
                                       nullptr, flags, levels, 3, D3D11_SDK_VERSION,
                                       device_.Put(), &actual_fl, context_.Put());
        }
        if (FAILED(hr)) {
            hr = api.CreateD3D11Device(nullptr, D3D_DRIVER_TYPE_WARP,
                                       nullptr, flags, levels, 3, D3D11_SDK_VERSION,
                                       device_.Put(), &actual_fl, context_.Put());
        }
        if (FAILED(hr) || !device_ || !context_) {
            return false;
        }

        // Enable multithread protection (audit 02#13).
        detail::ComRef<ID3D10Multithread> mt;
        if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Multithread),
                                              reinterpret_cast<void**>(mt.Put())))) {
            (void)mt->SetMultithreadProtected(TRUE);
        }

        max_tex_extent_.store((actual_fl >= D3D_FEATURE_LEVEL_11_0) ? 16384u : 8192u,
                              std::memory_order_relaxed);

        detail::ComRef<IDXGIDevice> dxgi_dev;
        if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice),
                                           reinterpret_cast<void**>(dxgi_dev.Put())))) {
            return false;
        }

        {
            detail::ComRef<IDXGIAdapter> real_adapter;
            if (SUCCEEDED(dxgi_dev->GetAdapter(real_adapter.Put())) && real_adapter) {
                DXGI_ADAPTER_DESC adesc{};
                if (SUCCEEDED(real_adapter->GetDesc(&adesc))) {
                    size_t dst_i = 0;
                    for (size_t i = 0; i < 127 && adesc.Description[i] != L'\0'; ++i) {
                        const wchar_t wc = adesc.Description[i];
                        last_gpu_timings_.adapter_name[dst_i++] = (wc >= 32 && wc < 127) ? static_cast<char>(wc) : '?';
                    }
                    last_gpu_timings_.adapter_name[dst_i] = '\0';
                    if (governor_) {
                        governor_->UpdateGpuVramBudget(
                            static_cast<uint64_t>(adesc.DedicatedVideoMemory),
                            static_cast<uint64_t>(adesc.SharedSystemMemory));
                    }
                }
            }
        }

        if (!api.CreateDCompDevice ||
            FAILED(api.CreateDCompDevice(dxgi_dev.Get(), __uuidof(IDCompositionDevice),
                                         reinterpret_cast<void**>(dcomp_device_.Put())))) {
            return false;
        }

        if (!canvas_pass_.Initialize(device_.Get())) {
            return false;
        }
        if (!analysis_pass_.Initialize(device_.Get())) {
            return false;
        }
        if (!ui_batcher_.Initialize(device_.Get())) {
            return false;
        }
        (void)gpu_timer_.Initialize(device_.Get());

        gpu_ready_.store(true, std::memory_order_release);
        return true;
    }

    qv::core::MemoryBudgetGovernor* governor_ = nullptr;
    mutable std::mutex             mtx_;
    detail::GpuReadyBroadcaster    gpu_ready_broadcaster_;
    std::atomic<bool>              init_started_{false};
    std::atomic<bool>              gpu_ready_{false};
    std::atomic<uint32_t>          max_tex_extent_{16384u};
    bool                           prefer_low_power_ = true;
    std::thread                    init_thread_;

    detail::ComRef<IDXGIFactory2>        factory_;
    detail::ComRef<ID3D11Device>         device_;
    detail::ComRef<ID3D11DeviceContext>  context_;
    detail::ComRef<IDCompositionDevice>  dcomp_device_;
    detail::TexturePool                  tex_pool_;
    detail::TileAtlasPool                tile_atlas_;
    detail::UberCanvasPass               canvas_pass_;
    detail::ImageAnalysisPass            analysis_pass_;
    detail::SdfUiBatcher                 ui_batcher_;
    detail::GpuFrameTimer                gpu_timer_;
    detail::DCompPresenter               presenter_;
    detail::RhiWindowStateTable          window_state_;
    HWND                                 active_frame_hwnd_ = nullptr;
    bool                                 pending_release_flush_ = false;
    bool                                 debug_tile_borders_override_ = false;
    RhiTextureHandle                     canvas_ov_sec_ = kInvalidTexture;
    float                                canvas_ov_split_ = -1.0f;
    int32_t                              canvas_ov_filt_ = -1;
    GpuFrameTimings                      last_gpu_timings_{};
};

} // namespace

std::unique_ptr<IRhiDevice> CreateD3D11RhiDevice(qv::core::MemoryBudgetGovernor* governor) { return std::make_unique<D3D11RhiDevice>(governor); }
uint32_t GetRhiLayerVersion() noexcept { return 701u; }
} // namespace qv::rhi
