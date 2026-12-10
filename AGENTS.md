# QuickView v7.0 — Agent Engineering Charter (`AGENTS.md`)

> Single source of truth for all M3–M5 sessions on branch `v7-dev`. Read before writing any code.

## 1. Workspace Boundaries (Hard Red Line)
- **Allowed write roots**: `src/`, `tools/v7_gates/`, `docs/v7_plan/`, `bench/`, `tests/fixtures/` (total fixtures `< 8 MiB`, NEVER commit large/giant images).
- **Strictly read-only**: `QuickView/` (legacy v6 reference only — NEVER modify, NEVER `#include` from `src/`) and `plugins/` (unless explicitly instructed).
- **SSOT**: Before any task, verify on-disk `docs/v7_plan/01~04.md`, `docs/v6_audit/01~06.md`, and current `src/` headers. Never guess interfaces from chat summaries.
- **Git discipline**: Never run `git commit` unless explicitly ordered by the user.

## 2. Strict 5-Layer Physical DAG
```
Layer 5: app (QuickView7.exe)       -> depends on pal_win32, ui, rhi, codecs, core
Layer 4: qv_pal_win32 (Win32 Edge)  -> depends on rhi, core (Win32/DWM/WebView2/WIC fallback)
Layer 3: qv_ui (Pure C++23 UI)      -> depends on rhi, core (ZERO <windows.h>, ZERO d2d1)
Layer 2B: qv_rhi (D3D11/DComp RHI)  -> depends on core (ZERO d2d1, ZERO gdiplus, ZERO qv_pal)
Layer 2A: qv_codecs (Pure C++23)    -> depends on core (ZERO <windows.h>, ZERO rhi/ui/pal)
Layer 1: qv_core (Pure C++23)       -> ZERO external / OS dependencies
```
- `qv_core`, `qv_codecs`, `qv_ui`: pure C++23, **UTF-8 only**, zero `<windows.h>`, zero `wchar_t` / `std::wstring`.
- Single authorized UTF-8 ↔ UTF-16 conversion site: `src/pal_win32/src/win_utf8.cpp`.
- Main canvas & UI use **Thin RHI + GPU SDF Liquid Glass**. `d2d1.lib` and `gdiplus.dll` are permanently banned from `qv_rhi`, `qv_ui`, and non-fallback `qv_pal_win32`.

## 3. Hard Technical Red Lines
- **Compiler**: C++23, `/W4 /WX`, `-fno-exceptions -fno-rtti`, Google Highway SIMD.
  - Banned tokens/headers: `try`, `catch`, `throw`, `dynamic_cast`, `std::function`, `<iostream>`, `<sstream>`, `<regex>`, `<locale>`, `<codecvt>`, `pch.h`.
  - Error handling: `std::expected`, `std::optional`, or explicit error codes. Callbacks: function pointer + `void* ctx` or lightweight templates.
- **Pixel & Color Contract**:
  - `qv_codecs` outputs **Straight Alpha** (`is_premultiplied = false`). Premultiplication happens once at GPU texture upload (`qv_rhi`).
  - HDR pipeline order: `EOTF -> GainMap -> Exposure -> ToneMap + OKLab -> [0,1] 3D LUT` (never clip HDR highlights through a `[0,1]` LUT before tonemapping).
  - 100% zoom must snap origin to integer pixels so `UberCanvas` Bilinear hits exact texel centers (`max_abs_diff == 0`, `MTF >= 0.99`).
- **PE Static IAT**: `QuickView7.exe` must maintain **3 static DLLs** (`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`); all other OS DLLs remain `/DELAYLOAD` or dynamic `LoadLibraryW`.
- **M3 DComp & DWrite Constraints**:
  - Maintain the 3-layer DComp hierarchy (`backdrop_visual` below `webview_visual`, `swapchain_visual` on top for M3 GPU UI).
  - Any M3 usage of `dwrite.dll` must remain `/DELAYLOAD` or dynamically loaded to preserve the 3-DLL static IAT.
- **File Size & Frozen Files**:
  - `.cpp` soft limit **`<= 600` lines**, hard limit **`<= 800` lines** (enforced by `check_gates.py`).
  - **5 Frozen Files (NO line additions allowed; extract new logic to sibling files)**:
    1. `src/app/viewer_session_input.cpp`
    2. `src/codecs/src/codec_jxl.cpp`
    3. `src/core/src/mip_pyramid.cpp`
    4. `src/codecs/src/codec_jpeg.cpp`
    5. `src/codecs/src/codec_png_fast.cpp`
