# QuickView v7.0 垂直切片路线图与量化验证门禁

> **验证原则**：每个里程碑交付必须是**可独立编译、可运行、过 ASan/UBSan GTest、且通过量化基准门禁的垂直切片**。上一里程碑任意 Exit Criteria 未通过，**严禁进入下一里程碑**。

---

## 1. v6 基线 vs v7 硬性验收门禁总表

| 验收维度 | v6 基线实测 (`bench/v6_baseline.json`) | v7 硬性门禁（必须全部击穿） | 首次打穿里程碑 |
| :--- | ---: | ---: | :--- |
| **`png_tiny` (16×16) 冷启首帧 Present** | `646.11 ms`（P95 `844.04 ms`） | **`< 35.0 ms`**（P95 `< 45.0 ms`） | **M1** |
| **`jpeg_std` (896×1080) 冷启首帧 Present** | `481.70 ms`（P95 `600.05 ms`） | **`< 50.0 ms`**（P95 `< 65.0 ms`） | **M1** |
| **`jxl_highres` (377MP) 首帧 Present / WS** | `3322.82 ms` / `1517.42 MB`（Peak `2935 MB`） | **`< 100.0 ms` / `< 150.0 MB` Private WS** | **M2** |
| **70 张混合连续翻页中位 Present** | `46.49 ms`（P95 `152.00 ms`） | **`< 16.0 ms`**（P95 `< 40.0 ms`） | **M1**（JPEG/PNG 子集）/ **M2**（全内置）/ **M4**（全混合含插件） |
| **70 连翻末态 Private Commit / WS 爬升** | Commit 爬至 `887.38 MB`（WS `375.67 MB`） | **Commit `< 420 MB` 且末态相较中位无持续爬升（斜率 ≤ 0）** | **M1** |
| **Release-LTO 主程序体积（`.exe`）** | `10.80 MiB` (`11,322,880 B`) | **`< 8.50 MiB`**（目标 `6.8~7.6 MiB`） | **M5**（每阶段追踪） |
| **PE 静态导入 DLL 门禁** | 30 个 DLL（含 `d2d1.dll`, `gdiplus.dll`） | **0 `d2d1.dll` / 0 `gdiplus.dll`，静态导入 `<= 6` DLL** | **M0 / M1** |
| **Debug-ASan + UBSan 全量 GTest** | 30 个旧测试集 | **100% 通过且零内存泄漏 / 零 UB** | **M0~M5 持续门禁** |

### 1.1 长期验收制度与“优秀线”量化追踪指标

> **及格线 vs 优秀线**：超越 v6 仅为及格线；v7 性能验收须同步对照贴近裸解码器与硬件物理极限的**优秀线**持续追踪调优。

1. **性能“优秀线”（贴近裸解码 / 物理极限）**：
   - **纯解码（`--bench-decode`）**：零单样本慢于 v6，有效开销 `<= 1.08×` 裸解码库耗时；JPEG/AVIF 交互路径依靠 YUV 多平面零拷贝直传反超裸 BGRA 解码。
   - **冷启附加税（`--bench-first-frame`）**：剥离 OS 进程创建与显示器 VSync 后，应用内附加耗时 `(t_commit - t_main - decode_ms) < 12 ms`。
   - **70 连翻长尾（`--bench-flip`）**：中位 Commit `< 5 ms`，追踪并压低 P95 Present（纯 JPEG/PNG `< 45 ms`，全混合大文件 `< 80 ms`）。
   - **巨图首屏视口封顶**：无论原图 50MP 还是 400MP，首屏预览按视口像素量封顶，力争 `< 80 ms`、峰值 Private WS `< 120 MB`。
2. **正式基准报告落盘制度**：
   - 仅在完整里程碑收官节点（**M2-C / M4 / M5**）生成正式对比报告，统一存盘至 `docs/v7_plan/reports/`，禁止仅留存于临时 scratch 目录。
