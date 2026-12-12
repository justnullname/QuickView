#include "viewer_titan_bridge.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::app {

bool IsTitanSystemMemorySafe(void* /*unused_ctx*/) noexcept {
    const auto mem = qv::pal::QueryHardwareMemory();
    return qv::core::IsSystemMemorySurvivalOk(mem.avail_ram_bytes);
}

ScopedSystemMemoryWatchdog::ScopedSystemMemoryWatchdog(bool* target_cancel_flag,
                                                       const bool* upstream_cancel_flag)
    : target_cancel_(target_cancel_flag), upstream_cancel_(upstream_cancel_flag) {
    if (!target_cancel_) return;
    worker_ = std::thread([this]() {
        std::unique_lock<std::mutex> lk(mtx_);
        while (!stop_) {
            if (upstream_cancel_ &&
                std::atomic_ref<bool>(*const_cast<bool*>(upstream_cancel_)).load(std::memory_order_acquire)) {
                std::atomic_ref<bool>(*target_cancel_).store(true, std::memory_order_release);
                break;
            }
            if (!IsTitanSystemMemorySafe(nullptr)) {
                mem_tripped_.store(true, std::memory_order_release);
                std::atomic_ref<bool>(*target_cancel_).store(true, std::memory_order_release);
                break;
            }
            cv_.wait_for(lk, std::chrono::milliseconds(25), [this]() { return stop_; });
        }
    });
}

ScopedSystemMemoryWatchdog::~ScopedSystemMemoryWatchdog() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = true;
    }
    cv_.notify_one();
    if (worker_.joinable()) worker_.join();
}

