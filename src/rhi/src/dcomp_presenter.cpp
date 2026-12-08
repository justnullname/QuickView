#include "rhi_internal.h"
#include "qv_core/view_state.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::rhi::detail {

namespace {

uint32_t EvalBgPixel(CanvasBgMode mode, uint32_t bg_rgba8, uint32_t x, uint32_t y) noexcept {
    if (mode == CanvasBgMode::TransparentMica) {
        return 0x00000000u;
    }
    if (mode == CanvasBgMode::LightSolid) {
        return 0xFFF2F2F2u;
    }
    if (mode == CanvasBgMode::DarkSolid) {
        const uint32_t c = (bg_rgba8 != 0u) ? bg_rgba8 : 0xFF141414u;
        return 0xFF000000u | (c & 0x00FFFFFFu);
    }
    if (mode == CanvasBgMode::CustomSolid) {
        return 0xFF000000u | (bg_rgba8 & 0x00FFFFFFu);
    }
    // Checkerboard 16x16 matching uber_canvas.hlsl parity.
    const uint32_t base = (bg_rgba8 != 0u) ? bg_rgba8 : 0xFF1E1E1Eu;
    const int b = static_cast<int>(base & 0xFFu);
    const int g = static_cast<int>((base >> 8u) & 0xFFu);
    const int r = static_cast<int>((base >> 16u) & 0xFFu);
    const bool alt = (((x >> 4u) ^ (y >> 4u)) & 1u) != 0u;
    if (!alt) {
        return 0xFF000000u | (base & 0x00FFFFFFu);
    }
    const int luma = (54 * r + 183 * g + 19 * b) >> 8;
    const int delta = (luma < 128) ? 15 : -20;
    const uint32_t nr = static_cast<uint32_t>(std::clamp(r + delta, 0, 255));
    const uint32_t ng = static_cast<uint32_t>(std::clamp(g + delta, 0, 255));
    const uint32_t nb = static_cast<uint32_t>(std::clamp(b + delta, 0, 255));
    return 0xFF000000u | (nr << 16u) | (ng << 8u) | nb;
}

void InverseD4Coord(float u_vis, float v_vis, uint32_t d4, float& out_u, float& out_v) noexcept {
    const uint32_t rot = d4 & 3u;
    const bool flip_h = (d4 & 4u) != 0u;
    if (rot == 1u) {
        out_u = v_vis;
        out_v = 1.0f - u_vis;
    } else if (rot == 2u) {
        out_u = 1.0f - u_vis;
        out_v = 1.0f - v_vis;
    } else if (rot == 3u) {
        out_u = 1.0f - v_vis;
        out_v = u_vis;
    } else {
        out_u = u_vis;
        out_v = v_vis;
    }
    if (flip_h) {
        out_u = 1.0f - out_u;
    }
}

uint32_t SampleBgraBilinear(const uint8_t* base, uint32_t w, uint32_t h, uint32_t stride,
                            float src_x, float src_y) noexcept {
    const float cx = std::clamp(src_x - 0.5f, 0.0f, static_cast<float>(w - 1u));
    const float cy = std::clamp(src_y - 0.5f, 0.0f, static_cast<float>(h - 1u));
    const uint32_t x0 = static_cast<uint32_t>(cx);
    const uint32_t y0 = static_cast<uint32_t>(cy);
    const uint32_t x1 = std::min<uint32_t>(w - 1u, x0 + 1u);
    const uint32_t y1 = std::min<uint32_t>(h - 1u, y0 + 1u);
    const uint32_t fx = static_cast<uint32_t>((cx - static_cast<float>(x0)) * 256.0f);
    const uint32_t fy = static_cast<uint32_t>((cy - static_cast<float>(y0)) * 256.0f);
    const uint32_t ifx = 256u - fx;
    const uint32_t ify = 256u - fy;

    const uint8_t* p00 = base + static_cast<size_t>(y0) * stride + x0 * 4u;
    const uint8_t* p10 = base + static_cast<size_t>(y0) * stride + x1 * 4u;
    const uint8_t* p01 = base + static_cast<size_t>(y1) * stride + x0 * 4u;
    const uint8_t* p11 = base + static_cast<size_t>(y1) * stride + x1 * 4u;

    const uint32_t w00 = ifx * ify;
    const uint32_t w10 = fx * ify;
    const uint32_t w01 = ifx * fy;
    const uint32_t w11 = fx * fy;

    const uint32_t b = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768u) >> 16u;
    const uint32_t g = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768u) >> 16u;
    const uint32_t r = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768u) >> 16u;
    const uint32_t a = (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11 + 32768u) >> 16u;
    return (a << 24u) | (r << 16u) | (g << 8u) | b;
}

} // namespace

