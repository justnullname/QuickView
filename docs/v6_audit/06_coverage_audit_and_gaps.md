# v6 功能与边界契约盘点（第 6 批：全仓覆盖率核销与增量补遗）

> 本文档为 QuickView v6 洁净室审计（Step 2）的收官对账单，针对 `QuickView/`、`plugins/`、`tools/`、`packaging/`、全局配置结构体 / INI 键、交互动作 / CLI 入口及发布外围契约执行机械核销，仅补充 `01~05.md` 未覆盖的增量契约与边界。

---

## 1. 《全仓覆盖率核销表》

| 子系统 / 模块分组 | 对应文档 | 覆盖状态 |
| :--- | :--- | :--- |
| 核心看图、缩放平移、变焦动画、RTS 自动平移与窗口/进程路由（`AppContext`、`ViewPanController`、`ZoomAnimation`、`ProcessRouter`） | `01` + `06补充` | 已在本文补充（补全 `--fg-caller`、`ShowBorderIndicator`、`DisableEdgeNavInCompare`、`LastWindow*` 几何持久化与滚轮模式切换动作） |
| 导航、排序、文件管理、RAW+JPEG 配对与压缩包 VFS（`FileNavigator`、`ArchiveVFS`、`MappedFile`） | `01` | 完整 |
| 全格式解码矩阵、预取调度、巨图金字塔、SVG/WebView2 与色彩/HDR 管线（`ImageLoader*`、`PreviewExtractor`、`HeavyLanePool`、`Tile*`、`ComputeEngine`、`DisplayColorInfo`、`ColorMath`、`WebContentHost`、`OffscreenWebView2`、`WebViewThumbService`、`BootPreloader`、`PdfDecoder`、`MiniTiff*`、`IcoDecoder`、`AniDecoder`、`*Animator`、`TinyExrLoader`、`StbLoader`、`Wuffs*`、`MetafileCodec`、`EpsPreview`） | `02` + `06补充` | 已在本文补充（补全 `--decode-worker` 子参数契约） |
| 核心 UI 浮层、设置页、帮助页、通用弹窗、工具栏、右键菜单、输入映射、主题玻璃与多语言（`UIRenderer`、`Toolbar*`、`ContextMenu*`、`Geek*`、`SettingsOverlay`、`HelpOverlay`、`DialogController`、`GestureWheel*`、`ThemePalette`、`ThemeSystem`、`AppStrings`） | `03` + `06补充` | 已在本文补充（补全 `UIScalePreset` 12 档全局缩放、右键“设为壁纸 / 打开方式 / 打开文件夹”、`Ctrl+Y` 软打样热键、画廊详情列掩码/悬停微调参数与 `.ini` + `ai_actions.json` 联动导入导出） |
| QVX v3 插件宿主与 7 大内置/生态插件（`Plugin/*`、`plugins/decoder/*`、`plugins/indexer/*`、`plugins/ocr/*`、`plugins/sr/*`、`plugins/shell/*`、`ThumbWorker*`） | `04` + `06补充` | 已在本文补充（补全 `--uninstall` 全量清理链、`QuickViewPeek.exe --config` 与插件升级校对版本键） |
| 裁剪/无损变换/导出、星标 XMP、撤销、双图对比、幻灯片、AI 动作、打印、剪贴板、文件关联、自动更新（`LosslessTransform`、`ExportPanel`、`ImageExporter`、`Rating*`、`UndoManager`、`CompareController`、`AiAction*`、`PrintManager`、`PrintPreviewUI`、`FileAssociationManager`、`UpdateManager`） | `05` + `06补充` | 已在本文补充（补全 `--cleanup-pid` 自更新清理参数与版本/通道校对键） |
| 调试诊断 HUD、ETW 事件跟踪与内置基准测试桩（`DebugMetrics`、`QuickViewETW`、`BenchHooks`、`tools/QuickView_Diagnostic_Tool.bat`） | `06补充` | 已在本文补充 |
| 微软商店 MSIX 打包、依赖裁剪与构建工具链（`packaging/msix/*`、`CMakeLists.txt`、`CMakePresets.json`、`vcpkg.json`、`custom-ports/*`） | `06补充` | 已在本文补充 |
| 开发期一次性辅助/资产生成脚本（`QuickView/*.py`、`tools/convert_app_strings.py`、`tools/compile_hdr_shaders.ps1`、`tools/VectorIconExtractor/*`、`tools/QuickView_Debug.etl`、`tools/QuickView_Review.csv`） | `06补充` | 明确不迁移的纯旧债 / 仅开发期构建资产（其中图标提取器与着色器离线编译脚本在 v7 若保留同构管线可按需重写，不作为运行时用户契约） |

