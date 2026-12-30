#include "viewer_color_bridge.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/mouse_gesture_table.h"
#include "viewer_context_menu.h"
#include "viewer_gallery_bridge.h"
#include "viewer_input_router.h"
#include "viewer_session.h"
#include "viewer_toolbar_commands.h"
#include "viewer_ui_bridge.h"
#include "qv_codecs/color_math.h"
#include "qv_codecs/decoder.h"
#include "qv_core/byte_source.h"
#include "qv_core/file_navigator.h"
#include "qv_core/memory_governor.h"
#include "qv_core/pixel_frame.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <gtest/gtest.h>
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace qv::app {

struct ViewerSessionTestAccessor {
    static void SetWindow(ViewerSession& s, std::unique_ptr<qv::pal::IWindow> win) {
        s.window_ = std::move(win);
        s.native_hwnd_ = s.window_ ? s.window_->NativeHandle() : nullptr;
    }
    static bool ApplyFrame(ViewerSession& s, const qv::core::PixelFrame& frame,
                           std::string_view path_utf8, bool adapt_window) {
        return s.ApplyFrameToViewAndPresent(frame, path_utf8, adapt_window);
    }
    static void SetActiveDecodeGen(ViewerSession& s, uint64_t g) noexcept { s.active_decode_gen_.store(g, std::memory_order_release); }
    static uint64_t ActiveDecodeGen(const ViewerSession& s) noexcept { return s.active_decode_gen_.load(std::memory_order_acquire); }
    static bool StoreDecodeResult(ViewerSession& s, uint64_t gen, std::string path) {
        auto res = std::make_unique<ViewerSession::AsyncDecodeResult>();
        res->generation = gen; res->path_utf8 = std::move(path); res->ok = true;
        return s.TryStoreDecodeResult(std::move(res));
    }
    static uint64_t LatestDecodeGen(ViewerSession& s) noexcept {
        std::lock_guard<std::mutex> lk(s.completed_mtx_);
        return s.latest_decode_ ? s.latest_decode_->generation : 0u;
    }
    static void Teardown(ViewerSession& s) noexcept { s.TeardownActiveMediaAndJobs(); }
    static void ActivateMedia(ViewerSession& s, std::string_view p, const qv::core::PixelFrame& f) { s.ActivateMediaForPath(p, f); }
    static ViewerMediaBridge* MediaBridge(ViewerSession& s) noexcept { return s.media_bridge_.get(); }
    static qv::rhi::RhiTextureHandle PrimaryTex(const ViewerSession& s) noexcept {
        return s.primary_tex_;
    }
    static uint32_t LogicalWidth(const ViewerSession& s) noexcept { return s.img_logical_w_; }
    static uint32_t LogicalHeight(const ViewerSession& s) noexcept { return s.img_logical_h_; }
    static uint32_t RawWidth(const ViewerSession& s) noexcept { return s.img_raw_w_; }
    static uint32_t RawHeight(const ViewerSession& s) noexcept { return s.img_raw_h_; }
    static ViewerUiBridge* UiBridge(ViewerSession& s) noexcept { return s.ui_bridge_.get(); }
    static ViewerGalleryBridge* GalleryBridge(ViewerSession& s) noexcept {
        return s.ui_bridge_ ? s.ui_bridge_->GalleryBridge() : nullptr;
    }
    static qv::core::FileNavigator* Navigator(ViewerSession& s) noexcept {
        return s.navigator_.get();
    }
    static qv::core::CommandBus* CmdBus(ViewerSession& s) noexcept {
        return s.cmd_bus_.get();
    }
    static qv::core::ViewState& View(ViewerSession& s) noexcept { return s.view_; }
    static bool WindowLocked(const ViewerSession& s) noexcept { return s.window_locked_; }
    static bool DraggingWindow(const ViewerSession& s) noexcept { return s.dragging_window_; }
    static void SetImageAndClientSize(ViewerSession& s, uint32_t iw, uint32_t ih, uint32_t cw, uint32_t ch) noexcept {
        s.img_logical_w_ = iw;
        s.img_logical_h_ = ih;
        s.client_w_ = cw;
        s.client_h_ = ch;
    }
    static void SetBootSlot(ViewerSession& s, std::shared_ptr<BootFrameSlot> slot) noexcept {
        s.boot_slot_ = std::move(slot);
    }
    static bool HasBootSlot(const ViewerSession& s) noexcept { return s.boot_slot_ != nullptr; }
    static void SetPrimaryTex(ViewerSession& s, qv::rhi::RhiTextureHandle h) noexcept { s.primary_tex_ = h; }
    static void ResetEmptyFolder(ViewerSession& s) noexcept { s.ResetCanvasForEmptyFolder(); }
};

} // namespace qv::app

namespace {

using qv::app::AppServices;
using qv::app::ViewerGalleryBridge;
using qv::app::ViewerSession;
using qv::app::ViewerSessionTestAccessor;

class MemoryByteSource final : public qv::core::IByteSource {
public:
    explicit MemoryByteSource(std::span<const uint8_t> data) : data_(data) {}
    uint64_t Size() const noexcept override { return data_.size(); }
    bool IsMapped() const noexcept override { return true; }
    std::span<const uint8_t> MappedView() const noexcept override { return data_; }
    size_t ReadAt(uint64_t offset, std::span<uint8_t> dst) noexcept override {
        if (offset >= data_.size() || dst.empty()) return 0;
        const size_t n = std::min<size_t>(dst.size(), static_cast<size_t>(data_.size() - offset));
        std::memcpy(dst.data(), data_.data() + offset, n);
        return n;
    }

private:
    std::span<const uint8_t> data_;
};

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void AppendPngChunk(std::vector<uint8_t>& out, const char type[4], std::span<const uint8_t> payload) {
    AppendBe32(out, static_cast<uint32_t>(payload.size()));
    const size_t type_pos = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    const uLong crc = crc32(0u, out.data() + type_pos, static_cast<uInt>(4u + payload.size()));
    AppendBe32(out, static_cast<uint32_t>(crc));
}

std::vector<uint8_t> MakeSyntheticRgba8Png(uint32_t w, uint32_t h) {
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    AppendBe32(ihdr, w);
    AppendBe32(ihdr, h);
    ihdr.push_back(8u); // bit depth
    ihdr.push_back(6u); // RGBA
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    AppendPngChunk(png, "IHDR", ihdr);

    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    std::vector<uint8_t> raw(static_cast<size_t>(h) * (row_bytes + 1u), 0u);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = raw.data() + static_cast<size_t>(y) * (row_bytes + 1u);
        row[0] = 0u;
        uint8_t* px = row + 1u;
        for (uint32_t x = 0; x < w; ++x) {
            px[x * 4u + 0u] = static_cast<uint8_t>((x * 3u) & 0xFFu);
            px[x * 4u + 1u] = static_cast<uint8_t>((y * 5u) & 0xFFu);
            px[x * 4u + 2u] = static_cast<uint8_t>(((x + y) * 7u) & 0xFFu);
            px[x * 4u + 3u] = 255u;
        }
    }

    uLongf comp_cap = compressBound(static_cast<uLong>(raw.size()));
    std::vector<uint8_t> comp(comp_cap);
    EXPECT_EQ(compress2(comp.data(), &comp_cap, raw.data(), static_cast<uLong>(raw.size()), Z_BEST_SPEED), Z_OK);
    comp.resize(comp_cap);
    AppendPngChunk(png, "IDAT", comp);
    AppendPngChunk(png, "IEND", {});
    return png;
}

qv::core::PixelFrame MakeLightweightFrame(uint32_t w, uint32_t h, qv::core::PixelFormat fmt,
                                          uint8_t* dummy_pixel_ptr,
                                          uint32_t src_w = 0, uint32_t src_h = 0) {
    qv::core::PixelFrame f{};
    f.width = w;
    f.height = h;
    f.source_width = src_w ? src_w : w;
    f.source_height = src_h ? src_h : h;
    f.format = fmt;
    f.planes[0].ptr = dummy_pixel_ptr;
    f.planes[0].width = w;
    f.planes[0].height = h;
    f.planes[0].stride = w * 4u;
    f.color.scanned_peak_scrgb = 1.0f;
    return f;
}

class MockWindow final : public qv::pal::IWindow {
public:
    void* NativeHandle() const noexcept override { return reinterpret_cast<void*>(0x1234); }
    void ShowAndPresentInitial(bool) noexcept override {}
    bool IsVisible() const noexcept override { return true; }
    void Invalidate() noexcept override {}
    void SetTitle(std::string_view t) override { last_title.assign(t); }
    void SetWindowRectPx(int32_t, int32_t, int32_t, int32_t, bool) noexcept override {}
    void GetWindowRectPx(int32_t out_rect[4]) const noexcept override {
        out_rect[0] = 0; out_rect[1] = 0; out_rect[2] = 1280; out_rect[3] = 720;
    }
    void GetNormalRestoreRectPx(int32_t out_rect[4]) const noexcept override {
        GetWindowRectPx(out_rect);
    }
    void GetClientSizePx(uint32_t& out_w, uint32_t& out_h) const noexcept override {
        out_w = 1280u; out_h = 720u;
    }
    void GetMonitorWorkAreaPx(int32_t out_rect[4]) const noexcept override {
        out_rect[0] = 0; out_rect[1] = 0; out_rect[2] = 1920; out_rect[3] = 1080;
    }
    float DpiScale() const noexcept override { return 1.0f; }
    void SetAlwaysOnTop(bool) noexcept override {}
    bool IsAlwaysOnTop() const noexcept override { return false; }
    void SetFullscreen(bool) noexcept override {}
    bool IsFullscreen() const noexcept override { return false; }
    bool IsMinimized() const noexcept override { return false; }
    bool IsMaximized() const noexcept override { return false; }
    void ApplyPostFrame0Hydration(bool) noexcept override {}
    bool SetBackdropStyle(qv::pal::BackdropStyle) noexcept override { return true; }
    qv::pal::BackdropStyle GetBackdropStyle() const noexcept override {
        return qv::pal::BackdropStyle::Opaque;
    }
    void ApplyThemeChrome(bool, uint32_t) noexcept override {}
    void PostWindowAppMsg(uint32_t, uint64_t, int64_t) noexcept override {}
    void SetTimerMs(uint32_t id, uint32_t ms) noexcept override { armed_timers[id] = ms; }
    void KillTimerId(uint32_t id) noexcept override { killed_timers.push_back(id); }
    void SetCursorShape(qv::core::CursorShape shape) noexcept override {
        last_cursor_shape = shape;
        cursor_history.push_back(shape);
    }
    void Close() noexcept override {}

    std::string                        last_title;
    std::vector<uint32_t>              killed_timers;
    std::unordered_map<uint32_t, uint32_t> armed_timers;
    qv::core::CursorShape              last_cursor_shape = qv::core::CursorShape::Default;
    std::vector<qv::core::CursorShape> cursor_history;
};

class MockRhiDevice final : public qv::rhi::IRhiDevice {
public:
    explicit MockRhiDevice(qv::core::MemoryBudgetGovernor* gov = nullptr) : gov_(gov) {}

    bool PresentFrame0Gdi(const qv::rhi::Frame0BlitDesc&) noexcept override { return true; }
    void OnWindowPaint(void*) noexcept override {}
    void OnWindowDestroyed(void*) noexcept override {}
    bool BeginAsyncInit(void*, bool) override { return true; }
    bool IsGpuReady() const noexcept override { return true; }
    bool IsTakeoverCommitted(void*) const noexcept override { return takeover_committed; }
    bool CommitAtomicTakeover(void*) noexcept override { takeover_committed = true; return true; }
    void ResizeWindow(void*, uint32_t, uint32_t, bool) override {}
    bool IsSwapChainHdrScRgb(void*) const noexcept override { return false; }
    void SetTransparentBackdrop(void*, bool) noexcept override {}
    void SetRootOpacity(void*, float) noexcept override {}
    void* GetOrCreateWebViewVisual(void*) noexcept override { return nullptr; }
    void SetWebViewVisualTransform(void*, bool visible, float, float, float, float, float, float, uint32_t) noexcept override {
        if (!visible) ++webview_hide_calls;
    }
    uint32_t MaxTextureExtent() const noexcept override { return 16384u; }
    bool IsTexturePremultiplied(qv::rhi::RhiTextureHandle) const noexcept override { return false; }

