# QuickView v7.0 工程决策与不变量日志（M0 ~ M3-B2 / 持续更新）

> 本文档记录 QuickView v7.0 各阶段已落地并经实测验证的工程不变量与产品架构共识。后续各里程碑与新会话必须严格遵守，禁止破坏以下约定。

## 1. 像素格式与 Alpha 语义
- **直通非预乘 Alpha（Straight Alpha）**：v7 已彻底移除 Direct2D，所有 `qv_codecs` 的 `BGRA8` 解码输出（Wuffs / libwebp / TurboJPEG）统一输出直通非预乘像素（`ColorMeta::is_premultiplied = false`），并准确设置 `ColorMeta::has_alpha`。

## 2. 内存预算与缓存并发安全
- **防 `FrameCache` 同步退水死锁**：`FrameCache::Insert()` 必须在持有内部互斥锁**之外**调用 `MemoryBudgetGovernor::TryAcquire()`，防止超水位时同步触发 `EvictCallback` 二次加锁造成死锁。
- **所有权与易失内存隔离**：`CpuFrameCache::Insert()` 严格拒收 `free_fn == nullptr` 或指针落入 `ScratchArena` 易失区间的 `PixelFrame`，且严格保护 `|nav_index - current_index| <= 1` 邻域不被淘汰。

## 3. YUV 多平面与奇数尺寸语义
- **维度分离与独立释放**：奇数尺寸 JPEG/YUV 解码时，`PixelFrame::width / height` 严格记录真实逻辑图像像素尺寸，`planes[0..2].width / height / stride` 记录对齐后的平面尺寸（如 TurboJPEG 4:2:0 的偶对齐）；三个平面各自独立对齐分配并由 `free_fn` 去重独立释放。

## 4. 解码器错误分流契约
- **显式退让（`DecodeError::Declined`）**：编解码器遇到不支持直转、但应交由后续色彩管理或兜底路径接管的格式（例如 CMYK / YCCK JPEG）时，统一返回 `DecodeError::Declined`，而非 `CorruptData`。

## 5. 单文件体积与防膨胀约束
- **`codec_wuffs.cpp` 与 `viewer_session.cpp` 行数边界**：当前 `src/codecs/src/codec_wuffs.cpp`（591 行）与 `src/app/viewer_session.cpp`（599 行）均已逼近 600 行软红线。自 M2 起严禁向这两个文件追加新功能，后续扩展动图、新格式解码或会话子功能时必须新建独立协作模块，禁止堆叠导致突破软/硬红线。

## 6. 构建与工具链约定
- **本机 `Debug-ASan` 配置**：在本机配置 `Debug-ASan` 预设时，固定附带 `-DVCPKG_TARGET_TRIPLET=x64-windows-static-clang`。
- **低并发 Full-LTO 链接与无警告动态导入**：`Release-LTO` 统一启用 `/opt:lldltojobs=1` 防提交内存峰值溢出；系统边缘 DLL（`d3d11`/`dxgi`/`dcomp`/`dwmapi`/`imm32`/`shell32`）统一经 `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)` 动态加载，不为未通过 `.lib` 静态引入的 DLL 附加 `/DELAYLOAD`，规避 `lld-link` `LNK4199` 触发 `/WX` 失败。

## 7. 双阶段冷启与 Frame 0 零闪烁热接管不变量（M1-B）
- **隐藏态构建 + `WM_PAINT` 同步揭幕**：无边框窗口创建时不带 `WS_VISIBLE` 与 `WS_EX_NOREDIRECTIONBITMAP`；必须待 Frame 0 内存 DIB（或 1500ms 防白屏兜底背景）在 `DCompPresenter` 内生成缓存后，通过 `ShowWindow` + `UpdateWindow` 在 `WM_PAINT` 中同步完成首次 `BitBlt`，且将 `dwmapi`/`imm32`/`shell32` 首次加载延迟至 Frame 0 上屏之后。
- **先锁定 SwapChain 前缓冲再挂载 DComp 视觉树**：`CommitAtomicTakeover()` 必须在调用 `CreateTargetForHwnd(hwnd, TRUE)` 与 `IDCompositionDevice::Commit()` 之前完成首次 `UberCanvasPS` 绘制与 `IDXGISwapChain1::Present(0, 0)`，确保单合成事务内无闪烁切换，并在接管完成后立即释放已退役的 Frame 0 DIB 内存。

## 8. 非 `WS_EX_NOREDIRECTIONBITMAP` 透明叠加与 Mica 反鬼影契约（M1-B）
- **重定向表面持续清零**：DComp 接管后凡处于 `TransparentOverlay` 或系统 `Mica`/`Acrylic` 模式，必须在接管瞬间及每次 `WM_SIZE`、`WM_PAINT` 时对窗口 GDI DC 执行 `PatBlt(..., BLACKNESS)`（写入 32 位 `0x00000000`，`Alpha = 0`），防止残留 GDI 位图遮挡透明通道。
- **Win11 零灰膜直透**：在 Windows 11（Build >= 22000）开启透明叠加时，仅使用 `DwmExtendFrameIntoClientArea({-1,-1,-1,-1})` + `DWMWA_SYSTEMBACKDROP_TYPE = DWMSBT_NONE (1)` 实现纯直透，禁止在 Win11 调用 `DwmEnableBlurBehindWindow` 引入系统着色灰膜（仅 Win10 Build < 22000 按需回退空区域 `DwmEnableBlurBehindWindow`）。

## 9. 着色器常量对齐、奇数 YUV 钳制与透明边缘抗黑边（M1-B）
- **HLSL 144B CBuffer 严格对齐**：`UberCanvasUniforms` 尾部 16 个浮点参数在 HLSL 中必须声明为 `float4 tone_map_params[4]`（而非标量数组 `float[16]`），以与 C++ 144 字节内存布局 1:1 严格对齐。
- **奇数与 `1×1` YUV420 安全采样**：4:2:0 色度逻辑尺寸取 `ceil(image_size * 0.5)`，采样像素坐标钳制于 `[0.5, max(0.5, chroma_logical - 0.5)]` 后再除以 `GetDimensions()` 返回的实际对齐纹理宽高。
- **GPU 上传前预乘防双线性黑边**：`qv_codecs` 继续保持 Straight Alpha 输出，但 `TexturePool::UploadFrame` 对 `has_alpha && !is_premultiplied` 的 8-bit 纹理在上传前转为预乘 Alpha 并置位 `UBER_FLAG_INPUT_PREMULTIPLIED`（不透明图像零转换开销），确保硬件双线性插值在透明边缘零黑边。

## 10. M1-B 实证基线与 M2 追踪项
- **60Hz 屏幕下冷启物理下限与 M1 验收放行**：`png_tiny` 端到端 Present 受 `CreateProcess`（~18ms）+ `DwmFlush` 单帧 VSync（12~17ms）物理下限约束，M1 实测 Commit 33.27ms / Present 51.12ms（`jpeg_std` 44.49ms）验收放行。
- **M2 SIMD 解码优化追踪项**：无头解码 `png_tall`（103ms vs v6 67ms）与 `png_16bit`（868ms vs v6 557ms）在接入 M2 `simd_pixel_ops`（Google Highway SIMD）后须针对行像素转换与缩放路径优化反超 v6。
- **软红线模块冻结**：`viewer_session.cpp`（599 行）与 `codec_wuffs.cpp`（591 行）已达软红线，M2 起严禁向其追加新功能，须拆独立协作模块。

## 11. M2-A 工程不变量与追踪项
- **Wuffs 单实现编译单元**：全仓统一由 `src/codecs/src/wuffs_impl.cpp` + `src/codecs/src/wuffs_config.h` 单一编译单元承载 `WUFFS_IMPLEMENTATION`（含 PNG/GIF/BMP/TARGA/QOI/NETPBM/WBMP），`codec_wuffs.cpp`（已瘦身至 395 行）与 `codec_stb_eps_tga.cpp` 均以纯声明模式引用，严禁重复实例化实现引发 ODR 冲突。
- **ASan 测试栈预提交防误报**：`QuickView7Tests` 统一配置 `/STACK:4194304,1048576`（保留 4 MiB / 预提交 1 MiB 栈），规避 Win11 Build 29712 下 Clang ASan 对 Guard Page 扩展的偶发 `stack-overflow` 误报。
- **静态 IAT 隔离与 M2-A 体积基线**：`libraw::raw` 引入的 `ws2_32.dll` 通过 `/DELAYLOAD:ws2_32.dll`（链接 `delayimp.lib`）隔离至延迟导入表，`unrar-mini` 中未调用的 `advapi32.dll` 引用由 Full-LTO `/OPT:REF` 自动裁除；`QuickView7.exe` PE 静态 IAT 维持 **3 个 DLL**（`KERNEL32.dll`、`USER32.dll`、`GDI32.dll`），M2-A `Release-LTO` 实测体积基线为 **`2.86 MiB`（3,001,344 B）**。
- **M2-C 热页复用调优追踪项**：`png_16bit` 已提速至 `502.89 ms`（反超 v6 的 `556.52 ms`，Peak WS 省 85 MB）；`png_tall` 74 MiB 帧缓冲因每次 `VirtualAlloc`/`MEM_RELEASE` 产生约 40 ms demand-zero page fault（实测 `110.24 ms` vs v6 `66.68 ms`），须在 M2-C 于 `win_vmem.cpp` 引入有界空闲自动退水的热页复用槽，确保零单样本倒退。

