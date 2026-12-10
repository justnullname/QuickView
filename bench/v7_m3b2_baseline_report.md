# QuickView v7_m3b2 Baseline Benchmark Report

- **Generated (Local)**: `2026-12-10T13:10:30`
- **Git**: `v7-dev` @ `e84a8354ced5`
- **OS**: Windows 10 Home China Dev (Build 29716.1013)
- **CPU**: AMD Ryzen 7 4800H with Radeon Graphics (16 logical cores)
- **RAM**: 15.37 GiB
- **GPU**: Unknown

## 1. Binary Size & PE Sections

- **Target**: `out\build\Release-LTO\src\QuickView7.exe` (`x64`)
- **Total File Size**: **7,784,448 B** (7.42 MiB)

| Section | Virtual Size (B) | Raw Size (B) | Raw Size (KiB) |
| :--- | ---: | ---: | ---: |
| `.text` | 6,404,551 | 6,404,608 | 6254.5 KiB |
| `.rdata` | 1,159,772 | 1,160,192 | 1133.0 KiB |
| `.data` | 752,992 | 16,384 | 16.0 KiB |
| `.pdata` | 59,808 | 59,904 | 58.5 KiB |
| `.fptable` | 256 | 512 | 0.5 KiB |
| `.ltfsmap` | 886 | 1,024 | 1.0 KiB |
| `.tls` | 225 | 512 | 0.5 KiB |
| `_RDATA` | 1,268 | 1,536 | 1.5 KiB |
| `.rsrc` | 125,744 | 125,952 | 123.0 KiB |
| `.reloc` | 12,500 | 12,800 | 12.5 KiB |

## 2. Startup-to-First-Frame Present Latency & Memory (Warm: 1 Warmup + 5 Runs)

| Format | Sample ID | Resolution | Commit Median | Commit P95 | Present Median | Present P95 | Decode Median | Private WS | Peak WS | Status |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| PNG | `png_tiny` | 16x16 | 32.00 ms | 39.06 ms | 46.22 ms | 50.98 ms | 0.15 ms | 18.01 MB | 54.99 MB | ok |
| JPEG | `jpeg_std` | 896x1080 | 28.90 ms | 29.62 ms | 35.99 ms | 46.01 ms | 4.77 ms | 23.68 MB | 60.23 MB | ok |
| JPEG | `jpeg_highres` | 7349x4899 | 124.22 ms | 131.45 ms | 138.28 ms | 142.09 ms | 93.42 ms | 31.95 MB | 252.31 MB | ok |
| CR2 | `raw_cr2_50mp` | 8736x5856 | 156.35 ms | 157.44 ms | 170.34 ms | 171.18 ms | 130.75 ms | 31.96 MB | 235.89 MB | ok |
| AVIF | `avif_12bit` | 6000x4000 | 304.62 ms | 318.87 ms | 320.23 ms | 331.41 ms | 279.10 ms | 32.57 MB | 537.23 MB | ok |
| JXL | `jxl_highres` | 21057x17915 | 522.37 ms | 532.30 ms | 535.10 ms | 546.60 ms | 500.15 ms | 87.95 MB | 279.00 MB | ok |
| HEIC | `heic_std` | 6000x4500 | 936.93 ms | 950.09 ms | 944.90 ms | 963.01 ms | 884.65 ms | 236.53 MB | 467.23 MB | ok |
| SVG | `svg_d2d` | 3402x3402 | 53.28 ms | 60.66 ms | 67.51 ms | 72.86 ms | 8.85 ms | 24.17 MB | 61.38 MB | ok |
| SVG | `svg_heavy` | 6912x4608 | 843.03 ms | 859.62 ms | 860.60 ms | 873.80 ms | 792.97 ms | 57.80 MB | 95.19 MB | ok |
| PSD | `psd_layered` | 2560x1440 | 79.25 ms | 80.91 ms | 88.20 ms | 88.83 ms | 33.75 ms | 45.37 MB | 82.30 MB | ok |
| TIFF | `tif_titan` | 7680x4320 | 123.18 ms | 129.34 ms | 134.52 ms | 149.87 ms | 95.03 ms | 32.11 MB | 326.26 MB | ok |

## 3. Fixed Corpus Decode Benchmark (25 Samples)

