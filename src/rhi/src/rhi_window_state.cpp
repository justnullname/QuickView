#include "rhi_internal.h"
#include <algorithm>
#include <cstdint>

namespace qv::rhi::detail {

bool GpuReadyBroadcaster::RegisterOrShouldPostNow(HWND hwnd,
                                                  const std::atomic<bool>& gpu_ready) noexcept {
    if (!hwnd) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    if (gpu_ready.load(std::memory_order_acquire)) return true;
    if (std::find(pending_.begin(), pending_.end(), hwnd) == pending_.end()) {
        pending_.push_back(hwnd);
    }
    return false;
}

void GpuReadyBroadcaster::RemoveWindow(HWND hwnd) noexcept {
    if (!hwnd) return;
    std::lock_guard<std::mutex> lk(mtx_);
    pending_.erase(std::remove(pending_.begin(), pending_.end(), hwnd), pending_.end());
}

void GpuReadyBroadcaster::BroadcastReady(UINT msg_id) noexcept {
    std::vector<HWND> to_notify;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        to_notify.swap(pending_);
    }
    for (HWND h : to_notify) {
        if (h && ::IsWindow(h)) {
            ::PostMessageW(h, msg_id, 0, 0);
        }
    }
}

RhiWindowStateTable::WindowStateSlot* RhiWindowStateTable::GetOrCreateSlot(HWND hwnd) noexcept {
    if (!hwnd) return nullptr;
    for (auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    WindowStateSlot ns{};
    ns.hwnd = hwnd;
    slots_.push_back(ns);
    return &slots_.back();
}

RhiWindowStateTable::WindowStateSlot* RhiWindowStateTable::FindSlot(HWND hwnd) noexcept {
    if (!hwnd) return nullptr;
    for (auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    return nullptr;
}

const RhiWindowStateTable::WindowStateSlot* RhiWindowStateTable::FindSlot(HWND hwnd) const noexcept {
    if (!hwnd) return nullptr;
    for (const auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    return nullptr;
}

void RhiWindowStateTable::SetUiOverlayCallback(HWND hwnd, UiOverlayCallbackFn fn, void* ctx) noexcept {
    if (!hwnd) return;
    if (!fn) {
        if (auto* slot = FindSlot(hwnd)) {
            slot->ui_overlay_cb = nullptr;
            slot->ui_overlay_ctx = nullptr;
        }
        return;
    }
    if (auto* slot = GetOrCreateSlot(hwnd)) {
        slot->ui_overlay_cb = fn;
        slot->ui_overlay_ctx = ctx;
    }
}

void RhiWindowStateTable::GetUiOverlayCallback(HWND hwnd, UiOverlayCallbackFn& out_fn,
                                               void*& out_ctx) const noexcept {
    out_fn = nullptr;
    out_ctx = nullptr;
    if (const auto* slot = FindSlot(hwnd)) {
        out_fn = slot->ui_overlay_cb;
        out_ctx = slot->ui_overlay_ctx;
    }
}

void RhiWindowStateTable::OnBeginFrame(HWND hwnd, uint32_t clear_rgba8) noexcept {
    auto* slot = GetOrCreateSlot(hwnd);
    if (!slot) return;
    slot->frame_drew_canvas = false;
    if (clear_rgba8 != slot->last_clear_rgba8) {
        slot->last_clear_rgba8 = clear_rgba8;
        ++slot->canvas_content_epoch;
    }
}

void RhiWindowStateTable::OnDrawCanvas(HWND hwnd, uint64_t canvas_sig) noexcept {
    auto* slot = GetOrCreateSlot(hwnd);
    if (!slot) return;
    slot->frame_drew_canvas = true;
    if (canvas_sig != slot->last_canvas_sig) {
        slot->last_canvas_sig = canvas_sig;
        ++slot->canvas_content_epoch;
    }
}

uint64_t RhiWindowStateTable::FinalizeFrameAndGetEpoch(HWND hwnd) noexcept {
    auto* slot = GetOrCreateSlot(hwnd);
    if (!slot) return 1u;
    if (!slot->frame_drew_canvas && slot->prev_frame_drew_canvas) {
        ++slot->canvas_content_epoch;
        slot->last_canvas_sig = 0u;
    }
    slot->prev_frame_drew_canvas = slot->frame_drew_canvas;
    return slot->canvas_content_epoch;
}

void RhiWindowStateTable::BumpAllCanvasEpochs() noexcept {
    for (auto& s : slots_) {
        ++s.canvas_content_epoch;
    }
}

void RhiWindowStateTable::ResetCanvasTrackingForAll() noexcept {
    for (auto& s : slots_) {
        s.frame_drew_canvas = false;
        s.prev_frame_drew_canvas = false;
        s.last_canvas_sig = 0u;
        ++s.canvas_content_epoch;
    }
}

void RhiWindowStateTable::RemoveWindow(HWND hwnd) noexcept {
    if (!hwnd) return;
    auto it = std::remove_if(slots_.begin(), slots_.end(),
                             [hwnd](const WindowStateSlot& s) { return s.hwnd == hwnd; });
    slots_.erase(it, slots_.end());
}

uint64_t RhiWindowStateTable::ComputeCanvasSignature(RhiTextureHandle p,
                                                     RhiTextureHandle s,
                                                     RhiTextureHandle l,
                                                     const TileIndirectionView* tv,
                                                     const UberCanvasUniforms& u) noexcept {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](const void* ptr, size_t n) {
        const auto* b = static_cast<const uint8_t*>(ptr);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    };
    mix(&p, sizeof(p));
    mix(&s, sizeof(s));
    mix(&l, sizeof(l));
    mix(&u, sizeof(u));
    if (tv) mix(tv, sizeof(*tv));
    return h;
}

} // namespace qv::rhi::detail
