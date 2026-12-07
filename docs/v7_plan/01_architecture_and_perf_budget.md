# QuickView v7.0 零妥协架构设计与性能预算总方案

> **适用范围**：QuickView v7.0 重构总架构、性能与体积物理预算、渲染/解码/内存管线及工程门禁。  
> **实证基线**：`bench/v6_baseline.json`、`bench/v6_baseline_report.md`、`out/build/Release-LTO/QuickView.map` 及主机实测 QPC 数据（测试平台：Windows 10 Build 29712、AMD Ryzen 7 4800H 16 核、15.37 GiB RAM、AMD Radeon 核显 + NVIDIA GeForce GTX 1650 Ti 独显双卡 Optimus 环境）。

---

## 1. 现场实证诊断：v6 性能与体积瓶颈的真实去向

v6 的性能与体积问题并非某一个局部函数写慢了，而是**静态 IAT 过重 + 同步唤醒独显 + D2D/DComp 双重抽象 + 无统一预算的多重缓存 + 单体式 27k 行耦合**叠加的结果。

### 1.1 v6 冷启动 481~646 ms 耗时实证拆解

通过 `QuickView.exe --bench-first-frame`（传入高精度 `--bench-t0-qpc`）与宿主 API 独立微基准拆解，得到冷启动耗时精确去向：

| 启动阶段 | `png_tiny` (16x16) | `jpeg_std` (896x1080) | `jxl_highres` (21057x17915) | 实证根因剖析 |
| :--- | ---: | ---: | ---: | :--- |
| **`t0 -> t_main`** | **48.09 ms** | **51.54 ms** | **131.01 ms** | 10.80 MiB PE 映射 + **30 个静态导入 DLL（0 个 `/DELAYLOAD`）**同步解析，含 `d2d1.dll`、`d3d11.dll`、`dxgi.dll`、`DWrite.dll`、`dcomp.dll`、`gdiplus.dll`、`WINSPOOL.DRV`、`WINHTTP.dll`、`CRYPT32.dll`、`WS2_32.dll`、`COMDLG32.dll`、`COMCTL32.dll`、`PROPSYS.dll`、`mscms.dll`、`ole32.dll`、`OLEAUT32.dll`、`SHELL32.dll`、`SHLWAPI.dll`、`IMM32.dll` 及 WinRT DLL。对比无头 `--bench-decode` 总墙钟仅 66.88 ms。 |
| **`t_main -> dec_start`** | **68.75 ms** | **69.50 ms** | **429.97 ms** | `LoadConfig()` 串行调用 ~120+ 次 `GetPrivateProfileIntW/StringW`（本机实测 120 次耗时 **42.36 ms**；对比单次 `ReadFile` + 内存解析仅 **0.24 ms**）；叠加 `BootPreloader` 线程启动并在判断格式前即 `CoCreateInstance(CLSID_WICImagingFactory)`（实测 **3.69 ms**），以及 `jxl_highres` 的同步探测阻塞。 |
| **`dec_start -> dec_end`** | **0.70 ms** | **32.81 ms** | **3324.75 ms** | 极小 PNG/常规 JPEG 解码极快，但 `jxl_highres` 因 `ImageLoader.cpp:16631` 误判而绕过 1:8 DC 预览强行全解 377MP。 |
| **`dec_end -> t_commit`** | **381.58 ms** | **324.15 ms** | **14.35 ms** | **冷启动第一大物理杀手在此阶段**（`t_main -> t_commit` 总计 **451.03 ms**）：<br>1. `D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE)` 在双显卡 Optimus 笔记本上直接触发休眠的 NVIDIA GTX 1650 Ti 独显上电唤醒：实测单次 `D3D11CreateDevice(HW, BGRA)` 耗时 **299.03 ~ 319.93 ms**（无 BGRA 耗时 **358.86 ms**）；显式选 Adapter 0 (GTX 1650 Ti) 耗时 **278.9 ms**（枚举 21.9ms + 创建 257.0ms）；显式选 Adapter 1 (AMD 核显) 仍需 **180.0 ms**（枚举 24.6ms + 创建 155.4ms）；而 WARP 软渲染需 25.94ms，GDI `CreateDIBSection(1080x1080)` 仅 **0.29 ms**。<br>2. 其余 ~50–60 ms 消耗于：`D2D1CreateFactory(MULTI_THREADED)` + 创建 **7 个 `ID2D1DeviceContext`**（RenderEngine 1 个 + CompositionEngine 6 个）+ `CreateSurface(16384, 1)` 探针 + 4 张全窗口 DComp Surface + 双次 `RefreshDisplayColorPipeline`（含 `CreateDXGIFactory1`、`QueryDisplayConfig`、`WinRT DisplayInformation`、`CreateDCW`+`GetICMProfileW`）+ `UIRenderer::Render` 首帧绘制。 |
| **`t_commit -> present`** | **14.82 ms** | **14.22 ms** | **8.82 ms** | `DwmFlush()` 等待下一物理 VSync 周期。 |
| **端到端总计** | **513.94 ms**（基线中位 **646.11 ms**） | **492.21 ms**（基线中位 **481.70 ms**） | **3908.90 ms**（基线中位 **3322.82 ms**） | 非解码框架税稳定吃掉 **~450–645 ms**。 |

### 1.2 v6 PE 体积 10.80 MiB 实证拆解（来自 `out/build/Release-LTO/QuickView.map`）

`QuickView.exe` 总大小 **11,322,880 B (10.80 MiB)**，其中 `.text` 占 **9,516,032 B (9,292.8 KiB 解析符号和)**，`.rdata` 占 **1,550,336 B (1,513.8 KiB)**。按符号与对象文件归因如下：

