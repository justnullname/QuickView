#include "qv_core/config_store.h"
#include "qv_core/str_util.h"
#include <cstdio>

namespace qv::core {

namespace {

std::string DecodeIniToUtf8(std::span<const uint8_t> raw_bytes) {
    if (raw_bytes.empty()) {
        return {};
    }
    // UTF-16 LE BOM: FF FE
    if (raw_bytes.size() >= 2 && raw_bytes[0] == 0xFFu && raw_bytes[1] == 0xFEu) {
        return Utf16LeToUtf8(raw_bytes.data(), raw_bytes.size());
    }
    // UTF-8 BOM: EF BB BF
    size_t offset = 0;
    if (raw_bytes.size() >= 3 &&
        raw_bytes[0] == 0xEFu && raw_bytes[1] == 0xBBu && raw_bytes[2] == 0xBFu) {
        offset = 3;
    }
    return std::string(reinterpret_cast<const char*>(raw_bytes.data() + offset),
                       raw_bytes.size() - offset);
}

void ParseIniText(std::string_view text, bool allow_local_fields, AppConfig& out_cfg,
                  void (*apply_fn)(std::string_view, std::string_view, std::string_view, bool, AppConfig&)) {
    std::string_view current_section{};
    size_t pos = 0;
    while (pos < text.size()) {
        size_t line_end = text.find('\n', pos);
        if (line_end == std::string_view::npos) {
            line_end = text.size();
        }
        std::string_view line = TrimAscii(text.substr(pos, line_end - pos));
        pos = (line_end < text.size()) ? (line_end + 1) : text.size();

        if (line.empty() || line[0] == ';' || line[0] == '#') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']' && line.size() >= 2) {
            current_section = TrimAscii(line.substr(1, line.size() - 2));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = TrimAscii(line.substr(0, eq));
        const std::string_view val = TrimAscii(line.substr(eq + 1));
        if (!key.empty()) {
            apply_fn(current_section, key, val, allow_local_fields, out_cfg);
        }
    }
}

void AppendInt(std::string& out, std::string_view key, int32_t value) {
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%d\n", value);
    out.append(key);
    out.push_back('=');
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

void AppendUInt(std::string& out, std::string_view key, uint32_t value) {
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%u\n", value);
    out.append(key);
    out.push_back('=');
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

void AppendHex(std::string& out, std::string_view key, uint32_t value) {
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "0x%08X\n", value);
    out.append(key);
    out.push_back('=');
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

void AppendBool(std::string& out, std::string_view key, bool value) {
    out.append(key);
    out.append(value ? "=1\n" : "=0\n");
}

void AppendFloat(std::string& out, std::string_view key, float value) {
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%.4f\n", static_cast<double>(value));
    out.append(key);
    out.push_back('=');
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

} // namespace

void ConfigStore::ApplyKeyValue(std::string_view section, std::string_view key,
                                std::string_view value, bool allow_local_fields,
                                AppConfig& out_cfg) {
    if (EqualsIgnoreCaseAscii(section, "Window")) {
        if (!allow_local_fields) return;
        if (EqualsIgnoreCaseAscii(key, "X")) {
            if (auto v = ParseInt32(value)) out_cfg.window_geometry.x = *v;
        } else if (EqualsIgnoreCaseAscii(key, "Y")) {
            if (auto v = ParseInt32(value)) out_cfg.window_geometry.y = *v;
        } else if (EqualsIgnoreCaseAscii(key, "Width")) {
            if (auto v = ParseInt32(value); v && *v > 0) out_cfg.window_geometry.width = *v;
        } else if (EqualsIgnoreCaseAscii(key, "Height")) {
            if (auto v = ParseInt32(value); v && *v > 0) out_cfg.window_geometry.height = *v;
        } else if (EqualsIgnoreCaseAscii(key, "Maximized")) {
            if (auto v = ParseBool(value)) out_cfg.window_geometry.maximized = *v;
        }
        return;
    }

    if (EqualsIgnoreCaseAscii(section, "Local")) {
        if (!allow_local_fields) return;
        if (EqualsIgnoreCaseAscii(key, "LastOpenDir")) {
            out_cfg.last_open_dir_utf8.assign(value);
        } else if (EqualsIgnoreCaseAscii(key, "PortableMode")) {
            if (auto v = ParseBool(value)) out_cfg.portable_mode = *v;
        } else if (EqualsIgnoreCaseAscii(key, "MsixPackaged")) {
            if (auto v = ParseBool(value)) out_cfg.msix_packaged = *v;
        }
        return;
    }

    // General / View / Render portable preferences (section-agnostic fallback for flat INI).
    if (EqualsIgnoreCaseAscii(key, "SingleInstance")) {
        if (auto v = ParseBool(value)) out_cfg.single_instance = *v;
    } else if (EqualsIgnoreCaseAscii(key, "AlwaysOnTop")) {
        if (auto v = ParseBool(value)) out_cfg.always_on_top = *v;
    } else if (EqualsIgnoreCaseAscii(key, "GlassEnabled")) {
        if (auto v = ParseBool(value)) out_cfg.glass_enabled = *v;
    } else if (EqualsIgnoreCaseAscii(key, "CmsEnabled")) {
        if (auto v = ParseBool(value)) out_cfg.cms_enabled = *v;
    } else if (EqualsIgnoreCaseAscii(key, "HdrEnabled")) {
        if (auto v = ParseBool(value)) out_cfg.hdr_enabled = *v;
    } else if (EqualsIgnoreCaseAscii(key, "AutoFitWindow")) {
        if (auto v = ParseBool(value)) out_cfg.auto_fit_window = *v;
    } else if (EqualsIgnoreCaseAscii(key, "LockWindowSize")) {
        if (auto v = ParseBool(value)) out_cfg.auto_fit_window = !(*v);
    } else if (EqualsIgnoreCaseAscii(key, "WheelZoomMode")) {
        if (auto v = ParseBool(value)) out_cfg.wheel_zoom_mode = *v;
    } else if (EqualsIgnoreCaseAscii(key, "ShowToolbar")) {
        if (auto v = ParseBool(value)) out_cfg.show_toolbar = *v;
    } else if (EqualsIgnoreCaseAscii(key, "ShowFilmstrip")) {
        if (auto v = ParseBool(value)) out_cfg.show_filmstrip = *v;
    } else if (EqualsIgnoreCaseAscii(key, "ThemeMode")) {
        if (auto v = ParseUInt32(value)) out_cfg.theme_mode = *v;
    } else if (EqualsIgnoreCaseAscii(key, "BgMode")) {
        if (auto v = ParseUInt32(value)) out_cfg.bg_mode = *v;
    } else if (EqualsIgnoreCaseAscii(key, "BgColor")) {
        if (auto v = ParseUInt32(value)) out_cfg.bg_color_rgba8 = *v;
    } else if (EqualsIgnoreCaseAscii(key, "SortMode")) {
        if (auto v = ParseUInt32(value)) out_cfg.sort_mode = *v;
    } else if (EqualsIgnoreCaseAscii(key, "SortAscending")) {
        if (auto v = ParseBool(value)) out_cfg.sort_ascending = *v;
    } else if (EqualsIgnoreCaseAscii(key, "ZoomStep")) {
        if (auto v = ParseFloat(value); v && *v > 1.0f && *v <= 4.0f) out_cfg.zoom_step = *v;
    } else if (EqualsIgnoreCaseAscii(key, "GlassBlurRadius")) {
        if (auto v = ParseFloat(value); v && *v >= 0.0f && *v <= 64.0f) out_cfg.glass_blur_radius = *v;
    } else if (EqualsIgnoreCaseAscii(key, "Language")) {
        if (!value.empty()) out_cfg.language_bcp47.assign(value);
    }
}

bool ConfigStore::LoadFromIniBytes(std::span<const uint8_t> raw_bytes) {
    if (raw_bytes.empty()) {
        return false;
    }
    const std::string utf8 = DecodeIniToUtf8(raw_bytes);
    ParseIniText(utf8, /*allow_local_fields=*/true, config_, &ConfigStore::ApplyKeyValue);
    config_.geometry_dirty = false;
    return true;
}

std::string ConfigStore::SerializeToIniUtf8() const {
    std::string out;
    out.reserve(1024);

    out.append("[Window]\n");
    AppendInt(out, "X", config_.window_geometry.x);
    AppendInt(out, "Y", config_.window_geometry.y);
    AppendInt(out, "Width", config_.window_geometry.width);
    AppendInt(out, "Height", config_.window_geometry.height);
    AppendBool(out, "Maximized", config_.window_geometry.maximized);

    out.append("\n[Local]\n");
    out.append("LastOpenDir=");
    out.append(config_.last_open_dir_utf8);
    out.push_back('\n');
    AppendBool(out, "PortableMode", config_.portable_mode);
    AppendBool(out, "MsixPackaged", config_.msix_packaged);

    out.append("\n[General]\n");
    AppendBool(out, "SingleInstance", config_.single_instance);
    AppendBool(out, "AlwaysOnTop", config_.always_on_top);
    AppendBool(out, "GlassEnabled", config_.glass_enabled);
    AppendBool(out, "CmsEnabled", config_.cms_enabled);
    AppendBool(out, "HdrEnabled", config_.hdr_enabled);
    AppendBool(out, "AutoFitWindow", config_.auto_fit_window);
    AppendBool(out, "WheelZoomMode", config_.wheel_zoom_mode);
    AppendBool(out, "ShowToolbar", config_.show_toolbar);
    AppendBool(out, "ShowFilmstrip", config_.show_filmstrip);
    AppendUInt(out, "ThemeMode", config_.theme_mode);
    AppendUInt(out, "BgMode", config_.bg_mode);
    AppendHex(out, "BgColor", config_.bg_color_rgba8);
    AppendUInt(out, "SortMode", config_.sort_mode);
    AppendBool(out, "SortAscending", config_.sort_ascending);
    AppendFloat(out, "ZoomStep", config_.zoom_step);
    AppendFloat(out, "GlassBlurRadius", config_.glass_blur_radius);
    out.append("Language=");
    out.append(config_.language_bcp47);
    out.push_back('\n');

    return out;
}

std::string ConfigStore::SerializeMergedWithDiskIni(std::span<const uint8_t> disk_ini_bytes) const {
    if (config_.geometry_dirty || disk_ini_bytes.empty()) {
        return SerializeToIniUtf8();
    }
    ConfigStore merged = *this;
    ConfigStore disk_view;
    if (disk_view.LoadFromIniBytes(disk_ini_bytes)) {
        merged.config_.window_geometry = disk_view.config_.window_geometry;
    }
    return merged.SerializeToIniUtf8();
}

bool ConfigStore::ImportPortablePreferences(std::span<const uint8_t> imported_ini_bytes) {
    if (imported_ini_bytes.empty()) {
        return false;
    }
    const std::string utf8 = DecodeIniToUtf8(imported_ini_bytes);
    ParseIniText(utf8, /*allow_local_fields=*/false, config_, &ConfigStore::ApplyKeyValue);
    return true;
}

} // namespace qv::core
