# QuickView v7.0 现场代码全量处置映射与防污染规范

> **盘点范围**：`QuickView/` 目录下全部 **212 个源码与资产文件**（合计 **189,604 行**，已排除 `.vs/` 索引缓存与 `.brain/` 临时脚本）。  
> **参考契约**：所有“净身移植”与“彻底重写”必须严格兑现 `docs/v6_audit/01~06.md` 列出的全部《功能契约》与《血泪边界契约》。

---

## 1. 全量处置总览统计

| 处置类别 | 文件数 | 占总文件数 | 代码总行数 | 核心处置原则 |
| :--- | ---: | ---: | ---: | :--- |
| **【原样复用】** (`REUSE`) | 21 | 9.9% | 4,268 | 纯 C/C++ 无平台污染的 ABI 头文件、ICC 资源、轻量单功能解码核与算法头（经检查无 `windows.h` / `d2d1` 耦合，直接引入或仅改 include 路径）。 |
| **【净身移植】** (`CLEAN_PORT`) | 117 | 55.2% | 66,789 | 含有高价值成熟算法与血泪边界（如 MiniTiff、Wuffs、ArchiveVFS、RatingWriter、LosslessTransform、DisplayColorInfo、FileNavigator、PluginHost 等），**剥离 `pch.h` / `d2d1` / `std::wstring` / `g_config` 全局耦合**，按单一职责拆分（每 `.cpp <= 600` 行）并改写为纯 UTF-8 + `std::expected` 接口。 |
| **【彻底重写】** (`REWRITE`) | 62 | 29.2% | 108,419 | `main.cpp`（27k 行）、`ImageLoader.cpp`（19k 行）、`SettingsOverlay.cpp`（13k 行）、`UIRenderer.cpp`（7k 行）、`RenderEngine`/`CompositionEngine`/`GeekGlass`/`Toolbar`/`GalleryOverlay` 等高度耦合 D2D/全局状态的模块，基于契约在新架构下彻底重写。 |
| **【废弃删除】** (`DELETE`) | 12 | 5.7% | 10,128 | 旧工程文件（`pch.h`, `pch.cpp`, `targetver.h`, `QuickView.vcxproj.user`）、`CompiledComputeShaders.h`、D2D 遗留接口（`IController.h`）、`CoroutineTypes.h` 及一次性修复 Python 脚本，M5 收官时随 `QuickView/` 一并删除。 |
| **总计** | **212** | **100.0%** | **189,604** | **100% 覆盖现场全部文件，零遗漏** |

---

## 2. 逐文件全量处置映射表（212 个文件）

### 2.1 核心入口、全局上下文与配置（14 个文件）

| 旧文件路径 (`QuickView/...`) | 行数 | 旧污染标签 | 处置分类 | v7 目标归属 | 剥离依赖与保留/重构要点 |
| :--- | ---: | :--- | :--- | :--- | :--- |
| `main.cpp` | 27,333 | `D2D,DW,D3D,WV2,GDIP,STDFN,MBWC,WIC` | **彻底重写** | 拆解至 `qv_app/*`、`qv_pal_win32/*`、`qv_core/*` | 彻底消灭上帝文件与 60+ `extern` 全局态；入口/消息泵/命令行/窗口生命周期/命令分发各自独立成 `< 450` 行模块。 |
| `AppContext.h` / `AppContext.cpp` | 355 / 41 | `WIN,D2D` | **彻底重写** | `qv_core/app_state.h`, `qv_core/window_state.h` | 剥离 `HWND` / `ID2D1*`；按多窗口实例 `WindowState` + 全局 `AppServices` 分离。 |
| `EditState.h` | 2,400 | `D2D` | **彻底重写** | 拆分为 `qv_core/config_store.h`, `qv_core/view_state.h`, `qv_core/edit_history.h` | 剥离 `D2D1_RECT_F` 与 `std::wstring`；配置字段采用结构化反射元表支持单次 `ReadFile` 线性解析与导入导出隔离校验。 |
| `PaneContext.h` / `PaneTypes.h` | 67 / 26 | - | **净身移植** | `qv_core/compare_session.h` | 剥离对 `ImageResource` 中 D2D Bitmap 的直接持有，改持 `RhiTextureHandle` 与 `PixelFrame`。 |
| `QuickView.h` | 26 | `D2D` | **彻底重写** | `qv_app/app_version.h` | 仅保留语义版本/程序标识常量，删除 D2D 前向声明。 |
| `QuickView.rc` / `resource.h` / `QuickView.manifest` | 53 / 11 / 44 | `WIN` | **净身移植** | `src/app/res/` | 保持版本号 `X.Y.Z.W`、ICO 图标、ICC 二进制资源段与 Per-Monitor v2 DPI 清单；更新 `targetver.h` 合并入编译定义。 |
| `pch.h` / `pch.cpp` / `targetver.h` / `QuickView.vcxproj.user` | 70 / 2 / 3 / 8 | `WIN,D2D,DW,D3D,WIC` | **废弃删除** | 无 | 彻底废除污染全仓的超级 PCH 与旧 VS 用户文件。 |

