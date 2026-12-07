#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qv::core {

struct WindowGeometry {
    int32_t x = 100;
    int32_t y = 100;
    int32_t width = 1280;
    int32_t height = 800;
    bool    maximized = false;
};

struct AppConfig {
    // Window geometry (machine/session-local, isolated on cross-form import)
    WindowGeometry window_geometry{};
    bool           geometry_dirty = false;

    // Runtime & install-form local fields (never overwritten on import)
    std::string    last_open_dir_utf8{};
    bool           portable_mode = false;
    bool           msix_packaged = false;

    // Portable user preferences
    bool           single_instance = true;
    bool           always_on_top = false;
    bool           glass_enabled = true;
    bool           cms_enabled = true;
    bool           hdr_enabled = true;
    bool           auto_fit_window = true;
    bool           wheel_zoom_mode = true;
    bool           show_toolbar = true;
    bool           show_filmstrip = false;
    uint32_t       theme_mode = 0;      // 0=System, 1=Dark, 2=Light
    uint32_t       bg_mode = 0;         // CanvasBgMode
    uint32_t       bg_color_rgba8 = 0xFF141414u;
    uint32_t       sort_mode = 0;
    bool           sort_ascending = true;
    float          zoom_step = 1.15f;
    float          glass_blur_radius = 18.0f;
    std::string    language_bcp47 = "auto";
};

class ConfigStore {
public:
    ConfigStore() = default;

    // Single-pass linear INI parser supporting UTF-8 (with/without BOM) and UTF-16 LE BOM.
    bool LoadFromIniBytes(std::span<const uint8_t> raw_bytes);

    // Serialize current config to UTF-8 INI text.
    std::string SerializeToIniUtf8() const;

    // Contract 06#1: When saving non-geometry settings, read back disk geometry first
    // so we never clobber another window/process's saved geometry unless geometry_dirty is true.
    std::string SerializeMergedWithDiskIni(std::span<const uint8_t> disk_ini_bytes) const;

    // Contract 06#2: Cross-form import isolation. Imports user preferences only;
    // machine/install-local fields (window geometry, last_open_dir, portable/msix) are untouched.
    bool ImportPortablePreferences(std::span<const uint8_t> imported_ini_bytes);

    // Contract 06#3: Benchmark mode strictly forbids writing config back to disk.
    void SetBenchMode(bool enabled) noexcept { bench_mode_ = enabled; }
    bool IsBenchMode() const noexcept { return bench_mode_; }
    bool CanSaveToDisk() const noexcept { return !bench_mode_; }

    AppConfig& Config() noexcept { return config_; }
    const AppConfig& Config() const noexcept { return config_; }

private:
    static void ApplyKeyValue(std::string_view section, std::string_view key,
                              std::string_view value, bool allow_local_fields,
                              AppConfig& out_cfg);

    AppConfig config_{};
    bool      bench_mode_ = false;
};

} // namespace qv::core
