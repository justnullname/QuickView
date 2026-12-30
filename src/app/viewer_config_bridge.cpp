#include "viewer_config_bridge.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <span>
#include <vector>

namespace qv::app {

namespace {

bool ReadEnvUtf8Local(const wchar_t* name, std::string& out) {
    wchar_t buf[256]{};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 256);
    if (n == 0 || n >= 256) return false;
    out = qv::pal::Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(buf), n));
    return !out.empty();
}

bool SameSystemTheme(const qv::core::SystemThemeSnapshot& a,
                     const qv::core::SystemThemeSnapshot& b) noexcept {
    if (a.system_is_dark != b.system_is_dark ||
        a.high_contrast != b.high_contrast ||
        a.color_prevalence != b.color_prevalence ||
        a.accent_argb8 != b.accent_argb8) {
        return false;
    }
    for (size_t i = 0; i < 7u; ++i) {
        if (a.accent_palette[i] != b.accent_palette[i]) return false;
    }
    return true;
}

} // namespace

ViewerConfigBridge::ViewerConfigBridge()
    : save_gate_(std::make_shared<SaveGate>()) {}

ViewerConfigBridge::~ViewerConfigBridge() {
    if (save_gate_) {
        std::lock_guard<std::mutex> lk(save_gate_->mtx);
        save_gate_->closed = true;
    }
}

void ViewerConfigBridge::LoadRuntimeEnvOverrides() noexcept {
    std::string val;
    if (ReadEnvUtf8Local(L"QV7_GLASS_OPACITY", val)) {
        char* endp = nullptr;
        const float parsed = std::strtof(val.c_str(), &endp);
        if (endp && endp != val.c_str()) {
            env_glass_opacity_ = std::clamp(parsed, 0.0f, 1.0f);
        }
    }
    if (ReadEnvUtf8Local(L"QV7_THEME", val)) {
        if (val == "light" || val == "Light" || val == "LIGHT") {
            env_theme_override_ = qv::core::ThemeMode::Light;
            has_env_theme_ = true;
        } else if (val == "dark" || val == "Dark" || val == "DARK") {
            env_theme_override_ = qv::core::ThemeMode::Dark;
            has_env_theme_ = true;
        }
    }
}

void ViewerConfigBridge::Initialize(qv::core::ConfigStore& store,
                                    qv::pal::IPlatform* platform,
                                    qv::core::JobScheduler* scheduler,
                                    std::string_view config_path_utf8,
                                    float initial_dpi_scale,
                                    bool has_env_theme,
                                    qv::core::ThemeMode env_theme_override,
                                    float env_glass_opacity,
                                    std::string_view system_locale_override,
                                    const qv::core::SystemThemeSnapshot* sys_theme_override) noexcept {
    store_ = &store;
    scheduler_ = scheduler;
    config_path_utf8_.assign(config_path_utf8);
    if (has_env_theme) {
        has_env_theme_ = true;
        env_theme_override_ = env_theme_override;
    }
    if (env_glass_opacity >= 0.0f) {
        env_glass_opacity_ = std::clamp(env_glass_opacity, 0.0f, 1.0f);
    }

    if (!system_locale_override.empty()) {
        system_locale_bcp47_.assign(system_locale_override);
    } else {
        const std::string_view detected = qv::pal::DetectSystemLocaleBcp47();
        system_locale_bcp47_.assign(detected.empty() ? std::string_view("en-us") : detected);
    }

    // Contract #2: Synchronize MSIX / Portable install-form flags in memory without dirtying Epoch.
    if (platform) {
        auto& cfg = store_->Config();
        cfg.msix_packaged = platform->IsPackagedMsix();
        cfg.portable_mode = platform->IsPortableMode();
        store_->EnforceInvariants();
    }

    last_sys_theme_ = sys_theme_override ? *sys_theme_override : qv::pal::QueryWin32SystemTheme();
    RebuildTokens(initial_dpi_scale, last_sys_theme_);

    last_ui_tokens_epoch_ = store_->DomainEpoch(qv::core::kDomUiTokens);
    last_persisted_epoch_ = store_->Epoch();
    save_pending_ = false;
    save_deadline_ms_ = 0u;
    initialized_ = true;
}

