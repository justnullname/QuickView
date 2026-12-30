# QuickView v7.0 — Agent Engineering Charter (`AGENTS.md`)

> Single source of truth for all M3–M5 sessions on branch `v7-dev`. Read before writing any code.

## 1. Workspace Boundaries (Hard Red Line)
- **Allowed write roots**: `src/`, `tools/v7_gates/`, `docs/v7_plan/`, `bench/`, `tests/fixtures/` (total fixtures `< 8 MiB`, NEVER commit large/giant images).
- **Strictly read-only**: `QuickView/` (legacy v6 reference only — NEVER modify, NEVER `#include` from `src/`). Under `plugins/`, official v7 companion plugins may be evolved alongside `src/` to adopt QVX v3.3 `contributes` and self-describing parameters when explicitly scoped by the active M4 step.
- **SSOT**: Before any task, verify on-disk `docs/v7_plan/01~06.md` (especially `06_m4_plugin_alignment_plan.md` for M4), `docs/v6_audit/01~06.md`, and current `src/` headers. Never guess interfaces from chat summaries.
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
- **File Size & Frozen / Near-Cap Files**:
  - `.cpp` soft limit **`<= 600` lines**, hard limit **`<= 800` lines** (enforced by `check_gates.py`).
  - **5 Frozen Files (NO line additions allowed; extract new logic to sibling files)**:
    1. `src/app/viewer_session_input.cpp`
    2. `src/codecs/src/codec_jxl.cpp`
    3. `src/core/src/mip_pyramid.cpp`
    4. `src/codecs/src/codec_jpeg.cpp`
    5. `src/codecs/src/codec_png_fast.cpp`
  - **Additional Near-Cap Production Files (`>= 580` lines — avoid feature accretion; extract helpers to sibling `.cpp` files)**: `simd_pixel_ops.cpp` (600), `archive_vfs.cpp` (597), `win_window.cpp` (596), `viewer_session.cpp` (596), `kawase_blur_pass.cpp` (585), `color_pipeline.cpp` (582).
- **Memory Safety**:
  - Giant images (`>16384px` / `>100MP` / `>256 MiB`) must pass the 2.5 GiB physical RAM headroom guard (`CheckTitanMasterMemoryBudget`) + `ScopedSystemMemoryWatchdog`; when tripped, window title MUST explicitly display `[Skipped: RAM Guard]`.
  - Giant `.jxl` files stream via `ReadFile` (`use_mmap = false`) to avoid pinning multi-GB MMF working sets.

## 4. Iron Law: Real GUI Verification & Zero Stubs
1. **Zero Stubs / Zero Fake Constants**: Never ship placeholder parameters that are always `true/false/0/1`, silent error-swallowing branches, debug-only flags left enabled in production, or un-wired production APIs claimed as "complete".
2. **Mandatory Real GUI Acceptance**: Unit tests alone are NEVER sufficient to close a milestone or UI/rendering batch. Every milestone must launch real `Release-LTO` `QuickView7.exe` and pass automated real-window verification (`gui_chaos_gate.py --seed 2026`: cold start, Named Pipe warm start, cross-format hot-switch, 30ms/90ms mid-flight interrupts, `SendMessageTimeoutW < 150ms`, `PrintWindow` visual sanity, memory recession).
3. **Data-Driven Performance**: Any change touching startup, decode, rendering, or binary size must be benchmarked against `bench/v7_golden_baseline.json` (and must not regress `bench/v6_baseline.json`).

## 4B. UI Visual Inheritance, Product Consensus & Anti-Cruft Iron Law
1. **Extract Blueprints Only, Never Port Legacy Implementations**: `QuickView/` is strictly read-only and serves ONLY as a geometry & interaction specification. The extraction whitelist is strictly limited to:
   - Original vector icon paths, stroke widths, and fill rules (`even-odd` / `D2D1_FILL_MODE_ALTERNATE`);
   - Control DP heights, full-pill corner radii (`height * 0.5f`), spacings, padding, and relative layouts;
   - Interaction hotzones, fade-in/out cadence, and mode catalogs.