    qv::rhi::RhiTextureHandle UploadPixelFrame(const qv::core::PixelFrame& frame, bool) override {
        ++upload_calls;
        if (force_upload_fail || !frame.IsValid()) {
            return qv::rhi::kInvalidTexture;
        }
        const size_t bytes = ViewerGalleryBridge::EstimatePixelFrameGpuBytes(frame);
        if (gov_ && !gov_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, bytes)) {
            return qv::rhi::kInvalidTexture;
        }
        const qv::rhi::RhiTextureHandle h = next_handle_++;
        live_textures_[h] = bytes;
        return h;
    }

    qv::rhi::RhiTextureHandle CreateOrUpdateLut3D(uint32_t, const uint16_t*) override {
        return qv::rhi::kInvalidTexture;
    }
    qv::core::TileAtlasSlot UploadTileToAtlas(const qv::core::PixelFrame&, qv::core::TileKey, uint64_t) override {
        return {};
    }
    void EvictTileSlot(qv::core::TileAtlasSlot) noexcept override {}
    qv::rhi::TileIndirectionView UpdateTileIndirection(uint32_t, uint32_t, uint8_t,
                                                       const qv::core::MipPyramid&, uint64_t) override {
        return {};
    }
    void ReleaseTileIndirection(uint64_t) noexcept override {}
    uint32_t TileAtlasCapacity() const noexcept override { return 0u; }
    void ReleaseTileAtlas() noexcept override {}

    void ReleaseTexture(qv::rhi::RhiTextureHandle handle) noexcept override {
        ++release_calls;
        if (fail_next_upload_after_release) force_upload_fail = true;
        auto it = live_textures_.find(handle);
        if (it != live_textures_.end()) {
            if (gov_) gov_->Release(qv::core::BudgetDomain::GpuVramPool, it->second);
            live_textures_.erase(it);
        }
    }

    void BeginFrame(void*, uint32_t) override {}
    void DrawCanvas(qv::rhi::RhiTextureHandle primary_tex, qv::rhi::RhiTextureHandle,
                    qv::rhi::RhiTextureHandle, const qv::rhi::TileIndirectionView*,
                    const qv::rhi::UberCanvasUniforms&) override {
        ++draw_calls;
        last_drawn_primary = primary_tex;
    }
    void EndFrameAndPresent(void*, bool) override {}
    qv::rhi::ImageAnalysisResult RunImageAnalysis(qv::rhi::RhiTextureHandle,
                                                  qv::rhi::RhiTextureHandle, bool) override {
        return {};
    }
    bool RenderCanvasToRgba8ForTesting(uint32_t, uint32_t, qv::rhi::RhiTextureHandle,
                                       qv::rhi::RhiTextureHandle, qv::rhi::RhiTextureHandle,
                                       const qv::rhi::TileIndirectionView*,
                                       const qv::rhi::UberCanvasUniforms&, uint8_t*) override {
        return false;
    }
    bool SimulateDeviceLostForTesting(void*) override { return true; }
    void SetGlyphRasterizer(qv::rhi::IGlyphRasterizer*) noexcept override {}
    void SetUiOverlayCallback(void*, UiOverlayCallbackFn, void*) noexcept override {}
    void SetDebugTileBordersOverride(bool) noexcept override {}
    bool GetDebugTileBordersOverride() const noexcept override { return false; }
    void InvalidateBlurSnapshot() noexcept override {}
    qv::rhi::GpuFrameTimings GetLastGpuFrameTimings() const noexcept override { return {}; }
    qv::rhi::ISdfUiBatcher* UiBatcher() noexcept override { return nullptr; }

    size_t LiveTextureCount() const noexcept { return live_textures_.size(); }
    bool IsTextureLive(qv::rhi::RhiTextureHandle h) const noexcept {
        return live_textures_.find(h) != live_textures_.end();
    }

    bool                      force_upload_fail = false;
    bool                      fail_next_upload_after_release = false;
    bool                      takeover_committed = true;
    uint32_t                  upload_calls = 0;
    uint32_t                  release_calls = 0;
    uint32_t                  draw_calls = 0;
    uint32_t                  webview_hide_calls = 0;
    qv::rhi::RhiTextureHandle last_drawn_primary = qv::rhi::kInvalidTexture;

private:
    qv::core::MemoryBudgetGovernor*                       gov_ = nullptr;
    qv::rhi::RhiTextureHandle                             next_handle_ = 1u;
    std::unordered_map<qv::rhi::RhiTextureHandle, size_t> live_textures_;
};

TEST(ThumbCacheAndPrimarySwapTests, WuffsPngThumbnailStreamsDownsampleAndPreservesSourceDims) {
    const std::vector<uint8_t> png = MakeSyntheticRgba8Png(1024u, 640u);
    ASSERT_FALSE(png.empty());
    MemoryByteSource src(png);

    auto wuffs = qv::codecs::CreateWuffsDecoder();
    ASSERT_NE(wuffs, nullptr);

    qv::codecs::DecodeRequest req{};
    req.is_thumbnail = true;
    req.target_max_edge = 320u;
    req.fast_first_frame_preview = true;
    req.allow_yuv_output = false;

    auto res = wuffs->Decode(src, req);
    ASSERT_TRUE(res.has_value());
    EXPECT_LE(std::max(res->width, res->height), 320u);
    EXPECT_EQ(res->width, 320u);
    EXPECT_EQ(res->height, 200u);
    EXPECT_EQ(res->source_width, 1024u);
    EXPECT_EQ(res->source_height, 640u);
    EXPECT_TRUE(res->is_partial_preview);
}

TEST(ThumbCacheAndPrimarySwapTests, WorkerCpuDownscaleHandlesBgra8AndSkipsNonBgra8Safely) {
    qv::core::PixelFrame bgra = qv::core::AllocateBgra8Frame(800u, 400u);
    ASSERT_TRUE(bgra.IsValid());
    bgra.source_width = 1600u;
    bgra.source_height = 800u;
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(bgra, 320u);
    EXPECT_EQ(bgra.width, 320u);
    EXPECT_EQ(bgra.height, 160u);
    EXPECT_EQ(bgra.source_width, 1600u);
    EXPECT_EQ(bgra.source_height, 800u);

    // Real RGBA8 buffer downscales and swizzles to BGRA8 while preserving source dims.
    std::vector<uint8_t> rgba8_buf(800u * 400u * 4u);
    for (size_t i = 0; i < 800u * 400u; ++i) {
        rgba8_buf[i * 4u + 0u] = 200u; // R
        rgba8_buf[i * 4u + 1u] = 100u; // G
        rgba8_buf[i * 4u + 2u] = 50u;  // B
        rgba8_buf[i * 4u + 3u] = 240u; // A
    }
    qv::core::PixelFrame rgba8 = MakeLightweightFrame(800u, 400u, qv::core::PixelFormat::RGBA8, rgba8_buf.data(), 1600u, 800u);
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(rgba8, 320u);
    EXPECT_EQ(rgba8.format, qv::core::PixelFormat::BGRA8);
    EXPECT_EQ(rgba8.width, 320u);
    EXPECT_EQ(rgba8.height, 160u);
    EXPECT_EQ(rgba8.source_width, 1600u);
    EXPECT_EQ(rgba8.source_height, 800u);
    EXPECT_EQ(rgba8.planes[0].ptr[0], 50u);
    EXPECT_EQ(rgba8.planes[0].ptr[1], 100u);
    EXPECT_EQ(rgba8.planes[0].ptr[2], 200u);
    EXPECT_EQ(rgba8.planes[0].ptr[3], 240u);

    // Real RGBA16U buffer downscales to BGRA8 while preserving source dims.
    std::vector<uint16_t> rgba16u_buf(800u * 400u * 4u);
    for (size_t i = 0; i < 800u * 400u; ++i) {
        rgba16u_buf[i * 4u + 0u] = 0xC800u; // R -> 200
        rgba16u_buf[i * 4u + 1u] = 0x6400u; // G -> 100
        rgba16u_buf[i * 4u + 2u] = 0x3200u; // B -> 50
        rgba16u_buf[i * 4u + 3u] = 0xFFFFu; // A -> 255
    }
    qv::core::PixelFrame rgba16u = MakeLightweightFrame(
        800u, 400u, qv::core::PixelFormat::RGBA16U, reinterpret_cast<uint8_t*>(rgba16u_buf.data()), 2400u, 1200u);
    rgba16u.planes[0].stride = 800u * 8u;
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(rgba16u, 320u);
    EXPECT_EQ(rgba16u.format, qv::core::PixelFormat::BGRA8);
    EXPECT_EQ(rgba16u.width, 320u);
    EXPECT_EQ(rgba16u.height, 160u);
    EXPECT_EQ(rgba16u.source_width, 2400u);
    EXPECT_EQ(rgba16u.source_height, 1200u);
    EXPECT_EQ(rgba16u.planes[0].ptr[0], 50u);
    EXPECT_EQ(rgba16u.planes[0].ptr[1], 100u);
    EXPECT_EQ(rgba16u.planes[0].ptr[2], 200u);
    EXPECT_EQ(rgba16u.planes[0].ptr[3], 255u);

    // Real RGBA16F buffer downscales to sRGB BGRA8 while preserving source dims.
    qv::core::PixelFrame hdr16 = qv::core::AllocateRgba16fFrame(800u, 400u);
    ASSERT_TRUE(hdr16.IsValid());
    hdr16.source_width = 3200u;
    hdr16.source_height = 1600u;
    const uint16_t h1 = qv::codecs::FloatToHalf(1.0f);
    const uint16_t h0 = qv::codecs::FloatToHalf(0.0f);
    for (uint32_t y = 0; y < 400u; ++y) {
        auto* row = reinterpret_cast<uint16_t*>(hdr16.planes[0].ptr + static_cast<size_t>(y) * hdr16.planes[0].stride);
        for (uint32_t x = 0; x < 800u; ++x) {
            row[x * 4u + 0u] = h1; // R = 1.0 -> 255
            row[x * 4u + 1u] = h0; // G = 0.0 -> 0
            row[x * 4u + 2u] = h1; // B = 1.0 -> 255
            row[x * 4u + 3u] = h1; // A = 1.0 -> 255
        }
    }
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(hdr16, 320u);
    EXPECT_EQ(hdr16.format, qv::core::PixelFormat::BGRA8);
    EXPECT_EQ(hdr16.width, 320u);
    EXPECT_EQ(hdr16.height, 160u);
    EXPECT_EQ(hdr16.source_width, 3200u);
    EXPECT_EQ(hdr16.source_height, 1600u);
    EXPECT_EQ(hdr16.color.transfer, qv::core::TransferFn::SRGB);
    EXPECT_EQ(hdr16.planes[0].ptr[0], 255u);
    EXPECT_EQ(hdr16.planes[0].ptr[1], 0u);
    EXPECT_EQ(hdr16.planes[0].ptr[2], 255u);
    EXPECT_EQ(hdr16.planes[0].ptr[3], 255u);

    // Real RGBA32F buffer (including NaN/Inf channels) downscales safely to BGRA8.
    std::vector<float> rgba32f_buf(800u * 400u * 4u);
    for (size_t i = 0; i < 800u * 400u; ++i) {
        rgba32f_buf[i * 4u + 0u] = std::numeric_limits<float>::quiet_NaN(); // R -> 0
        rgba32f_buf[i * 4u + 1u] = 1.5f;                                    // G -> 255
        rgba32f_buf[i * 4u + 2u] = -0.25f;                                  // B -> 0
        rgba32f_buf[i * 4u + 3u] = std::numeric_limits<float>::quiet_NaN(); // A -> 255
    }
    qv::core::PixelFrame hdr32 = MakeLightweightFrame(
        800u, 400u, qv::core::PixelFormat::RGBA32F, reinterpret_cast<uint8_t*>(rgba32f_buf.data()), 4000u, 2000u);
    hdr32.planes[0].stride = 800u * 16u;
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(hdr32, 320u);
    EXPECT_EQ(hdr32.format, qv::core::PixelFormat::BGRA8);
    EXPECT_EQ(hdr32.width, 320u);
    EXPECT_EQ(hdr32.height, 160u);
    EXPECT_EQ(hdr32.source_width, 4000u);
    EXPECT_EQ(hdr32.source_height, 2000u);
    EXPECT_EQ(hdr32.color.transfer, qv::core::TransferFn::SRGB);
    EXPECT_EQ(hdr32.planes[0].ptr[0], 0u);
    EXPECT_EQ(hdr32.planes[0].ptr[1], 255u);
    EXPECT_EQ(hdr32.planes[0].ptr[2], 0u);
    EXPECT_EQ(hdr32.planes[0].ptr[3], 255u);

    // Unsupported format (GRAY8) and invalid strides must be skipped safely without OOB reads.
    uint8_t dummy = 0;
    qv::core::PixelFrame gray = MakeLightweightFrame(800u, 400u, qv::core::PixelFormat::GRAY8, &dummy);
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(gray, 320u);
    EXPECT_EQ(gray.width, 800u);
    EXPECT_EQ(gray.height, 400u);
    EXPECT_EQ(gray.source_width, 800u);
    EXPECT_EQ(gray.source_height, 400u);

    qv::core::PixelFrame bad_stride = MakeLightweightFrame(800u, 400u, qv::core::PixelFormat::BGRA8, &dummy);
    bad_stride.planes[0].stride = 100u;
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(bad_stride, 320u);
    EXPECT_EQ(bad_stride.width, 800u);
    EXPECT_EQ(bad_stride.height, 400u);

    qv::core::PixelFrame bad_hdr16_stride = MakeLightweightFrame(800u, 400u, qv::core::PixelFormat::RGBA16F, &dummy);
    bad_hdr16_stride.planes[0].stride = 800u * 4u; // < width * 8
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(bad_hdr16_stride, 320u);
    EXPECT_EQ(bad_hdr16_stride.width, 800u);
    EXPECT_EQ(bad_hdr16_stride.height, 400u);

    qv::core::PixelFrame bad_hdr32_stride = MakeLightweightFrame(800u, 400u, qv::core::PixelFormat::RGBA32F, &dummy);
    bad_hdr32_stride.planes[0].stride = 800u * 8u; // < width * 16
    ViewerGalleryBridge::DownscaleThumbnailFrameIfNeeded(bad_hdr32_stride, 320u);
    EXPECT_EQ(bad_hdr32_stride.width, 800u);
    EXPECT_EQ(bad_hdr32_stride.height, 400u);
}

TEST(ThumbCacheAndPrimarySwapTests, AccuratePerFormatGpuByteAccounting) {
    constexpr uint32_t kW = 100u;
    constexpr uint32_t kH = 80u;
    constexpr size_t kPx = static_cast<size_t>(kW) * kH;
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::GRAY8), kPx * 1u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::NV12), (kPx * 3u) / 2u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::YUV420P8), (kPx * 3u) / 2u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::P010), kPx * 3u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::YUV444P8), kPx * 3u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::YUV444P10), kPx * 6u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::BGRA8), kPx * 4u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::BGRX8), kPx * 4u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::RGBA8), kPx * 4u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::RGBA16U), kPx * 8u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::RGBA16F), kPx * 8u);
    EXPECT_EQ(ViewerGalleryBridge::EstimateDimensionsGpuBytes(kW, kH, qv::core::PixelFormat::RGBA32F), kPx * 16u);
}

