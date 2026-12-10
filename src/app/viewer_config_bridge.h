#pragma once
#include "qv_core/config_store.h"
#include "qv_core/memory_governor.h"
#include "qv_core/theme_system.h"
#include "qv_pal/platform.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace qv::app {

struct ConfigHotSyncResult {
    bool tokens_changed = false;
    bool theme_changed = false;
    bool save_scheduled = false;
};

// Application-level configuration persistence & hot-reload coordinator:
// - Resolves system locale (Language::Auto), ThemeMode (with QV7_THEME test override),
//   and builds config-driven UiTokens on startup and on any kDomUiTokens epoch change.
// - Debounces disk writes by 500ms (merging rapid mutations into a single WriteFileAtomic).
// - Flushes synchronously on window close / shutdown while strictly enforcing:
//   Contract #1 (disk geometry read-back merge when geometry_dirty == false),
//   Contract #2 (MSIX / Portable install-form isolation),
//   Contract #3 (bench_mode == true -> zero disk writes).
class ViewerConfigBridge {
public:
    static constexpr uint64_t kSaveDebounceMs = 500u;

    ViewerConfigBridge();
    ~ViewerConfigBridge();

    ViewerConfigBridge(const ViewerConfigBridge&) = delete;
    ViewerConfigBridge& operator=(const ViewerConfigBridge&) = delete;

    // Parses runtime test environment overrides (QV7_THEME=light|dark, QV7_GLASS_OPACITY=0..1).
    void LoadRuntimeEnvOverrides() noexcept;

    void Initialize(qv::core::ConfigStore& store,
                    qv::pal::IPlatform* platform,
                    qv::core::JobScheduler* scheduler,
                    std::string_view config_path_utf8,
                    float initial_dpi_scale,
                    bool has_env_theme = false,
                    qv::core::ThemeMode env_theme_override = qv::core::ThemeMode::System,
                    float env_glass_opacity = 1.0f,
                    std::string_view system_locale_override = {},
                    const qv::core::SystemThemeSnapshot* sys_theme_override = nullptr) noexcept;

    // Polls ConfigStore::DomainEpoch(kDomUiTokens) and global Epoch() for zero-callback hot reload.
    ConfigHotSyncResult SyncHotUpdates(uint64_t now_ms,
                                       float dpi_scale,
                                       bool force_theme_refresh = false,
                                       const qv::core::SystemThemeSnapshot* sys_theme_override = nullptr) noexcept;

    // Triggers debounced atomic save once now_ms >= save_deadline_ms_.
    // Returns true if a save was dispatched or completed.
    bool PollDebouncedSave(uint64_t now_ms, bool allow_async = true) noexcept;

    // Captures final window geometry (when remember_window_geometry is enabled) and flushes synchronously.
    bool FlushOnShutdown(qv::pal::IWindow* window) noexcept;

    // Forces an immediate synchronous atomic save if dirty (no-op in bench_mode).
    bool FlushSaveNow() noexcept;

    bool HasPendingSave() const noexcept { return save_pending_; }
    uint64_t SaveDeadlineMs() const noexcept { return save_deadline_ms_; }
    uint32_t SaveCountForTesting() const noexcept { return save_count_; }

    const qv::core::ThemePalette& Palette() const noexcept { return palette_; }
    const qv::ui::UiTokens& Tokens() const noexcept { return tokens_; }
    std::string_view SystemLocaleBcp47() const noexcept { return system_locale_bcp47_; }

private:
    struct SaveGate {
        std::mutex mtx;
        bool       closed = false;
    };

    void RebuildTokens(float dpi_scale, const qv::core::SystemThemeSnapshot& sys) noexcept;
    static bool PerformAtomicSave(const qv::core::ConfigStore& snapshot,
                                  const std::string& config_path_utf8) noexcept;

    qv::core::ConfigStore*          store_ = nullptr;
    qv::core::JobScheduler*         scheduler_ = nullptr;
    std::string                     config_path_utf8_;
    std::string                     system_locale_bcp47_ = "en-us";
    qv::core::SystemThemeSnapshot   last_sys_theme_{};
    qv::core::ThemePalette          palette_{};
    qv::ui::UiTokens                tokens_{};

    float                           last_dpi_scale_ = 1.0f;
    float                           env_glass_opacity_ = 1.0f;
    qv::core::ThemeMode             env_theme_override_ = qv::core::ThemeMode::System;
    bool                            has_env_theme_ = false;
    bool                            initialized_ = false;

    uint32_t                        last_ui_tokens_epoch_ = 0u;
    uint64_t                        last_persisted_epoch_ = 0u;
    bool                            save_pending_ = false;
    uint64_t                        save_deadline_ms_ = 0u;
    uint32_t                        save_count_ = 0u;
    std::shared_ptr<SaveGate>       save_gate_;
};

} // namespace qv::app
