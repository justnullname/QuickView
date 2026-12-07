# QuickView v7.0 目录树与跨层公开接口契约

> **设计红线**：
> 1. 所有公开接口（`src/core`、`src/codecs`、`src/rhi`、`src/ui`）为纯 C++23（`-fno-exceptions -fno-rtti`），**绝对禁止 `#include <windows.h>`、`std::function`、`std::wstring`、`try/catch/throw`、`dynamic_cast` 与任何 D2D 类型**。
> 2. 全链路字符串统一 UTF-8（`std::string` / `std::string_view`），热路径使用裸指针 `T*`、引用或 `std::span`，所有权明确交由 `std::unique_ptr` 或定制 `ReleaseFn`。
> 3. 每个 `.cpp` 文件严格控制在 **200~550 行**（绝不超过 600 行软红线 / 800 行硬红线）。仅在此锁定**跨层公开 `.h` 契约**，不为 `.cpp` 提前过度设计私有 helper。

---

## 1. v7 独立 `src/` 五层目录树与单文件职责清单

```text
src/
├── CMakeLists.txt                     # 五层 DAG 目标树、编译警告、DelayLoad 与 -O2/-Oz 分层规则
├── core/                              # [Layer 1] qv_core (Pure C++23, No Windows headers)
│   ├── include/qv_core/
│   │   ├── types.h                    # 基础POD：RectF/SizeU/PointF/RgbaF/GenerationId/ErrorCode
│   │   ├── str_util.h                 # UTF-8/ASCII 大小写无关比较、自然排序、路径规范化
│   │   ├── byte_source.h              # IByteSource 只读字节流/内存映射视图抽象
│   │   ├── command_bus.h              # 契约1：CommandId / WhenMask / CommandBus
│   │   ├── input_arbiter.h            # 契约2：InputEvent / InputResult / InputArbiter
│   │   ├── pixel_frame.h              # 契约3：PixelFormat(含YUV) / PixelFrame / GainMapData
│   │   ├── mip_pyramid.h              # 契约4：TileKey / MipPyramid / TileAtlasSlot
│   │   ├── memory_governor.h          # 契约5：MemoryBudgetGovernor / JobLane / JobScheduler
│   │   ├── config_store.h             # 结构化 AppConfig 与单遍线性 INI 解析器
│   │   ├── view_state.h               # 视口状态、缩放锚点、EXIF/视觉翻转数学、裁剪坐标
│   │   ├── file_navigator.h           # 列表扫描接口、排序、RAW+JPEG 配对、跨容器状态
│   │   ├── supported_extensions.h     # 92+44+归档+文档扩展名编译期查找表
│   │   ├── compare_controller.h       # 双图并排/卷帘对比会话状态机
│   │   ├── rating_store.h             # 400ms 防抖评分会话、冲突校验、undo 历史栈
│   │   ├── ocr_service.h              # 三层 OCR 路由与选区坐标投影
│   │   ├── ai_action_service.h        # AI 预设管理、请求世代隔离与局部重绘合成坐标
│   │   └── plugin_host.h              # 契约10：IPluginHost / ContributesManifest
│   ├── plugin/abi/                    # 原样复用 QVX v3 纯 C11 ABI 头文件 (qvx_*.h + qvx_sdk.hpp)
│   └── src/                           # 所有 .cpp 严格 <= 550 行
│       ├── str_util.cpp               (~220行) UTF-8 自然排序、路径剥离、安全校验
│       ├── command_bus.cpp            (~280行) 命令注册表、WhenMask 评估、徽标/勾选联动
│       ├── input_arbiter.cpp          (~480行) 45ms Warp、0/220ms 单双击、350ms 防穿透、手势轮
│       ├── viewport_physics.cpp       (~360行) 锚点缩放触边不漂移、RTS 幂律平移、像素网格对齐
│       ├── mip_pyramid.cpp            (~420行) 9级 LOD 选择、螺旋调度、90% 水位淘汰、单调状态机
│       ├── memory_governor.cpp        (~380行) 多域预算分账、Scratch Arena 64MB 硬退水
│       ├── job_scheduler.cpp          (~450行) 4车道并发调度、75ms 翻页防抖、方向感知非对称预取
│       ├── frame_cache.cpp            (~300行) 紧凑 CPU 帧 LRU (±1 保护区)
│       ├── config_store.cpp           (~480行) 单次 ReadFile 线性 INI 解析、几何回读合并、导入校验
│       ├── file_navigator.cpp         (~520行) 延迟水合扫描、排序、64 文件 EXIF 熔断、边界切换
│       ├── raw_pairing.cpp            (~320行) 严格/宽松 RAW+JPEG 配对、短名防误匹配
│       ├── compare_controller.cpp     (~350行) 对比同步缩放、配对对比、超分对比、空目录退回
│       ├── rating_store.cpp           (~280行) 400ms 防抖调度、600ms 自写回声时间戳、32步 Undo
│       ├── ocr_service.cpp            (~320行) 原生文本/PP-OCR/WinRT 三层路由、QR URL 安全校验
│       ├── ai_action_service.cpp      (~400行) ai_actions.json 解析、世代号防串图、6px 羽化回贴
│       ├── plugin_registry.cpp        (~420行) 静态 manifest.json + contributes 扫描（0 LoadLibrary）
│       ├── plugin_host.cpp            (~500行) QVX v3 宿主服务、2槽租约锁、永不热 FreeLibrary
│       └── plugin_updater.cpp         (~380行) HTTPS 白名单逐跳校验、SHA-256、版本化替换与卸载
│
├── codecs/                            # [Layer 2A] qv_codecs (Pure C++23, CPU/SIMD Codecs & Color)
│   ├── include/qv_codecs/
│   │   ├── decoder.h                  # 契约6：IDecoder / IAnimationDecoder / CodecRegistry
│   │   ├── color_pipeline.h           # 契约7：ColorPipeline / lcms2 3D LUT Baker / ToneMap
│   │   ├── color_math.h               # 样条曲线拟合、32768桶直方图、色域检测数学
│   │   ├── simd_pixel_ops.h           # Highway SIMD 像素格式转换与熵算子接口
│   │   ├── archive_vfs.h              # ZIP / Solid RAR 虚拟文件系统
│   │   ├── exif_parser.h              # EXIF 解析与快速头部尺寸探测
│   │   └── lossless_transform.h       # JPEG 无损 MCU 变换与容器元数据原地重写
│   └── src/
│       ├── codec_registry.cpp         (~420行) 三步魔数探测、快慢分流、安全扩展名路由
│       ├── preview_extractor.cpp      (~440行) 大文件零映射直出（8BIM/EXIF 4门禁/DC/PNG流采样）
│       ├── codec_jpeg.cpp             (~380行) TurboJPEG YUV直传、1/8缩放、UltraHDR GainMap分离
│       ├── codec_wuffs.cpp            (~450行) Wuffs PNG/GIF/BMP、128KB 流式 PNG 缩略图
│       ├── codec_jxl.cpp              (~420行) libjxl 1:8 DC 基图直出、流式回调、区域瓦片解码
│       ├── codec_avif.cpp             (~380行) libavif YUV420/444/P010直传、GainMap、网格缩略图
│       ├── codec_heif_stub.cpp        (~180行) ISOBMFF 探测、EXIF 缩略图提速、委托插件/PAL兜底
│       ├── codec_raw.cpp              (~320行) LibRaw 44种RAW拦截、禁缩略图解拜耳、堆分配防爆栈
│       ├── codec_tiff.cpp             (~480行) MiniTIFF 龟兔判环、4096页、LZW/Deflate/CMYK/区域解
│       ├── codec_tiff_lzw.cpp         (~200行) 定长栈字典 LZW 解码器
│       ├── codec_psd.cpp              (~320行) PSD/PSB 8/16/32-bit RLE 与 8BIM 预览
│       ├── codec_exr_hdr.cpp          (~380行) TinyEXR + Radiance HDR + NaN/Inf 净化
│       ├── codec_ico_ani.cpp          (~420行) ICO 22B单图标封装、Contact Sheet 元数据、ANI防炸弹
│       ├── codec_stb_eps_tga.cpp      (~380行) TGA/QOI/PCX/PNM/WBMP/EPS 4级零依赖预览
│       ├── svg_classifier.cpp         (~340行) 单遍 XML 复杂 SVG 扫描、Pattern 拆包、两阶段净化
│       ├── anim_webp_avif_jxl.cpp     (~480行) 动图首帧零开销、256MB 稀疏关键帧索引、0ms->100ms
│       ├── simd_pixel_ops.cpp         (~500行) Google Highway (SSE4+AVX2) RGBA/BGRA/YUV/熵计算
│       ├── color_math.cpp             (~420行) 样条参数求解、PQ/OKLab 计算
│       ├── color_pipeline.cpp         (~480行) lcms2 33³/65³ 3D LUT 烘焙、16槽哈希缓存、软打样
│       ├── exif_parser.cpp            (~520行) 零依赖 EXIF 解析（带边界防护）
│       ├── archive_vfs.cpp            (~520行) ZIP EOCD/防穿越 + Solid RAR 流缓存与 10000 跳熔断
│       ├── lossless_transform.cpp     (~420行) JPEG ≤100MB 无损旋转/边缘裁剪与原子替换
│       ├── rating_writer.cpp          (~540行) XMP 侧车与多容器无损元数据重写
│       └── image_exporter.cpp         (~420行) 裁剪/缩放/ICC 嵌入编码编排（实际编码委托 PAL/Codec）
│
├── rhi/                               # [Layer 2B] qv_rhi (D3D11 + DComp + UberShader + SDF UI)
│   ├── include/qv_rhi/
│   │   ├── rhi_device.h               # 契约8：IRhiDevice / UberCanvasUniforms / Frame0BlitDesc
│   │   └── sdf_ui.h                   # 契约9：SdfPrimitive / IGlyphAtlas / ISdfUiBatcher
│   ├── shaders/
│   │   ├── uber_canvas.hlsl           # 单Pass超级画布 PS（YUV/GainMap/3D LUT/ToneMap/EASU/Split）
│   │   ├── tone_map_common.hlsli      # 共享 EOTF、SanitizeFinite、OKLab 色域滚降
│   │   ├── kawase_blur.hlsl           # 1/4 分辨率降采样 + 双Pass Kawase 模糊
│   │   ├── sdf_liquid_glass.hlsl      # 实例化 Squircle 超椭圆折射/色散/菲涅尔/蓝噪声/空心阴影
│   │   ├── glyph_icon_quad.hlsl       # LCD ClearType / 灰度字形 & 矢量图标批处理 PS
│   │   └── image_analysis_cs.hlsl     # 256桶直方图 + 256/1024px 色域溢出检测 CS
│   └── src/
│       ├── d3d11_device.cpp           (~460行) MINIMUM_POWER 适配器、DelayLoad D3D11/DXGI、16K 探针
│       ├── dcomp_presenter.cpp        (~420行) Frame0->DComp 原子热接管、SwapChain/scRGB FP16 切换
│       ├── texture_pool.cpp           (~380行) 标准纹理/YUV平面纹理/稀疏 512x512 Tile Atlas 槽管理
│       ├── uber_canvas_pass.cpp       (~400行) 单Pass绘制、MipPyramid 9级绘制、双图卷帘裁剪
│       ├── sdf_ui_batcher.cpp         (~480行) 3-Pass UI 批处理、Kawase 模糊、实例缓冲区提交
│       ├── glyph_icon_atlas.cpp       (~440行) 动态 Shelf-Pack 2048² 图集、LRU 驱逐与上传
│       └── svg_path_rasterizer.cpp    (~280行) 无 D2D 24×24 Bezier/SVG Path 扫描线超采样光栅化
│
├── ui/                                # [Layer 3] qv_ui (Pure C++23 Declarative UI & i18n)
│   ├── include/qv_ui/
│   │   ├── ui_root.h                  # UI 顶层布局、命中测试、焦点与 350ms 护栏状态
│   │   ├── theme_system.h             # 亮/暗/系统跟随、强调色色阶、.qvtheme 导入导出
│   │   └── i18n_strings.h             # 8 语种 UTF-8 StringId 零拷贝索引接口
│   └── src/
│       ├── ui_root.cpp                (~420行) 分层绘制调度、窗口控制按钮、欢迎页、边缘指示器
│       ├── toolbar_view.cpp           (~480行) 模式优先级、动态 contributes 按钮、窄窗退让
│       ├── hud_osd.cpp                (~380行) 瞬时/长驻双栈 OSD、对比双胶囊、动画进度条
│       ├── info_panel.cpp             (~480行) 精简/完整面板、256级直方图、点击复制与气泡
│       ├── compare_hud.cpp            (~320行) Lite/Normal/Full 三档对比 HUD 与双叠影直方图
│       ├── minimap_view.cpp           (~240行) 鸟瞰导航窗、旋转同步、拖拽与悬停平移
│       ├── gallery_view.cpp           (~540行) 胶片条↔全屏网格/详情、并查集分组芯片、防抖缩放
│       ├── context_menu_view.cpp      (~440行) 顶部 4 快捷栏 + 级联子菜单 + 自定义排序显示
│       ├── settings_schema.cpp        (~520行) 10 分页声明式 Schema 定义与冲突检测
│       ├── settings_view.cpp          (~480行) 声明式列表渲染器、滑块内联输入、异步重建
│       ├── modal_views.cpp            (~460行) 帮助页(F1)、通用确认弹窗、Export 面板、Print 预览
│       ├── tool_overlays.cpp          (~480行) 裁剪框(W/H输入)、OCR 划词选区与 QR、AI 浮层(1~9)
│       ├── gesture_wheel_view.cpp     (~260行) 4/8 向径向手势轮与扇区高亮绘制
│       ├── widgets.cpp                (~480行) 纯 SDF 开关/滑块/下拉框/单行多行文本编辑器(含IME串)
│       ├── theme_system.cpp           (~360行) 强调色亮度钳位、液态玻璃配置联动
│       ├── icon_library.cpp           (~320行) 内置图标映射与动态插件 SVG Path 注册表
│       └── i18n_strings.cpp           (~500行，按语种拆分或二进制压缩串表) 8 语种零拷贝 UTF-8 表
│
├── pal_win32/                         # [Layer 4] qv_pal_win32 (Win32 / DWrite / IME / System)
│   ├── include/qv_pal/
│   │   └── platform.h                 # 契约11：IPlatform / IWindow / IGlyphRasterizer / IFallbackRasterizer
│   ├── fallback/                      # 隔离区：仅此处允许运行时 LoadLibrary("d2d1.dll") / gdiplus
│   │   ├── winrt_pdf_fallback.cpp     (~420行) 无 MuPDF 时按需加载 d2d1.dll 离屏光栅化 PDF
│   │   ├── wic_fallback.cpp           (~360行) 延迟加载 windowscodecs.dll 解码/导出兜底
│   │   └── metafile_gdiplus.cpp       (~320行) 延迟加载 gdiplus.dll 黑白双底 WMF/EMF 重建
│   └── src/
│       ├── win_utf8.cpp               (~140行) 全仓唯一合法 UTF-8 <-> UTF-16 转换入口
│       ├── win_platform.cpp           (~380行) DelayLoad 封装、SystemInfo、MSIX/便携检测、DPAPI
│       ├── win_window.cpp             (~520行) 无边框 HWND、Frame0 GDI Blit、DPI 跳变与任务栏避让
│       ├── win_ime.cpp                (~260行) 默认解绑 HIMC、按需挂载、候选窗锚定与组合串提取
│       ├── win_dwrite_rasterizer.cpp  (~360行) IDWriteTextLayout + CreateAlphaTexture 无 D2D 光栅化
│       ├── win_dir_watcher.cpp        (~320行) ReadDirectoryChangesW 300ms 防抖与自写回声屏蔽
│       ├── explorer_cursor.cpp        (~340行) COM Explorer 排序/选区同步（重入锁保护）
│       ├── display_color_monitor.cpp  (~380行) DXGI + QueryDisplayConfig + WinRT + ICC 16屏缓存
│       ├── win_clipboard.cpp          (~320行) PNG + CF_DIB 延迟渲染(禁 CF_DIBV5)、HDROP/Path
│       ├── win_print_service.cpp      (~440行) 打印机枚举、双精度分页输出与后台隐藏保活
│       ├── win_file_assoc.cpp         (~420行) 无 UAC HKCU 关联、1000ms 指纹差分修复
│       ├── win_updater.cpp            (~380行) WinHTTP 白名单重定向、SHA-256、.old 替换与清理
│       ├── process_router.cpp         (~340行) Session+MSIX 命名管道、未加引号路径贪婪重组
│       ├── webview_svg_host.cpp       (~520行) 独立后台线程/主视图 WebView2 沙箱、403拦截与ROI
│       └── winrt_ocr_backend.cpp      (~320行) WinRT OCR 滑窗切片与 <64px 补边
│
├── app/                               # [Layer 5] qv_app (Executable Entry & Workers)
│   ├── main.cpp                       (~380行) wWinMain、参数路由、单进程多窗口消息循环
│   ├── boot_pipeline.cpp              (~320行) Frame0 极速并发启动 + 延迟水合 + 后台 GPU 接管
│   ├── viewer_session.cpp             (~460行) 绑定单 HWND 的 Core/UI/RHI 粘合控制器与切图管线
│   ├── worker_decode.cpp              (~300行) --decode-worker 共享内存隔离解码子进程
│   ├── worker_thumb.cpp               (~360行) --thumb-worker Named Pipe 守护进程与看门狗
│   ├── bench_hooks.cpp                (~320行) --bench-* QPC 采集与零污染 JSON 输出
│   └── res/                           # QuickView.rc, QuickView.manifest, icc/*.icc, QuickView.ico
│
├── tests_v7/                          # 独立纯 C++23 / PAL GTest 套件 (Debug-ASan/UBSan 必过)
└── tools/v7_gates/                    # CMake/IAT/行数/禁用API 门禁检查脚本 (check_gates.py)
```