DCompPresenter::~DCompPresenter() {
    for (auto& s : slots_) {
        DestroyFrame0Gdi(s);
    }
}

void DCompPresenter::DestroyFrame0Gdi(WindowSlot& slot) noexcept {
    if (slot.f0_dib) {
        ::DeleteObject(slot.f0_dib);
        slot.f0_dib = nullptr;
    }
    if (slot.f0_mem_dc) {
        ::DeleteDC(slot.f0_mem_dc);
        slot.f0_mem_dc = nullptr;
    }
    slot.f0_bits = nullptr;
    slot.f0_w = 0;
    slot.f0_h = 0;
    slot.f0_valid = false;
}

DCompPresenter::WindowSlot* DCompPresenter::GetOrCreateSlot(HWND hwnd) noexcept {
    if (!hwnd) return nullptr;
    for (auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    WindowSlot ns{};
    ns.hwnd = hwnd;
    slots_.push_back(std::move(ns));
    return &slots_.back();
}

const DCompPresenter::WindowSlot* DCompPresenter::FindSlot(HWND hwnd) const noexcept {
    if (!hwnd) return nullptr;
    for (const auto& s : slots_) {
        if (s.hwnd == hwnd) return &s;
    }
    return nullptr;
}

bool DCompPresenter::PrepareFrame0Dib(const Frame0BlitDesc& desc) noexcept {
    HWND hwnd = static_cast<HWND>(desc.native_hwnd);
    if (!hwnd || !::IsWindow(hwnd)) return false;

    RECT rc{};
    if (!::GetClientRect(hwnd, &rc)) return false;
    const uint32_t cw = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
    const uint32_t ch = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));

    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return false;

    if (slot->f0_w != cw || slot->f0_h != ch || !slot->f0_dib || !slot->f0_mem_dc) {
        DestroyFrame0Gdi(*slot);
        HDC wnd_dc = ::GetDC(hwnd);
        slot->f0_mem_dc = ::CreateCompatibleDC(wnd_dc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(cw);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(ch); // Top-down 32bpp DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        slot->f0_dib = ::CreateDIBSection(slot->f0_mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ::ReleaseDC(hwnd, wnd_dc);
        if (!slot->f0_dib || !bits) {
            DestroyFrame0Gdi(*slot);
            return false;
        }
        ::SelectObject(slot->f0_mem_dc, slot->f0_dib);
        slot->f0_bits = static_cast<uint32_t*>(bits);
        slot->f0_w = cw;
        slot->f0_h = ch;
    }

    // 1. Pre-compute image destination & D4 transform so opaque full-window frames can skip background fill.
    bool has_img = (desc.bgra_pixels && desc.img_w > 0 && desc.img_h > 0 && desc.stride >= desc.img_w * 4u);
    float dx = desc.dst_rect[0], dy = desc.dst_rect[1], dw = desc.dst_rect[2], dh = desc.dst_rect[3];
    uint32_t d4 = 0;
    uint32_t vis_w = desc.img_w, vis_h = desc.img_h;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (has_img) {
        qv::core::TransformState ts{};
        ts.exif_orientation = desc.exif_orientation;
        ts.auto_rotate = true;
        const auto vt = qv::core::ComputeVisualTransform(ts);
        d4 = PackOrthoRotFlipD4(vt.total_rot_steps, vt.phys_flip_h);
        vis_w = vt.swaps_axes ? desc.img_h : desc.img_w;
        vis_h = vt.swaps_axes ? desc.img_w : desc.img_h;
        if (dw <= 0.0f || dh <= 0.0f) {
            const float fit = qv::core::ComputeFitScale(
                static_cast<float>(vis_w), static_cast<float>(vis_h),
                static_cast<float>(cw), static_cast<float>(ch));
            const float sc = std::min(1.0f, fit);
            const auto org = qv::core::ComputeSnappedRenderOrigin(
                static_cast<float>(vis_w), static_cast<float>(vis_h),
                sc, static_cast<float>(cw), static_cast<float>(ch), 0.0f, 0.0f, true);
            dx = org.x; dy = org.y;
            dw = static_cast<float>(vis_w) * sc;
            dh = static_cast<float>(vis_h) * sc;
        }
        x0 = std::max(0, static_cast<int>(std::floor(dx)));
        y0 = std::max(0, static_cast<int>(std::floor(dy)));
        x1 = std::min(static_cast<int>(cw), static_cast<int>(std::ceil(dx + dw)));
        y1 = std::min(static_cast<int>(ch), static_cast<int>(std::ceil(dy + dh)));
    }

    const bool opaque_covers_all =
        has_img && !desc.has_alpha && x0 <= 0 && y0 <= 0 &&
        x1 >= static_cast<int>(cw) && y1 >= static_cast<int>(ch);

    if (!opaque_covers_all) {
        if (desc.bg_mode == CanvasBgMode::DarkSolid ||
            desc.bg_mode == CanvasBgMode::LightSolid ||
            desc.bg_mode == CanvasBgMode::CustomSolid ||
            desc.bg_mode == CanvasBgMode::TransparentMica) {
            const uint32_t fill = EvalBgPixel(desc.bg_mode, desc.bg_rgba8, 0, 0);
            std::fill_n(slot->f0_bits, static_cast<size_t>(cw) * ch, fill);
        } else {
            const uint32_t c0 = EvalBgPixel(desc.bg_mode, desc.bg_rgba8, 0, 0);
            const uint32_t c1 = EvalBgPixel(desc.bg_mode, desc.bg_rgba8, 16, 0);
            for (uint32_t y = 0; y < ch; ++y) {
                uint32_t* row = slot->f0_bits + static_cast<size_t>(y) * cw;
                const bool y_odd = ((y >> 4u) & 1u) != 0u;
                const uint32_t ca = y_odd ? c1 : c0;
                const uint32_t cb = y_odd ? c0 : c1;
                uint32_t x = 0;
                for (uint32_t blk = 0; x < cw; ++blk) {
                    const uint32_t span = std::min<uint32_t>(16u, cw - x);
                    std::fill_n(row + x, span, ((blk & 1u) == 0u) ? ca : cb);
                    x += span;
                }
            }
        }
    }

    // 2. Composite Frame 0 image if pixels provided (fast GDI StretchDIBits for opaque D4=0).
    if (has_img && x1 > x0 && y1 > y0) {
        if (d4 == 0u && !desc.has_alpha && desc.stride == desc.img_w * 4u) {
            BITMAPINFO sbmi{};
            sbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            sbmi.bmiHeader.biWidth = static_cast<LONG>(desc.img_w);
            sbmi.bmiHeader.biHeight = -static_cast<LONG>(desc.img_h);
            sbmi.bmiHeader.biPlanes = 1;
            sbmi.bmiHeader.biBitCount = 32;
            sbmi.bmiHeader.biCompression = BI_RGB;
            ::SetStretchBltMode(slot->f0_mem_dc, COLORONCOLOR);
            ::StretchDIBits(slot->f0_mem_dc, x0, y0, x1 - x0, y1 - y0,
                            0, 0, static_cast<int>(desc.img_w), static_cast<int>(desc.img_h),
                            desc.bgra_pixels, &sbmi, DIB_RGB_COLORS, SRCCOPY);
            ::GdiFlush();
        } else {
        const bool is_1to1 = (std::fabs(dw - static_cast<float>(vis_w)) < 0.05f &&
                              std::fabs(dh - static_cast<float>(vis_h)) < 0.05f);
        const bool nearest = desc.use_nearest || is_1to1;

        for (int py = y0; py < y1; ++py) {
            const float v_vis = (static_cast<float>(py) + 0.5f - dy) / dh;
            uint32_t* dst_row = slot->f0_bits + static_cast<size_t>(py) * cw;
            for (int px = x0; px < x1; ++px) {
                const float u_vis = (static_cast<float>(px) + 0.5f - dx) / dw;
                if (u_vis < 0.0f || u_vis >= 1.0f || v_vis < 0.0f || v_vis >= 1.0f) continue;

                float su = 0.0f, sv = 0.0f;
                InverseD4Coord(u_vis, v_vis, d4, su, sv);
                const float sx_f = su * static_cast<float>(desc.img_w);
                const float sy_f = sv * static_cast<float>(desc.img_h);

                uint32_t spx = 0;
                if (nearest) {
                    const uint32_t ix = std::min<uint32_t>(desc.img_w - 1u,
                        static_cast<uint32_t>(std::max(0.0f, sx_f)));
                    const uint32_t iy = std::min<uint32_t>(desc.img_h - 1u,
                        static_cast<uint32_t>(std::max(0.0f, sy_f)));
                    std::memcpy(&spx, desc.bgra_pixels + static_cast<size_t>(iy) * desc.stride + ix * 4u, 4u);
                } else {
                    spx = SampleBgraBilinear(desc.bgra_pixels, desc.img_w, desc.img_h,
                                             desc.stride, sx_f, sy_f);
                }

                if (!desc.has_alpha) {
                    dst_row[px] = 0xFF000000u | (spx & 0x00FFFFFFu);
                } else {
                    const uint32_t sa = spx >> 24u;
                    if (sa == 255u) {
                        dst_row[px] = spx;
                    } else if (sa > 0u) {
                        const uint32_t bg = dst_row[px];
                        const uint32_t ia = 255u - sa;
                        const uint32_t b = ((spx & 0xFFu) * sa + (bg & 0xFFu) * ia + 127u) / 255u;
                        const uint32_t g = (((spx >> 8u) & 0xFFu) * sa + ((bg >> 8u) & 0xFFu) * ia + 127u) / 255u;
                        const uint32_t r = (((spx >> 16u) & 0xFFu) * sa + ((bg >> 16u) & 0xFFu) * ia + 127u) / 255u;
                        dst_row[px] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                    }
                }
            }
        }
        }
    }

    slot->f0_valid = true;

    // Safeguard #1: Only trigger immediate repaint if window is ALREADY visible;
    // on cold start the window remains hidden until ShowWindow + UpdateWindow!
    if (::IsWindowVisible(hwnd)) {
        ::InvalidateRect(hwnd, nullptr, FALSE);
        ::UpdateWindow(hwnd);
    }
    return true;
}

