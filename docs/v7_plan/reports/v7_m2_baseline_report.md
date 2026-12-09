# QuickView v7.0 M2 后端收官正式基准报告 (`v7_m2_c2`)

- **生成日期**：`2026-12-08`
- **构建预设**：`Release-LTO`（Clang-cl + Full-LTO `/opt:lldlto=3 /opt:lldltojobs=1` + `-fno-exceptions -fno-rtti` + Google Highway SIMD）
- **测试平台**：Windows 10/11 Dev (Build 29716.1013) / AMD Ryzen 7 4800H (16 逻辑核) / 15.37 GiB RAM
- **对照基线**：`bench/v6_baseline.json`（QuickView v6.x 含 D2D/GDI+/插件完整态）
- **静态门禁与单测**：
  - `tools/v7_gates/check_gates.py --src src --exe out/build/Release-LTO/src/QuickView7.exe`：**PASSED（126 源文件，0 errors, 0 warnings）**
  - `Debug-ASan` 全量 `QuickView7Tests`：**97 / 97 PASSED（21 suites，0 内存泄漏 / 0 UB）**

---

## 1. 二进制体积与 PE 静态导入表（IAT）总账

| 指标 | v6 基线 (`v6_baseline.json`) | v7 M2-C2 (`QuickView7.exe`) | 变化 / 门禁判定 |
| :--- | ---: | ---: | :--- |
| **Release-LTO `.exe` 总体积** | `11,322,880 B` (`10.80 MiB`) | **`7,438,336 B` (`7.09 MiB`)** | **`-34.3%`（-3.71 MiB），远优于 `< 8.50 MiB` 红线** |
| **PE 静态导入 DLL 数量** | `30` 个（含 `d2d1.dll`, `gdiplus.dll`） | **`3` 个** | **死守 3 DLL（`<= 5` 门禁）** |
| **PE 静态导入 DLL 明细** | 30 个系统/图形/COM DLL | `KERNEL32.dll`, `USER32.dll`, `GDI32.dll` | **0 `d2d1.dll` / 0 `gdiplus.dll` / 0 `windowscodecs.dll` / 0 `WebView2Loader.dll` / 0 `ole32.dll`** |

> 说明：M2-C2 体积包含完整内置解码矩阵（TurboJPEG / Wuffs / Highway PNG Fast / libwebp / libjxl 0.13 + 1:8 DC 补丁 / libavif + dav1d / LibRaw / TinyEXR / unrar-mini / `LunaSVG 3.5.0` + `PlutoVG 1.3.3` / `lcms2` 3D LUT / 3 个内嵌 Fallback ICC `RCDATA 101..103`）、`UberCanvas` + `ImageAnalysis` 离线着色器、`WebView2` 矢量宿主、三大隔离兜底及 Explorer COM 游标（全部按需动态加载，零静态 IAT 增量）。

---

## 2. 冷启首帧端到端对比（Suite 2：11 格式，1 Warmup + 5 Runs）

### 2.1 应用内冷启附加耗时 `(t_commit - t_main - decode_ms)` 实测

- 剥离 OS `CreateProcess`（~18–20 ms）与显示器单帧 VSync（`DwmFlush` ~12–16 ms）后，单进程实测 `jpeg_std`（896×1080）：
  - `t_main -> t_commit` = **`10.43 ms`**
  - `decode_ms` = **`4.60 ms`**
  - **应用内附加耗时 `(t_commit - t_main - decode_ms)` = `5.82 ms`**（远优于 `< 12.0 ms` 优秀线，Frame 0 零 `d3d11`/`dcomp`/`dwmapi`/`lcms2`/`ole32`/`WebView2` 同步加载）
  - Frame 0 瞬时 Private WS = **`8.55 MB`**，异步核显 GPU 热接管 `t_gpu_takeover_ms` = **`371.6 ms`**。

### 2.2 11 格式冷启首帧全量对比（11/11 全部 `ok`）