TEST(ThumbCacheAndPrimarySwapTests, GalleryBridgeEnforcesVramCapAndEvictsOnClose) {
    auto gov = qv::core::CreateMemoryBudgetGovernor();
    ASSERT_NE(gov, nullptr);
    MockRhiDevice rhi(gov.get());
    ViewerGalleryBridge bridge;
    constexpr size_t kCap = 2ull * 1024ull * 1024ull; // 2 MiB test cap
    bridge.SetMaxThumbCacheBytes(kCap);

    uint8_t dummy = 0;
    // Each 512x512 BGRA8 thumbnail is exactly 1 MiB.
    for (int i = 0; i < 4; ++i) {
        auto frame = MakeLightweightFrame(512u, 512u, qv::core::PixelFormat::BGRA8, &dummy, 4096u, 4096u);
        ASSERT_TRUE(bridge.CacheThumbnailFrame(&rhi, "img_" + std::to_string(i) + ".png", 512u, frame));
        EXPECT_LE(bridge.ThumbCacheBytes(), kCap);
        EXPECT_LE(bridge.ThumbCacheEntryCount(), 2u);
    }
    EXPECT_EQ(bridge.ThumbCacheEntryCount(), 2u);
    EXPECT_EQ(bridge.ThumbCacheBytes(), kCap);
    EXPECT_EQ(rhi.LiveTextureCount(), 2u);

    // Oversized thumbnail (> cap) is rejected cleanly without breaking cap.
    auto huge = MakeLightweightFrame(1024u, 1024u, qv::core::PixelFormat::BGRA8, &dummy); // 4 MiB > 2 MiB
    EXPECT_FALSE(bridge.CacheThumbnailFrame(&rhi, "huge.png", 512u, huge));
    EXPECT_LE(bridge.ThumbCacheBytes(), kCap);

    // Close-time eviction releases all cached thumbnail GPU textures.
    bridge.EvictAllThumbnails(&rhi);
    EXPECT_EQ(bridge.ThumbCacheEntryCount(), 0u);
    EXPECT_EQ(bridge.ThumbCacheBytes(), 0u);
    EXPECT_EQ(rhi.LiveTextureCount(), 0u);
    EXPECT_EQ(gov->GetStats(qv::core::BudgetDomain::GpuVramPool).current_bytes, 0u);
}

TEST(ThumbCacheAndPrimarySwapTests, ApplyFrameRetainsPreviousPrimaryOnNonCapacityFailure) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.governor->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 0ull); // 384 MiB VRAM cap
    auto mock_rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = mock_rhi.get();
    services.rhi = std::move(mock_rhi);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());

    uint8_t dummy = 0;
    auto frame1 = MakeLightweightFrame(1024u, 768u, qv::core::PixelFormat::BGRA8, &dummy, 2048u, 1536u);
    ViewerSessionTestAccessor::ApplyFrame(session, frame1, "a.png", false);

    const auto tex1 = ViewerSessionTestAccessor::PrimaryTex(session);
    ASSERT_NE(tex1, qv::rhi::kInvalidTexture);
    EXPECT_TRUE(rhi_ptr->IsTextureLive(tex1));
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalWidth(session), 2048u);
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalHeight(session), 1536u);

    // Simulate non-capacity upload failure (governor still has >380 MiB headroom).
    rhi_ptr->force_upload_fail = true;
    const uint32_t draws_before = rhi_ptr->draw_calls;
    auto frame2 = MakeLightweightFrame(640u, 480u, qv::core::PixelFormat::BGRA8, &dummy, 640u, 480u);
    ViewerSessionTestAccessor::ApplyFrame(session, frame2, "b.png", false);

    // Previous primary_tex_ and metadata must remain intact, and existing frame must be redrawn.
    EXPECT_EQ(ViewerSessionTestAccessor::PrimaryTex(session), tex1);
    EXPECT_TRUE(rhi_ptr->IsTextureLive(tex1));
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalWidth(session), 2048u);
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalHeight(session), 1536u);
    EXPECT_EQ(ViewerSessionTestAccessor::RawWidth(session), 1024u);
    EXPECT_EQ(ViewerSessionTestAccessor::RawHeight(session), 768u);
    EXPECT_GT(rhi_ptr->draw_calls, draws_before);
    EXPECT_EQ(rhi_ptr->last_drawn_primary, tex1);
    if (auto* ui = ViewerSessionTestAccessor::UiBridge(session)) {
        EXPECT_TRUE(ui->Root().Osd().IsShowingTransient());
    }
}

TEST(ThumbCacheAndPrimarySwapTests, ConsecutiveGiantImagesSucceedUnderTightGpuVramCap) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    // 0 dedicated VRAM -> 384 MiB iGPU GpuVramPool hard cap.
    services.governor->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 0ull);
    ASSERT_EQ(services.governor->GetStats(qv::core::BudgetDomain::GpuVramPool).hard_cap_bytes,
              384ull * 1024ull * 1024ull);

    auto mock_rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = mock_rhi.get();
    services.rhi = std::move(mock_rhi);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());

    uint8_t dummy = 0;
    // Giant image 1: RGBA16F 6000x5964 = 286,272,000 B (~273 MiB).
    auto giant1 = MakeLightweightFrame(6000u, 5964u, qv::core::PixelFormat::RGBA16F, &dummy);
    ViewerSessionTestAccessor::ApplyFrame(session, giant1, "giant1.exr", false);
    const auto tex1 = ViewerSessionTestAccessor::PrimaryTex(session);
    ASSERT_NE(tex1, qv::rhi::kInvalidTexture);
    EXPECT_EQ(ViewerSessionTestAccessor::RawWidth(session), 6000u);

    // Giant image 2: BGRA8 8192x6432 = 210,763,776 B (~201 MiB).
    // 273 + 201 = 474 MiB > 384 MiB, while releasing giant1 leaves 0 + 201 <= 384 MiB.
    auto giant2 = MakeLightweightFrame(8192u, 6432u, qv::core::PixelFormat::BGRA8, &dummy);
    ViewerSessionTestAccessor::ApplyFrame(session, giant2, "giant2.dng", false);
    const auto tex2 = ViewerSessionTestAccessor::PrimaryTex(session);
    ASSERT_NE(tex2, qv::rhi::kInvalidTexture);
    EXPECT_NE(tex2, tex1);
    EXPECT_FALSE(rhi_ptr->IsTextureLive(tex1));
    EXPECT_TRUE(rhi_ptr->IsTextureLive(tex2));
    EXPECT_EQ(ViewerSessionTestAccessor::RawWidth(session), 8192u);
    EXPECT_EQ(ViewerSessionTestAccessor::RawHeight(session), 6432u);

    // Giant image 3: RGBA32F 6000x4500 = 432,000,000 B (~412 MiB > 384 MiB hard cap).
    // Headroom cannot be guaranteed even if giant2 is released -> giant2 MUST be preserved!
    auto too_big = MakeLightweightFrame(6000u, 4500u, qv::core::PixelFormat::RGBA32F, &dummy);
    ViewerSessionTestAccessor::ApplyFrame(session, too_big, "too_big.exr", false);
    EXPECT_EQ(ViewerSessionTestAccessor::PrimaryTex(session), tex2);
    EXPECT_TRUE(rhi_ptr->IsTextureLive(tex2));
    EXPECT_EQ(ViewerSessionTestAccessor::RawWidth(session), 8192u);
    EXPECT_EQ(ViewerSessionTestAccessor::RawHeight(session), 6432u);
}

TEST(ThumbCacheAndPrimarySwapTests, PrimarySwapEvictsGalleryThumbsBeforeFallbackAndVisibilityHideEvicts) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.governor->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 0ull); // 384 MiB cap
    auto mock_rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = mock_rhi.get();
    services.rhi = std::move(mock_rhi);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());

    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_NE(ui, nullptr);
    ASSERT_NE(gb, nullptr);

    uint8_t dummy = 0;
    // Open gallery and cache 24 MiB of thumbnails (24 x 1 MiB).
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);
    gb->SyncGalleryVisibilityCache(session, *ui);
    for (int i = 0; i < 24; ++i) {
        auto tf = MakeLightweightFrame(512u, 512u, qv::core::PixelFormat::BGRA8, &dummy);
        ASSERT_TRUE(gb->CacheThumbnailFrame(rhi_ptr, "t_" + std::to_string(i) + ".png", 512u, tf));
    }
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 24u);
    EXPECT_EQ(gb->ThumbCacheBytes(), 24ull * 1024ull * 1024ull);

    // Transitioning GalleryView to Hidden via SyncGalleryVisibilityCache releases all thumbnails.
    ui->Root().Gallery().Close(true);
    gb->SyncGalleryVisibilityCache(session, *ui);
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 0u);
    EXPECT_EQ(gb->ThumbCacheBytes(), 0u);
    EXPECT_EQ(rhi_ptr->LiveTextureCount(), 0u);

    // Re-open gallery and populate 24 MiB of thumbnails + 340 MiB primary = 364 MiB used.
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 2000u);
    gb->SyncGalleryVisibilityCache(session, *ui);
    for (int i = 0; i < 24; ++i) {
        auto tf = MakeLightweightFrame(512u, 512u, qv::core::PixelFormat::BGRA8, &dummy);
        ASSERT_TRUE(gb->CacheThumbnailFrame(rhi_ptr, "t2_" + std::to_string(i) + ".png", 512u, tf));
    }
    // Initial primary: 16 MiB (2048x2048 BGRA8).
    auto p1 = MakeLightweightFrame(2048u, 2048u, qv::core::PixelFormat::BGRA8, &dummy);
    ViewerSessionTestAccessor::ApplyFrame(session, p1, "p1.png", false);
    const auto tex1 = ViewerSessionTestAccessor::PrimaryTex(session);
    ASSERT_NE(tex1, qv::rhi::kInvalidTexture);

    // Occupy 336 MiB in GpuVramPool so total = 24 + 16 + 336 = 376 MiB (only 8 MiB free).
    ASSERT_TRUE(services.governor->TryAcquire(qv::core::BudgetDomain::GpuVramPool, 336ull * 1024ull * 1024ull));

    // Upload a 16 MiB new primary: 376 + 16 = 392 > 384 -> evicts 24 MiB thumbs (now 352 MiB) -> retry succeeds!
    auto p2 = MakeLightweightFrame(2048u, 2048u, qv::core::PixelFormat::BGRA8, &dummy);
    ViewerSessionTestAccessor::ApplyFrame(session, p2, "p2.png", false);
    const auto tex2 = ViewerSessionTestAccessor::PrimaryTex(session);
    ASSERT_NE(tex2, qv::rhi::kInvalidTexture);
    EXPECT_NE(tex2, tex1);
    EXPECT_FALSE(rhi_ptr->IsTextureLive(tex1));
    EXPECT_TRUE(rhi_ptr->IsTextureLive(tex2));
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 0u);
    EXPECT_EQ(gb->ThumbCacheBytes(), 0u);

    services.governor->Release(qv::core::BudgetDomain::GpuVramPool, 336ull * 1024ull * 1024ull);
}

class MockThumbFileSystem final : public qv::core::IFileSystem {
public:
    std::vector<qv::core::DirEntry> entries;
    bool Exists(std::string_view p) const noexcept override {
        for (const auto& e : entries) {
            if (e.full_path_utf8 == p) return true;
        }
        return false;
    }
    bool IsDirectory(std::string_view) const noexcept override { return false; }
    bool EnumerateDirectory(std::string_view, std::vector<qv::core::DirEntry>& out) const override {
        out = entries;
        return true;
    }
};

TEST(ThumbCacheAndPrimarySwapTests, CancelThumbnailLaneCleansUpInFlightAndPreventsWedge) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1); // 1 heavy thread for deterministic queueing
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    for (int i = 0; i < 6; ++i) {
        const std::string name = "missing_" + std::to_string(i) + ".png";
        fs->entries.push_back(qv::core::DirEntry{name, "C:/qv_nonexistent/" + name, 1024u, 100u, false, false});
    }
    services.file_system = std::move(fs);
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_NE(nav, nullptr);
    ASSERT_NE(ui, nullptr);
    ASSERT_NE(gb, nullptr);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_nonexistent"));

    struct Gate {
        std::mutex              mtx;
        std::condition_variable cv;
        std::atomic<bool>       entered{false};
        bool                    release = false;
    };

    // Repeat cancel cycles > kMaxInFlightThumbs to prove in_flight_ never leaks or wedges.
    for (int round = 0; round < 3; ++round) {
        Gate gate{};
        qv::core::JobDesc blocker{};
        blocker.lane = qv::core::JobLane::ComputeAndPlugin;
        blocker.ctx = &gate;
        blocker.run_fn = [](void* p, const bool* cancel_flag) {
            auto* g = static_cast<Gate*>(p);
            g->entered.store(true, std::memory_order_release);
            std::unique_lock<std::mutex> lk(g->mtx);
            g->cv.wait(lk, [&]() { return g->release || (cancel_flag && *cancel_flag); });
        };
        ASSERT_TRUE(services.scheduler->Submit(blocker));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(gate.entered.load(std::memory_order_acquire));

        const auto panels = gb->PreparePanelsContext(session, *ui, false);
        ASSERT_NE(panels.gallery, nullptr);
        ASSERT_NE(panels.gallery->notify_visible_range, nullptr);
        panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 5u, 0u, 320u);
        EXPECT_TRUE(gb->HasActiveThumbWork());

        // Cancel ThumbnailAndIo while jobs are still queued -> cleanup_fn must erase in_flight_ slots.
        services.scheduler->CancelLane(qv::core::JobLane::ThumbnailAndIo);
        {
            std::lock_guard<std::mutex> lk(gate.mtx);
            gate.release = true;
        }
        gate.cv.notify_all();
        services.scheduler->WaitAllIdle();
        EXPECT_FALSE(gb->HasActiveThumbWork());
    }
}