| 归因模块 / 第三方库 | `.text` (KiB) | `.text` 占比 | `.rdata` (KiB) | 膨胀原因剖析 |
| :--- | ---: | ---: | ---: | :--- |
| **QuickView 自研代码总计**（含 `QV UI` 823.3、`QV Codecs/Tile` 551.5、`QV App/Tools` 547.7、`QV main/WndProc` 265.8、`QV Render/HDR` 132.7、`QV Other C++ (LTO/inlined)` 1104.6 + 匿名/lambda 未分类 ~500） | **~3,925** | **~42.2%** | **~660+** | 全程序冷热代码混编 `/O2` + Full LTO 过度内联（`UIRenderer::RenderStaticLayer` 单函数 **93.5 KiB**、`WndProc` **66.8 KiB**、`SettingsOverlay::BuildMenu` **66.4 KiB**、`SettingsOverlay::Render` **55.8 KiB**、`wWinMain` **48.7 KiB**、`UIRenderer::BuildGridRows` **42.5 KiB**、`FlushConfigSnapshotToDiskLocked` **41.0 KiB**、`AiActionManager::WorkerThread` **39.5 KiB**、`HeavyLanePool::PerformDecode` **33.0 KiB**），且 `CompiledComputeShaders.h`（9,297 行）与 8 语种巨型表及 D2D 画刷样板膨胀严重。 |
| **`dav1d` / AV1 解码器** | **1,379.9** | **14.8%** | **48.5** | 全 SIMD 位深模板（8/10/12-bit × 多指令集）。 |
| **`libjxl` + Brotli + Highway** | **1,109.1** | **11.9%** | **149.0** | Highway 多目标 dispatch（SSE4/AVX2/AVX3 等多份实例化）+ `jxl_cms`。 |
| **`LibRaw`** | **736.2** | **7.9%** | **128.2** | 全量相机型号矩阵、去马赛克与 CRX/TIFF 解析。 |
| **Static CRT / STL** | **295.0** | **3.2%** | **125.1** | `/MT` 静态链接 `libucrt` + `libcpmt`（含 `<iostream>`/`<locale>` 静态初始化残留 `std::locale::id`）。 |
| **`libavif` + `libyuv`** | **291.0** | **3.1%** | **8.6** | YUV↔RGB 多路径汇编与容器解析。 |
| **`libjpeg-turbo`** | **272.8** | **2.9%** | **100.7** | 8/12-bit 编解码与 SIMD 核。 |
| **`wuffs`** | **130.5** | **1.4%** | **5.0** | PNG/GIF/BMP 安全解码。 |
| **`unrar-mini`** | **106.3** | **1.1%** | **2.3** | RAR 解压核。 |
| **`TinyEXR + zstd` / `lcms2` / `zlib` / `yyjson` / `libwebp` / `stb` / `WebView2Loader`** | **317.2** | **3.4%** | **7.5** | 核心轻量库体积极为克制（`lcms2` 仅 **58.8 KiB**、`yyjson` **58.1 KiB**、`libwebp` **45.6 KiB**）。 |

> **关键结论**：第三方编解码器（`dav1d` + `libjxl` + `LibRaw` + `libavif/yuv` + `turbojpeg` + `wuffs` + 其余）合计 `.text` 仅 **~4.5 MiB**，真正把主程序撑破 10.80 MiB 的元凶是 **近 4.0 MiB 的 QuickView 自研 UI/D2D 样板与 LTO 全量 `/O2` 内联膨胀**。

### 1.3 70 连翻 Commit 攀升至 887 MB & 377MP JXL 3.3s / 1.52GB WS 实证根因

1. **70 连翻内存攀升（`v6_baseline.json` `flip_stress`）**：
   - 步进 1（`0002_item.heic` 24MP HDR）即把 `private_commit_bytes` 推至 **890.1 MB**（`private_ws_bytes` **405.9 MB**），步进 70 仍维持 **850.9 MB**（报告期末 **887.38 MB**）。
   - **三重根因**：① `MemoryArena.h` 的 `TripleArenaPool`（256 MB Scout + 1024 MB × 2 Heavy）在默认 `Smart` 策略下仅当可用物理内存 `< 2 GiB` 时才执行 `MEM_DECOMMIT`，在 16 GiB 主机上提交物理页只增不退；② `ImageEngine` CPU LRU（512 MB）+ D3D11 纹理 + D2D Bitmap + DComp Ping-Pong Surface + 3 张全窗 UI Surface 四套缓存彼此隔离，缺乏全局字节预算仲裁；③ 10/12-bit HEIC/AVIF（`flip[1]/[2]/[33]/[37]/[38]`）与 16-bit PNG（`flip[15]`）在解码阶段强制转为 `RGBA16U/RGBA32F`（每像素 8~16 字节，24MP 即 192~384 MB），绕过 Arena 溢出到堆上并滞留提交量。
2. **377MP JXL (`jxl_highres`, 21057×17915, 12.76 MB)**：
   - `QuickView/ImageLoader.cpp:16631` 错误地以 `info.uses_original_profile` 判定其为“无 DC 层的巨型无损 Modular JXL”并在 `Preview` 路径直接 `return E_FAIL`（导致 `v6_baseline_report.md` 记录 Preview **7.15 ms / error**）。
   - 随后 `HeavyLanePool` 落入 `MasterWarmup(MMF)`，在出首帧前对全部 377M 像素执行全帧解码（Decode **2846~3325 ms**、Private WS **1517.4 MB**、Peak WS **2935.3 MB**）。

---

## 2. v7 极限物理破壁方案与精确时间/体积预算

### 2.1 冷启动 `< 50 ms`：IAT 极致瘦身 + 双阶段零等待首帧架构

要将端到端 `t0 -> Present` 从 481–646 ms 压入 **`< 50 ms`**，必须从第一性原理消灭 300ms 独显唤醒与 48ms 静态 DLL 装载税：

1. **静态 IAT 极限裁剪（目标 `t0 -> t_main <= 10 ms`）**：
   - 主进程静态导入表**仅保留 4 个 Windows 核心 DLL**：`kernel32.dll`、`user32.dll`、`gdi32.dll`、`ntdll.dll`（及必要的 `api-ms-win-core-*` 转发表）。
   - 所有其余系统 DLL（`d3d11.dll`、`dxgi.dll`、`dcomp.dll`、`dwrite.dll`、`dwmapi.dll`、`shell32.dll`、`shlwapi.dll`、`ole32.dll`、`oleaut32.dll`、`comctl32.dll`、`comdlg32.dll`、`winhttp.dll`、`crypt32.dll`、`winspool.drv`、`imm32.dll`、`mscms.dll`、`windowscodecs.dll`、`propsys.dll`、`ws2_32.dll`）全部设为 `/DELAYLOAD` 或运行期按需 `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)`；**彻底剔除 `d2d1.lib` 与 `gdiplus.lib` 的主工程静态链接**。
2. **零分配单次配置解析（目标 `<= 0.5 ms`）**：
   - `ConfigStore` 使用单次 `CreateFileW` + `ReadFile` 读入整份配置文本（支持 UTF-8 / UTF-16 LE BOM 原地转换），通过 `std::string_view` 单遍线性扫描 + `std::from_chars` 直接填充固定结构，完全淘汰 120+ 次 `GetPrivateProfile*` 注册表/文件重入开销（`42.36 ms -> 0.24 ms`）。