---

## 2. 《遗漏功能与配置增量契约表》

### 2.1 遗漏交互动作与右键菜单

| 功能 / 入口 | 触发 / 配置 | 精确行为规则 | 状态联动 |
| :--- | :--- | :--- | :--- |
| **右键“设为壁纸”子菜单** | 右键菜单 `Wallpaper`（含 `Fill` 填充 / `Fit` 适应 / `Tile` 平铺） | 通过系统桌面壁纸 COM 接口设置桌面壁纸显示位置并应用当前物理图像路径；成功或失败分别弹出对应 OSD 提示。 | 在 `ContextMenuItemId` 中属于不可放入顶部快捷栏的子菜单项；压缩包虚拟路径等非物理文件需按上下文路径状态受限。 |
| **右键“打开方式”与“打开文件夹”** | 右键菜单 `OpenWith` / `OpenFolder` | • `OpenWith`：基于宿主物理路径调用系统原生“打开方式”弹窗（失败且非用户取消时回退系统命令调用）。<br>• `OpenFolder`：先执行未保存修改拦截，通过系统文件夹选择器定位当前物理路径所在目录并打开浏览。 | `OpenFolder` 触发与切图一致的未保存变更检查（自动保存 / 导出面板 / 3 选确认框）。 |
| **软打样全局快捷键** | 默认 `Ctrl+Y`（硬编码兜底，未被用户热键占用时生效） | 直接触发软打样开关切换，等效菜单项 `SoftProof` 切换逻辑。 | 受色彩管理主开关与当前色域/配置文件状态约束。 |
| **滚轮模式切换与快捷轮盘动作** | `HotkeyAction::ToggleWheelSwapMode`、`ToggleWheelPanMode`、`QuickWheel`（默认无绑定，可由用户自定义或鼠标手势触发）；`MouseActionTarget::AdjustZoomSpeedWheel`、`SplitClickNav`、`NavNextFolder` / `NavPrevFolder` / `NavigateFolder` | • `ToggleWheelSwapMode` / `ToggleWheelPanMode`：切换主副滚轮职责互换或滚轮平移模式。<br>• `QuickWheel`：键盘按住/触发径向快捷轮盘。<br>• `AdjustZoomSpeedWheel`：滚轮动态调节缩放步进速度。<br>• `SplitClickNav`：在绑定左键单击/双击时按视口左右半屏翻页。 | 滚轮模式与鼠标手势规则互斥校验同步；`QuickWheel` 忽略长按自动重复事件。 |

### 2.2 遗漏配置项（全局缩放、视觉边界、画廊细节与持久化键）

