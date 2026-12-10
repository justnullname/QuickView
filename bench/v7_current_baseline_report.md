# QuickView v7_current Baseline Benchmark Report

- **Generated (Local)**: `2026-12-10T12:12:02`
- **Git**: `v7-dev` @ `712d81874a10`
- **OS**: Windows 10 Home China Dev (Build 29716.1013)
- **CPU**: AMD Ryzen 7 4800H with Radeon Graphics (16 logical cores)
- **RAM**: 15.37 GiB
- **GPU**: Unknown

## 1. Binary Size & PE Sections

- **Target**: `out\build\Release-LTO\src\QuickView7.exe` (`x64`)
- **Total File Size**: **7,713,280 B** (7.36 MiB)

| Section | Virtual Size (B) | Raw Size (B) | Raw Size (KiB) |
| :--- | ---: | ---: | ---: |
| `.text` | 6,342,839 | 6,343,168 | 6194.5 KiB |
| `.rdata` | 1,150,836 | 1,150,976 | 1124.0 KiB |
| `.data` | 752,992 | 16,384 | 16.0 KiB |
| `.pdata` | 58,908 | 59,392 | 58.0 KiB |
| `.fptable` | 256 | 512 | 0.5 KiB |
| `.ltfsmap` | 886 | 1,024 | 1.0 KiB |
| `.tls` | 225 | 512 | 0.5 KiB |
| `_RDATA` | 1,268 | 1,536 | 1.5 KiB |
| `.rsrc` | 125,744 | 125,952 | 123.0 KiB |
| `.reloc` | 12,500 | 12,800 | 12.5 KiB |

## 2. Startup-to-First-Frame Present Latency & Memory (Warm: 1 Warmup + 5 Runs)

| Format | Sample ID | Resolution | Commit Median | Commit P95 | Present Median | Present P95 | Decode Median | Private WS | Peak WS | Status |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| PNG | `png_tiny` | 16x16 | 34.40 ms | 36.29 ms | 46.67 ms | 56.15 ms | 0.18 ms | 17.94 MB | 54.59 MB | ok |
| JPEG | `jpeg_std` | 896x1080 | 33.38 ms | 41.53 ms | 46.44 ms | 57.45 ms | 5.68 ms | 23.47 MB | 60.27 MB | ok |
| JPEG | `jpeg_highres` | 7349x4899 | 156.20 ms | 162.27 ms | 162.99 ms | 177.62 ms | 119.13 ms | 32.12 MB | 252.41 MB | ok |
| CR2 | `raw_cr2_50mp` | 8736x5856 | 193.60 ms | 222.00 ms | 197.66 ms | 233.18 ms | 164.90 ms | 32.27 MB | 236.18 MB | ok |
| AVIF | `avif_12bit` | 6000x4000 | 357.27 ms | 367.19 ms | 365.70 ms | 379.00 ms | 330.21 ms | 32.25 MB | 537.19 MB | ok |
| JXL | `jxl_highres` | 21057x17915 | 558.55 ms | 608.35 ms | 562.95 ms | 613.72 ms | 530.51 ms | 88.61 MB | 280.23 MB | ok |
| HEIC | `heic_std` | 6000x4500 | 1054.19 ms | 1199.43 ms | 1060.36 ms | 1209.53 ms | 997.34 ms | 219.25 MB | 466.25 MB | ok |
| SVG | `svg_d2d` | 3402x3402 | 57.08 ms | 63.12 ms | 67.06 ms | 80.84 ms | 10.10 ms | 24.18 MB | 61.14 MB | ok |
| SVG | `svg_heavy` | 6912x4608 | 1010.62 ms | 1037.64 ms | 1022.68 ms | 1047.59 ms | 959.35 ms | 57.66 MB | 94.54 MB | ok |
| PSD | `psd_layered` | 2560x1440 | 90.59 ms | 96.69 ms | 98.95 ms | 107.13 ms | 36.93 ms | 45.16 MB | 82.11 MB | ok |
| TIFF | `tif_titan` | 7680x4320 | 139.68 ms | 149.97 ms | 150.68 ms | 164.77 ms | 112.22 ms | 32.02 MB | 325.83 MB | ok |

## 3. Fixed Corpus Decode Benchmark (25 Samples)