3. **双阶段零等待首帧管线（Dual-Stage Zero-Wait First Frame）**：
   - **第一阶段（Frame 0 极速上屏，0 GPU 等待）**：主线程创建普通 HWND（**不带** `WS_EX_NOREDIRECTIONBITMAP`），同时在 `t_main + 0.5ms` 唤醒 Lane 0 线程（无 COM/无 WIC），用 `CreateFileMapping` + 原生解码器（TurboJPEG/Wuffs/libjxl DC）直接解码首帧像素；若原图大于视口，在 CPU 端/解码器频域（如 JPEG `1/8` IDCT 或快速 SIMD Box 下采样至窗口逻辑尺寸）直接产出视口匹配尺寸帧，**同时应用 EXIF 方向变换与匹配的背景色/棋盘格渲染（防 GPU 接管瞬间跳变）**，主线程收到后直接用 `StretchDIBits` / `BitBlt`（实测 `CreateDIBSection` 仅 **0.29 ms**）向屏幕呈递 Frame 0，瞬间完成首帧 Present（此时无 D2D/D3D11/DComp 阻塞）。`bench_hooks.cpp` 同步记录 `t_frame0_present_ms` 与 `t_gpu_takeover_ms` 双时间戳。
   - **第二阶段（后台异步 GPU/DComp 原子热接管，零闪烁）**：在 Frame 0 解码的同时，后台 GPU 初始化线程加载 `dxgi.dll` + `d3d11.dll`，优先使用 `IDXGIFactory6::EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_MINIMUM_POWER)` 选择核显创建**唯一** `ID3D11Device`（避免唤醒休眠独显，仅当用户开启重型 GPU 计算或核显不可用时按需切适配器），并编译预置 DXBC 字节码、创建共享 SwapChain（或 DComp Visual）。GPU 就绪并完成首帧纹理上传与首次 `Present(0, 0)` 后，在下一 VSync 边界调用 `IDCompositionDevice::CreateTargetForHwnd(hwnd, TRUE)` + `Commit()` 原地原子接管视觉树（同窗口矩形、同像素内容，肉眼零闪烁，且 M1 同步验证非 `WS_EX_NOREDIRECTIONBITMAP` 窗口在 DComp 接管后兼容透明叠加/Win11 Mica 背景），随后无缝启用 GPU Shader（HDR/LUT/FSR）与 GPU SDF 液态玻璃 UI。

```mermaid
sequenceDiagram
    autonumber
    participant OS as "OS Loader"
    participant Main as "Main Thread (UI + Frame0)"
    participant Lane0 as "Lane 0 Decode (No-COM)"
    participant GpuInit as "Async GPU Thread"
    participant DWM as "DWM / Display"

    OS->>Main: t0->t_main (~10 ms, 4 static DLLs)
    par Parallel Boot
        Main->>Main: Single-ReadFile Config (~0.4 ms) + PeekHeader (~1 ms)
        Main->>Main: CreateWindowExW + ShowWindow (normal HWND)
    and
        Main->>Lane0: Decode Frame 0 (MMF + Native Codec)
    and
        Main->>GpuInit: DelayLoad d3d11/dxgi + MINIMUM_POWER Adapter
    end
    Lane0-->>Main: Viewport-sized BGRA Ready (0.7~18 ms)
    Main->>DWM: Frame 0 GDI DIB Blit (~0.8 ms) -> Present (< 45 ms!)
    GpuInit-->>Main: D3D11Device + UberShader + DComp Ready (~160 ms later)
    Main->>DWM: Upload Frame + SwapChain/DComp Atomic Takeover (Zero Flicker)
    Main->>Main: Deferred Boot Hydration (Dir Scan, FileWatcher, Plugin Manifests)
```

#### 冷启动精确毫秒级时间预算表

| 阶段 | v6 实测 (`png_tiny`) | v7 预算 (`png_tiny`) | v7 预算 (`jpeg_std` 896×1080) | 实现保障机制 |
| :--- | ---: | ---: | ---: | :--- |
| `t0 -> t_main` | 48.09 ms | **<= 10.0 ms** | **<= 10.0 ms** | 4 静态 DLL IAT + `< 8 MiB` PE + 零动态全局构造 |
| 配置 + 路径解析 | ~44.0 ms | **<= 0.5 ms** | **<= 0.5 ms** | 单次 `ReadFile` + 内存线性解析，零注册表/INI API |
| 窗口尺寸测算 + `CreateWindowExW` | ~22.0 ms | **<= 4.0 ms** | **<= 4.5 ms** | `MMF` 前 64KB 同步嗅探宽高/EXIF（`< 0.8ms`），免 `WIC` |
| 首帧解码（与建窗并行） | 0.70 ms | **0.7 ms**（被建窗掩盖） | **~16.0 ms**（含并行） | Lane 0 无 COM 原生解码（TurboJPEG SIMD / Wuffs） |
| Frame 0 呈递（GDI DIB Blit） | 381.58 ms (D3D+D2D) | **<= 1.5 ms** | **<= 2.0 ms** | `CreateDIBSection` + `BitBlt` 直呈，完全绕过 `D3D11CreateDevice` 阻塞 |
| VSync 合成显现 | 14.82 ms | **<= 8.0~16.0 ms** | **<= 8.0~16.0 ms** | 标准显示器 60Hz 平均半帧 ~8.3ms（最坏 16.6ms） |
| **端到端 `t0 -> Present` 总计** | **646.11 ms** (`481.7 ms` JPEG) | **24 ~ 32 ms**（硬门禁 `< 35 ms`） | **34 ~ 46 ms**（硬门禁 `< 50 ms`） | **比 v6 提速 10~20 倍** |

### 2.2 Release-LTO 主程序体积 `< 8.5 MiB`（目标 7.0~7.8 MiB）精确预算表

