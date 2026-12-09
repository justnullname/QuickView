# QuickView v7_m1 Baseline Benchmark Report

- **Generated (Local)**: `2026-12-07T18:18:41`
- **Git**: `v7-dev` @ `1dbac7ffb024`
- **OS**: Windows 10 Home China Dev (Build 29716.1013)
- **CPU**: AMD Ryzen 7 4800H with Radeon Graphics (16 logical cores)
- **RAM**: 15.37 GiB
- **GPU**: Unknown

## 1. Binary Size & PE Sections

- **Target**: `out\build\Release-LTO\src\QuickView7.exe` (`x64`)
- **Total File Size**: **1,620,480 B** (1.55 MiB)

| Section | Virtual Size (B) | Raw Size (B) | Raw Size (KiB) |
| :--- | ---: | ---: | ---: |
| `.text` | 1,192,630 | 1,192,960 | 1165.0 KiB |
| `.rdata` | 272,380 | 272,384 | 266.0 KiB |
| `.data` | 9,256 | 4,096 | 4.0 KiB |
| `.pdata` | 18,372 | 18,432 | 18.0 KiB |
| `.fptable` | 256 | 512 | 0.5 KiB |
| `.ltfsmap` | 886 | 1,024 | 1.0 KiB |
| `.tls` | 217 | 512 | 0.5 KiB |
| `_RDATA` | 1,268 | 1,536 | 1.5 KiB |
| `.rsrc` | 124,128 | 124,416 | 121.5 KiB |
| `.reloc` | 3,220 | 3,584 | 3.5 KiB |

## 2. Startup-to-First-Frame Present Latency & Memory (Warm: 1 Warmup + 5 Runs)

| Format | Sample ID | Resolution | Commit Median | Commit P95 | Present Median | Present P95 | Decode Median | Private WS | Peak WS | Status |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| PNG | `png_tiny` | 16x16 | 33.27 ms | 40.17 ms | 51.12 ms | 61.43 ms | 0.09 ms | 14.00 MB | 50.45 MB | ok |
| JPEG | `jpeg_std` | 896x1080 | 32.33 ms | 35.96 ms | 44.49 ms | 49.99 ms | 4.53 ms | 20.70 MB | 56.77 MB | ok |
| JPEG | `jpeg_highres` | 7349x4899 | 130.33 ms | 135.52 ms | 136.35 ms | 149.98 ms | 97.16 ms | 150.59 MB | 251.03 MB | ok |

## 3. Fixed Corpus Decode Benchmark (25 Samples)

| ID | Format | Size | Preview Median | Preview Status | Full Median | Full P95 | Decoded Dims | Full Peak WS | Full Status |
| :--- | :--- | ---: | ---: | :--- | ---: | ---: | :--- | ---: | :--- |
| `png_tiny` | PNG | 0.00 MB | 0.01 ms | ok | 0.01 ms | 0.01 ms | 16x16 | 5.83 MB | ok |
| `jpeg_std` | JPEG | 0.51 MB | 23.27 ms | ok | 24.10 ms | 24.27 ms | 896x1080 | 14.45 MB | ok |
| `jpeg_highres` | JPEG | 10.28 MB | 397.17 ms | ok | 412.59 ms | 415.70 ms | 7349x4899 | 171.16 MB | ok |
| `png_tall` | PNG | 7.98 MB | 162.81 ms | ok | 102.95 ms | 104.59 ms | 1469x12627 | 137.51 MB | ok |
| `png_16bit` | PNG | 149.67 MB | 518.09 ms | ok | 868.08 ms | 870.43 ms | 6000x4000 | 429.96 MB | ok |
| `webp_anim` | WebP | 1.96 MB | 6.43 ms | ok | 6.81 ms | 6.84 ms | 1280x531 | 8.62 MB | ok |

## 4. Continuous Flip Stress Test (70 Images)

- **Status**: `ok` (70 / 70 flips)
- **Single Flip Commit**: Median **4.93 ms**, P95 **77.19 ms**
- **Single Flip Present**: Median **13.98 ms**, P95 **86.92 ms**
- **Steady Private Working Set**: Median **31.26 MB**, Final **31.08 MB**
- **Steady Private Commit**: Median **327.30 MB**, Final **348.11 MB**
- **Peak Working Set**: **189.88 MB**
