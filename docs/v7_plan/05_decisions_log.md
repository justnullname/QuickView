# QuickView v7.0 工程决策与不变量日志（M0 ~ M2-A）

> 本文档记录 M0 ~ M2-A 阶段已落地并经测试验证的工程不变量。后续各里程碑与新会话必须严格遵守，禁止破坏以下约定。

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