---

## 2. 跨层核心 `.h` 接口与数据结构契约（11 个核心头文件）

### 契约 1：`src/core/include/qv_core/command_bus.h`
> 统一内置动作与第三方插件命令，实现**零硬编码 `CommandBus` + `uint32_t when_mask` 声明式上下文激活**。

```cpp
#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace qv::core {

using CommandId = uint32_t;

// Context predicate bitmask evaluated each state tick (no string parsing on hot path).
enum WhenMask : uint32_t {
    WHEN_NONE            = 0,
    WHEN_HAS_IMAGE       = 1u << 0,
    WHEN_IS_ANIMATED     = 1u << 1,
    WHEN_IS_MULTIPAGE    = 1u << 2,
    WHEN_IS_BOOK_MODE    = 1u << 3,
    WHEN_IS_COMPARE_MODE = 1u << 4,
    WHEN_IS_CROP_MODE    = 1u << 5,
    WHEN_IS_OCR_MODE     = 1u << 6,
    WHEN_IS_OVERLAY_MODE = 1u << 7,
    WHEN_IS_GALLERY_OPEN = 1u << 8,
    WHEN_IS_DIRTY        = 1u << 9,
    WHEN_IS_READONLY     = 1u << 10,
    WHEN_HAS_RAW_OR_PAIR = 1u << 11,
    WHEN_HAS_UNDO        = 1u << 12,
    WHEN_IS_HDR_ACTIVE   = 1u << 13,
    WHEN_EXT_MISMATCH    = 1u << 14,
};

enum class CommandGroup : uint8_t {
    File, View, Transform, Navigate, Playback, Compare, Tools, Plugin, System
};

struct CommandContext {
    uint64_t window_id;
    uint32_t active_when_mask;
    std::string_view active_file_utf8;
    std::string_view param_json_utf8; // Optional command argument
};

struct CommandBadge {
    uint32_t count;      // 0 = hidden, >99 displays "99+"
    bool     highlight;  // Accent tint active
    bool     checked;    // Toggle state
};

using CommandInvokeFn = bool (*)(void* user_ctx, const CommandContext& ctx);
using CommandBadgeFn  = CommandBadge (*)(void* user_ctx, uint32_t active_when_mask);

// Registration input descriptor. CommandBus copies and owns all string storage internally
// so plugin rescans never leave dangling std::string_view references.
struct CommandDesc {
    CommandId        id;
    std::string_view key;            // e.g. "view.rotate_cw" or "plugin.com.quickview.sr.upscale"
    std::string_view title_i18n_key; // StringId or localized UTF-8 title
    std::string_view icon_id;        // Key in IconLibrary (built-in or plugin SVG path)
    CommandGroup     group;
    uint32_t         required_mask;  // Enabled iff (active & required_mask) == required_mask
    uint32_t         forbidden_mask; // Disabled if (active & forbidden_mask) != 0
    CommandInvokeFn  invoke;
    CommandBadgeFn   query_badge;    // Optional, nullptr if stateless
    void*            user_ctx;
};

class CommandBus {
public:
    virtual ~CommandBus() = default;
    // Copies strings into internal stable storage; returned CommandDesc views remain valid until unregister.
    virtual CommandId RegisterCommand(const CommandDesc& desc) = 0;
    virtual bool UnregisterByPrefix(std::string_view key_prefix) = 0;
    virtual bool Dispatch(CommandId id, const CommandContext& ctx) = 0;
    virtual bool DispatchByKey(std::string_view key, const CommandContext& ctx) = 0;
    virtual bool IsEnabled(CommandId id, uint32_t active_when_mask) const noexcept = 0;
    virtual CommandBadge QueryBadge(CommandId id, uint32_t active_when_mask) const noexcept = 0;
    virtual std::span<const CommandDesc> AllCommands() const noexcept = 0;
};

} // namespace qv::core
```