namespace {

std::string_view ExtOfPathLocal(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    return p.substr(dot);
}

bool MasterFitsCommitBudget(uint32_t w, uint32_t h) noexcept {
    const uint64_t full_bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ull;
    const auto mem = qv::pal::QueryHardwareMemory();
    return qv::core::CheckTitanMasterMemoryBudget(full_bytes, mem.avail_ram_bytes, mem.avail_pagefile_bytes);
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

void ViewerTitanBridge::ReapFinishedMasters(bool wait_all) noexcept {
    if (wait_all && master_cancel_) {
        std::atomic_ref<bool>(master_cancel_->flag).store(true, std::memory_order_release);
    }
    if (wait_all && master_thread_.joinable()) {
        master_thread_.join();
    }
    for (auto it = retiring_masters_.begin(); it != retiring_masters_.end(); ) {
        if (wait_all || !it->token || it->token->done.load(std::memory_order_acquire)) {
            if (it->token) std::atomic_ref<bool>(it->token->flag).store(true, std::memory_order_release);
            if (it->thread.joinable()) it->thread.join();
            it = retiring_masters_.erase(it);
        } else {
            ++it;
        }
    }
}

void ViewerTitanBridge::ReleaseMasterBuffer() noexcept {
    // True atomic cancellation: immediately signal active decoder loop without blocking UI thread!
    if (master_cancel_) {
        std::atomic_ref<bool>(master_cancel_->flag).store(true, std::memory_order_release);
    }
    if (master_thread_.joinable()) {
        if (master_cancel_ && master_cancel_->done.load(std::memory_order_acquire)) {
            master_thread_.join();
        } else {
            retiring_masters_.push_back(RetiringMaster{std::move(master_thread_), master_cancel_});
        }
    }
    master_cancel_.reset();
    ReapFinishedMasters(false);

    if (master_state_) {
        std::lock_guard<std::mutex> lk(master_state_->mtx);
        master_state_->frame.Release();
        master_state_->w = 0;
        master_state_->h = 0;
        master_state_->stride = 0;
        master_state_->building.store(false, std::memory_order_release);
        master_state_->ready.store(false, std::memory_order_release);
        master_state_->failed.store(false, std::memory_order_release);
        master_state_->start_ms.store(0u, std::memory_order_relaxed);
        master_state_->elapsed_ms.store(0u, std::memory_order_relaxed);
    }
    // Immediately release virtual memory pages via VirtualFree(MEM_RELEASE).
    qv::pal::TrimWin32HotVmemSlots(nullptr);
}

void ViewerTitanBridge::StartMasterBuildAsync(qv::pal::IPlatform& platform,
                                              qv::codecs::CodecRegistry& codecs,
                                              qv::pal::IWindow* notify_window,
                                              uint32_t notify_msg_offset) {
    if (!master_state_) return;
    if (master_state_->building.load(std::memory_order_acquire) ||
        master_state_->ready.load(std::memory_order_acquire) ||
        master_state_->failed.load(std::memory_order_acquire)) {
        return;
    }
    if (!MasterFitsCommitBudget(logical_w_, logical_h_)) {
        std::lock_guard<std::mutex> lk(master_state_->mtx);
        master_state_->failed.store(true, std::memory_order_release);
        return;
    }
    ReapFinishedMasters(false);
    if (master_thread_.joinable()) {
        if (master_cancel_ && master_cancel_->done.load(std::memory_order_acquire)) {
            master_thread_.join();
        } else {
            retiring_masters_.push_back(RetiringMaster{std::move(master_thread_), master_cancel_});
        }
    }

    auto cancel_tok = std::make_shared<MasterCancelToken>();
    master_cancel_ = cancel_tok;
    auto state = master_state_;
    const uint64_t t_start = qv::pal::SteadyClockMs();
    std::string path_copy = path_utf8_;
    const uint64_t gen_copy = generation_;
    const uint32_t expect_w = logical_w_;
    const uint32_t expect_h = logical_h_;
    {
        std::lock_guard<std::mutex> lk(state->mtx);
        state->generation = gen_copy;
        state->start_ms.store(t_start, std::memory_order_relaxed);
        state->elapsed_ms.store(0u, std::memory_order_relaxed);
        state->building.store(true, std::memory_order_release);
    }

    master_thread_ = std::thread([state, cancel_tok, &platform, &codecs, notify_window, notify_msg_offset,
                                  path_copy = std::move(path_copy), gen_copy, expect_w, expect_h, t_start]() {
        struct DoneGuard {
            std::shared_ptr<MasterCancelToken> tok;
            ~DoneGuard() { if (tok) tok->done.store(true, std::memory_order_release); }
        } done_guard{cancel_tok};

        auto is_cancelled = [&]() noexcept {
            return std::atomic_ref<bool>(cancel_tok->flag).load(std::memory_order_acquire) ||
                   !state->bridge_alive.load(std::memory_order_acquire);
        };
        auto finish_fail = [&]() {
            std::lock_guard<std::mutex> lk(state->mtx);
            if (!is_cancelled() && gen_copy == state->generation) {
                state->building.store(false, std::memory_order_release);
                state->failed.store(true, std::memory_order_release);
            }
        };

        if (is_cancelled()) return;
        const std::string_view ext_v = ExtOfPathLocal(path_copy);
        // Stream giant JXL via ReadFile instead of MMF to avoid pinning 1.75 GB views in working set.
        const bool use_mmap = !qv::core::EqualsIgnoreCaseAscii(ext_v, ".jxl");
        auto src = platform.OpenByteSource(path_copy, use_mmap);
        if (!src || is_cancelled()) { finish_fail(); return; }

        qv::codecs::DecodeRequest req{};
        req.target_max_edge = 0u;
        req.fast_first_frame_preview = false;
        req.allow_yuv_output = false;
        req.allow_giant_master = true;
        // Pass pointer directly to atomic-accessed cancel_tok->flag so decoders abort in milliseconds!
        req.cancel_flag = &cancel_tok->flag;
        req.memory_guard_fn = &IsTitanSystemMemorySafe;

        ScopedSystemMemoryWatchdog mem_watchdog(&cancel_tok->flag);
        auto dec = codecs.DecodeAuto(*src, ext_v, req);
        if (!dec.has_value() || !dec->IsValid() || is_cancelled() ||
            (dec->format != qv::core::PixelFormat::BGRA8 && dec->format != qv::core::PixelFormat::BGRX8)) {
            if (dec.has_value()) dec->Release();
            qv::pal::TrimWin32HotVmemSlots(nullptr);
            finish_fail();
            return;
        }

        const uint32_t mw = dec->width;
        const uint32_t mh = dec->height;
        const uint32_t mstride = dec->planes[0].stride;
        if (mw == 0u || mh == 0u || (expect_w > 0 && mw < expect_w / 2u) || (expect_h > 0 && mh < expect_h / 2u)) {
            dec->Release();
            qv::pal::TrimWin32HotVmemSlots(nullptr);
            finish_fail();
            return;
        }

        // Zero double-copy: take ownership of decoded PixelFrame directly (VirtualFree on ReleaseMasterBuffer).
        const uint64_t elapsed = std::max<uint64_t>(1u, qv::pal::SteadyClockMs() - t_start);
        {
            std::lock_guard<std::mutex> lk(state->mtx);
            if (is_cancelled() || gen_copy != state->generation) {
                dec->Release();
                qv::pal::TrimWin32HotVmemSlots(nullptr);
                return;
            }
            state->frame = std::move(*dec);
            state->w = mw;
            state->h = mh;
            state->stride = mstride;
            state->elapsed_ms.store(elapsed, std::memory_order_relaxed);
            state->ready.store(true, std::memory_order_release);
            state->building.store(false, std::memory_order_release);
        }

        if (notify_window && state->bridge_alive.load(std::memory_order_acquire)) {
            notify_window->PostWindowAppMsg(notify_msg_offset, 1u, 0);
        }
    });
}

bool ViewerTitanBridge::SliceBatchFromMaster(const std::vector<qv::core::TileKey>& keys, uint8_t /*lod*/) {
    if (!master_state_) return false;
    std::lock_guard<std::mutex> mlk(master_state_->mtx);
    if (!master_state_->frame.IsValid() || master_state_->w == 0u || master_state_->h == 0u) return false;
    const uint8_t* pixels = master_state_->frame.planes[0].ptr;
    if (!pixels) return false;

    std::vector<PendingSlicedTile> sliced;
    sliced.reserve(keys.size());
    for (const auto& k : keys) {
        auto tf = SliceTileFromMasterPixels(pixels, master_state_->w, master_state_->h, master_state_->stride, k);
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
                                                 float zoom_scale) const {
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

    const uint32_t vis_tot = visible_total_.load(std::memory_order_relaxed);
    const uint32_t vis_rdy = std::min(visible_ready_.load(std::memory_order_relaxed), vis_tot);
    const uint64_t now_ms = qv::pal::SteadyClockMs();

    char state_buf[64]{};
    if (IsMasterBuilding()) {
        const uint64_t t0 = master_state_->start_ms.load(std::memory_order_relaxed);
        const double sec = (t0 > 0u && now_ms >= t0) ? (static_cast<double>(now_ms - t0) / 1000.0) : 0.0;
        std::snprintf(state_buf, sizeof(state_buf), "Master %.1fs", sec);
    } else if (decoding_count_.load(std::memory_order_relaxed) > 0u) {
        const uint64_t t0 = decode_start_ms_.load(std::memory_order_relaxed);
        const double sec = (t0 > 0u && now_ms >= t0) ? (static_cast<double>(now_ms - t0) / 1000.0) : 0.0;
        std::snprintf(state_buf, sizeof(state_buf), "Decoding %.1fs", sec);
    } else if (IsMasterReady()) {
        const double sec = static_cast<double>(master_state_->elapsed_ms.load(std::memory_order_relaxed)) / 1000.0;
        if (vis_tot > 0u && vis_rdy >= vis_tot) std::snprintf(state_buf, sizeof(state_buf), "Ready (Master %.1fs)", sec);
        else std::snprintf(state_buf, sizeof(state_buf), "Master %.1fs", sec);
    } else if (vis_tot > 0u && vis_rdy >= vis_tot) {
        const uint64_t el = decode_elapsed_ms_.load(std::memory_order_relaxed);
        if (el > 0u) std::snprintf(state_buf, sizeof(state_buf), "Ready %.2fs", static_cast<double>(el) / 1000.0);
        else std::snprintf(state_buf, sizeof(state_buf), "Ready");
    } else if (has_resident_tiles_) {
        std::snprintf(state_buf, sizeof(state_buf), "Resident");
    } else {
        std::snprintf(state_buf, sizeof(state_buf), "Base");
    }

    std::snprintf(buf, sizeof(buf), "%.*s — %ux%u | %d%% | T%u LOD%u | %u/%u | %s",
                  static_cast<int>(std::min<size_t>(file_name_utf8.size(), 80u)), file_name_utf8.data(),
                  logical_w, logical_h, pct,
                  static_cast<unsigned>(tier_.load(std::memory_order_acquire)),
                  static_cast<unsigned>(active_lod_.load(std::memory_order_relaxed)),
                  vis_rdy, vis_tot,
                  state_buf);
    return std::string(buf);
}

} // namespace qv::app