void ViewerConfigBridge::RebuildTokens(float dpi_scale,
                                       const qv::core::SystemThemeSnapshot& sys) noexcept {
    if (!store_) return;
    last_dpi_scale_ = std::clamp(dpi_scale, 0.75f, 4.0f);
    const qv::core::ThemeMode* override_ptr = has_env_theme_ ? &env_theme_override_ : nullptr;
    tokens_ = qv::ui::BuildUiTokens(
        store_->Config(), sys, last_dpi_scale_, system_locale_bcp47_,
        env_glass_opacity_, override_ptr, &palette_);
}

ConfigHotSyncResult ViewerConfigBridge::SyncHotUpdates(
    uint64_t now_ms,
    float dpi_scale,
    bool force_theme_refresh,
    const qv::core::SystemThemeSnapshot* sys_theme_override) noexcept {
    ConfigHotSyncResult res{};
    if (!initialized_ || !store_) return res;

    const float clamped_dpi = std::clamp(dpi_scale, 0.75f, 4.0f);
    const uint32_t ui_ep = store_->DomainEpoch(qv::core::kDomUiTokens);
    const bool dpi_changed = std::fabs(clamped_dpi - last_dpi_scale_) > 0.001f;

    bool sys_changed = false;
    if (force_theme_refresh || sys_theme_override != nullptr) {
        const qv::core::SystemThemeSnapshot cur_sys =
            sys_theme_override ? *sys_theme_override : qv::pal::QueryWin32SystemTheme();
        if (!SameSystemTheme(cur_sys, last_sys_theme_)) {
            last_sys_theme_ = cur_sys;
            sys_changed = true;
        }
    }

    if (ui_ep != last_ui_tokens_epoch_ || dpi_changed || sys_changed || force_theme_refresh) {
        const bool prev_dark = palette_.is_dark;
        const uint32_t prev_border = palette_.window_border;
        const bool prev_round = tokens_.rounded_corners;
        RebuildTokens(clamped_dpi, last_sys_theme_);
        last_ui_tokens_epoch_ = ui_ep;
        res.tokens_changed = true;
        res.theme_changed = force_theme_refresh || sys_changed ||
                            (palette_.is_dark != prev_dark) ||
                            (palette_.window_border != prev_border) ||
                            (tokens_.rounded_corners != prev_round);
    }

    const uint64_t all_ep = store_->Epoch();
    if (all_ep != last_persisted_epoch_) {
        if (store_->CanSaveToDisk() && !config_path_utf8_.empty()) {
            const bool newly_scheduled = !save_pending_;
            save_pending_ = true;
            save_deadline_ms_ = now_ms + kSaveDebounceMs;
            res.save_scheduled = newly_scheduled;
        } else {
            // Contract #3: bench_mode strictly forbids disk writes.
            save_pending_ = false;
            last_persisted_epoch_ = all_ep;
        }
    }
    return res;
}

bool ViewerConfigBridge::PerformAtomicSave(const qv::core::ConfigStore& snapshot,
                                           const std::string& config_path_utf8) noexcept {
    if (!snapshot.CanSaveToDisk() || config_path_utf8.empty()) return false;

    std::string json_utf8;
    if (!snapshot.Config().geometry_dirty) {
        // Contract #1: Read back existing disk local.window_geometry so non-geometry saves
        // never clobber another window's saved geometry.
        std::vector<uint8_t> disk_bytes;
        (void)qv::pal::ReadWholeFileBytes(config_path_utf8, disk_bytes);
        json_utf8 = snapshot.SerializeMergedWithDiskJson(disk_bytes);
    } else {
        json_utf8 = snapshot.SerializeToJsonUtf8();
    }

    if (json_utf8.empty()) return false;
    const auto bytes = std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(json_utf8.data()), json_utf8.size());
    return qv::pal::WriteFileAtomic(config_path_utf8, bytes);
}