### 2.2 渲染、合成、HDR 着色器与色彩管线（18 个文件）

| 旧文件路径 (`QuickView/...`) | 行数 | 旧污染标签 | 处置分类 | v7 目标归属 | 剥离依赖与保留/重构要点 |
| :--- | ---: | :--- | :--- | :--- | :--- |
| `RenderEngine.h` / `RenderEngine.cpp` | 340 / 3,407 | `D2D,DW,D3D` | **彻底重写** | `qv_codecs/color_pipeline.*`, `qv_rhi/d3d11_device.*` | 剔除全部 `ID2D1ColorContext`、`D2D1Effect` 与 `wicFactory`；仅保留 `lcms2` 33³/65³ 3D LUT 烘焙算法与 ICC 解析校验。 |
| `CompositionEngine.h` / `CompositionEngine.cpp` | 317 / 1,740 | `D2D,DC,D3D,WV2` | **彻底重写** | `qv_rhi/dcomp_presenter.*`, `qv_rhi/swapchain_renderer.*` | 废除 6 个 `ID2D1DeviceContext` 与 4 张全窗 UI DComp Surface；改由单 SwapChain / DComp Visual + 单 Pass 超级着色器 + 稀疏 Tile Atlas 统一呈递。 |
| `ComputeEngine.h` / `ComputeEngine.cpp` | 225 / 1,139 | `D3D` | **彻底重写** | `qv_rhi/uber_canvas_pass.*`, `qv_rhi/histogram_cs.*` | 剥离离线中间纹理拷贝流水线；Gain Map / Tone Map / YUV→RGB / 色彩管理全部并入单 Pass Uber Pixel Shader（仅直方图与色域粗精检保留 CS）。 |
| `CompiledComputeShaders.h` | 9,297 | `DC` | **废弃删除** | 构建期 `fxc`/`dxc` 编译生成 `.h` | 删除 9,297 行静态冗余数组，由 CMake 离线编译 `src/rhi/shaders/*.hlsl` 生成紧凑字节码。 |
| `shaders/ComposeGainMap.hlsl`, `ToneMapCommon.hlsli`, `ToneMapHdrToHdr.hlsl`, `ToneMapHdrToSdr.hlsl` | 94+206+40+146 | - | **净身移植** | `src/rhi/shaders/uber_canvas.hlsl`, `tone_map_common.hlsli` | **高价值资产**：完整保留 `SanitizeFinite`、`UnpremultiplyIfNeeded`、PQ/HLG EOTF、Spline/BT.2390、OKLab 12 次二分色域滚降与 ISO 21496-1 Gain Map 算法并并入单 Pass。 |
| `ColorMath.h` / `ColorMath.cpp` | 80 / 627 | - | **原样复用** | `qv_codecs/color_math.*` | 纯 C++ 数学（Spline 拟合、32768 桶直方图、色域检测、矩阵运算），零平台依赖直接复用。 |
| `DisplayColorInfo.h` / `DisplayColorInfo.cpp` | 337 / 533 | - | **净身移植** | `qv_pal_win32/display_color_monitor.*` | 剥离 `EditState.h` / `QuickViewETW.h`；保留 DXGI `IDXGIOutput6` + `QueryDisplayConfig` + WinRT `IAdvancedColorInfo` + ICC `lumi` 三级回退与 16 屏缓存，并延迟加载 `mscms.dll`。 |
| `ICC/AdobeRGB.icc`, `DisplayP3.icc`, `ProPhoto.icc` | 3+6+2 | 资产 | **原样复用** | `src/app/res/icc/` | 直接嵌入 RC 资源段供 `lcms2` 烘焙 3D LUT。 |

### 2.3 解码引擎、线程池、巨图瓦片与动图（49 个文件）

