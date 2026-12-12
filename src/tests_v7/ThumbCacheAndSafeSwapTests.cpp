#include <gtest/gtest.h>
#include "viewer_gallery_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include "qv_codecs/decoder.h"
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <zlib.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace qv::app {

struct ThumbCacheTestPeer {
    static void EnqueuePending(ViewerGalleryBridge& bridge,
                               std::string path_utf8,
                               uint32_t tier_px,
                               qv::core::PixelFrame frame) {
        std::lock_guard<std::mutex> lk(bridge.thumb_mtx_);
        bridge.pending_uploads_.push_back(
            ViewerGalleryBridge::PendingThumbUpload{std::move(path_utf8), tier_px, std::move(frame)});
    }

    static bool Pump(ViewerGalleryBridge& bridge,
                     qv::rhi::IRhiDevice* rhi,
                     ViewerUiBridge& ui_bridge) noexcept {
        return bridge.PumpPendingThumbUploads(rhi, ui_bridge);
    }

    static void AddGalleryItem(ViewerGalleryBridge& bridge, std::string_view full_path_utf8) {
        qv::ui::GalleryItemView gv{};
        gv.full_path_utf8 = full_path_utf8;
        bridge.gallery_items_.push_back(gv);
    }

    static const std::vector<qv::ui::GalleryItemView>& GalleryItems(const ViewerGalleryBridge& bridge) {
        return bridge.gallery_items_;
    }

    static void BindMockWindow(ViewerSession& session, std::unique_ptr<qv::pal::IWindow> win) {
        session.window_ = std::move(win);
        session.native_hwnd_ = session.window_ ? session.window_->NativeHandle() : nullptr;
    }

    static void SetInitialPrimary(ViewerSession& session,
                                  qv::rhi::RhiTextureHandle tex,
                                  uint32_t w,
                                  uint32_t h) {
        session.primary_tex_ = tex;
        session.img_logical_w_ = w;
        session.img_logical_h_ = h;
        session.img_raw_w_ = w;
        session.img_raw_h_ = h;
    }

    static qv::rhi::RhiTextureHandle PrimaryTex(const ViewerSession& session) noexcept {
        return session.primary_tex_;
    }
    static uint32_t LogicalW(const ViewerSession& session) noexcept { return session.img_logical_w_; }
    static uint32_t LogicalH(const ViewerSession& session) noexcept { return session.img_logical_h_; }
    static ViewerUiBridge* UiBridge(ViewerSession& session) noexcept { return session.ui_bridge_.get(); }

    static void ApplyFrame(ViewerSession& session,
                           const qv::core::PixelFrame& frame,
                           std::string_view path_utf8) {
        session.ApplyFrameToViewAndPresent(frame, path_utf8, false);
    }
};

} // namespace qv::app