### 契约 2：`src/core/include/qv_core/input_arbiter.h`
> 纯确定性输入仲裁状态机（0ms/220ms 单双击、45ms Warp、350ms 防穿透、边缘防反转手势轮、IME 锁死），**与 HWND 解耦，可直接在 Linux/Win32 GTest 下 100% 单元测试**。

```cpp
#pragma once
#include <cstdint>

namespace qv::core {

enum class MouseButton : uint8_t { None, Left, Middle, Right, X1, X2 };
enum class ModKeyFlags : uint8_t {
    None  = 0,
    Ctrl  = 1u << 0,
    Shift = 1u << 1,
    Alt   = 1u << 2,
    Win   = 1u << 3
};

enum class InputEventType : uint8_t {
    KeyDown, KeyUp, CharInput,
    MouseDown, MouseUp, MouseDblClick, MouseMove, MouseWheel, MouseHWheel,
    ImeStart, ImeEnd,
    FocusLost, CaptureLost, OverlayClosed, TimerTick
};

struct InputEvent {
    InputEventType type;
    uint64_t       timestamp_ms;
    uint32_t       vk_code;          // Virtual key for keyboard events
    uint32_t       utf32_char;       // For CharInput
    MouseButton    button;
    uint8_t        mods;             // ModKeyFlags
    float          x_dip;
    float          y_dip;
    float          wheel_delta;      // Normalized (+1.0 = 1 notch)
    bool           is_auto_repeat;
    bool           window_was_active;
    bool           hit_ui_control;   // True if UI layout hit an interactive widget
    bool           ime_composing;
    bool           text_input_focused;
};

enum class InputOutcome : uint8_t {
    Ignored,
    ConsumedOnly,
    ExecuteCommand,
    BeginWindowDrag,
    BeginCanvasPan,
    UpdateCanvasPan,
    EndCanvasPan,
    BeginRightDragZoom,
    UpdateRightDragZoom,
    BeginCropDrag,
    UpdateGestureWheel,
    CommitGestureWheel,
    ShowContextMenu,
    EnterLoupe,
    ExitLoupe
};

struct InputResult {
    InputOutcome outcome = InputOutcome::Ignored;
    uint32_t     command_id = 0;
    float        delta_x_dip = 0.0f;
    float        delta_y_dip = 0.0f;
    float        zoom_factor = 1.0f;
    int32_t      gesture_sector = -1; // -1 = center cancel deadzone
    bool         warp_active = false;
    bool         suppress_system_beep = false;
    uint32_t     arm_timer_ms = 0;    // 0 = no timer needed
};

class InputArbiter {
public:
    virtual ~InputArbiter() = default;
    virtual InputResult Process(const InputEvent& ev, uint32_t active_when_mask) noexcept = 0;
    virtual void ResetCaptureState() noexcept = 0;
    virtual void NotifyOverlayClosed(uint64_t timestamp_ms) noexcept = 0;
    virtual bool IsWarpModeActive() const noexcept = 0;
};

} // namespace qv::core
```