3. **三大固定定向红队审计关口**：
   - 分别在 **M2-C 完成后（全后端引擎封箱）**、**M3 完成后（UI 与输入封箱）**、**M5 删旧前（全仓与插件 ABI 最终安全）**，新开对话执行 2 遍定向红队审查（第 1 遍聚焦内存/并发/资源泄漏，第 2 遍逐条核对 `docs/v6_audit/01~06.md` 边界契约）。
4. **长期文档三阶段防膨胀落盘关口（不在施工期提前撰写正文，仅在对应里程碑封箱后按源码实态生成）**：
   - **关口 1（M2-C2 后端双遍红队审计完成后）**：生成根目录 `AGENTS.md`（`<= 250` 行，给 AI 的精炼架构宪章）以及 `docs/dev/architecture.md`、`docs/dev/adding_codec.md`。
   - **关口 2（M4 插件生态与 7 插件联调完成后）**：生成 `docs/dev/plugin_qvx_v3.md`（第三方插件 C11 ABI 与 `manifest.json` `contributes` 开发指南）。
   - **关口 3（M5 功能与 UI 冻结、删旧发布前）**：生成 `docs/guide/`（中英文用户帮助文档，从源码结构化提取支持格式/快捷键/设置项防漂移），并将施工期 `docs/v6_audit/`、`docs/v7_plan/` 移入 `docs/archive/`。

---

## 2. 六大垂直切片里程碑规划（M0 → M5）

```mermaid
flowchart LR
    M0["M0: 五层骨架与静态门禁<br/>(CMake DAG + CheckGates)"]
    M1["M1: 极速看图最小闭环<br/>(Frame0 + GPU热接管 + 70连翻)"]
    M2["M2: 全格式/HDR/巨图金字塔<br/>(377MP JXL + YUV + 3D LUT + Archive)"]
    M3["M3: 全套 GPU SDF UI/输入/i18n<br/>(Liquid Glass + DWrite Atlas + IME)"]
    M4["M4: QVX v3 + contributes 插件生态<br/>(0行代码接入 7 大插件)"]
    M5["M5: 进阶工具 + MSIX + 删旧切库<br/>(< 8.5 MiB Release-LTO 收官)"]
    M0 --> M1 --> M2 --> M3 --> M4 --> M5
```

### M0：五层骨架、核心调度基座与防退化门禁（Week 1）

- **目标与范围**：在不动 `QuickView/` 任何一行代码的前提下，建立独立 `src/` 五层 CMake DAG（生成 `QuickView7` 与 `QuickView7Tests` 目标），并落地全自动静态与运行时门禁。
- **核心交付物**：
  - `src/CMakeLists.txt`（严格层级隔离、`-fno-exceptions -fno-rtti`、`/W4 /WX -Wunused-*`、`/DELAYLOAD` 配置、`-O2`/`-Oz` 分层）。
  - `src/core` 基座：`types.h`、`str_util`、`config_store`（纯 `config.json` + `qv_yyjson` 原子写盘，放弃旧 INI 迁移）、`command_bus`（规范字符串命令 ID + 稠密带代槽位）、`memory_governor`（多淘汰器排空栅栏 + Scratch Arena 硬退水）、`job_scheduler`（1+N / 4 车道骨架）、`input_arbiter`、`supported_extensions`。
  - `tools/v7_gates/check_gates.py`：自动检测单 `.cpp <= 600/800` 行、禁用头文件/API、禁 `#include "QuickView/..."`、PE IAT 校验。
- **必过 GTest + ASan/UBSan 用例**：
  - `ConfigStoreTests`：纯 `config.json` 读写与规范字符串命令 ID 双读、几何回读不覆盖（`06#1`）、基准测试禁写回（`06#3`）、跨形态导入隔离（`06#2`）。
  - `CommandBusTests`：`WhenMask` 启用/禁用仲裁、角标裁剪 `>99 -> "99+"`。
  - `InputArbiterTests`：覆盖 `03#1~#9` 全部边界——350ms 浮层关闭防穿透、无焦点首点击禁翻页、0ms/220ms 单双击双轨与迟到双击拦截、4px/6DIP 右键菜单死区、边缘手势轮视觉钳位但真实按下原点判角、失焦原子复位、IME 组字态锁定 `Enter`/`Esc`、Alt 防系统菜单蜂鸣。
  - `MemoryGovernorTests`：超上限触发 85% 水位同步驱逐、Scratch Arena 超 64 MiB 触发 `MEM_DECOMMIT`。
