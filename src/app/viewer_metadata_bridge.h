#pragma once
#include "qv_codecs/image_metadata.h"
#include "qv_core/plugin_host.h"
#include "qv_pal/platform.h"
#include "qv_ui/info_panel.h"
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

// Async L2 metadata loader running exclusively on JobLane::ThumbnailAndIo.
// Delivers results via ViewerUiBridge::WrapWindowCallbacks intercepting kMsgMetadataReady.
class ViewerMetadataBridge final {
public:
    static constexpr uint32_t kMsgMetadataReady = 8u; // WM_APP + 8 (follows kMsgTitanReady = 7u)

    ViewerMetadataBridge();
    ~ViewerMetadataBridge();

    ViewerMetadataBridge(const ViewerMetadataBridge&) = delete;
    ViewerMetadataBridge& operator=(const ViewerMetadataBridge&) = delete;

    // Cancels any in-flight probe when the active image changes.
    void OnImageChanged(std::string_view path_utf8, std::string_view loader_name) noexcept;

    // Requests L2 probe if InfoPanel is in Full mode and cache misses.
    // Never performs disk I/O on the UI thread.
    void EnsureRequested(ViewerSession& session,
                         bool is_full_mode,
                         bool is_cloud_placeholder) noexcept;

    // Direct service entry point for unit tests without a full ViewerSession.
    void EnsureRequestedWithServices(qv::pal::IPlatform* platform,
                                     qv::core::JobScheduler* scheduler,
                                     qv::pal::IWindow* window,
                                     std::string_view path_utf8,
                                     std::string_view loader_name,
                                     qv::core::PixelFormat pixel_format,
                                     const qv::core::ColorMeta& color_meta,
                                     bool has_lut3d,
                                     bool is_full_mode,
                                     bool is_cloud_placeholder,
                                     qv::core::IPluginHost* plugin_host = nullptr) noexcept;

    // Called on UI thread when kMsgMetadataReady arrives via ViewerUiBridge::OnAppMessageThunk.
    bool OnMetadataReadyMessage(uint64_t generation) noexcept;

    // Copies cached L2 metadata and MetadataLoadState into InfoPanelData.
    void ApplyToInfoPanelData(std::string_view active_path_utf8,
                              qv::ui::InfoPanelData& out_data) const noexcept;

    // Detaches window pointer under shared lock so in-flight jobs never post to a destroyed window.
    void DetachWindow() noexcept;

    qv::ui::MetadataLoadState State() const noexcept { return state_; }
    uint64_t Generation() const noexcept { return generation_; }
    const qv::codecs::ImageMetadata& CachedMetadata() const noexcept { return cached_meta_; }

private:
    struct SharedState {
        mutable std::mutex          result_mtx;
        std::atomic<bool>           alive{true};
        qv::pal::IWindow*           window = nullptr;
        uint64_t                    in_flight_gen = 0;
        bool                        in_flight = false;
        uint64_t                    pending_gen = 0;
        std::string                 pending_path_utf8;
        qv::codecs::ImageMetadata   pending_meta{};
        std::vector<qv::core::PluginInfoRowCopy> pending_plugin_rows{};
        qv::ui::MetadataLoadState   pending_state = qv::ui::MetadataLoadState::Idle;
        bool                        has_pending_result = false;
    };

    struct JobContext {
        std::shared_ptr<SharedState>       shared;
        std::shared_ptr<std::atomic<bool>> cancel_token;
        qv::pal::IPlatform*                platform = nullptr;
        qv::core::IPluginHost*             plugin_host = nullptr;
        uint64_t                           generation = 0;
        std::string                        path_utf8;
        std::string                        loader_name;
        qv::core::PixelFormat              pixel_format = qv::core::PixelFormat::Unknown;
        qv::core::ColorMeta                color_meta{};
        bool                               has_lut3d = false;
    };

    static void RunProbeJob(void* ctx, const bool* lane_cancel_flag) noexcept;
    static void CleanupProbeJob(void* ctx) noexcept;

    std::shared_ptr<SharedState>       shared_;
    std::shared_ptr<std::atomic<bool>> active_cancel_;
    uint64_t                           generation_ = 0;
    std::string                        active_path_utf8_;
    std::string                        loader_name_;
    qv::ui::MetadataLoadState          state_ = qv::ui::MetadataLoadState::Idle;
    qv::codecs::ImageMetadata          cached_meta_{};
    std::vector<qv::core::PluginInfoRowCopy> cached_plugin_rows_{};
};

} // namespace qv::app
