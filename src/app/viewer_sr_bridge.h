#pragma once
#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_core/plugin_host.h"
#include "qv_rhi/rhi_device.h"
#include "qvx_processor.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

struct SrSafetyCheckInput {
    uint32_t img_w = 0u;
    uint32_t img_h = 0u;
    bool     is_webview_svg = false;
    uint32_t anim_frame_count = 1u;
};

struct SrRunOutcome {
    bool                      succeeded = false;
    bool                      cancelled = false;
    int32_t                   error_code = QVX_OK;
    uint32_t                  out_w = 0u;
    uint32_t                  out_h = 0u;
    float                     scale_factor = 1.0f;
    double                    elapsed_ms = 0.0;
    std::string               model_name{};
    qv::rhi::RhiTextureHandle out_tex = qv::rhi::kInvalidTexture;
};

// Pure testable guard check (Audit 04#10).
bool IsSrInputAllowed(const SrSafetyCheckInput& in) noexcept;

// Pure testable execution policy verifying cancel isolation and strict no-FSR-downgrade contract.
using SrBackendInvokeFn = int32_t (*)(void* ctx, const bool* cancel_flag, uint32_t& out_w, uint32_t& out_h,
                                      qv::rhi::RhiTextureHandle& out_tex);
SrRunOutcome ExecuteSrPolicy(SrBackendInvokeFn invoke_fn, void* ctx, const bool* cancel_flag) noexcept;

// Manages neural AI Super-Resolution (sr_ncnn_vulkan.qvx process_gpu), live progress OSD,
// cancel isolation, and single-pass UberCanvas Split-Curtain Compare Mode (never overrides scaling filter).
class ViewerSrBridge {
public:
    static constexpr uint32_t kMsgSrProgress = 11u;      // WM_APP + 11
    static constexpr uint32_t kMsgSrDone = 12u;          // WM_APP + 12
    static constexpr uint32_t kTimerSrDebounce = 125u;
    static constexpr uint32_t kMaxSrDim = 4096u;
    static constexpr uint64_t kMaxSrPixels = 16'000'000ull;
    static constexpr uint32_t kMaxSrAnimFrames = 200u;

    ViewerSrBridge();
    ~ViewerSrBridge();
    ViewerSrBridge(const ViewerSrBridge&) = delete;
    ViewerSrBridge& operator=(const ViewerSrBridge&) = delete;

    // Registers "core.tools.upscale" (Shift+S) ONLY when an enabled upscaler plugin exists!
    void RefreshRegistration(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    bool HasUpscalerPlugin() const noexcept { return !upscaler_plugin_id_.empty(); }
    bool IsCompareActive() const noexcept { return compare_active_; }
    const std::string& BadgeUtf8() const noexcept { return sr_badge_utf8_; }

    bool TriggerUpscale(ViewerSession& session, ViewerUiBridge& ui_bridge, bool is_auto = false) noexcept;
    void OnZoomChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void OnImageChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void OnCompareRatioChanged(ViewerSession& session, float ratio) noexcept;
    bool ExitCompareIfActive(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void HandleProgressMessage(ViewerUiBridge& ui_bridge) noexcept;
    void HandleDoneMessage(ViewerSession& session, ViewerUiBridge& ui_bridge,
                           uint64_t gen, bool open_compare) noexcept;
    void HandleDebounceTimer(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void Detach(qv::rhi::IRhiDevice* rhi) noexcept;

private:
    struct SrSharedState {
        std::atomic<bool>     alive{true};
        std::atomic<bool>     cancel{false};
        std::atomic<uint64_t> gen{0u};
        std::atomic<float>    progress_01{-1.0f};
        std::mutex            mtx;
        std::string           progress_text{};
        SrRunOutcome          result{};
        void*                 window = nullptr;
    };
    struct BindPair { ViewerSrBridge* sr = nullptr; ViewerSession* s = nullptr; ViewerUiBridge* ui = nullptr; };

    void CancelActiveJob() noexcept;
    void ReleaseUpscaledTex(qv::rhi::IRhiDevice* rhi) noexcept;

    std::string                    upscaler_plugin_id_{};
    bool                           cmd_registered_ = false;
    bool                           compare_cmd_registered_ = false;
    bool                           compare_active_ = false;
    float                          split_ratio_ = 0.5f;
    qv::rhi::RhiTextureHandle      upscaled_tex_ = qv::rhi::kInvalidTexture;
    std::string                    sr_badge_utf8_{};
    BindPair                       bind_ctx_{};
    std::shared_ptr<SrSharedState> shared_;
};

} // namespace qv::app