| ID | Format | Size | Preview Median | Preview Status | Full Median | Full P95 | Decoded Dims | Full Peak WS | Full Status |
| :--- | :--- | ---: | ---: | :--- | ---: | ---: | :--- | ---: | :--- |
| `png_tiny` | PNG | 0.00 MB | 0.00 ms | ok | 0.00 ms | 0.01 ms | 16x16 | 5.96 MB | ok |
| `jpeg_std` | JPEG | 0.51 MB | 23.28 ms | ok | 23.60 ms | 24.10 ms | 896x1080 | 14.70 MB | ok |
| `cbz_comic` | CBZ | 233.82 MB | 1.29 ms | ok | 1.67 ms | 1.68 ms | 800x600 | 7.76 MB | ok |
| `jpeg_highres` | JPEG | 10.28 MB | 401.56 ms | ok | 419.13 ms | 444.97 ms | 7349x4899 | 171.38 MB | ok |
| `jpeg_titan` | JPEG | 120.00 MB | 1227.03 ms | ok | 1833.98 ms | 1841.75 ms | 21057x17915 | 1206.19 MB | ok |
| `png_tall` | PNG | 7.98 MB | 80.29 ms | ok | 48.41 ms | 48.94 ms | 1469x12627 | 87.29 MB | ok |
| `png_16bit` | PNG | 149.67 MB | 513.73 ms | ok | 510.24 ms | 512.03 ms | 6000x4000 | 271.06 MB | ok |
| `png_titan_2gb` | PNG | 1899.32 MB | - | budget_capped | - | - | - | 13.17 MB | budget_capped |
| `raw_nef` | NEF | 16.80 MB | 138.62 ms | ok | 132.03 ms | 134.44 ms | 2844x4284 | 73.18 MB | ok |
| `raw_cr2_50mp` | CR2 | 64.02 MB | 62.54 ms | ok | 129.95 ms | 133.68 ms | 8688x5792 | 215.71 MB | ok |
| `raw_3fr` | 3FR | 21.75 MB | 0.27 ms | ok | 0.29 ms | 0.30 ms | 218x218 | 7.47 MB | ok |
| `avif_12bit` | AVIF | 2.03 MB | 226.94 ms | ok | 289.27 ms | 293.38 ms | 6000x4000 | 305.02 MB | ok |
| `avif_hdr` | AVIF | 2.52 MB | 69.03 ms | ok | 125.56 ms | 127.14 ms | 6000x4000 | 161.43 MB | ok |
| `jxl_std` | JXL | 0.40 MB | 4.83 ms | ok | 15.37 ms | 17.54 ms | 896x1080 | 35.28 MB | ok |
| `jxl_highres` | JXL | 12.76 MB | 499.44 ms | ok | 2777.00 ms | 2906.49 ms | 21057x17915 | 2877.40 MB | ok |
| `heic_std` | HEIC | 4.33 MB | 308.26 ms | ok | 709.42 ms | 725.28 ms | 6000x4500 | 410.00 MB | ok |
| `heic_titan` | HEIC | 105.05 MB | - | error | - | - | - | 18.90 MB | error |
| `svg_d2d` | SVG | 0.01 MB | 2.62 ms | ok | 22.14 ms | 22.56 ms | 2048x2048 | 23.09 MB | ok |
| `svg_heavy` | SVG | 7.54 MB | 390.81 ms | ok | 1911.16 ms | 2004.03 ms | 2048x1365 | 73.39 MB | ok |
| `psd_layered` | PSD | 231.49 MB | 0.15 ms | ok | 35.25 ms | 35.94 ms | 2560x1440 | 31.89 MB | ok |
| `psb_large` | PSB | 102.47 MB | 0.17 ms | ok | 65.87 ms | 66.47 ms | 5184x3456 | 125.43 MB | ok |
| `tif_titan` | TIFF | 189.87 MB | 2.73 ms | ok | 68.79 ms | 69.59 ms | 7680x4320 | 322.28 MB | ok |
| `tif_multipage` | TIFF | 0.18 MB | 5.01 ms | ok | 1.65 ms | 1.81 ms | 1000x700 | 9.91 MB | ok |
| `webp_anim` | WebP | 1.96 MB | 6.44 ms | ok | 6.91 ms | 7.47 ms | 1280x531 | 8.84 MB | ok |
| `pdf_doc` | PDF | 9.87 MB | 18.41 ms | ok | 22.47 ms | 24.25 ms | 1855x2400 | 126.74 MB | ok |

## 4. Continuous Flip Stress Test (70 Images)

- **Status**: `ok` (70 / 70 flips)
- **Single Flip Commit**: Median **21.27 ms**, P95 **570.23 ms**
- **Single Flip Present**: Median **28.73 ms**, P95 **578.36 ms**
- **Steady Private Working Set**: Median **167.48 MB**, Final **238.32 MB**
- **Steady Private Commit**: Median **373.03 MB**, Final **448.68 MB**
- **Peak Working Set**: **558.93 MB**