bool ViewerConfigBridge::PollDebouncedSave(uint64_t now_ms, bool allow_async) noexcept {
    if (!initialized_ || !store_ || !save_pending_) return false;
    if (!store_->CanSaveToDisk() || config_path_utf8_.empty()) {
        save_pending_ = false;
        return false;
    }
    if (now_ms < save_deadline_ms_) return false;

    store_->EnforceInvariants();
    const qv::core::ConfigStore snapshot = *store_;
    store_->Config().geometry_dirty = false;
    last_persisted_epoch_ = store_->Epoch();
    save_pending_ = false;

    if (allow_async && scheduler_) {
        struct AsyncSaveJob {
            std::shared_ptr<SaveGate> gate;
            qv::core::ConfigStore     snapshot;
            std::string               path;
        };
        auto* job = new AsyncSaveJob{save_gate_, snapshot, config_path_utf8_};
        qv::core::JobDesc jd{};
        jd.lane = qv::core::JobLane::ThumbnailAndIo;
        jd.generation_id = 0u;
        jd.priority = 10;
        jd.requires_disk_io = true;
        jd.run_fn = [](void* ctx, const bool* cancel_flag) {
            auto* j = static_cast<AsyncSaveJob*>(ctx);
            if (!j || !j->gate) return;
            if (cancel_flag && *cancel_flag) return;
            std::lock_guard<std::mutex> lk(j->gate->mtx);
            if (j->gate->closed) return;
            (void)PerformAtomicSave(j->snapshot, j->path);
        };
        jd.cleanup_fn = [](void* ctx) {
            delete static_cast<AsyncSaveJob*>(ctx);
        };
        jd.ctx = job;
        if (scheduler_->Submit(jd)) {
            ++save_count_;
            return true;
        }
    }

    if (!save_gate_) return false;
    std::lock_guard<std::mutex> lk(save_gate_->mtx);
    if (save_gate_->closed) return false;
    if (PerformAtomicSave(snapshot, config_path_utf8_)) {
        ++save_count_;
        return true;
    }
    return false;
}

bool ViewerConfigBridge::FlushSaveNow() noexcept {
    if (!initialized_ || !store_ || !store_->CanSaveToDisk() || config_path_utf8_.empty()) {
        save_pending_ = false;
        return false;
    }
    store_->EnforceInvariants();
    const qv::core::ConfigStore snapshot = *store_;
    store_->Config().geometry_dirty = false;
    last_persisted_epoch_ = store_->Epoch();
    save_pending_ = false;

    std::lock_guard<std::mutex> lk(save_gate_->mtx);
    if (PerformAtomicSave(snapshot, config_path_utf8_)) {
        ++save_count_;
        return true;
    }
    return false;
}

bool ViewerConfigBridge::FlushOnShutdown(qv::pal::IWindow* window) noexcept {
    if (!initialized_ || !store_) return false;
    if (!store_->CanSaveToDisk() || config_path_utf8_.empty()) {
        save_pending_ = false;
        return false;
    }

    if (window && store_->Config().remember_window_geometry) {
        int32_t rc[4]{};
        window->GetNormalRestoreRectPx(rc);
        const int32_t w = rc[2] - rc[0];
        const int32_t h = rc[3] - rc[1];
        if (w >= 100 && h >= 100) {
            store_->Mutate(qv::core::kDomLocal, [&](qv::core::AppConfig& c) {
                c.window_geometry.x = rc[0];
                c.window_geometry.y = rc[1];
                c.window_geometry.width = w;
                c.window_geometry.height = h;
                c.window_geometry.maximized = window->IsMaximized();
                c.window_geometry.fullscreen = window->IsFullscreen();
                c.geometry_dirty = true;
            });
            save_pending_ = true;
        }
    }

    if (!save_pending_ && store_->Epoch() == last_persisted_epoch_ && !store_->Config().geometry_dirty) {
        return false;
    }

    if (save_gate_) {
        std::lock_guard<std::mutex> lk(save_gate_->mtx);
        store_->EnforceInvariants();
        const qv::core::ConfigStore snapshot = *store_;
        store_->Config().geometry_dirty = false;
        last_persisted_epoch_ = store_->Epoch();
        save_pending_ = false;
        save_gate_->closed = true;
        if (PerformAtomicSave(snapshot, config_path_utf8_)) {
            ++save_count_;
            return true;
        }
    }
    return false;
}

} // namespace qv::app
