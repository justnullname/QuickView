# QuickView v7.0 — M4 插件微内核净化、统一格式管理与 7 大官方插件逐一对齐总计划（SSOT）

> **持久化宪章**：本计划为 M4 全阶段唯一权威执行路线图，任何新开会话或上下文压缩后均以本文档 + `AGENTS.md`（§4C）+ `docs/v7_plan/05_decisions_log.md`（§28）+ `docs/v6_audit/04_plugins_shell_peek.md` 为准，**严禁跳步或妥协回退至宿主硬编码**。

---

## 1. 五项不可妥协的铁律

1. **宿主零插件身份硬编码，全能正交接口**
   - `src/` 内**严禁**出现按插件 ID/目录名猜测身份（如 `IsLikelyUpscalerDesc`）、硬编码特定插件菜单/按钮/快捷键（如写死 `core.tools.upscale` 菜单与 `Shift+S`），或硬编码特定插件设置行（如 `HostSr*` / `HostOcr*`）。
   - 宿主仅维护两类干净契约：**① 正交数据管线槽位**（`DECODER` / `IMAGE_PROCESSOR` / `ANALYZER` / `INDEXER` / `SHELL_EXT` / `PEEK`）；**② 通用自反馈原语**（`manifest.json contributes` + 通用参数/预设/资产反射 + `QVX_HostServices` 反向 API）。
   - **严格版本硬门禁（零老插件兼容包袱）**：v7 宿主要求插件必须满足 `abi_version == 3.3.0`（低于 `3.3.0` 的旧版 v6 插件如 `3.0.0` 一律自动标 `incompatible_abi = true` 禁用、严格 0 `LoadLibrary` 并提示强制更新）；同时支持插件在 `manifest.json` 声明 `"min_host_version"`（如 `"7.0.0"`），若高于当前宿主版本则自动禁用并提示升级主程序。
   - **内置 0 插件能力归宿主原生设置，绝不混入插件页**：系统内置 `Windows.Data.Pdf`、`WinRT OCR`、自动 OCR（`ocr_auto_live_text`）与文档静默选字（`document_silent_text_select`）属于宿主内置能力，其开关归属「设置 → 图像与色彩」，即使 0 插件也可配置。
2. **全链路自反馈声明（静态 0 `LoadLibrary` + 通用控件反射 + 运行期反向 API）**
   - **静态声明**：命令（8 语种标题 + `when` 位掩码 + `bindable`）、24×24 SVG Path 图标、Toolbar 槽位（多模式 + 排序 + `has_badge`）、右键菜单（`group` + `order`）、建议快捷键/手势（宿主防劫持仲裁）、InfoPanel L2 扩展行、解码器角色/优先级/扩展名，**全部在 `manifest.json` 声明**。
   - **设置页 100% 通用反射**：除现有 5 类 `QVX_ParamDesc`（`BOOL`/`INT`/`FLOAT`/`ENUM`/`STRING`）与通用模型预设下拉外，宿主补齐通用条件显隐 `visible_if`（如 `"auto_trigger=1"`）与通用控件原语（`ACTION` 按钮 / `DIR_LIST` / `HOTKEY`），绝不为任何具体插件在设置页写专属 `if`。
   - **运行期反向 API**：插件通过 `QVX_HostServices` 统一调用 OSD/进度、上下文查询、画布矢量叠加/托管 ROI、对比槽、分组画廊、文件变更通知。
3. **速度敏感型纯能力公式与严格零冷启税**
   - 判定公式：
     $$\text{IsLatencySensitive}(p, \text{ext}) \iff \text{Has}(\text{DECODER}) \land (p.\text{priority} == \text{OVERRIDE}) \land p.\text{enabled} \land \text{TakeoverOn}(p, \text{ext})$$
   - **零冷启税**：`PluginRegistry` 扫描后将当前生效的覆盖扩展名集合写入 `config.json` 的轻量快照 `local.active_override_exts`（启动必读 `config.json`，内存查表 ~10 ns）。打开未命中的内置快格式（JPEG/PNG/WebP/JXL/AVIF/RAW）时，Frame 0 前**严格 0 插件扫盘、0 `LoadLibrary`、0.00 ms 附加税**；命中覆盖格式时 Frame 0 直接直通插件跳过慢速 WIC/WinRT。
   - **防第三方劫持内置极速格式**：对宿主原生高速解码格式（`FastBuiltIn`），第三方插件即便标 `OVERRIDE`，默认接管开关关闭，仅用户手动启用才生效；对慢速系统兜底格式（`.heic/.heif/.hif/.pdf`），默认允许接管。
   - **非阻断型功能插件（SR/OCR/Indexer/第三方工具）**：未触发时严格不载入；用完 30–60s 空闲强制销毁上下文释放权重与显存；重型后台任务走独立 `--*-worker` 低优子进程（2048 MiB Job Object + EcoQoS + 空闲自毁）。
