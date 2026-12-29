#pragma once
#include "qv_core/pixel_frame.h"
#include "qv_core/plugin_host.h"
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

// Pure ratio mapper preserving reading progress across reflowable document page-count changes.
uint32_t ComputeReflowMappedPage(uint32_t old_page_index,
                                 uint32_t old_page_count,
                                 uint32_t new_page_count) noexcept;

// Manages QVX_DECODER_ROLE_DOCUMENT multi-page Book Mode navigation and 120ms debounced
// QVX_DECODER_CAP_VECTOR_ROI overlay without modifying frozen viewer_session_input.cpp.
class ViewerBookMode {
public:
    static constexpr uint32_t kVectorRoiDebounceMs = 120u;
    static constexpr uint32_t kMsgBookRoiReady = 10u; // WM_APP + 10
    static constexpr float    kRoiZoomThreshold = 1.02f;
    static constexpr uint32_t kMaxRoiAxisPx = 3840u;
    static constexpr size_t   kMaxArchiveMemDocBytes = 64u * 1024u * 1024u;

    ViewerBookMode();
    ~ViewerBookMode();
    ViewerBookMode(const ViewerBookMode&) = delete;
    ViewerBookMode& operator=(const ViewerBookMode&) = delete;

    void DetachWindow() noexcept;

    void OnDocumentActivated(std::string_view path_utf8,
                             std::string_view plugin_id,
                             uint8_t role,
                             uint32_t caps,
                             uint32_t page_index,
                             uint32_t page_count,
                             uint32_t logical_w,
                             uint32_t logical_h) noexcept;
    void Clear(ViewerSession* session) noexcept;
    void SetArchiveMemoryDoc(std::shared_ptr<const std::vector<uint8_t>> bytes,
                             std::string_view entry_name) noexcept;

    bool IsActive() const noexcept { return active_; }
    bool IsMultiPage() const noexcept { return active_ && page_count_ > 1u; }
    bool HasVectorRoi() const noexcept { return active_ && (caps_ & QVX_DECODER_CAP_VECTOR_ROI) != 0u; }
    bool HasTextExtract() const noexcept { return active_ && (caps_ & QVX_DECODER_CAP_TEXT_EXTRACT) != 0u; }
    uint32_t Caps() const noexcept { return caps_; }
    uint32_t PageIndex() const noexcept { return page_index_; }
    uint32_t PageCount() const noexcept { return page_count_; }
    const std::string& PluginId() const noexcept { return plugin_id_; }
    const std::string& PathUtf8() const noexcept { return path_utf8_; }
    std::shared_ptr<const std::vector<uint8_t>> ArchiveMemoryDoc() const noexcept { return archive_mem_doc_; }
    const std::string& ArchiveEntryName() const noexcept { return archive_entry_name_; }

    bool TryStepPage(ViewerSession& session, ViewerUiBridge& ui_bridge, int32_t delta) noexcept;
    bool TryJumpToPage(ViewerSession& session, ViewerUiBridge& ui_bridge, uint32_t target_page) noexcept;
    void ApplyToInfoPanelData(std::string_view active_path_utf8, qv::ui::InfoPanelData& out_data) const noexcept;

    // Called on zoom/pan stop or kTimerSvgRoi firing; returns true if handled by Book Mode.
    void ScheduleVectorRoiIfNeeded(ViewerSession& session) noexcept;
    bool RunVectorRoiTimer(ViewerSession& session) noexcept;
    bool OnBookRoiReadyMessage(ViewerSession& session, uint64_t gen) noexcept;
    void InvalidateForPluginParamChange(ViewerSession& session, std::string_view plugin_id) noexcept;

private:
    struct RoiResult {
        uint64_t             gen = 0u;
        uint32_t             page_index = 0u;
        std::string          path_utf8{};
        qv::core::PixelFrame frame{};
        float                pan_x = 0.0f;
        float                pan_y = 0.0f;
        uint32_t             dst_w = 0u;
        uint32_t             dst_h = 0u;
    };

    struct RoiSharedState {
        std::atomic<bool>          alive{true};
        std::atomic<uint64_t>      gen{0u};
        std::mutex                 mtx;
        std::unique_ptr<RoiResult> pending;
        void*                      window = nullptr; // qv::pal::IWindow*, guarded by mtx
    };

    void ReleaseRoiOverlay(ViewerSession* session) noexcept;
    void SubmitActivePageDecode(ViewerSession& session,
                                bool preserve_ratio = false,
                                uint32_t old_page_index = 0u,
                                uint32_t old_page_count = 0u) noexcept;

    bool                            active_ = false;
    std::string                     path_utf8_{};
    std::string                     plugin_id_{};
    uint32_t                        caps_ = 0u;
    uint32_t                        page_index_ = 0u;
    uint32_t                        page_count_ = 0u;
    uint32_t                        doc_w_ = 0u;
    uint32_t                        doc_h_ = 0u;
    std::shared_ptr<const std::vector<uint8_t>> archive_mem_doc_;
    std::string                     archive_entry_name_{};
    std::shared_ptr<RoiSharedState> roi_shared_;
};

} // namespace qv::app