- **Exit Criteria**：`QuickView7Tests` 在 `Debug-ASan` 下 100% 通过；`check_gates.py` 零告警通过。

---

### M1：极速看图最小垂直闭环 —— 首次打穿冷启与连续翻页基准（Week 2~3）

- **目标与范围**：打通 `Frame 0 GDI Blit + 后台核显 D3D11/DComp 原子热接管 + Lane 0/1 解码预取 + JPEG/PNG/WebP/BMP 基础解码 + 单 Pass Uber Canvas Shader（基础采样/旋转/背景）+ `bench_hooks` 接入`，用 **`bench/run_bench.py` 首次真实跑分对比 v6**！
- **核心交付物**：
  - `src/pal_win32` 核心：`win_utf8`、`win_platform`、`win_window`（无边框 HWND + DPI + Frame0 Blit）、`win_dir_watcher`（300ms 防抖）、`process_router`。
  - `src/rhi` 核心：`d3d11_device`（`MINIMUM_POWER` 优先）、`dcomp_presenter`（零闪烁原子接管）、`texture_pool`、`uber_canvas_pass`（`uber_canvas.hlsl` 基础路径）。
  - `src/codecs` 基础：`codec_registry`、`preview_extractor`、`codec_jpeg`（含 YUV 直传 + `1/8` 预览）、`codec_wuffs`（PNG/GIF/BMP）、`exif_parser`。
  - `src/core` 导航：`file_navigator`、`frame_cache`、`viewport_physics`（锚点缩放触边不漂移 + 100% Pixel Snapping + RTS 平移）。
  - `src/app`：`main.cpp`、`boot_pipeline.cpp`、`viewer_session.cpp`、`bench_hooks.cpp`。
- **必过 GTest + ASan/UBSan 用例**：
  - `NavigatorBoundaryTests`：覆盖 `01#2,#3,#5,#17,#18,#19,#20`——延迟水合、云盘脱机占位符拦截、未加引号路径贪婪重组、8.3 短名防碰撞、64 文件 EXIF 熔断、防自写回声。
  - `ViewportPhysicsTests`：覆盖 `01#6,#9,#12,#13,#14,#15`——极端细长图独立轴钳制、小图 `<=16px` 禁自适应缩窗、缩放触边不漂移、100% 像素对齐。
  - `RhiTakeoverTests`：Frame 0 GDI 呈递（含 EXIF 方向与背景/棋盘格）后异步切换 DComp Target 零崩溃、设备丢失恢复，以及非 `WS_EX_NOREDIRECTIONBITMAP` 窗口在 DComp 接管后兼容透明叠加/Win11 Mica 背景。
- **量化门禁（跑 `bench/run_bench.py` 局部套件，记录 `t_frame0_present_ms` 与 `t_gpu_takeover_ms` 双时间戳）**：
  - `png_tiny` 冷启 Present **`< 35 ms`**（v6 为 646.1 ms）。
  - `jpeg_std` 冷启 Present **`< 50 ms`**（v6 为 481.7 ms）。
  - 70 连翻（**JPEG/PNG 子集**）中位 Present **`< 16 ms`**，末态 Private Commit **`< 380 MB`** 且无单调爬升。
  - Release-LTO PE IAT 静态导入 DLL **`<= 5` 个**（**0 `d2d1.dll`**）。

---

### M2：全格式解码矩阵、HDR/3D LUT 色彩管线、巨图金字塔与压缩包 VFS（Week 4~6）