### 契约 3：`src/core/include/qv_core/pixel_frame.h`
> 统一像素与 YUV 多平面直传容器（零拷贝移动语义、零 `shared_ptr`、直接承载 GainMap 与色彩元数据）。

```cpp
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace qv::core {

enum class PixelFormat : uint8_t {
    Unknown = 0,
    BGRA8,       // DXGI_FORMAT_B8G8R8A8_UNORM
    BGRX8,       // Opaque BGRA8
    RGBA8,       // DXGI_FORMAT_R8G8B8A8_UNORM
    RGBA16U,     // DXGI_FORMAT_R16G16B16A16_UNORM (10/12/16-bit)
    RGBA16F,     // DXGI_FORMAT_R16G16B16A16_FLOAT (scRGB / linear HDR)
    RGBA32F,     // DXGI_FORMAT_R32G32B32A32_FLOAT
    GRAY8,       // R8_UNORM (GainMap / masks)
    NV12,        // Y plane (R8) + interleaved UV plane (R8G8)
    P010,        // Y plane (R16) + interleaved UV plane (R16G16), 10-bit MSB
    YUV420P8,    // Planar Y + U + V (8-bit)
    YUV444P8,    // Planar Y + U + V (8-bit, 4:4:4)
    YUV444P10,   // Planar Y + U + V (10/12-bit in uint16)
};

enum class ColorPrimaries : uint8_t { Unknown = 0, SRGB, DisplayP3, Rec2020, AdobeRGB, ProPhoto, ACES };
enum class TransferFn : uint8_t { Unknown = 0, SRGB, Linear, PQ, HLG, Gamma22, Gamma28, Rec709 };
enum class YuvMatrix : uint8_t { Identity = 0, BT601, BT709, BT2020 };

struct ColorMeta {
    ColorPrimaries primaries = ColorPrimaries::Unknown;
    TransferFn     transfer = TransferFn::Unknown;
    YuvMatrix      yuv_matrix = YuvMatrix::Identity;
    bool           yuv_full_range = true;
    uint8_t        nominal_bits = 8;
    bool           has_alpha = false;
    bool           is_premultiplied = false;
    float          max_cll_nits = 0.0f;
    float          max_fall_nits = 0.0f;
    uint64_t       icc_hash64 = 0;
    const uint8_t* icc_bytes = nullptr;
    uint32_t       icc_size = 0;
};

struct GainMapData {
    uint32_t       width = 0;
    uint32_t       height = 0;
    uint32_t       stride = 0;
    uint8_t        channels = 1; // 1 = GRAY8, 3/4 = RGB/RGBA
    float          gain_map_min[3] = {0.0f, 0.0f, 0.0f};
    float          gain_map_max[3] = {1.0f, 1.0f, 1.0f};
    float          gamma[3] = {1.0f, 1.0f, 1.0f};
    float          offset_sdr[3] = {0.015625f, 0.015625f, 0.015625f};
    float          offset_hdr[3] = {0.015625f, 0.015625f, 0.015625f};
    float          hdr_capacity_min = 0.0f;
    float          hdr_capacity_max = 1.5f;
    bool           base_is_hdr = false;
    uint8_t*       pixels = nullptr;
    size_t         byte_size = 0;
};

struct PlaneDesc {
    uint8_t* ptr = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
};

using BufferFreeFn = void (*)(void* alloc_ctx, void* ptr);

// Ownership invariant: any PixelFrame inserted into CpuFrameCache MUST own independent
// heap/pool memory (via free_fn) and MUST NEVER point into volatile ScratchArena memory.
struct PixelFrame {
    uint32_t       width = 0;          // Decoded surface width
    uint32_t       height = 0;         // Decoded surface height
    uint32_t       source_width = 0;   // Native source image width (0 = same as width)
    uint32_t       source_height = 0;  // Native source image height
    uint8_t        exif_orientation = 1; // 1..8
    PixelFormat    format = PixelFormat::Unknown;
    PlaneDesc      planes[3]{};        // planes[0] for packed RGBA/BGRA; planes[0..2] for YUV
    ColorMeta      color{};
    std::unique_ptr<GainMapData> gain_map;
    uint8_t*       owned_icc_buf = nullptr;
    void*          alloc_ctx = nullptr;
    BufferFreeFn   free_fn = nullptr;  // Releases owned plane buffers, owned_icc_buf, gain_map->pixels
    size_t         total_cpu_bytes = 0;

    PixelFrame() = default;
    ~PixelFrame();
    PixelFrame(PixelFrame&& other) noexcept;
    PixelFrame& operator=(PixelFrame&& other) noexcept;
    PixelFrame(const PixelFrame&) = delete;
    PixelFrame& operator=(const PixelFrame&) = delete;

    bool IsValid() const noexcept { return width > 0 && height > 0 && planes[0].ptr != nullptr; }
    bool IsYuv() const noexcept {
        return format == PixelFormat::NV12 || format == PixelFormat::P010 ||
               format == PixelFormat::YUV420P8 || format == PixelFormat::YUV444P8 ||
               format == PixelFormat::YUV444P10;
    }
};

} // namespace qv::core
```