- **Memory Safety**:
  - Giant images (`>16384px` / `>100MP` / `>256 MiB`) must pass the 2.5 GiB physical RAM headroom guard (`CheckTitanMasterMemoryBudget`) + `ScopedSystemMemoryWatchdog`; when tripped, window title MUST explicitly display `[Skipped: RAM Guard]`.
  - Giant `.jxl` files stream via `ReadFile` (`use_mmap = false`) to avoid pinning multi-GB MMF working sets.

## 4. Iron Law: Real GUI Verification & Zero Stubs
1. **Zero Stubs / Zero Fake Constants**: Never ship placeholder parameters that are always `true/false/0/1`, silent error-swallowing branches, debug-only flags left enabled in production, or un-wired production APIs claimed as "complete".
2. **Mandatory Real GUI Acceptance**: Unit tests alone are NEVER sufficient to close a milestone or UI/rendering batch. Every milestone must launch real `Release-LTO` `QuickView7.exe` and pass automated real-window verification (`gui_chaos_gate.py --seed 2026`: cold start, Named Pipe warm start, cross-format hot-switch, 30ms/90ms mid-flight interrupts, `SendMessageTimeoutW < 150ms`, `PrintWindow` visual sanity, memory recession).
3. **Data-Driven Performance**: Any change touching startup, decode, rendering, or binary size must be benchmarked against `bench/v7_golden_baseline.json` (and must not regress `bench/v6_baseline.json`).

## 4B. UI Visual Inheritance & Anti-Cruft Iron Law (Win10 -> Win11 Principle)
1. **Extract Blueprints Only, Never Port Legacy Implementations**: `QuickView/` is strictly read-only and serves ONLY as a geometry & interaction specification. The extraction whitelist is strictly limited to:
   - Original vector icon paths, stroke widths, and fill rules (`even-odd` / `D2D1_FILL_MODE_ALTERNATE`);
   - Control DP heights, full-pill corner radii (`height * 0.5f`), spacings, padding, and relative layouts;
   - Interaction hotzones, fade-in/out cadence, and mode catalogs.
2. **Zero Tolerance Blacklist (Strictly Banned from v7)**: Never copy v6 multi-layer translucent backing films ("Material Booster Layer"), duplicate/multi-layer shadows, hardcoded local opacities bypassing unified config, `GeekGlass.cpp` legacy D2D optical hacks, or `switch-case` hardcoded button dispatch.
3. **Single-Surface & Single-Opacity Lock**: Business views (`toolbar_view`, `hud_osd`, etc.) must NEVER assemble raw `SdfPrimitive` fill/shadow/blur parameters directly; every container must invoke `widgets::DrawSurface(SurfaceVariant)` **exactly once**, with opacity driven exclusively through the `UiTokens` single config channel (guaranteeing 100% linear opacity-slider response). Buttons inside glass containers must NEVER do "glass-on-glass" — only lightweight hover/press highlights.

## 5. Daily Build, ASan, Gate & Golden Ruler Commands

### A. Fast Debug-ASan Build & Full Unit Tests (including Judge A MTF Sharpness)
```powershell
cmake --build out\build\Debug-ASan --target QuickView7 QuickView7Tests QuickView7RawDecodeRef -j
out\build\Debug-ASan\src\QuickView7Tests.exe --gtest_brief=1
```

### B. Release-LTO Build (Acceptance, Size & Benchmarks)
```powershell
cmake --build out\build\Release-LTO --target QuickView7 QuickView7RawDecodeRef -j
```

### C. Architecture Isolation, Line-Limit & 3-DLL PE IAT Gate
```powershell
python tools\v7_gates\check_gates.py --src src --exe out\build\Release-LTO\src\QuickView7.exe
```

### D. Judge A — Regenerate Deterministic 1px Nyquist Sharpness Fixtures
```powershell
python tools\v7_gates\gen_sharpness_fixtures.py
out\build\Debug-ASan\src\QuickView7Tests.exe --gtest_filter=SharpnessMtfTests.*
```

### E. Judge B — Real GUI Chaos & Hot-Switch Gate (Fixed Seed)
```powershell
python tools\v7_gates\gui_chaos_gate.py --seed 2026 --exe out\build\Release-LTO\src\QuickView7.exe
```

### F. Judge C — Full End-to-End & 7-Stage Pipeline Benchmark
```powershell
python bench\run_bench.py --exe out\build\Release-LTO\src\QuickView7.exe --tag v7_current --out-json bench\v7_current_run.json
```
> Note: `bench\v7_golden_baseline.json` is the locked milestone baseline; update it only at milestone seal to prevent accidental overwrites during daily regressions.

### G. Standalone Raw Decode Reference (Zero UI/RHI Overhead)
```powershell
out\build\Release-LTO\src\QuickView7RawDecodeRef.exe --warmup 1 --iters 3 <image_path>
```
