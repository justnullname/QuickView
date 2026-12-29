#pragma once
#include "qv_core/ocr_service.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/plugin_host.h"
#include "qv_pal/platform.h"
#include "qvx_analyzer.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

// Testable 3-tier OCR backend hook interface (Native PDF text > Analyzer plugin > WinRT OCR).
struct ThreeTierOcrHooks {
    void* ctx = nullptr;
    bool (*try_native_text)(void* ctx, qv::core::OcrDocument& out_doc) = nullptr;
    int32_t (*try_analyzer_plugin)(void* ctx, const bool* cancel_flag, qv::core::OcrDocument& out_doc) = nullptr;
    bool (*try_winrt_fallback)(void* ctx, const bool* cancel_flag, qv::core::OcrDocument& out_doc) = nullptr;
};

// Executes strict priority: Native -> Analyzer plugin -> WinRT fallback (respects cancel_flag).
bool ExecuteThreeTierOcr(const ThreeTierOcrHooks& hooks, const bool* cancel_flag, qv::core::OcrDocument& out_doc);

// Manages core.tools.ocr (Alt+O), 3-tier OCR routing, 60s idle analyzer context teardown,
// 80ms delayed scan strip, 4px drag pass-through, Ctrl+A/C, two-stage Esc, safe URL clicks,
// and Shift+LeftDrag ROI partial OCR socket.
class ViewerOcrBridge {
public:
    static constexpr uint32_t kMsgOcrReady = 13u;         // WM_APP + 13
    static constexpr uint32_t kTimerOcrScanDelay = 126u;
    static constexpr uint32_t kTimerOcrIdleUnload = 127u;
    static constexpr uint32_t kAnalyzerIdleTeardownMs = 60000u;

    ViewerOcrBridge();
    ~ViewerOcrBridge();
    ViewerOcrBridge(const ViewerOcrBridge&) = delete;
    ViewerOcrBridge& operator=(const ViewerOcrBridge&) = delete;

    void RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    bool TriggerOcr(ViewerSession& session, ViewerUiBridge& ui_bridge,
                    const float* roi_norm = nullptr, bool explicit_mode = true,
                    bool force_visual_ocr = false, bool native_only = false) noexcept;
    bool TriggerSilentNativeText(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
        return TriggerOcr(session, ui_bridge, nullptr, false, false, true);
    }
    void CopySelectionOrAll(ViewerUiBridge& ui_bridge) noexcept;
    void OnPluginConfigChanged() noexcept { DestroyCachedAnalyzerContext(); }
    void HandleReadyMessage(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t gen) noexcept;
    void HandleTimer(ViewerSession& session, ViewerUiBridge& ui_bridge, uint32_t timer_id) noexcept;
    bool HandleKeyDown(ViewerSession& session, ViewerUiBridge& ui_bridge,
                       uint32_t vk_code, uint8_t mods) noexcept;
    bool HandleOverlayPointerOutcome(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                     bool clicked_url, std::string_view url_utf8,
                                     bool roi_completed, const float roi_norm[4]) noexcept;
    void OnImageChangedOrTransformed(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void Detach() noexcept;

    uint32_t IdleTeardownCount() const noexcept {
        return shared_ ? shared_->idle_teardown_count.load(std::memory_order_acquire) : 0u;
    }
    void ForceIdleTeardownForTesting() noexcept { DestroyCachedAnalyzerContext(); }

private:
    struct OcrSharedState {
        std::atomic<bool>          alive{true};
        std::atomic<bool>          cancel{false};
        std::atomic<uint64_t>      gen{0u};
        std::mutex                 mtx;
        qv::core::OcrDocument      pending_doc{};
        bool                       pending_ok = false;
        bool                       pending_explicit = true;
        void*                      window = nullptr;
        std::mutex                 analyzer_mtx;
        const QVX_Analyzer_VTable* cached_analyzer_vt = nullptr;
        QVX_AnalyzerContext        cached_analyzer_ctx = nullptr;
        std::string                cached_analyzer_pid{};
        std::string                cached_analyzer_preset{};
        std::atomic<uint32_t>      idle_teardown_count{0u};

        ~OcrSharedState() { DestroyAnalyzerSafe(); }
        void DestroyAnalyzerSafe() noexcept {
            std::lock_guard<std::mutex> lk(analyzer_mtx);
            if (cached_analyzer_vt && cached_analyzer_ctx && cached_analyzer_vt->destroy_context) {
                cached_analyzer_vt->destroy_context(cached_analyzer_ctx);
                idle_teardown_count.fetch_add(1u, std::memory_order_acq_rel);
            }
            cached_analyzer_ctx = nullptr;
            cached_analyzer_vt = nullptr;
            cached_analyzer_pid.clear();
            cached_analyzer_preset.clear();
        }
    };
    struct OcrBind { ViewerOcrBridge* ocr = nullptr; ViewerSession* s = nullptr; ViewerUiBridge* ui = nullptr; };

    void CancelActiveOcr() noexcept;
    void DestroyCachedAnalyzerContext() noexcept;

    bool                            cmd_registered_ = false;
    OcrBind                         bind_ctx_{};
    std::shared_ptr<OcrSharedState> shared_;
    std::string                     active_path_utf8_{};
};

} // namespace qv::app