### 契约 4：`src/core/include/qv_core/mip_pyramid.h`
> 统一巨图（Titan）9 级稀疏瓦片金字塔与单调状态机。

```cpp
#pragma once
#include <cstdint>
#include <span>

namespace qv::core {

inline constexpr uint32_t kTileSizePx = 512;
inline constexpr uint8_t  kMaxLodLevel = 8; // 1:1 (LOD 0) .. 1:256 (LOD 8)

struct TileKey {
    uint32_t x : 14;
    uint32_t y : 14;
    uint32_t level : 4;

    bool operator==(const TileKey& o) const noexcept {
        return x == o.x && y == o.y && level == o.level;
    }
    TileKey Parent() const noexcept {
        return TileKey{ static_cast<uint32_t>(x >> 1), static_cast<uint32_t>(y >> 1),
                        static_cast<uint32_t>(level + 1) };
    }
};

enum class TileState : uint8_t {
    Empty = 0,
    Queued,
    Decoding,
    CpuReady,   // Held in CpuTilePool awaiting GPU upload
    GpuResident // Uploaded to RHI Tile Atlas; CPU pixels freed
};

struct TileAtlasSlot {
    uint16_t atlas_slice = 0;
    uint16_t tile_x = 0; // Slot grid X inside slice
    uint16_t tile_y = 0; // Slot grid Y inside slice
    bool     valid = false;
};

struct TileRequest {
    TileKey  key{};
    int32_t  priority_score = 0; // Spiral center distance; prefetch ring gets -100,000,000
    uint64_t generation_id = 0;
};

struct ViewportRectNorm {
    float left, top, right, bottom; // Normalized [0, 1] in full image space
    float scale_x, scale_y;         // Screen pixels per source pixel
    float vel_x, vel_y;             // Pan velocity for 0.5s lookahead ring
};

class MipPyramid {
public:
    virtual ~MipPyramid() = default;
    virtual void Reset(uint32_t full_w, uint32_t full_h, uint64_t generation_id) = 0;
    virtual uint8_t SelectBestLod(float current_scale, uint8_t base_min_lod) const noexcept = 0;
    virtual uint32_t PlanVisibleRequests(const ViewportRectNorm& vp,
                                         std::span<TileRequest> out_requests) = 0;
    // Monotonic transition: never downgrades GpuResident/CpuReady back to Empty on cancel.
    virtual void MarkTileDecoding(TileKey key, uint64_t gen_id) noexcept = 0;
    virtual void MarkTileCancelSafe(TileKey key, uint64_t gen_id) noexcept = 0;
    virtual void MarkTileCpuReady(TileKey key, uint64_t gen_id, void* cpu_slot) noexcept = 0;
    virtual void MarkTileGpuResident(TileKey key, uint64_t gen_id, TileAtlasSlot slot) noexcept = 0;
    virtual TileAtlasSlot ResolveWithFallback(TileKey key, uint8_t* out_resolved_lod) const noexcept = 0;
};

} // namespace qv::core
```

### 契约 5：`src/core/include/qv_core/memory_governor.h`
> 全局硬封顶内存/显存管家与 4 车道优先级调度器。

```cpp
#pragma once
#include <cstddef>
#include <cstdint>

namespace qv::core {

enum class BudgetDomain : uint8_t {
    CpuFrameCache = 0,
    ScratchArena,
    CpuThumbCache,
    CpuTilePool,
    GpuVramPool,
    Count
};

struct DomainBudget {
    size_t hard_cap_bytes = 0;
    size_t current_bytes = 0;
    size_t peak_bytes = 0;
};

using EvictCallbackFn = size_t (*)(void* owner_ctx, size_t bytes_needed);

class MemoryBudgetGovernor {
public:
    virtual ~MemoryBudgetGovernor() = default;
    virtual void ConfigureForHardware(uint64_t total_ram_bytes, uint64_t dedicated_vram_bytes) noexcept = 0;
    virtual void RegisterEvictor(BudgetDomain domain, EvictCallbackFn fn, void* owner_ctx) noexcept = 0;
    // Requests budget; triggers synchronous eviction down to 85% watermark if exceeded.
    virtual bool TryAcquire(BudgetDomain domain, size_t bytes) noexcept = 0;
    virtual void Release(BudgetDomain domain, size_t bytes) noexcept = 0;
    virtual void TrimAllForStandby() noexcept = 0;
    virtual DomainBudget GetStats(BudgetDomain domain) const noexcept = 0;
};

enum class JobLane : uint8_t {
    InteractiveDecode = 0, // Lane 0: Highest priority
    PrefetchAndMip    = 1, // Lane 1: Serial pump when Lane 0 idle
    ThumbnailAndIo    = 2, // Lane 2: Volume-bucketed + Archive serial + HDD limit
    ComputeAndPlugin  = 3  // Lane 3: SR / OCR / AI / Gamut CS
};

struct JobDesc {
    JobLane  lane;
    uint64_t generation_id;
    int32_t  priority;
    bool     requires_disk_io;
    bool     is_heavy_format;
    bool     is_titan_format;
    void     (*run_fn)(void* ctx, const bool* cancel_flag);
    void     (*cleanup_fn)(void* ctx);
    void*    ctx;
};

class JobScheduler {
public:
    virtual ~JobScheduler() = default;
    virtual uint64_t BumpGeneration(JobLane lane) noexcept = 0;
    virtual bool Submit(const JobDesc& job) = 0;
    virtual void CancelLane(JobLane lane) noexcept = 0;
    virtual void SetStorageIsSsd(char drive_letter_ascii, bool is_ssd) noexcept = 0;
    virtual bool IsLaneIdle(JobLane lane) const noexcept = 0;
};

} // namespace qv::core
```

### 契约 6：`src/codecs/include/qv_codecs/decoder.h`
> 统一内置与插件编解码器抽象，彻底将 `ImageLoader.cpp` 拆散为高内聚单格式解码器。