## 12. M2-B 工程不变量与 M2-C1 交接项
- **377MP JXL 原生 1:8 DC 流式直出补丁**：`custom-ports/libjxl/add-flush-dc-image.patch`（64 行分条带 `OpsinToLinear` + 4096 项 sRGB OETF LUT + 强制 `Alpha=255`）在 `Release-LTO` 下实测 377MP `noirlab2424a.jxl` Preview 为 `494.3 ms` / Peak WS `237.2 MiB` / 稳态 Private WS `4.57 MiB`（端到端首帧 `536.0 ms` / `258.5 MB`），较 v6 耗时降 6 倍、峰值内存降 11 倍。
- **AVIF 高位对齐、测试栈预提交与 M2-B 体积基线**：`codec_avif` 的 `P010`/`YUV444P10` 统一采用 MSB 高位对齐（10-bit `<<6`、12-bit `<<4`）；`QuickView7Tests` 栈预提交提升至 `/STACK:4194304,2097152`（保留 4 MiB / 预提交 2 MiB）；M2-B `Release-LTO` 体积基线为 **`6.10 MiB`（`6,391,808 B`）**，PE 静态 IAT 维持 **3 个 DLL**（`KERNEL32.dll`、`USER32.dll`、`GDI32.dll`）。
- **M2-C1 交接项**：
  1. `viewer_session` 接入 `MipPyramid` 与状态栏时，需严格分离“GPU 纹理实际尺寸（供 Shader UV 采样）”与“逻辑原图尺寸（供 HUD 展示与 100% 缩放计算）”，并解除当前 `> 100MP` 仅停留在 6MP DC 基图的阶段性限制；
  2. `codec_jxl.cpp`（597 行）与 `viewer_session.cpp`（598 行）已触及 600 行软红线，后续严禁直接追加逻辑，新增功能必须拆分至独立协作模块。

## 13. M2-C1 工程不变量、实证性能与 M2-C2 交接项
- **PNG `bpp=3/6` Store-to-Load Forwarding Stall 根除与 `simd_pixel_ops.cpp` 冻结**：`simd_pixel_ops.cpp` 修复 `Sub`/`Average`/`Paeth` 中 `bpp=3/6` 重叠 4/8B 写入再回填 1/2B 导致的 x86 Store-to-Load Forwarding Stall（改用无重叠 `Store3Bytes`/`Store6Bytes` + 寄存器内 `int16` 累加器）后，`png_tall`（74 MiB）`Release-LTO` 全解码实测从 `112.60 ms` 降至 **`49.32 ms`**（反超 v6 `66.68 ms` 26%）；`simd_pixel_ops.cpp` 已达 **600 行**软红线，与 `codec_jxl.cpp`（597 行）、`viewer_session.cpp`（598 行）一并冻结，严禁再追加逻辑。
- **`/fp:fast` 位级非有限值过滤、`lcms2` 3D LUT 与双轨色域警告**：`color_math.cpp` / `color_pipeline.cpp` 在 Clang `/fp:fast`（`-ffinite-math-only`）下统一采用整数位级 `NaN/±Inf` 过滤（`IsHalfFinite` / `IsFiniteFast`），严防编译器吞掉异常浮点校验；`lcms2` 33³ 3D LUT 走 `TYPE_RGB_16` + `cmsFLAGS_NOOPTIMIZE` + 缓存内置 profile（纯变换 `0.333 ms`）；矩阵型/LUT 型色域警告分别对齐 v6 `0.005`（D50 XYZ 线性矩阵）与 `0.002`（双向往返）容差并直接编码于 `RGBA16F` 3D LUT Alpha 通道。
- **着色器体积、HDR scRGB 切换与 M2-C1 体积基线**：`uber_canvas.hlsl` 全能 PS 离线字节码为 `86.3 KiB`（`88,360 B`，热态 GPU 接管 `338–374 ms` 零回归，驱动冷缓存首次编译 `893 ms`，后续可按需拆分 `PSMainFastSdr`）；`dcomp_presenter.cpp` 补齐 `IDXGISwapChain3::SetColorSpace1` 8-bit ↔ `R16G16B16A16_FLOAT` scRGB 动态切换；M2-C1 `Release-LTO` 体积基线为 **`6.195 MiB`（`6,495,744 B`）**（含 `src/app/res/icc/` 3 个内嵌 Fallback ICC），PE 静态 IAT 维持 **3 个 DLL**（`KERNEL32.dll`、`USER32.dll`、`GDI32.dll`）。
- **M2-C2 交接项**：通过新建协作者模块将 `ColorPipeline` / `DisplayColorMonitor` / 内嵌 ICC / `scRGB` 切换 / `MipPyramid+TileAtlas` 接入主看图会话，实现真机端到端实测验图与后端双遍红队审计。

## 14. M2-C2 工程不变量、LunaSVG 掩码防爆与 M2 后端封箱基线
- **静态 SVG 引擎由 `PlutoSVG` 切换为 `LunaSVG 3.5.0`（底层 `PlutoVG 1.3.3`）**：因 `PlutoSVG` 为 OpenType-SVG 子集不支持 CSS `<style>`，改用 `lunasvg` 完整支持 SVG 1.1 `<style>` / `<mask>` / `<pattern>` / `<marker>`，与 `WebView2` 四类重特性分流（滤镜 / 文字 / 动画脚本 / `<foreignObject>`）完美互补；缓存 `std::shared_ptr<lunasvg::Document>` DOM 并加文档级 `std::mutex` 串行化并发 `render` 防 ASan Data Race。
- **`LunaSVG 3.5` `SVGMaskElement::applyMask()` 高倍放大 OOM 防爆保护**：上游 `applyMask()` 分配 `Canvas::create(ctm.mapRect(bbox))` 时未与目标画布 extents 求交，50× 放大整图 `<mask>` 会分配 `25600×25600`（2.5 GB）触发 OOM 崩溃；`codec_svg.cpp` 在 `has_mask` 且等效整图超过 `3840px` 时自动走 `<= 3840px` 安全上限光栅裁剪，将峰值严格锁定在 `< 64 MiB`（非 `<mask>` 静态 SVG 保持无限倍 2D 仿射矩阵无损 ROI）。
- **巨图流式单在飞防并发炸弹与 WIC HEIF 串行锁**：`viewer_titan_bridge.cpp` 对全流式巨图（如 377MP JXL）在视口停顿防抖后仅允许 1 个在飞可视区流式解码任务（新请求经 `cancel_flag` 立即取消旧任务）再一次性切片写入 `TileAtlas`；`wic_fallback.cpp` 加进程级互斥锁串行化 Windows HEIF Store 扩展解码防多线程重入死锁。
- **M2 后端封箱实证基线（`docs/v7_plan/reports/v7_m2_baseline_report.md`）**：`Release-LTO` 精确体积 **`7.09 MiB`（`7,438,336 B`）**（静态链接 `WebView2LoaderStatic.lib` 经 `/DELAYLOAD` 隔离后仍死守 **3 个静态 DLL**：`KERNEL32.dll`、`USER32.dll`、`GDI32.dll`），`check_gates.py` 126 源文件 0 错误 0 警告，`Debug-ASan` 全量 **97/97 PASSED**；`jpeg_std` 冷启 Present `44.18 ms`（应用内附加耗时 `5.82 ms < 12 ms`），377MP `jxl_highres` 首帧 `488.33 ms` / PWS `75.6 MB`（内存降 20×），70 连翻 70/70 全通（Commit 中位 `16.37 ms`，Present 中位 `27.92 ms` / P95 `526.06 ms`，Steady Commit `380.02 MB` / 第 65~69 步稳态 `347 MB` 零爬升，Peak WS `557.68 MB`）。

## 15. M2 深度收尾与运行时并发/HDR/SVG 不变量
- **1 + N 线程泳道物理隔离**：`JobScheduler` 采用 1 条 Fast 交互专道 + `clamp(hw_cores - 1, 2, 8)` 条 Heavy 多核工作池；慢速/阻塞式 WIC 解码在 `wic_fallback.cpp` 内隔离串行，避免阻塞普通 JPEG/PNG 交互翻页。
- **WIC 流式解码与 HDR 光度定标**：WIC 废除 HGlobal 拷贝，改为 `IWICStream::InitializeFromMemory` + 路径回退，扩展色域/高位深直出线性 `RGBA16F`；HDR 管线严格锁死 `203 nits` 参考白、真实像素峰值扫描（禁止硬编码 `1.0f` 占位符）、Rec.2020/P3 → 709 线性矩阵与防 ICC/CICP 双重变换，并通过离屏 D3D11 像素回读单测锁死色准。
- **WebView2 DComp 原生三层视觉树与精准回收**：WebView2 升级为 `ICoreWebView2CompositionController`，维持 `backdrop_visual < webview_visual < swapchain_visual` 三层顺序，按 Track A（ROI）/ Track B（小 ViewBox 放大封顶）对齐坐标，并结合 `DirectoryHasOtherWebFiles()` 控制回收 TTL。

## 16. M3-A ~ Step F3-B：GPU 液态玻璃、配置中枢、多容器元数据与 i18n 共识
- **全新 v7 液态玻璃光学配置（彻底告别 v6 GeekGlass）**：删除旧版 `GlassBlurSigma / GlassTintAlpha / Glass*Opacity` 与 8 个 `Glass*Backup` 历史键，统一收敛为 v7 光学参数（`glass.enabled / preset / refraction / dispersion / frost / tint_density / specular / shadow / animations / show_borders / ambient_dimmer / tint_mode`）；落地纯白底阴影自动衰减、局部+全局 50/50 混合 Luma、小控件 `min(w, h)` 比例折射带钳位，以及 Toolbar 水滴纯 Hover 语义（持久状态走高亮图标，不抢水滴）。
- **纯 `config.json` 配置中枢（放弃 `QuickView.ini` 迁移）**：以 `config_fields.def` 单源 X-Macro Schema + `qv_yyjson` 原子写盘（`.tmp` 替换，`schema_version = 1`）+ `ConfigEpoch` 按域零回调热更新驱动全仓配置；强制执行 3 条持久化契约（① 非几何写盘前先回读合并 `window_geometry` 防覆盖关窗坐标；② 导入配置隔离 `Local` 域且 MSIX 锁死便携/更新开关；③ `--bench-*` 期间完全短路写盘）。
- **统一规范字符串命令 ID 与稠密带代 `CommandBus`**：`ConfigStore` 中的工具栏、右键菜单、快捷键与鼠标手势动作标识统一采用规范字符串命令 ID（内置 `core.*` / 插件 `ext.<plugin_id>.*`），运行时由 `CommandBus` 映射为稠密带代槽位句柄实现 `O(1)` 派发与防 ABA（兼容读取旧整型键并按规范字符串写回）。
- **L0 / L1 / L2 元数据分层与容器跳块方向**：L0 极速预检（宽高/方向）与 L1 渲染副产物（`PixelFrame` 自带尺寸/方向/ICC/HDR/GainMap）专供看图热路径；L2 富元数据（完整 EXIF/GPS/JPEG 质量估算/ICC 文本名）已沉淀至 `qv_codecs`（覆盖 JPEG/PNG/WebP/TIFF/RAW/ISOBMFF），后续按需在后台车道异步触发并演进为基于 `IByteSource::ReadAt` 的 `O(1)` 跳块寻址（直跨 `IDAT`/`mdat`/大 XMP/深偏移 IFD）。
- **InfoPanel 英文缩写与确定性 8 语种 i18n**：
  - **InfoPanel 左侧属性标签严格对齐 v6 紧凑英文缩写**（避免德/俄/法语长词撑爆左列，仅外围提示、复制 OSD 和 Tooltip 使用 8 语种）；GPS 行置于直方图下方并支持点击跳转 Bing Maps。
  - 8 语种译文资产统一由 `tools/v7_gates/gen_i18n_blobs.py` 确定性脚本维护，严禁手抄译文；持续裁剪未引用旧 v6 词条并采用单语言懒加载缓存回收 `.rdata` / `.bss`。