- **目标与范围**：补齐 `v6_audit/02.md` 全部 92+44 格式、动图、压缩包 VFS、完整的单 Pass HDR/GainMap/3D LUT 色彩管线及 **377MP JXL `< 100 ms / < 150 MB WS` 破壁**。
- **核心交付物**：
  - `src/codecs` 全量解码：`codec_jxl`（1:8 DC 基图直出 + 流式行回调 + 区域解）、`codec_avif`（YUV420/444/P010 直传 + GainMap）、`codec_raw`（LibRaw 禁缩略图解拜耳）、`codec_tiff`/`codec_tiff_lzw`、`codec_psd`、`codec_exr_hdr`、`codec_ico_ani`、`codec_stb_eps_tga`、`svg_classifier`、`anim_webp_avif_jxl`、`archive_vfs`（ZIP + Solid RAR）、`simd_pixel_ops`、`color_pipeline`（`lcms2` 33³/65³ 3D LUT + 软打样）。
  - `src/core`：`mip_pyramid`（9 级 512×512 稀疏瓦片调度 + 每帧 ≤8 块上传 + 90% 淘汰）、`raw_pairing`。
  - `src/rhi` 全量着色：`uber_canvas.hlsl`（EASU FSR1.0、Bicubic、ISO 21496-1 GainMap、PQ/HLG/Spline/BT.2390/OKLab 滚降、Tile Indirection 查表）+ `image_analysis_cs.hlsl`（256 桶直方图与色域粗精检）。
  - `src/pal_win32`：`display_color_monitor`、`webview_svg_host`（403 沙箱 + ROI）、`fallback/`（隔离按需加载 `d2d1.dll` PDF 兜底 & `gdiplus.dll` WMF/EMF 差分、`wic_fallback`）、`explorer_cursor`。
- **必过 GTest + ASan/UBSan 用例**：
  - `CodecSecurityAndLimitsTests`：覆盖 `02#1~#10`——64MP/256MiB 缩略图熔断、超大 PNG 128KB 流式不回退全解、TGA/ICO/WBMP 撞字节校验、TIFF 循环 IFD 龟兔判环、EXIF 缩略图 4 道门禁、Gzip 64MB/ANI 1024 帧防炸弹、损坏 ICC 防越界、EXR NaN/Inf 净化。
  - `ArchiveVfsTests`：覆盖 `01#21`——ZIP `..`/盘符穿越拦截、ZIP64 哨兵、Solid RAR 10000 跳步熔断与并发串行锁。
  - `ColorPipelineTests` & `MipPyramidTests`：33³/65³ LUT 精度与恒等旁路、GainMap 维数失配自适应采样、单调瓦片状态机永不将 Ready 降级回 Empty。
- **量化门禁（跑 `bench/run_bench.py` 内置格式全集对标 `bench/v6_baseline.json`）**：
  - **全部内置格式样本解码 100% `ok`**（含静态 SVG `PlutoSVG`/`LunaSVG` 与 `jxl_highres`、`png_titan_2gb` Preview 修复；依赖 `media_ffmpeg`/`decoder_mupdf` 插件的 HEIC/PDF 样本于 M4 挂齐插件后全量验收）。
  - **`jxl_highres` (377MP) 首帧 Present `< 100 ms`，Private WS `< 150 MB`**（v6 为 3322.8ms / 1517.4MB）。
  - **内置格式连续翻页**中位 Present **`< 16 ms`**，末态 Private Commit **`< 420 MB`**（v6 为 46.5ms / 887.4MB）。

---

### M3：全套 GPU SDF 液态玻璃 UI、DirectWrite 图集、IME 与 8 语种 i18n（Week 7~9）

