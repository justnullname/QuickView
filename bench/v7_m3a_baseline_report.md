# QuickView v7_m3a Baseline Benchmark Report

- **Generated (Local)**: `2026-12-09T21:23:12`
- **Git**: `v7-dev` @ `30b6f476ec27`
- **OS**: Windows 10 Home China Dev (Build 29716.1013)
- **CPU**: AMD Ryzen 7 4800H with Radeon Graphics (16 logical cores)
- **RAM**: 15.37 GiB
- **GPU**: Unknown

## 1. Binary Size & PE Sections

- **Target**: `out\build\Release-LTO\src\QuickView7.exe` (`x64`)
- **Total File Size**: **7,584,768 B** (7.23 MiB)

| Section | Virtual Size (B) | Raw Size (B) | Raw Size (KiB) |
| :--- | ---: | ---: | ---: |
| `.text` | 6,298,183 | 6,298,624 | 6151.0 KiB |
| `.rdata` | 1,067,948 | 1,068,032 | 1043.0 KiB |
| `.data` | 752,736 | 16,384 | 16.0 KiB |
| `.pdata` | 58,092 | 58,368 | 57.0 KiB |
| `.fptable` | 256 | 512 | 0.5 KiB |
| `.ltfsmap` | 886 | 1,024 | 1.0 KiB |
| `.tls` | 225 | 512 | 0.5 KiB |
| `_RDATA` | 1,268 | 1,536 | 1.5 KiB |
| `.rsrc` | 125,744 | 125,952 | 123.0 KiB |
| `.reloc` | 12,388 | 12,800 | 12.5 KiB |

## 2. Startup-to-First-Frame Present Latency & Memory (Warm: 1 Warmup + 5 Runs)

| Format | Sample ID | Resolution | Commit Median | Commit P95 | Present Median | Present P95 | Decode Median | Private WS | Peak WS | Status |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| PNG | `png_tiny` | 16x16 | 34.84 ms | 43.38 ms | 44.79 ms | 58.96 ms | 0.22 ms | 18.01 MB | 54.91 MB | ok |
| JPEG | `jpeg_std` | 896x1080 | 30.88 ms | 50.98 ms | 41.74 ms | 62.17 ms | 4.31 ms | 23.55 MB | 59.91 MB | ok |
| JPEG | `jpeg_highres` | 7349x4899 | 126.34 ms | 129.12 ms | 136.35 ms | 144.39 ms | 93.52 ms | 31.98 MB | 252.46 MB | ok |
| CR2 | `raw_cr2_50mp` | 8736x5856 | 156.02 ms | 158.93 ms | 170.41 ms | 170.72 ms | 128.04 ms | 32.10 MB | 236.20 MB | ok |
| AVIF | `avif_12bit` | 6000x4000 | 295.70 ms | 313.37 ms | 304.19 ms | 330.51 ms | 269.15 ms | 32.26 MB | 537.34 MB | ok |
| JXL | `jxl_highres` | 21057x17915 | 480.93 ms | 493.91 ms | 498.63 ms | 511.43 ms | 455.09 ms | 88.43 MB | 280.01 MB | ok |
| HEIC | `heic_std` | 6000x4500 | 898.82 ms | 920.67 ms | 914.46 ms | 929.02 ms | 847.26 ms | 236.62 MB | 467.86 MB | ok |
| SVG | `svg_d2d` | 3402x3402 | 51.93 ms | 52.94 ms | 58.06 ms | 68.50 ms | 7.65 ms | 24.21 MB | 61.24 MB | ok |
| SVG | `svg_heavy` | 6912x4608 | 822.21 ms | 825.96 ms | 829.91 ms | 844.14 ms | 771.52 ms | 57.40 MB | 94.71 MB | ok |
| PSD | `psd_layered` | 2560x1440 | 78.23 ms | 81.30 ms | 89.11 ms | 89.96 ms | 30.37 ms | 45.10 MB | 81.92 MB | ok |
| TIFF | `tif_titan` | 7680x4320 | 127.93 ms | 129.89 ms | 136.44 ms | 142.22 ms | 102.39 ms | 32.00 MB | 326.43 MB | ok |

## 3. Fixed Corpus Decode Benchmark (25 Samples)