void DCompPresenter::OnWindowPaint(HWND hwnd) noexcept {
    if (!hwnd) return;
    PAINTSTRUCT ps{};
    HDC hdc = ::BeginPaint(hwnd, &ps);
    const WindowSlot* slot = FindSlot(hwnd);
    if (hdc && slot) {
        if (!slot->takeover_committed) {
            if (slot->f0_valid && slot->f0_mem_dc) {
                ::BitBlt(hdc, 0, 0, static_cast<int>(slot->f0_w), static_cast<int>(slot->f0_h),
                         slot->f0_mem_dc, 0, 0, SRCCOPY);
            }
        } else if (slot->transparent_backdrop) {
            // Safeguard #2: Keep GDI redirection surface scrubbed to 0x00000000 on every WM_PAINT!
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            ::PatBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, BLACKNESS);
        }
    }
    ::EndPaint(hwnd, &ps);
}

void DCompPresenter::ScrubRedirectionBitmap(HWND hwnd) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) return;
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w > 0 && h > 0) {
        HDC hdc = ::GetDC(hwnd);
        if (hdc) {
            ::PatBlt(hdc, 0, 0, w, h, BLACKNESS); // Writes 0x00000000 (Alpha=0) to 32bpp redirection surface
            ::ReleaseDC(hwnd, hdc);
        }
    }
}

