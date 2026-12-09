# QuickView v7.0 — M2 Golden Baseline & Acceptance Report

- **Branch**: `v7-dev`
- **Target**: `out/build/Release-LTO/src/QuickView7.exe` (`x64`, Release-LTO)
- **Golden JSON**: `bench/v7_golden_baseline.json`
- **Corpus Manifest**: `bench/corpus_manifest_v7.json` (27 tiered S/M/L/Titan samples with SHA-256)

---

## 1. Gate Summary & Binary Footprint

| Gate / Metric | v6 Baseline (`QuickView6.80.exe`) | v7 M2 Golden (`QuickView7.exe`) | Status |
| :--- | ---: | ---: | :--- |
| **Executable Size** | 11,322,880 B (10.798 MiB) | **7,539,200 B (7.190 MiB)** (-33.4%) | PASS |
| **PE Static IAT** | — | **3 DLLs** (`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`) | PASS |
| **Architecture Gate (`check_gates.py`)** | — | 137 source files, **0 errors, 0 warnings** | PASS |
| **Debug-ASan Unit Tests (`QuickView7Tests`)** | — | **122 / 122 PASS** (24 suites, incl. Judge A MTF) | PASS |
| **Judge A (100% Zoom MTF)** | — | `max_abs_diff == 0`, `MTF == 1.000 (>= 0.99)` (even & odd + subpixel pan) | PASS |
| **Judge B (`gui_chaos_gate.py --seed 2026`)** | — | 12/12 hot-switches, 8/8 30ms/90ms interrupts, max UI ping **14.39 ms** (<150 ms), mem **572.0 MB → 270.2 MB**, 0 crashes | PASS |
| **Fixtures Footprint (`tests/fixtures/`)** | — | **11,193 B (10.93 KiB)** (strictly `< 8 MiB`) | PASS |

---

## 2. First-Frame End-to-End Benchmark (v6 vs v7, 1 Warmup + 5 Runs)

| Sample ID | Format | v6 Present Median | v7 Present Median | Speedup | v6 Private WS | v7 Private WS | Delta |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `png_tiny` | PNG | 646.11 ms | **48.33 ms** | **13.4x** | 17.5 MB | **14.5 MB** | -17.1% |
| `jpeg_std` | JPEG | 481.71 ms | **41.04 ms** | **11.7x** | 25.8 MB | **21.1 MB** | -18.2% |
| `jpeg_highres` | JPEG | 739.73 ms | **150.70 ms** | **4.9x** | 194.3 MB | **29.6 MB** | -84.8% |
| `raw_cr2_50mp` | CR2 | 754.23 ms | **168.41 ms** | **4.5x** | 246.9 MB | **29.7 MB** | -88.0% |
| `avif_12bit` | AVIF | 652.08 ms | **322.23 ms** | **2.0x** | 240.4 MB | **30.0 MB** | -87.5% |
| `jxl_highres` | JXL | 3322.82 ms | **529.85 ms** | **6.3x** | 1517.4 MB | **85.7 MB** | -94.4% |
| `heic_std` | HEIC | **664.16 ms** | 1028.94 ms | 0.65x | 181.7 MB | 233.7 MB | +28.6% |
| `svg_d2d` | SVG | 507.10 ms | **70.60 ms** | **7.2x** | 20.3 MB | 21.7 MB | +6.9% |
| `svg_heavy` | SVG | 1718.78 ms | **905.30 ms** | **1.9x** | 119.4 MB | **55.2 MB** | -53.8% |
| `psd_layered` | PSD | 487.22 ms | **100.67 ms** | **4.8x** | 41.2 MB | 42.8 MB | +3.9% |
| `tif_titan` | TIFF | 544.25 ms | **150.05 ms** | **3.6x** | 173.8 MB | **29.7 MB** | -82.9% |

> **Continuous Flip Stress (70 Images)**:
> - **v6**: Commit Median `33.93 ms`, Present Median `46.49 ms`, P95 `152.00 ms`, Steady PWS `190.8 MB`, Peak WS `516.3 MB`.
> - **v7**: Commit Median **`23.73 ms`** (-30.1%), Present Median **`29.41 ms`** (-36.7%), P95 `517.56 ms`, Steady PWS **`166.1 MB`** (-12.9%), Peak WS `556.4 MB` (`70/70 ok`).

