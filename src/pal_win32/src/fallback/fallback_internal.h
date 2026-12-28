#pragma once
#include "qv_pal/platform.h"
#include <memory>

namespace qv::pal::fallback {

bool RasterizePdfPage(qv::core::IByteSource& src, uint32_t page_index,
                      const float* norm_rect, uint32_t target_max_edge_or_w,
                      uint32_t explicit_h, qv::core::PixelFrame& out_frame,
                      uint32_t* out_page_count = nullptr);

bool RasterizeMetafile(qv::core::IByteSource& src, uint32_t max_edge,
                       qv::core::PixelFrame& out_frame);

bool RasterizeWic(qv::core::IByteSource& src, uint32_t target_max_edge,
                  qv::core::PixelFrame& out_frame,
                  const bool* cancel_flag = nullptr);
void ShutdownWicWorker() noexcept;

std::unique_ptr<IFallbackRasterizer> CreateWin32FallbackRasterizer();

} // namespace qv::pal::fallback
