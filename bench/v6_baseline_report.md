# QuickView v6 Baseline Benchmark Report

- **Generated (Local)**: `2026-12-07T00:03:06`
- **Git**: `bench-v6` @ `fda8b9887ac4`
- **OS**: Windows 10 Home China Dev (Build 29712.1013)
- **CPU**: AMD Ryzen 7 4800H with Radeon Graphics (16 logical cores)
- **RAM**: 15.37 GiB
- **GPU**: Unknown

## 1. Binary Size & PE Sections

- **Target**: `out\build\Release-LTO\QuickView.exe` (`x64`)
- **Total File Size**: **11,322,880 B** (10.80 MiB)

| Section | Virtual Size (B) | Raw Size (B) | Raw Size (KiB) |
| :--- | ---: | ---: | ---: |
| `.text` | 9,515,830 | 9,516,032 | 9293.0 KiB |
| `.rdata` | 1,550,156 | 1,550,336 | 1514.0 KiB |
| `.data` | 1,273,904 | 24,064 | 23.5 KiB |
| `.pdata` | 84,828 | 84,992 | 83.0 KiB |
| `.fptable` | 256 | 512 | 0.5 KiB |
| `.ltfsmap` | 886 | 1,024 | 1.0 KiB |
| `.tls` | 665 | 1,024 | 1.0 KiB |
| `_RDATA` | 1,268 | 1,536 | 1.5 KiB |
| `.rsrc` | 126,312 | 126,464 | 123.5 KiB |
| `.reloc` | 15,408 | 15,872 | 15.5 KiB |

- **Bundled `.qvx` Plugins** (9 files): 96,525,824 B (92.05 MiB)


## 2. Startup-to-First-Frame Present Latency & Memory (Warm: 1 Warmup + 5 Runs)

| Format | Sample ID | Resolution | Commit Median | Commit P95 | Present Median | Present P95 | Decode Median | Private WS | Peak WS | Status |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| PNG | `png_tiny` | 16x16 | 630.17 ms | 829.81 ms | 646.11 ms | 844.04 ms | 0.67 ms | 17.46 MB | 63.86 MB | ok |
| JPEG | `jpeg_std` | 896x1080 | 471.48 ms | 588.23 ms | 481.70 ms | 600.05 ms | 25.89 ms | 25.81 MB | 72.05 MB | ok |
| JPEG | `jpeg_highres` | 7349x4899 | 731.42 ms | 830.90 ms | 739.73 ms | 846.48 ms | 460.52 ms | 194.35 MB | 301.02 MB | ok |
| CR2 | `raw_cr2_50mp` | 8688x5792 | 736.72 ms | 792.27 ms | 754.23 ms | 801.74 ms | 313.05 ms | 246.93 MB | 293.34 MB | ok |
| AVIF | `avif_12bit` | 6000x4000 | 638.05 ms | 663.70 ms | 652.08 ms | 680.37 ms | 304.04 ms | 240.36 MB | 569.35 MB | ok |
| JXL | `jxl_highres` | 21057x17915 | 3305.41 ms | 3459.70 ms | 3322.82 ms | 3467.33 ms | 2846.03 ms | 1517.42 MB | 2935.35 MB | ok |
| HEIC | `heic_std` | 6000x4500 | 650.61 ms | 727.27 ms | 664.16 ms | 747.70 ms | 96.27 ms | 181.68 MB | 238.99 MB | ok |
| SVG | `svg_d2d` | 3401x3401 | 491.88 ms | 507.25 ms | 507.10 ms | 523.66 ms | 0.51 ms | 20.29 MB | 66.31 MB | ok |
| SVG | `svg_heavy` | 6912x4608 | 1706.06 ms | 1933.68 ms | 1718.78 ms | 1950.46 ms | 155.90 ms | 119.37 MB | 211.77 MB | ok |
| PSD | `psd_layered` | 2560x1440 | 477.12 ms | 481.02 ms | 487.22 ms | 494.63 ms | 29.83 ms | 41.16 MB | 98.94 MB | ok |
| TIFF | `tif_titan` | 7680x4320 | 532.93 ms | 581.46 ms | 544.25 ms | 589.00 ms | 30.45 ms | 173.80 MB | 408.99 MB | ok |

## 3. Fixed Corpus Decode Benchmark (25 Samples)

