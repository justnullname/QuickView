#include "viewer_titan_bridge.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::app {

namespace {

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kMasterPagefileHeadroomBytes = 512ull * kMiB;

std::string_view ExtOfPathLocal(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    return p.substr(dot);
}

bool MasterFitsCommitBudget(uint32_t w, uint32_t h) noexcept {
    const uint64_t full_bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ull;
    if (full_bytes == 0u) return false;
    const auto mem = qv::pal::QueryHardwareMemory();
    const bool ok_phys = (full_bytes < mem.avail_ram_bytes / 2ull);
    const bool ok_pf = (mem.avail_pagefile_bytes > full_bytes + kMasterPagefileHeadroomBytes);
    return ok_phys && ok_pf;
}

qv::core::PixelFrame SliceTileFromMasterPixels(const uint8_t* master, uint32_t mw, uint32_t mh,
                                               uint32_t mstride, qv::core::TileKey k) {
    auto tile = qv::core::AllocateBgra8Frame(qv::core::kTileSizePx, qv::core::kTileSizePx);
    if (!tile.IsValid()) return {};
    std::memset(tile.planes[0].ptr, 0, static_cast<size_t>(tile.planes[0].stride) * qv::core::kTileSizePx);

    const uint32_t step = 1u << k.level;
    const uint32_t src_x0 = k.x * qv::core::kTileSizePx * step;
    const uint32_t src_y0 = k.y * qv::core::kTileSizePx * step;
    if (src_x0 >= mw || src_y0 >= mh) return tile;

    const uint32_t dst_w = std::min(qv::core::kTileSizePx, (mw - src_x0 + step - 1u) / step);
    const uint32_t dst_h = std::min(qv::core::kTileSizePx, (mh - src_y0 + step - 1u) / step);

    for (uint32_t ty = 0; ty < dst_h; ++ty) {
        const uint32_t sy = std::min(mh - 1u, src_y0 + ty * step);
        const uint8_t* srow = master + static_cast<size_t>(sy) * mstride;
        uint8_t* drow = tile.planes[0].ptr + static_cast<size_t>(ty) * tile.planes[0].stride;
        if (step == 1u) {
            std::memcpy(drow, srow + static_cast<size_t>(src_x0) * 4u, static_cast<size_t>(dst_w) * 4u);
        } else {
            const uint32_t sy2 = std::min(mh - 1u, sy + (step >> 1u));
            const uint8_t* srow2 = master + static_cast<size_t>(sy2) * mstride;
            for (uint32_t tx = 0; tx < dst_w; ++tx) {
                const uint32_t sx0 = std::min(mw - 1u, src_x0 + tx * step);
                const uint32_t sx1 = std::min(mw - 1u, sx0 + (step >> 1u));
                const uint8_t* p00 = srow + static_cast<size_t>(sx0) * 4u;
                const uint8_t* p10 = srow + static_cast<size_t>(sx1) * 4u;
                const uint8_t* p01 = srow2 + static_cast<size_t>(sx0) * 4u;
                const uint8_t* p11 = srow2 + static_cast<size_t>(sx1) * 4u;
                for (int c = 0; c < 4; ++c) {
                    drow[tx * 4u + c] = static_cast<uint8_t>(
                        (static_cast<uint32_t>(p00[c]) + p10[c] + p01[c] + p11[c] + 2u) >> 2u);
                }
            }
        }
    }
    tile.color.nominal_bits = 8;
    tile.color.is_premultiplied = false;
    return tile;
}

} // namespace

void ViewerTitanBridge::ReleaseMasterBuffer() noexcept {
    if (master_cancel_) {
        master_cancel_->store(true, std::memory_order_release);
    }
    if (master_thread_.joinable()) {
        master_thread_.join();
    }
    master_cancel_.reset();

    std::lock_guard<std::mutex> lk(master_mtx_);
    if (master_pixels_) {
        qv::pal::FreeDedicatedVirtualBytes(master_pixels_);
        master_pixels_ = nullptr;
    }
    master_w_ = 0;
    master_h_ = 0;
    master_stride_ = 0;
    master_building_.store(false, std::memory_order_release);
    master_ready_.store(false, std::memory_order_release);
    master_failed_.store(false, std::memory_order_release);
}