| 旧文件路径 (`QuickView/...`) | 行数 | 旧污染标签 | 处置分类 | v7 目标归属 | 剥离依赖与保留/重构要点 |
| :--- | ---: | :--- | :--- | :--- | :--- |
| `ImageLoader.h` / `ImageLoader.cpp` | 651 / 19,458 | `WV2,MBWC,WIC` | **彻底重写** | 拆分为 `qv_codecs/codec_registry.cpp` 及 10+ 独立单格式解码器（每个 ≤500 行） | 彻底拆解 19k 行巨兽！保留全部魔数优先级探测与血泪边界（64MP 熔断、EXIF 缩略图 4 道门禁、JXL DC 层、YUV 直出不转 BGRA、WIC 孤立移入 `qv_pal_win32/wic_fallback.cpp`）。 |
| `ImageLoaderSimd.h` / `ImageLoaderSimd.cpp` | 137 / 2,154 | - | **净身移植** | `qv_codecs/simd_pixel_ops.*` | **高价值 Highway SIMD 资产**：剥离 `pch.h` 与废弃函数，保留 RGB/RGBA↔BGRA、16-bit 打包、YUV 缩放与熵计算核，按文件拆分为 ≤550 行。 |
| `ImageEngine.h` / `ImageEngine.cpp` | 482 / 2,156 | `WV2` | **彻底重写** | `qv_core/frame_cache.cpp`, `qv_core/prefetch_planner.cpp`, `qv_core/decode_coordinator.cpp` | 剥离 3 套碎片池，统一受 `MemoryBudgetGovernor` 256MB 预算控制；保留方向感知非对称预取、`±1` 索引保护区与 75ms 翻页防抖。 |
| `ImageTypes.h` / `ImageResource.h` | 791 / 152 | `WV2,D2D,DC` | **彻底重写** | `qv_core/pixel_frame.h`, `qv_rhi/rhi_device.h` | 剥离 `ID2D1Bitmap` / `IDCompositionSurface` 与 WebView 字段；新增 `YuvPlanes` 多平面描述符。 |
| `HeavyLanePool.h` / `HeavyLanePool.cpp` | 582 / 4,135 | - | **彻底重写** | `qv_core/job_scheduler.cpp`, `qv_core/tile_scheduler.cpp` | 合并入 4 车道 `JobScheduler`；彻底删除 `MasterWarmup` 强行全解 377MP JXL 路径，改为流式 DC 基图 + 按需瓦片。 |
| `BootPreloader.h` / `BootPreloader.cpp` | 95 / 405 | `WV2` | **彻底重写** | `qv_app/boot_pipeline.cpp` + Lane 0 | 废除独立启动 WIC 实例，改由 Frame 0 轻量无 COM 探测与 Lane 0 原生解码直接驱动。 |
| `PreviewExtractor.h` / `PreviewExtractor.cpp` | 55 / 631 | - | **净身移植** | `qv_codecs/preview_extractor.cpp` | **高价值大文件零映射直出逻辑**：保留 PSD 8BIM / JPEG 256KB EXIF / JXL 8MB DC / PNG 流式盒式采样 / RAW 仅提内嵌预览规则，转纯 UTF-8 + `IByteStream`。 |
| `MemoryArena.h` | 487 | `WIN` | **净身移植** | `qv_core/memory_governor.cpp` + `qv_pal_win32/win_vmem.cpp` | 剥离 `<stdexcept>` 与旧 `g_config` 全局读取；加入超 64 MiB 立即 `MEM_DECOMMIT` 硬退水机制。 |
| `MappedFile.h` | 117 | - | **净身移植** | `qv_pal_win32/win_mmap.cpp` | 抽象为 `qv_core/byte_source.h`（MMF + 网络/可移动盘自动回退流式读取 + SEH 页错误防护）。 |
| `TileManager.h`, `TileManager.cpp`, `TileScheduler.h`, `TileScheduler.cpp`, `TileMemoryManager.h`, `TileMemoryManager.cpp`, `TileLayer.h`, `TileTypes.h` | 1,739 | `WIN,D2D` | **净身移植** | `qv_core/mip_pyramid.*`, `qv_core/tile_scheduler.*` | **高价值 9 级金字塔资产**：剥离 D2D 位图指针与 Win32 句柄，保留 512×512 TileKey、螺旋可见性优先、`-1e8` 预取惩罚、单调取消状态机与 `90%` 水位淘汰。 |
| `MiniTiff.cpp`, `MiniTiff.h`, `MiniTiffCmyk.cpp`, `MiniTiffLzw.cpp` | 2,037 | - | **净身移植** | `qv_codecs/codec_tiff.cpp`, `codec_tiff_lzw.cpp` | **极高价值零依赖解码器**：仅剥离 `pch.h` 与 `wstring` 诊断日志，完整保留龟兔环路检测、4096 页顶、水平预测器与流式缩略图。 |
| `IcoDecoder.cpp` / `IcoDecoder.h` | 452 / 52 | `D2D,DW,WIC` | **净身移植** | `qv_codecs/codec_ico.cpp` | 剥离 D2D Contact Sheet 绘制（总览网格改由 `qv_rhi` 拼接绘制），保留 22 字节单图标容器封装与 AND 掩码解析。 |
| `AniDecoder.cpp` / `AniDecoder.h` | 405 / 65 | `WIC` | **净身移植** | `qv_codecs/codec_ani.cpp` | 保留 RIFF/ACON 解析与 1024 帧/4096 步防炸弹守卫；非 PNG 帧走 `codec_ico` 解析，剔除硬编码 WIC。 |
| `PdfDecoder.cpp` / `PdfDecoder.h` | 754 / 69 | `D2D` | **净身移植** | `qv_pal_win32/fallback/winrt_pdf_fallback.cpp` | **物理隔离区**：仅在无 `decoder_mupdf` 时按需延迟加载 `d2d1.dll` 离屏光栅化为 BGRA 帧，绝不污染 `qv_rhi`/`qv_ui`。 |
| `TinyExrLoader.h`, `TinyExrLoader.cpp`, `StbLoader.h`, `StbLoader.cpp`, `WuffsImpl.cpp`, `WuffsLoader.h`, `EpsPreview.h` | 2,993 | - | **净身移植** | `qv_codecs/codec_exr.cpp`, `codec_stb.cpp`, `codec_wuffs.cpp`, `codec_eps.cpp` | 剥离 `pch.h` / `wstring`；保留 `Wuffs` PNG 128KB 流式行采样、`TinyEXR` 非有限值净化及 `EPS` 4 级纯零依赖预览提取。 |
| `MetafileCodec.h` | 429 | `WIN,GDIP` | **净身移植** | `qv_pal_win32/fallback/metafile_gdiplus.cpp` | 物理隔离到 PAL 兜底层，运行时 `LoadLibraryW(L"gdiplus.dll")` 执行黑白双背景差分 Alpha 重建（`WMF/EMF/WMZ/EMZ`）。 |
| `AnimationDecoder.h`, `WebPAnimator.cpp`, `AvifAnimator.cpp`, `JxlAnimator.cpp` | 863 | - | **净身移植** | `qv_codecs/anim_webp.cpp`, `anim_avif.cpp`, `anim_jxl.cpp` | 剥离 `RawImageFrame` 旧结构；保留首次向后寻址懒建 256 MiB 稀疏快照索引与 `0ms -> 100ms` 延迟兜底。 |
| `exif.cpp` / `exif.h` | 910 / 138 | - | **原样复用** | `qv_codecs/exif_parser.*` | 纯 C++ 零依赖 EXIF 解析，直接复用（补充输入长度硬校验以防畸形文件）。 |
| `SupportedExtensions.h` | 477 | - | **原样复用** | `qv_core/supported_extensions.h` | 纯 `std::string_view` UTF-8 扩展名分类矩阵（92 格式 + 44 RAW + 归档 + 文档），去掉 `std::wstring_view` 重载。 |

