#pragma once
#include "qv_codecs/exif_parser.h"
#include "qv_codecs/image_metadata.h"
#include "qv_core/input_arbiter.h"
#include "qv_rhi/rhi_device.h"
#include "qv_ui/ui_root.h"
#include "viewer_metadata_bridge.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

// Bridges InfoPanel (EXIF + on-demand 256-bin GPU histogram), Minimap (primary texture reuse + pan),
// Gallery / Filmstrip (async JobLane::ThumbnailAndIo LRU cache + strict cloud placeholder skip),
// Win32 clipboard copy, and M3-B2 keyboard shortcuts without touching any frozen .cpp files.
class ViewerGalleryBridge {
public:
    static constexpr size_t   kMaxThumbCacheEntries = 1400u;
    static constexpr size_t   kMaxThumbCacheBytes = 256ull * 1024ull * 1024ull;
    static constexpr size_t   kMaxFailedThumbEntries = 512u;
    static constexpr size_t   kMaxInFlightThumbs = 4u;
    static constexpr uint32_t kMaxUploadsPerFrame = 12u;
    static constexpr uint32_t kMsgMetadataReady = ViewerMetadataBridge::kMsgMetadataReady;

    ViewerGalleryBridge();
    ~ViewerGalleryBridge();

    ViewerGalleryBridge(const ViewerGalleryBridge&) = delete;
    ViewerGalleryBridge& operator=(const ViewerGalleryBridge&) = delete;