TEST(ThumbCacheAndPrimarySwapTests, SyncGalleryItemsRebuildsAcrossIdenticalHydrateAndSessionTeardownWorks) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    fs->entries = {
        {"alpha_long_filename_0001.png", "C:/qv_sync_test/alpha_long_filename_0001.png", 100u, 10u, false, false},
        {"beta_long_filename_0002.png", "C:/qv_sync_test/beta_long_filename_0002.png", 200u, 20u, false, false},
        {"gamma_long_filename_0003.png", "C:/qv_sync_test/gamma_long_filename_0003.png", 300u, 30u, false, false},
    };
    services.file_system = std::move(fs);
    auto mock_rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = mock_rhi.get();
    services.rhi = std::move(mock_rhi);

    ViewerSession session(services);
    auto mock_win = std::make_unique<MockWindow>();
    MockWindow* win_ptr = mock_win.get();
    ViewerSessionTestAccessor::SetWindow(session, std::move(mock_win));

    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_NE(nav, nullptr);
    ASSERT_NE(ui, nullptr);
    ASSERT_NE(gb, nullptr);

    ASSERT_TRUE(nav->OpenDirectory("C:/qv_sync_test"));
    const auto p1 = gb->PreparePanelsContext(session, *ui, false);
    ASSERT_EQ(p1.gallery->items.size(), 3u);
    EXPECT_EQ(p1.gallery->items[1].name_utf8, "beta_long_filename_0002.png");

    // Re-hydrate with identical count and first path -> FileNavigator reallocates items_ and bumps Generation().
    ASSERT_TRUE(nav->HydrateDirectory());
    const auto p2 = gb->PreparePanelsContext(session, *ui, false);
    ASSERT_EQ(p2.gallery->items.size(), 3u);
    EXPECT_EQ(p2.gallery->items[0].full_path_utf8, "C:/qv_sync_test/alpha_long_filename_0001.png");
    EXPECT_EQ(p2.gallery->items[1].full_path_utf8, "C:/qv_sync_test/beta_long_filename_0002.png");
    EXPECT_EQ(p2.gallery->items[2].full_path_utf8, "C:/qv_sync_test/gamma_long_filename_0003.png");

    // JumpToIndexAndDecode tears down timers and jumps to target index without unnecessary WebView2 DComp Commit when WebView2 is inactive.
    win_ptr->killed_timers.clear();
    const uint32_t hides_before = rhi_ptr->webview_hide_calls;
    ASSERT_TRUE(session.JumpToIndexAndDecode(2u));
    EXPECT_EQ(nav->CurrentIndex(), 2);
    EXPECT_EQ(rhi_ptr->webview_hide_calls, hides_before);
    EXPECT_NE(std::find(win_ptr->killed_timers.begin(), win_ptr->killed_timers.end(), ViewerSession::kTimerAnimFrame),
              win_ptr->killed_timers.end());
    EXPECT_NE(std::find(win_ptr->killed_timers.begin(), win_ptr->killed_timers.end(), ViewerSession::kTimerSvgRoi),
              win_ptr->killed_timers.end());
    EXPECT_NE(std::find(win_ptr->killed_timers.begin(), win_ptr->killed_timers.end(), ViewerSession::kTimerTitanDebounce),
              win_ptr->killed_timers.end());

    // OpenPathInSession closes FullGrid when open.
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);
    ASSERT_TRUE(ui->Root().Gallery().IsFullGrid());
    session.OpenPathInSession("C:/qv_sync_test/alpha_long_filename_0001.png", false);
    EXPECT_FALSE(ui->Root().Gallery().IsFullGrid());
    services.scheduler->WaitAllIdle();
}

TEST(ThumbCacheAndPrimarySwapTests, DecodeSlotGenerationGatingAndTeardownCancelRapidFlip) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    ViewerSession session(services);
    auto mock_win = std::make_unique<MockWindow>();
    MockWindow* win_ptr = mock_win.get();
    ViewerSessionTestAccessor::SetWindow(session, std::move(mock_win));

    ViewerSessionTestAccessor::SetActiveDecodeGen(session, 2u);
    EXPECT_TRUE(ViewerSessionTestAccessor::StoreDecodeResult(session, 2u, "fast_b.png"));
    EXPECT_FALSE(ViewerSessionTestAccessor::StoreDecodeResult(session, 1u, "slow_a.heic"));
    EXPECT_FALSE(ViewerSessionTestAccessor::StoreDecodeResult(session, 2u, "dup_b.png"));
    EXPECT_EQ(ViewerSessionTestAccessor::LatestDecodeGen(session), 2u);

    // Teardown with null scheduler still bumps active_decode_gen_, clears latest_decode_, and kills kTimerRapidFlip.
    win_ptr->killed_timers.clear();
    ViewerSessionTestAccessor::Teardown(session);
    EXPECT_GT(ViewerSessionTestAccessor::ActiveDecodeGen(session), 2u);
    EXPECT_EQ(ViewerSessionTestAccessor::LatestDecodeGen(session), 0u);
    EXPECT_NE(std::find(win_ptr->killed_timers.begin(), win_ptr->killed_timers.end(), ViewerSession::kTimerRapidFlip),
              win_ptr->killed_timers.end());
}

TEST(ThumbCacheAndPrimarySwapTests, FailedFallbackRetryClearsMetadataShowsFailureOsdAndSuppressesMedia) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.governor->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 0ull);
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto mock_rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = mock_rhi.get();
    services.rhi = std::move(mock_rhi);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    uint8_t dummy = 0;
    auto giant1 = MakeLightweightFrame(6000u, 5964u, qv::core::PixelFormat::RGBA16F, &dummy);
    ASSERT_TRUE(ViewerSessionTestAccessor::ApplyFrame(session, giant1, "g1.exr", false));
    ASSERT_NE(ViewerSessionTestAccessor::PrimaryTex(session), qv::rhi::kInvalidTexture);

    rhi_ptr->fail_next_upload_after_release = true;
    const uint32_t draws_before = rhi_ptr->draw_calls;
    auto giant2 = MakeLightweightFrame(8192u, 6432u, qv::core::PixelFormat::BGRA8, &dummy);
    EXPECT_FALSE(ViewerSessionTestAccessor::ApplyFrame(session, giant2, "g2.dng", false));
    EXPECT_EQ(ViewerSessionTestAccessor::PrimaryTex(session), qv::rhi::kInvalidTexture);
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalWidth(session), 0u);
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalHeight(session), 0u);
    EXPECT_EQ(ViewerSessionTestAccessor::RawWidth(session), 0u);
    EXPECT_EQ(ViewerSessionTestAccessor::RawHeight(session), 0u);
    EXPECT_GT(rhi_ptr->draw_calls, draws_before);
    if (auto* ui = ViewerSessionTestAccessor::UiBridge(session)) {
        EXPECT_TRUE(ui->Root().Osd().IsShowingTransient());
        EXPECT_NE(ui->Root().Osd().ActiveText().find("upload failed"), std::string_view::npos);
        EXPECT_EQ(ui->Root().Osd().ActiveText().find("keeping previous"), std::string_view::npos);
    }
    auto* mb = ViewerSessionTestAccessor::MediaBridge(session);
    ASSERT_NE(mb, nullptr);
    const uint64_t gen_before = mb->ActiveGeneration();
    ViewerSessionTestAccessor::ActivateMedia(session, "g2.dng", giant2);
    EXPECT_EQ(mb->ActiveGeneration(), gen_before);
    ViewerSessionTestAccessor::ActivateMedia(session, "g2.dng", giant2);
    EXPECT_EQ(mb->ActiveGeneration(), gen_before + 1u);
}

class MockThumbPlatform final : public qv::pal::IPlatform {
public:
    MockThumbPlatform() : inner_(qv::pal::CreateWin32Platform()) {}

    bool IsPackagedMsix() const noexcept override { return inner_->IsPackagedMsix(); }
    bool IsPortableMode() const noexcept override { return inner_->IsPortableMode(); }
    std::string ExeDirUtf8() const override { return inner_->ExeDirUtf8(); }
    std::string ConfigPathUtf8() const override { return inner_->ConfigPathUtf8(); }
    qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override { return inner_->GlyphRasterizer(); }
    qv::pal::IFallbackRasterizer& FallbackRasterizer() noexcept override { return inner_->FallbackRasterizer(); }
    void UpdateImeAnchor(void* hwnd, const qv::pal::ImeAnchor& a) noexcept override { inner_->UpdateImeAnchor(hwnd, a); }

    bool IsCloudPlaceholder(std::string_view path_utf8) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        return cloud_paths_.find(std::string(path_utf8)) != cloud_paths_.end();
    }

    std::unique_ptr<qv::core::IByteSource> OpenByteSource(std::string_view path_utf8, bool) override {
        std::string key(path_utf8);
        {
            std::unique_lock<std::mutex> lk(mtx_);
            ++open_counts_[key];
            if (gate_enabled_ && key == gate_path_) {
                gate_entered_ = true;
                gate_cv_.notify_all();
                gate_cv_.wait(lk, [&]() { return gate_release_; });
                if (gate_return_null_) return nullptr;
            }
            auto it = files_.find(key);
            if (it == files_.end()) return nullptr;
            return std::make_unique<MemoryByteSource>(it->second);
        }
    }

    void SetFile(std::string path_utf8, std::vector<uint8_t> bytes) {
        std::lock_guard<std::mutex> lk(mtx_);
        files_[std::move(path_utf8)] = std::move(bytes);
    }

    uint32_t OpenCount(const std::string& path_utf8) const {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = open_counts_.find(path_utf8);
        return (it != open_counts_.end()) ? it->second : 0u;
    }

    void ArmGate(std::string path_utf8, bool return_null_on_release) {
        std::lock_guard<std::mutex> lk(mtx_);
        gate_path_ = std::move(path_utf8);
        gate_enabled_ = true;
        gate_entered_ = false;
        gate_release_ = false;
        gate_return_null_ = return_null_on_release;
    }

    bool WaitGateEntered() {
        std::unique_lock<std::mutex> lk(mtx_);
        return gate_cv_.wait_for(lk, std::chrono::seconds(2), [&]() { return gate_entered_; });
    }

    void ReleaseGate() {
        std::lock_guard<std::mutex> lk(mtx_);
        gate_release_ = true;
        gate_enabled_ = false;
        gate_cv_.notify_all();
    }

private:
    std::unique_ptr<qv::pal::IPlatform>                  inner_;
    mutable std::mutex                                   mtx_;
    std::condition_variable                              gate_cv_;
    std::unordered_map<std::string, std::vector<uint8_t>> files_;
    std::unordered_map<std::string, uint32_t>            open_counts_;
    std::unordered_map<std::string, bool>                cloud_paths_;
    std::string                                          gate_path_;
    bool                                                 gate_enabled_ = false;
    bool                                                 gate_entered_ = false;
    bool                                                 gate_release_ = false;
    bool                                                 gate_return_null_ = false;
};

TEST(ThumbCacheAndPrimarySwapTests, NegativeCacheStopsCorruptDecodeStormAndResetsOnEvictAndDirSync) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    auto plat = std::make_unique<MockThumbPlatform>();
    MockThumbPlatform* plat_ptr = plat.get();
    plat_ptr->SetFile("C:/qv_neg/corrupt.png", {0x00u, 0x01u, 0x02u, 0x03u});
    services.platform = std::move(plat);
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    fs->entries = {
        {"corrupt.png", "C:/qv_neg/corrupt.png", 4u, 10u, false, false},
        {"missing.png", "C:/qv_neg/missing.png", 100u, 20u, false, false},
    };
    services.file_system = std::move(fs);
    auto rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = rhi.get();
    services.rhi = std::move(rhi);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_neg"));
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);

    const auto panels = gb->PreparePanelsContext(session, *ui, true);
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 1u, 0u, 320u);
    services.scheduler->WaitAllIdle();
    EXPECT_FALSE(gb->HasActiveThumbWork());
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_neg/corrupt.png"), 1u);
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_neg/missing.png"), 1u);

    // Subsequent 60 Hz ticks must not resubmit negative-cached failures.
    for (int tick = 0; tick < 3; ++tick) {
        panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 1u, 0u, 320u);
        EXPECT_FALSE(gb->HasActiveThumbWork());
    }
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_neg/corrupt.png"), 1u);
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_neg/missing.png"), 1u);

    // EvictAllThumbnails clears negative cache and allows a fresh retry.
    gb->EvictAllThumbnails(rhi_ptr);
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 1u, 0u, 320u);
    services.scheduler->WaitAllIdle();
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_neg/corrupt.png"), 2u);
    EXPECT_FALSE(gb->HasActiveThumbWork());

    // Directory generation change clears negative cache in SyncGalleryItems.
    ASSERT_TRUE(nav->HydrateDirectory());
    const auto panels2 = gb->PreparePanelsContext(session, *ui, true);
    panels2.gallery->notify_visible_range(panels2.gallery->user_ctx, 0u, 1u, 0u, 320u);
    services.scheduler->WaitAllIdle();
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_neg/corrupt.png"), 3u);
    EXPECT_FALSE(gb->HasActiveThumbWork());
}