| 功能 / 入口 | 触发 / 配置 | 精确行为规则 | 状态联动 |
| :--- | :--- | :--- | :--- |
| **全局 UI 缩放预设** | `[General] UIScalePreset`（0=自动跟随 DPI，1..11 对应 `75%`、`90%`、`100%`、`110%`、`125%`、`150%`、`175%`、`200%`、`225%`、`250%`、`300%`；兼容旧键 `UIScaleMode` 迁移） | 覆盖或缩放所有 D2D 浮层（工具栏、信息面板、设置页、帮助页、OSD、阴影外扩与窗口最小宽高阈值）。 | 修改后触发全浮层缩放与安全边界重算。 |
| **边界溢出指示器** | `[View] ShowBorderIndicator`（0=关，1=跟随主题强调色[默认]，2=自定义颜色）；`BorderIndicatorCustomR/G/B` | 平移或缩放图片超出视口时，在对应溢出方向边缘绘制柔和辉光并停留片刻后自动淡出。 | `ShowBorderIndicator == 2` 时启用自定义 RGB；设为 `0` 时完全跳过绘制与渲染触发。 |
| **信息面板独立缩放与比较模式禁用边缘翻页** | `[Controls] InfoPanelScale`（0=跟随全局，1..5=`100%~200%`）；`AppConfig::DisableEdgeNavInCompare`（默认开启） | • `InfoPanelScale`：允许信息面板独立于全局 UI 缩放单独放大字号与版面。<br>• `DisableEdgeNavInCompare`：双图对比模式下默认屏蔽边缘点击翻页，防止误触切图。 | `InfoPanelScale` 与 `UIScalePreset` 叠加或独立生效；对比退出后恢复边缘翻页。 |
| **画廊与胶片条精细参数** | `[Controls]`：`GalleryDetailColumnsMask`（6 位掩码，默认 `0x3F` 全开：分辨率/大小/格式/位置/修改时间/熵）、`GalleryKeepVisibleOnThumbnailClick`（默认关）、`GalleryExpandOnClickOnly`（默认开）、`GalleryTriggerAreaHeight`（5~100dp，默认 20）、`GalleryDwellTime`（0.05~2.0s，默认 0.18）、`GalleryExitDelay`（0.10~3.0s，默认 0.80）、`GalleryBackdropOpacity`（0=跟随全局，10~100%）、`GalleryMinSize`（默认 600px） | 精确控制详情视图列显隐、点击胶片条缩略图后是否保持可见、必须点击展开箭头才全屏、顶栏触发热区高度、悬停/移出延迟及网格遮罩独立透明度。 | `GalleryBackdropOpacity` 在 `(0, 10)` 区间读入时归零回退全局透明度。 |
| **配置与主题 JSON/INI 联动导入导出** | 设置页“导出配置 / 导入配置”（`ConfigIO::ExportConfig` / `ImportConfig`） | • 导出时先同步刷盘配置与 AI 动作配置，再将 `QuickView.ini` 连同同目录下的 `ai_actions.json`（若存在）一并复制到目标目录。<br>• 导入时先校验目标文件符合 QuickView INI 结构特征，同步覆盖 `QuickView.ini` 与同目录 `ai_actions.json`，重载全部配置并强制保留当前安装形态的 `PortableMode` 与 MSIX `CheckUpdates=false` 约束。 | 导入后立即重载玻璃安全限制与 AI 动作管理器，并触发设置页延迟重建。 |
| **窗口几何与更新校准隐藏键** | `[View] LastWindowWasFullscreen / LastWindowWasMaximized / LastWindowW/H/X/Y`；`[General] LastUpdateChannelCheckVer`、`LastPluginCheckAppVer`；`[OCR] OcrPreferredEngine` | • 窗口关闭时持久化最后窗口状态与坐标；异步保存 `[View]` 时先回读磁盘上的 `LastWindow*` 键值再合并写入，防止后台配置写回覆盖关闭瞬间的窗口几何。<br>• 版本校准键用于稳定版/预览版更新通道自动切换校准与主程序升级后插件更新提示。 | 受 `RememberLastWindowSizeAndPosition` 控制恢复行为；基准测试模式下禁止写回 INI。 |

### 2.3 遗漏命令行入口（CLI）与调试诊断系统