- **目标与范围**：落地完整 GPU SDF 液态玻璃引擎与全部核心 UI 浮层，验证无 `d2d1.lib` 下的视觉还原度、CJK/RTL 排版与 IME 输入闭环。
- **核心交付物**：
  - `src/rhi`：`kawase_blur.hlsl`、`sdf_liquid_glass.hlsl`（Squircle 超椭圆、倒角折射、RGB 色散、菲涅尔高光、蓝噪声、空心阴影）、`glyph_icon_quad.hlsl`、`sdf_ui_batcher`、`glyph_icon_atlas`、`svg_path_rasterizer`。
  - `src/pal_win32`：`win_dwrite_rasterizer`（无 D2D `CreateAlphaTexture`）、`win_ime`（默认解绑、聚焦锚定、组字态渲染）。
  - `src/ui`：`ui_root`、`toolbar_view`、`hud_osd`、`info_panel`（左列紧凑英文缩写，GPS 位于直方图下方可跳转地图）、`compare_hud`、`minimap_view`、`gallery_view`（胶片条↔网格↔详情三态 + `FilmstripPolicy`）、`context_menu_view`（无边框弹出玻璃窗 + Win11 Mica 透传）、`settings_schema` + `settings_view`（重整为 7 大心智分区声明式 `SettingControlDesc[]` + 8 语种实时搜索）、`modal_views`（F1 帮助 + 确认弹窗）、`gesture_wheel_view`、`widgets`、`theme_system`、8 语种 `i18n_strings`。
- **必过 GTest + ASan/UBSan 用例**：
  - `UiLayoutAndPolicyTests`：覆盖 `03#10~#14`——窄窗 `<360×280dp` 胶片条挂起与恢复、工具栏从右向左逐个剔除直至整条隐藏、设置页异步安全延迟重建无 UAF、8 语种字符串完整非空校验与 CJK +1dp 缩放规则。
  - `SdfAtlasTests`：GlyphAtlas 满载 LRU 淘汰防崩溃、24×24 SVG Path 解析与边界裁剪、Theme 明暗强调色对比度钳位。
  - 集成测试：中文 IME 组字态下按 `Esc`/`Enter` 仅消费于输入框，非编辑态按单键零弹窗直接触发命令。
- **量化门禁**：
  - GPU SDF 全部浮层（Toolbar + Info Panel + Gallery 满屏 100 缩略图 + Settings）帧耗时 **`< 2.0 ms`**（1080p 核显）。
  - **UI 打开/关闭后首帧与翻页基准回归变化 `< 2%`**，静态导入表仍为 **0 `d2d1.dll`**。

---

### M4：QVX 新一代通用插件底座与 `manifest.json` `contributes` —— 7 大插件演进接入（Week 10~11）

- **目标与范围**：构建 `PluginRegistry` + `PluginHost` + `PluginUpdater`，实现 `contributes` 自动向 `CommandBus`/Toolbar/菜单/快捷键/InfoPanel 注册；不为旧版 QVX v3.0 历史包袱牺牲新架构表达力，检测到旧版插件时引导更新至新版 ABI，按需挂载 7 大插件与隔离子进程。
- **核心交付物**：
  - `src/core`：`plugin_registry`（首帧后置扫描 + `plugins.cache` 乐观快照，冷启 0 `LoadLibrary`）、`plugin_host`（clean-evolution QVX ABI + 旧版检测更新提示）、`plugin_updater`、`ocr_service`、`ai_action_service`。
  - `src/app`：`worker_decode`、`worker_thumb`、`worker_indexer` 入口。
  - `src/ui`：`tool_overlays`（OCR 划词/QR、AI `A` 键浮层）、并查集相似图分组画廊集成。
  - 7 大插件接入联调：`sr_ncnn_vulkan`、`ocr_ppocr_ncnn`、`indexer_similarity_ncnn`、`decoder_mupdf`、`media_ffmpeg`、`qv_shell_thumb`、`qv_quick_peek`。
- **必过 GTest + ASan/UBSan 用例**：
  - `PluginHostV7Tests`：直接挂载现有 `mock_ocr_plugin` / `mock_indexer_plugin` 及 `contributes` 示例清单（0 行宿主代码接入新命令与图标），验证 `04#1~#21` 全部契约——冷启 0 `LoadLibrary`、畸形 `QVX_DecoderFrame` 越界拦截、`struct_size` 降级兼容、永不热 `FreeLibrary`、2 槽非线程安全租约锁防并发崩库、ZIP/HTTPS 白名单逐跳校验、卸载防穿越。
  - `WorkerProcessTests`：2048 MiB Job Object 强约束、看门狗 4s/6.5s 强杀与 60s 负缓存。