TEST(ThumbCacheAndPrimarySwapTests, NegativeCachePreventsFourFailingItemsFromStarvingValidThumbs) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    auto plat = std::make_unique<MockThumbPlatform>();
    MockThumbPlatform* plat_ptr = plat.get();
    const std::vector<uint8_t> valid_png = MakeSyntheticRgba8Png(64u, 64u);
    for (int i = 0; i < 4; ++i) {
        plat_ptr->SetFile("C:/qv_starve/bad_" + std::to_string(i) + ".png", {0xDEu, 0xADu, 0xBEu, 0xEFu});
    }
    plat_ptr->SetFile("C:/qv_starve/good_0.png", valid_png);
    plat_ptr->SetFile("C:/qv_starve/good_1.png", valid_png);
    services.platform = std::move(plat);
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    for (int i = 0; i < 4; ++i) {
        const std::string name = "bad_" + std::to_string(i) + ".png";
        fs->entries.push_back(qv::core::DirEntry{name, "C:/qv_starve/" + name, 4u, 10u, false, false});
    }
    fs->entries.push_back(qv::core::DirEntry{"good_0.png", "C:/qv_starve/good_0.png", valid_png.size(), 20u, false, false});
    fs->entries.push_back(qv::core::DirEntry{"good_1.png", "C:/qv_starve/good_1.png", valid_png.size(), 30u, false, false});
    services.file_system = std::move(fs);
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_starve"));
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);

    // Wave 1 saturates kMaxInFlightThumbs = 4 with bad_0..bad_3.
    const auto panels = gb->PreparePanelsContext(session, *ui, true);
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 5u, 0u, 320u);
    services.scheduler->WaitAllIdle();

    // Wave 2 skips negative-cached bad_0..bad_3 and decodes good_0 and good_1.
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 5u, 0u, 320u);
    services.scheduler->WaitAllIdle();
    const auto panels2 = gb->PreparePanelsContext(session, *ui, true);

    EXPECT_EQ(gb->ThumbCacheEntryCount(), 2u);
    EXPECT_NE(panels2.gallery->lookup_thumb(panels2.gallery->user_ctx, 4u, 320u).tex_handle, qv::rhi::kInvalidTexture);
    EXPECT_NE(panels2.gallery->lookup_thumb(panels2.gallery->user_ctx, 5u, 320u).tex_handle, qv::rhi::kInvalidTexture);
    EXPECT_FALSE(gb->HasActiveThumbWork());

    // Wave 3 stays idle with no additional decode attempts.
    panels2.gallery->notify_visible_range(panels2.gallery->user_ctx, 0u, 5u, 0u, 320u);
    EXPECT_FALSE(gb->HasActiveThumbWork());
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_starve/bad_0.png"), 1u);
}

TEST(ThumbCacheAndPrimarySwapTests, UploadRejectionNegativeCachesTierAndAllowsSmallerTierRetry) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    auto plat = std::make_unique<MockThumbPlatform>();
    MockThumbPlatform* plat_ptr = plat.get();
    const std::vector<uint8_t> valid_png = MakeSyntheticRgba8Png(64u, 64u);
    plat_ptr->SetFile("C:/qv_upload/a.png", valid_png);
    services.platform = std::move(plat);
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    fs->entries = {{"a.png", "C:/qv_upload/a.png", valid_png.size(), 10u, false, false}};
    services.file_system = std::move(fs);
    auto rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = rhi.get();
    rhi_ptr->force_upload_fail = true;
    services.rhi = std::move(rhi);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_upload"));
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);

    const auto panels = gb->PreparePanelsContext(session, *ui, true);
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 0u, 0u, 320u);
    services.scheduler->WaitAllIdle();
    // Pump upload -> CacheThumbnailFrame returns false -> records {path, 320}.
    (void)gb->PreparePanelsContext(session, *ui, true);
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 0u);
    EXPECT_FALSE(gb->HasActiveThumbWork());
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_upload/a.png"), 1u);

    // Same tier (320) and higher tier (512) are skipped.
    rhi_ptr->force_upload_fail = false;
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 0u, 0u, 320u);
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 0u, 0u, 512u);
    EXPECT_FALSE(gb->HasActiveThumbWork());
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_upload/a.png"), 1u);

    // Smaller tier (160 < 320) is allowed and succeeds.
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 0u, 0u, 160u);
    services.scheduler->WaitAllIdle();
    (void)gb->PreparePanelsContext(session, *ui, true);
    EXPECT_EQ(plat_ptr->OpenCount("C:/qv_upload/a.png"), 2u);
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 1u);
    EXPECT_FALSE(gb->HasActiveThumbWork());
}

TEST(ThumbCacheAndPrimarySwapTests, MidDecodeCancellationDoesNotPoisonNegativeCache) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    auto plat = std::make_unique<MockThumbPlatform>();
    MockThumbPlatform* plat_ptr = plat.get();
    const std::vector<uint8_t> valid_png = MakeSyntheticRgba8Png(64u, 64u);
    plat_ptr->SetFile("C:/qv_cancel/a.png", valid_png);
    plat_ptr->ArmGate("C:/qv_cancel/a.png", true);
    services.platform = std::move(plat);
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    fs->entries = {{"a.png", "C:/qv_cancel/a.png", valid_png.size(), 10u, false, false}};
    services.file_system = std::move(fs);
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_cancel"));
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);

    const auto panels = gb->PreparePanelsContext(session, *ui, true);
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 0u, 0u, 320u);
    ASSERT_TRUE(plat_ptr->WaitGateEntered());
    services.scheduler->CancelLane(qv::core::JobLane::ThumbnailAndIo);
    plat_ptr->ReleaseGate();
    services.scheduler->WaitAllIdle();
    EXPECT_FALSE(gb->HasActiveThumbWork());
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 0u);

    // Retry after cancellation must NOT be blocked by failed_thumbs_.
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 0u, 0u, 320u);
    services.scheduler->WaitAllIdle();
    (void)gb->PreparePanelsContext(session, *ui, true);
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 1u);
    EXPECT_FALSE(gb->HasActiveThumbWork());
}

TEST(ThumbCacheAndPrimarySwapTests, GalleryThumbUploadAfterDirectoryReloadRefreshesViewsBeforeComparing) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    auto plat = std::make_unique<MockThumbPlatform>();
    MockThumbPlatform* plat_ptr = plat.get();
    const std::vector<uint8_t> valid_png = MakeSyntheticRgba8Png(64u, 64u);
    plat_ptr->SetFile("C:/qv_reload/old_long_filename_0001_aaaaaaaaaaaa.png", valid_png);
    plat_ptr->SetFile("C:/qv_reload/new_replacement_file_bbbbbbbbbbbb.png", valid_png);
    services.platform = std::move(plat);
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    MockThumbFileSystem* fs_ptr = fs.get();
    fs_ptr->entries = {
        {"old_long_filename_0001_aaaaaaaaaaaa.png", "C:/qv_reload/old_long_filename_0001_aaaaaaaaaaaa.png",
         valid_png.size(), 10u, false, false},
    };
    services.file_system = std::move(fs);
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_reload"));
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);

    const auto panels = gb->PreparePanelsContext(session, *ui, true);
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 0u, 0u, 160u);
    services.scheduler->WaitAllIdle();
    ASSERT_TRUE(gb->HasPendingUploads());

    // Mutate directory entries and reload navigator (frees old path strings while
    // pending_uploads_ still holds the decoded thumbnail for the old path).
    fs_ptr->entries = {
        {"new_replacement_file_bbbbbbbbbbbb.png", "C:/qv_reload/new_replacement_file_bbbbbbbbbbbb.png",
         valid_png.size(), 20u, false, false},
    };
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_reload"));

    // PreparePanelsContext must refresh gallery_items_ BEFORE pumping uploads (zero UAF under ASan).
    const auto panels2 = gb->PreparePanelsContext(session, *ui, true);
    ASSERT_EQ(panels2.gallery->items.size(), 1u);
    EXPECT_EQ(panels2.gallery->items[0].name_utf8, "new_replacement_file_bbbbbbbbbbbb.png");
    EXPECT_FALSE(gb->HasPendingUploads());
}

TEST(ThumbCacheAndPrimarySwapTests, ToolbarCommandsAndBindingsSurviveOver16WindowLifecycles) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    services.platform = std::make_unique<MockThumbPlatform>();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    services.file_system = std::make_unique<MockThumbFileSystem>();
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());

    // Open and close 18 sessions sequentially, registering toolbar commands on each
    // and dispatching on the 18th (would UAF slot 0 with static 16-slot g_cmd_ctxs).
    for (int i = 0; i < 18; ++i) {
        auto session = std::make_unique<ViewerSession>(services);
        auto* ui = ViewerSessionTestAccessor::UiBridge(*session);
        auto* bus = ViewerSessionTestAccessor::CmdBus(*session);
        ASSERT_NE(ui, nullptr);
        ASSERT_NE(bus, nullptr);
        qv::app::ViewerToolbarCommands::RegisterAll(*session, *ui);
        const auto pin_id = bus->ResolveId("core.toolbar.pin");
        ASSERT_NE(pin_id, qv::core::kInvalidCommandId);
        const bool before = ui->IsToolbarPinned();
        const qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};
        EXPECT_TRUE(bus->Dispatch(pin_id, cctx));
        EXPECT_NE(ui->IsToolbarPinned(), before);
    }

    // 18 concurrent sessions with WrapWindowCallbacks + AttachProviders must not drop callbacks.
    std::vector<std::unique_ptr<ViewerSession>> concurrent;
    concurrent.reserve(18u);
    for (int i = 0; i < 18; ++i) {
        auto session = std::make_unique<ViewerSession>(services);
        auto* ui = ViewerSessionTestAccessor::UiBridge(*session);
        qv::pal::WindowCallbacks cb{};
        cb.user_ctx = session.get();
        ui->WrapWindowCallbacks(cb);
        qv::app::UiTelemetryProviders tp{};
        tp.services = &services;
        ui->AttachProviders(tp);
        ui->OnPostFrame0Hydrated();
        const auto pin_id = ViewerSessionTestAccessor::CmdBus(*session)->ResolveId("core.toolbar.pin");
        ASSERT_NE(pin_id, qv::core::kInvalidCommandId);
        const bool before = ui->IsToolbarPinned();
        const qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};
        EXPECT_TRUE(ViewerSessionTestAccessor::CmdBus(*session)->Dispatch(pin_id, cctx));
        EXPECT_NE(ui->IsToolbarPinned(), before);
        concurrent.push_back(std::move(session));
    }
    concurrent.clear();
}