| 分区 / 模块 | v6 实测 (KiB) | v7 目标预算 (KiB) | 削减策略 |
| :--- | ---: | ---: | :--- |
| **QuickView 自研代码（`.text` + `.rdata`）** | ~4,600 | **<= 2,200** | 1. 彻底移除 `d2d1` 几何/画刷/效果样板与 13k 行手写 `SettingsOverlay`（改由声明式 Schema 表格驱动，UI 自研代码压至 `< 450 KiB`）。<br>2. 内部全链路纯 UTF-8，消除双份 `std::wstring`/`std::string` 转换与冗余模板实例化。<br>3. `qv_ui`、`qv_pal_win32`、`qv_app`（控制/导出/打印/设置/更新）全部编译为 `/clang:-Oz`，仅 `qv_core` 热路径、`qv_codecs`、SIMD 与着色器胶水维持 `/O2`。<br>4. 禁用 `<iostream>`、`<locale>`、`<regex>`、`std::function`、`RTTI` 与 C++ 异常表（`.pdata` 从 83 KiB 压至 `< 45 KiB`）。 |
| **`dav1d` / AV1** | 1,428 | **~1,400** | 保留全速度 8/10/12-bit 解码，禁止削减核心性能路径。 |
| **`libjxl` + Brotli + Highway** | 1,258 | **~900** | 保留 `SSE4 + AVX2` 动态分派（可通过 `HWY_DISABLED_TARGETS` 裁剪 AVX-512/EMU128 冗余实例，节省 ~350 KiB，不损消费级 CPU 极限速度）。 |
| **`LibRaw` + `libavif/yuv` + `turbojpeg` + `wuffs` + 轻量库** | 1,920 | **~1,850** | 保持现有极简裁剪（关闭 OpenEXR/Transcode/Enc 冗余），移除 `CompiledComputeShaders.h` 重复着色器变体（整合为单 Pass Uber Shader + 2 个辅助 CS，字节码 `< 40 KiB`）。 |
| **Static CRT (`/MT`) + 资源/重定位** | 560 | **~420** | 剔除 `<locale>` / `<iostream>` 后 CRT/STL 体积回落。 |
| **总 PE 体积** | **10.80 MiB** (11,066 KiB) | **6.6 ~ 7.5 MiB**（硬门禁 **`< 8.5 MiB`**） | 留足 **> 1.0 MiB** 安全余量。 |

---

## 3. 五层微内核架构与 CMake 物理依赖矩阵

QuickView v7.0 在新目录 `src/` 下建立严格的**有向无环五层微内核（Strict 5-Layer DAG）**。任何下层严禁反向包含或链接上层。

```mermaid
flowchart TD
    App["Layer 5: qv_app<br/>(Entry, Single-Instance Router, Worker Modes, Bench Hooks)"]
    Pal["Layer 4: qv_pal_win32<br/>(Win32 HWND, DWrite Glyph Rasterizer, IME, FileWatcher, Delay-Load D2D Fallback)"]
    Ui["Layer 3: qv_ui<br/>(Pure C++23 Declarative UI, Layout, Toolbar, Gallery, Settings Schema, i18n, Command Binding)"]
    Rhi["Layer 2B: qv_rhi<br/>(D3D11 + DirectComposition Thin RHI, Uber Canvas Shader, GPU SDF Liquid Glass, Glyph/Icon Atlas)"]
    Codecs["Layer 2A: qv_codecs<br/>(Built-in Codecs, CodecRegistry, lcms2 3D LUT Baker, HDR GainMap/ToneMap, ArchiveVFS)"]
    Core["Layer 1: qv_core<br/>(Pure C++23: CommandBus, InputArbiter, MemoryBudgetGovernor, 4-Lane JobScheduler, MipPyramid, FileNavigator, Config, QVX Host)"]

    App --> Pal
    App --> Ui
    App --> Rhi
    App --> Codecs
    App --> Core
    Pal --> Core
    Pal --> Rhi
    Ui --> Core
    Ui --> Rhi
    Rhi --> Core
    Codecs --> Core
```

### CMake 物理依赖与编译策略矩阵

| 目标名称 | 类型 | 允许依赖的内部层 | 外部库 / 系统库白名单 | **绝对禁止清单** | 编译优化级别 (Release-LTO) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **`qv_core`** | `STATIC` | 无（零内部依赖） | `yyjson`、`zlib`（仅 CRC/轻量校验或移至 codecs）、`hwy`（可选） | **禁 `<windows.h>`**、禁 D3D/D2D/DWrite、禁 `std::function`、禁异常/RTTI、禁 `std::wstring` 跨模块 | `/O2`（状态机/内存/调度热路径） |
| **`qv_codecs`** | `STATIC` | `qv_core` | `turbojpeg`、`libavif`、`dav1d`、`libyuv`、`libjxl`、`brotli`、`libraw`、`webp`、`wuffs`、`tinyexr`、`lcms2`、`unrar-mini`、`zlib`、`hwy` | **禁 `<windows.h>`**、禁 D3D11/D2D1/HWND、禁 UI 状态 | `/O2`（纯算力热点） |
| **`qv_rhi`** | `STATIC` | `qv_core` | D3D11/DXGI/DComp 接口头（**仅通过延迟加载函数指针或 `qv_rhi` 内部后端调用**） | **禁 `d2d1.lib` / `<d2d1*.h>`**、禁 `gdiplus.lib`、禁 `wincodec.h`、禁业务层逻辑 | `/O2`（渲染批处理与着色器管理） |
| **`qv_ui`** | `STATIC` | `qv_core`、`qv_rhi`（仅接口头） | 纯 C++23 STL（限 `vector`/`span`/`string`/`string_view`/`array`/`expected`/`optional`） | **禁 `<windows.h>`**、**禁 `<d2d1*.h>`**、**禁 `<dwrite*.h>`**、禁 Win32 `HWND` | **`/clang:-Oz`**（冷路径 UI 声明与布局） |
| **`qv_pal_win32`** | `STATIC` | `qv_core`、`qv_rhi`（接口头） | Win32 API、DirectWrite（纯字形光栅化）、IMM32、WinHTTP、Shell/Shlwapi/Winspool（均延迟加载）；`fallback/` 子目录可运行时 `LoadLibraryW(L"d2d1.dll")` | 禁静态链接 `d2d1.lib` / `gdiplus.lib`；禁把 `HWND` / `wchar_t*` 泄露回 `qv_core`/`qv_ui` | **`/clang:-Oz`**（除 Frame0 Blit 外全冷） |
| **`qv_app`** | `EXECUTABLE` | 全 5 层 | `QuickView.rc`、最小系统静态导入（`kernel32`, `user32`, `gdi32`, `ntdll`）+ `/DELAYLOAD` 其余 | 禁 `#include "QuickView/..."` 旧目录任何文件；单 `.cpp <= 800` 行 | 混合（`main` 冷启 `/Oz`，帧循环保持轻量） |