| ID | Format | Size | Preview Median | Preview Status | Full Median | Full P95 | Decoded Dims | Full Peak WS | Full Status |
| :--- | :--- | ---: | ---: | :--- | ---: | ---: | :--- | ---: | :--- |
| `png_tiny` | PNG | 0.00 MB | 0.48 ms | ok | 0.58 ms | 0.62 ms | 16x16 | 14.77 MB | ok |
| `jpeg_std` | JPEG | 0.51 MB | 28.80 ms | ok | 26.68 ms | 27.38 ms | 896x1080 | 24.32 MB | ok |
| `cbz_comic` | CBZ | 233.82 MB | 19.39 ms | ok | 10.80 ms | 10.87 ms | 1920x1920 | 39.42 MB | ok |
| `jpeg_highres` | JPEG | 10.28 MB | 409.78 ms | ok | 455.87 ms | 458.47 ms | 7349x4899 | 266.00 MB | ok |
| `jpeg_titan` | JPEG | 120.00 MB | 1303.86 ms | ok | 2067.66 ms | 2076.28 ms | 21057x17915 | 1574.98 MB | ok |
| `png_tall` | PNG | 7.98 MB | 123.94 ms | ok | 66.68 ms | 68.84 ms | 1469x12627 | 93.98 MB | ok |
| `png_16bit` | PNG | 149.67 MB | 600.97 ms | ok | 556.51 ms | 558.30 ms | 6000x4000 | 351.61 MB | ok |
| `png_titan_2gb` | PNG | 1899.32 MB | 0.43 ms | error | 7861.08 ms | 7892.14 ms | 21057x17915 | 7670.38 MB | ok |
| `raw_nef` | NEF | 16.80 MB | 198.41 ms | ok | 181.62 ms | 189.51 ms | 2844x4284 | 125.32 MB | ok |
| `raw_cr2_50mp` | CR2 | 64.02 MB | 100.37 ms | ok | 154.85 ms | 156.70 ms | 8688x5792 | 218.57 MB | ok |
| `raw_3fr` | 3FR | 21.75 MB | 10.58 ms | ok | 0.50 ms | 0.55 ms | 218x218 | 16.09 MB | ok |
| `avif_12bit` | AVIF | 2.03 MB | 188.85 ms | ok | 286.16 ms | 302.69 ms | 6000x4000 | 543.05 MB | ok |
| `avif_hdr` | AVIF | 2.52 MB | 72.20 ms | ok | 532.08 ms | 570.49 ms | 6000x4000 | 467.59 MB | ok |
| `jxl_std` | JXL | 0.40 MB | 17.74 ms | ok | 15.95 ms | 17.77 ms | 896x1080 | 43.85 MB | ok |
| `jxl_highres` | JXL | 12.76 MB | 7.15 ms | error | 2907.16 ms | 3073.16 ms | 21057x17915 | 2885.19 MB | ok |
| `heic_std` | HEIC | 4.33 MB | 87.26 ms | ok | 72.14 ms | 74.83 ms | 6000x4500 | 200.18 MB | ok |
| `heic_titan` | HEIC | 105.05 MB | 36.22 ms | error | 1971.94 ms | 1998.05 ms | 14557x8418 | 1081.17 MB | ok |
| `svg_d2d` | SVG | 0.01 MB | 13.17 ms | ok | 0.29 ms | 0.31 ms | 3402x3402 | 14.58 MB | ok |
| `svg_heavy` | SVG | 7.54 MB | 487.74 ms | ok | 150.19 ms | 152.78 ms | 6912x4608 | 37.05 MB | ok |
| `psd_layered` | PSD | 231.49 MB | 0.48 ms | ok | 31.91 ms | 32.22 ms | 2560x1440 | 40.40 MB | ok |
| `psb_large` | PSB | 102.47 MB | 0.76 ms | ok | 80.64 ms | 81.59 ms | 5184x3456 | 185.11 MB | ok |
| `tif_titan` | TIFF | 189.87 MB | 11.43 ms | ok | 55.11 ms | 55.86 ms | 7680x4320 | 331.29 MB | ok |
| `tif_multipage` | TIFF | 0.18 MB | 5.21 ms | ok | 3.99 ms | 4.48 ms | 1000x700 | 19.21 MB | ok |
| `webp_anim` | WebP | 1.96 MB | 11.70 ms | ok | 10.73 ms | 11.07 ms | 1280x531 | 24.43 MB | ok |
| `pdf_doc` | PDF | 9.87 MB | 4.69 ms | ok | 41.34 ms | 43.83 ms | 2967x3840 | 105.35 MB | ok |

## 4. Continuous Flip Stress Test (70 Images)

- **Status**: `ok` (70 / 70 flips)
- **Single Flip Commit**: Median **33.93 ms**, P95 **141.81 ms**
- **Single Flip Present**: Median **46.49 ms**, P95 **152.00 ms**
- **Steady Private Working Set**: Median **190.82 MB**, Final **375.67 MB**
- **Steady Private Commit**: Median **524.21 MB**, Final **887.38 MB**
- **Peak Working Set**: **516.29 MB**