### 2.4 导航、归档 VFS、WebView 矢量与进程路由（19 个文件）

| 旧文件路径 (`QuickView/...`) | 行数 | 旧污染标签 | 处置分类 | v7 目标归属 | 剥离依赖与保留/重构要点 |
| :--- | ---: | :--- | :--- | :--- | :--- |
| `FileNavigator.h` / `FileNavigator.cpp` | 463 / 4,512 | - | **净身移植** | 拆分为 `qv_core/file_navigator.cpp`, `qv_core/raw_pairing.cpp`, `qv_pal_win32/explorer_cursor.cpp`, `win_dir_watcher.cpp` | **极高价值资产**：拆出 Explorer COM 游标（移入 PAL）、300ms 目录监控防抖、RAW+JPEG 严格/宽松配对、云盘脱机占位符拦截、64 文件 EXIF 排序熔断；全路径改 UTF-8。 |
| `ArchiveVFS.h` / `ArchiveVFS.cpp` | 135 / 682 | - | **净身移植** | `qv_codecs/archive_vfs.cpp` | **高价值资产**：保留三段式虚拟路径、ZIP EOCD/CRC32/防路径穿越校验、Solid RAR 单流缓存与 10000 条目跳步熔断；路径改 UTF-8。 |
| `ProcessRouter.h` / `ProcessRouter.cpp` | 93 / 446 | `WIN` | **净身移植** | `qv_pal_win32/process_router.cpp` | 保留 Session+MSIX 管道隔离、未加引号路径贪婪拼接、前台授权与等待光标清理；收到新目标后依据 `SingleInstance` 直接通知主进程开新窗或复用窗。 |
| `ToolProcessProtocol.h` / `ThumbWorker.h`, `ThumbWorker.cpp` / `ThumbWorkerProtocol.h` | 1,416 | `WIN` | **净身移植** | `qv_app/worker_protocol.h`, `qv_app/thumb_worker.cpp`, `decode_worker.cpp` | 保留低完整性 Named Pipe 协议、4s/6.5s 看门狗、256 条 60s 负缓存与 2048 MiB Job Object 强约束。 |
| `ThumbnailManager.h` / `ThumbnailManager.cpp` | 162 / 681 | - | **彻底重写** | 并入 `qv_core/job_scheduler.cpp` (Lane 2) + `thumb_cache.cpp` | 并入统一 4 车道与 `MemoryBudgetGovernor`。 |
| `WebContentHost.h`, `WebContentHost.cpp`, `WebContentKinds.h`, `OffscreenWebView2.h`, `OffscreenWebView2.cpp`, `WebViewThumbService.h`, `WebViewThumbService.cpp` | 3,743 | `DC,WV2,WIC` | **净身移植** | `qv_pal_win32/webview_svg_host.cpp`, `qv_codecs/svg_classifier.cpp`, `qv_codecs/codec_svg.cpp` (`PlutoSVG`/`LunaSVG`) | 剥离 DComp 树绑定（改由离屏共享纹理/帧回传给 `qv_rhi` 绘制），静态 SVG 与缩略图改由 `qv_codecs` 内嵌轻量纯 C/C++ 解析器（`PlutoSVG`/`LunaSVG`，零 D2D）；复杂滤镜/脚本 SVG 仍走 WebView2，保留单遍 XML 复杂特性扫描、Pattern 拆包快路径、403 网络沙箱拦截、viewBox ROI 无损重投影与 30s/180s 回收计时器。 |

