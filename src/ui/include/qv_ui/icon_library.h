#pragma once
#include "qv_rhi/sdf_ui.h"
#include <span>
#include <string_view>

namespace qv::ui {

// Returns the static table of built-in 24x24 vector SVG icons.
std::span<const qv::rhi::IconPathDesc> GetBuiltInIcons() noexcept;

// Registers all built-in 24x24 vector icons into the given RHI batcher / atlas.
uint32_t RegisterBuiltInIcons(qv::rhi::ISdfUiBatcher& batcher);

// Dynamic runtime icon registration (used by M4 plugin manifest.json contributes).
bool RegisterDynamicIcon(qv::rhi::ISdfUiBatcher& batcher,
                         std::string_view icon_id,
                         std::string_view svg_path_d,
                         float viewbox_size = 24.0f);

} // namespace qv::ui