bool DCompPresenter::EnsureSwapChain(IDXGIFactory2* factory, ID3D11Device* device,
                                     HWND hwnd, uint32_t width, uint32_t height,
                                     bool hdr_scrgb) noexcept {
    if (!factory || !device || !hwnd) return false;
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return false;

    const uint32_t w = std::max<uint32_t>(1u, width);
    const uint32_t h = std::max<uint32_t>(1u, height);
    const DXGI_FORMAT fmt = hdr_scrgb ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;

    if (slot->swap_chain) {
        if (slot->sc_w == w && slot->sc_h == h && slot->hdr_scrgb == hdr_scrgb && slot->rtv) {
            return true;
        }
        slot->rtv.Reset();
        if (FAILED(slot->swap_chain->ResizeBuffers(2, w, h, fmt, 0))) {
            // Some drivers disallow in-place 8-bit <-> FP16 ResizeBuffers; recreate cleanly.
            slot->swap_chain.Reset();
            slot->has_presented_frame = false;
        }
    }
    if (!slot->swap_chain) {
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = w;
        scd.Height = h;
        scd.Format = fmt;
        scd.Stereo = FALSE;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        if (FAILED(factory->CreateSwapChainForComposition(device, &scd, nullptr, slot->swap_chain.Put()))) {
            return false;
        }
        if (slot->root_visual) {
            (void)slot->root_visual->SetContent(slot->swap_chain.Get());
        }
    }

    // Bind scRGB FP16 (G10_NONE_P709) or standard sRGB (G22_NONE_P709) color space on SwapChain3.
    ComRef<IDXGISwapChain3> sc3;
    if (SUCCEEDED(slot->swap_chain->QueryInterface(__uuidof(IDXGISwapChain3),
                                                   reinterpret_cast<void**>(sc3.Put()))) && sc3) {
        const DXGI_COLOR_SPACE_TYPE cs = hdr_scrgb ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                   : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        UINT support = 0;
        if (SUCCEEDED(sc3->CheckColorSpaceSupport(cs, &support)) &&
            (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0) {
            (void)sc3->SetColorSpace1(cs);
        }
    }

    ComRef<ID3D11Texture2D> back_buf;
    if (FAILED(slot->swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                           reinterpret_cast<void**>(back_buf.Put())))) {
        return false;
    }
    if (FAILED(device->CreateRenderTargetView(back_buf.Get(), nullptr, slot->rtv.Put()))) {
        return false;
    }

    slot->sc_w = w;
    slot->sc_h = h;
    slot->hdr_scrgb = hdr_scrgb;

    if (slot->takeover_committed && slot->transparent_backdrop) {
        ScrubRedirectionBitmap(hwnd);
    }
    return true;
}