### 2.5 UI 浮层、玻璃主题、图标、输入与 i18n（48 个文件）

| 旧文件路径 (`QuickView/...`) | 行数 | 旧污染标签 | 处置分类 | v7 目标归属 | 剥离依赖与保留/重构要点 |
| :--- | ---: | :--- | :--- | :--- | :--- |
| `UIRenderer.h` / `UIRenderer.cpp` | 441 / 7,409 | `DW,WV2` | **彻底重写** | 拆分为 `qv_ui/ui_compositor.cpp`, `hud_osd.cpp`, `info_panel.cpp`, `compare_hud.cpp`, `minimap_view.cpp`, `welcome_view.cpp` | 按职责拆为 ≤500 行纯数据驱动浮层，使用 `ISdfUiBatcher` 输出 SDF 图元与 GlyphQuad；保留信息面板三态、双图直方图 HUD、OSD 瞬时/长驻栈与 350ms 防穿透守卫。 |
| `SettingsOverlay.h`, `SettingsOverlay.cpp`, `SettingsSliderMath.h` | 14,098 | `DW,WIC,D2D` | **彻底重写**（`SettingsSliderMath.h` 原样复用） | `qv_ui/settings_schema.cpp`, `settings_view.cpp` | **核心瘦身点**：13k 行手写 D2D 控件全面重构为声明式 Schema（约 1,200 行，`.text` 立省 >150 KiB），支持滑块精确数字输入、快捷键冲突检测、可视化工具栏/菜单拖拽排序及异步延迟安全重建。 |
| `GalleryOverlay.h`, `GalleryOverlay.cpp`, `FilmstripPolicy.h` | 3,919 | `DW,WIC` | **彻底重写**（`FilmstripPolicy.h` 原样复用） | `qv_ui/gallery_view.cpp`, `qv_ui/filmstrip_policy.h` | 保留隐藏↔胶片条↔全屏网格/详情三态、`FilmstripPolicy.h`（窄窗让步/挂起/恢复）、相似图并查集 4 色分组芯片与 150ms 缩放防抖。 |
| `Toolbar.h`, `Toolbar.cpp`, `ToolbarConfig.h`, `ToolbarVisibility.h` | 2,120 | `DW` | **彻底重写** | `qv_ui/toolbar_view.cpp`, `toolbar_model.cpp` | 接入全局 `CommandBus` 与 `when_mask`，原生支持插件 `manifest.json` `contributes.toolbar` 自动挂接按钮与徽标（`99+`）。 |
| `GeekGlass.h`, `GeekGlass.cpp`, `GeekWidgets.h`, `GeekWidgets.cpp`, `GeekContextMenu.h`, `GeekContextMenu.cpp`, `ContextMenu.h`, `ContextMenu.cpp`, `ContextMenuConfig.h`, `ItemOrderConfig.h` | 4,009 | `D2D,DW,DC,WIN` | **彻底重写** | `qv_rhi/sdf_ui_batcher.cpp`, `qv_ui/widgets.cpp`, `context_menu_view.cpp` | D2D 玻璃与窗口化右键菜单全部升维为纯 GPU SDF 液态玻璃实例（无边框弹出窗口由独立轻量 RHI SwapChain 承载并支持 Win11 Mica 透传）。 |
| `GeekIconData.cpp`, `GeekIconLibrary.h`, `GeekIconLibrary.cpp`, `GeekIconRenderer.h`, `GeekIconRenderer.cpp` | 5,672 | `D2D,DW` | **净身移植**（`GeekIconRenderer.*` 彻底重写） | `qv_ui/icon_library.cpp`, `qv_rhi/svg_path_rasterizer.cpp` | **保留 `GeekIconData.cpp` 矢量路径核心数据**，将旧 `IconPathCommand` 数组转为标准归一化坐标或紧凑 SVG Path，由无 D2D 的 CPU 扫描线光栅化器直接送入 GPU Atlas。 |
| `HelpOverlay.h`, `HelpOverlay.cpp`, `DialogController.h`, `DialogController.cpp`, `OSDState.h` | 1,482 | `WIN,D2D,DW` | **彻底重写** | `qv_ui/help_view.cpp`, `dialog_view.cpp`, `osd_model.h` | 统一走 GPU SDF 模态卡片与 `CommandBus`。 |
| `ThemePalette.h`, `ThemePalette.cpp`, `ThemeSystem.h`, `ThemeSystem.cpp` | 968 | `D2D` | **净身移植** | `qv_ui/theme_system.cpp` | **高价值色彩系统**：剥离 `D2D1::ColorF` 改为 `RgbaF`，保留 `.qvtheme` JSON 导出导入、明暗强调色确定性色阶映射与感知亮度文字反色算法。 |
| `AppStrings.h` / `AppStrings.cpp` | 1,004 / 7,796 | `WIN,MBWC` | **净身移植** | `qv_ui/i18n_strings.cpp` | **高价值 8 语种资产**：剥离 `GetUserDefaultUILanguage` 至 PAL；原紧凑 `\0` 分隔常量 Blob 改以 UTF-8 `std::string_view` 零拷贝直出（删除每次调用 `MultiByteToWideChar` 的开销与体积）。 |
| `InputController.h`, `ViewPanController.h`, `ViewPanController.cpp`, `ZoomAnimation.h`, `ZoomAnimation.cpp`, `GestureWheelController.h`, `GestureWheelController.cpp`, `GestureWheelRenderer.h`, `GestureWheelRenderer.cpp`, `IController.h` | 1,739 | `WIN,D2D,DW` | **净身移植**（`GestureWheelRenderer.*` 重写、删 `IController.h`） | `qv_core/input_arbiter.cpp`, `qv_core/viewport_physics.cpp`, `qv_ui/gesture_wheel_view.cpp` | **高价值交互内核**：合并为纯状态机 `InputArbiter`，完整保留 45ms Warp 跃迁、0ms/220ms 单双击双轨仲裁、350ms 防穿透、边缘钳位不反转手势轮、RTS 幂律自动平移、锚点缩放触边不漂移与 `100%` 像素对齐。 |