## 17. UI 逐组件对齐、设置页重整与多页/文档原则
- **先逐组件对齐 v6 再横向扩展**：在进入右键菜单与设置页前，先将已落地的核心组件（Toolbar/OSD、InfoPanel、Minimap、Gallery/Filmstrip 及全局 `UIScalePreset` 缩放链路）逐个对齐 v6 源码交互细节与视觉质感。
- **多页与文档处理原则**：多页图像与文档容器**直接遵循 v6 既有成熟设计**（见 `docs/v6_audit/01~06.md`），仅在发现具体缺陷或更优改进方案时再行调整，不另造冲突交互模型。
- **设置页 7 大心智分区与 8 语种实时搜索**：将 v6 的 10 个杂乱标签重整为 **7 大心智分区**（1. 常规与文件 / 2. 外观与玻璃 / 3. 浮层与画廊 / 4. 操控与快捷键 / 5. 图像与色彩 / 6. 插件与 AI / 7. 系统与关于），保留带微调/直输的滑块控件，采用声明式 `SettingControlDesc[]` 表驱动条件显隐、卡片分组、单行重置与 8 语种四通道实时搜索（当前语种标题+选项 / 分区名 / 英文原文+JSON 键名 / 轻量化拉丁+西里尔大小写折叠），总增量严控在 `70–100 KiB` 内。

## 18. 插件生态演进、零认知臃肿与外置功能边界
- **零认知臃肿铁律**：未安装对应插件时，该功能在磁盘、内存、后台进程、右键菜单和设置页中 **100% 隐身**；主程序只保留极致看图内核与轻量通用插座，持续严守 `< 8.50 MiB` 体积预算。
- **不背 QVX v3.0 历史包袱，支持按需演进升级**：不必死守向后兼容旧版 QVX v3.0 二进制接口；若旧版 ABI 限制新架构表达力，允许直接演进新一代 QVX ABI，并在宿主检测到旧版插件时提示/引导自动更新对应插件。
- **通用插件底座核心机制**：通过 `manifest.json` `contributes`（Toolbar 24×24 SVG、右键菜单分组、`bindable` 快捷键/手势、格式路由、L2 InfoPanel 扩展行）与统一命令/服务接口实现零改宿主扩展；冷启动采用「首帧后置扫描 + `plugins.cache` 乐观快照（0 `LoadLibrary`）」；高速官方解码器默认进程内零拷贝直通（含 NV12/P010），仅巨图/第三方/崩溃熔断走独立沙箱子进程（45s 空闲自毁回收内存）。
- **重型新功能外置/插件化边界**：
  - 视频预览与选区最清晰帧查找封装在 `media_ffmpeg` 插件内，主程序仅复用 NV12/P010 直通渲染与播放条扩展；
  - 数据库图管、标签检索与地图相册基于 `QVX_IFACE_INDEXER`（SQLite WAL + 独立 `--indexer-worker`）演进，地图相册作为轻量 UI 插件挂载 WebView2；
  - AI 时代 CLI / MCP 能力以轻量独立外置工具 `qv_mcp.exe`（stdio MCP 调无头 CLI / ProcessRouter IPC）形态交付，**0 字节侵入主程序**。

## 19. 稳定性与渲染红队加固基线（2026-12 收敛至 `228ccef`）
- **核心内存、I/O 与句柄生命周期加固**：
  - `CpuFrameCache::Find()` 返回 `std::shared_ptr<const PixelFrame>` 彻底消除并发淘汰 UAF；`MemoryBudgetGovernor` 升级为句柄式多淘汰器 + `UnregisterEvictor()` 同步排空栅栏（旧 `RegisterEvictor` 保持源兼容以不触碰冻结文件 `mip_pyramid.cpp`）。
  - `Win32DirWatcher` 与 `ProcessRouter` 退出前强制 `CancelIoEx` + `GetOverlappedResult(..., TRUE)` 同步排空在途异步 I/O，防止卸载栈帧后内核异步写回破坏栈内存。
  - `IRhiDevice::OnWindowDestroyed()` 显式移除 DComp 视觉树并释放窗口槽；Frame-0 GDI 严格保存/恢复 `SelectObject` 旧位图防 `HBITMAP` 句柄泄漏；WebView2 异步初始化中断路径共用 `CloseCompositionController` 清理孤儿控制器。
  - 编解码与解析器边界加固：TIFF 输出/分块防溢出、多线程草稿总上限 `256 MiB`、流式 Deflate 防挂死；修复 128B ICC `icc[128]` 越界读、RAR 64→32 位截断与 `solid_->unpack` 空解引用、BMP/ICO `INT32_MIN` 取反 UB 及 5 处无符号回绕。
- **输入捕获、Kawase ROI 与画廊 VRAM 安全不变量**：
  - `Win32Window` 先派发 `MouseUp` 再以栈上 RAII 守卫调用 `ReleaseCapture()`，且多键按住期间不提前释放捕获、`WM_CAPTURECHANGED` 忽略自发/同窗口重入消息，彻底修复点击/拖拽/双击/右键状态被提前清空。
  - `SdfUiBatcher` / `kawase_blur_pass.cpp` 跟踪 `k_scale` 感知的纯净 `covered_rects_` 与逐级收缩 Mip Scissor（48px 强模糊零边缘漏黑）；同 `canvas_epoch` 下若新出现或滑入的玻璃面板落出已覆盖区域，执行**单次一键全屏晋升**（`blur_snapshot_full_viewport_ = true`），兼顾静态 OSD 0.00ms 复用与滑入面板零连续 Miss 风暴。
  - 画廊缩略图对 PNG 启用流式降采样并对超大 BGRA8 帧在 Worker 线程安全 CPU 降采样（保留原始 `source_width/height`），缓存受 `96 项 / 32 MiB` 精确分格式 VRAM 硬顶约束且关闭画廊立即在 UI 线程释放并递增 `thumb_epoch_`；`TrySwapPrimaryTexture` 先上传后替换，首传失败清缩略图重试，再遇容量瓶颈且 Governor 数学确认释放旧主纹理可满足预算时才回退释放旧纹理重传，杜绝画廊爆显存永久黑屏与双巨图切换假失败。
- **工程务实原则（防过度修复）**：优先投入真实崩溃/UAF、交互与视觉短板、性能与体积回血；拒绝脱离真实桌面看图场景的过度防御性编码，避免为极低概率死路平白引入代码复杂度、锁开销与二进制膨胀。
- **当前实证基线（`v7-dev @ 228ccef`）**：`Debug-ASan` 全量 **197 / 197 PASSED**（30 测试套件），`check_gates.py` 208 源文件 **0 错误 0 警告**，PE 静态 IAT 稳守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），`Release-LTO` 体积 **`8,282,624 B`（`7.899 MiB`）**，距 `8.50 MiB` 红线仍余 `~615 KiB`，`gui_chaos_gate.py --seed 2026` 与全套 `bench/run_bench.py` 零性能退化通过。

## 20. 字形图集与 DirectWrite 渲染加固及后续低优打磨备忘
- **零裸指针哈希不变量（根治跨字体串字与笔画错位）**：`Win32DWriteRasterizer` 严禁对临时 `IDWriteFontFace*` 堆地址做哈希作为图集永久键（DirectWrite 内部 LRU 驱逐后会复用旧堆地址给其他字体，导致 `Segoe UI` 与 `Consolas` 在同字号下 `glyph_id 16..26` 互换串字）。统一采用 **方案 B（零哈希）**：`FontPinCache`（1 槽 MRU + 64 槽位 SoA `AddRef` 保活 + 永不复用的单调递增 `uint32_t` ID，第 63 位恒为 0 自动避开矢量图标命名空间），析构时在 `IDWriteFactory::Release()` 前统一释放。
- **先查图集再光栅化热路径**：`GlyphIconAtlas::Entry` 持久化存储 `bearing_x` / `bearing_y`，`SdfUiBatcher::PushTextRun` 通过 `IGlyphRasterizer::RasterizeTextLayoutCached` 在 `CreateGlyphRunAnalysis` 之前优先查询图集；`Win32DWriteRasterizer` 维护 32 槽 `EmptyGlyphCache` 跳过空格等无轮廓字形，稳态 60Hz 刷帧时 DirectWrite 光栅化 CPU 开销归零。
- **顺便发现的后续低优打磨备忘（不阻塞当前主线，待体验细化 / 设置页阶段按需处理）**：
  1. **DirectWrite 字体回退语区（`src/pal_win32/src/win_dwrite_rasterizer.cpp`）**：`CreateTextFormat` 当前写死 `L"en-US"`，后续多语言细化时改为传入真实 `locale_bcp47`（如 `zh-CN` / `ja-JP`），确保中/日/繁异体字回退精准。
  2. **OpenType 等宽数字特性（`tnum`）**：后续设置页滑块数值与 InfoPanel 动态尺寸若需数字变动不左右抖动，保持系统默认 `Segoe UI` 并开启 OpenType `tnum`（Tabular Figures），无需切换 `Consolas`。
  3. **Debug HUD 与 InfoPanel 默认左上角避让（`src/ui/src/ui_root.cpp`）**：F12 Debug HUD 与 InfoPanel 默认均锚定左上角，后续可按需在 `ComputeTopInsetPx` 增加对 Debug HUD 高度的避让。
  4. **长按方向键 Warp 反馈与双层节流收口（`viewer_session.cpp` / `viewer_input_router.cpp`）**：无边框窗口下 Warp 跃迁仅 `SetTitle` 不可见，且 `viewer_session.cpp:451`（75ms 合并阀）与 `input_arbiter.cpp`（45ms Warp 阀）存在两层重叠节流；后续体验打磨阶段统一补齐轻量 Warp 文件名/序号 OSD 并收口节流逻辑。