| 功能 / 入口 | 触发 / 配置 | 精确行为规则 | 状态联动 |
| :--- | :--- | :--- | :--- |
| **单实例前台交接参数** | `QuickView.exe --viewer-child [--fg-caller <HWND>] <path>` | 主控进程派生独立看图子进程时透传 `--fg-caller`，子进程在初始化与退出时用于前台焦点授权与桌面/调用方焦点恢复。 | 与 `--viewer-child` 同属进程路由内部契约。 |
| **孤立主解码器子进程完整参数** | `QuickView.exe --decode-worker --input <path> --out-map <shm> --target-w <w> --target-h <h> [--full-decode] [--no-fake-base] [--preserve-float] [--hdr-headroom <f>]` | 通过命名共享内存回传解码像素与元数据；支持强制全尺寸解码、禁用伪基图、保留浮点 scRGB 及传递目标显示器 HDR 峰值余量。 | 由 Job Object 托管生命周期，异常或主进程退出时级联终止。 |
| **内置零开销基准测试参数组** | `--bench-first-frame` / `--bench-decode` / `--bench-flip <N>`；辅参 `--bench-decode-mode <mode>`、`--bench-warmup <N>`、`--bench-iters <N>`、`--bench-t0-qpc <qpc>`、`--bench-config <ini>`、`--bench-out <json>` | 绕过常规交互干扰，采集 QPC 高精度首帧呈现延迟（`t0 -> main -> decode -> commit -> present`）、私有工作集/提交内存与连续翻页序列指标并输出 JSON 报告。 | 激活期间全局禁止 `SaveConfig()` 写回用户 INI，保证基准环境纯净。 |
| **自更新清理与全量卸载入口** | `--cleanup-pid <pid>`；`--uninstall` | • `--cleanup-pid`：自更新替换重启后等待旧进程退出并清理残留 `.old` 文件。<br>• `--uninstall`：无需加载 QVX 插件 DLL，直接执行取消全部文件关联注册、向运行中的 `QuickViewPeek.exe` 与 `--peek-viewer` 窗口发送关闭消息并等待退出、删除 `HKCU\...\Run\QuickViewPeek` 开机自启项。 | `--uninstall` 作为工具模式在窗口创建前即同步执行完毕并退出。 |
| **QuickViewPeek 守护进程配置参数** | `QuickViewPeek.exe --config <path>` | 允许显式指定 `qv_peek.cfg` 二进制配置文件路径，供便携/多版本/测试隔离场景使用。 | 默认不传时读取同目录或隔离数据目录。 |
| **F12 Debug HUD 与 ETW 诊断采集** | `F12`（受 `[Advanced] EnableDebugFeatures` 总开关控制）；调试快捷键 `Ctrl+1/2/4/5`；外部脚本 `tools/QuickView_Diagnostic_Tool.bat` | • `EnableDebugFeatures == false` 时，ETW 日志宏（`QV_LOG`，Provider GUID `{a3a9c9e8-1d3a-4d5b-a15d-2498b73d6e5a}`）与 HUD 完全零开销短路。<br>• 开启后 `F12` 实时显示 FPS、加载器名称、Titan 就绪/总瓦片数、Fast/Heavy 队列与耗时/深取消次数、Direct D2D vs WIC vs Scout 上传通道与计数、以及 5 路脏矩形红绿灯（`IMGA/IMGB/GAL/STA/DYN`）；支持 `Ctrl+1`（Fast 开关）、`Ctrl+2`（Heavy 开关）、`Ctrl+4`（瓦片网格显示）、`Ctrl+5`（强制 HDR 模拟）。<br>• 外部管理员批处理脚本调用系统 `logman` 录制 `QuickView_Debug.etl`，并用 `tracerpt` 转换为 `QuickView_Review.csv` 供脱敏审阅。 | Debug HUD 位于独立顶层调试层，不影响主画布缩放与裁剪逻辑。 |

### 2.4 外围发版、MSIX 商店契约与外部依赖裁剪特征