| ID | Format | Size | Preview Median | Preview Status | Full Median | Full P95 | Decoded Dims | Full Peak WS | Full Status |
| :--- | :--- | ---: | ---: | :--- | ---: | ---: | :--- | ---: | :--- |
| `png_tiny` | PNG | 0.00 MB | 0.01 ms | ok | 0.00 ms | 0.01 ms | 16x16 | 5.99 MB | ok |
| `jpeg_std` | JPEG | 0.51 MB | 26.43 ms | ok | 29.85 ms | 30.65 ms | 896x1080 | 14.68 MB | ok |
| `cbz_comic` | CBZ | 233.82 MB | 1.61 ms | ok | 1.67 ms | 1.70 ms | 800x600 | 7.78 MB | ok |
| `jpeg_highres` | JPEG | 10.28 MB | 447.40 ms | ok | 507.02 ms | 518.83 ms | 7349x4899 | 171.34 MB | ok |
| `jpeg_titan` | JPEG | 120.00 MB | 1425.01 ms | ok | 2298.07 ms | 2337.22 ms | 21057x17915 | 1206.14 MB | ok |
| `png_tall` | PNG | 7.98 MB | 89.61 ms | ok | 51.72 ms | 53.30 ms | 1469x12627 | 87.33 MB | ok |
| `png_16bit` | PNG | 149.67 MB | 549.59 ms | ok | 556.09 ms | 559.92 ms | 6000x4000 | 271.09 MB | ok |
| `png_titan_2gb` | PNG | 1899.32 MB | - | budget_capped | - | - | - | 13.29 MB | budget_capped |
| `raw_nef` | NEF | 16.80 MB | 153.13 ms | ok | 150.61 ms | 155.34 ms | 2844x4284 | 73.31 MB | ok |
| `raw_cr2_50mp` | CR2 | 64.02 MB | 77.04 ms | ok | 171.10 ms | 178.45 ms | 8688x5792 | 215.73 MB | ok |
| `raw_3fr` | 3FR | 21.75 MB | 0.36 ms | ok | 0.45 ms | 0.47 ms | 218x218 | 7.45 MB | ok |
| `avif_12bit` | AVIF | 2.03 MB | 248.06 ms | ok | 309.91 ms | 315.93 ms | 6000x4000 | 305.14 MB | ok |
| `avif_hdr` | AVIF | 2.52 MB | 85.53 ms | ok | 137.89 ms | 147.37 ms | 6000x4000 | 161.50 MB | ok |
| `jxl_std` | JXL | 0.40 MB | 4.68 ms | ok | 15.50 ms | 16.00 ms | 896x1080 | 34.85 MB | ok |
| `jxl_highres` | JXL | 12.76 MB | 516.65 ms | ok | 2971.03 ms | 3246.08 ms | 21057x17915 | 2877.49 MB | ok |
| `heic_std` | HEIC | 4.33 MB | 368.57 ms | ok | 760.99 ms | 767.35 ms | 6000x4500 | 422.56 MB | ok |
| `heic_titan` | HEIC | 105.05 MB | - | error | - | - | - | 19.10 MB | error |
| `svg_d2d` | SVG | 0.01 MB | 2.75 ms | ok | 29.97 ms | 33.11 ms | 2048x2048 | 23.11 MB | ok |
| `svg_heavy` | SVG | 7.54 MB | 478.65 ms | ok | 2397.66 ms | 2425.11 ms | 2048x1365 | 74.82 MB | ok |
| `psd_layered` | PSD | 231.49 MB | 0.17 ms | ok | 40.17 ms | 41.72 ms | 2560x1440 | 31.97 MB | ok |
| `psb_large` | PSB | 102.47 MB | 0.18 ms | ok | 83.95 ms | 90.08 ms | 5184x3456 | 125.52 MB | ok |
| `tif_titan` | TIFF | 189.87 MB | 2.41 ms | ok | 89.22 ms | 93.67 ms | 7680x4320 | 322.31 MB | ok |
| `tif_multipage` | TIFF | 0.18 MB | 5.55 ms | ok | 1.51 ms | 1.61 ms | 1000x700 | 9.80 MB | ok |
| `webp_anim` | WebP | 1.96 MB | 7.82 ms | ok | 7.05 ms | 7.41 ms | 1280x531 | 8.89 MB | ok |
| `pdf_doc` | PDF | 9.87 MB | 24.58 ms | ok | 28.09 ms | 30.02 ms | 1855x2400 | 126.95 MB | ok |

## 4. Continuous Flip Stress Test (70 Images)

- **Status**: `ok` (70 / 70 flips)
- **Single Flip Commit**: Median **23.49 ms**, P95 **678.13 ms**
- **Single Flip Present**: Median **29.06 ms**, P95 **696.62 ms**
- **Steady Private Working Set**: Median **181.96 MB**, Final **253.41 MB**
- **Steady Private Commit**: Median **372.54 MB**, Final **452.74 MB**
- **Peak Working Set**: **540.53 MB**