namespace {

class MemByteSource final : public qv::core::IByteSource {
public:
    explicit MemByteSource(std::span<const uint8_t> data) : data_(data) {}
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

std::vector<uint8_t> MakeSyntheticRgb8Png(uint32_t w, uint32_t h) {
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    AppendBe32(ihdr, w);
    AppendBe32(ihdr, h);
    ihdr.push_back(8u); // bit depth
    ihdr.push_back(2u); // RGB
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    AppendPngChunk(png, "IHDR", ihdr);

    const size_t row_bytes = static_cast<size_t>(w) * 3u;
    std::vector<uint8_t> raw(static_cast<size_t>(h) * (row_bytes + 1u), 0u);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = raw.data() + static_cast<size_t>(y) * (row_bytes + 1u);
        row[0] = 0u;
        uint8_t* px = row + 1u;
        for (uint32_t x = 0; x < w; ++x) {
            px[x * 3u + 0u] = static_cast<uint8_t>((x * 3u) & 0xFFu);
            px[x * 3u + 1u] = static_cast<uint8_t>((y * 5u) & 0xFFu);
            px[x * 3u + 2u] = static_cast<uint8_t>(((x + y) * 7u) & 0xFFu);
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

class MockWindow final : public qv::pal::IWindow {
public:
    void* NativeHandle() const noexcept override { return reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234)); }
    void ShowAndPresentInitial(bool) noexcept override {}
    bool IsVisible() const noexcept override { return true; }
    void Invalidate() noexcept override {}
    void SetTitle(std::string_view) override {}
    void SetWindowRectPx(int32_t, int32_t, int32_t, int32_t, bool) noexcept override {}
    void GetWindowRectPx(int32_t out_rect[4]) const noexcept override {
        out_rect[0] = 0; out_rect[1] = 0; out_rect[2] = 800; out_rect[3] = 600;
    }
    void GetNormalRestoreRectPx(int32_t out_rect[4]) const noexcept override { GetWindowRectPx(out_rect); }
    void GetClientSizePx(uint32_t& out_w, uint32_t& out_h) const noexcept override { out_w = 800; out_h = 600; }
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
    qv::pal::BackdropStyle GetBackdropStyle() const noexcept override { return qv::pal::BackdropStyle::Opaque; }
    void ApplyThemeChrome(bool, uint32_t) noexcept override {}
    void PostWindowAppMsg(uint32_t, uint64_t, int64_t) noexcept override {}
    void SetTimerMs(uint32_t, uint32_t) noexcept override {}
    void KillTimerId(uint32_t) noexcept override {}
    void Close() noexcept override {}
};

class MockRhiDevice final : public qv::rhi::IRhiDevice {
public:
    bool   force_upload_fail = false;
    size_t vram_budget_bytes = 256u * 1024u * 1024u;
    size_t used_vram_bytes = 0;
    uint32_t upload_calls = 0;
    uint32_t draw_calls = 0;
    std::unordered_map<qv::rhi::RhiTextureHandle, size_t> live_textures;
    qv::rhi::RhiTextureHandle next_handle = 100u;

    bool PresentFrame0Gdi(const qv::rhi::Frame0BlitDesc&) noexcept override { return true; }
    void OnWindowPaint(void*) noexcept override {}
    void OnWindowDestroyed(void*) noexcept override {}
    bool BeginAsyncInit(void*, bool) override { return true; }
    bool IsGpuReady() const noexcept override { return true; }
    bool IsTakeoverCommitted(void*) const noexcept override { return true; }
    bool CommitAtomicTakeover(void*) noexcept override { return true; }
    void ResizeWindow(void*, uint32_t, uint32_t, bool) override {}
    bool IsSwapChainHdrScRgb(void*) const noexcept override { return false; }
    void SetTransparentBackdrop(void*, bool) noexcept override {}
    void SetRootOpacity(void*, float) noexcept override {}
    void* GetOrCreateWebViewVisual(void*) noexcept override { return nullptr; }
    void SetWebViewVisualTransform(void*, bool, float, float, float, float, float, float, uint32_t) noexcept override {}
    uint32_t MaxTextureExtent() const noexcept override { return 16384u; }
    bool IsTexturePremultiplied(qv::rhi::RhiTextureHandle) const noexcept override { return false; }

    qv::rhi::RhiTextureHandle UploadPixelFrame(const qv::core::PixelFrame& frame, bool) override {
        ++upload_calls;
        if (force_upload_fail || !frame.IsValid()) return qv::rhi::kInvalidTexture;
        const size_t bytes = static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height) * 4u;
        if (used_vram_bytes + bytes > vram_budget_bytes) {
            return qv::rhi::kInvalidTexture;
        }
        const qv::rhi::RhiTextureHandle h = next_handle++;
        live_textures[h] = bytes;
        used_vram_bytes += bytes;
        return h;
    }

    qv::rhi::RhiTextureHandle CreateOrUpdateLut3D(uint32_t, const uint16_t*) override {
        return qv::rhi::kInvalidTexture;
    }
    qv::core::TileAtlasSlot UploadTileToAtlas(const qv::core::PixelFrame&, qv::core::TileKey) override {
        return {};
    }
    void EvictTileSlot(qv::core::TileAtlasSlot) noexcept override {}
    qv::rhi::TileIndirectionView UpdateTileIndirection(
        uint32_t, uint32_t, uint8_t, const qv::core::MipPyramid&) override { return {}; }
    uint32_t TileAtlasCapacity() const noexcept override { return 0; }
    void ReleaseTileAtlas() noexcept override {}