TEST(ThumbCacheAndPrimarySwapTests, MinimapSessionCursorResetToggleOsdDockWritebackAndSvgRoiTimer) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    auto plat = std::make_unique<MockThumbPlatform>();
    const std::string svg_script = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"200\"><script>1</script></svg>";
    plat->SetFile("C:/qv_mm/wv.svg", std::vector<uint8_t>(svg_script.begin(), svg_script.end()));
    services.platform = std::move(plat);
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    services.file_system = std::make_unique<MockThumbFileSystem>();
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    services.config_store.Mutate(qv::core::kDomControls, [](qv::core::AppConfig& c) {
        c.pan_step_normal = 30.0f;
        c.invert_wheel = true;
    });

    ViewerSession session(services);
    auto mock_win = std::make_unique<MockWindow>();
    MockWindow* win_ptr = mock_win.get();
    ViewerSessionTestAccessor::SetWindow(session, std::move(mock_win));

    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_NE(ui, nullptr);
    ASSERT_NE(gb, nullptr);

    qv::pal::WindowCallbacks cb{};
    cb.user_ctx = &session;
    ui->WrapWindowCallbacks(cb);
    qv::app::UiTelemetryProviders tp{};
    tp.services = &services;
    tp.window = win_ptr;
    ui->AttachProviders(tp);
    ui->OnPostFrame0Hydrated();

    // 1) Large overflowing image (2560x1440 at 1.0x in 1280x720 -> 2.0x overflow)
    ViewerSessionTestAccessor::SetImageAndClientSize(session, 2560u, 1440u, 1280u, 720u);
    ViewerSessionTestAccessor::View(session).scale = 1.0f;
    const auto panels = gb->PreparePanelsContext(session, *ui, false);
    ASSERT_NE(panels.minimap, nullptr);
    EXPECT_FLOAT_EQ(panels.minimap->pan_step_normal, 30.0f);
    EXPECT_TRUE(panels.minimap->invert_wheel);

    const auto lay = ui->Root().Minimap().ComputeLayout(*panels.minimap, 1.0f);
    ASSERT_TRUE(lay.visible);

    // Cursor propagation through ViewerUiBridge::HandleInput (interior Hand, edge SizeAll, leave Default)
    qv::core::InputEvent ev{};
    ev.type = qv::core::InputEventType::MouseMove;
    ev.x_dip = lay.outer_rect.CenterX();
    ev.y_dip = lay.outer_rect.CenterY();
    cb.on_input(&session, ev);
    EXPECT_EQ(win_ptr->last_cursor_shape, qv::core::CursorShape::Hand);

    ev.x_dip = lay.outer_rect.x - 4.0f;
    ev.y_dip = lay.outer_rect.CenterY();
    cb.on_input(&session, ev);
    EXPECT_EQ(win_ptr->last_cursor_shape, qv::core::CursorShape::SizeAll);

    // Wheel with Ctrl yields to canvas zoom; wheel without Ctrl pans using config pan_step_normal & invert_wheel
    qv::core::InputEvent wev{};
    wev.type = qv::core::InputEventType::MouseWheel;
    wev.x_dip = lay.outer_rect.x - 4.0f;
    wev.y_dip = lay.outer_rect.CenterY();
    wev.wheel_delta = 1.0f;
    wev.mods = qv::core::MOD_NONE;
    ViewerSessionTestAccessor::View(session).pan_y = 0.0f;
    cb.on_input(&session, wev);
    EXPECT_NEAR(ViewerSessionTestAccessor::View(session).pan_y, -30.0f, 1e-3f);

    // Edge drag + release persists navigator_* config fields via FlushWritebacks
    ev.type = qv::core::InputEventType::MouseDown;
    ev.button = qv::core::MouseButton::Left;
    ev.x_dip = lay.outer_rect.x - 4.0f;
    ev.y_dip = lay.outer_rect.CenterY();
    cb.on_input(&session, ev);
    ev.type = qv::core::InputEventType::MouseMove;
    ev.x_dip = 16.0f;
    ev.y_dip = 680.0f;
    cb.on_input(&session, ev);
    ev.type = qv::core::InputEventType::MouseUp;
    cb.on_input(&session, ev);
    EXPECT_EQ(services.config_store.Config().navigator_align_x, 0);
    EXPECT_EQ(services.config_store.Config().navigator_align_y, 1);

    ev.type = qv::core::InputEventType::MouseLeave;
    cb.on_input(&session, ev);
    EXPECT_EQ(win_ptr->last_cursor_shape, qv::core::CursorShape::Default);

    // 2) ToggleMinimapCommand accurate OSD & OnImageActivated override reset
    gb->ToggleMinimapCommand(session, *ui); // visible -> Hide
    EXPECT_EQ(ui->Root().Minimap().Override(), qv::ui::MinimapOverride::Hide);
    const std::string_view off_str = qv::ui::GetString(ui->ActiveLanguage(), qv::ui::StringId::Settings_Option_Off);
    EXPECT_NE(ui->Root().Osd().ActiveText().find(off_str), std::string::npos);

    gb->ToggleMinimapCommand(session, *ui); // hidden -> Show
    EXPECT_EQ(ui->Root().Minimap().Override(), qv::ui::MinimapOverride::Show);
    const std::string_view on_str = qv::ui::GetString(ui->ActiveLanguage(), qv::ui::StringId::Settings_Option_On);
    EXPECT_NE(ui->Root().Osd().ActiveText().find(on_str), std::string::npos);

    ui->OnActiveCodecChanged("Wuffs");
    EXPECT_EQ(ui->Root().Minimap().Override(), qv::ui::MinimapOverride::Auto);

    // 3) RedrawAfterViewMutate arms kTimerSvgRoi (50ms) when WebView SVG is active
    AppServices wv_services{};
    wv_services.governor = qv::core::CreateMemoryBudgetGovernor();
    wv_services.scheduler = qv::core::CreateJobScheduler(1);
    auto wv_plat = std::make_unique<MockThumbPlatform>();
    wv_plat->SetFile("C:/qv_mm/wv.svg", std::vector<uint8_t>(svg_script.begin(), svg_script.end()));
    wv_services.platform = std::move(wv_plat);
    wv_services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    wv_services.file_system = std::make_unique<MockThumbFileSystem>();
    wv_services.rhi = qv::rhi::CreateD3D11RhiDevice(wv_services.governor.get());
    ASSERT_NE(wv_services.rhi, nullptr);

    qv::pal::WindowCreateDesc wd{};
    wd.title_utf8 = "QV7_WvSvgRoiTest";
    wd.width = 200;
    wd.height = 160;
    auto real_win = qv::pal::CreateWin32Window(wd, qv::pal::WindowCallbacks{});
    ASSERT_NE(real_win, nullptr);
    ASSERT_TRUE(wv_services.rhi->BeginAsyncInit(real_win->NativeHandle(), true));
    for (int i = 0; i < 300 && !wv_services.rhi->IsGpuReady(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(wv_services.rhi->IsGpuReady());

    class SpyWindow final : public qv::pal::IWindow {
    public:
        explicit SpyWindow(std::unique_ptr<qv::pal::IWindow> inner) : inner_(std::move(inner)) {}
        void* NativeHandle() const noexcept override { return inner_->NativeHandle(); }
        void ShowAndPresentInitial(bool a) noexcept override { inner_->ShowAndPresentInitial(a); }
        bool IsVisible() const noexcept override { return inner_->IsVisible(); }
        void Invalidate() noexcept override { inner_->Invalidate(); }
        void SetTitle(std::string_view t) override { inner_->SetTitle(t); }
        void SetWindowRectPx(int32_t x, int32_t y, int32_t w, int32_t h, bool a) noexcept override { inner_->SetWindowRectPx(x, y, w, h, a); }
        void GetWindowRectPx(int32_t r[4]) const noexcept override { inner_->GetWindowRectPx(r); }
        void GetNormalRestoreRectPx(int32_t r[4]) const noexcept override { inner_->GetNormalRestoreRectPx(r); }
        void GetClientSizePx(uint32_t& w, uint32_t& h) const noexcept override { inner_->GetClientSizePx(w, h); }
        void GetMonitorWorkAreaPx(int32_t r[4]) const noexcept override { inner_->GetMonitorWorkAreaPx(r); }
        float DpiScale() const noexcept override { return inner_->DpiScale(); }
        void SetAlwaysOnTop(bool t) noexcept override { inner_->SetAlwaysOnTop(t); }
        bool IsAlwaysOnTop() const noexcept override { return inner_->IsAlwaysOnTop(); }
        void SetFullscreen(bool f) noexcept override { inner_->SetFullscreen(f); }
        bool IsFullscreen() const noexcept override { return inner_->IsFullscreen(); }
        bool IsMinimized() const noexcept override { return inner_->IsMinimized(); }
        bool IsMaximized() const noexcept override { return inner_->IsMaximized(); }
        void ApplyPostFrame0Hydration(bool e) noexcept override { inner_->ApplyPostFrame0Hydration(e); }
        bool SetBackdropStyle(qv::pal::BackdropStyle s) noexcept override { return inner_->SetBackdropStyle(s); }
        qv::pal::BackdropStyle GetBackdropStyle() const noexcept override { return inner_->GetBackdropStyle(); }
        void ApplyThemeChrome(bool d, uint32_t b) noexcept override { inner_->ApplyThemeChrome(d, b); }
        void PostWindowAppMsg(uint32_t m, uint64_t w, int64_t l) noexcept override { inner_->PostWindowAppMsg(m, w, l); }
        void SetTimerMs(uint32_t id, uint32_t ms) noexcept override {
            armed_timers[id] = ms;
            inner_->SetTimerMs(id, ms);
        }
        void KillTimerId(uint32_t id) noexcept override { inner_->KillTimerId(id); }
        void Close() noexcept override { inner_->Close(); }
        std::unique_ptr<qv::pal::IWindow> inner_;
        std::unordered_map<uint32_t, uint32_t> armed_timers;
    };

    ViewerSession wv_session(wv_services);
    auto spy_win = std::make_unique<SpyWindow>(std::move(real_win));
    SpyWindow* spy_ptr = spy_win.get();
    void* wv_hwnd = spy_ptr->NativeHandle();
    ViewerSessionTestAccessor::SetWindow(wv_session, std::move(spy_win));

    qv::core::PixelFrame dummy{};
    dummy.width = 200; dummy.height = 200; dummy.format = qv::core::PixelFormat::BGRA8;
    ViewerSessionTestAccessor::ActivateMedia(wv_session, "C:/qv_mm/wv.svg", dummy);
    ASSERT_TRUE(ViewerSessionTestAccessor::MediaBridge(wv_session)->IsWebViewSvgActive());
    spy_ptr->armed_timers.clear();
    qv::app::ViewerToolbarCommands::RedrawAfterViewMutate(wv_session);
    ASSERT_TRUE(spy_ptr->armed_timers.contains(ViewerSession::kTimerSvgRoi));
    EXPECT_EQ(spy_ptr->armed_timers[ViewerSession::kTimerSvgRoi], 50u);
    ViewerSessionTestAccessor::Teardown(wv_session);
    wv_services.rhi->OnWindowDestroyed(wv_hwnd);
}

TEST(ThumbCacheAndPrimarySwapTests, GalleryMinSizeWindowClampAndDropReset) {
    // 1. ComputeFullGridMinClientSizePx clamps to monitor work area
    const int32_t work[4] = {0, 0, 800, 600};
    int32_t mw = 0, mh = 0;
    qv::pal::ComputeFullGridMinClientSizePx(1200.0f, 1.0f, work, mw, mh);
    EXPECT_EQ(mw, 800);
    EXPECT_EQ(mh, 600);
    qv::pal::ComputeFullGridMinClientSizePx(600.0f, 1.0f, work, mw, mh);
    EXPECT_EQ(mw, 600);
    EXPECT_EQ(mh, 450);

    // 2. TeardownActiveMediaAndJobs kills kTimerFrame0Fallback and detaches boot_slot_
    AppServices services{};
    services.platform = qv::pal::CreateWin32Platform();
    services.file_system = qv::pal::CreateWin32FileSystem();
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(2);
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto rhi_up = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = rhi_up.get();
    services.rhi = std::move(rhi_up);

    ViewerSession session(services);
    auto mock_win_up = std::make_unique<MockWindow>();
    MockWindow* mock_win = mock_win_up.get();
    ViewerSessionTestAccessor::SetWindow(session, std::move(mock_win_up));

    auto slot = std::make_shared<qv::app::BootFrameSlot>();
    slot->bound_window.store(mock_win, std::memory_order_release);
    ViewerSessionTestAccessor::SetBootSlot(session, slot);

    ViewerSessionTestAccessor::Teardown(session);
    EXPECT_FALSE(ViewerSessionTestAccessor::HasBootSlot(session));
    EXPECT_EQ(slot->bound_window.load(std::memory_order_acquire), nullptr);
    EXPECT_NE(std::find(mock_win->killed_timers.begin(), mock_win->killed_timers.end(),
                        ViewerSession::kTimerFrame0Fallback),
              mock_win->killed_timers.end());

    // 3. ResetCanvasForEmptyFolder releases primary_tex_ and clears dimensions/title
    uint8_t px[16]{};
    const auto frame = MakeLightweightFrame(2u, 2u, qv::core::PixelFormat::BGRA8, px);
    const auto h = rhi_ptr->UploadPixelFrame(frame, false);
    ASSERT_NE(h, qv::rhi::kInvalidTexture);
    ViewerSessionTestAccessor::SetPrimaryTex(session, h);
    ViewerSessionTestAccessor::SetImageAndClientSize(session, 100u, 80u, 1280u, 720u);
    ViewerSessionTestAccessor::ResetEmptyFolder(session);
    EXPECT_EQ(ViewerSessionTestAccessor::PrimaryTex(session), qv::rhi::kInvalidTexture);
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalWidth(session), 0u);
    EXPECT_EQ(ViewerSessionTestAccessor::LogicalHeight(session), 0u);
    EXPECT_EQ(mock_win->last_title, "QuickView");
}

TEST(ThumbCacheAndPrimarySwapTests, FullscreenGalleryZeroVisibleEvictionAndOffscreenCleanup) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.governor->ConfigureForHardware(16ull * 1024ull * 1024ull * 1024ull, 0ull);
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    services.scheduler = qv::core::CreateJobScheduler(1);
    auto fs = std::make_unique<MockThumbFileSystem>();
    constexpr size_t kTotalItems = 1500u;
    for (size_t i = 0u; i < kTotalItems; ++i) {
        char name[64]{};
        std::snprintf(name, sizeof(name), "img_%04zu.png", i);
        fs->entries.push_back({name, std::string("C:/qv_fullgrid_test/") + name, 100u, static_cast<uint64_t>(i), false, false});
    }
    services.file_system = std::move(fs);
    auto mock_rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    MockRhiDevice* rhi_ptr = mock_rhi.get();
    services.rhi = std::move(mock_rhi);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    auto* gb = ViewerSessionTestAccessor::GalleryBridge(session);
    ASSERT_NE(nav, nullptr);
    ASSERT_NE(ui, nullptr);
    ASSERT_NE(gb, nullptr);

    ASSERT_TRUE(nav->OpenDirectory("C:/qv_fullgrid_test"));
    ui->Root().Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);
    auto panels = gb->PreparePanelsContext(session, *ui, false);
    ASSERT_NE(panels.gallery, nullptr);
    ASSERT_EQ(panels.gallery->items.size(), kTotalItems);
    ASSERT_NE(panels.gallery->notify_visible_range, nullptr);
    ASSERT_NE(panels.gallery->lookup_thumb, nullptr);

    uint8_t dummy = 0;
    // 1. 4K min-thumb worst case: 1,050 simultaneous visible 160x160 BGRA8 cards (~102.5 MiB <= 256 MiB, <= 1400 entries).
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 1049u, 525u, 160u);
    for (size_t i = 0u; i < 1050u; ++i) {
        auto tf = MakeLightweightFrame(160u, 160u, qv::core::PixelFormat::BGRA8, &dummy);
        ASSERT_TRUE(gb->CacheThumbnailFrame(rhi_ptr, std::string(panels.gallery->items[i].full_path_utf8), 160u, tf));
    }
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 1050u);
    EXPECT_LE(gb->ThumbCacheBytes(), ViewerGalleryBridge::kMaxThumbCacheBytes);

    // Every visible card including top row (0..40) must remain valid with zero self-eviction.
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 0u, 1049u, 525u, 160u);
    for (size_t i = 0u; i < 1050u; ++i) {
        EXPECT_NE(panels.gallery->lookup_thumb(panels.gallery->user_ctx, i, 160u).tex_handle,
                  qv::rhi::kInvalidTexture) << "Top/visible 4K card evicted at index " << i;
    }

    // 2. Scroll down so [0..449] go off-screen and upload [1050..1449]: off-screen entries evict cleanly while [450..1449] stay intact.
    panels.gallery->notify_visible_range(panels.gallery->user_ctx, 450u, 1449u, 950u, 160u);
    for (size_t i = 450u; i < 1050u; ++i) {
        EXPECT_NE(panels.gallery->lookup_thumb(panels.gallery->user_ctx, i, 160u).tex_handle,
                  qv::rhi::kInvalidTexture);
    }
    for (size_t i = 1050u; i < 1450u; ++i) {
        auto tf = MakeLightweightFrame(160u, 160u, qv::core::PixelFormat::BGRA8, &dummy);
        ASSERT_TRUE(gb->CacheThumbnailFrame(rhi_ptr, std::string(panels.gallery->items[i].full_path_utf8), 160u, tf));
    }
    EXPECT_LE(gb->ThumbCacheEntryCount(), ViewerGalleryBridge::kMaxThumbCacheEntries);
    EXPECT_LE(gb->ThumbCacheBytes(), ViewerGalleryBridge::kMaxThumbCacheBytes);
    for (size_t i = 450u; i < 1450u; ++i) {
        EXPECT_NE(panels.gallery->lookup_thumb(panels.gallery->user_ctx, i, 160u).tex_handle,
                  qv::rhi::kInvalidTexture) << "Visible scrolled 4K card evicted at index " << i;
    }
    EXPECT_EQ(panels.gallery->lookup_thumb(panels.gallery->user_ctx, 0u, 160u).tex_handle,
              qv::rhi::kInvalidTexture);

    // 3. Closing gallery releases all cached textures cleanly to 0 B.
    gb->EvictAllThumbnails(rhi_ptr);
    EXPECT_EQ(gb->ThumbCacheEntryCount(), 0u);
    EXPECT_EQ(gb->ThumbCacheBytes(), 0u);
    EXPECT_EQ(rhi_ptr->LiveTextureCount(), 0u);
    ViewerSessionTestAccessor::Teardown(session);
}