void ViewerTitanBridge::StartMasterBuildAsync(qv::pal::IPlatform& platform,
                                              qv::codecs::CodecRegistry& codecs,
                                              qv::pal::IWindow* notify_window,
                                              uint32_t notify_msg_offset) {
    if (master_building_.load(std::memory_order_acquire) ||
        master_ready_.load(std::memory_order_acquire) ||
        master_failed_.load(std::memory_order_acquire)) {
        return;
    }
    if (!MasterFitsCommitBudget(logical_w_, logical_h_)) {
        master_failed_.store(true, std::memory_order_release);
        return;
    }
    if (master_thread_.joinable()) {
        master_thread_.join();
    }

    auto cancel_tok = std::make_shared<std::atomic<bool>>(false);
    master_cancel_ = cancel_tok;
    master_building_.store(true, std::memory_order_release);

    std::string path_copy = path_utf8_;
    const uint64_t gen_copy = generation_;
    const uint32_t expect_w = logical_w_;
    const uint32_t expect_h = logical_h_;

    master_thread_ = std::thread([this, &platform, &codecs, notify_window, notify_msg_offset,
                                  path_copy = std::move(path_copy), cancel_tok, gen_copy, expect_w, expect_h]() {
        bool cancel_plain = false;
        auto is_cancelled = [&]() noexcept {
            if (cancel_tok->load(std::memory_order_acquire)) {
                cancel_plain = true;
                return true;
            }
            return false;
        };
        auto finish_fail = [&]() {
            master_building_.store(false, std::memory_order_release);
            if (!is_cancelled()) master_failed_.store(true, std::memory_order_release);
        };

        if (is_cancelled()) { finish_fail(); return; }
        auto src = platform.OpenByteSource(path_copy, true);
        if (!src || is_cancelled()) { finish_fail(); return; }

        qv::codecs::DecodeRequest req{};
        req.target_max_edge = 0u;
        req.fast_first_frame_preview = false;
        req.allow_yuv_output = false;
        req.cancel_flag = &cancel_plain;

        auto dec = codecs.DecodeAuto(*src, ExtOfPathLocal(path_copy), req);
        if (!dec.has_value() || !dec->IsValid() || is_cancelled() ||
            (dec->format != qv::core::PixelFormat::BGRA8 && dec->format != qv::core::PixelFormat::BGRX8)) {
            finish_fail();
            return;
        }

        const uint32_t mw = dec->width;
        const uint32_t mh = dec->height;
        const uint32_t mstride = mw * 4u;
        const size_t total_bytes = static_cast<size_t>(mstride) * mh;
        if (mw == 0u || mh == 0u || (expect_w > 0 && mw < expect_w / 2u) || (expect_h > 0 && mh < expect_h / 2u)) {
            finish_fail();
            return;
        }

        auto* dedicated = static_cast<uint8_t*>(qv::pal::AllocDedicatedVirtualBytes(total_bytes));
        if (!dedicated || is_cancelled()) {
            qv::pal::FreeDedicatedVirtualBytes(dedicated);
            finish_fail();
            return;
        }

        for (uint32_t y = 0; y < mh; ++y) {
            if ((y & 255u) == 0u && is_cancelled()) {
                qv::pal::FreeDedicatedVirtualBytes(dedicated);
                finish_fail();
                return;
            }
            std::memcpy(dedicated + static_cast<size_t>(y) * mstride,
                        dec->planes[0].ptr + static_cast<size_t>(y) * dec->planes[0].stride,
                        mstride);
        }
        // Release decoder PixelFrame immediately so HotVmemPool / heap returns to baseline.
        dec->Release();

        {
            std::lock_guard<std::mutex> lk(master_mtx_);
            if (is_cancelled() || gen_copy != generation_) {
                qv::pal::FreeDedicatedVirtualBytes(dedicated);
                master_building_.store(false, std::memory_order_release);
                return;
            }
            master_pixels_ = dedicated;
            master_w_ = mw;
            master_h_ = mh;
            master_stride_ = mstride;
        }
        master_ready_.store(true, std::memory_order_release);
        master_building_.store(false, std::memory_order_release);

        if (notify_window) {
            notify_window->PostWindowAppMsg(notify_msg_offset, 1u, 0);
        }
    });
}

bool ViewerTitanBridge::SliceBatchFromMaster(const std::vector<qv::core::TileKey>& keys, uint8_t /*lod*/) {
    std::lock_guard<std::mutex> mlk(master_mtx_);
    if (!master_pixels_ || master_w_ == 0u || master_h_ == 0u) return false;

    std::vector<PendingSlicedTile> sliced;
    sliced.reserve(keys.size());
    for (const auto& k : keys) {
        auto tf = SliceTileFromMasterPixels(master_pixels_, master_w_, master_h_, master_stride_, k);
        if (tf.IsValid()) sliced.push_back(PendingSlicedTile{k, generation_, std::move(tf)});
    }
    if (sliced.empty()) return false;
    {
        std::lock_guard<std::mutex> plk(pending_mtx_);
        for (auto& t : sliced) pending_tiles_.push_back(std::move(t));
    }
    return true;
}

std::string ViewerTitanBridge::FormatWindowTitle(std::string_view file_name_utf8,
                                                 uint32_t logical_w,
                                                 uint32_t logical_h,
                                                 float zoom_scale,
                                                 bool debug_borders) const {
    char buf[256]{};
    const int pct = std::max(1, static_cast<int>(std::lround(zoom_scale * 100.0f)));
    if (logical_w == 0u || logical_h == 0u) {
        return std::string(file_name_utf8);
    }
    if (!active_) {
        std::snprintf(buf, sizeof(buf), "%.*s — %ux%u | %d%%",
                      static_cast<int>(std::min<size_t>(file_name_utf8.size(), 96u)), file_name_utf8.data(),
                      logical_w, logical_h, pct);
        return std::string(buf);
    }

    const char* state = "Base";
    if (master_building_.load(std::memory_order_acquire)) state = "Master Decoding...";
    else if (decoding_count_.load(std::memory_order_relaxed) > 0u) state = "Tiles Decoding...";
    else if (master_ready_.load(std::memory_order_acquire)) state = "Master Ready";
    else if (has_resident_tiles_) state = "Tiles Resident";

    std::snprintf(buf, sizeof(buf), "%.*s — %ux%u | %d%% | T%u LOD%u | %u tiles (%s)%s",
                  static_cast<int>(std::min<size_t>(file_name_utf8.size(), 80u)), file_name_utf8.data(),
                  logical_w, logical_h, pct,
                  static_cast<unsigned>(tier_),
                  static_cast<unsigned>(active_lod_.load(std::memory_order_relaxed)),
                  resident_count_.load(std::memory_order_relaxed),
                  state,
                  debug_borders ? " [TILE-DBG]" : "");
    return std::string(buf);
}

} // namespace qv::app