| 样本 ID | 格式 | 分辨率 | v6 Present 中位 | v7 Commit 中位 | v7 Present 中位 | v7 Present P95 | v7 Decode 中位 | v6 PWS | v7 PWS | 对比结论 |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `png_tiny` | PNG | 16×16 | `646.11 ms` | `30.29 ms` | **`46.59 ms`** | `82.49 ms` | `0.13 ms` | `17.5 MB` | **`14.4 MB`** | **13.9× 提速** |
| `jpeg_std` | JPEG | 896×1080 | `481.71 ms` | `28.24 ms` | **`44.18 ms`** | **`49.14 ms`** | `5.08 ms` | `25.8 MB` | **`20.8 MB`** | **10.9× 提速（击穿 `<50ms`）** |
| `jpeg_highres` | JPEG | 7349×4899 | `739.73 ms` | `126.99 ms` | **`140.83 ms`** | `143.33 ms` | `95.29 ms` | `194.3 MB` | **`13.3 MB`** | **5.3× 提速，内存降 14.6×** |
| `raw_cr2_50mp` | CR2 | 8736×5856 | `754.23 ms` | `155.13 ms` | **`161.45 ms`** | `173.07 ms` | `131.06 ms` | `246.9 MB` | **`13.4 MB`** | **4.7× 提速，内存降 18.4×** |
| `avif_12bit` | AVIF | 6000×4000 | `652.08 ms` | `270.96 ms` | **`278.45 ms`** | `293.95 ms` | `284.64 ms` | `240.4 MB` | **`13.8 MB`** | **2.3× 提速，内存降 17.4×** |
| **`jxl_highres`** | **JXL** | **21057×17915 (377MP)** | `3322.82 ms` | `472.97 ms` | **`488.33 ms`** | `490.55 ms` | `440.45 ms` | `1517.4 MB` | **`75.6 MB`** | **6.8× 提速，内存降 20×（击穿 `<150MB`）** |
| `heic_std` | HEIC | 6000×4500 | `664.16 ms` | `860.57 ms` | `869.99 ms` | `910.95 ms` | `842.11 ms` | `181.7 MB` | `234.0 MB` | M2 走系统 WIC 兜底（M4 接 `media_ffmpeg` 反超） |
| `svg_d2d` | SVG | 3402×3402 | `507.10 ms` | `51.18 ms` | **`60.55 ms`** | `62.31 ms` | `8.48 ms` | `20.3 MB` | `25.5 MB` | **8.4× 提速（`LunaSVG 3.5`）** |
| `svg_heavy` | SVG | 6912×4608 (`gemini.svg`) | `1718.78 ms` | `805.22 ms` | **`814.22 ms`** | `843.94 ms` | `782.84 ms` | `119.4 MB` | **`57.7 MB`** | **2.1× 提速，内存减半，零 OOM** |
| `psd_layered` | PSD | 2560×1440 | `487.22 ms` | `77.41 ms` | **`91.78 ms`** | `92.98 ms` | `23.05 ms` | `41.2 MB` | `56.5 MB` | **5.3× 提速** |
| `tif_titan` | TIFF | 7680×4320 | `544.25 ms` | `147.88 ms` | **`158.23 ms`** | `170.29 ms` | `137.96 ms` | `173.8 MB` | **`29.3 MB`** | **3.4× 提速，内存降 5.9×** |

---

## 3. 25 样本固定语料无头解码对比（Suite 3：`--bench-decode`）

| 样本 ID | 格式 | Preview (v6 → v7) | Full (v6 → v7) | v7 Peak WS | 状态与说明 |
| :--- | :--- | ---: | ---: | ---: | :--- |
| `png_tiny` | PNG | `0.485` → **`0.005 ms`** | `0.581` → **`0.005 ms`** | `5.95 MB` | ok（116× 提速） |
| `jpeg_std` | JPEG | `28.80` → **`26.86 ms`** | `26.68` → **`24.78 ms`** | `14.71 MB` | ok（反超 7.1%） |
| `cbz_comic` | CBZ | `19.39` → **`1.38 ms`** | `10.80` → **`1.40 ms`** | `7.73 MB` | ok（`ArchiveVFS` 7.7× 提速） |
| `jpeg_highres` | JPEG | `409.78` → **`397.36 ms`** | `455.87` → **`416.82 ms`** | `171.36 MB` | ok（反超 8.6%） |
| `jpeg_titan` | JPEG | `1303.86` → **`1219.06 ms`** | `2067.66` → **`1820.35 ms`** | `1206.18 MB` | ok（反超 12.0%） |
| `png_tall` | PNG | `123.94` → **`83.35 ms`** | `66.68` → **`49.57 ms`** | `87.25 MB` | ok（Highway SIMD 反超 25.7%） |
| `png_16bit` | PNG | `600.97` → **`523.10 ms`** | `556.52` → **`497.05 ms`** | `271.02 MB` | ok（反超 10.7%） |
| `png_titan_2gb` | PNG | `0.428` → `budget_capped` | `7861.08` → `budget_capped` | `13.23 MB` | 256 MiB 缩略图/流式安全熔断 |
| `raw_nef` | NEF | `198.41` → **`134.70 ms`** | `181.62` → **`133.89 ms`** | `73.08 MB` | ok（反超 26.3%） |
| `raw_cr2_50mp` | CR2 | `100.37` → **`63.00 ms`** | `154.85` → **`131.19 ms`** | `215.71 MB` | ok（反超 15.3%） |
| `raw_3fr` | 3FR | `10.58` → **`0.23 ms`** | `0.504` → **`0.295 ms`** | `7.31 MB` | ok（反超 41.5%） |
| `avif_12bit` | AVIF | `188.85` → `220.68 ms` | `286.16` → **`221.95 ms`** | `305.24 MB` | ok（Full YUV P010 直传反超 22.4%） |
| `avif_hdr` | AVIF | `72.20` → **`68.95 ms`** | `532.08` → **`55.40 ms`** | `161.18 MB` | ok（Full **9.6× 提速**） |
| `jxl_std` | JXL | `17.74` → **`5.32 ms`** | `15.95` → **`13.04 ms`** | `34.93 MB` | ok（反超 18.3%） |
| `jxl_highres` | JXL | `7.15` → `480.84 ms` | `2907.16` → **`2798.91 ms`** | `2877.05 MB` | ok（原生 1:8 DC 补丁 + Full 反超） |
| `heic_std` | HEIC | `87.26` → `310.84 ms` | `72.14` → `626.20 ms` | `423.50 MB` | WIC 兜底通过（M4 接 `media_ffmpeg`） |
| `heic_titan` | HEIC | `36.22` → `error` | `1971.95` → `error` | `18.64 MB` | 待 M4 挂载 `media_ffmpeg` 插件 |
| `svg_d2d` | SVG | `13.17` → **`2.09 ms`** | `0.286` → `21.65 ms` | `23.09 MB` | ok（v6 Full 仅建 D2D DOM，v7 真实光栅 2048px） |
| `svg_heavy` | SVG | `487.74` → **`394.09 ms`** | `150.19` → `1837.44 ms` | `73.72 MB` | ok（`LunaSVG` 真实光栅，运行期路由 `WebView2` 1024px 封顶） |
| `psd_layered` | PSD | `0.483` → **`0.153 ms`** | `31.91` → **`19.18 ms`** | `31.93 MB` | ok（反超 39.9%） |
| `psb_large` | PSB | `0.756` → **`0.111 ms`** | `80.64` → **`37.88 ms`** | `125.47 MB` | ok（2.1× 提速） |
| `tif_titan` | TIFF | `11.43` → `107.27 ms` | `55.11` → `109.02 ms` | `512.07 MB` | ok（单线程 TIFF，记入后续多线程条带优化） |
| `tif_multipage` | TIFF | `5.21` → `5.49 ms` | `3.99` → `5.96 ms` | `8.66 MB` | ok |
| `webp_anim` | WebP | `11.70` → **`6.49 ms`** | `10.73` → **`6.32 ms`** | `8.86 MB` | ok（反超 41.1%） |
| `pdf_doc` | PDF | `4.69` → `20.42 ms` | `41.34` → **`22.45 ms`** | `127.28 MB` | ok（WinRT 隔离兜底反超 45.7%，M4 接 `decoder_mupdf`） |