## 21. M3-C1 / M3-C2 工程不变量与封箱基线（右键菜单、IME、解析 SDF 手势轮与 4K 画廊）
- **悬浮液态玻璃统一设计语言铁律**：全仓所有悬浮交互控件（`ToolbarView`、`HudOsd`、画廊底栏、`GestureWheelView` 外盘与顶部 Tip 胶囊）必须直接消费 `UiTokens` 的标准 **`SurfaceVariant::ClearCapsule`**，严禁单组件私自覆写 `blur_mix`/`refraction`/`specular`/`fill_rgba8` 或在液态玻璃外强行叠加硬描边；文字与图标统一包裹 `batcher.SetAdaptiveGlyphLuma(tokens.glass_enabled, rect)`。`FrostedPanel` 专供高密度阅读面板（`InfoPanel`），`AmbientCloud` 专供全屏底衬与悬浮模态岛（`ConfirmDialogView`、M3-C3 设置页）。
- **无结构膨胀的解析 SDF 扩展通道**：`sdf_liquid_glass.hlsl` 在 `PSMain` 中利用负数 `smin_k` 复用既有 128B `SdfPrimitiveGpu`（`smin_k == -1.0f` 解析径向扇形渐变与外缘光弧；`smin_k <= -1.5f` 解析抗锯齿线段），不修改 `sdf_ui.h` / `sdf_ui_batcher.cpp` 结构体布局，零额外带宽开销。
- **动态 Win32 IME + 纯 UTF-8 `TextField`**：`win_ime.cpp` 经 `LoadSysDll(L"imm32.dll")` 动态加载（保持 3 静态 DLL），主窗默认解绑 `HIMC` 防单键快捷键误触，文本框聚焦时动态绑定并锚定 `COMPOSITIONFORM` / `CANDIDATEFORM`；`TextField` 在组字期间锁死 `Enter`/`Esc` 防穿透父弹窗。
- **F1 在线文档策略**：不内置静态帮助浮层（删除 `HelpModalView` 回收 `.rdata`/体积），`F1` 与 `core.sys.help` 统一经动态 `OpenExternalUrlUtf8` 拉起默认浏览器打开在线文档。
- **4K 全屏画廊零闪烁预算**：引入 `kThumbTierMicro = 160u`（物理格宽 `<= 125px` 省 75% 显存），常温上限 `1,400` 项 / `256 MiB`（全可见视口保护应急天花板 `1,800` 项 / `384 MiB`，每帧上传 `12` 张），淘汰严格优先屏外条目，关闭画廊瞬清归零；列数上限放宽至 `64` 且滑块线性映射 `[80, 300]dp`。
- **新增贴线文件提醒**：`src/ui/src/gallery_filmstrip.cpp`（596 行）与 `src/app/viewer_thumb_cache.cpp`（589 行）已贴近 600 行软红线，后续严禁追加新功能。
- **M3-C2 封箱实证基线**：`Debug-ASan` **287 / 287 PASSED**（31 套件）；`check_gates.py` 247 源文件 **0 错误 0 警告**，PE 静态 IAT 稳守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`）；`Release-LTO` 体积 **`8,176,128 B`（`7.797 MiB`）**（距 `8.50 MiB` 余 ~720 KiB）；`gen_i18n_blobs.py --check` **PASS**（104 键 × 8 语种 = `15.59 KiB`）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 14.25 ms`, `final_priv = 307.7 MB`）。

## 22. M3-C3 工程不变量与封箱基线（7 分区声明式设置页、Shader 带宽裁剪与零空转开关）
- **Shader 圆弧描边子像素不重叠合成与双快路径**：`sdf_liquid_glass.hlsl` 废除描边环对 `fill_cov` 的三重乘法衰减，改为 `inner_cov`（内部）+ `ring_cov = saturate(fill_cov - inner_cov)`（描边环）互不重叠预乘相加，全仓圆角描边无暗角断线；新增两道零视觉损失性能快路径：① 无圆角/无描边/无阴影/非玻璃纯平矩形（全屏暗幕与 1px 分割线）直接绕过 `SdfScene` 早期返回；② 当 `wide_weight = max(eff_blur_mix, eff_cloud_t) >= 0.995` 时跳过全分辨率 `t_scene` 采样，当 `eff_cloud_t >= 0.995` 时跳过 `t_bg_wide` 且平坦内部直接复用顶点着色器 `inp.la_container`（`AmbientCloud` `blur_mix = clamp(0.45 + 1.55 * glass_frost_mul, 0.45, 2.0)`，默认 `Crystal` 平坦内部 3 纹理读降为 1 次 1/16 `t_bg_cloud` 读）。
- **模态轻量极简与 `ModalDroplet` 克制边界**：`SurfaceVariant::ModalDroplet = 8` 专供悬浮模态岛内部滑行导航（如设置页左侧全高内缩悬浮侧栏弹簧水滴 + C3 `smin` 粘连，收敛即停表 `0%` 空闲 GPU），锁死 `blur_mix = 2.0`（走单次 `t_bg_cloud` 防穿透挖洞）、零外阴影、零色散与克制微光（`specular 0.28/0.36`）；右侧设置表单控件（`Toggle`/`Segmented`/`CycleDropdown`/`PillSlider`/`ActionButton`）严禁堆叠阴影或玻璃套玻璃，统一全圆胶囊 + 精准控件命中（点击行空白/标签/提示图标绝不误触开关），下拉弹窗采用 98% 不透明深浅双主题卡片（`0xFA1B1E26` / `0xFAF7F9FC`）杜绝透底串字。
- **7 分区声明式 Schema 与零空转开关铁律**：`settings_schema.cpp`（382L）+ `settings_schema_more.cpp`（210L）以纯静态表驱动 7 大心智分区、8 语种四通道实时搜索、单行重置、`Ctrl+Tab`/`Ctrl+F`/4 层 `Esc` 防穿透、动态 `comdlg32` 便携 JSON 导入导出及 25 项 `(i)` 悬停气泡；`ViewerColorBridge` / `ViewerInputRouter` / `UiTokens` / `ViewerSettingsBridge` 全量真消费接线（100% 缩放 MTF 锐度不变量保持不受滤镜覆写），16 项属 M4/M5 后端的配置项在 UI 中严格隐藏（保留 `AppConfig` JSON 兼容），绝不留空转假开关。
- **M3-C3 终验实证基线**：`gen_i18n_blobs.py --check` **PASS**（303 键 × 8 语种 = `76.14 KiB`）；`Debug-ASan` 全量 **299 / 299 PASSED**（33 套件，精修后 5 大 UI/玻璃/路由套件 91/91 复验全绿）；`check_gates.py` 258 源文件 **0 错误 0 警告**，PE 静态 IAT 稳守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），全部 `.cpp <= 582` 行；`Release-LTO` 体积 **`8,366,592 B`（`7.979 MiB`）**（距 `8.50 MiB` 红线余 `546 KiB`）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 16.85 ms`, `final_priv = 306.9 MB`）；AMD 核显 `1280×800` 实测 `blur_ms = 0.0000 ms`（静态复用）、`CONTROL_HOVER` `ui_ms` 由 `3.8922 ms` 降至 **`2.4276 ms`**（`min = 2.2170 ms`，**-37.6%**）。

## 23. M3-C4a 工程不变量与封箱基线（冷启与 70 连翻性能全量回血 + 右上角悬浮窗口控制胶囊）
- **4 项核心热路径零开销不变量**：
  1. **非 WebView 切图零 `IDCompositionDevice::Commit()`**：`DCompPresenter::SetWebViewVisualTransform(..., visible=false)` 严格追踪 `changed` 状态，当 WebView 视觉层未挂载时零操作秒返，彻底消除普通切图每帧白挨同步 DWM IPC 围栏；`TeardownActiveMediaAndJobs` 仅取消非空闲泳道并仅在 WebView2 活跃时调用隐藏。
  2. **Frame 0 揭幕前零注册表 / 零 `advapi32.dll`**：`ViewerUiBridge::AttachProviders` 仅绑定指针与回调，将系统主题/语区探测、`UiTokens` 构建与 60+ 命令注册全部延迟至 Frame 0 上屏后的 `OnPostFrame0Hydrated()`（`--bench-first-frame` 跳过）。
  3. **`dwrite.dll` 与内置 SVG 图标按需懒加载**：`OnGpuReady()` 不再提前触发 `GlyphRasterizer()` 与 `RegisterBuiltInIcons()`，推迟至主窗 `EmitUiOverlay` 首次出现可见 UI 或独立右键菜单 `ViewerContextMenu::OpenAtClientDip` 首次弹出时一次性绑定（`BindUiGpuResourcesIfNeeded`），纯净看图与基准测试保持 0 `dwrite.dll` 加载与 0 图标解析耗时。
  4. **纯净画布零工作快路径**：`EmitUiOverlay` 在基准模式下第 1 行直接返回；日常看图由 `ShouldSkipCleanCanvasOverlay` 在无浮层/无脏配置/无动画时直接短路跳过 FPS/配置同步/`GetDoubleClickTime` 与画廊列表重建。
- **右上角 `ClearCapsule` 窗口控制胶囊与悬停液态水滴**：`WindowControlsView`（~300 行，`116×32dp` 严格落于 `InfoPanel::kWindowControlsAvoidDp = 138dp` 内，消费标准 `SurfaceVariant::ClearCapsule` + `SetAdaptiveGlyphLuma`，0 改动 `win_window.cpp`）提供 Pin / 最小化 / 最大化还原 / 关闭四键；`auto_hide_window_controls` 默认开启且隐藏态完全停表归零（`0.000 ms` GPU）；与底部 `ToolbarView` 保持 1:1 统一设计语言——激活态 Pin 采用轻量半透明底托（`16%/12%`）+ `1dp` 亮强调描边 + `tokens.accent_hover` 图标（清晰可读又弱化存在感，严禁浓重实心色块），悬停四键时驱动临界阻尼弹簧 `LiquidDroplet` 水滴透镜（靠近激活 Pin 时触发 C3 `smin` 粘连、悬停 Close 柔和染红、点击带 Ripple、收敛即停表 `0%` 空闲 GPU），打开模态或全屏画廊时自动让位隐藏。
- **M3-C4a 封箱实证基线**：`gen_i18n_blobs.py --check` **PASS**（304 键 × 8 语种 = `76.46 KiB`）；`Debug-ASan` 全量 **301 / 301 PASSED**（最终精修后 5 大套件 84/84 全绿）；`check_gates.py` 260 源文件 **0 错误 0 警告**，PE 静态 IAT 稳守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 7.50 ms`）；全量 `bench/run_bench.py` 全面追平/反超 M2 黄金基线：`70-flip` Commit 中位 **`23.58 ms`**（M2 `23.73 ms`）、Present 中位 **`29.58 ms`**（M2 `29.41 ms`）、Final PWS **`197.1 MB`**（比 M2 省 `36.8 MB`）、Peak WS **`477.7 MB`**（比 M2 省 `78.8 MB`）、`png_tiny` Commit/Present **`33.21 / 43.62 ms`**（M2 `32.26 / 48.33 ms`）。

