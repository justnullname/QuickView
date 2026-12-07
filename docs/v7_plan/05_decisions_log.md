# QuickView v7.0 工程决策与不变量日志（M0 ~ M1-A）

> 本文档记录 M0 与 M1-A 阶段已落地并经测试验证的工程不变量。后续各里程碑与新会话必须严格遵守，禁止破坏以下约定。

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
- **`codec_wuffs.cpp` 行数边界**：当前 `src/codecs/src/codec_wuffs.cpp` 已达 594 行（逼近 600 行软红线）。后续 M2 扩展动图或新格式解码时必须新建独立 `.cpp` 文件，严禁在 `codec_wuffs.cpp` 上继续堆叠导致突破软/硬红线。

## 6. 构建与工具链约定
- **本机 `Debug-ASan` 配置**：在本机配置 `Debug-ASan` 预设时，固定附带 `-DVCPKG_TARGET_TRIPLET=x64-windows-static-clang`。
