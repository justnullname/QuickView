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
    return qv::core::IsSystemMemorySurvivalOkForHost(
        mem.total_ram_bytes, mem.avail_ram_bytes, mem.avail_pagefile_bytes);
}

ScopedSystemMemoryWatchdog::ScopedSystemMemoryWatchdog(bool* target_cancel_flag,
                                                       const bool* upstream_cancel_flag,
                                                       bool (*mem_safe_fn)(void*),
                                                       void* mem_safe_ctx)
    : target_cancel_(target_cancel_flag),
      upstream_cancel_(upstream_cancel_flag),
      mem_safe_fn_(mem_safe_fn ? mem_safe_fn : &IsTitanSystemMemorySafe),
      mem_safe_ctx_(mem_safe_ctx) {
    if (!target_cancel_) return;
    worker_ = std::thread([this]() {
        std::unique_lock<std::mutex> lk(mtx_);
        while (!stop_) {
            if (upstream_cancel_ &&
                std::atomic_ref<bool>(*const_cast<bool*>(upstream_cancel_)).load(std::memory_order_acquire)) {
                std::atomic_ref<bool>(*target_cancel_).store(true, std::memory_order_release);
                break;
            }
            if (!mem_safe_fn_(mem_safe_ctx_)) {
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
    const uint64_t temp_free = qv::pal::QueryTempDirFreeBytes();
    return qv::core::CheckTitanMasterAdaptiveBudget(
        full_bytes, mem.total_ram_bytes, mem.avail_ram_bytes, mem.avail_pagefile_bytes, temp_free);
}

void FlushMmfRangeThunk(void* /*ctx*/, void* addr, size_t bytes) noexcept {
    qv::pal::FlushAndTrimMmfRange(addr, bytes);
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

bool ViewerTitanBridge::IsMasterBuilding() const noexcept {
    return master_state_ && master_state_->building.load(std::memory_order_acquire);
}

bool ViewerTitanBridge::IsMasterReady() const noexcept {
    return master_state_ && master_state_->ready.load(std::memory_order_acquire);
}

bool ViewerTitanBridge::IsMasterFailed() const noexcept {
    return master_state_ && master_state_->failed.load(std::memory_order_acquire);
}

bool ViewerTitanBridge::IsMasterRamGuardTripped() const noexcept {
    return master_state_ && master_state_->ram_guard_tripped.load(std::memory_order_acquire);
}

uint64_t ViewerTitanBridge::MasterElapsedMs() const noexcept {
    if (!master_state_) return 0u;
    if (master_state_->building.load(std::memory_order_acquire)) {
        const uint64_t t0 = master_state_->start_ms.load(std::memory_order_relaxed);
        const uint64_t now = qv::pal::SteadyClockMs();
        return (t0 > 0u && now >= t0) ? (now - t0) : 0u;
    }
    return master_state_->elapsed_ms.load(std::memory_order_relaxed);
}

float ViewerTitanBridge::MasterProgress01() const noexcept {
    if (!master_state_ || !master_state_->building.load(std::memory_order_acquire)) return -1.0f;
    return master_state_->progress_01.load(std::memory_order_relaxed);
}

bool ViewerTitanBridge::ConsumeUiStateDirty() noexcept {
    return master_state_ && master_state_->ui_state_dirty.exchange(false, std::memory_order_acq_rel);
}

void ViewerTitanBridge::ResetMasterFailureIfIdle() noexcept {
    if (!master_state_ || master_state_->building.load(std::memory_order_acquire) ||
        master_state_->ready.load(std::memory_order_acquire)) {
        return;
    }
    if (master_state_->failed.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(master_state_->mtx);
        master_state_->failed.store(false, std::memory_order_release);
        master_state_->ram_guard_tripped.store(false, std::memory_order_release);
    }
}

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
        master_state_->ram_guard_tripped.store(false, std::memory_order_release);
        master_state_->ui_state_dirty.store(true, std::memory_order_release);
        master_state_->start_ms.store(0u, std::memory_order_relaxed);
        master_state_->elapsed_ms.store(0u, std::memory_order_relaxed);
        master_state_->progress_01.store(-1.0f, std::memory_order_relaxed);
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
        {
            std::lock_guard<std::mutex> lk(master_state_->mtx);
            master_state_->failed.store(true, std::memory_order_release);
            master_state_->ram_guard_tripped.store(true, std::memory_order_release);
            master_state_->ui_state_dirty.store(true, std::memory_order_release);
        }
        if (notify_window && master_state_->bridge_alive.load(std::memory_order_acquire)) {
            notify_window->PostWindowAppMsg(notify_msg_offset, 0u, 0);
        }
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
    const auto hw_mem = qv::pal::QueryHardwareMemory();
    const uint64_t full_bytes = static_cast<uint64_t>(expect_w) * static_cast<uint64_t>(expect_h) * 4ull;
    const auto mem_profile = qv::core::SelectTitanMemoryProfile(
        full_bytes, hw_mem.total_ram_bytes, hw_mem.avail_ram_bytes);
    const uint8_t jxl_threads = qv::core::SelectTitanJxlThreads(
        mem_profile, hw_mem.avail_ram_bytes, std::thread::hardware_concurrency());
    const bool stripe_flush = (mem_profile != qv::core::TitanMemoryProfile::HighRam);
    auto* mem_guard_fn = master_mem_guard_fn_ ? master_mem_guard_fn_ : &IsTitanSystemMemorySafe;
    void* mem_guard_ctx = master_mem_guard_ctx_;
    {
        std::lock_guard<std::mutex> lk(state->mtx);
        state->generation = gen_copy;
        state->ram_guard_tripped.store(false, std::memory_order_release);
        state->start_ms.store(t_start, std::memory_order_relaxed);
        state->elapsed_ms.store(0u, std::memory_order_relaxed);
        state->progress_01.store(-1.0f, std::memory_order_relaxed);
        state->building.store(true, std::memory_order_release);
        state->ui_state_dirty.store(true, std::memory_order_release);
    }

    master_thread_ = std::thread([state, cancel_tok, &platform, &codecs, notify_window, notify_msg_offset,
                                  mem_guard_fn, mem_guard_ctx, jxl_threads, stripe_flush,
                                  path_copy = std::move(path_copy), gen_copy, expect_w, expect_h, t_start]() {
        struct DoneGuard {
            std::shared_ptr<MasterCancelToken> tok;
            ~DoneGuard() { if (tok) tok->done.store(true, std::memory_order_release); }
        } done_guard{cancel_tok};

        auto user_cancelled = [&]() noexcept {
            return std::atomic_ref<bool>(cancel_tok->flag).load(std::memory_order_acquire) ||
                   !state->bridge_alive.load(std::memory_order_acquire);
        };
        auto finish_fail = [&](bool tripped_ram) {
            bool notify_title = false;
            {
                std::lock_guard<std::mutex> lk(state->mtx);
                if (gen_copy == state->generation) {
                    state->building.store(false, std::memory_order_release);
                    if (!user_cancelled()) {
                        state->failed.store(true, std::memory_order_release);
                        if (tripped_ram) state->ram_guard_tripped.store(true, std::memory_order_release);
                        state->ui_state_dirty.store(true, std::memory_order_release);
                        notify_title = true;
                    }
                }
            }
            if (notify_title && notify_window && state->bridge_alive.load(std::memory_order_acquire)) {
                notify_window->PostWindowAppMsg(notify_msg_offset, 0u, 0);
            }
        };

        if (user_cancelled()) { finish_fail(false); return; }
        const std::string_view ext_v = ExtOfPathLocal(path_copy);
        // Stream giant JXL via ReadFile instead of MMF to avoid pinning 1.75 GB views in working set.
        const bool use_mmap = !qv::core::EqualsIgnoreCaseAscii(ext_v, ".jxl");
        auto src = platform.OpenByteSource(path_copy, use_mmap);
        if (!src || user_cancelled()) { finish_fail(false); return; }

        bool decode_cancel = false;
        qv::codecs::DecodeRequest req{};
        req.target_max_edge = 0u;
        req.fast_first_frame_preview = false;
        req.allow_yuv_output = false;
        req.allow_giant_master = true;
        req.max_decode_threads = jxl_threads;
        // Watchdog trips decode_cancel independently from user cancel_tok->flag so memory trips never deadlock.
        req.cancel_flag = &decode_cancel;
        req.memory_guard_fn = mem_guard_fn;
        req.memory_guard_ctx = mem_guard_ctx;
        struct MasterProgCtx {
            MasterSharedState* state;
            MasterCancelToken* tok;
        } prog_ctx{state.get(), cancel_tok.get()};
        req.flush_range_fn = stripe_flush ? &FlushMmfRangeThunk : nullptr;
        req.progress_ctx = &prog_ctx;
        req.progress_fn = [](void* c, float r) noexcept {
            auto* pc = static_cast<MasterProgCtx*>(c);
            if (!std::atomic_ref<bool>(pc->tok->flag).load(std::memory_order_acquire) &&
                pc->state->bridge_alive.load(std::memory_order_acquire)) {
                pc->state->progress_01.store(std::clamp(r, 0.0f, 1.0f), std::memory_order_relaxed);
            }
        };

        ScopedSystemMemoryWatchdog mem_watchdog(&decode_cancel, &cancel_tok->flag, mem_guard_fn, mem_guard_ctx);
        auto dec = codecs.DecodeAuto(*src, ext_v, req);
        const bool tripped_ram =
            mem_watchdog.TrippedByMemory() ||
            (!dec.has_value() && dec.error() == qv::codecs::DecodeError::BudgetExceeded);
        const bool cancelled_now =
            user_cancelled() || std::atomic_ref<bool>(decode_cancel).load(std::memory_order_acquire);
        if (!dec.has_value() || !dec->IsValid() || cancelled_now ||
            (dec->format != qv::core::PixelFormat::BGRA8 && dec->format != qv::core::PixelFormat::BGRX8)) {
            if (dec.has_value()) dec->Release();
            qv::pal::TrimWin32HotVmemSlots(nullptr);
            finish_fail(tripped_ram);
            return;
        }

        const uint32_t mw = dec->width;
        const uint32_t mh = dec->height;
        const uint32_t mstride = dec->planes[0].stride;
        if (mw == 0u || mh == 0u || (expect_w > 0 && mw < expect_w / 2u) || (expect_h > 0 && mh < expect_h / 2u)) {
            dec->Release();
            qv::pal::TrimWin32HotVmemSlots(nullptr);
            finish_fail(false);
            return;
        }

        // Zero double-copy: take ownership of decoded PixelFrame directly (Unmap/VirtualFree on ReleaseMasterBuffer).
        const uint64_t elapsed = std::max<uint64_t>(1u, qv::pal::SteadyClockMs() - t_start);
        {
            std::lock_guard<std::mutex> lk(state->mtx);
            const bool post_cancel =
                user_cancelled() || std::atomic_ref<bool>(decode_cancel).load(std::memory_order_acquire);
            if (post_cancel || gen_copy != state->generation) {
                dec->Release();
                qv::pal::TrimWin32HotVmemSlots(nullptr);
                if (gen_copy == state->generation) {
                    state->building.store(false, std::memory_order_release);
                    if (!user_cancelled() && mem_watchdog.TrippedByMemory()) {
                        state->failed.store(true, std::memory_order_release);
                        state->ram_guard_tripped.store(true, std::memory_order_release);
                        state->ui_state_dirty.store(true, std::memory_order_release);
                    }
                }
                if (!user_cancelled() && notify_window && state->bridge_alive.load(std::memory_order_acquire)) {
                    notify_window->PostWindowAppMsg(notify_msg_offset, 0u, 0);
                }
                return;
            }
            state->frame = std::move(*dec);
            state->w = mw;
            state->h = mh;
            state->stride = mstride;
            state->elapsed_ms.store(elapsed, std::memory_order_relaxed);
            state->ready.store(true, std::memory_order_release);
            state->building.store(false, std::memory_order_release);
            state->ui_state_dirty.store(true, std::memory_order_release);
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

} // namespace qv::app
