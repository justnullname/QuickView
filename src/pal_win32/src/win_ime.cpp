#include "qv_pal/platform.h"
#include "pal_internal.h"
#include "win_window_input.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

#ifndef CFS_POINT
#define CFS_POINT 0x0002
#endif
#ifndef CFS_EXCLUDE
#define CFS_EXCLUDE 0x0080
#endif
#ifndef GCS_COMPSTR
#define GCS_COMPSTR 0x0008
#define GCS_CURSORPOS 0x0080
#endif

namespace qv::pal::detail {

namespace {

struct ImmCompForm { DWORD dwStyle; POINT ptCurrentPos; RECT rcArea; };
struct ImmCandForm { DWORD dwIndex; DWORD dwStyle; POINT ptCurrentPos; RECT rcArea; };

using PFN_ImmAssociateContext   = HANDLE(WINAPI*)(HWND, HANDLE);
using PFN_ImmCreateContext      = HANDLE(WINAPI*)();
using PFN_ImmDestroyContext     = BOOL(WINAPI*)(HANDLE);
using PFN_ImmGetContext         = HANDLE(WINAPI*)(HWND);
using PFN_ImmReleaseContext     = BOOL(WINAPI*)(HWND, HANDLE);
using PFN_ImmSetCompositionWnd  = BOOL(WINAPI*)(HANDLE, const ImmCompForm*);
using PFN_ImmSetCandidateWnd    = BOOL(WINAPI*)(HANDLE, const ImmCandForm*);
using PFN_ImmGetCompositionStrW = LONG(WINAPI*)(HANDLE, DWORD, LPVOID, DWORD);

struct ImmApiTable {
    PFN_ImmAssociateContext   Associate = nullptr;
    PFN_ImmCreateContext      Create = nullptr;
    PFN_ImmDestroyContext     Destroy = nullptr;
    PFN_ImmGetContext         Get = nullptr;
    PFN_ImmReleaseContext     Release = nullptr;
    PFN_ImmSetCompositionWnd  SetCompWnd = nullptr;
    PFN_ImmSetCandidateWnd    SetCandWnd = nullptr;
    PFN_ImmGetCompositionStrW GetCompStrW = nullptr;
};

template <typename Fn>
Fn LoadImmProc(HMODULE mod, const char* name) noexcept {
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(mod, name)));
}

// Strictly dynamic load of imm32.dll to preserve the 3-DLL PE static IAT invariant.
const ImmApiTable& GetImmApi() noexcept {
    static ImmApiTable s_api{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE mod = LoadSysDll(L"imm32.dll");
        if (!mod) return;
        s_api.Associate   = LoadImmProc<PFN_ImmAssociateContext>(mod, "ImmAssociateContext");
        s_api.Create      = LoadImmProc<PFN_ImmCreateContext>(mod, "ImmCreateContext");
        s_api.Destroy     = LoadImmProc<PFN_ImmDestroyContext>(mod, "ImmDestroyContext");
        s_api.Get         = LoadImmProc<PFN_ImmGetContext>(mod, "ImmGetContext");
        s_api.Release     = LoadImmProc<PFN_ImmReleaseContext>(mod, "ImmReleaseContext");
        s_api.SetCompWnd  = LoadImmProc<PFN_ImmSetCompositionWnd>(mod, "ImmSetCompositionWindow");
        s_api.SetCandWnd  = LoadImmProc<PFN_ImmSetCandidateWnd>(mod, "ImmSetCandidateWindow");
        s_api.GetCompStrW = LoadImmProc<PFN_ImmGetCompositionStrW>(mod, "ImmGetCompositionStringW");
    });
    return s_api;
}

struct WindowImeSlot {
    HWND     hwnd = nullptr;
    HANDLE   saved_himc = nullptr;
    bool     owns_himc = false;
    bool     attached = false;
    uint16_t pending_high_surrogate = 0u;
};

std::mutex g_ime_mtx;
std::vector<WindowImeSlot> g_ime_slots;