---

## 4. 单进程多窗口 vs 多进程架构决策

### 4.1 架构对比与明确裁决

| 评估维度 | v6 模式（主控派生独立 `--viewer-child` 进程） | v7 裁决：**单进程多窗口主程序 + 隔离重型 Worker 子进程** |
| :--- | :--- | :--- |
| **第 2+ 窗口打开延迟** | 每次重新冷启整个进程：**480~650 ms** | 共享已热 `D3D11Device`、`UberShader`、`Glyph/Icon Atlas` 与预加载插件清单：新开 HWND 首帧 **`< 20 ms`** |
| **内存与显存总量** | N 个窗口 ×（独立 D3D11/D2D 上下文 + 独立字体/图标/解码缓存 + 独立运行库工作集），4 窗口即破 1.2 GB | 全局唯一 `MemoryBudgetGovernor` 跨窗口统一分账，共享纹理/图集/解码缓存，4 窗口内存增量仅为各自视图纹理 |
| **进程路由与单实例兼容** | `ProcessRouter` Named Pipe 转发，受 `SingleInstance` 配置控制 | **100% 保留 `ProcessRouter` Named Pipe 外部路由契约**（按 Session+MSIX 隔离）：新启动短命实例 `< 3 ms` 转发命令行至主进程并退出；主进程依据 `SingleInstance` 配置决定**替换当前活动窗口图像**或**在主进程内新建独立顶层查看窗口**（均享受独立历史/视图状态） |
| **崩溃与 OOM 物理隔离** | 独立进程可抗崩溃但浪费全部轻图速度 | 保留三类专用隔离工作子进程（绑定 OS `JobObject` `KILL_ON_JOB_CLOSE` + 2048 MiB 提交上限）：<br>1. `--decode-worker`：不可信/超巨文件/沙箱偏好解码插件隔离<br>2. `--thumb-worker`：Shell 缩略图守护进程（低完整性 Named Pipe）<br>3. `--indexer-worker`：后台相似图索引（EcoQoS + 单写者锁）<br>以及超微独立进程 `QuickViewPeek.exe` + `--peek-viewer`（确保 `QuickViewPeek.exe` 仅链接 `kernel32`/`user32` 与 `< 0.5 MB` 内存红线不被主程序污染） |
| **复杂 SVG WebView2 隔离** | 主进程内托管 | 维持独立异步初始化控制器，且每个主进程共享单一 `CoreWebView2Environment` 实例，关闭/闲置超时自动销毁 |

**裁决结论**：采用 **“主 UI 单进程多窗口 + 重型/外壳/索引/Peek 隔离子进程”** 的混合最简架构。外部表现与用户配置项（`SingleInstance` 开=同窗复用，关=多独立窗口）完全一致，所有窗口状态严格归属 `ViewerSession`（零全局视图状态），多窗口间互不阻塞，同时彻底消灭多窗口打开时的 500ms 重复初始化与多份显存冗余。

---

## 5. 4 车道优先级 Job System 与硬封顶 RAM/VRAM 管家

### 5.1 4 车道优先级调度器（`JobScheduler`）

取代 v6 分散的 `BootPreloader` + `FastLane` + `HeavyLanePool` + `ThumbnailManager` + `AsyncJob` 五套各自为政的线程池，统一收编为**单一确定性 4 车道调度器**：

| 车道 | 优先级 | 线程模型 | 核心职责 | 取消与抢占规则 |
| :--- | :--- | :--- | :--- | :--- |
| **Lane 0: `InteractiveDecode`** | `HIGHEST` | 1 极速主序线程 + 可借调算力池（用于巨图/多线程解码） | 当前视口首帧、切图、Zoom/Pan ROI、PDF/SVG 重投影、动画当前帧 | **单槽最新代际胜出**（75ms 快速连翻防抖直接在入队前合并）；新 `GenerationId` 瞬间作废旧任务；**阻塞一切低车道任务争抢磁盘/CPU** |
| **Lane 1: `PrefetchAndMip`** | `BELOW_NORMAL` | 1 严格串行泵（可复用池线程） | 方向感知非对称邻域预取（前 1 高优 → 后 1 低优 → 前 2..N 空闲优）、标准图 CPU Mip 生成 | 仅当 Lane 0 完全空闲且冷启动首帧已上屏（或空闲满 500ms）后放行；跳过云盘脱机占位符与巨图候选 |
| **Lane 2: `ThumbnailAndIo`** | `LOW` | `clamp(cores/2, 2, 6)` + 1 归档专用串行线 + 1 系统热缓存线程 | 画廊网格/胶片条缩略图、归档 VFS 封面、EXIF 拍摄时间异步校验、目录重扫 | 体积分档（`<4MB > 4-50MB > >50MB`）> 中心距离；并发闸门：**巨图 1 并发、重型格式 2 并发、压缩包 1 并发**；HDD 自动激活 I/O 并发信号量限流为 2 |
| **Lane 3: `ComputeAndPlugin`** | `IDLE / GPU_ASYNC` | 异步事件队列 + 孤立插件串行锁 | `sr_ncnn_vulkan` 超分、`ocr_ppocr_ncnn` / WinRT OCR、AI HTTP 动作、相似图只读查询、色域溢出分析 | 不阻塞翻页；每瓦片/每步轮询 `CancelToken`；非线程安全解码插件（MuPDF/FFmpeg）严格走 2 槽 LRU 租约锁 |

### 5.2 统一硬封顶内存与显存管家（`MemoryBudgetGovernor`）

针对 v6 70 连翻攀升至 **887 MB Commit** 的顽疾，v7 建立全进程单一预算权威 `MemoryBudgetGovernor`，采用**先借额、后分配、超水位同步驱逐并即时 `MEM_DECOMMIT`** 的硬约束机制：