TEST(Round2WiringTests, ColorBridgeAndInputRouterHonorSettings) {
    // 1. ViewerColorBridge::PrepareCanvasColor honors zoom_mode_in / zoom_mode_out while leaving 100% zoom untouched.
    qv::app::ViewerColorBridge cb;
    MockRhiDevice rhi;
    qv::core::ConfigStore store;
    auto& cfg = store.Config();
    cfg.zoom_mode_in = 4;  // Fsr1Easu
    cfg.zoom_mode_out = 3; // Bicubic
    {
        qv::rhi::UberCanvasUniforms u{};
        u.zoom_scale = 1.0f;
        u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear);
        (void)cb.PrepareCanvasColor(nullptr, 1280u, 720u, cfg, rhi, u);
        EXPECT_EQ(u.filter_mode, static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear));
    }
    {
        qv::rhi::UberCanvasUniforms u{};
        u.zoom_scale = 2.0f;
        u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear);
        (void)cb.PrepareCanvasColor(nullptr, 1280u, 720u, cfg, rhi, u);
        EXPECT_EQ(u.filter_mode, static_cast<uint32_t>(qv::rhi::SampleFilterMode::Fsr1Easu));
    }
    {
        qv::rhi::UberCanvasUniforms u{};
        u.zoom_scale = 0.5f;
        u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear);
        (void)cb.PrepareCanvasColor(nullptr, 1280u, 720u, cfg, rhi, u);
        EXPECT_EQ(u.filter_mode, static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bicubic));
    }

    // 2. Bind an SDR frame -> verify Unmanaged fallback returns kInvalidTexture & SDR mode disables HDR output.
    uint8_t px[4] = {128u, 128u, 128u, 255u};
    auto sdr_frame = MakeLightweightFrame(1u, 1u, qv::core::PixelFormat::BGRA8, px);
    cb.BindFrameColor(sdr_frame, false);
    cfg.cms_enabled = true;
    cfg.cms_default_fallback = 3; // Unmanaged
    cfg.cms_rendering_intent = 0; // Perceptual
    cfg.hdr_enabled = false;
    cfg.advanced_color_mode = 0;  // SDR
    cfg.hdr_tone_mapping_mode = 2; // Bt2390
    cfg.exposure = 1.5f;
    {
        qv::rhi::UberCanvasUniforms u{};
        u.zoom_scale = 1.0f;
        const auto lut = cb.PrepareCanvasColor(nullptr, 1280u, 720u, cfg, rhi, u);
        EXPECT_EQ(lut, qv::rhi::kInvalidTexture);
        EXPECT_FALSE(cb.IsHdrOutputActive());
        EXPECT_EQ(u.flags & qv::rhi::UBER_FLAG_USE_LUT3D, 0u);
    }

    // 3. ViewerInputRouter honors wheel_zoom_mode=false, invert_wheel, esc_exit_in_fullscreen=false, invert_xbutton.
    struct FsMockWindow final : public qv::pal::IWindow {
        bool fullscreen = true;
        bool closed = false;
        void* NativeHandle() const noexcept override { return reinterpret_cast<void*>(0x2345); }
        void ShowAndPresentInitial(bool) noexcept override {}
        bool IsVisible() const noexcept override { return true; }
        void Invalidate() noexcept override {}
        void SetTitle(std::string_view) override {}
        void SetWindowRectPx(int32_t, int32_t, int32_t, int32_t, bool) noexcept override {}
        void GetWindowRectPx(int32_t r[4]) const noexcept override { r[0]=0; r[1]=0; r[2]=1280; r[3]=720; }
        void GetNormalRestoreRectPx(int32_t r[4]) const noexcept override { GetWindowRectPx(r); }
        void GetClientSizePx(uint32_t& w, uint32_t& h) const noexcept override { w=1280; h=720; }
        void GetMonitorWorkAreaPx(int32_t r[4]) const noexcept override { r[0]=0; r[1]=0; r[2]=1920; r[3]=1080; }
        float DpiScale() const noexcept override { return 1.0f; }
        void SetAlwaysOnTop(bool) noexcept override {}
        bool IsAlwaysOnTop() const noexcept override { return false; }
        void SetFullscreen(bool f) noexcept override { fullscreen = f; }
        bool IsFullscreen() const noexcept override { return fullscreen; }
        bool IsMinimized() const noexcept override { return false; }
        bool IsMaximized() const noexcept override { return false; }
        void ApplyPostFrame0Hydration(bool) noexcept override {}
        bool SetBackdropStyle(qv::pal::BackdropStyle) noexcept override { return true; }
        qv::pal::BackdropStyle GetBackdropStyle() const noexcept override { return qv::pal::BackdropStyle::Opaque; }
        void ApplyThemeChrome(bool, uint32_t) noexcept override {}
        void PostWindowAppMsg(uint32_t, uint64_t, int64_t) noexcept override {}
        void SetTimerMs(uint32_t, uint32_t) noexcept override {}
        void KillTimerId(uint32_t) noexcept override {}
        void SetCursorShape(qv::core::CursorShape) noexcept override {}
        void Close() noexcept override { closed = true; }
    };

    qv::app::AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    fs->entries = {
        {"a.png", "C:/qv_round2_nav/a.png", 100u, 10u, false, false},
        {"b.png", "C:/qv_round2_nav/b.png", 200u, 20u, false, false},
        {"c.png", "C:/qv_round2_nav/c.png", 300u, 30u, false, false},
    };
    services.file_system = std::move(fs);
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    services.config_store.Config().wheel_zoom_mode = false;
    services.config_store.Config().invert_wheel = false;
    services.config_store.Config().esc_exit_in_fullscreen = false;
    services.config_store.Config().invert_xbutton = true;

    qv::app::ViewerSession session(services);
    auto win = std::make_unique<FsMockWindow>();
    FsMockWindow* win_ptr = win.get();
    ViewerSessionTestAccessor::SetWindow(session, std::move(win));
    ViewerSessionTestAccessor::SetImageAndClientSize(session, 100u, 100u, 1280u, 720u);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    ASSERT_NE(ui, nullptr);
    qv::app::ViewerInputRouter router;

    // Seed 3 items in navigator so wheel / XButton nav step moves index deterministically.
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    ASSERT_NE(nav, nullptr);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_round2_nav"));
    ASSERT_TRUE(session.JumpToIndexAndDecode(1u));
    ASSERT_EQ(nav->CurrentIndex(), 1);

    // Wheel down with wheel_zoom_mode=false moves +1 (1 -> 2).
    qv::core::InputEvent ev_w{};
    ev_w.type = qv::core::InputEventType::MouseWheel;
    ev_w.wheel_delta = -1.0f;
    router.HandleInput(session, *ui, ev_w, 1000u);
    EXPECT_EQ(nav->CurrentIndex(), 2);

    // invert_wheel=true flips wheel down to -1 (2 -> 1).
    services.config_store.Config().invert_wheel = true;
    router.HandleInput(session, *ui, ev_w, 1020u);
    EXPECT_EQ(nav->CurrentIndex(), 1);

    // invert_xbutton=true flips X1 from -1 to +1 (1 -> 2).
    qv::core::InputEvent ev_x1{};
    ev_x1.type = qv::core::InputEventType::MouseDown;
    ev_x1.button = qv::core::MouseButton::X1;
    router.HandleInput(session, *ui, ev_x1, 1040u);
    EXPECT_EQ(nav->CurrentIndex(), 2);

    // Esc in fullscreen with esc_exit_in_fullscreen=false exits fullscreen without closing app.
    qv::core::InputEvent ev_esc{};
    ev_esc.type = qv::core::InputEventType::KeyDown;
    ev_esc.vk_code = 0x1Bu; // VK_ESCAPE
    router.HandleInput(session, *ui, ev_esc, 1060u);
    EXPECT_FALSE(win_ptr->fullscreen);
    EXPECT_FALSE(win_ptr->closed);

    // Re-enter fullscreen and set esc_exit_in_fullscreen=true -> Esc closes app directly.
    win_ptr->fullscreen = true;
    services.config_store.Config().esc_exit_in_fullscreen = true;
    router.HandleInput(session, *ui, ev_esc, 1080u);
    EXPECT_TRUE(win_ptr->fullscreen);
    EXPECT_TRUE(win_ptr->closed);

    ViewerSessionTestAccessor::Teardown(session);
}

TEST(ThumbCacheAndPrimarySwapTests, ViewerInputRouterReboundHotkeysUnboundAndDefaultWarp) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    fs->entries = {
        {"01.png", "C:/qv_hk/01.png", 10u, 1u, false, false},
        {"02.png", "C:/qv_hk/02.png", 10u, 2u, false, false},
        {"03.png", "C:/qv_hk/03.png", 10u, 3u, false, false},
    };
    services.file_system = std::move(fs);
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());

    ViewerSession session(services);
    auto mock_win = std::make_unique<MockWindow>();
    ViewerSessionTestAccessor::SetWindow(session, std::move(mock_win));
    ViewerSessionTestAccessor::SetImageAndClientSize(session, 100u, 100u, 800u, 600u);
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_hk"));
    qv::app::ViewerToolbarCommands::RegisterAll(session, *ui);
    qv::app::ViewerContextMenu::RegisterCommands(session, *ui);
    qv::app::ViewerInputRouter router;
    router.RegisterCommands(session, *ui);

    // 1. Default Left/Right preserve InputArbiter Warp navigation.
    qv::core::InputEvent ev_r{};
    ev_r.type = qv::core::InputEventType::KeyDown;
    ev_r.vk_code = 0x27u; // VK_RIGHT
    router.HandleInput(session, *ui, ev_r, 1000u);
    router.HandleInput(session, *ui, ev_r, 1020u); // <45ms enters Warp!
    EXPECT_EQ(nav->CurrentIndex(), 2);
    qv::core::InputEvent ev_up = ev_r;
    ev_up.type = qv::core::InputEventType::KeyUp;
    router.HandleInput(session, *ui, ev_up, 1030u);

    // 2. Rebind core.transform.rotate_right to 'K'; old 'R' does nothing, 'K' rotates 90 deg.
    auto& cfg = services.config_store.Config();
    ASSERT_TRUE(qv::core::SetHotkeyBinding(cfg.hotkey_rules, "core.transform.rotate_right", 'K', 0u).changed);
    qv::core::InputEvent ev_k{};
    ev_k.type = qv::core::InputEventType::KeyDown;
    ev_k.vk_code = 'K';
    router.HandleInput(session, *ui, ev_k, 1100u);
    EXPECT_EQ(ViewerSessionTestAccessor::View(session).transform.user_rot_steps, 1u);

    qv::core::InputEvent ev_old_r{};
    ev_old_r.type = qv::core::InputEventType::KeyDown;
    ev_old_r.vk_code = 'R';
    router.HandleInput(session, *ui, ev_old_r, 1150u);
    EXPECT_EQ(ViewerSessionTestAccessor::View(session).transform.user_rot_steps, 1u);

    // 3. Rebinding VK_LEFT to core.transform.flip_h bypasses default nav prev Warp.
    ASSERT_TRUE(qv::core::SetHotkeyBinding(cfg.hotkey_rules, "core.transform.flip_h", 0x25u, 0u).changed);
    qv::core::InputEvent ev_l{};
    ev_l.type = qv::core::InputEventType::KeyDown;
    ev_l.vk_code = 0x25u; // VK_LEFT
    router.HandleInput(session, *ui, ev_l, 1200u);
    EXPECT_EQ(nav->CurrentIndex(), 2);
    EXPECT_TRUE(ViewerSessionTestAccessor::View(session).transform.user_flip_h);

    // 4. ContextMenu dynamically reflects rebound shortcuts.
    std::vector<qv::ui::ContextMenuActionTile> top;
    std::vector<qv::ui::ContextMenuItem> items;
    qv::app::ViewerContextMenu::BuildMenuModel(session, *ui, top, items);
    bool found_k = false;
    for (const auto& it : items) {
        if (it.command_key == "core.submenu.transform") {
            for (const auto& ch : it.children) {
                if (ch.command_key == "transform.rotate_right") {
                    EXPECT_EQ(ch.shortcut, "K");
                    found_k = true;
                }
            }
        }
    }
    EXPECT_TRUE(found_k);

    ViewerSessionTestAccessor::Teardown(session);
}

