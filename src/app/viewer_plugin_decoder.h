#pragma once
#include "qv_codecs/decoder.h"
#include "qv_core/config_store.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/plugin_host.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace qv::app {

struct AppServices;

struct PluginDecodeMeta {
    std::string plugin_id{};
    std::string loader_name{};
    std::string format_details{};
    uint32_t    page_count = 1u;
    uint32_t    page_index = 0u;
    uint32_t    caps = 0u;
    uint8_t     role = 0u;
    bool        ok = false;
    bool        declined = false;
    bool        budget_exceeded = false;
};

// Lazily initializes services.plugin_host via plugins.cache (<0.05ms, 0 LoadLibrary) when needed.
void EnsurePluginHostHydratedForExtension(AppServices& services, std::string_view ext_utf8) noexcept;

// Validates and zero-copy adopts a QVX_DecoderFrame (BGRA8/RGBA16U/RGBA16F/NV12/P010 + ICC + GainMap)
// using PluginHostFreeBuffer. Performs worker-thread HDR peak scan when !is_thumbnail.
bool AdoptQvxDecoderFrame(QVX_DecoderFrame& qf,
                          qv::core::PixelFrame& out,
                          bool is_thumbnail) noexcept;

// Unified capability-driven plugin decode entry (supports disk 2-slot LRU lease & ArchiveVFS memory stream bypass).
bool TryDecodeWithPlugin(qv::core::IPluginHost* host,
                         const qv::core::ConfigStore* cfg_store,
                         std::string_view file_path_utf8,
                         const uint8_t* mem_buf,
                         size_t mem_len,
                         std::string_view ext_utf8,
                         const qv::codecs::DecodeRequest& req,
                         QVX_DecoderPriority prio,
                         qv::core::PixelFrame& out_frame,
                         PluginDecodeMeta& out_meta) noexcept;

// Normalized [left, top, right, bottom] region decode through the 2-slot LRU DecoderDocLease.
// Shared by ViewerTitanBridge Tier 1 (TILE_REGION) and ViewerBookMode (VECTOR_ROI).
bool TryDecodePluginRegion(qv::core::IPluginHost* host,
                           std::string_view plugin_id,
                           std::string_view file_path_utf8,
                           uint32_t page_index,
                           const float norm_rect[4],
                           uint32_t dst_width,
                           uint32_t dst_height,
                           const bool* cancel_flag,
                           qv::core::PixelFrame& out_frame) noexcept;

// Memory-stream region decode bypassing the 2-slot disk LRU cache (for archive-contained documents).
bool TryDecodePluginRegionFromMemory(qv::core::IPluginHost* host,
                                     std::string_view plugin_id,
                                     std::string_view virtual_name_utf8,
                                     const uint8_t* mem_buf,
                                     size_t mem_len,
                                     uint32_t page_index,
                                     const float norm_rect[4],
                                     uint32_t dst_width,
                                     uint32_t dst_height,
                                     const bool* cancel_flag,
                                     qv::core::PixelFrame& out_frame) noexcept;

// Returns true and writes plugin_id if an enabled plugin declares QVX_DECODER_CAP_TILE_REGION for path_utf8.
bool FindTileRegionPluginForPath(qv::core::IPluginHost* host,
                                 const qv::core::ConfigStore* cfg_store,
                                 std::string_view path_utf8,
                                 std::string& out_plugin_id) noexcept;

// Helper for unit tests / ArchiveVFS to look up file size and mtime without leaking OS headers.
bool QueryFileStampForLease(std::string_view path_utf8,
                            uint64_t& out_size,
                            uint64_t& out_mtime_100ns) noexcept;

} // namespace qv::app