    void ReleaseTexture(qv::rhi::RhiTextureHandle handle) noexcept override {
        auto it = live_textures.find(handle);
        if (it != live_textures.end()) {
            used_vram_bytes = (used_vram_bytes >= it->second) ? (used_vram_bytes - it->second) : 0u;
            live_textures.erase(it);
        }
    }

    void BeginFrame(void*, uint32_t) override {}
    void DrawCanvas(qv::rhi::RhiTextureHandle, qv::rhi::RhiTextureHandle, qv::rhi::RhiTextureHandle,
                    const qv::rhi::TileIndirectionView*, const qv::rhi::UberCanvasUniforms&) override {
        ++draw_calls;
    }
    void EndFrameAndPresent(void*, bool) override {}
    qv::rhi::ImageAnalysisResult RunImageAnalysis(
        qv::rhi::RhiTextureHandle, qv::rhi::RhiTextureHandle, bool) override { return {}; }
    bool RenderCanvasToRgba8ForTesting(
        uint32_t, uint32_t, qv::rhi::RhiTextureHandle, qv::rhi::RhiTextureHandle,
        qv::rhi::RhiTextureHandle, const qv::rhi::TileIndirectionView*,
        const qv::rhi::UberCanvasUniforms&, uint8_t*) override { return false; }
    bool SimulateDeviceLostForTesting(void*) override { return true; }
    void SetGlyphRasterizer(qv::rhi::IGlyphRasterizer*) noexcept override {}
    void SetUiOverlayCallback(UiOverlayCallbackFn, void*) noexcept override {}
    void SetDebugTileBordersOverride(bool) noexcept override {}
    bool GetDebugTileBordersOverride() const noexcept override { return false; }
    void InvalidateBlurSnapshot() noexcept override {}
    qv::rhi::GpuFrameTimings GetLastGpuFrameTimings() const noexcept override { return {}; }
    qv::rhi::ISdfUiBatcher* UiBatcher() noexcept override { return nullptr; }
};

TEST(ThumbCacheAndSafeSwapTests, WuffsPngThumbnailStreamingDownsamplePreservesSourceDims) {
    const auto png = MakeSyntheticRgb8Png(1024u, 512u);
    MemByteSource src(png);
    auto dec = qv::codecs::CreateWuffsDecoder();
    ASSERT_NE(dec, nullptr);

    qv::codecs::DecodeRequest thumb_req{};
    thumb_req.is_thumbnail = true;
    thumb_req.target_max_edge = 320u;
    auto thumb = dec->Decode(src, thumb_req);
    ASSERT_TRUE(thumb.has_value());
    EXPECT_LE(std::max(thumb->width, thumb->height), 320u);
    EXPECT_EQ(thumb->width, 320u);
    EXPECT_EQ(thumb->height, 160u);
    EXPECT_EQ(thumb->source_width, 1024u);
    EXPECT_EQ(thumb->source_height, 512u);
    EXPECT_EQ(thumb->format, qv::core::PixelFormat::BGRA8);

    // Full-resolution decode must remain unaffected when target_max_edge == 0.
    qv::codecs::DecodeRequest full_req{};
    full_req.is_thumbnail = false;
    full_req.target_max_edge = 0u;
    auto full = dec->Decode(src, full_req);
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(full->width, 1024u);
    EXPECT_EQ(full->height, 512u);
    EXPECT_EQ(full->source_width, 1024u);
    EXPECT_EQ(full->source_height, 512u);
}

TEST(ThumbCacheAndSafeSwapTests, WorkerCpuDownscalePreservesSourceDimsAndSkipsNonBgra8) {
    // 1. Oversized BGRA8 frame is downscaled to <= 320px while preserving original source_width/height.
    qv::core::PixelFrame bgra = qv::core::AllocateBgra8Frame(1000u, 500u);
    ASSERT_TRUE(bgra.IsValid());
    std::memset(bgra.planes[0].ptr, 0x80, bgra.total_cpu_bytes);
    bgra.source_width = 1000u;
    bgra.source_height = 500u;

    qv::core::PixelFrame scaled = qv::app::ViewerGalleryBridge::DownscaleThumbFrameIfNeeded(std::move(bgra), 320u);
    ASSERT_TRUE(scaled.IsValid());
    EXPECT_EQ(scaled.width, 320u);
    EXPECT_EQ(scaled.height, 160u);
    EXPECT_EQ(scaled.source_width, 1000u);
    EXPECT_EQ(scaled.source_height, 500u);
    EXPECT_EQ(scaled.format, qv::core::PixelFormat::BGRA8);

    // 2. Non-BGRA8 frame (RGBA16F) must be skipped safely without OOB reads.
    qv::core::PixelFrame hdr = qv::core::AllocateRgba16fFrame(640u, 480u);
    ASSERT_TRUE(hdr.IsValid());
    hdr.source_width = 640u;
    hdr.source_height = 480u;
    qv::core::PixelFrame untouched = qv::app::ViewerGalleryBridge::DownscaleThumbFrameIfNeeded(std::move(hdr), 320u);
    ASSERT_TRUE(untouched.IsValid());
    EXPECT_EQ(untouched.width, 640u);
    EXPECT_EQ(untouched.height, 480u);
    EXPECT_EQ(untouched.format, qv::core::PixelFormat::RGBA16F);
}

TEST(ThumbCacheAndSafeSwapTests, GalleryBridgeEnforcesVramCapAndEvictsOnClose) {
    MockRhiDevice rhi;
    qv::app::ViewerGalleryBridge bridge;
    qv::app::ViewerUiBridge ui_bridge;

    // Enqueue 12 x (1024x1024 BGRA8 = 4 MiB each = 48 MiB total > 32 MiB hard cap).
    std::vector<std::string> paths;
    paths.reserve(12u);
    for (int i = 0; i < 12; ++i) {
        paths.push_back("img_" + std::to_string(i) + ".png");
        qv::app::ThumbCacheTestPeer::AddGalleryItem(bridge, paths.back());
    }
    for (int i = 0; i < 12; ++i) {
        qv::core::PixelFrame f = qv::core::AllocateBgra8Frame(1024u, 1024u);
        ASSERT_TRUE(f.IsValid());
        f.source_width = 4096u;
        f.source_height = 2160u;
        qv::app::ThumbCacheTestPeer::EnqueuePending(bridge, paths[static_cast<size_t>(i)], 512u, std::move(f));
    }

    while (bridge.HasPendingUploads()) {
        EXPECT_TRUE(qv::app::ThumbCacheTestPeer::Pump(bridge, &rhi, ui_bridge));
        EXPECT_LE(bridge.ThumbCacheVramBytes(), qv::app::ViewerGalleryBridge::kMaxThumbCacheVramBytes);
        EXPECT_LE(rhi.used_vram_bytes, qv::app::ViewerGalleryBridge::kMaxThumbCacheVramBytes);
    }

    // 32 MiB / 4 MiB per texture = at most 8 cached textures live in GPU memory.
    EXPECT_EQ(bridge.ThumbCacheCount(), 8u);
    EXPECT_EQ(bridge.ThumbCacheVramBytes(), 32u * 1024u * 1024u);
    EXPECT_EQ(rhi.live_textures.size(), 8u);

    // Detail-mode resolution backfill must record original source_width/source_height (4096x2160).
    const auto& items = qv::app::ThumbCacheTestPeer::GalleryItems(bridge);
    ASSERT_FALSE(items.empty());
    EXPECT_EQ(items[0].image_width, 4096u);
    EXPECT_EQ(items[0].image_height, 2160u);

    // Enqueue one more pending upload, then close gallery (EvictAllThumbTextures) and verify full release.
    qv::core::PixelFrame extra = qv::core::AllocateBgra8Frame(256u, 256u);
    qv::app::ThumbCacheTestPeer::EnqueuePending(bridge, "extra.png", 320u, std::move(extra));
    EXPECT_TRUE(bridge.HasPendingUploads());

    bridge.EvictAllThumbTextures(&rhi);
    EXPECT_EQ(bridge.ThumbCacheCount(), 0u);
    EXPECT_EQ(bridge.ThumbCacheVramBytes(), 0u);
    EXPECT_FALSE(bridge.HasPendingUploads());
    EXPECT_EQ(rhi.live_textures.size(), 0u);
    EXPECT_EQ(rhi.used_vram_bytes, 0u);
}

TEST(ThumbCacheAndSafeSwapTests, ApplyFrameRetainsPrimaryOnUploadFailureAndRetriesAfterThumbEvict) {
    qv::app::AppServices services{};
    services.governor = qv::core::CreateMemoryBudgetGovernor();
    auto mock_rhi = std::make_unique<MockRhiDevice>();
    MockRhiDevice* rhi_ptr = mock_rhi.get();
    services.rhi = std::move(mock_rhi);

    qv::app::ViewerSession session(services);
    qv::app::ThumbCacheTestPeer::BindMockWindow(session, std::make_unique<MockWindow>());

    // Seed an existing valid primary texture (512x512 = 1 MiB).
    qv::core::PixelFrame prev_frame = qv::core::AllocateBgra8Frame(512u, 512u);
    ASSERT_TRUE(prev_frame.IsValid());
    const qv::rhi::RhiTextureHandle prev_tex = rhi_ptr->UploadPixelFrame(prev_frame, false);
    ASSERT_NE(prev_tex, qv::rhi::kInvalidTexture);
    qv::app::ThumbCacheTestPeer::SetInitialPrimary(session, prev_tex, 512u, 512u);

    // Part A: Persistent upload failure retains previous primary_tex_ and metadata, and triggers OSD warning.
    rhi_ptr->force_upload_fail = true;
    qv::core::PixelFrame next_frame = qv::core::AllocateBgra8Frame(1024u, 1024u);
    ASSERT_TRUE(next_frame.IsValid());
    qv::app::ThumbCacheTestPeer::ApplyFrame(session, next_frame, "next.png");

    EXPECT_EQ(qv::app::ThumbCacheTestPeer::PrimaryTex(session), prev_tex);
    EXPECT_EQ(qv::app::ThumbCacheTestPeer::LogicalW(session), 512u);
    EXPECT_EQ(qv::app::ThumbCacheTestPeer::LogicalH(session), 512u);
    EXPECT_EQ(rhi_ptr->live_textures.count(prev_tex), 1u);
    auto* ui = qv::app::ThumbCacheTestPeer::UiBridge(session);
    ASSERT_NE(ui, nullptr);
    EXPECT_TRUE(ui->Root().Osd().IsVisible());

    // Part B: Tight VRAM cap (8 MiB): 1 MiB primary + 4 MiB thumb = 5 MiB used.
    // Uploading a 4 MiB primary fails first attempt (5 + 4 > 8), evicts gallery thumbs (1 MiB left),
    // retries (1 + 4 <= 8), succeeds, and releases old primary_tex_.
    rhi_ptr->force_upload_fail = false;
    rhi_ptr->vram_budget_bytes = 8u * 1024u * 1024u;
    auto* gb = ui->GalleryBridge();
    ASSERT_NE(gb, nullptr);
    qv::core::PixelFrame thumb = qv::core::AllocateBgra8Frame(1024u, 1024u);
    ASSERT_TRUE(thumb.IsValid());
    qv::app::ThumbCacheTestPeer::EnqueuePending(*gb, "thumb0.png", 512u, std::move(thumb));
    ASSERT_TRUE(qv::app::ThumbCacheTestPeer::Pump(*gb, rhi_ptr, *ui));
    EXPECT_EQ(gb->ThumbCacheCount(), 1u);
    EXPECT_EQ(rhi_ptr->used_vram_bytes, 5u * 1024u * 1024u);

    qv::app::ThumbCacheTestPeer::ApplyFrame(session, next_frame, "next_ok.png");
    EXPECT_NE(qv::app::ThumbCacheTestPeer::PrimaryTex(session), qv::rhi::kInvalidTexture);
    EXPECT_NE(qv::app::ThumbCacheTestPeer::PrimaryTex(session), prev_tex);
    EXPECT_EQ(rhi_ptr->live_textures.count(prev_tex), 0u);
    EXPECT_EQ(gb->ThumbCacheCount(), 0u);
    EXPECT_EQ(qv::app::ThumbCacheTestPeer::LogicalW(session), 1024u);
    EXPECT_EQ(qv::app::ThumbCacheTestPeer::LogicalH(session), 1024u);
}

} // namespace
