# QuickView v7_m3b1 Baseline Benchmark Report

- **Generated (Local)**: `2026-12-09T22:10:50`
- **Git**: `v7-dev` @ `712d81874a10`
- **OS**: Windows 10 Home China Dev (Build 29716.1013)
- **CPU**: AMD Ryzen 7 4800H with Radeon Graphics (16 logical cores)
- **RAM**: 15.37 GiB
- **GPU**: Unknown

## 1. Binary Size & PE Sections

- **Target**: `out\build\Release-LTO\src\QuickView7.exe` (`x64`)
- **Total File Size**: **7,629,824 B** (7.28 MiB)

| Section | Virtual Size (B) | Raw Size (B) | Raw Size (KiB) |
| :--- | ---: | ---: | ---: |
| `.text` | 6,334,679 | 6,334,976 | 6186.5 KiB |
| `.rdata` | 1,075,724 | 1,076,224 | 1051.0 KiB |
| `.data` | 752,992 | 16,384 | 16.0 KiB |
| `.pdata` | 58,836 | 58,880 | 57.5 KiB |
| `.fptable` | 256 | 512 | 0.5 KiB |
| `.ltfsmap` | 886 | 1,024 | 1.0 KiB |
| `.tls` | 225 | 512 | 0.5 KiB |
| `_RDATA` | 1,268 | 1,536 | 1.5 KiB |
| `.rsrc` | 125,744 | 125,952 | 123.0 KiB |
| `.reloc` | 12,480 | 12,800 | 12.5 KiB |

## 2. Startup-to-First-Frame Present Latency & Memory (Warm: 1 Warmup + 5 Runs)

| Format | Sample ID | Resolution | Commit Median | Commit P95 | Present Median | Present P95 | Decode Median | Private WS | Peak WS | Status |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| PNG | `png_tiny` | 16x16 | 31.12 ms | 41.34 ms | 49.77 ms | 53.85 ms | 0.21 ms | 18.02 MB | 55.05 MB | ok |
| JPEG | `jpeg_std` | 896x1080 | 28.85 ms | 37.00 ms | 41.13 ms | 49.00 ms | 4.40 ms | 23.45 MB | 60.02 MB | ok |
| JPEG | `jpeg_highres` | 7349x4899 | 126.38 ms | 128.43 ms | 136.24 ms | 138.71 ms | 93.86 ms | 32.08 MB | 252.46 MB | ok |
| CR2 | `raw_cr2_50mp` | 8736x5856 | 157.34 ms | 175.15 ms | 170.97 ms | 184.08 ms | 131.60 ms | 32.05 MB | 235.87 MB | ok |
| AVIF | `avif_12bit` | 6000x4000 | 296.71 ms | 304.96 ms | 301.96 ms | 315.96 ms | 272.24 ms | 32.21 MB | 537.39 MB | ok |
| JXL | `jxl_highres` | 21057x17915 | 480.28 ms | 492.20 ms | 493.28 ms | 501.37 ms | 455.74 ms | 87.51 MB | 278.82 MB | ok |
| HEIC | `heic_std` | 6000x4500 | 926.14 ms | 938.58 ms | 931.18 ms | 948.94 ms | 874.71 ms | 236.66 MB | 466.64 MB | ok |
| SVG | `svg_d2d` | 3402x3402 | 53.33 ms | 55.28 ms | 69.76 ms | 71.51 ms | 8.72 ms | 24.04 MB | 61.10 MB | ok |
| SVG | `svg_heavy` | 6912x4608 | 822.58 ms | 832.40 ms | 828.40 ms | 844.20 ms | 771.71 ms | 57.63 MB | 94.85 MB | ok |
| PSD | `psd_layered` | 2560x1440 | 79.13 ms | 79.45 ms | 88.18 ms | 90.39 ms | 30.93 ms | 45.09 MB | 81.95 MB | ok |
| TIFF | `tif_titan` | 7680x4320 | 130.34 ms | 145.82 ms | 137.42 ms | 152.50 ms | 103.67 ms | 32.05 MB | 328.02 MB | ok |

## 3. Fixed Corpus Decode Benchmark (25 Samples)