WindowImeSlot& FindOrCreateSlotLocked(HWND hwnd) {
    for (auto& slot : g_ime_slots) {
        if (slot.hwnd == hwnd) return slot;
    }
    g_ime_slots.push_back(WindowImeSlot{hwnd});
    return g_ime_slots.back();
}

void EmitCharCodepoint(const WindowCallbacks& cb, bool window_active, uint32_t cp) noexcept {
    if (!cb.on_input || cp < 0x20u || cp == 0x7Fu) return;
    qv::core::InputEvent ev{};
    ev.type = qv::core::InputEventType::CharInput;
    ev.timestamp_ms = SteadyClockMs();
    ev.utf32_char = cp;
    ev.mods = QueryModKeys();
    ev.window_was_active = window_active;
    cb.on_input(cb.user_ctx, ev);
}

void QueryCompositionUtf8(const ImmApiTable& api, HWND hwnd,
                          std::string& out_utf8, uint32_t& out_cursor_utf8) noexcept {
    out_utf8.clear();
    out_cursor_utf8 = 0u;
    if (!api.Get || !api.Release || !api.GetCompStrW) return;
    HANDLE himc = api.Get(hwnd);
    if (!himc) return;
    const LONG bytes = api.GetCompStrW(himc, GCS_COMPSTR, nullptr, 0u);
    if (bytes > 0) {
        std::u16string u16(static_cast<size_t>(bytes) / sizeof(wchar_t), u'\0');
        const LONG got = api.GetCompStrW(himc, GCS_COMPSTR, u16.data(), static_cast<DWORD>(bytes));
        if (got > 0) {
            const size_t wlen = static_cast<size_t>(got) / sizeof(wchar_t);
            u16.resize(wlen);
            out_utf8 = Utf16ToUtf8(u16);
            const LONG cur_w = api.GetCompStrW(himc, GCS_CURSORPOS, nullptr, 0u);
            if (cur_w > 0) {
                const size_t cw = std::min<size_t>(static_cast<size_t>(cur_w), wlen);
                out_cursor_utf8 = static_cast<uint32_t>(Utf16ToUtf8(std::u16string_view(u16.data(), cw)).size());
            }
        }
    }
    (void)api.Release(hwnd, himc);
}

} // namespace

void DetachDefaultIme(HWND hwnd) noexcept {
    const auto& api = GetImmApi();
    if (!hwnd || !api.Associate) return;
    std::lock_guard<std::mutex> lk(g_ime_mtx);
    auto& slot = FindOrCreateSlotLocked(hwnd);
    if (!slot.saved_himc && api.Get && api.Release) {
        if (HANDLE cur = api.Get(hwnd)) {
            slot.saved_himc = cur;
            slot.owns_himc = false;
            (void)api.Release(hwnd, cur);
        }
    }
    (void)api.Associate(hwnd, nullptr);
    slot.attached = false;
    slot.pending_high_surrogate = 0u;
}

void UpdateWindowImeAnchor(void* native_hwnd, const ImeAnchor& anchor) noexcept {
    HWND hwnd = static_cast<HWND>(native_hwnd);
    const auto& api = GetImmApi();
    if (!hwnd || !::IsWindow(hwnd) || !api.Associate) return;
    HANDLE himc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ime_mtx);
        auto& slot = FindOrCreateSlotLocked(hwnd);
        if (!anchor.active) {
            if (slot.attached) {
                (void)api.Associate(hwnd, nullptr);
                slot.attached = false;
            }
            slot.pending_high_surrogate = 0u;
            return;
        }
        if (!slot.saved_himc && api.Create) {
            slot.saved_himc = api.Create();
            slot.owns_himc = (slot.saved_himc != nullptr);
        }
        if (!slot.saved_himc) return;
        if (!slot.attached) {
            (void)api.Associate(hwnd, slot.saved_himc);
            slot.attached = true;
        }
        himc = slot.saved_himc;
    }
    const LONG cx = static_cast<LONG>(std::lround(anchor.caret_x_px));
    const LONG cy = static_cast<LONG>(std::lround(anchor.caret_y_px));
    const LONG ch = std::max<LONG>(12, static_cast<LONG>(std::lround(anchor.line_h_px)));
    if (api.SetCompWnd) {
        ImmCompForm cf{CFS_POINT, POINT{cx, cy}, {}};
        (void)api.SetCompWnd(himc, &cf);
    }
    if (api.SetCandWnd) {
        ImmCandForm cand{0u, CFS_EXCLUDE, POINT{cx, cy + ch}, RECT{cx, cy, cx + 2, cy + ch}};
        (void)api.SetCandWnd(himc, &cand);
    }
}

bool HandleWindowImeOrCharMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                  bool window_active, const WindowCallbacks& cb,
                                  LRESULT& out_result) noexcept {
    switch (msg) {
        case WM_IME_STARTCOMPOSITION:
            EmitSimpleInputEvent(cb, qv::core::InputEventType::ImeStart, window_active);
            return false;
        case WM_IME_COMPOSITION:
            if ((lp & GCS_COMPSTR) != 0 && cb.on_ime_composition) {
                std::string comp_utf8;
                uint32_t cursor_utf8 = 0u;
                QueryCompositionUtf8(GetImmApi(), hwnd, comp_utf8, cursor_utf8);
                cb.on_ime_composition(cb.user_ctx, comp_utf8, cursor_utf8);
            }
            return false; // Let DefWindowProcW emit WM_CHAR for GCS_RESULTSTR.
        case WM_IME_ENDCOMPOSITION:
            if (cb.on_ime_composition) cb.on_ime_composition(cb.user_ctx, {}, 0u);
            EmitSimpleInputEvent(cb, qv::core::InputEventType::ImeEnd, window_active);
            return false;
        case WM_CHAR: {
            const uint16_t ch = static_cast<uint16_t>(wp & 0xFFFFu);
            uint32_t cp = 0u;
            bool emit = false;
            {
                std::lock_guard<std::mutex> lk(g_ime_mtx);
                auto& slot = FindOrCreateSlotLocked(hwnd);
                if (ch >= 0xD800u && ch <= 0xDBFFu) {
                    slot.pending_high_surrogate = ch;
                } else if (ch >= 0xDC00u && ch <= 0xDFFFu) {
                    if (slot.pending_high_surrogate != 0u) {
                        cp = 0x10000u + (((slot.pending_high_surrogate - 0xD800u) << 10u) | (ch - 0xDC00u));
                        slot.pending_high_surrogate = 0u;
                        emit = true;
                    }
                } else {
                    slot.pending_high_surrogate = 0u;
                    cp = ch;
                    emit = true;
                }
            }
            if (emit) EmitCharCodepoint(cb, window_active, cp);
            out_result = 0;
            return true;
        }
        default:
            return false;
    }
}

void CleanupWindowIme(HWND hwnd) noexcept {
    if (!hwnd) return;
    const auto& api = GetImmApi();
    HANDLE to_restore = nullptr, to_destroy = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ime_mtx);
        for (size_t i = 0; i < g_ime_slots.size(); ++i) {
            if (g_ime_slots[i].hwnd != hwnd) continue;
            const auto slot = g_ime_slots[i];
            g_ime_slots.erase(g_ime_slots.begin() + static_cast<ptrdiff_t>(i));
            if (slot.owns_himc) to_destroy = slot.saved_himc;
            else if (slot.saved_himc && !slot.attached) to_restore = slot.saved_himc;
            break;
        }
    }
    if (to_destroy && api.Associate && api.Destroy) {
        (void)api.Associate(hwnd, nullptr);
        (void)api.Destroy(to_destroy);
    } else if (to_restore && api.Associate) {
        (void)api.Associate(hwnd, to_restore);
    }
}

} // namespace qv::pal::detail