### 2.6 插件底座与协议（14 个文件）

| 旧文件路径 (`QuickView/...`) | 行数 | 旧污染标签 | 处置分类 | v7 目标归属 | 剥离依赖与保留/重构要点 |
| :--- | ---: | :--- | :--- | :--- | :--- |
| `Plugin/abi/qvx_core.h`, `qvx_decoder.h`, `qvx_analyzer.h`, `qvx_indexer.h`, `qvx_peek.h`, `qvx_shell_ext.h`, `qvx_text.h` | 1,048 | - | **原样复用** | `src/core/plugin/abi/` | **100% 二进制兼容红线**：纯 C11 POD 头文件原封不动复用（可在 `qvx_core.h` 尾部加可选 `QVX_PluginHeader::execute_command` 并以 `struct_size` 门控）。 |
| `Plugin/abi/qvx_processor.h`, `Plugin/qvx_sdk.hpp` | 127 / 226 | `WIN,D3D` | **原样复用** | `src/core/plugin/abi/` | 仅用于跨插件 ABI 与插件侧 SDK 编译，隔离于插件接口目录，不被纯核心层直接依赖。 |
| `Plugin/PluginRegistry.h`, `Plugin/PluginRegistry.cpp`, `Plugin/PluginHost.h`, `Plugin/PluginHost.cpp`, `PeekProtocol.h` | 6,288 | `WIN,D3D` | **净身移植** | 拆分为 `qv_core/plugin_registry.cpp`, `qv_core/plugin_host.cpp`, `qv_core/plugin_updater.cpp`, `qv_pal_win32/win_dll_loader.cpp` | **极高价值资产**：剥离 `LoadLibrary` / `WinHTTP` 至 PAL，新增 `manifest.json` `contributes` 解析并自动注册至 `CommandBus`；完整保留冷启动 0 `LoadLibrary`、永不热 `FreeLibrary`、`.pending_delete`、2 槽非线程安全租约锁、HTTPS 逐跳白名单校验。 |