```cpp
#pragma once
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

namespace qv::codecs {

enum class DecodeError : uint8_t {
    Ok = 0,
    UnsupportedFormat,
    CorruptData,
    OutOfMemory,
    BudgetExceeded,
    Cancelled,
    PasswordRequired,
    MissingSystemCodec, // e.g. HEVC extension missing without media_ffmpeg plugin
    Declined
};

struct ProbeInfo {
    std::string_view format_name;     // "JPEG", "JXL", "PNG", "CR2", etc.
    uint32_t         width = 0;
    uint32_t         height = 0;
    uint32_t         page_count = 1;
    uint8_t          exif_orientation = 1;
    bool             is_animated = false;
    bool             is_vector = false;
    bool             has_embedded_preview = false;
    bool             prefer_yuv_direct = false;
};

struct DecodeRequest {
    uint32_t    target_max_edge = 0;   // 0 = full native resolution
    uint32_t    page_index = 0;
    bool        is_thumbnail = false;
    bool        allow_yuv_output = true;
    bool        force_full_raw = false;
    bool        prefer_hdr_fp16 = false;
    float       hdr_headroom_stops = 0.0f;
    const bool* cancel_flag = nullptr;
};

struct RegionRequest {
    uint32_t    page_index = 0;
    float       norm_rect[4] = {0.0f, 0.0f, 1.0f, 1.0f}; // [left, top, right, bottom]
    uint32_t    dst_width = 0;
    uint32_t    dst_height = 0;
    const bool* cancel_flag = nullptr;
};

class IDecoder {
public:
    virtual ~IDecoder() = default;
    virtual std::string_view Name() const noexcept = 0;
    virtual bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) {
        (void)src; (void)req;
        return std::unexpected(DecodeError::UnsupportedFormat);
    }
};

class IAnimationDecoder {
public:
    virtual ~IAnimationDecoder() = default;
    virtual uint32_t TotalFrames() const noexcept = 0;
    virtual uint32_t FrameDelayMs(uint32_t frame_index) const noexcept = 0; // Guaranteed >= 10ms fallback->100ms
    virtual std::expected<qv::core::PixelFrame, DecodeError> DecodeNextFrame(const bool* cancel_flag) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> SeekToFrame(
        uint32_t frame_index, const bool* cancel_flag) = 0;
};

class CodecRegistry {
public:
    virtual ~CodecRegistry() = default;
    virtual void RegisterDecoder(std::unique_ptr<IDecoder> decoder, int priority) = 0;
    virtual ProbeInfo DetectAndProbe(qv::core::IByteSource& src, std::string_view ext_utf8) = 0;
    virtual std::expected<qv::core::PixelFrame, DecodeError> DecodeAuto(
        qv::core::IByteSource& src, std::string_view ext_utf8, const DecodeRequest& req) = 0;
};

} // namespace qv::codecs
```

### 契约 7：`src/codecs/include/qv_codecs/color_pipeline.h`
> `lcms2` 3D LUT 烘焙器 + Tone Mapping 参数求解器（供 `qv_rhi` 单 Pass Shader 使用）。

```cpp
#pragma once
#include "qv_core/pixel_frame.h"
#include <cstdint>
#include <vector>

namespace qv::codecs {

enum class RenderingIntent : uint8_t { Perceptual = 0, RelativeColorimetric = 1 };
enum class ToneMapAlgo : uint8_t { Spline = 0, Colorimetric = 1, Bt2390 = 2 };
enum class FallbackColorSpace : uint8_t { SRGB = 0, DisplayP3, AdobeRGB, ProPhoto };

struct DisplayColorProfile {
    bool     is_hdr_active = false;
    bool     is_wcg_acm_active = false;
    float    max_luminance_nits = 80.0f;
    float    sdr_white_nits = 80.0f;
    float    red_xy[2] = {0.64f, 0.33f};
    float    green_xy[2] = {0.30f, 0.60f};
    float    blue_xy[2] = {0.15f, 0.06f};
    float    white_xy[2] = {0.3127f, 0.3290f};
    uint64_t monitor_icc_hash64 = 0;
    const uint8_t* monitor_icc_bytes = nullptr;
    uint32_t monitor_icc_size = 0;
};

struct ColorTransformConfig {
    bool               cms_enabled = true;
    RenderingIntent    intent = RenderingIntent::RelativeColorimetric;
    FallbackColorSpace fallback_space = FallbackColorSpace::SRGB;
    bool               soft_proof_enabled = false;
    uint64_t           proof_icc_hash64 = 0;
    const uint8_t*     proof_icc_bytes = nullptr;
    uint32_t           proof_icc_size = 0;
    bool               gamut_warning_enabled = false;
    bool               hdr_simulation = false;
    ToneMapAlgo        tone_map_algo = ToneMapAlgo::Spline;
    float              exposure = 1.0f;
    float              spline_knee = 0.0f;
    float              peak_nits_override = 0.0f;
    float              desat_threshold = 0.18f;
    float              desat_strength = 0.75f;
};

struct Lut3DKey {
    uint64_t src_icc_hash64 = 0;
    uint64_t dst_icc_hash64 = 0;
    uint64_t proof_icc_hash64 = 0;
    uint8_t  src_primaries = 0;
    uint8_t  intent = 0;
    uint8_t  dim = 33; // 33 normal, 65 soft-proof
    bool     soft_proof = false;

    bool operator==(const Lut3DKey& o) const noexcept;
};

struct BakedLut3D {
    Lut3DKey key{};
    bool     is_identity = false; // If true, Uber Shader skips 3D texture fetch
    std::vector<uint16_t> rgba16f_data; // dim^3 * 4 half-floats
};

class ColorPipeline {
public:
    virtual ~ColorPipeline() = default;
    // Bakes or hits 16-slot cache in < 0.6 ms via lcms2.
    virtual const BakedLut3D& AcquireLut3D(
        const qv::core::ColorMeta& src_meta,
        const DisplayColorProfile& display,
        const ColorTransformConfig& cfg) = 0;
    virtual void ComputeToneMapSplineUniforms(
        float content_peak_nits, const DisplayColorProfile& display,
        const ColorTransformConfig& cfg, float out_spline_params[16]) const noexcept = 0;
};

} // namespace qv::codecs
```

### 契约 8：`src/rhi/include/qv_rhi/rhi_device.h`
> 极薄 RHI 接口（`D3D11` + `DComp` + Frame 0 GDI 桥接），**零 `<d2d1.h>` / 零 `<windows.h>`**。

