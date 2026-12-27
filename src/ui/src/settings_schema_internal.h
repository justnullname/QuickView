#pragma once
#include "qv_ui/settings_schema.h"
#include <algorithm>
#include <cmath>
#include <span>

namespace qv::ui::settings_internal {

using qv::core::AppConfig;
using qv::core::kDomControls;
using qv::core::kDomGallery;
using qv::core::kDomGeneral;
using qv::core::kDomGlass;
using qv::core::kDomImage;
using qv::core::kDomInfoPanel;
using qv::core::kDomMinimap;
using qv::core::kDomTheme;
using qv::core::kDomView;

std::span<const SettingControlDesc> GetSettingsSchemaPartB() noexcept;

// Shared macro helpers for declarative bindings (zero std::function, zero heap).
#define QV_BOOL_BIND(field) \
    [](const AppConfig& c) noexcept { return c.field != DefaultSettingsConfig().field; }, \
    [](AppConfig& c) noexcept { c.field = DefaultSettingsConfig().field; }, \
    [](const AppConfig& c) noexcept { return c.field; }, \
    [](AppConfig& c, bool v) noexcept { c.field = v; }, \
    nullptr, nullptr, nullptr, nullptr

#define QV_INT_BIND(field) \
    [](const AppConfig& c) noexcept { return c.field != DefaultSettingsConfig().field; }, \
    [](AppConfig& c) noexcept { c.field = DefaultSettingsConfig().field; }, \
    nullptr, nullptr, \
    [](const AppConfig& c) noexcept { return static_cast<int32_t>(c.field); }, \
    [](AppConfig& c, int32_t v) noexcept { c.field = static_cast<decltype(c.field)>(v); }, \
    nullptr, nullptr

#define QV_INT_SLIDER_BIND(field) \
    [](const AppConfig& c) noexcept { return c.field != DefaultSettingsConfig().field; }, \
    [](AppConfig& c) noexcept { c.field = DefaultSettingsConfig().field; }, \
    nullptr, nullptr, nullptr, nullptr, \
    [](const AppConfig& c) noexcept { return static_cast<float>(c.field); }, \
    [](AppConfig& c, float v) noexcept { c.field = static_cast<decltype(c.field)>(std::lround(v)); }

#define QV_FLT_BIND(field) \
    [](const AppConfig& c) noexcept { return std::fabs(c.field - DefaultSettingsConfig().field) > 0.001f; }, \
    [](AppConfig& c) noexcept { c.field = DefaultSettingsConfig().field; }, \
    nullptr, nullptr, nullptr, nullptr, \
    [](const AppConfig& c) noexcept { return c.field; }, \
    [](AppConfig& c, float v) noexcept { c.field = v; }

#define QV_HDR(sec, lid, en) \
    SettingControlDesc{sec, kDomGeneral, SettingControlKind::Header, lid, "", en}

#define QV_TOG(sec, dom, lid, jkey, en, field, vis, tip) \
    SettingControlDesc{sec, dom, SettingControlKind::Toggle, lid, jkey, en, \
        nullptr, 0u, 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, \
        vis, QV_BOOL_BIND(field), tip}

#define QV_SEG(sec, dom, lid, jkey, en, opts, field, vis, tip) \
    SettingControlDesc{sec, dom, SettingControlKind::Segmented, lid, jkey, en, \
        opts, static_cast<uint8_t>(std::size(opts)), 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, \
        vis, QV_INT_BIND(field), tip}

#define QV_DROP(sec, dom, lid, jkey, en, opts, field, vis, tip) \
    SettingControlDesc{sec, dom, SettingControlKind::CycleDropdown, lid, jkey, en, \
        opts, static_cast<uint8_t>(std::size(opts)), 0.f, 1.f, 1.f, 0u, "", SettingsActionId::None, StringId::Count, false, false, \
        vis, QV_INT_BIND(field), tip}

#define QV_SLD(sec, dom, lid, jkey, en, mn, mx, st, dec, unit, field, vis, tip) \
    SettingControlDesc{sec, dom, SettingControlKind::Slider, lid, jkey, en, \
        nullptr, 0u, mn, mx, st, dec, unit, SettingsActionId::None, StringId::Count, false, false, \
        vis, QV_FLT_BIND(field), tip}

#define QV_ISLD(sec, dom, lid, jkey, en, mn, mx, st, unit, field, vis, tip) \
    SettingControlDesc{sec, dom, SettingControlKind::Slider, lid, jkey, en, \
        nullptr, 0u, mn, mx, st, 0u, unit, SettingsActionId::None, StringId::Count, false, true, \
        vis, QV_INT_SLIDER_BIND(field), tip}

#define QV_ACT(sec, dom, lid, jkey, en, act, act_lid, dng, vis) \
    SettingControlDesc{sec, dom, SettingControlKind::ActionButton, lid, jkey, en, \
        nullptr, 0u, 0.f, 1.f, 1.f, 0u, "", act, act_lid, dng, false, vis}

} // namespace qv::ui::settings_internal