### 2.7 进阶工具、编辑、对比、AI、OCR、打印与系统集成（45 个文件）

| 旧文件路径 (`QuickView/...`) | 行数 | 旧污染标签 | 处置分类 | v7 目标归属 | 剥离依赖与保留/重构要点 |
| :--- | ---: | :--- | :--- | :--- | :--- |
| `CompareController.h`, `CompareController.cpp` | 1,222 | `WIN,D2D,WV2` | **净身移植** | `qv_core/compare_controller.cpp` | 剥离 `HWND`/`D2D`，保留双槽同步缩放/平移、卷帘分割 `[0.05, 0.95]`、配对对比/超分对比及空目录退出保护。 |
| `LosslessTransform.h`, `LosslessTransform.cpp`, `UndoManager.h` | 865 | - | **净身移植** | `qv_codecs/lossless_transform.cpp`, `qv_core/undo_stack.cpp` | **高价值资产**：保留 JPEG ≤100MB MCU 无损旋转、非整数倍边缘裁剪与原子临时文件替换；扩展与磁盘 32 步撤销栈解耦为纯核心服务。 |
| `ImageExporter.h`, `ImageExporter.cpp`, `ExportPanel.h`, `ExportPanel.cpp` | 3,433 | `WIN,WIC,D2D,DW` | **净身移植** + **重写 UI** | `qv_codecs/image_exporter.cpp` + `qv_pal_win32/wic_encoder.cpp` + `qv_ui/export_panel_view.cpp` | 导出编码调度与裁剪/缩放/ICC 嵌入逻辑净身移植，面板 UI 用 GPU SDF 重写；保留取消分离线程与 `.tmp` 清理。 |
| `RatingMetadata.h`, `RatingMetadata.cpp`, `RatingStore.h`, `RatingStore.cpp`, `RatingWriter.h`, `RatingWriter.cpp` | 4,849 | `WIC` | **净身移植** | `qv_core/rating_store.cpp`, `qv_codecs/rating_writer.cpp` | **极高价值资产**：剥离 `WIC` 与 `std::wstring`，保留 400ms 写防抖、600ms 自写回声屏蔽、XMP 侧车与 JPEG/PNG/WebP/ISOBMFF/JXL/TIFF 容器原地无损重写逻辑。 |
| `AiActionManager.h`, `AiActionManager.cpp`, `AiActionOverlay.h`, `AiActionOverlay.cpp`, `AiActionTypes.h` | 4,075 | `WIC,D2D,DW` | **净身移植** + **重写 UI** | `qv_core/ai_action_service.cpp`, `qv_pal_win32/win_http_dpapi.cpp`, `qv_ui/ai_overlay_view.cpp` | 保留 10 预设/7 协议/DPAPI 密钥保护/局部重绘 6px 余弦羽化与世代号隔离，HTTP 客户与 PNG 编码下沉至 PAL/Codecs，浮层改 GPU SDF。 |
| `OcrManager.h`, `OcrManager.cpp`, `OcrOverlay.h`, `OcrOverlay.cpp`, `OcrTypes.h`, `WinOcrBackend.h`, `WinOcrBackend.cpp` | 2,700 | `WIN,D2D,DW,MBWC` | **净身移植** + **重写 UI** | `qv_core/ocr_service.cpp`, `qv_pal_win32/winrt_ocr_backend.cpp`, `qv_ui/ocr_overlay_view.cpp` | 保留三层路由、滑窗切片 NMS 去重、4px 静默选字透传、QR URL 安全校验，选区绘制改 GPU SDF。 |
| `PrintManager.h`, `PrintManager.cpp`, `PrintPreviewUI.h`, `PrintPreviewUI.cpp` | 2,275 | `WIN,WIC,D2D,DW` | **净身移植** + **重写 UI** | `qv_pal_win32/win_print_service.cpp`, `qv_ui/print_preview_view.cpp` | 打印排版双精度模型（锁定原图尺寸）与后台隐藏保活净身移植至 PAL/Core，预览窗口 UI 用 GPU SDF 重写。 |
| `FileAssociationManager.h`, `FileAssociationManager.cpp`, `UpdateManager.h`, `UpdateManager.cpp` | 2,177 | `WIN` | **净身移植** | `qv_pal_win32/win_file_assoc.cpp`, `qv_pal_win32/win_updater.cpp` | 保留 `HKCU` 无 UAC `"<exe>" "%1"` 关联与 MSIX/便携态隔离、白名单 SHA-256 自更新与 `.old` 回滚逻辑，全改延迟加载 `winhttp`/`crypt32`。 |
| `AsyncJob.h`, `AsyncJob.cpp`, `CoroutineTypes.h` | 199 | `WIN` | **彻底重写** / **删除** | 并入 `qv_core/job_scheduler.*` | 统一由 4 车道调度器取代零散 `FireAndForget` 协程与 `RunDetached`。 |
| `StringUtils.h`, `StringUtils.cpp`, `SystemInfo.h`, `DebugMetrics.h`, `QuickViewETW.h`, `QuickViewETW.cpp`, `BenchHooks.h` | 917 | `WIN,MBWC` | **净身移植** | `qv_core/str_util.*`, `qv_pal_win32/win_utf8.cpp`, `system_info.cpp`, `etw_log.cpp`, `qv_app/bench_hooks.cpp` | 编码转换收口至单一 `win_utf8.cpp`；保留 SSD/HDD 检测、ETW 零开销宏与共用 `BenchHooks` JSON 协议对齐 `bench/run_bench.py`。 |

