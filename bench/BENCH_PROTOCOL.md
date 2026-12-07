# QuickView Benchmark CLI & JSON Contract (v6 / v7 Shared Protocol)

This document defines the version-agnostic black-box CLI and JSON contract between `bench/run_bench.py` and `QuickView.exe` so QuickView v6 and QuickView v7.0 can be measured under identical conditions.

## 1. Common Arguments

- `--bench-config <path>`: Optional path to an isolated INI config file. When present (or in any `--bench-*` mode), the binary must NOT write back config changes, history, or trigger update checks.
- `--bench-out <path>`: Output JSON file path (UTF-8).
- `--bench-t0-qpc <int64>`: Parent process `QueryPerformanceCounter` timestamp captured immediately before `CreateProcessW`.

All `--bench-*` GUI invocations must bypass single-instance process routing (`ProcessRouter`) and execute as isolated processes.

## 2. Modes

### 2.1 First-Frame End-to-End (`--bench-first-frame`)
Usage:
```text
QuickView.exe --bench-first-frame --bench-t0-qpc <qpc> --bench-config <ini> --bench-out <out.json> <image_path>
```
Behavior:
1. Launches GUI, decodes `<image_path>`, uploads to GPU, renders initial frame, commits DComp/SwapChain (`t_commit_qpc`), waits for DWM presentation completion via `DwmFlush()` (`t_present_qpc`), samples memory counters, writes JSON, and exits with code `0` (or non-zero on failure/timeout).
2. Output JSON fields:
   - `status`: `"ok"` | `"error"`
   - `path`: UTF-8 path
   - `loader_name`: UTF-8 decoder name (if available)
   - `width`, `height`: uint32
   - `is_titan`: bool
   - `is_webview_svg`: bool
   - `qpc_freq`: int64
   - `t0_qpc`, `t_main_qpc`, `t_decode_start_qpc`, `t_decode_end_qpc`, `t_commit_qpc`, `t_present_qpc`: int64
   - `total_commit_ms`: `(t_commit_qpc - t0_qpc) * 1000.0 / qpc_freq`
   - `total_present_ms`: `(t_present_qpc - t0_qpc) * 1000.0 / qpc_freq`
   - `decode_ms`: `(t_decode_end_qpc - t_decode_start_qpc) * 1000.0 / qpc_freq` (0 if unavailable)
   - `private_ws_bytes`: uint64 (Private Working Set via `QueryWorkingSetEx`)
   - `working_set_bytes`: uint64 (`WorkingSetSize`)
   - `peak_ws_bytes`: uint64 (`PeakWorkingSetSize`)
   - `private_commit_bytes`: uint64 (`PrivateUsage`)

### 2.2 Headless Codec Decode (`--bench-decode`)
Usage:
```text
QuickView.exe --bench-decode --bench-decode-mode <preview|full> --bench-warmup <W> --bench-iters <N> --bench-config <ini> --bench-out <out.json> <image_path>
```
Behavior:
1. Runs in headless Priority-0 mode (no HWND / DComp / GPU window). Initializes decoder & plugins (`PluginHost`).
2. Performs `W` warmup decodes followed by `N` timed decodes of `<image_path>`:
   - `preview`: Thumbnail/screen-budget preview path (`LoadThumbnail` / screen-scaled preview).
   - `full`: Unscaled full-resolution decode (`0x0` target dimensions, or first page full render for documents/archives). If the image exceeds single-frame safety budget, report `status: "budget_capped"` or fallback cleanly without crashing.
3. Samples process-wide `private_ws_bytes`, `peak_ws_bytes`, `private_commit_bytes` after runs.
4. Output JSON fields:
   - `status`: `"ok"` | `"budget_capped"` | `"error"`
   - `decode_mode`: `"preview"` | `"full"`
   - `loader_name`: UTF-8 string
   - `decoded_width`, `decoded_height`: uint32
   - `src_width`, `src_height`: uint32
   - `iterations_ms`: array of `double` (length `N`)
   - `private_ws_bytes`, `working_set_bytes`, `peak_ws_bytes`, `private_commit_bytes`: uint64
   - `hr`: uint32 (HRESULT or status code)

### 2.3 Continuous Flip Stress (`--bench-flip <N>`)
Usage:
```text
QuickView.exe --bench-flip <N> --bench-config <ini> --bench-out <out.json> <first_image_in_dir>
```
Behavior:
1. Opens `<first_image_in_dir>` and presents the first frame. Once settled (e.g., 250ms idle), navigates forward (`Navigate(hwnd, 1)`) sequentially `N` times, waiting for each target image's frame commit + `DwmFlush()` before triggering the next step.
2. Output JSON fields:
   - `status`: `"ok"` | `"error"`
   - `requested_flips`: int
   - `completed_flips`: int
   - `steps`: array of objects `{ "index": int, "file": string, "commit_ms": double, "present_ms": double, "private_ws_bytes": uint64, "private_commit_bytes": uint64, "peak_ws_bytes": uint64 }`
   - `final_private_ws_bytes`, `final_private_commit_bytes`, `peak_ws_bytes`: uint64