| 预算域 (`BudgetDomain`) | 16 GiB 主机硬封顶（按 RAM 比例自适应） | 分配物理机制 | 硬回收与防攀升保障 |
| :--- | :--- | :--- | :--- |
| **`CpuFrameCache`**（主图 + 预取 LRU） | **256 MiB**（8GB 机 128 MiB，≥32GB 机 512 MiB） | 优先保留紧凑原始格式（**NV12/P010/YUV420p 直存不转 BGRA**，节省 62.5%~75% 内存！）；10/12-bit 图保持 `RGBA16U` 仅在无 YUV 直传时使用 | **保护区红线**：仅锁定 `当前索引 ± 1`；一旦总占用超上限，同步驱逐最远端帧直至降至 **`85%` 水位**；**严禁动图全序列入主图 LRU** |
| **`ScratchArena`**（解码临时工作区） | 虚拟保留 512 MiB，**常驻提交硬顶 64 MiB** | 64B 对齐 Bump Allocator（1 MiB 提交粒度） | 解码任务结束 `Reset()` 时，凡实际提交 `> 64 MiB` 或空闲 `> 2s`，**无条件调用 `VirtualFree(..., MEM_DECOMMIT)` 归还物理提交页**（彻底消灭 v6 `>2GB 可用内存永不收缩` 的 887MB 幽灵 Commit） |
| **`CpuThumbCache`**（画廊缩略图） | **192 MiB** 或 **1200 条**（双阈值） | 紧凑纹理块 + 仅存视口需求尺寸（320/512px） | 64 MP/256 MiB 解码熔断守卫；切目录增量失效并立即触发退水 |
| **`CpuTilePool`**（巨图瓦片暂存） | **128 MiB**（512×512×4 = 1 MiB × 128 块） | 固定 1 MiB 槽位环形池 | **上传至 GPU 纹理图集后立即归零/释放 CPU 块**，CPU 侧绝不双份滞留 |
| **`GpuVramPool`**（纹理 + Mip + 瓦片图集 + UI 图集） | **`min(25% 专用显存, 512 MiB)`**（核显共享内存钳制 384 MiB） | 单图纹理池 + 9 级稀疏 Tile Atlas（512×512 分块 Slot 复用）+ 静态/动态 Glyph/Icon 图集 | 淘汰时立即 `Release` D3D11 SRV/Texture 或复用 Tile Atlas Slot，水位保持 ≤ 90%；最小化不销毁，Quick Peek 待机全部归零 |

### 5.3 377MP JXL（`< 100 ms / < 150 MB WS`）物理破壁管线

针对 `jxl_highres`（21057×17915 = 377 MP，12.76 MB 文件），彻底修复 v6 的两处致命设计失误：
1. **修正 Modular 误判**：不再把 `info.uses_original_profile` 直接当作“无 1:8 DC 层”；仅当实际跑至 `JXL_DEC_NEED_IMAGE_OUT_BUFFER` 且未触发 `JXL_DEC_FRAME_PROGRESSION` 时，才确认为无渐进 DC 的单层编码。
2. **真流式 1:8 DC 回调直出基图（Zero Full-Frame Buffer）**：
   - 使用 `JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FRAME_PROGRESSION | JXL_DEC_FULL_IMAGE)` + `JxlDecoderSetProgressiveDetail(dec, JxlProgressiveDetail::kDC)`。
   - 当 `JXL_DEC_FRAME_PROGRESSION` 到达（ratio=8 → `2632 × 2239` ≈ 5.89 MP ≈ **23.5 MiB BGRA8**）时，立即调用 `JxlDecoderFlushImage(dec)` + `SwizzleRGBAToBGRA` 交由 Lane 0 呈递首帧并中止全量分配！
   - 预估时间：**35 ~ 75 ms**（实测 DC 编码流仅解析前段字节），峰值 WS **`< 95 MiB`**（12.76 MB MMF + 23.5 MB 基图 + 运行库缓冲 `< 50 MiB`），彻底击穿 `< 100 ms / < 150 MB WS` 门禁。
3. **无 DC 层巨型 Modular JXL 的流式行回调兜底**：
   - 若实测无 `kDC` 进度事件且图像 `> 50 MP`，立即通过 `JxlDecoderSetImageOutCallback` 注册行采样回调，直接将行步进写入视口尺寸（≤ 2560px）缩略缓冲区，绝不为 377MP 分配 `21057×17915×4 = 1.51 GB` 的全帧内存！放大查看 1:1 细节时由 `MipPyramid` 按视口 Tile 裁剪窗口解码（且每块瓦片裁剪至当前可视区）。

---

## 6. 单 Pass 超级画布着色器（Uber Canvas Shader）与统一色彩管线

v7 彻底废弃 v6 中“CPU 转换色彩/YUV→BGRA + `ComputeEngine` 多 Pass 中间 RT + D2D 特效图 + DComp Surface”四段式重型链路，所有图像呈递收口于 **1 个全能像素着色器（Uber Canvas PS）+ 1 个可选 GainMap/ToneMap 烘焙路径 + 1 个直方图/色域检测 CS**。

### 6.1 统一数据流与硬件能力表

```
[Codec 解码]
   ├─ NV12 / P010 / YUV420p / YUV444p ──▶ 零 CPU 色彩转换，直接上传 R8/R16 平面纹理 (省 50~75% 内存与 CPU)
   ├─ BGRA8 / RGBA16U / RGBA16F       ──▶ 直接上传（大端/浮点保留，不丢失高动态范围）
   └─ 巨图 (> 50MP 或 > MaxTexSize)    ──▶ 1:8 基图纹理 + 稀疏 512x512 Tile Atlas 纹理数组 + TileIndirectionLUT
                                                 │
                                                 ▼
[Single-Pass Uber Canvas Pixel Shader] (单次采样+变换输出至 BackBuffer / HDR SwapChain)
   1. 坐标逆变换 & GPU 零拷贝 EXIF/用户旋转/镜像 + Pixel-Snapping (100% 正交态像素对齐)
   2. 采样模式分支：
      - 标准图：硬件 Mipmap + Point / Bilinear / 16-tap Bicubic / Single-Pass EASU(FSR1.0)
      - 巨图：基图兜底 + 9级 Tile Indirection 查表（逐级向上 Fallback，绝无黑块）
   3. 源格式解码：YUV(BT.601/709/2020 Full/Limited) → RGB，反预乘 Alpha，NaN/Inf 净化
   4. GainMap (ISO 21496-1) 实时对数指数合成（双纹理直采，免去中间 FP16 全图 RT！）
   5. 传输函数 EOTF（sRGB / Linear / PQ / HLG / Gamma）→ 场景线性光
   6. 色彩管理：统一 33³（或 65³ 软打样）RGBA16F 3D Texture 硬件三线性插值（由 lcms2 在 CPU 端 < 0.8ms 烘焙并 LRU 缓存）
      - 常量矩阵直通优化：标准 sRGB→sRGB 恒等路径跳过 3D LUT 采样
   7. 色调映射（Spline / BT.2390-10 / Colorimetric）+ OKLab 恒定明度色相色域滚降（HDR→SDR）
   8. 软打样模拟 & 色域溢出斑马纹/高亮叠加 + 棋盘格/纯色背景/剧院聚光灯混合 + 双图卷帘裁剪
```