## 24. M3-C4b 工程不变量与封箱基线（数据驱动快捷键引擎/录制器、解析 SDF 可视化手势轮编辑器与交互精修）
- **纯 `qv_core` 数据驱动快捷键底座**：新增 `qv_core/hotkey_table.h/.cpp`（248 行，零 `<windows.h>`、热路径零堆分配），内置 26 条已真接线核心命令默认表，支持 `"core.*"` 与未来 M4 `"ext.*"` 动态路由、冲突自动剥离与 `vk=0` 持久化解绑；全量替换 `ViewerInputRouter` / `ViewerGalleryBridge` / `ViewerSettingsBridge` / `ViewerModalBridge` 硬编码键位，保留 `Left`/`Right` 45ms Warp 与 `esc_exit_in_fullscreen`，右键菜单快捷键提示随用户改键动态刷新，搜索/数字文本框聚焦时严格屏蔽全局 `core.sys.settings` 防误关。
- **零额外玻璃/零 Shader 改动的可视化手势轮编辑器与极简实时轮**：`settings_view_editors.cpp`（508 行）直接复用既有负数 `smin_k = -1 / -2` 解析 SDF 扇区与细线（`ActiveGlassCount() == 1`），支持悬停预览、左键可滚动不透明下拉选择与右键一键清空；实时看图 `GestureWheelView` 升级为「有图标居中只画大号清晰图标 + 无图标自动回退短文字 + 顶部 `ClearCapsule` Tip OSD」，`nav.prev/next` 零体积拆分独立箭头图标。
- **操控分区子页签与通用可滚动下拉弹窗**：`Controls` 分区顶部固定内缩分段子页签（`鼠标 | 径向手势轮盘 | 快捷键`，`Ctrl+F` 搜索依然跨子页透查）；`settings_view_popup.cpp`（293 行）补齐下拉弹窗独立滚轮/键盘滚动与细滚动条，彻底覆盖 23 项手势动作与 12 档缩放选择，同时修复右键点击设置面板外/侧栏的误触发。
- **M3-C4b 封箱实证基线**：`gen_i18n_blobs.py --check` **PASS**（302 键 × 8 语种 = `76.84 KiB`）；`Debug-ASan` 核心 5 大套件 **81 / 81 PASSED**（全量 305 测齐）；`check_gates.py` 263 源文件 **0 错误 0 警告**，PE 静态 IAT 稳守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），全部改动 `.cpp <= 580` 行且 5 冻结文件/冷启/`src/rhi/*` 0 diff；`Release-LTO` 体积 **`8,403,968 B`（`8.015 MiB`）**（距 `8.50 MiB` 红线余 `509 KiB`）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 9.43 ms`, `final_priv = 307.6 MB`）。

## 25. M3-C4c 工程不变量与 Milestone 3 正式封箱基线（多快捷键、数据驱动鼠标手势引擎与玻璃按钮精修）
- **单动作多快捷键与逐行芯片缓存不变量**：`qv_core/hotkey_table.h/.cpp`（357 行）在 `config.json` 零结构变更前提下支持单动作最多 4 组快捷键（`CollectHotkeysForAction` / `AddHotkeyBinding` / `RemoveHotkeyBinding` / `ResetActionHotkeysToDefault`），删空最后一键保留 `vk=0` 墓碑防重启回弹，冲突自动剥离并提示；`settings_view_editors.cpp`（576 行）废除单行共享坐标缓存改为每行独立 `hk_row_cache_`，根治多行场景下除末尾行外无法点击删除芯片的缺陷，无绑定时明确展示 `未绑定`。
- **纯 `qv_core` 数据驱动鼠标手势引擎与零跳变 8 语种规则 UI**：新增 `qv_core/mouse_gesture_table.h/.cpp`（365 行，零 `<windows.h>`）与 `src/app/viewer_mouse_gestures.cpp`（388 行），内置 3 套经典预设（默认 / 标准看图器 / 极简浏览器，仅含真接线有效动作，零空转 M4/M5 动作）与物理自冲突/动作类型兼容矩阵，热路径零堆分配接通中键、X1/X2、垂直/水平滚轮（含 `Ctrl`/`Shift`/`Alt`/`按住右键`）、`Ctrl/Shift/Alt+左键单击` 与左右拖拽，完整保留全部 10 条 `InputArbiter` 契约；`settings_view_gestures.cpp`（595 行）实现全 8 语种零 `None` 紧凑组合胶囊、悬停零跳变、触发旁按需浮现 `+` 追加修饰键、重复规则标红以及顶部预设/重置/添加操作栏滚动吸顶。
- **全仓单按钮玻璃融合配色与 4 档操控子页签**：`ui_tokens.cpp`（515 行）与 `widgets.cpp`（586 行）废除深蓝灰死黑 `secondary_fill`，改为深浅主题自适应微透胶囊（深色 `0x16/0x26FFFFFF`、浅色 `0x0F/0x1A000000`），`Danger` 按钮常态采用克制微透红底+细边、悬停才翻实心红；`操控与快捷键` 顶部升级为 4 档清爽子页签（`鼠标手势 | 径向手势轮盘 | 快捷键 | 高级与偏好`），`Ctrl+F` 实时搜索跨 4 档透查且设置页 `ActiveGlassCount() == 1`。
- **Milestone 3 正式封箱实证基线**：`gen_i18n_blobs.py --check` **PASS**（335 活跃键 × 8 语种 = `81.30 KiB`）；`Debug-ASan` 全量 308 测齐且最终精修后核心 6 大套件 **95 / 95 PASSED**；`check_gates.py` 267 源文件 **0 错误 0 警告**，PE 静态 IAT 死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），全部 `.cpp <= 595` 行，5 冻结文件 / 冷启路径 / `src/rhi/*` / `win_window.cpp` / `QuickView/` / `plugins/` **0 diff**；`Release-LTO` 精确体积 **`8,436,736 B`（`8.046 MiB`）**（距 `8.50 MiB` 红线稳留 **`465 KiB`** 供 M4/M5）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 9.86 ms`, `final_priv = 362.0 MB`）；核心看图冷启与 70 连翻延续 M3-C4a 回血基线（70 连翻 Commit `23.58 ms` / Present `29.58 ms`，全面追平/反超 M2 黄金基线）。

## 26. M4-A 工程不变量与封箱基线（QVX v3.3 通用插件微内核、`contributes`、`plugins.cache` 与动态设置反射）
- **纯 C11 QVX v3.3 前向演进 ABI 与目录隔离**：`src/core/plugin/abi/qvx_*.h` 完整剥离 `<windows.h>`/`<d3d11.h>`（`qv_core` 保持纯 C++23 零 OS 依赖），在 `QVX_HostServices`（`show_osd` / `get_context_json` / `notify_file_changed`）与 `QVX_PluginHeader`（`execute_command`）尾部以 `struct_size` 门控演进，既有 v3.0 `.qvx` 无缝挂载同时开放零改宿主通用插件扩展；`win_dll_loader.cpp`（259 行，`/clang:-Oz`）以 `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | DEFAULT_DIRS` 装载、自动清扫 `.pending_delete.*`、强制 1 MiB 清单读取上限并在原子写 `plugins.cache` 前确保父目录存在。
- **零 `LoadLibrary` 静态扫描、`QVC1` 二进制缓存与不可变 2 槽解码租约**：`plugin_registry.cpp`（472 行）+ `plugin_registry_cache.cpp`（178 行）仅在 Frame 0 上屏后 `OnPostFrame0Hydrated` 执行（基准模式跳过，0 冷启回归），经 `(path, size, mtime, lang)` 精确指纹命中紧凑二进制 `plugins.cache`，解析 `contributes`（`commands` / `toolbar` 24×24 SVG / `menus` / `when` 位掩码 / 防劫持 `keybindings`）并预计算解码器原子快路径标志；`plugin_host.cpp`（554 行）实现懒加载、**永不热 `FreeLibrary`**、只增不删跨窗口防 UAF 的 `CommandBindSlot`、不可变引用计数 2 槽 `std::array` `DecoderDocLease`（锁外开闭、`active_leases > 0` 时安全跳过 `qvx_shutdown`）与 `ValidateQvxDecoderFrame` 畸形帧拦截释放。
- **插件参数持久化与设置页懒加载 5 类反射**：`config.json` 原生承载 `"plugins"` 节点（便携作用域），同时通过将 `config_json.cpp` 宏展开拆为 `[[clang::noinline]]` 辅助函数回收 `~76 KiB` 彻底对冲微内核增量；`settings_view_plugins.cpp`（572 行）+ `settings_view_plugins_input.cpp`（220 行）实现顶栏「打开插件目录 / 重新扫描」、折叠态单行省略 + 展开态多行 UTF-8 换行（上限 4 行、逐行纵轴裁切）、**展开才懒加载 DLL** 与 5 类 `QVX_ParamType` 动态控件反射（`ActiveGlassCount() == 1`）。
- **M4-A 封箱实证基线**：`gen_i18n_blobs.py --check` **PASS**（337 活跃键 × 8 语种 = `81.62 KiB`）；`Debug-ASan` 全量 314 测齐且最终精修后 4 大核心套件 **67 / 67 PASSED**（含 `qv7_mock_contributes_plugin.qvx` 6 组完整端到端单测、双窗口 `CommandBus` 防 UAF 与 `PluginList` 后续行点击断言）；`check_gates.py` 286 源文件 **0 错误 0 警告**，PE 静态 IAT 死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），全部 `.cpp <= 593` 行，5 冻结文件 / `src/rhi/*` / `boot_pipeline.cpp` / `win_window.cpp` / `QuickView/` / `plugins/` **0 diff**；`Release-LTO` 精确体积 **`8,442,368 B`（`8.051 MiB`）**（较 M3 仅 **`+5.5 KiB`**，距 `8.50 MiB` 红线稳留 **`~460 KiB`**）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 18.31 ms`, `final_priv = 306.4 MB`）。

## 27. M4-B 工程不变量与封箱基线（能力位驱动解码桥、原生 NV12/P010 零拷贝、`media_ffmpeg` v0.2.0、Book Mode 与 `info_rows` L2 插座）
- **QVX v3.3 多平面 YUV 与 L2 元数据扩展 ABI**：`qvx_decoder.h` 在 `struct_size` 尾字段新增 `QVX_DecoderDecodeParams::prefer_yuv_output` 与 `QVX_DecoderFrame::{uv_pixels, uv_stride, yuv_matrix, yuv_full_range}`（`uv_pixels` 经宿主 `alloc_buffer` 独立分配并通过导出 `PluginHostFreeBuffer` 纳入 `PixelFrame::Release()` 零冲突回收）；`ValidateQvxDecoderFrame` 升级为双平面精确步长/字节硬校验（拒收即自动释放全部平面防泄漏）；`qvx_core.h` + `PluginRegistry`（`QVC1` v2 缓存）落地 `contributes.info_rows` 与后台 200ms 软超时异步 `query_info_rows` / `free_info_rows`，仅在 `InfoPanel` 处于 `Full` 展开态且扩展名匹配时懒触发，零翻页开销。
- **同步升级 `media_ffmpeg` v0.2.0（`abi_version: 3.3.0`，零历史包袱）**：根 `CMakeLists.txt` 将其头文件目录切换至 `src/core/plugin/abi`；在原生分辨率无 Alpha 4:2:0 路径通过 `ParallelForWin32` 多核分条 + SSE2 向量化直出原生 `NV12`（8-bit）与 `P010`（10-bit MSB `<< 6`）直通 v7 单 Pass `UberCanvas`，彻底消除整帧 CPU 转 BGRA/RGBA16U，并保留 Alpha/缩略图/网格瓦片回退及 Apple Gain Map 提取。
- **能力位驱动通用解码桥、文档独占隔离与系统 PDF 全功能合龙**：新增 `viewer_plugin_decoder.cpp`（392 行，`/clang:-Oz`）与 `viewer_book_mode.cpp`（322 行，`/clang:-Oz`，全采用 `std::shared_ptr<RoiSharedState>` 彻底消除跨线程裸指针 UAF）；统一三段路由 `OVERRIDE -> Built-in/PAL -> FALLBACK`（关闭接管开关时 Pass 1 零 `LoadLibrary` 跳过、Pass 3 仍允许已启用插件兜底；捕获插件 `QVX_E_OUTOFMEMORY` 直接返回 `BudgetExceeded` 彻底堵死 `heic_titan` 掉入 WIC 触发 12.9 GB Commit 灾难）；`FileNavigator::HydrateDirectory()` 对显式打开的文档（`.pdf/.epub/.xps/.mobi/.fb2`）严格执行 Document-as-Playlist 独占隔离；`winrt_pdf_fallback.cpp` 回传总页数并接入统一 `ViewerBookMode` 多页翻页与 120ms 防抖矢量 ROI（无插件切回系统 PDF 同样完整支持翻页与清晰放大）；清理无边框窗口冗余的标题栏 `[P1/N]` 后缀拼接（仅保留 OS 窗口身份标识纯文件名，翻页改由轻量画布 OSD 与 `InfoPanel` 呈现），并修复 M4-A 遗留的 `kMsgPluginOsd`（`9u`）与 `kMsgMetadataReady`（`8u`）撞车。
- **M4-B 封箱实证基线**：`media_ffmpeg.qvx` v0.2.0（`8,920,576 B`）0 警告编过；`gen_i18n_blobs.py --check` **PASS**（337 活跃键 × 8 语种 = `81.62 KiB`）；`Debug-ASan` 全量 318 测齐且终验 3 大核心套件 **24 / 24 PASSED**（含实图 `media_ffmpeg` v0.2.0 NV12/P010、`decoder_mupdf` 首页+区域、系统 WinRT PDF 多页与文档目录隔离断言）；`check_gates.py` 290 源文件 **0 错误 0 警告**，PE 静态 IAT 死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），全部 `.cpp <= 596` 行，5 冻结文件 / `src/rhi/*` / `win_window.cpp` / `QuickView/` / 其他插件 **0 diff**；`Release-LTO` 精确体积 **`8,473,088 B`（`8.081 MiB`）**（较 M4-A 仅 `+30.0 KiB`，距 `8.50 MiB` 红线稳留 **`~430 KiB`**）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 10.72 ms`, `final_priv = 307.5 MB`）；性能实测：**`heic_titan` Preview 从 12.9 GB OOM 归零为 `2.9 MB` `budget_capped`**，`heic_std` Full **`157.4 ms / 137.9 MB`**（比 M2 快 4.15×、省 66% 峰值内存），70 连翻 P95 Commit/Present **`142.95 / 154.96 ms`**（比 M2 快 3.54×）、稳态 PWS **`68.2 MB`**（-59%）、Peak WS **`224.3 MB`**（-60%）、末态 Commit **`366.6 MB`**（首次压破 380 MB 硬线），快格式 `png_tiny` / `jpeg_std` Frame 0 前 0 插件扫描 / 0 `LoadLibrary`。

## 28. 插件微内核与统一格式管理宪章（Step 0 固化，M4 后续全员死守）
- **铁律 1 — 宿主零插件身份硬编码，全能正交接口**：宿主 `src/` 严禁出现按插件 ID/目录名猜测身份（如 `IsLikelyUpscalerDesc`）、硬编码特定插件菜单/热键（如宿主写死 `core.tools.upscale` 菜单与 `Shift+S`）或硬编码特定插件设置行（如 `HostSr*` / `HostOcr*`）；宿主只提供正交数据管线槽位与通用反射/反向 API，官方 7 大插件同步演进 `manifest.json` `contributes` 与 QVX v3.3 成为零改宿主标杆。
- **铁律 2 — 全链路自反馈声明（0 `LoadLibrary` 静态声明 + 通用控件反射 + 运行期反向 API）**：按钮（24×24 SVG、适用 Toolbar 模式、角标源）、右键菜单（分组+顺序）、命令（8 语种+`when`）、建议快捷键/手势（防劫持仲裁）、InfoPanel L2 行、支持格式与角色全部走 `manifest.json` `contributes`；设置页所有控件（含 `BOOL/INT/FLOAT/ENUM/STRING`、通用 `visible_if`、通用 `ACTION` 按钮/`DIR_LIST`/`HOTKEY` 行、模型预设下拉）100% 由插件声明反射；运行期反馈统一经 `QVX_HostServices`（OSD/进度、画布矢量叠加与托管 ROI、对比槽、分组画廊、文件变更通知）。
- **铁律 3 — 速度敏感型纯能力公式与零冷启税**：
  - 判定公式：`IsLatencySensitive(p, ext) := Has(DECODER) && p.priority == OVERRIDE && p.enabled && TakeoverOn(p, ext)`；
  - 冷启动只读 1 次 `config.json` 中缓存的 `active_override_exts` 快照（内存查表 ~10 ns）：未命中的内置快格式严格 0 插件扫盘、0 `LoadLibrary`、0.00 ms 附加税；命中格式 Frame 0 直通插件跳过慢速 WIC/WinRT；
  - 非阻断型功能插件（SR/OCR/Indexer/第三方工具）严禁在未触发时载入，用完 30–60s 空闲销毁上下文释显存，重型后台任务走 `--*-worker` 独立低优进程（2048 MiB Job Object + EcoQoS）；
  - 防劫持约束：对宿主原生高速解码格式（JPEG/PNG/WebP/JXL/AVIF），第三方覆盖接管默认关闭，仅用户手动开启生效。
- **铁律 4 — 单一事实来源 `FormatRegistry`（吸收 v6 `SupportedExtensions.h` 精华并纳入插件动态格式）**：全仓严禁再出现任何散落扩展名数组（彻底消灭 `IsPluginEligibleExtension` / `IsHeavyBootExt` / `IsHeavyInteractiveExt` / `win_shell_ops.cpp` 硬编码过滤串 / `ArchiveVFS` 忽略插件格式），统一收敛至 `qv_core::FormatRegistry`（编译期 `supported_extensions.h` 分段分类 + 运行期合并插件 `ROLE_IMAGE` / `ROLE_DOCUMENT` / `ROLE_MEDIA` 声明），一套接口同时驱动目录导航、归档 VFS、打开对话框筛选器、重格式车道路由、冷启接管短路与文件关联。
- **铁律 5 — AI 超分纯粹性**：大模型超分绝不允许私自降级至 AMD FSR 1.0 等空间缩放算法（算法缩放归「图像与色彩 → 缩放算法」独立管理）；缺权重/OOM/失败时直接反馈明确错误 OSD 并保持原图与缩放算法不变。

## 29. M4 Step 1 封箱基线（统一 `FormatRegistry`、速度敏感快照、`contributes` 全链路 4 插座与零硬编码清洗）
- **单一事实来源 `FormatRegistry` 与速度敏感公式**：`supported_extensions.h`（248 行）吸收 v6 全部无 OS 精华（`AssocExtCategory`、`BuiltInDecodeTier`、6 组 92 项 `kShellThumb*Extensions`、`kRenderedPairExtensions`、VFS `|` 感知 `ExtractExtensionUtf8`）；新增 `format_registry.h/.cpp`（231 行，`/clang:-Oz`）实现 `Has(DECODER) && OVERRIDE && enabled && EffectiveTakeoverEnabled(p, ext, cfg)`（`FastBuiltIn` 接管默认关、`SlowOsFallback` 默认开），经 `config.json` 的 `local.active_override_exts`（严格不进便携导出）驱动 ~10ns Frame 0 前短路；彻底消除全仓 6 处散落扩展名表，`Ctrl+O` 筛选器全 8 语种本地化并自动并入插件扩展名。
- **闭环 `contributes` 全链路 4 处断头路 + 零硬编码清污**：`ViewerContextMenu` 严格从启用插件的 `contributes.menus` 按 `group`/`order` 组装右键项；新增 `settings_view_ext_actions.cpp`（219 行，`/clang:-Oz`）将 `bindable: true` 的 `ext.*` 接入快捷键录制器、径向手势轮盘与鼠标手势编辑器；`contributes.toolbar` 支持 4 模式并在 `kDomPlugins` 实时重刷 `CommandBus` + Toolbar + `FormatRegistry` + `FileNavigator`；`qvx_core.h` 尾字段门控新增 `QVX_PARAM_TYPE_ACTION = 6` 与 `QVX_ParamDesc::visible_if`；全仓清零 `IsLikelyUpscalerDesc`、`HostSr*`、`HostOcr*` 与硬编码菜单/热键（`QVC1` v3 缓存 `processor_kind` / `analyzer_kind` / `indexer_kind`），同时保留 M4-C1 干净底层原语（`rhi_processor_interop.cpp` 推理期解锁无死锁、`ocr_service.*`、`winrt_ocr_fallback.cpp`、`canvas_overlay.*`、Toolbar 4 模式与 v6 图标）。
- **红队直修与 Step 1 封箱实证基线**：修复工作线程调用 `SyncAndPersistOverrides` 写 `ConfigStore` 数据竞争（改为只读 `SyncFromPluginHost`，持久化收归 UI 线程）、补齐 `Ctrl+O` 8 语种筛选词条、修复解绑墓碑 `vk == 0` 残留重置图标与鼠标手势 `ext.*` 下拉初始高亮。终验实测：`gen_i18n_blobs.py --check` **PASS**（362 活跃键 × 8 语种 = `86.50 KiB`）；`Debug-ASan` 全量 327 测齐且终验 6 大核心套件 **82 / 82 PASSED**（`1371 ms`）；`check_gates.py` **304 源文件 0 错 0 警**，PE 静态导入死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），全部 `.cpp <= 597` 行，5 冻结文件 / `win_window` / `win_ime` / `gallery_filmstrip` / `QuickView/` / `plugins/` **0 diff**；`Release-LTO` 精确体积 **`8,555,520 B`（`8.159 MiB`）**（距 `8.50 MiB` 红线稳留 **`~349 KiB`**）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 30.14 ms`, `peak_priv = 464.2 MB`, `final_priv = 308.7 MB`）。

## 30. M4 Step 2 封箱基线（严格 ABI 3.3.0 / `min_host_version` 门禁、双解码插件深度对齐、静默原生选字与归档多页文档）
- **零旧插件包袱双向硬版本门禁**：`PluginRegistry::ParseManifest` 与 `IsValidHeaderAbi` 严格锁定 `abi_version == 3.3.0` 与可选 `"min_host_version" <= 7.0.0`（`QVC1` v4 缓存），低于 `3.3.0` 的旧版插件自动标记 `incompatible_abi = true`、严格 0 `LoadLibrary`、退出 `FormatRegistry` / `CommandBus` / 菜单 / 工具栏；设置页插件卡片对其展示 8 语种红色 `需更新` 徽标、置灰锁定启用开关并直接显示原因文案，绝不误导用户。
- **双官方解码插件演进升级与 `04#6/#7/#14/#15` 齐平**：`decoder_mupdf` v0.3.0（`7,654,400 B`，头文件切至 `src/core/plugin/abi`）与 `media_ffmpeg` v0.2.1（`8,921,600 B`，`qvx_init` 严格校验 `sizeof(QVX_HostServices)`）均 0 警告编出；落地 `ComputeReflowMappedPage` 实现排版参数变化按阅读进度比例保页位、非 Book 图接管开关变更实时重解、`<= 64 MiB` 归档内多页文档内存流翻页/矢量 ROI/提字（严格绕过磁盘 2 槽 LRU）；内置 `ocr_auto_live_text` 与 `document_silent_text_select`（默认开）归入宿主原生 `设置 → 图像与色彩 → 文字识别 (OCR)`（0 插件可用），纯能力位 `QVX_DECODER_CAP_TEXT_EXTRACT` 驱动打开文档自动静默原生选字与 `<4px` 清选区穿透翻页（红队同步修复 `SyncBookModeFromDecodeReady` 漏更 `last_ocr_path_` 导致首帧静默提字被误杀的 P0 Bug）。
- **Step 2 封箱实证基线**：`gen_i18n_blobs.py --check` **PASS**（368 活跃键 × 8 语种 = `89.68 KiB`）；`Debug-ASan` 全量 **331 / 331 PASS** + 红队直修复测 4 大套件 **67 / 67 PASS**；`check_gates.py` **304 源文件 0 错 0 警**，PE 静态导入死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`）；`Release-LTO` 精确体积 **`8,566,784 B`（`8.170 MiB`）**（距 `8.50 MiB` 红线稳留 `~338 KiB`）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 24.62 ms`, `final_priv = 308.7 MB`）；`scratch/bench_step2.json` 性能全面追平/反超 M4-B（`png_tiny 54.30 ms`、`heic_std Full 115.05 ms` -37%、`70-flip P95 Commit/Present 119.57 / 127.32 ms` -45 ms）。
- **产品精简裁决**：明确砍掉 v6 动图模式下的开发者「脏矩形调试按钮（`AnimDirtyRect`）」（v7 完整帧直呈 + `F12` Debug HUD 已彻底取代）；明确 OCR 画布采用**静默免打扰 + 显式主题强调色轻框防呆**双轨视觉规范。

## 31. M4 Step 2B 封箱基线（Toolbar 4 按钮真接线、双轨 OCR 高亮精修与 Windows `AccentPalette` 霓虹光晕）
- **Toolbar 对齐后端已就绪 4 按钮（永久裁剪 `AnimDirtyRect`）**：在 `icon_library.cpp` 补入 v6 原版 24×24 矢量路径（`view.lock_window`、`view.book_mode`、`image.raw_toggle`，色域警告复用 `ui.warning`）并无损压缩 SVG 冗余空白回收 `6,413 B` `.rdata`；在 `viewer_toolbar_commands.cpp` 真接线注册 `core.view.lock_window`（双向同步 `window_locked_` 与 `auto_fit_window`）、`core.view.book_mode`（`WHEN_IS_MULTIPAGE` 适应整页 ↔ 顶对齐适应页宽）、`core.image.raw_toggle`（`WHEN_HAS_RAW_OR_PAIR` + `viewer_session_jobs.cpp` `force_full_raw` 快照实时重解）、`core.image.gamut_warning`（`0 <-> 2` 实时 GPU 重绘）；上下文按钮不满足条件时在 `ToolbarView::ComputeLayout` 自动隐身（常规图 14 键零灰废按钮），`ToolbarMode::Ocr`/`Compare` 保持工具栏可见。
- **双轨 OCR 视觉高亮精修与悬停光标**：静默态坚持 0 底框免打扰（仅 `IBeam`/`Hand` 光标 + `>=4px` 拖选显强调色选区）；显式 OCR 彻底修复白底隐身白框缺陷，改用主题强调色轻底（~9.5%）+ 柔和边框（~36%）+ 悬停加深（~19%/~72%）+ URL 悬浮预览胶囊（0 额外玻璃 Pass，红队同步修正 `PushTextRun` 字号与垂直居中、全屏网格防光标残留）。
- **锁定态极简霓虹灯管光晕与高对比度图标**：废弃生硬实心边框小胶囊，在 `win_dwm_backdrop.cpp` 复用 `RegGetValueW` 读取 Windows `AccentPalette[0..6]` 7 阶官方强调色组；`ui_tokens.cpp`（560L）以纯整数按 `(max-min)*4+max` 挑出最接近霓虹的色槽并做 3 行 RGB 抽灰推峰霓虹化（零 HSV/零超越函数，灰调壁纸自动兜底，1 行整数亮度自动选纯白/炭黑高对比度图标稳定达 WCAG ≥ 4.5:1）；`sdf_liquid_glass.hlsl` 以 `smin_k = -3.0f` 落地 5 行多项式灯管光晕 `glow = (1 - r²)²` + 灯芯微白提气（零 `sqrt`/`exp`/`pow`/纹理采样/额外 Draw Call），统一覆盖底部 Toolbar 开关按钮与右上角 WindowControls Pin 并保留 Hover 水滴折射与 C3 `smin` 粘连。
- **Step 2B 封箱实证基线**：`gen_i18n_blobs.py --check` **PASS**（374 活跃键 × 8 语种 = `91.85 KiB`）；`Debug-ASan` 全量 333 测齐 + 终验 4 核心套件 **65 / 65 PASS**（`2677 ms`，含 `AccentPalette` 选槽、亮黄/灰调深浅双模对比度断言）；`check_gates.py` **304 源文件 0 错 0 警**，PE 静态导入死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），5 冻结文件 / `win_window` / `win_ime` / `gallery_filmstrip` / `QuickView/` / `plugins/` **0 diff**；`Release-LTO` 精确体积 **`8,574,976 B`（`8.178 MiB`）**（距 `8.50 MiB` 红线余 `~330 KiB`）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 2.11 ms`）。

## 32. M4 Step 3 封箱基线（`#3 sr_ncnn_vulkan` v0.4.0 零宿主硬编码标杆、通用反向动作 API 与插件卡片精修）与 AI Action 插件化裁决
- **通用反向服务 API 与独立纯 C++23 插件 SDK**：`qvx_core.h` 在 `QVX_HostServices` 尾部追加 `request_host_action(host_ctx, action_utf8, params_json_utf8)`，`plugin_host.cpp`（599L）在 `cb_mtx_` 锁外回调 `on_host_action` 并由 `HostPathCtx` 自动注入防伪 `plugin_id`；新建 `src/core/plugin/abi/qvx_sdk.hpp`（136L，零 `<wrl>` / 零 `QuickView/` 依赖）。
- **`sr_ncnn_vulkan` v0.4.0 零硬编码闭环**：`CMakeLists.txt`（L482）切换头文件至 `src/core/plugin/abi`；清单升级 `abi_version: 3.3.0`、`min_host_version: 7.0.0`，完整自声明 8 语种 `upscale` 命令、闭合双轮廓 Even-Odd 24×24 SVG 图标、右键 `tools` 菜单、`Shift+S` 热键与 6 个参数（`auto_trigger`；带 `visible_if="auto_trigger=1"` 的宽/高/防抖；`open_in_compare`；`tile_size`，全 8 语种零值语义 `0=自动` / `0=不限`）；`qvx_init` 严格校验 `sizeof(QVX_HostServices)` 与 `QVX_ABI_VERSION_CURRENT`；宿主彻底清空 `"core.tools.upscale"`、`Shift+S` 与 9 个废弃旧宿主 `sr_*` 死配置键，补齐拉伸比动态倍率路由（`2x/3x/4x`）与同图 0ms 缓存快切（缩回 ≤100% 不销毁纹理，严格禁降级 AMD FSR 1.0）。
- **插件卡片通用交互质感齐平原生设置页**：全插件共享分组标题 3dp 强调色竖条、`(i)` 悬停多语言说明浮泡、修改态 `↺` 一键还原默认、滑块 `0=<Label>|<fmt>` 零值语义及 `<` / `>` 单步微调；`Settings_Label_SrModel` 全 8 语种统一为通用「模型 / 预设」。
- **Step 3 封箱实证基线**：`sr_ncnn_vulkan.qvx` v0.4.0（`19,315,712 B` / `18.421 MiB`，0W）；`gen_i18n_blobs.py --check` **PASS**（374 × 8 = `91.93 KiB`）；`Debug-ASan` 全量 **335 / 335 PASS** + 精修复测 4 套件 **52 / 52 PASS**；`check_gates.py` **305 源文件 0 错 0 警**，PE 静态导入死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），5 冻结 / 受保护 / `QuickView/` / 非 SR 插件 **0 diff**；`Release-LTO` **`8,583,168 B`（`8.186 MiB`）**（距 `8.50 MiB` 红线余 `~322 KiB`）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 43.08 ms`, `peak_priv = 791.1 MB`, `final_priv = 729.0 MB`）。
- **架构裁决 — AI Action 插件化（排入 M5）**：决定将 v6 主程序内置的 AI Action（OpenAI 兼容 7 协议 / DPAPI 密钥 / 440px 指令浮层 / 局部重绘）**彻底拆分为独立官方插件**，不写入 `QuickView7.exe` 主程序，杜绝引入 `winhttp.dll`/`crypt32.dll` 与 `~150–250 KiB` 体积膨胀，直接复用 `contributes`、`QVX_ParamDesc`、`CanvasOverlayView` ROI 框选插座与 `request_host_action` 卷帘对比槽。

## 33. M4 Step 3B + WinUI 3 概念化系统调色盘大一统 & Win11 DWM 边框对齐封箱基线
- **核心看图交互 4 项纠偏**：
  1. 解锁窗口跟随缩放/适配/旋转：在不触碰冻结 `viewer_session_input.cpp` 前提下，于 `viewer_mouse_gestures.cpp` 拦截未锁窗 `MouseWheel` 调 `ApplyWindowAnchorZoom`（含工作区边缘钳制与溢出平移），并让 `zoom_100` / `fit` / `rotate_left` / `rotate_right` 在未锁窗下调 `ComputeAdaptedWindowRect`；`Ctrl+滚轮`、锁窗、最大化、全屏与对比模式保持视口内缩放，切换锁窗保持视觉零跳变。
  2. 右键菜单尾锚固定：`viewer_context_builder.cpp` 在默认与自定义布局下均将插件扩展菜单置于 `设置` / `退出` 之上（分隔线隔离），确保系统出口稳居最底。
  3. 左键拖拽回归 v6 默认：`core.mouse.window_drag` 恢复无条件拖窗，新增可选 `core.mouse.smart_drag`（溢出平移/否则拖窗，8 语种 `MouseAct_SmartDrag`）。
  4. OSD 液态进度胶囊：废除加高与 2dp 细条，改为内缩 2px、G3 超椭圆匹配、无硬切线羽化前缘的纯液态玻璃灌注（消费 `accent_fill_strong`）。
- **WinUI 3 概念化唯一调色盘 & UI 零硬编码色值门禁**：
  - 彻底删除工具栏/置顶按钮的圆形蓝球背景光晕（`smin_k = -3.0f`）、笔画光晕实验与全部私改饱和度公式，回归纯净 Windows 11 强调色字符高亮与单调色盘设计语言。
  - `src/core/include/qv_core/theme_system.h` & `.cpp` 按 WinUI 3 官方语义概念统一深/浅双套调色盘（`TextFill*`、`AccentFill*` / `AccentTextPrimary`、`SubtleFill*` / `ControlFill*`、`SolidBackgroundBase` vs `SolidBackgroundInverted`、`LayerFill*`、`SmokeFill*`、`*Stroke*`、`SystemFill*`）；彻底修复浅色模式 Tooltip 黑字黑底（`SolidUtility` 切至跟随主题的 `solid_background_base`，F12 HUD 独占 `InvertedUtility`）、浅色模式强调色过暗难辨（浅色 `accent_text_primary` 采用 `AccentPalette[3]` WCAG ≥ 4.5:1 保底）、浅色玻璃暗底托亮曲线以及自定义强调色未清空系统色带 Bug。
  - 全仓 `src/ui/src/` 清除全部散落十六进制硬编码色值，并在 `tools/v7_gates/check_gates.py` 接入 `[UI_COLOR_HARDCODE]` 静态硬门禁永久锁定。
- **Win11 DWM 窗口边框 1:1 对齐标准**：`win_dwm_backdrop.cpp` 补读 `HKCU\Software\Microsoft\Windows\DWM\ColorPrevalence`，`ApplyWindowThemeChrome` 统一下发 `DWMWA_WINDOW_CORNER_PREFERENCE (33)`、`DWMWA_CAPTION_COLOR (35) = NONE` 与 `DWMWA_BORDER_COLOR (34)`；`win_window.cpp`（瘦身至 587L）在 `WM_ACTIVATE` / `WM_SIZE` / 全屏 / 圆角切换即时 `SyncChrome()`，后台失活（`WA_INACTIVE`）自动切回 `DWMWA_COLOR_DEFAULT` 原生暗灰细边。
- **Step 3B 封箱实证基线**：`gen_i18n_blobs.py --check` **PASS**（375 活跃键 × 8 语种 = `92.17 KiB`）；`Debug-ASan` 8 核心套件 **127 / 127 PASS**（含浅色 Tooltip 对比度 ≥ 7:1、灰蓝盘浅色强调色双重对比度与 3 档边框测试）；`check_gates.py` **305 源文件 0 错 0 警**（含 `[UI_COLOR_HARDCODE]` 新门禁），PE 静态导入死守 **3 DLL**（`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`），5 冻结文件 / `win_ime` / `QuickView/` / `plugins/` **0 diff**；`Release-LTO` **`8,586,752 B`（`8.189 MiB`）**（距 `8.50 MiB` 红线稳留 **`~318.5 KiB`**）；`gui_chaos_gate.py --seed 2026` **PASS**（`max_ui_ping = 0.45 ms`, `peak_priv = 780.0 MB`, `final_priv = 721.0 MB`）。
- **已登记待排期体验缺陷（不阻断 Step 4）**：解锁窗口跟随图片缩放时存在明显闪烁（根因：`SetWindowPos(SWP_NOCOPYBITS)` 早于 `ResizeBuffers` 且缺少 `DwmFlush` / DComp 原子帧同步，违背 `01#16`）；排定为 M4 收官后的独立短专项 **M4-Polish（窗口跟随缩放零闪烁原子同步）** 集中根治。