TEST(ThumbCacheAndPrimarySwapTests, ViewerInputRouterMouseGesturesExecuteRealActions) {
    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto fs = std::make_unique<MockThumbFileSystem>();
    fs->entries = {
        {"a.png", "C:/qv_mg_test/a.png", 100u, 10u, false, false},
        {"b.png", "C:/qv_mg_test/b.png", 200u, 20u, false, false},
        {"c.png", "C:/qv_mg_test/c.png", 300u, 30u, false, false},
    };
    services.file_system = std::move(fs);
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    services.config_store.SetBenchMode(true);

    ViewerSession session(services);
    ViewerSessionTestAccessor::SetWindow(session, std::make_unique<MockWindow>());
    ViewerSessionTestAccessor::SetPrimaryTex(session, qv::rhi::RhiTextureHandle{1u});
    ViewerSessionTestAccessor::SetImageAndClientSize(session, 1000u, 800u, 1000u, 800u);
    auto* nav = ViewerSessionTestAccessor::Navigator(session);
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    ASSERT_NE(nav, nullptr);
    ASSERT_NE(ui, nullptr);
    ASSERT_TRUE(nav->OpenDirectory("C:/qv_mg_test"));
    ASSERT_TRUE(nav->JumpToIndex(1u));
    qv::app::ViewerToolbarCommands::RegisterAll(session, *ui);

    auto& cfg = services.config_store.Config();
    qv::app::ViewerInputRouter router;
    router.RegisterCommands(session, *ui);

    // 1. Default X1Click -> prev (1 -> 0), X2Click -> next (0 -> 1).
    auto send_btn = [&](qv::core::MouseButton btn, uint64_t ts) {
        qv::core::InputEvent ev{};
        ev.type = qv::core::InputEventType::MouseDown;
        ev.button = btn;
        ev.x_dip = 500.0f; ev.y_dip = 400.0f;
        router.HandleInput(session, *ui, ev, ts);
        ev.type = qv::core::InputEventType::MouseUp;
        router.HandleInput(session, *ui, ev, ts + 20u);
    };
    send_btn(qv::core::MouseButton::X1, 1000u);
    EXPECT_EQ(nav->CurrentIndex(), 0);
    send_btn(qv::core::MouseButton::X2, 1100u);
    EXPECT_EQ(nav->CurrentIndex(), 1);

    // 2. Custom MiddleClick -> core.transform.rotate_right rotates image CW.
    for (auto& r : cfg.mouse_gestures) {
        if (r.mod1 == 0u && r.mod2 == 0u && r.trigger == 4u /*MiddleClick*/) {
            r.action_id = "core.transform.rotate_right";
        }
    }
    send_btn(qv::core::MouseButton::Middle, 1200u);
    EXPECT_EQ(ViewerSessionTestAccessor::View(session).transform.user_rot_steps, 1u);

    // 3. Default VerticalWheel zooms in; Shift+VerticalWheel navigates next; Alt+VerticalWheel adjusts zoom_step.
    const float scale0 = ViewerSessionTestAccessor::View(session).scale;
    qv::core::InputEvent wh{};
    wh.type = qv::core::InputEventType::MouseWheel;
    wh.wheel_delta = 1.0f;
    wh.x_dip = 500.0f; wh.y_dip = 400.0f;
    router.HandleInput(session, *ui, wh, 1300u);
    EXPECT_GT(ViewerSessionTestAccessor::View(session).scale, scale0);

    wh.mods = qv::core::MOD_SHIFT;
    wh.wheel_delta = -1.0f;
    router.HandleInput(session, *ui, wh, 1400u);
    EXPECT_EQ(nav->CurrentIndex(), 2);

    const float step0 = cfg.zoom_step;
    wh.mods = qv::core::MOD_ALT;
    wh.wheel_delta = 1.0f;
    router.HandleInput(session, *ui, wh, 1500u);
    EXPECT_NEAR(cfg.zoom_step, step0 + 0.05f, 1e-4f);

    ViewerSessionTestAccessor::Teardown(session);
}

TEST(ThumbCacheAndPrimarySwapTests, UnlockedViewOpsAdaptWindowAndDragActionsRespectV6Default) {
    struct MutableRectWindow final : public qv::pal::IWindow {
        int32_t x = 200, y = 150, w = 800, h = 600;
        int     resize_calls = 0;
        void* NativeHandle() const noexcept override { return reinterpret_cast<void*>(0x5678); }
        void ShowAndPresentInitial(bool) noexcept override {}
        bool IsVisible() const noexcept override { return true; }
        void Invalidate() noexcept override {}
        void SetTitle(std::string_view) override {}
        void SetWindowRectPx(int32_t nx, int32_t ny, int32_t nw, int32_t nh, bool) noexcept override {
            x = nx; y = ny; w = nw; h = nh; ++resize_calls;
        }
        void GetWindowRectPx(int32_t out_r[4]) const noexcept override {
            out_r[0] = x; out_r[1] = y; out_r[2] = w; out_r[3] = h;
        }
        void GetNormalRestoreRectPx(int32_t out_r[4]) const noexcept override { GetWindowRectPx(out_r); }
        void GetClientSizePx(uint32_t& ow, uint32_t& oh) const noexcept override {
            ow = static_cast<uint32_t>(w); oh = static_cast<uint32_t>(h);
        }
        void GetMonitorWorkAreaPx(int32_t out_r[4]) const noexcept override {
            out_r[0] = 0; out_r[1] = 0; out_r[2] = 1920; out_r[3] = 1040;
        }
        float DpiScale() const noexcept override { return 1.0f; }
        void SetAlwaysOnTop(bool) noexcept override {}
        bool IsAlwaysOnTop() const noexcept override { return false; }
        void SetFullscreen(bool) noexcept override {}
        bool IsFullscreen() const noexcept override { return false; }
        bool IsMinimized() const noexcept override { return false; }
        bool IsMaximized() const noexcept override { return false; }
        void ApplyPostFrame0Hydration(bool) noexcept override {}
        bool SetBackdropStyle(qv::pal::BackdropStyle) noexcept override { return true; }
        qv::pal::BackdropStyle GetBackdropStyle() const noexcept override { return qv::pal::BackdropStyle::Opaque; }
        void ApplyThemeChrome(bool, uint32_t) noexcept override {}
        void PostWindowAppMsg(uint32_t, uint64_t, int64_t) noexcept override {}
        void SetTimerMs(uint32_t, uint32_t) noexcept override {}
        void KillTimerId(uint32_t) noexcept override {}
        void SetCursorShape(qv::core::CursorShape) noexcept override {}
        void Close() noexcept override {}
    };

    AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    services.scheduler = qv::core::CreateJobScheduler(1);
    services.platform = qv::pal::CreateWin32Platform();
    services.codecs = qv::codecs::CreateDefaultCodecRegistry();
    services.rhi = std::make_unique<MockRhiDevice>(services.governor.get());
    services.config_store.SetBenchMode(true);

    ViewerSession session(services);
    auto mwin = std::make_unique<MutableRectWindow>();
    auto* mwin_ptr = mwin.get();
    ViewerSessionTestAccessor::SetWindow(session, std::move(mwin));
    ViewerSessionTestAccessor::SetPrimaryTex(session, qv::rhi::RhiTextureHandle{1u});
    ViewerSessionTestAccessor::SetImageAndClientSize(session, 1000u, 500u, 800u, 600u);
    ViewerSessionTestAccessor::View(session).scale = 0.8f;
    auto* ui = ViewerSessionTestAccessor::UiBridge(session);
    ASSERT_NE(ui, nullptr);
    qv::app::ViewerToolbarCommands::RegisterAll(session, *ui);
    qv::app::ViewerInputRouter router;
    router.RegisterCommands(session, *ui);
    auto* bus = ViewerSessionTestAccessor::CmdBus(session);
    ASSERT_NE(bus, nullptr);
    const qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};

    // 1. Unlocked MouseWheel zoom resizes window; Ctrl+Wheel (zoom_lock_window) does NOT resize.
    qv::core::InputEvent wh{};
    wh.type = qv::core::InputEventType::MouseWheel;
    wh.wheel_delta = 1.0f;
    wh.x_dip = 400.0f; wh.y_dip = 300.0f;
    const int r0 = mwin_ptr->resize_calls;
    router.HandleInput(session, *ui, wh, 1000u);
    EXPECT_GT(mwin_ptr->resize_calls, r0);
    EXPECT_GT(mwin_ptr->w, 800);

    const int r_ctrl = mwin_ptr->resize_calls;
    wh.mods = qv::core::MOD_CTRL;
    router.HandleInput(session, *ui, wh, 1050u);
    EXPECT_EQ(mwin_ptr->resize_calls, r_ctrl);

    // 2. Unlocked view.fit, view.zoom_100, and transform.rotate_right adapt window rect.
    ASSERT_TRUE(bus->DispatchByKey("view.fit", cctx));
    EXPECT_EQ(mwin_ptr->w, 1000);
    EXPECT_EQ(mwin_ptr->h, 500);
    ASSERT_TRUE(bus->DispatchByKey("transform.rotate_right", cctx));
    EXPECT_EQ(mwin_ptr->w, 416); // ComputeAdaptedWindowRect clamps to 80% of 1040 = 832
    EXPECT_EQ(mwin_ptr->h, 832);
    ASSERT_TRUE(bus->DispatchByKey("view.zoom_100", cctx));
    EXPECT_EQ(mwin_ptr->w, 500); // ApplyWindowAnchorZoom clamps to full work_area (1040)
    EXPECT_EQ(mwin_ptr->h, 1000);

    // 3. Locking window preserves current scale with zero jump & blocks subsequent resizes.
    const float pre_lock_scale = ViewerSessionTestAccessor::View(session).scale;
    const int pre_lock_w = mwin_ptr->w;
    ASSERT_TRUE(bus->DispatchByKey("core.view.lock_window", cctx));
    EXPECT_TRUE(ViewerSessionTestAccessor::WindowLocked(session));
    EXPECT_FLOAT_EQ(ViewerSessionTestAccessor::View(session).scale, pre_lock_scale);
    EXPECT_EQ(mwin_ptr->w, pre_lock_w);

    const int r_locked = mwin_ptr->resize_calls;
    wh.mods = 0u;
    router.HandleInput(session, *ui, wh, 1100u);
    EXPECT_EQ(mwin_ptr->resize_calls, r_locked);
    ASSERT_TRUE(bus->DispatchByKey("view.zoom_100", cctx));
    ASSERT_TRUE(bus->DispatchByKey("view.fit", cctx));
    ASSERT_TRUE(bus->DispatchByKey("transform.rotate_left", cctx));
    EXPECT_EQ(mwin_ptr->resize_calls, r_locked);

    // 4. Default core.mouse.window_drag ALWAYS drags window even when image overflows;
    //    opt-in core.mouse.smart_drag pans when overflowing and drags window when not overflowing.
    EXPECT_TRUE(qv::core::IsMouseActionCompatibleWithTrigger("core.mouse.smart_drag",
                                                             static_cast<uint8_t>(qv::core::MouseTrig::LeftDrag)));
    ViewerSessionTestAccessor::SetImageAndClientSize(session, 2000u, 2000u, 500u, 500u);
    ViewerSessionTestAccessor::View(session).scale = 1.0f; // Overflowing!
    auto& cfg = services.config_store.Config();
    qv::core::InputEvent md{};
    md.type = qv::core::InputEventType::MouseDown;
    md.button = qv::core::MouseButton::Left;
    md.x_dip = 100.0f; md.y_dip = 100.0f;
    router.HandleInput(session, *ui, md, 2000u);
    md.type = qv::core::InputEventType::MouseMove;
    md.x_dip = 130.0f; md.y_dip = 120.0f;
    router.HandleInput(session, *ui, md, 2016u);
    EXPECT_TRUE(ViewerSessionTestAccessor::DraggingWindow(session));
    md.type = qv::core::InputEventType::MouseUp;
    router.HandleInput(session, *ui, md, 2032u);
    EXPECT_FALSE(ViewerSessionTestAccessor::DraggingWindow(session));

    for (auto& r : cfg.mouse_gestures) {
        if (r.mod1 == 0u && r.mod2 == 0u && r.trigger == static_cast<uint8_t>(qv::core::MouseTrig::LeftDrag)) {
            r.action_id = "core.mouse.smart_drag";
        }
    }
    md.type = qv::core::InputEventType::MouseDown;
    md.x_dip = 100.0f; md.y_dip = 100.0f;
    router.HandleInput(session, *ui, md, 2100u);
    md.type = qv::core::InputEventType::MouseMove;
    md.x_dip = 130.0f; md.y_dip = 120.0f;
    router.HandleInput(session, *ui, md, 2116u);
    md.x_dip = 160.0f; md.y_dip = 140.0f;
    router.HandleInput(session, *ui, md, 2124u);
    EXPECT_FALSE(ViewerSessionTestAccessor::DraggingWindow(session)); // Pans instead!
    EXPECT_GT(std::fabs(ViewerSessionTestAccessor::View(session).pan_x), 1.0f);
    md.type = qv::core::InputEventType::MouseUp;
    router.HandleInput(session, *ui, md, 2132u);

    ViewerSessionTestAccessor::SetImageAndClientSize(session, 400u, 300u, 800u, 600u);
    ViewerSessionTestAccessor::View(session).scale = 1.0f; // Fits inside!
    md.type = qv::core::InputEventType::MouseDown;
    md.x_dip = 100.0f; md.y_dip = 100.0f;
    router.HandleInput(session, *ui, md, 2200u);
    md.type = qv::core::InputEventType::MouseMove;
    md.x_dip = 130.0f; md.y_dip = 120.0f;
    router.HandleInput(session, *ui, md, 2216u);
    EXPECT_TRUE(ViewerSessionTestAccessor::DraggingWindow(session));
    md.type = qv::core::InputEventType::MouseUp;
    router.HandleInput(session, *ui, md, 2232u);

    ViewerSessionTestAccessor::Teardown(session);
}

} // namespace