| 功能 / 入口 | 触发 / 配置 | 精确行为规则 | 状态联动 |
| :--- | :--- | :--- | :--- |
| **三态发布形态行为矩阵** | MSIX 商店版（`IsPackagedApp()`） vs 桌面安装版 vs 便携版（`PortableMode`） | • **MSIX 商店版**：强制禁用 `PortableMode` 与应用内 `CheckUpdates`（仅关于页跳商店）；配置文件与插件数据落盘至包本地 AppData；禁止运行期写入系统文件关联注册表（改为编译期 `AppxManifest.xml` 静态声明 92 项 `FileTypeAssociation` + COM Surrogate `qv_shell_thumb.qvx` + `desktop:StartupTask` 启动任务）；包内仅预装无大模型权重的 `sr_ncnn_vulkan`、`qv_shell_thumb`、`qv_quick_peek`，且 UI 禁止卸载内置插件。<br>• **桌面安装版**：配置与插件数据落盘 `%LOCALAPPDATA%\QuickView\`；支持 1 秒延迟 `HKCU` 增量文件关联修复、内置自更新与无 UAC 壳扩展注册。<br>• **便携版**：同目录存在可写 `QuickView.ini` 时自动激活；配置与 `plugins_data` 随程序目录迁移；强制关闭 `FileAssocAutoRepair` 以免污染宿主机器注册表。 | `ConfigIO::ImportConfig` 与 `LoadConfig` 均强制校准 MSIX 与便携态不变量。 |
| **MSIX 打包与商店合规硬约束** | `packaging/msix/build_msix.ps1` + `AppxManifest.xml.in` | • 版本号第 4 段（Revision）在写入 MSIX 清单时强制归零（`X.Y.Z.0`）以满足商店校验。<br>• 必须通过 `makepri` 生成包含 `Square44x44Logo` `UNPLATED` 与 `LIGHTUNPLATED` 限定符的单体 `resources.pri`（禁用自动资源分包），并在打包后执行 ZIP 校验。<br>• 92 项扩展名的类型描述必须与 `FileAssociationManager.cpp` 单一数据源严格数量对齐；ThumbnailHandler 关联剔除 Windows 原生格式、商店 HEIC 扩展及通用 `.zip/.rar/.data/.cap`。 | `CMakeLists.txt` 默认开启 `/GS`（`ENABLE_SECURITY_COOKIE=ON`）与全静态 CRT（`/MT`）以满足 WACK 商店认证与单文件绿色便携要求。 |
| **外部依赖精简与编译特征** | `vcpkg.json` + `custom-ports/*` + `CMakeLists.txt` | • 使用 `clang-cl` + `Ninja` + `Full LTO` 构建，全静态链接 CRT，零运行时 DLL 分发依赖。<br>• 依赖严格裁剪：`libavif` 仅启用 `dav1d`；`libwebp` 仅 `simd` + `libwebpmux`；`libheif` 关闭默认特性；`ffmpeg` 仅启用 `avcodec` + `avformat` + `swscale`；第三方内联仅保留轻量单头文件/小库（`yyjson`、`wuffs`、`stb`、`tinyexr`、`unrar-mini`、`sqlite3`、`ncnn`、`zxing-cpp`、`webview2`）。 | v7 架构重构若替换或升级外部库，必须保持同等静态链接与编解码裁剪体积红线。 |

---

## 3. 《遗漏的 v6 血泪边界补充》

1. **异步配置刷盘禁止覆盖关闭瞬间的窗口几何**：后台线程池异步写入 `QuickView.ini` 时，必须加锁先从磁盘回读 `[View]` 节的 `LastWindowWasFullscreen / LastWindowWasMaximized / LastWindowW/H/X/Y` 六个键值再合并写入，防止慢速配置保存线程覆盖主窗口 `WM_CLOSE` 刚落盘的最新窗口坐标。
2. **配置文件导入的跨形态安全隔离**：`ConfigIO::ImportConfig` 必须先验证导入文件包含 QuickView 合法节/键特征，导入后立即在 MSIX 环境下强制锁死 `PortableMode=false` 与 `CheckUpdates=false`，在桌面环境下保留当前安装的便携态，防止用户跨设备导入便携版配置把商店版/安装版状态写乱。
3. **内置基准测试对用户配置的零污染**：任何 `--bench-*` 模式激活期间，`SaveConfig` / `SaveConfigSync` 必须直接短路返回，防止自动化跑分修改用户本地 INI。
4. **未开启调试开关时的 ETW 零开销短路**：`QV_LOG` 与 `Debug HUD` 必须受 `EnableDebugFeatures` 与 `TraceLoggingProviderEnabled` 双重短路保护；日常看图热路径严禁在未开启调试时产生字符串格式化或事件构建开销。
5. **卸载流程的零 DLL 加载原则**：`--uninstall` 入口必须在加载任何 QVX 插件 DLL 之前运行，直接清理 `HKCU` 关联与 `Run` 启动项并向 `QuickViewPeek` / `--peek-viewer` 发消息退场，防止插件 DLL 被自身卸载或安装程序锁定文件句柄。
6. **MSIX 商店包资源索引与版本号铁律**：MSIX 包版本号第 4 段必须强制置 `0`；禁用 `makepri` 自动资源分包并校验 `resources.pri` 含 `UNPLATED`/`LIGHTUNPLATED` 限定符，否则商店审核或任务栏无底色图标渲染必失败。