4. **单一事实来源 `qv_core::FormatRegistry`（完整吸收 v6 精华并动态融合插件）**
   - 完整吸收 v6 `SupportedExtensions.h` 精华（UTF-8 编译期分段、`AssocExtCategory`、文件关联 3 预设、`SHELL_THUMB_*` 6 组 92 项、`RENDERED_PAIR_EXTENSIONS`、`IsPlaylistImageExtension`、支持 VFS `|` 的 `ExtractExtensionUtf8`、以及内建通道快慢分级）。
   - 运行期合并已启用解码插件声明的 `ROLE_IMAGE` / `ROLE_DOCUMENT` / `ROLE_MEDIA` 扩展名，**全仓统一供目录导航、ArchiveVFS、`Ctrl+O` 动态筛选器、Heavy 车道路由、冷启覆盖快照与文件关联消费**，彻底消灭全仓 6 处散落硬编码扩展名表。
5. **大模型超分纯粹性 + 体积/安全红线**
   - AI 超分绝不私自降级至 AMD FSR 1.0（空间缩放算法独立归「图像与色彩 → 缩放算法」）；缺权重/OOM/失败时直接反馈明确 8 语种错误 OSD 并保持原图不变。
   - 硬红线持续死守：PE 静态导入 **3 DLL**（`KERNEL32`/`USER32`/`GDI32`）、`Release-LTO` `QuickView7.exe` **`< 8.50 MiB`**（新增生产 `.cpp` 全加 `/clang:-Oz`）、所有 `.cpp <= 600` 行、5 冻结文件与 `QuickView/` 0 diff、全量 `Debug-ASan` + `check_gates.py` + `gui_chaos_gate --seed 2026` 全绿。

---

## 2. M4 五步逐插件对齐总路线图（严格按序、每步独立验收封箱）

> **当前基线**：`v7-dev @ 666babd`（M4-B 已封箱）；工作区保留有 M4-C1 已验证的干净底层原语（`rhi_processor_interop.cpp` 推理期解锁无死锁、`ocr_service.cpp`、`winrt_ocr_fallback.cpp`、`canvas_overlay.cpp`、Toolbar 4 模式与 v6 原版细线图标）。**Step 1 将就地保留干净底层并彻底清洗上层硬编码胶水。**