### 6.2 为何统一使用 `lcms2` 烘焙 3D LUT（而非再引入 `skcms`）

- **实证依据**：`QuickView.map` 显示 `lcms2` 静态库总 `.text` 仅 **58.8 KiB**（`.rdata` **1.1 KiB**），且 `libjxl` 已通过 `JPEGXL_FORCE_SYSTEM_LCMS2=ON` 与主程序共享同一份 `lcms2` 代码段。
- **能力完整性**：`lcms2` 原生支持 LUT 型 ICC、CMYK 分色（MiniTiff/JPEG CMYK 必需）、软打样多阶段转换（源 → 模拟目标 → 显示器）及精确相对色度/感知意图，而 `skcms` 不支持 CMYK 与软打样多阶段转换。
- **性能等效性**：v7 **不在 CPU 像素循环中跑 `lcms2`**，而是仅在图像色彩配置变更时用 `lcms2` 评估一个 `33×33×33` 网格（35,937 个点耗时 `< 0.6 ms`）烘焙为 GPU `DXGI_FORMAT_R16G16B16A16_FLOAT` 3D LUT 并按 64-bit ICC Hash 缓存 16 槽位，运行时 GPU 单指令硬件三线性采样达到 **0.05 ms/帧** 极限性能且 **0 KiB 额外二进制体积**。

---

## 7. 纯 GPU SDF 液态玻璃引擎 + DirectWrite 无状态字形图集

### 7.1 彻底消灭 `d2d1.lib` 的可行性实证

1. **DirectWrite 零 D2D 依赖光栅化**：本机实测 `DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED)` 耗时仅 **0.16 ms**。DirectWrite 的 `IDWriteTextLayout`、`IDWriteTextAnalyzer`、`IDWriteFontFallback` 与 `IDWriteGlyphRunAnalysis::CreateAlphaTexture(...)` 全部属于纯 CPU 排版与子像素/灰度字形光栅化接口，**完全不依赖 `ID2D1RenderTarget` 或 `d2d1.dll`**！
2. **极少数系统兜底的物理隔离（融合方案 B + 极简 A）**：静态 SVG 与 SVG 缩略图在 `qv_codecs` 内嵌轻量纯 C/C++ 解析器（`PlutoSVG` 或 `LunaSVG`，增量 ~150 KiB，彻底零 D2D 且跨平台），复杂滤镜/脚本 SVG 仍走 WebView2；仅将无 `decoder_mupdf` 插件时的系统 PDF（`Windows.Data.Pdf`）严格隔离在 `qv_pal_win32/fallback/`，运行时按需 `LoadLibraryW(L"d2d1.dll")` 离屏渲染为内存 BGRA 缓冲区交回 `qv_codecs`，全仓零静态链接 `d2d1.lib`（`QuickView.exe` 导入表彻底消失 `d2d1.dll`）。

### 7.2 3-Pass GPU SDF 液态玻璃 UI 管线

所有浮层（Toolbar、OSD、Info Panel、Compare HUD、Gallery/Filmstrip、Settings、Help、Context Menu、Export、Print Preview、AI/OCR Overlay）共用同一套纯 GPU 实例化渲染批处理器（`ISdfUiBatcher`），单帧全 UI 绘制仅 **3~5 次 DrawCall**：

1. **Pass 1 — `BackgroundBlurPass`（共享 1/4 分辨率 Kawase 双重模糊）**：
   - 当存在可见玻璃浮层且总开关开启时，将当前主画布纹理降采样至 1/4 分辨率（`R11G11B10_FLOAT` 或 `RGBA8`），执行 2~3 轮 Kawase 模糊（带宽极低，1080p 屏幕 `< 0.25 ms`），产出全局共享模糊背景纹理 `BgBlurTex`。关闭玻璃效果时直接跳过。
2. **Pass 2 — `SdfLiquidGlassPass`（实例化解析 SDF 液态玻璃）**：
   - 每个面板/胶囊/按钮/滑块/分隔线作为一个 `SdfPrimitive` 实例提交至结构化缓冲区（每实例 96 字节），在 Pixel Shader 中解析计算：
     - **Squircle 超椭圆距离场**：采用连续曲率超椭圆 $d(p) = (|x/a|^n + |y/b|^n)^{1/n} - 1$（或平滑圆角 + 超椭圆角修正），消除普通圆角矩形在直弧交界处的曲率跳变反光。
     - **物理倒角折射 & 微量 RGB 色散**：依据解析梯度 $\nabla d(p)$ 在边缘倒角带内计算法线偏移，对 `BgBlurTex` 执行 R/G/B 微小色散偏移采样（仅边缘 3~6dp 激活，中心区域零色散保持文字绝对锐利）。
     - **菲涅尔边缘高光 + 倾斜镜面扫光 + 程序蓝噪声微颗粒**：全数学解析生成，**无需创建和重建任何 D2D 画刷或噪点位图**。
     - **零渗入空心外部阴影**：通过外扩 SDF 距离平滑衰减且严格在 `d(p) > 0` 区域输出阴影，彻底免除 v6 的几何裁剪层。
     - **降级一致性**：关闭玻璃/无背景瞬态/Win11 Mica 透明菜单均通过实例参数 `glass_strength` / `tint_alpha` 在同一 Shader 内零分支成本平滑退化。
3. **Pass 3 — `GlyphAndIconPass`（动态图集 + 矢量图标一体批处理）**：
   - **DirectWrite 字形图集（`GlyphAtlas`）**：自定义 `IDWriteTextRenderer` 收集 `DrawGlyphRun` 产出 `(FontFace, FontSize, GlyphId, SubpixelBin)` 键，未命中缓存时调用 `CreateGlyphRunAnalysis` → `CreateAlphaTexture(DWRITE_TEXTURE_CLEARTYPE_3x1 / ALIASED_1x1)` 上传至动态 Shelf-Pack 纹理图集（初始 `1024×1024`，最大 `2048×2048`）。支持多语种字体回退、CJK +1dp 字号补偿、RTL 字符双向排布及 `SelectionRect` 精确高亮。
   - **24×24 SVG Path 矢量图标与插件图标同图集化**：`GeekIconData`（与第三方插件 `manifest.json` 提供的 `24×24` SVG Path 字符串）通过轻量扫描线解析器（支持 `M/L/H/V/C/S/Q/A/Z` 及高 DPI 2×/4× 超采样抗锯齿，代码量仅 ~250 行）按需光栅化进同一 Icon/Glyph Atlas，运行时与文字同批次硬件采样，彻底摆脱 5,000 行 D2D PathGeometry 样板。