bool DCompPresenter::BeginFrame(IDXGIFactory2* factory, ID3D11Device* device,
                                ID3D11DeviceContext* ctx, HWND hwnd,
                                uint32_t clear_rgba8) noexcept {
    if (!factory || !device || !ctx || !hwnd) return false;
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    const uint32_t w = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
    const uint32_t h = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));

    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return false;
    if (!EnsureSwapChain(factory, device, hwnd, w, h, slot->hdr_scrgb)) {
        return false;
    }

    const float a = static_cast<float>((clear_rgba8 >> 24u) & 0xFFu) / 255.0f;
    const float r = (static_cast<float>((clear_rgba8 >> 16u) & 0xFFu) / 255.0f) * a;
    const float g = (static_cast<float>((clear_rgba8 >> 8u) & 0xFFu) / 255.0f) * a;
    const float b = (static_cast<float>(clear_rgba8 & 0xFFu) / 255.0f) * a;
    const float clear_col[4] = {r, g, b, a};

    ID3D11RenderTargetView* rtv = slot->rtv.Get();
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->ClearRenderTargetView(rtv, clear_col);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(slot->sc_w);
    vp.Height = static_cast<float>(slot->sc_h);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ctx->RSSetViewports(1, &vp);
    return true;
}

bool DCompPresenter::EndFrameAndPresent(ID3D11DeviceContext* ctx, HWND hwnd, bool vsync) noexcept {
    if (ctx) {
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot || !slot->swap_chain) return false;

    const HRESULT hr = slot->swap_chain->Present(vsync ? 1u : 0u, 0u);
    if (FAILED(hr)) return false;
    slot->has_presented_frame = true;
    return true;
}