> *Note*: `heic_std` (`1028.94 ms`) and 70-flip P95 (`517.56 ms`) are limited in M2 because `media_ffmpeg.qvx` is not yet mounted (currently falling back to system WIC), and will align with / surpass v6 after M4 plugin integration.

---

## 3. 7-Stage Pipeline Breakdown & Raw Decode Reference

`JobScheduler::GetStats()` telemetry across runs: `fast_thread_count = 1`, `heavy_thread_count = 8`, `dropped_stale_jobs = 0`, `atomic_cancels = 0`.

| Format | Sample ID | `t0→main` | `io_open` | `probe` | `decode` | `color_scan` | `gpu_upload` | `first_present` | `gpu_takeover` | Raw Ref (`QuickView7RawDecodeRef`) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| PNG | `png_tiny` | 20.6 ms | 0.26 ms | 0.03 ms | 0.16 ms | 0.00 ms | 1.58 ms | 52.1 ms | 368.6 ms | 0.01 ms |
| JPEG | `jpeg_std` | 19.8 ms | 0.22 ms | 0.03 ms | 5.37 ms | 0.00 ms | 1.79 ms | 49.7 ms | 383.8 ms | 24.46 ms |
| JPEG | `jpeg_highres` | 19.6 ms | 0.28 ms | 0.03 ms | 96.27 ms | 0.01 ms | 47.61 ms | 148.3 ms | 515.1 ms | 437.32 ms |
| WebP | `webp_anim` | 18.2 ms | 0.27 ms | 0.04 ms | 8.02 ms | 0.00 ms | 2.59 ms | 53.4 ms | 359.9 ms | 6.42 ms |
| AVIF | `avif_12bit` | 18.2 ms | 0.26 ms | 0.05 ms | 301.53 ms | 0.00 ms | 60.64 ms | 333.1 ms | 715.8 ms | 286.59 ms |
| JXL | `jxl_highres` | 17.0 ms | 0.16 ms | 0.06 ms | 503.27 ms | 0.01 ms | 8.98 ms | 547.6 ms | 881.1 ms | 2650.61 ms (full) |
| HEIC | `heic_std` | 19.8 ms | 0.25 ms | 0.03 ms | 885.65 ms | 0.00 ms | 69.37 ms | 948.2 ms | 1330.6 ms | WIC fallback |
| TIFF | `tif_titan` | 21.2 ms | 0.25 ms | 0.03 ms | 97.42 ms | 0.00 ms | 43.06 ms | 144.0 ms | 510.1 ms | 63.75 ms |
| SVG | `svg_d2d` | 20.3 ms | 0.25 ms | 0.02 ms | 8.09 ms | 0.00 ms | 2.63 ms | 68.3 ms | 385.5 ms | 20.25 ms |

---

## 4. Same-Source 377MP Titan Comparison (`noirlab2424a`, 21057×17915)

| File | File Size | v6 First-Frame | v7 First-Frame | Speedup | v6 Peak WS | v7 Peak WS | Memory Delta |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `noirlab2424a.tif` | 2158.59 MB | 728.33 ms | **348.08 ms** | **2.09x** | 3702.66 MB | **502.46 MB** | **-86.4%** |
| `noirlab2424a.jpg` | 120.00 MB | 2102.43 ms | **1532.60 ms** | **1.37x** | 240.58 MB | **220.07 MB** | **-8.5%** |
| `noirlab2424a.jxl` | 12.76 MB | 2862.19 ms | **539.43 ms** | **5.31x** | 2932.96 MB | **277.72 MB** | **-90.5%** |
| `noirlab2424a 拷贝.png` | 1899.32 MB | **6670.86 ms** | 7894.49 ms | 0.85x | 3464.48 MB | **1953.56 MB** | **-43.6%** |