```cpp
#pragma once
#include "qv_core/pixel_frame.h"
#include "qv_core/mip_pyramid.h"
#include <cstdint>

namespace qv::rhi {

// Logical texture bundle handle (0 = invalid).
// A single handle may own multi-plane YUV SRVs (planes 0..2) plus an optional GainMap SRV.
using RhiTextureHandle = uint64_t;
inline constexpr RhiTextureHandle kInvalidTexture = 0;

enum class RhiTextureFormat : uint8_t {
    BGRA8_UNORM, RGBA8_UNORM, RGBA16_UNORM, RGBA16_FLOAT,
    R8_UNORM, RG8_UNORM, R16_UNORM, RG16_UNORM,
    LUT3D_RGBA16_FLOAT
};

enum class SampleFilterMode : uint8_t { Point, Bilinear, Bicubic, Fsr1Easu };
enum class CanvasBgMode : uint8_t { DarkSolid, LightSolid, CustomSolid, Checkerboard, TransparentMica };

struct RhiTextureDesc {
    uint32_t         width = 0;
    uint32_t         height = 0;
    uint32_t         depth = 1;      // >1 for 3D LUT
    uint32_t         mip_levels = 1; // 0 = auto full mip pyramid
    RhiTextureFormat format = RhiTextureFormat::BGRA8_UNORM;
};

struct Frame0BlitDesc {
    void*          native_hwnd = nullptr;
    const uint8_t* bgra_pixels = nullptr;
    uint32_t       img_w = 0;
    uint32_t       img_h = 0;
    uint32_t       stride = 0;
    uint8_t        exif_orientation = 1; // 1..8 applied during Frame 0 blit to prevent takeover jump
    CanvasBgMode   bg_mode = CanvasBgMode::DarkSolid;
    float          dst_rect[4] = {};     // x, y, w, h in client pixels
    uint32_t       bg_rgba8 = 0xFF141414u;
};

enum UberCanvasFlags : uint32_t {
    UBER_FLAG_NONE                 = 0,
    UBER_FLAG_USE_LUT3D            = 1u << 0,
    UBER_FLAG_ENABLE_GAMUT_WARNING = 1u << 1,
    UBER_FLAG_HAS_GAIN_MAP         = 1u << 2,
    UBER_FLAG_USE_TILE_ATLAS       = 1u << 3,
};

// Explicitly 16-byte aligned and free of C++ bool to match HLSL cbuffer packing 1:1.
struct alignas(16) UberCanvasUniforms {
    float    viewport_size[2];
    float    image_size[2];
    float    pan_offset[2];
    float    zoom_scale;
    uint32_t ortho_rot_flip;   // 0..7 D4 dihedral group index (GPU zero-copy rot/flip)
    uint32_t filter_mode;      // SampleFilterMode
    uint32_t input_pix_fmt;    // PixelFormat
    uint32_t yuv_matrix;       // YuvMatrix + full_range flag
    uint32_t transfer_fn;      // TransferFn
    float    exposure_gain;
    float    paper_white_scrgb;
    float    display_peak_scrgb;
    float    split_ratio;      // 0..1 for wipe compare, <0 disabled
    uint32_t bg_mode;          // CanvasBgMode
    uint32_t bg_color_rgba8;
    uint32_t flags;            // UberCanvasFlags bitmask
    float    gain_map_weight;
    float    tone_map_params[16];
};
static_assert(sizeof(UberCanvasUniforms) % 16 == 0, "UberCanvasUniforms must be 16-byte aligned for HLSL cbuffer");

struct TileIndirectionView {
    RhiTextureHandle tile_atlas_tex = kInvalidTexture;
    RhiTextureHandle indirection_lut_tex = kInvalidTexture;
    uint32_t         atlas_tiles_x = 0;
    uint32_t         atlas_tiles_y = 0;
    uint8_t          base_min_lod = 0;
};

class IRhiDevice {
public:
    virtual ~IRhiDevice() = default;
    // Frame 0 synchronous GDI fast path (< 1.5 ms, does not touch D3D11).
    virtual bool PresentFrame0Gdi(const Frame0BlitDesc& desc) noexcept = 0;
    // Async GPU readiness & zero-flicker atomic DComp takeover.
    virtual bool BeginAsyncInit(void* native_hwnd, bool prefer_low_power_gpu) = 0;
    virtual bool IsGpuReady() const noexcept = 0;
    virtual bool CommitAtomicTakeover(void* native_hwnd) noexcept = 0;
    virtual void ResizeWindow(void* native_hwnd, uint32_t width, uint32_t height, bool hdr_scrgb) = 0;
    virtual uint32_t MaxTextureExtent() const noexcept = 0;

    virtual RhiTextureHandle UploadPixelFrame(const qv::core::PixelFrame& frame, bool gen_mips) = 0;
    virtual RhiTextureHandle CreateOrUpdateLut3D(uint32_t dim, const uint16_t* rgba16f) = 0;
    virtual qv::core::TileAtlasSlot UploadTileToAtlas(
        const qv::core::PixelFrame& tile_frame, qv::core::TileKey key) = 0;
    virtual void EvictTileSlot(qv::core::TileAtlasSlot slot) noexcept = 0;
    virtual void ReleaseTexture(RhiTextureHandle handle) noexcept = 0;

    virtual void BeginFrame(void* native_hwnd, uint32_t clear_rgba8) = 0;
    virtual void DrawCanvas(RhiTextureHandle primary_tex, RhiTextureHandle secondary_tex,
                            RhiTextureHandle lut3d_tex,
                            const TileIndirectionView* tile_view, // Optional, nullptr for standard images
                            const UberCanvasUniforms& u) = 0;
    virtual void EndFrameAndPresent(void* native_hwnd, bool vsync) = 0;
};

} // namespace qv::rhi
```

### 契约 9：`src/rhi/include/qv_rhi/sdf_ui.h`
> 纯 GPU SDF 液态玻璃图元批处理器与 DirectWrite 无状态字形/SVG Path 图集。

```cpp
#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace qv::rhi {

struct SdfPrimitive {
    float    rect[4];           // x, y, w, h in physical pixels
    float    corner_radius;
    float    squircle_n;        // 2.0 = rounded rect, 4.0~5.0 = Apple/GeekGlass squircle
    uint32_t fill_rgba8;
    uint32_t border_rgba8;
    float    border_width;
    float    shadow_sigma;      // Hollow external drop shadow (0 = disabled)
    float    shadow_alpha;
    float    glass_strength;    // 0.0 = solid fallback, 1.0 = full refraction + dispersion
    float    refraction_px;
    float    dispersion_px;
    float    specular_alpha;
    float    noise_alpha;
    float    clip_rect[4];      // Scissor rect in physical pixels
};

struct GlyphKey {
    uint64_t font_face_hash;
    uint32_t glyph_id;
    uint16_t font_size_px_x4;
    uint8_t  subpixel_bin;      // 0..3 horizontal phase
    bool     is_cleartype;
    bool     operator==(const GlyphKey& o) const noexcept;
};

struct GlyphQuad {
    float    dst_rect[4];       // Physical pixels
    float    uv_rect[4];        // Normalized [0, 1] inside Atlas
    uint32_t color_rgba8;
    uint8_t  is_lcd_cleartype;  // 1 = subpixel RGB blend, 0 = grayscale/RGBA icon
    uint8_t  _pad[3]{};
};

struct IconPathDesc {
    std::string_view icon_id;
    std::string_view svg_path_d; // Normalized 24x24 viewBox SVG path "M... Z"
};

struct GlyphBitmapOut {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    float    bearing_x = 0.0f;
    float    bearing_y = 0.0f;
    bool     is_cleartype_rgb = false;
    const uint8_t* pixels = nullptr; // Valid until next Rasterize call on same thread
};

// Pure interface owned by qv_rhi and implemented by qv_pal_win32 (dependency-injected)
// so qv_rhi never depends on qv_pal_win32 (strict DAG).
class IGlyphRasterizer {
public:
    virtual ~IGlyphRasterizer() = default;
    // Pure DirectWrite IDWriteGlyphRunAnalysis::CreateAlphaTexture (Zero D2D dependency).
    virtual bool RasterizeTextLayout(
        std::string_view utf8_text, float max_w_dip, float max_h_dip,
        float font_size_dip, std::string_view locale_bcp47, bool bold,
        void (*on_glyph)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                         float x_px, float y_px, const GlyphBitmapOut& bmp),
        void* ctx) = 0;
};

class IGlyphAtlas {
public:
    virtual ~IGlyphAtlas() = default;
    virtual bool RegisterVectorIcon(const IconPathDesc& desc) = 0;
    virtual bool AcquireIconQuad(std::string_view icon_id, float x, float y, float size_px,
                                 uint32_t color_rgba8, GlyphQuad& out_quad) = 0;
    virtual bool AcquireGlyphQuad(const GlyphKey& key, const uint8_t* alpha_pixels,
                                  uint32_t w, uint32_t h, uint32_t stride,
                                  float bearing_x, float bearing_y,
                                  uint32_t color_rgba8, GlyphQuad& out_quad) = 0;
};

class ISdfUiBatcher {
public:
    virtual ~ISdfUiBatcher() = default;
    virtual void SetGlassBlurEnabled(bool enabled, float blur_radius_px) noexcept = 0;
    virtual void PushPrimitive(const SdfPrimitive& prim) = 0;
    virtual void PushGlyphQuad(const GlyphQuad& quad) = 0;
    virtual void PushTextRun(std::string_view utf8_text, float x, float y, float max_w,
                             float font_size_dip, uint32_t color_rgba8,
                             std::string_view locale_bcp47, bool bold = false) = 0;
    virtual void FlushUiPasses(void* native_hwnd) = 0; // Pass1 Blur -> Pass2 SDF -> Pass3 Atlas
};

} // namespace qv::rhi
```