bool DCompPresenter::CommitAtomicTakeover(IDCompositionDevice* dcomp_dev, HWND hwnd) noexcept {
    if (!dcomp_dev || !hwnd) return false;
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot || !slot->swap_chain) return false;

    // Guarantee SwapChain front buffer has been latched BEFORE attaching visual tree!
    if (!slot->has_presented_frame) {
        if (FAILED(slot->swap_chain->Present(0, 0))) return false;
        slot->has_presented_frame = true;
    }

    if (!slot->dcomp_target) {
        if (FAILED(dcomp_dev->CreateTargetForHwnd(hwnd, TRUE, slot->dcomp_target.Put()))) {
            return false;
        }
    }
    if (!slot->root_visual) {
        if (FAILED(dcomp_dev->CreateVisual(slot->root_visual.Put()))) {
            return false;
        }
    }

    if (FAILED(slot->root_visual->SetContent(slot->swap_chain.Get()))) return false;
    if (FAILED(slot->dcomp_target->SetRoot(slot->root_visual.Get()))) return false;
    if (FAILED(dcomp_dev->Commit())) return false;

    slot->takeover_committed = true;
    DestroyFrame0Gdi(*slot); // Release superseded Frame 0 CPU/GDI memory immediately.

    if (slot->transparent_backdrop) {
        ScrubRedirectionBitmap(hwnd);
    }
    return true;
}

void DCompPresenter::SetTransparentBackdrop(HWND hwnd, bool transparent) noexcept {
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return;
    slot->transparent_backdrop = transparent;
    if (transparent && slot->takeover_committed) {
        ScrubRedirectionBitmap(hwnd);
    }
}

void DCompPresenter::SetRootOpacity(IDCompositionDevice* dcomp_dev, HWND hwnd, float opacity) noexcept {
    WindowSlot* slot = GetOrCreateSlot(hwnd);
    if (!slot) return;
    slot->root_opacity = std::clamp(opacity, 0.05f, 1.0f);
    if (slot->root_visual && dcomp_dev) {
        ComRef<IDCompositionEffectGroup> fx;
        if (SUCCEEDED(dcomp_dev->CreateEffectGroup(fx.Put()))) {
            (void)fx->SetOpacity(slot->root_opacity);
            (void)slot->root_visual->SetEffect(fx.Get());
            (void)dcomp_dev->Commit();
        }
    }
}

bool DCompPresenter::IsTakeoverCommitted(HWND hwnd) const noexcept {
    const WindowSlot* slot = FindSlot(hwnd);
    return slot ? slot->takeover_committed : false;
}

bool DCompPresenter::IsSwapChainHdrScRgb(HWND hwnd) const noexcept {
    const WindowSlot* slot = FindSlot(hwnd);
    return (slot && slot->swap_chain) ? slot->hdr_scrgb : false;
}

void DCompPresenter::ResetGpuResources() noexcept {
    for (auto& s : slots_) {
        s.rtv.Reset();
        s.swap_chain.Reset();
        s.root_visual.Reset();
        s.dcomp_target.Reset();
        s.sc_w = 0;
        s.sc_h = 0;
        s.has_presented_frame = false;
        s.takeover_committed = false;
    }
}

} // namespace qv::rhi::detail