| ID | Format | Size | Preview Median | Preview Status | Full Median | Full P95 | Decoded Dims | Full Peak WS | Full Status |
| :--- | :--- | ---: | ---: | :--- | ---: | ---: | :--- | ---: | :--- |
| `png_tiny` | PNG | 0.00 MB | 0.00 ms | ok | 0.00 ms | 0.01 ms | 16x16 | 6.03 MB | ok |
| `jpeg_std` | JPEG | 0.51 MB | 23.80 ms | ok | 24.16 ms | 24.83 ms | 896x1080 | 14.75 MB | ok |
| `cbz_comic` | CBZ | 233.82 MB | 1.32 ms | ok | 1.40 ms | 1.40 ms | 800x600 | 7.81 MB | ok |
| `jpeg_highres` | JPEG | 10.28 MB | 400.34 ms | ok | 415.16 ms | 420.97 ms | 7349x4899 | 171.36 MB | ok |
| `jpeg_titan` | JPEG | 120.00 MB | 1208.69 ms | ok | 1870.83 ms | 1874.40 ms | 21057x17915 | 1206.24 MB | ok |
| `png_tall` | PNG | 7.98 MB | 81.34 ms | ok | 47.35 ms | 49.25 ms | 1469x12627 | 87.32 MB | ok |
| `png_16bit` | PNG | 149.67 MB | 507.68 ms | ok | 509.98 ms | 511.06 ms | 6000x4000 | 271.09 MB | ok |
| `png_titan_2gb` | PNG | 1899.32 MB | - | budget_capped | - | - | - | 13.25 MB | budget_capped |
| `raw_nef` | NEF | 16.80 MB | 134.68 ms | ok | 131.42 ms | 131.77 ms | 2844x4284 | 73.20 MB | ok |
| `raw_cr2_50mp` | CR2 | 64.02 MB | 62.65 ms | ok | 135.47 ms | 136.45 ms | 8688x5792 | 215.73 MB | ok |
| `raw_3fr` | 3FR | 21.75 MB | 0.20 ms | ok | 0.23 ms | 0.26 ms | 218x218 | 7.46 MB | ok |
| `avif_12bit` | AVIF | 2.03 MB | 189.14 ms | ok | 250.04 ms | 253.13 ms | 6000x4000 | 305.23 MB | ok |
| `avif_hdr` | AVIF | 2.52 MB | 67.00 ms | ok | 122.14 ms | 123.05 ms | 6000x4000 | 161.32 MB | ok |
| `jxl_std` | JXL | 0.40 MB | 4.20 ms | ok | 12.89 ms | 13.45 ms | 896x1080 | 35.10 MB | ok |
| `jxl_highres` | JXL | 12.76 MB | 443.35 ms | ok | 2737.98 ms | 2757.51 ms | 21057x17915 | 2877.60 MB | ok |
| `heic_std` | HEIC | 4.33 MB | 311.47 ms | ok | 601.61 ms | 611.92 ms | 6000x4500 | 404.94 MB | ok |
| `heic_titan` | HEIC | 105.05 MB | - | error | - | - | - | 18.97 MB | error |
| `svg_d2d` | SVG | 0.01 MB | 2.12 ms | ok | 21.62 ms | 22.17 ms | 2048x2048 | 23.12 MB | ok |
| `svg_heavy` | SVG | 7.54 MB | 378.40 ms | ok | 1817.76 ms | 1819.79 ms | 2048x1365 | 73.55 MB | ok |
| `psd_layered` | PSD | 231.49 MB | 0.08 ms | ok | 27.40 ms | 28.09 ms | 2560x1440 | 31.88 MB | ok |
| `psb_large` | PSB | 102.47 MB | 0.12 ms | ok | 66.72 ms | 67.76 ms | 5184x3456 | 125.48 MB | ok |
| `tif_titan` | TIFF | 189.87 MB | 2.19 ms | ok | 71.16 ms | 73.09 ms | 7680x4320 | 322.31 MB | ok |
| `tif_multipage` | TIFF | 0.18 MB | 4.57 ms | ok | 1.45 ms | 1.61 ms | 1000x700 | 9.76 MB | ok |
| `webp_anim` | WebP | 1.96 MB | 6.47 ms | ok | 6.57 ms | 6.64 ms | 1280x531 | 8.89 MB | ok |
| `pdf_doc` | PDF | 9.87 MB | 19.64 ms | ok | 24.02 ms | 26.85 ms | 1855x2400 | 127.36 MB | ok |

## 4. Continuous Flip Stress Test (70 Images)

- **Status**: `ok` (70 / 70 flips)
- **Single Flip Commit**: Median **21.58 ms**, P95 **507.37 ms**
- **Single Flip Present**: Median **28.91 ms**, P95 **517.51 ms**
- **Steady Private Working Set**: Median **165.74 MB**, Final **231.83 MB**
- **Steady Private Commit**: Median **363.47 MB**, Final **446.46 MB**
- **Peak Working Set**: **542.43 MB**
