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

struct SrPluginSchedulingParams {
    bool    auto_trigger = false;
    int32_t auto_max_width = 1080;
    int32_t auto_max_height = 1080;
    int32_t debounce_ms = 150;
    bool    open_in_compare = true;
};

struct SrCacheMatchQuery {
    bool             has_cached_tex = false;
    std::string_view cached_path{};
    std::string_view cached_plugin_id{};
    std::string_view cached_preset_id{};
    float            cached_scale_factor = 0.0f;
    std::string_view cur_path{};
    std::string_view cur_plugin_id{};
    std::string_view cur_preset_id{};
    float            required_scale = 1.0f;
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
    std::string               path_utf8{};
    std::string               plugin_id{};
    std::string               preset_id{};
    qv::rhi::RhiTextureHandle out_tex = qv::rhi::kInvalidTexture;
};

// Pure testable guard & policy helpers (Audit 04#1.2, 04#10).
bool IsSrInputAllowed(const SrSafetyCheckInput& in) noexcept;
SrPluginSchedulingParams ReadSrPluginSchedulingParams(const qv::core::AppConfig& cfg,
                                                      std::string_view plugin_id) noexcept;
float ComputeSrViewportStretchRatio(float view_scale, bool is_auto) noexcept;
bool CanFastSwitchCachedSr(const SrCacheMatchQuery& q) noexcept;

using SrBackendInvokeFn = int32_t (*)(void* ctx, const bool* cancel_flag, uint32_t& out_w, uint32_t& out_h,
                                      qv::rhi::RhiTextureHandle& out_tex);
SrRunOutcome ExecuteSrPolicy(SrBackendInvokeFn invoke_fn, void* ctx, const bool* cancel_flag) noexcept;

// Manages generic QVX_IFACE_IMAGE_PROCESSOR execution driven purely by plugin contributes
// and reverse host action "image_processor.run", with dynamic stretch routing and 0ms cache switch.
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

    // Discovers enabled upscaler plugin for auto-trigger & registers universal core.compare.exit.
    void RefreshRegistration(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void OnPluginConfigChanged(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    bool HasUpscalerPlugin() const noexcept { return !upscaler_plugin_id_.empty(); }
    bool IsCompareActive() const noexcept { return compare_active_; }
    const std::string& BadgeUtf8() const noexcept { return sr_badge_utf8_; }

    bool TriggerUpscale(ViewerSession& session, ViewerUiBridge& ui_bridge, bool is_auto = false) noexcept;
    bool TriggerUpscaleForPlugin(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                 std::string_view plugin_id, bool is_auto = false,
                                 std::string_view params_json_utf8 = {}) noexcept;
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
    float EstimateRequiredScale(ViewerSession& session, std::string_view plugin_id,
                                std::string_view preset_id) const noexcept;

    std::string                    upscaler_plugin_id_{};
    bool                           compare_cmd_registered_ = false;
    bool                           compare_active_ = false;
    bool                           sr_displayed_on_canvas_ = false;
    float                          split_ratio_ = 0.5f;
    qv::rhi::RhiTextureHandle      upscaled_tex_ = qv::rhi::kInvalidTexture;
    std::string                    cached_path_utf8_{};
    std::string                    cached_plugin_id_{};
    std::string                    cached_preset_id_{};
    float                          cached_scale_factor_ = 0.0f;
    std::string                    sr_badge_utf8_{};
    BindPair                       bind_ctx_{};
    std::shared_ptr<SrSharedState> shared_;
};

} // namespace qv::app