| 阶段 | 核心交付与清污范围 | 必须闭合的对齐项与门禁 | 进度状态 |
| :--- | :--- | :--- | :--- |
| **Step 1：统一 `FormatRegistry` + `contributes` 全链路闭环 + 设置通用原语** | 1. 升级 `supported_extensions.h` 吸收 v6 精华，新增 `qv_core::FormatRegistry`（含 `config.json` `local.active_override_exts` 速度敏感快照），**删除全仓 6 处散落扩展名表**（`IsPluginEligibleExtension` / `IsBuiltInFastExt` / `IsHeavyBootExt` / `IsHeavyInteractiveExt` / `win_shell_ops.cpp` 硬编码过滤串 / `ArchiveVFS` 漏插件格式）。<br>2. 打通 `contributes` 4 处断头路：① `contributes.menus` 按 `group`/`order` 真入右键菜单；② `contributes.commands`（`bindable`）真入快捷键录制器、鼠标手势与 4/8 向手势轮编辑器；③ `contributes.toolbar` 支持 4 模式 + 禁用插件实时隐藏 + 通用角标；④ `QVX_ParamDesc` 尾部 `struct_size` 门控扩展 `visible_if` 条件显隐与通用 `QVX_PARAM_TYPE_ACTION` 按钮。<br>3. 保留 M4-C1 干净底层，**彻底清除** `IsLikelyUpscalerDesc`、`HostSr*`/`HostOcr*` 与硬编码右键/热键。 | • 快格式冷启 0 扫盘 / 0 `LoadLibrary`<br>• `Ctrl+O` 自动出现插件新格式<br>• `Settings` 快捷键/手势编辑器可选 `ext.*`<br>• 禁用插件实时隐藏按钮/菜单/命令<br>• `Release-LTO <= 8.16 MiB`、3 DLL、全门禁全绿并 `git commit` 封箱 | **✅ 已封箱（`8.159 MiB`）** |
| **Step 2：回头对齐已封箱双解码插件（`#1 media_ffmpeg` + `#2 decoder_mupdf`）** | 1. **`media_ffmpeg` v0.2.1**：切入 `FormatRegistry` + 设置改 `takeover_builtin`/启停即时刷新 `active_override_exts` + 复核 `04#15`（网络盘禁 MMF、单帧缩略图 64MP 熔断）与 70 连翻。<br>2. **`decoder_mupdf` v0.3.0**：CMake 头文件切向 `src/core/plugin/abi` v3.3，补齐 **改排版参数重排总页数后按原阅读进度比例保页位**、**打开文档自动静默提取原生文本层（4px 拖放行翻页闭环）**、归档内多页文档内存流租约支持。 | • 改变 EPUB 字号后阅读进度百分比守恒<br>• 打开 PDF 无需按 `Alt+O` 即可直接拖选文字，单击 `<4px` 照常翻页<br>• 25 样本 + 70 连翻复测全绿并封箱 | **✅ 已封箱（`8.170 MiB`）** |
| **Step 2B：Toolbar 对齐 v6 已就绪 4 按钮 + OCR 显式强调色高亮精修 + 霓虹光晕** | 1. 补齐后端已就绪的 4 个 Standard 工具栏按钮（`core.view.lock_window` 锁窗、`core.view.book_mode` 书本模式、`core.image.raw_toggle` RAW 切换、`core.image.gamut_warning` 色域警告），按 v6 原版 24×24 图标、动态显隐与高亮态对齐；永久裁剪 `AnimDirtyRect`。<br>2. 双轨 OCR 视觉精修（静默 0 框免打扰，显式主题强调色轻底+悬停加深+URL 预览胶囊+光标联动）。<br>3. 锁定态升级为 Windows `AccentPalette` 7 槽选色 + 纯整数 RGB 霓虹化 + 多项式灯管光晕 `glow=(1-r²)²` + 反色高对比图标。 | • 4 按钮真接线不空转、按上下文自动显隐<br>• 显式 OCR 白底/黑底清晰、静默 0 打扰<br>• 锁定光晕高对比无硬边框<br>• `Release-LTO <= 8.18 MiB`、3 DLL、全门禁全绿并封箱 | **✅ 已封箱（`8.178 MiB`）** |
| **Step 3：对齐 `#3 sr_ncnn_vulkan`（零宿主特判标杆）** | 1. 在 `QVX_HostServices` 增加通用反向动作 `request_host_action` 并在 `src/core/plugin/abi/qvx_sdk.hpp` 提供无 `QuickView/` 依赖的纯 C++23 插件 SDK。<br>2. 升级 `plugins/sr/sr_ncnn_vulkan/` 至 v0.4.0（`abi_version: 3.3.0`, `min_host_version: 7.0.0`, CMake 头文件切至 `src/core/plugin/abi`）：`manifest.json` 自声明 `contributes`（8 语种命令、闭合 24×24 SVG 图标、右键 `tools` 项、建议 `Shift+S`）；自身参数表用 `visible_if: "auto_trigger=1"` 声明 6 个参数（含 `0=自动`/`0=不限` 零值语义）。<br>3. 宿主 `viewer_sr_bridge` 彻底零硬编码化并删 9 个死 `sr_*` 配置键，补齐动态倍率路由与同图 0ms 缓存快切；插件卡片通用补齐分组强调色竖条、`(i)` 悬停说明、修改态 `↺` 复位与滑块微调。 | • 未装插件时菜单/快捷键/工具栏 0 痕迹<br>• 宿主 0 行 SR 专属命令/热键/设置硬编码<br>• 自动倍率路由 + 0ms 复放大快切实测通过并封箱 | **✅ 已封箱（`8.186 MiB`）** |
| **Step 3B：核心交互与视觉 4 项纠偏** | 1. **锁窗跟随缩放**：不碰冻结 `viewer_session_input.cpp`，在 `ViewerInputRouter` 拦截未锁窗 `MouseWheel` 调 `ApplyWindowAnchorZoom`（含工作区边缘钳制与溢出平移），并让 `zoom_100` / `fit` / `rotate` 在未锁窗下调用 `ComputeAdaptedWindowRect`。<br>2. **右键菜单设置与退出沉底**：修正 `viewer_context_builder.cpp` 将插件菜单（`ext_items`）放在 `设置` 与 `退出` 之前（分隔线隔开），保证 `设置`/`退出` 始终沉底。<br>3. **左键拖拽还原 v6 默认 + 可选智能拖拽**：`core.mouse.window_drag` 恢复纯无条件拖窗（100% 还原 v6 默认手感）；新增可选动作 `core.mouse.smart_drag`（溢出平移、否则拖窗）供喜欢混合模式的用户选用。<br>4. **OSD 进度条高对比霓虹化**：复用 Step 2B `ResolveActiveGlowFill`（`AccentPalette` 霓虹通道）+ 深底凹槽 + 3dp 粗细 + 亮色顶边/进度头亮点。 | • 解锁窗口后滚轮/`F`/`Z`/旋转/切图均自适应窗口，锁定则固定<br>• 插件菜单位于设置/退出上方<br>• 默认左键拖窗、中键平移；可选智能拖拽<br>• 超分 OSD 进度条高反差清晰<br>• `Release-LTO <= 8.19 MiB`、3 DLL、全门禁全绿并封箱 | **▶ 当前开工** |
| **Step 4：对齐 `#4 ocr_ppocr_ncnn`（+ 内置 WinRT OCR 兜底）** | 1. 升级 `plugins/ocr/ocr_ppocr_ncnn/` 至 QVX v3.3：`manifest.json` 自声明 `contributes`（命令、参数与自定义模型目录）；宿主保留 0 插件时内置 WinRT OCR 开箱可用。<br>2. 补齐 v6 精华：**350ms 视觉自动 Live Text**、**旋转/翻转无损保留 OCR 选区（不清空）**、**QR/URL 悬停预览胶囊**、静默选区自动点亮工具栏 OCR 按钮、60s 空闲上下文释显存。 | • 旋转 90° 后已有 OCR 高亮无缝跟随<br>• 悬停 QR/URL 先弹预览胶囊再安全打开/复制<br>• 60s 空闲显存归零断言通过并封箱 | 待启动 |
| **Step 5：逐一现场调查并对齐 `#5 indexer_similarity_ncnn` → `#6 qv_shell_thumb` → `#7 qv_quick_peek` → 插件市场与安全更新器** | 每个插件动工前必须先做 1 次同规格现场审计，全部走 `contributes` + 通用宿主 API 落地：<br>• **5A（`indexer_similarity_ncnn`）**：`--indexer-worker`（2048 MiB Job Object + EcoQoS + 单写者锁 + 毒图 2 次熔断 + 低熵 `<8.0` 防 Hub）、宿主低优线程安全 `decode_thumbnail`、通用 `DIR_LIST` + `ACTION` 设置控件、Toolbar 通用角标源（`<0.1ms` 异步查库）、通用 `push_gallery_view` 4 色并查集分组画廊与删图同步。<br>• **5B（`qv_shell_thumb` + `qv_quick_peek` + `--decode-worker` 低配 Titan 慢开兜底）**：`--thumb-worker` / `--peek-viewer` / `--decode-worker` 隔离入口、通用 `HOTKEY` 参数行、对齐 `04#16~#21` 全部边界，并借鉴 v6 Sparse MMF + 单线程自适应解决低配机无损巨型 JXL 预览 `[Skipped: RAM Guard]` 误杀。<br>• **5C（插件中心 / 资产下载 / 安全卸载 + M4 收官）**：动态 `winhttp.dll` 8 跳白名单 + `bcrypt.dll` SHA-256 + 版本化原子替换 + `.pending_delete` 安全卸载 + 正式基准报告落盘 `docs/v7_plan/reports/` + 生成 `docs/dev/plugin_qvx_v3.md`。*(注：原 v6 内置 AI Action 已拍板转为 **M5 独立官方插件**，零侵入主程序。)* | • 7 大官方插件全量零宿主硬编码跑通<br>• 低配机巨图慢开不误杀 + 高配机满血<br>• 全量 25 样本 + 70 全混合连翻正式基线达标<br>• Release-LTO `< 8.50 MiB`，3 静态 DLL，进入 M5 | 待启动 |

---

## 3. 每个插件的验收硬标准（拒绝把用户当人肉 QA）

每一步交卷前，执行方与审查方必须对照以下 4 条逐项过筛，缺一不可：
1. **零硬编码审查**：`rg` 检索 `src/`，确认没有新增任何插件 ID/路径猜测、专属菜单/按钮硬编码、专属设置行枚举或散落扩展名数组。
2. **v6 契约逐条核对**：逐条对照 `docs/v6_audit/04_plugins_shell_peek.md` 对应条目，明确标出「已对齐 / 通用原语替代 / 刻意裁剪及理由」，不漏细节。
3. **资源与速度门禁**：冷启快格式 0 `LoadLibrary`、空闲显存回收/子进程内存顶有效、`Release-LTO` 体积增量符合预算、3 静态 DLL、`check_gates.py` 0 错 0 警、`Debug-ASan` 全量 PASS、`gui_chaos_gate --seed 2026` PASS。
4. **真机清单自检**：把每一项交互场景浓缩成 60 秒可验证清单，只让用户做最终眼验拍板，绝不把未接线的半成品甩给用户排查。