    void ReleaseGpuResources(qv::rhi::IRhiDevice* rhi) noexcept;
    void EvictAllThumbnails(qv::rhi::IRhiDevice* rhi) noexcept;
    void SyncGalleryVisibilityCache(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;

    // Accurate per-format GPU byte estimation for thumbnail cache & primary swap accounting.
    static size_t EstimateDimensionsGpuBytes(uint32_t width, uint32_t height,
                                             qv::core::PixelFormat fmt) noexcept;
    static size_t EstimatePixelFrameGpuBytes(const qv::core::PixelFrame& frame) noexcept;
    // Safely downscales BGRA8/BGRX8/RGBA8/RGBA16U/RGBA16F/RGBA32F frames exceeding max_edge while preserving source_width/source_height.
    static void DownscaleThumbnailFrameIfNeeded(qv::core::PixelFrame& frame, uint32_t max_edge) noexcept;

    size_t ThumbCacheEntryCount() const noexcept { return thumb_cache_.size(); }
    size_t ThumbCacheBytes() const noexcept { return thumb_cache_bytes_; }
    void SetMaxThumbCacheBytes(size_t max_bytes) noexcept { max_thumb_cache_bytes_ = max_bytes; }
    bool CacheThumbnailFrame(qv::rhi::IRhiDevice* rhi, std::string path_utf8,
                             uint32_t tier_px, const qv::core::PixelFrame& frame) noexcept;

    // Called when active image/codec changes; invalidates histogram cache and updates env demo zoom.
    void OnImageActivated(ViewerSession& session, ViewerUiBridge& ui_bridge,
                          std::string_view loader_name) noexcept;

    // Handles Tab, I, M, T, Shift+T, and gallery navigation keys. Returns true if consumed.
    bool HandleKeyDown(ViewerSession& session, ViewerUiBridge& ui_bridge,
                       const qv::core::InputEvent& ev, uint64_t now_ms) noexcept;

    // Applies pointer/wheel/key outcomes from UiRoot (minimap pan, gallery open, clipboard copy).
    void ApplyUiOutcome(ViewerSession& session, ViewerUiBridge& ui_bridge,
                        const qv::ui::UiPointerOutcome& out, uint64_t now_ms) noexcept;

    // Prepares UiPanelsContext for Update / Input / Emit and pumps async thumbnail GPU uploads.
    qv::ui::UiPanelsContext PreparePanelsContext(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                                 bool allow_gpu_work) noexcept;

    // Toolbar command toggles (wired from ViewerToolbarCommands).
    void ToggleGalleryCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void ToggleInfoCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void ToggleMinimapCommand(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;

    bool IsAllOpenDemoActive() const noexcept { return env_m3b2_all_open_; }
    bool HasPendingUploads() const noexcept;
    bool HasActiveThumbWork() const noexcept;
    bool OnMetadataReadyMessage(uint64_t generation) noexcept {
        return metadata_bridge_.OnMetadataReadyMessage(generation);
    }
    ViewerMetadataBridge& MetadataBridge() noexcept { return metadata_bridge_; }

    static bool CopyUtf8ToClipboard(std::string_view text_utf8) noexcept;
    void SyncFullGridWindowBounds(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void SyncPinnedFilmstripCanvasShift(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    bool WantDetailEntropy() const noexcept { return want_detail_entropy_.load(std::memory_order_acquire); }

private:
    struct ThumbCacheEntry {
        std::string               path_utf8;
        uint32_t                  tier_px = 0;
        qv::rhi::RhiTextureHandle tex = qv::rhi::kInvalidTexture;
        uint32_t                  w = 0;
        uint32_t                  h = 0;
        uint64_t                  last_use_tick = 0;
        uint64_t                  last_visible_seq = 0;
        size_t                    gpu_bytes = 0;
    };

    struct PendingThumbUpload {
        std::string          path_utf8;
        uint32_t             tier_px = 0;
        qv::core::PixelFrame frame;
        uint32_t             probed_w = 0;
        uint32_t             probed_h = 0;
        float                entropy_bits = 0.0f;
    };

    struct InFlightKey {
        std::string path_utf8;
        uint32_t    tier_px = 0;
    };

    struct FailedThumbEntry {
        std::string path_utf8;
        uint32_t    min_failed_tier_px = 0;
    };

    static qv::ui::GalleryThumbInfo LookupThumbThunk(void* ctx, size_t item_index, uint32_t desired_tier_px);
    static void NotifyVisibleRangeThunk(void* ctx, size_t first_idx, size_t last_idx,
                                        size_t center_idx, uint32_t desired_tier_px);

    qv::ui::GalleryThumbInfo LookupThumb(size_t item_index, uint32_t desired_tier_px) noexcept;
    void RequestVisibleThumbs(size_t first_idx, size_t last_idx, size_t center_idx,
                              uint32_t desired_tier_px) noexcept;
    bool PumpPendingThumbUploads(qv::rhi::IRhiDevice* rhi, ViewerUiBridge& ui_bridge) noexcept;
    void RecordFailedThumbLocked(std::string_view path_utf8, uint32_t tier_px) noexcept;
    void EvictOldestThumbIfNeeded(qv::rhi::IRhiDevice* rhi, size_t incoming_bytes) noexcept;
    void SyncGalleryItems(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void UpdateInfoPanelData(ViewerSession& session, ViewerUiBridge& ui_bridge,
                             bool allow_gpu_analysis) noexcept;
    void UpdateMinimapInput(ViewerSession& session) noexcept;
    void ParseExifHeaderCached(ViewerSession& session, std::string_view path_utf8,
                               bool is_full_mode, bool is_cloud_placeholder) noexcept;

    void UploadHistogramTexture(qv::rhi::IRhiDevice* rhi, bool is_dark) noexcept;

    std::shared_ptr<std::atomic<bool>> alive_;
    ViewerSession*                     bound_session_ = nullptr;
    std::string                        active_codec_name_;
    bool                               env_m3b2_all_open_ = false;
    bool                               applied_demo_init_ = false;
    float                              last_pinned_inset_px_ = 0.0f;

    // Cached InfoPanelData + async L2 metadata bridge + on-demand 256-bin histogram state
    qv::ui::InfoPanelData              info_data_{};
    ViewerMetadataBridge               metadata_bridge_{};
    qv::rhi::RhiTextureHandle          hist_cached_tex_ = qv::rhi::kInvalidTexture;
    qv::rhi::RhiTextureHandle          hist_gpu_tex_ = qv::rhi::kInvalidTexture;
    bool                               hist_cached_valid_ = false;
    bool                               hist_cached_is_dark_ = true;
    std::string                        sharp_cached_path_;

    // Cached MinimapInput
    qv::ui::MinimapInput               minimap_in_{};

    // Cached GalleryDataSource backing storage
    std::vector<std::string>           gallery_ext_storage_;
    std::vector<qv::ui::GalleryItemView> gallery_items_;
    uint64_t                           gallery_synced_gen_ = ~uint64_t{0};
    qv::ui::GalleryDataSource          gallery_src_{};

    // Thumbnail LRU cache & async decode queue
    std::vector<ThumbCacheEntry>       thumb_cache_;
    size_t                             thumb_cache_bytes_ = 0;
    size_t                             max_thumb_cache_bytes_ = kMaxThumbCacheBytes;
    uint64_t                           thumb_lru_tick_ = 0;
    uint64_t                           gallery_visible_frame_seq_ = 0;
    std::atomic<uint64_t>              thumb_epoch_{0};
    std::atomic<bool>                  want_detail_entropy_{false};
    bool                               was_gallery_visible_ = false;
    bool                               fullgrid_sizing_active_ = false;
    int32_t                            fullgrid_saved_rect_[4] = {};
    int32_t                            local_utc_offset_min_ = 0;
    mutable std::mutex                 thumb_mtx_;
    std::vector<InFlightKey>           in_flight_;
    std::vector<PendingThumbUpload>    pending_uploads_;
    std::vector<FailedThumbEntry>      failed_thumbs_;
};

} // namespace qv::app