| ID | Format | Size | Preview Median | Preview Status | Full Median | Full P95 | Decoded Dims | Full Peak WS | Full Status |
| :--- | :--- | ---: | ---: | :--- | ---: | ---: | :--- | ---: | :--- |
| `png_tiny` | PNG | 0.00 MB | 0.00 ms | ok | 0.00 ms | 0.01 ms | 16x16 | 6.00 MB | ok |
| `jpeg_std` | JPEG | 0.51 MB | 23.36 ms | ok | 24.33 ms | 24.59 ms | 896x1080 | 14.73 MB | ok |
| `cbz_comic` | CBZ | 233.82 MB | 1.34 ms | ok | 1.31 ms | 1.32 ms | 800x600 | 7.79 MB | ok |
| `jpeg_highres` | JPEG | 10.28 MB | 393.91 ms | ok | 410.88 ms | 414.80 ms | 7349x4899 | 171.40 MB | ok |
| `jpeg_titan` | JPEG | 120.00 MB | 1199.67 ms | ok | 1855.89 ms | 1884.87 ms | 21057x17915 | 1206.18 MB | ok |
| `png_tall` | PNG | 7.98 MB | 79.21 ms | ok | 48.29 ms | 49.79 ms | 1469x12627 | 87.29 MB | ok |
| `png_16bit` | PNG | 149.67 MB | 510.13 ms | ok | 509.78 ms | 510.99 ms | 6000x4000 | 271.06 MB | ok |
| `png_titan_2gb` | PNG | 1899.32 MB | - | budget_capped | - | - | - | 13.29 MB | budget_capped |
| `raw_nef` | NEF | 16.80 MB | 134.38 ms | ok | 132.34 ms | 135.84 ms | 2844x4284 | 73.19 MB | ok |
| `raw_cr2_50mp` | CR2 | 64.02 MB | 61.71 ms | ok | 131.10 ms | 132.71 ms | 8688x5792 | 215.75 MB | ok |
| `raw_3fr` | 3FR | 21.75 MB | 0.22 ms | ok | 0.22 ms | 0.25 ms | 218x218 | 7.44 MB | ok |
| `avif_12bit` | AVIF | 2.03 MB | 195.03 ms | ok | 255.68 ms | 266.88 ms | 6000x4000 | 305.27 MB | ok |
| `avif_hdr` | AVIF | 2.52 MB | 67.43 ms | ok | 123.59 ms | 136.25 ms | 6000x4000 | 161.55 MB | ok |
| `jxl_std` | JXL | 0.40 MB | 4.28 ms | ok | 13.12 ms | 13.49 ms | 896x1080 | 35.17 MB | ok |
| `jxl_highres` | JXL | 12.76 MB | 444.24 ms | ok | 2710.55 ms | 2751.24 ms | 21057x17915 | 2877.32 MB | ok |
| `heic_std` | HEIC | 4.33 MB | 295.22 ms | ok | 611.50 ms | 618.12 ms | 6000x4500 | 423.53 MB | ok |
| `heic_titan` | HEIC | 105.05 MB | - | error | - | - | - | 19.05 MB | error |
| `svg_d2d` | SVG | 0.01 MB | 2.17 ms | ok | 21.61 ms | 22.04 ms | 2048x2048 | 23.03 MB | ok |
| `svg_heavy` | SVG | 7.54 MB | 374.92 ms | ok | 1809.80 ms | 1822.03 ms | 2048x1365 | 73.62 MB | ok |
| `psd_layered` | PSD | 231.49 MB | 0.11 ms | ok | 26.81 ms | 26.84 ms | 2560x1440 | 31.93 MB | ok |
| `psb_large` | PSB | 102.47 MB | 0.23 ms | ok | 65.97 ms | 66.01 ms | 5184x3456 | 125.43 MB | ok |
| `tif_titan` | TIFF | 189.87 MB | 2.10 ms | ok | 68.18 ms | 69.37 ms | 7680x4320 | 322.34 MB | ok |
| `tif_multipage` | TIFF | 0.18 MB | 4.50 ms | ok | 1.52 ms | 1.60 ms | 1000x700 | 9.86 MB | ok |
| `webp_anim` | WebP | 1.96 MB | 6.55 ms | ok | 6.27 ms | 6.40 ms | 1280x531 | 8.90 MB | ok |
| `pdf_doc` | PDF | 9.87 MB | 18.91 ms | ok | 24.14 ms | 26.33 ms | 1855x2400 | 127.11 MB | ok |

## 4. Continuous Flip Stress Test (70 Images)

- **Status**: `ok` (70 / 70 flips)
- **Single Flip Commit**: Median **29.34 ms**, P95 **516.48 ms**
- **Single Flip Present**: Median **44.46 ms**, P95 **535.93 ms**
- **Steady Private Working Set**: Median **153.02 MB**, Final **252.63 MB**
- **Steady Private Commit**: Median **362.55 MB**, Final **473.98 MB**
- **Peak Working Set**: **559.18 MB**