### 7.3 IME 输入法完整闭环（纯 Win32 PAL + GPU 文本框协同）

严格继承 `docs/v6_audit/03_ui_input_i18n.md` 边界契约 #8：
1. **默认解绑隔离**：主窗口创建后立即 `ImmAssociateContext(hwnd, nullptr)`，看图快捷键（`R`/`H`/`V`/`F`/`Z`/`M`/`L` 等）在中文输入法开启状态下零延迟直接响应，绝不误弹系统组字窗。
2. **焦点按需挂载与坐标锚定**：当重命名框、设置内联数值框、AI 提示词框获得逻辑焦点时，`qv_pal_win32` 恢复关联 `HIMC`，并将 `qv_ui` 计算出的光标物理像素矩形通过 `ImmSetCompositionWindow`（`CFS_POINT`）与 `ImmSetCandidateWindow`（`CFS_EXCLUDE`）精确锚定到文本插入点下方。
3. **实时组合串渲染与状态锁定**：拦截 `WM_IME_STARTCOMPOSITION` / `WM_IME_COMPOSITION`（`GCS_COMPSTR` + `GCS_CURSORPOS` + `GCS_RESULTSTR`），通过 `ImmGetCompositionStringW` 转 UTF-8 实时喂给 `qv_ui` 的 `TextEditState` 渲染下划线组合串与闪烁光标；组字期间标记 `ImeComposing = true`，`InputArbiter` 自动锁死 `Enter`/`Esc`/`1~9` 防止误提交或误关面板，直到 `WM_IME_ENDCOMPOSITION` 解锁。

---

## 8. 物理防退化策略裁决与工程门禁

### 8.1 落地策略客观对比与最终裁决

现场扫描证实：`QuickView/pch.h`（70 行）强制全局包含 `<windows.h>`、`<d2d1_3.h>`、`<dwrite.h>`、`<wincodec.h>` 并 `#pragma comment(lib, "d2d1.lib")`，`main.cpp` 达 27,333 行且与 60 余个源文件共享数十个 `extern` 全局变量（`g_config`, `g_panes`, `g_compEngine`, `g_renderEngine`, `g_uiRenderer`）。

| 对比维度 | 方案 A：在 `QuickView/` 原地渐进改 | **方案 B（裁决推荐）：同仓双根（新建 `src/` 五层 CMake 目标树）** |
| :--- | :--- | :--- |
| **旧头文件/全局变量污染风险** | 极高。`pch.h` 污染全仓 212 文件，每改一处需处理数十个 `extern` 全局态，AI 极易顺手复用旧 `D2D1_RECT_F` 与 `std::wstring` | **物理零污染**。`src/` 各目标**不设置旧 `QuickView/` 为 include 目录**，编译期直接对任何 `#include "pch.h"` 或 `#include <d2d1.h>` 报错阻断 |
| **`d2d1.lib` 剥离难度** | 极难。除非一次性重写全套渲染与全部 12 个 UI 浮层，否则主程序持续链接 `d2d1.lib` 无法通过基线对比 | **天然纯净**。`QuickView7` 目标从 Day 1 零 `d2d1.lib`，每推进一个垂直切片都保持真纯 RHI+GPU SDF |
| **双版本对照基准测试** | 改到一半时无法对比原版 v6 行为与性能 | **同仓随时 A/B 实测**。保留 `QuickView` 目标直至 M5 验收，随时用同一份 `bench/run_bench.py` 同机跑分对比 v6 与 v7 |
| **高价值资产复用** | 容易把冗余变量和死代码一起留下 | 允许**只读参考** `QuickView/` 成熟算法，按单文件 ≤ 600/800 行净身移植进 `src/`，确保每一行迁移代码都干净、无冗余参数、全 UTF-8 |

**最终裁决**：采用 **方案 B（同仓双根独立 `src/` 五层 CMake 目标树）**，新工程目标命名为 `QuickView7`（M5 全量验收达标并删除 `QuickView/` 旧目录后切回主产品名 `QuickView`）。

### 8.2 硬性工程防退化门禁清单

所有门禁通过 CMake 编译属性 + CI/本地 Python 门禁脚本（`tools/v7_gates/check_gates.py`）自动强制执行：

1. **CMake 物理隔离门禁**：`qv_core`、`qv_codecs`、`qv_ui` 目标显式禁止包含 `QuickView/` 路径与 Windows/D2D/DWrite SDK 头文件；编译期注入禁止宏检测或由静态扫描脚本校验 `#include` 白名单。
2. **PE 导入表（IAT）门禁**：Release-LTO 构建 `QuickView7.exe` 后自动解析 PE Import Directory：**`d2d1.dll`、`gdiplus.dll` 必须绝对不存在于静态导入表**；主静态导入表 DLL 数量硬限制 **`<= 6` 个**（其余强制 `/DELAYLOAD`）。
3. **代码卫生与防膨胀门禁**：
   - 单 `.cpp` 文件行数 **软红线 600 行、硬红线 800 行**（超出门禁直接失败退出）。
   - 编译开启 `/W4 /WX -Wunused-function -Wunused-variable -Wunused-parameter -Wunused-private-field`（零死代码）。
   - 正则扫描 `src/core`、`src/codecs`、`src/ui`、`src/rhi`、`src/app`：**禁止 `<windows.h>`（限 `pal_win32` 与 `app` 入口胶水）、`std::function`、`<iostream>`、`<sstream>`、`<regex>`、`<locale>`、`<codecvt>`、`try`/`catch`/`throw`、`dynamic_cast`、裸 `MultiByteToWideChar` / `WideCharToMultiByte`（统一收口至 `qv_pal_win32/win_utf8.cpp`）**。
4. **内存安全与基准自动化门禁**：
   - 全量 GTest 必须在 **`Debug-ASan`（含 UBSan）** 预设下 100% 通过零泄漏/零越界。
   - 每个里程碑末尾必须运行 `bench/run_bench.py --tag v7_mX` 对标 `bench/v6_baseline.json`，严禁出现指标回退。