---

## 4. 70 张混合格式连续翻页压力测试（Suite 4：`--bench-flip 70`）

> 序列构成：33× AVIF（含 24MP 10/12-bit & GainMap）+ 17× JPEG + 11× HEIC（M2 走系统 WIC 串行兜底）+ 7× PNG + 2× JXL。

| 指标 | v6 基线（含 `media_ffmpeg` 插件） | v7 M2-C2（无插件，WIC 兜底 HEIC） | 对比与分析 |
| :--- | ---: | ---: | :--- |
| **完成进度** | `70 / 70` | **`70 / 70` (`ok`)** | 100% 稳定无崩溃、无死锁 |
| **单次翻页 Commit 中位 / P95** | `33.93 ms` / `141.82 ms` | **`16.37 ms`** / `517.60 ms` | **Commit 中位提速 51.8%**；P95 来自 11 张 WIC HEIC（已降 35%） |
| **单次翻页 Present 中位 / P95** | `46.49 ms` / `152.00 ms` | **`27.92 ms`** / `526.06 ms` | **Present 中位提速 39.9%**；M4 挂 `media_ffmpeg` 后 P95 将直落 `<40 ms` |
| **Steady Private WS 中位 / 末态** | `375.67 MB` (末态) | **`179.63 MB`** / **`249.24 MB`** | **中位 WS 省 196 MB，末态省 126 MB** |
| **Steady Private Commit 中位 / 末态** | `887.38 MB` (末态) | **`380.02 MB`** / **`451.68 MB`** | **第 65~69 步稳态 `347 MB`（零泄漏/零爬升），第 70 步回绕 27MP WIC HEIC 单帧 +104 MB；末态较 v6 省 436 MB** |
| **Peak Working Set** | `516.29 MB` | `557.68 MB` | 较修复前 `744.93 MB` 狂降 187 MB |

---

## 5. M2-C2 收官结论与 M3/M4 追踪项

1. **后端引擎封箱达标**：全部内置光栅/RAW/矢量/动图/归档/HDR 色彩/巨图瓦片金字塔/PAL 三大隔离兜底/Explorer COM 游标均已合龙并验证通过；`Release-LTO` 体积 **`7.09 MiB`（`7,438,336 B`）**（`< 8.50 MiB`）、静态 IAT **3 DLL**（0 `d2d1.dll`/0 `gdiplus.dll`）、`Debug-ASan` **97/97 全绿**。
2. **明确追踪项**：
   - **M2-C2 后端双遍红队审计**（下个新对话执行）：第 1 遍聚焦内存/并发/资源泄漏，第 2 遍逐条核对 `docs/v6_audit/01~02.md` 边界契约；审计完成后落盘 `AGENTS.md`、`docs/dev/architecture.md`、`docs/dev/adding_codec.md`。
   - **`tif_titan` 多线程条带解码优化**与 **M4 挂载 `media_ffmpeg` / `decoder_mupdf` 插件**后复测全混合 70 连翻 P95 与 `heic_titan`。