2. **Zero Tolerance Blacklist (Strictly Banned from v7)**: Never copy v6 multi-layer translucent backing films ("Material Booster Layer"), duplicate/multi-layer shadows, hardcoded local opacities bypassing unified config, `GeekGlass.cpp` legacy D2D optical hacks, legacy `QuickView.ini` migration paths, or `switch-case` hardcoded button dispatch.
3. **Single-Surface & Single-Opacity Lock**: Business views (`toolbar_view`, `hud_osd`, etc.) must NEVER assemble raw `SdfPrimitive` fill/shadow/blur parameters directly; every container must invoke `widgets::DrawSurface(SurfaceVariant)` **exactly once**, with opacity driven exclusively through the `UiTokens` single config channel (guaranteeing 100% linear opacity-slider response). Buttons inside glass containers must NEVER do "glass-on-glass" — only lightweight hover/press highlights.
4. **Locked v7 Product & Architecture Decisions (See `docs/v7_plan/05_decisions_log.md`)**:
   - **Zero Cognitive Bloat**: Uninstalled plugins remain 100% invisible across disk, memory, processes, context menus, and Settings; keep `Release-LTO` `QuickView7.exe` strictly `< 8.50 MiB`. Avoid over-engineering or speculative defensive code that adds binary bloat or runtime overhead for unrealistic edge paths.
   - **Config & Command Backbone**: Pure `config.json` (`qv_yyjson`, `schema_version = 1`, no `QuickView.ini` migration), new `glass.*` optical fields (no legacy `GeekGlass` keys), and canonical string command IDs (`core.*` / `ext.<plugin_id>.*`) mapped to dense generational slots in `CommandBus`.
   - **UI Parity & Localization**: Align existing core panels (Toolbar/OSD, InfoPanel, Minimap, Gallery/Filmstrip) to v6 interaction fidelity before expanding new panels; follow v6's established multi-page/document behavior unless a concrete bug or clear improvement warrants change. Keep **InfoPanel left-column attribute labels as compact v6 English abbreviations** (8-language i18n applies to outer prompts, copy OSDs, and tooltips); maintain i18n blobs strictly via deterministic Python scripts. Reorganize Settings into **7 mental-model sections** with declarative `SettingControlDesc[]` and 8-language live search.
   - **Clean-Evolution Plugin ABI**: Do not carry legacy QVX v3.0 binary-compatibility constraints if they restrict clean v7 capabilities; evolve the ABI cleanly and prompt/update outdated plugins when detected. Keep heavy extensions (video preview, indexed gallery/map, external CLI/MCP bridge `qv_mcp.exe`) strictly decoupled outside the main executable.
5. **WWJS Aesthetic & Product Bar ("From Working to Great")**: Every task spec and acceptance review touching UI, motion, interaction, or user-facing copy MUST include an explicit **"给乔布斯看，他会说什么？"** check — verifying single-family optical/color harmony, crisp unobstructed crystal margins, first-glance icon/copy clarity, and ruthless subtraction, not merely passing tests.

## 4C. Plugin Microkernel & Unified FormatRegistry Iron Laws (M4+)
1. **Zero Host Plugin Hardcoding & Strict Version Gate**: `src/` MUST NEVER guess plugin identity by ID/path substrings, hardcode plugin-specific context menu/toolbar/hotkey entries, or hardcode plugin-specific settings rows (`HostSr*` / `HostOcr*`). Official plugins declare commands, 24×24 SVG icons, toolbar/menu slots, suggested hotkeys (anti-hijack), info rows, and parameters via `manifest.json` `contributes` + QVX v3.3 generic reflection. **NO legacy v3.0 plugin backward compatibility**: `PluginRegistry` MUST reject `abi_version < 3.3.0` (or `min_host_version > current_host_version`) as `incompatible_abi = true`, auto-disable with 0 `LoadLibrary`, and prompt update. Built-in 0-plugin OCR settings belong in native Settings (`Image & Color`), NEVER in plugin cards.
2. **Latency-Sensitive Formula & Zero Cold-Start Tax**: `IsLatencySensitive(p, ext) := Has(DECODER) && priority == OVERRIDE && enabled && TakeoverOn(p, ext)`. Fast built-in formats not in the persisted `active_override_exts` snapshot execute **0 plugin scans / 0 `LoadLibrary` / 0.00 ms overhead** before Frame 0. Non-blocking feature plugins (SR/OCR/Indexer/tools) NEVER load until triggered and release weights/VRAM after 30–60s idle (or exit via `--*-worker` 2048 MiB Job Object).
3. **Single-Source `FormatRegistry`**: All extension checks, file-open dialog filters, folder/archive filtering, heavy-lane routing, and file associations MUST route through `qv_core::FormatRegistry` (combining compile-time `supported_extensions.h` categories + runtime plugin-declared `ROLE_IMAGE`/`ROLE_DOCUMENT` extensions). Scattered hardcoded extension lists in `src/app/` or `src/pal_win32/` are strictly banned.
4. **Pure Neural Super-Resolution**: Neural SR MUST NEVER silently downgrade to spatial scaling algorithms (AMD FSR 1.0 belongs exclusively in `Image -> Scaling`); on missing weights or error, report clear localized OSD and leave image/scaling untouched.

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