### Fact-Check Findings on `noirlab2424a 拷贝.png` & `noirlab2424a-无损.jxl`
1. **`noirlab2424a 拷贝.png` Chunk Inspection**: Contains only `IHDR` (21057×17915, 16-bit RGB), `pHYs`, `iTXt (XML:com.adobe.xmp)`, 1900 `IDAT` chunks, and `IEND`. **Zero `eXIf` chunk or embedded thumbnail**. v6 did NOT fast-preview via thumbnail — it spent 6.67 s and 3.46 GiB Peak WS decoding full PNG, whereas v7 decoded in 7.89 s with 1.95 GiB Peak WS (-43.6%).
2. **`noirlab2424a-无损.jxl` (1669.01 MB) in v6 vs v7**:
   - **v6**: Opens via `MasterWarmup(MMF)` in **9.70 s** (`decode_ms = 9059.47 ms`), consuming **3.17 GiB Peak WS** (`private_ws = 1.48 GiB`, `working_set = 3.16 GiB`).
   - **v7**: Triggers the 2.5 GiB physical RAM headroom guard (`CheckTitanMasterMemoryBudget`, estimated lossless Modular expansion ~6.67 GiB), safely skipping decode without hanging or spiking RAM, and explicitly displays **`noirlab2424a-无损.jxl [Skipped: RAM Guard]`** in the window title (verified live in `gui_chaos_gate.py --seed 2026`).

---

## 5. Anti-Stub & Dead-Interface Audit (`src/app/` & `src/core/`)

| Severity | Location | Finding | Action Taken |
| :--- | :--- | :--- | :--- |
| **P0** | `src/app/boot_pipeline.cpp` | Cold-start path bypassed 2.5 GiB RAM Guard, `ScopedSystemMemoryWatchdog`, and `.jxl` non-MMF streaming (`use_mmap = false`), diverging from `viewer_session_jobs.cpp`. | **Fixed**: Unified `.jxl` streaming + 2.5 GiB RAM Guard + `ram_guard_skipped` propagation across cold-start and hot-switch paths. |
| **P1** | `src/app/viewer_session_input.cpp:188` | `UBER_FLAG_DEBUG_TILE_BORDERS` was unconditionally OR'd in production rendering whenever TileAtlas was active. | **Fixed**: Removed always-on debug border flag from production render path (net -17 lines in frozen file). |
| **P1** | `src/app/viewer_session_jobs.cpp` & `viewer_session.cpp` | RAM Guard skip silently set window title to plain filename, indistinguishable from decode failure. | **Fixed**: Extracted `HandleDecodeFailure()` to `viewer_session.cpp` and append `[Skipped: RAM Guard]` whenever RAM Guard or `BudgetExceeded` trips. |
| **P1** | `src/app/bench_hooks.cpp` | Missing 7-stage pipeline breakdown and `JobScheduler::GetStats()` telemetry in bench JSON. | **Fixed**: Extended `WriteFirstFrameBenchJson` & `WriteFlipBenchJson` with `pipeline_stages_ms` and `scheduler_stats` (100% backward-compatible). |
| **P2** | `src/app/viewer_session.h:160` | `shannon_entropy_` initialized to `7.0f` and never updated (auto-nearest entropy branch always false). | **Tracked for M3**: Wire lightweight thumbnail entropy sampler or remove branch. |
| **P2** | `src/core/src/job_scheduler.cpp:42,177` | `SetStorageIsSsd()` / `drive_is_ssd_` stored but not yet consulted in disk-I/O concurrency gating. | **Tracked for M3**: Connect Win32 storage seek-penalty probe + HDD queue cap. |
| **P2** | `src/app/viewer_media_bridge.cpp:414` | `QueryExplorerCursorDeferred()` implemented but not yet wired into `FileNavigator` startup order. | **Tracked for M3**: Wire async Explorer sort-order sync. |
| **P2** | `src/rhi/include/qv_rhi/rhi_device.h:197` | `RunImageAnalysis()` GPU histogram/gamut CS tested in `ColorPipelineTests`, awaiting M3 HUD consumer. | **Tracked for M3**: Wire to M3 GPU SDF Histogram / Gamut Warning HUD. |