### 契约 10：`src/core/include/qv_core/plugin_host.h`
> QVX v3.0~3.2 100% 二进制兼容 + `manifest.json` 声明式 `contributes` 注册宿主契约。

```cpp
#pragma once
#include "qv_core/command_bus.h"
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace qv::core {

struct ContributedCommand {
    std::string id;             // e.g. "com.vendor.tool.run"
    std::string title;          // Resolved localized UTF-8 label
    std::string icon_id;        // Key referencing contributed_icons
    std::string icon_svg_path;  // 24x24 SVG "d" path
    std::string when_expr;      // Parsed into required_mask / forbidden_mask
    std::string default_hotkey; // e.g. "Ctrl+Shift+K"
};

struct ContributedToolbarBtn {
    std::string command_id;
    std::string mode;           // "standard", "compare", "book", etc.
    int32_t     order = 100;
    bool        required = false;
    bool        has_badge = false;
};

struct ContributedMenuItem {
    std::string command_id;
    std::string parent_group;   // "top_bar", "tools", "file", "transform"
    int32_t     order = 100;
};

struct ContributesManifest {
    std::vector<ContributedCommand>    commands;
    std::vector<ContributedToolbarBtn> toolbar_buttons;
    std::vector<ContributedMenuItem>   menu_items;
};

struct PluginDescriptor {
    std::string         id;
    std::string         version;
    std::string         name_utf8;
    std::string         desc_utf8;
    std::string         entry_abs_path_utf8;
    std::string         plugin_dir_utf8;
    std::string         data_dir_utf8;
    uint32_t            interfaces_mask = 0;
    bool                is_loaded = false; // Guaranteed false at cold start!
    bool                is_builtin_msix = false;
    ContributesManifest contributes{};
};

class IPluginHost {
public:
    virtual ~IPluginHost() = default;
    // Cold-start safe: reads manifest.json only, ZERO LoadLibrary calls.
    virtual void ScanManifestsStatic(CommandBus& cmd_bus, std::string_view lang_bcp47) = 0;
    virtual std::span<const PluginDescriptor> Plugins() const noexcept = 0;
    virtual bool EnsurePluginLoaded(std::string_view plugin_id) = 0;
    virtual void SetLanguage(std::string_view lang_bcp47) = 0;
    virtual bool ExecuteContributedCommand(std::string_view plugin_id,
                                           std::string_view cmd_id,
                                           const CommandContext& ctx) = 0;
    virtual void ShutdownAllSafe() = 0; // Never calls FreeLibrary; skips active leases
};

} // namespace qv::core
```

> **QVX v3 前向兼容性说明**：现有 7 个 `.qvx`（基于 `qvx_core.h` v3.0.0）**无需任何重编即可直接挂载**。若未来新插件希望通过单一通用入口响应复杂自定义命令，可在 `QVX_PluginHeader` 尾部（受 `struct_size` 门控）可选追加 `int32_t (*execute_command)(const char* cmd_id, const char* ctx_json_utf8)`，宿主检查 `header->struct_size >= offsetof(QVX_PluginHeader, execute_command) + sizeof(void*)` 后按需调用，旧插件继续走原有槽位接口（`decoder`/`image_processor`/`analyzer`/`indexer`/`shell_ext`/`peek`）由宿主内置适配器自动绑定到 `CommandBus`。

### 契约 11：`src/pal_win32/include/qv_pal/platform.h`
> 平台边缘隔离契约（Win32 HWND、DWrite 无状态光栅化、IME、文件监控、隔离 `d2d1.dll` 兜底）。

```cpp
#pragma once
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include "qv_rhi/sdf_ui.h"
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

namespace qv::pal {

struct ImeAnchor {
    bool  active = false;
    float caret_x_px = 0.0f;
    float caret_y_px = 0.0f;
    float line_h_px = 16.0f;
};

// Strictly isolated in qv_pal_win32/fallback/ (runtime LoadLibrary("d2d1.dll") / gdiplus.dll).
class IFallbackRasterizer {
public:
    virtual ~IFallbackRasterizer() = default;
    virtual bool RasterizePdfPageFallback(qv::core::IByteSource& src, uint32_t page_index,
                                          uint32_t target_max_edge, qv::core::PixelFrame& out_frame) = 0;
    virtual bool RasterizeMetafileFallback(qv::core::IByteSource& src, uint32_t max_edge,
                                           qv::core::PixelFrame& out_frame) = 0;
};

class IFileWatcher {
public:
    virtual ~IFileWatcher() = default;
    virtual bool WatchDirectory(std::string_view dir_utf8,
                                void (*on_debounced_change)(void* ctx), void* ctx) = 0;
    virtual void SuppressSelfEchoMs(uint32_t window_ms) noexcept = 0;
    virtual void Stop() noexcept = 0;
};

class IPlatform {
public:
    virtual ~IPlatform() = default;
    virtual bool IsPackagedMsix() const noexcept = 0;
    virtual bool IsPortableMode() const noexcept = 0;
    virtual std::string ExeDirUtf8() const = 0;
    virtual std::string ConfigPathUtf8() const = 0;
    virtual std::unique_ptr<qv::core::IByteSource> OpenByteSource(
        std::string_view path_utf8, bool allow_mmap) = 0;
    virtual bool IsCloudPlaceholder(std::string_view path_utf8) const noexcept = 0;
    virtual qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept = 0;
    virtual IFallbackRasterizer& FallbackRasterizer() noexcept = 0;
    virtual void UpdateImeAnchor(void* native_hwnd, const ImeAnchor& anchor) noexcept = 0;
};

} // namespace qv::pal
```

---

## 3. 声明式插件 `manifest.json` `contributes` 规范示例

为确保今后新增任意插件主程序 **0 行 C++ 代码适配**，插件在保留原有 `schema_version: 3` 全部字段的基础上，新增可选 `"contributes"` 区块。冷启动仅需 `yyjson` 解析即可自动注册命令、工具栏按钮（含 `24×24` SVG Path）、菜单项、快捷键与角标：

```json
{
  "schema_version": 3,
  "abi_version": "3.0.0",
  "id": "com.quickview.ocr.ppocr_ncnn",
  "version": "0.4.0",
  "entry": "ocr_ppocr_ncnn.qvx",
  "arch": "x64",
  "interfaces": ["analyzer"],
  "contributes": {
    "commands": [
      {
        "id": "com.quickview.ocr.recognize",
        "title_i18n": {
          "en-US": "Recognize Text (OCR)",
          "zh-CN": "识别文字 (OCR)"
        },
        "icon_svg_path": "M4 7V5a1 1 0 0 1 1-1h2m10 0h2a1 1 0 0 1 1 1v2M4 17v2a1 1 0 0 0 1 1h2m10 0h2a1 1 0 0 0 1-1v-2M7 12h10",
        "when": "has_image && !compare_mode && !crop_mode"
      }
    ],
    "toolbar": [
      {
        "command": "com.quickview.ocr.recognize",
        "mode": "standard",
        "order": 45,
        "required": false,
        "badge_source": "analyzer.region_count"
      }
    ],
    "menus": [
      {
        "command": "com.quickview.ocr.recognize",
        "group": "tools",
        "order": 30
      }
    ],
    "keybindings": [
      {
        "command": "com.quickview.ocr.recognize",
        "key": "Alt+O"
      }
    ]
  }
}
```