### 2.8 历史遗留脚本与垃圾文件（5 个文件 + 2 个目录）

| 旧文件路径 (`QuickView/...`) | 行数 | 处置分类 | 处置说明 |
| :--- | ---: | :--- | :--- |
| `apply_fixes.py`, `apply_fixes2.py`, `fix_main.py`, `fix_main2.py`, `refactor.py` | 683 | **废弃删除** | 开发期临时修补脚本，禁止带入 v7。 |
| `.brain/*` (15 个 `.py` 脚本), `.vs/*` | - | **废弃删除** | 本地一次性生成脚本与 VS 缓存索引，M5 收官连同 `QuickView/` 清理。 |

---

## 3. 防 AI 搬运污染六条铁律

为防止在移植阶段将 v6 的全局变量、死代码或平台耦合悄悄带入 `src/`，执行期强制遵守：
1. **禁止文件级复制粘贴**：任何 `.cpp` 必须按新接口契约重新组织，严禁先复制旧文件再“删编译错误”。
2. **先测试、再移植算法**：移植前先对照 `docs/v6_audit/01~06.md` 写出对应血泪边界的 GTest（例如 ZIP 穿越、RAW 短名防碰撞、JXL DC 回调），测试跑红后再写 `src/` 实现。
3. **无用参数与死变量零容忍**：CMake 对 `src/` 全体目标开启 `/W4 /WX -Wunused-*`，任何未使用的结构体字段、全局标志或冗余重载编译期即阻断。
4. **全链路 UTF-8 强制边界**：`qv_core`、`qv_codecs`、`qv_ui`、`qv_rhi` 中严禁出现 `wchar_t`、`std::wstring` 或 Win32 字符串函数；跨入 Win32 API 边界时统一且仅在 `qv_pal_win32` 调用 `Utf8ToWide` / `WideToUtf8`。
5. **单文件行数刚性上限**：单 `.cpp` 超过 **600 行**触发架构拆解审查，超过 **800 行**门禁脚本直接打回（如 `ImageLoader` 拆为 `codec_jpeg`/`codec_jxl`/`codec_avif`/`codec_heif`/`codec_raw` 等十余个 200~450 行小文件）。
6. **禁止跨层穿透**：`src/` CMake 目标不将 `QuickView/` 纳入任何 `target_include_directories`，物理上杜绝 `#include` 旧代码。