- **量化门禁（挂齐 7 大插件后全量验收）**：
  - 冷启动含 7 个插件清单扫描耗时 **`< 1.5 ms`**（仍 0 次 `LoadLibrary`），`png_tiny`/`jpeg_std` 冷启继续保持 **`< 35 ms / < 50 ms`**。
  - **全量 25 样本解码 100% `ok`**（含 `media_ffmpeg` HEIC / `decoder_mupdf` PDF 与 `heic_titan`）。
  - **70 张全混合格式连续翻页（含插件 HEIC/PDF、24MP 10/12-bit HEIC/AVIF 与 16-bit PNG）**中位 Present **`< 16 ms`**，末态 Private Commit **`< 420 MB`**（v6 为 46.5ms / 887.4MB）。

---

### M5：进阶工具集、MSIX 合规、全量 Release-LTO 收官与删旧切库（Week 12）

- **目标与范围**：补齐对比模式、裁剪、无损旋转、异步导出、星标 XMP 侧车、打印预览、剪贴板、文件关联、自更新、ETW/Debug HUD；完成 MSIX 商店包打包验证（外置轻量化 `qv_mcp.exe` 独立提供 CLI/MCP 能力，0 字节侵入主程序）；执行最终全量 `Release-LTO` 体积与性能回归；**正式删除 `QuickView/` 旧目录并将 `QuickView7` 切为主目标 `QuickView`**。
- **核心交付物**：
  - `src/core` & `src/codecs`：`compare_controller`、`lossless_transform`、`rating_store`、`rating_writer`、`image_exporter`。
  - `src/pal_win32`：`win_clipboard`（禁 `CF_DIBV5` + 3s 延迟渲染）、`win_print_service`、`win_file_assoc`、`win_updater`、`etw_log`。
  - `src/ui`：`export_panel` / `print_preview_view` / 裁剪交互 / F12 Debug HUD。
  - `packaging/msix/` 适配检查（版本号 Revision=0、92 项扩展名对齐、`makepri` 单体 `resources.pri`）。
- **必过 GTest + ASan/UBSan 用例**：
  - `ToolsAndIntegrityTests`：覆盖 `05#1~#11`——只读容器禁覆盖原图、JPEG ≤100MB 无损旋转/边缘裁剪与原子替换、XMP 侧车 600ms 自写回声抑制、导出取消清理 `.tmp`、剪贴板禁 `CF_DIBV5`、打印锁定原图尺寸与窗口隐藏保活。
- **终极验收门禁（不达标严禁删旧目录）**：
  1. `cmake --preset Release-LTO` 零警告通过，`QuickView.exe` 总体积 **`< 8.50 MiB`**。
  2. `tools/v7_gates/check_gates.py` 100% 通过（0 `d2d1.dll`、单 `.cpp <= 800` 行、零禁用头文件/API）。
  3. 全量 `Debug-ASan` `ctest` 100% 通过。
  4. `python bench/run_bench.py --tag v7` 全量 4 个 Suite 全部优于 `bench/v6_baseline.json` 且击穿所有硬指标。
  5. `packaging/msix/build_msix.ps1` 构建与 WACK 合规预检通过。
  6. 确认以上 5 项全绿后，由用户审阅拍板，执行删除 `QuickView/` 旧目录与切换主工程目录树。

---

## 3. 日常开发与验收命令集（备忘）

```powershell
# 1. 日常 Debug-ASan 配置与全量 GTest（含 UBSan/ASan 门禁）
cmake --preset Debug-ASan
cmake --build out/build/Debug-ASan --target QuickView7Tests
ctest --test-dir out/build/Debug-ASan --output-on-failure

# 2. 架构物理隔离与代码规范静态门禁
python tools/v7_gates/check_gates.py --src src --exe out/build/Release-LTO/src/QuickView7.exe

# 3. 终极 Release-LTO 构建与全量基准对比跑分
cmake --preset Release-LTO
cmake --build out/build/Release-LTO --target QuickView7 -j 4
python bench/run_bench.py --exe out/build/Release-LTO/src/QuickView7.exe --tag v7
```
