#include "viewer_media_bridge.h"
#include "qv_core/format_registry.h"
#include "qv_codecs/color_math.h"
#include "qv_core/str_util.h"
#include "qv_core/supported_extensions.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::app {

namespace {

std::string_view ExtOfPath(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    return p.substr(dot);
}

bool IsSvgExt(std::string_view ext) noexcept {
    return qv::core::EqualsIgnoreCaseAscii(ext, ".svg") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".svgz");
}

bool IsMetafileExt(std::string_view ext) noexcept {
    return qv::core::EqualsIgnoreCaseAscii(ext, ".wmf") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".emf") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".wmz") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".emz");
}

bool IsPdfExt(std::string_view ext) noexcept {
    return qv::core::EqualsIgnoreCaseAscii(ext, ".pdf") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".ai");
}

bool ReadSvgUtf8FromSource(qv::core::IByteSource& src, std::string& out_utf8) {
    out_utf8.clear();
    const uint64_t sz = src.Size();
    if (sz == 0 || sz > qv::codecs::kMaxGzipDecompressBytes) return false;
    std::vector<uint8_t> raw;
    std::span<const uint8_t> view;
    if (src.IsMapped()) {
        view = src.MappedView();
    } else {
        raw.resize(static_cast<size_t>(sz));
        if (src.ReadAt(0, raw) != raw.size()) return false;
        view = raw;
    }
    if (qv::codecs::IsGzipStream(view)) {
        std::vector<uint8_t> inflated;
        if (!qv::codecs::InflateGzipWithLimit(view, inflated).has_value()) return false;
        out_utf8.assign(reinterpret_cast<const char*>(inflated.data()), inflated.size());
        return true;
    }
    out_utf8.assign(reinterpret_cast<const char*>(view.data()), view.size());
    return true;
}

bool HasPngActlChunk(qv::core::IByteSource& src) noexcept {
    uint8_t head[65536];
    const size_t n = src.ReadAt(0, std::span<uint8_t>(head));
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 33u || std::memcmp(head, kSig, 8u) != 0) return false;
    size_t pos = 8u;
    while (pos + 12u <= n) {
        const uint32_t len = (static_cast<uint32_t>(head[pos]) << 24u) |
                             (static_cast<uint32_t>(head[pos + 1u]) << 16u) |
                             (static_cast<uint32_t>(head[pos + 2u]) << 8u) |
                             static_cast<uint32_t>(head[pos + 3u]);
        const uint8_t* tp = head + pos + 4u;
        if (std::memcmp(tp, "acTL", 4u) == 0) return true;
        if (std::memcmp(tp, "IDAT", 4u) == 0 || std::memcmp(tp, "IEND", 4u) == 0) return false;
        const size_t next = pos + 12u + static_cast<size_t>(len);
        if (next <= pos || next > n) return false;
        pos = next;
    }
    return false;
}

} // namespace

ViewerMediaBridge::~ViewerMediaBridge() {
    Shutdown();
}

void ViewerMediaBridge::StopAnimation() noexcept {
    ++active_gen_;
    anim_decoder_.reset();
    anim_src_.reset();
    anim_frame_idx_ = 0u;
    anim_loops_done_ = 0u;
    is_static_svg_ = false;
    is_static_svg_masked_ = false;
    is_webview_svg_ = false;
    webview_allow_roi_ = false;
    webview_surface_ready_ = false;
    webview_surface_ = {};
    if (webview_host_) {
        webview_host_->Deactivate();
    }
}

void ViewerMediaBridge::Shutdown() noexcept {
    suppress_next_activation_ = false;
    StopAnimation();
    svg_roi_decoder_.reset();
    if (webview_host_) {
        webview_host_->Shutdown();
        webview_host_.reset();
    }
}

std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> ViewerMediaBridge::DecodeWithPalFallback(
    qv::codecs::CodecRegistry& codecs,
    qv::pal::IPlatform& platform,
    qv::core::IByteSource& src,
    std::string_view ext_utf8,
    const qv::codecs::DecodeRequest& req,
    qv::core::IPluginHost* plugin_host,
    const qv::core::ConfigStore* config_store,
    std::string_view file_path_utf8,
    PluginDecodeMeta* out_plugin_meta) {
    if (out_plugin_meta) *out_plugin_meta = PluginDecodeMeta{};
    const auto try_plugin_pass = [&](QVX_DecoderPriority prio, qv::core::PixelFrame& out,
                                     bool& out_budget_exceeded) -> bool {
        out_budget_exceeded = false;
        if (!plugin_host) return false;
        PluginDecodeMeta local_meta{};
        const uint8_t* mem_ptr = src.IsMapped() ? src.MappedView().data() : nullptr;
        const size_t mem_len = src.IsMapped() ? src.MappedView().size() : 0u;
        // Prefer disk path lease for real files (supports 2-slot LRU & region decode);
        // fall back to memory-stream bypass when file_path_utf8 is empty (ArchiveVFS).
        const bool ok = file_path_utf8.empty()
                            ? TryDecodeWithPlugin(plugin_host, config_store, {}, mem_ptr, mem_len, ext_utf8, req, prio, out, local_meta)
                            : TryDecodeWithPlugin(plugin_host, config_store, file_path_utf8, nullptr, 0u, ext_utf8, req, prio, out, local_meta);
        out_budget_exceeded = local_meta.budget_exceeded;
        if (ok && out_plugin_meta) *out_plugin_meta = std::move(local_meta);
        return ok;
    };

    // Pass 1: OVERRIDE plugins (0-LoadLibrary short-circuit when takeover disabled).
    if (plugin_host && plugin_host->HasOverrideDecoder()) {
        qv::core::PixelFrame pout{};
        bool plugin_oom = false;
        if (try_plugin_pass(QVX_DECODER_PRIORITY_OVERRIDE, pout, plugin_oom) && pout.IsValid()) {
            return pout;
        }
        if (plugin_oom) {
            return std::unexpected(qv::codecs::DecodeError::BudgetExceeded);
        }
    }

    auto built_in = codecs.DecodeAuto(src, ext_utf8, req);
    if (built_in.has_value()) {
        auto& f = *built_in;
        const bool is_hdr_like =
            (f.color.transfer == qv::core::TransferFn::PQ ||
             f.color.transfer == qv::core::TransferFn::HLG ||
             f.color.transfer == qv::core::TransferFn::Linear ||
             f.format == qv::core::PixelFormat::RGBA16F ||
             f.format == qv::core::PixelFormat::RGBA32F);
        if (is_hdr_like && !req.is_thumbnail && f.color.scanned_peak_scrgb <= 0.0f) {
            f.color.scanned_peak_scrgb = qv::codecs::EstimateFramePeakScRgb(f, f.color.transfer, 99.9f);
        }
        return built_in;
    }
    const auto err = built_in.error();
    if (err == qv::codecs::DecodeError::Cancelled ||
        err == qv::codecs::DecodeError::BudgetExceeded) {
        return built_in;
    }

    const auto kind = qv::codecs::DetectFormat(src, ext_utf8);
    auto& fb = platform.FallbackRasterizer();
    qv::core::PixelFrame out{};

    if (kind == qv::codecs::FormatKind::Pdf || IsPdfExt(ext_utf8)) {
        uint32_t pdf_pages = 1u;
        if (fb.RasterizePdfPageFallback(src, req.page_index, req.target_max_edge, out, &pdf_pages) && out.IsValid()) {
            if (out_plugin_meta) {
                const uint32_t cnt = std::max(1u, pdf_pages);
                out_plugin_meta->ok = true;
                out_plugin_meta->plugin_id = "builtin.winrt_pdf";
                out_plugin_meta->loader_name = "Windows.Data.Pdf";
                out_plugin_meta->role = QVX_DECODER_ROLE_DOCUMENT;
                out_plugin_meta->caps = QVX_DECODER_CAP_MULTIPAGE | QVX_DECODER_CAP_VECTOR_ROI;
                out_plugin_meta->page_count = cnt;
                out_plugin_meta->page_index = (req.page_index < cnt) ? req.page_index : 0u;
            }
            return out;
        }
    }
    if (kind == qv::codecs::FormatKind::Wmf || kind == qv::codecs::FormatKind::Emf || IsMetafileExt(ext_utf8)) {
        if (fb.RasterizeMetafileFallback(src, req.target_max_edge, out) && out.IsValid()) {
            return out;
        }
    }
    if (fb.RasterizeWicFallback(src, req.target_max_edge, out, req.cancel_flag) && out.IsValid()) {
        const bool is_hdr_like =
            (out.color.transfer == qv::core::TransferFn::PQ ||
             out.color.transfer == qv::core::TransferFn::HLG ||
             out.color.transfer == qv::core::TransferFn::Linear ||
             out.format == qv::core::PixelFormat::RGBA16F ||
             out.format == qv::core::PixelFormat::RGBA32F);
        if (is_hdr_like && !req.is_thumbnail && out.color.scanned_peak_scrgb <= 0.0f) {
            out.color.scanned_peak_scrgb = qv::codecs::EstimateFramePeakScRgb(out, out.color.transfer, 99.9f);
        }
        return out;
    }

    // Pass 3: FALLBACK plugins (also catches disabled-takeover OVERRIDE plugins when built-in/WIC failed).
    if (plugin_host && plugin_host->HasAnyDecoder()) {
        qv::core::PixelFrame pout{};
        bool plugin_oom = false;
        if (try_plugin_pass(QVX_DECODER_PRIORITY_FALLBACK, pout, plugin_oom) && pout.IsValid()) {
            return pout;
        }
        if (plugin_oom) {
            return std::unexpected(qv::codecs::DecodeError::BudgetExceeded);
        }
    }
    return built_in;
}

void ViewerMediaBridge::OnImageActivated(void* native_hwnd,
                                         std::string_view path_utf8,
                                         const qv::core::PixelFrame& frame,
                                         uint32_t viewport_w,
                                         uint32_t viewport_h,
                                         bool dir_has_other_web_files,
                                         qv::pal::IPlatform& platform,
                                         qv::codecs::CodecRegistry& codecs,
                                         qv::rhi::IRhiDevice& rhi,
                                         qv::pal::WebViewSurfaceReadyFn on_wv_ready,
                                         void* cb_ctx) {
    if (suppress_next_activation_) {
        suppress_next_activation_ = false;
        return;
    }
    ++active_gen_;
    active_path_utf8_.assign(path_utf8);
    is_static_svg_ = false;
    is_static_svg_masked_ = false;
    is_webview_svg_ = false;
    webview_allow_roi_ = false;
    webview_surface_ready_ = false;
    webview_surface_ = {};
    anim_decoder_.reset();
    anim_src_.reset();
    anim_frame_idx_ = 0u;
    anim_loops_done_ = 0u;

    const std::string_view ext = ExtOfPath(path_utf8);
    if (IsSvgExt(ext)) {
        auto src = platform.OpenByteSource(path_utf8, true);
        std::string svg_text;
        if (src && ReadSvgUtf8FromSource(*src, svg_text)) {
            const auto prof = qv::codecs::ClassifySvgFeatures(svg_text);
            svg_intrinsic_w_ = frame.source_width ? frame.source_width : frame.width;
            svg_intrinsic_h_ = frame.source_height ? frame.source_height : frame.height;
            if (prof.needs_webview && native_hwnd && on_wv_ready) {
                void* dcomp_visual = rhi.GetOrCreateWebViewVisual(native_hwnd);
                if (dcomp_visual) {
                    if (!webview_host_) {
                        webview_host_ = qv::pal::CreateWin32WebViewSvgHost();
                    }
                    qv::pal::WebViewSvgDocument doc{};
                    doc.utf8_svg = std::move(svg_text);
                    doc.intrinsic_w = static_cast<float>(std::max(1u, svg_intrinsic_w_));
                    doc.intrinsic_h = static_cast<float>(std::max(1u, svg_intrinsic_h_));
                    doc.heavy_filter_count = prof.heavy_filter_count;
                    doc.has_animation = prof.has_anim_or_script;
                    webview_allow_roi_ = qv::pal::ComputeWebViewSurfaceCap(prof.heavy_filter_count).allow_viewbox_roi;
                    is_webview_svg_ = webview_host_->PresentSvg(
                        native_hwnd, dcomp_visual, doc, active_gen_,
                        viewport_w, viewport_h, rhi.MaxTextureExtent(),
                        on_wv_ready, nullptr, cb_ctx);
                    if (is_webview_svg_) return;
                }
            }
            is_static_svg_ = true;
            is_static_svg_masked_ = prof.has_mask_or_pattern;
            if (!svg_roi_decoder_) {
                svg_roi_decoder_ = qv::codecs::CreateSvgDecoder();
            }
        }
    }

    if (!is_webview_svg_) {
        if (native_hwnd) {
            rhi.SetWebViewVisualTransform(native_hwnd, false, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0u);
        }
        if (webview_host_ && webview_host_->IsRuntimeAlive()) {
            webview_host_->NotifyInactive(dir_has_other_web_files, qv::pal::SteadyClockMs());
        } else if (webview_host_) {
            webview_host_->Deactivate();
        }
    }

    // Arm animation decoder for animated GIF / APNG / ANI / WebP / AVIF / JXL.
    const bool is_png_ext = qv::core::EqualsIgnoreCaseAscii(ext, ".png") ||
                            qv::core::EqualsIgnoreCaseAscii(ext, ".apng");
    if (qv::core::EqualsIgnoreCaseAscii(ext, ".gif") ||
        is_png_ext ||
        qv::core::EqualsIgnoreCaseAscii(ext, ".ani") ||
        qv::core::EqualsIgnoreCaseAscii(ext, ".webp") ||
        qv::core::EqualsIgnoreCaseAscii(ext, ".avif") ||
        qv::core::EqualsIgnoreCaseAscii(ext, ".avifs") ||
        qv::core::EqualsIgnoreCaseAscii(ext, ".jxl")) {
        auto asrc = platform.OpenByteSource(path_utf8, true);
        if (asrc && (!is_png_ext || HasPngActlChunk(*asrc))) {
            auto anim = codecs.CreateAnimationDecoder(*asrc, ext);
            if (anim.has_value() && (*anim)->TotalFrames() > 1u) {
                anim_src_ = std::move(asrc);
                anim_decoder_ = std::move(*anim);
                anim_frame_idx_ = 0u;
                anim_loops_done_ = 0u;
            }
        }
    }
}

bool ViewerMediaBridge::AcceptWebViewSurfaceReady(uint64_t generation_id,
                                                  const qv::pal::WebViewSvgSurfaceInfo& info) noexcept {
    if (!is_webview_svg_ || generation_id != active_gen_ || info.bounds_w == 0 || info.bounds_h == 0) {
        return false;
    }
    webview_surface_ = info;
    webview_surface_ready_ = true;
    return true;
}

void ViewerMediaBridge::SyncWebViewVisual(void* native_hwnd,
                                          const qv::core::ViewState& view,
                                          uint32_t client_w,
                                          uint32_t client_h,
                                          uint32_t backdrop_rgba8,
                                          qv::rhi::IRhiDevice& rhi) const noexcept {
    if (!native_hwnd) return;
    if (!is_webview_svg_ || !webview_surface_ready_) {
        rhi.SetWebViewVisualTransform(native_hwnd, false, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0u);
        return;
    }
    const auto t = qv::pal::ComputeWebViewVisualTransform(
        static_cast<float>(std::max(1u, svg_intrinsic_w_)),
        static_cast<float>(std::max(1u, svg_intrinsic_h_)),
        view.scale, view.pan_x, view.pan_y, client_w, client_h, webview_surface_);
    rhi.SetWebViewVisualTransform(
        native_hwnd, true, t.offset_x, t.offset_y, t.scale_x, t.scale_y, t.clip_w, t.clip_h, backdrop_rgba8);
}

void ViewerMediaBridge::OnViewportResized(uint32_t client_w, uint32_t client_h,
                                          uint32_t max_texture_dim) noexcept {
    if (is_webview_svg_ && webview_allow_roi_ && webview_host_) {
        webview_host_->OnViewportResized(client_w, client_h, max_texture_dim);
    }
}

bool ViewerMediaBridge::SvgSourceNeedsWebView(qv::core::IByteSource& src, std::string_view ext_utf8) {
    if (!IsSvgExt(ext_utf8)) return false;
    std::string svg_text;
    if (!ReadSvgUtf8FromSource(src, svg_text)) return false;
    return qv::codecs::ClassifySvgFeatures(svg_text).needs_webview;
}

bool ViewerMediaBridge::RefreshSvgRoiIfNeeded(const qv::core::ViewState& view,
                                              uint32_t client_w,
                                              uint32_t client_h,
                                              uint32_t max_texture_dim,
                                              qv::pal::IPlatform& platform,
                                              SvgRoiResult& out_roi) {
    out_roi = {};
    const auto vt = qv::core::ComputeVisualTransform(view.transform);
    const bool want_wv_roi = is_webview_svg_ && webview_allow_roi_ && webview_host_ != nullptr;
    const bool want_static_roi = is_static_svg_ && svg_roi_decoder_ != nullptr;
    if ((!want_wv_roi && !want_static_roi) || active_path_utf8_.empty() ||
        vt.total_rot_steps != 0u || vt.phys_flip_h || client_w == 0 || client_h == 0) {
        return false;
    }
    if (view.scale <= 1.15f) {
        if (want_wv_roi && webview_surface_.is_roi) {
            (void)webview_host_->ResetViewportRoi();
        }
        return false;
    }

    const float iw = static_cast<float>(std::max(1u, svg_intrinsic_w_));
    const float ih = static_cast<float>(std::max(1u, svg_intrinsic_h_));
    const float sw = iw * view.scale;
    const float sh = ih * view.scale;
    const float img_l = (static_cast<float>(client_w) - sw) * 0.5f + view.pan_x;
    const float img_t = (static_cast<float>(client_h) - sh) * 0.5f + view.pan_y;

    const float vis_l = std::max(0.0f, img_l);
    const float vis_t = std::max(0.0f, img_t);
    const float vis_r = std::min(static_cast<float>(client_w), img_l + sw);
    const float vis_b = std::min(static_cast<float>(client_h), img_t + sh);
    if (vis_r - vis_l < 16.0f || vis_b - vis_t < 16.0f) {
        return false;
    }

    qv::codecs::RegionRequest rreq{};
    rreq.norm_rect[0] = std::clamp((vis_l - img_l) / sw, 0.0f, 0.999999f);
    rreq.norm_rect[1] = std::clamp((vis_t - img_t) / sh, 0.0f, 0.999999f);
    rreq.norm_rect[2] = std::clamp((vis_r - img_l) / sw, rreq.norm_rect[0] + 1e-7f, 1.0f);
    rreq.norm_rect[3] = std::clamp((vis_b - img_t) / sh, rreq.norm_rect[1] + 1e-7f, 1.0f);

    const uint32_t vis_w = static_cast<uint32_t>(std::max(16L, std::lround(vis_r - vis_l)));
    const uint32_t vis_h = static_cast<uint32_t>(std::max(16L, std::lround(vis_b - vis_t)));
    const float roi_pan_x = (vis_l + vis_r) * 0.5f - static_cast<float>(client_w) * 0.5f;
    const float roi_pan_y = (vis_t + vis_b) * 0.5f - static_cast<float>(client_h) * 0.5f;

    if (want_wv_roi) {
        (void)webview_host_->UpdateViewportRoiNorm(rreq.norm_rect, vis_w, vis_h, max_texture_dim);
        return false; // Delivered asynchronously via WebViewSurfaceReadyFn with info.is_roi == true
    }

    // Preserve exact 1:1 isotropic scale (dst_w / roi_w == dst_h / roi_h == view.scale, zero stretch!).
    uint32_t dst_w = vis_w;
    uint32_t dst_h = vis_h;
    const uint32_t max_e = std::min(max_texture_dim ? max_texture_dim : 3840u, 3840u);
    if (dst_w > max_e || dst_h > max_e) {
        const float s = std::min(static_cast<float>(max_e) / static_cast<float>(dst_w),
                                 static_cast<float>(max_e) / static_cast<float>(dst_h));
        dst_w = std::max(16u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_w) * s)));
        dst_h = std::max(16u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_h) * s)));
    }
    rreq.dst_width = dst_w;
    rreq.dst_height = dst_h;

    auto src = platform.OpenByteSource(active_path_utf8_, true);
    if (!src) return false;
    auto res = svg_roi_decoder_->DecodeRegion(*src, rreq);
    if (!res.has_value() || !res->IsValid()) return false;

    out_roi.frame = std::move(*res);
    out_roi.dst_w = vis_w;
    out_roi.dst_h = vis_h;
    out_roi.pan_x = roi_pan_x;
    out_roi.pan_y = roi_pan_y;
    return true;
}

uint32_t ViewerMediaBridge::StepAnimation(qv::core::PixelFrame& out_frame) {
    if (!anim_decoder_) return 0u;
    const uint32_t total = anim_decoder_->TotalFrames();
    if (total <= 1u) return 0u;

    uint32_t cur_idx = anim_frame_idx_;
    auto next = anim_decoder_->DecodeNextFrame(nullptr);
    if (!next.has_value() || !next->IsValid()) {
        const uint32_t loops = anim_decoder_->LoopCount();
        if (loops != 0u && anim_loops_done_ + 1u >= loops) {
            return 0u;
        }
        ++anim_loops_done_;
        cur_idx = 0u;
        next = anim_decoder_->SeekToFrame(0u, nullptr);
        if (!next.has_value() || !next->IsValid()) {
            return 0u;
        }
    }
    out_frame = std::move(*next);
    const uint32_t delay = std::max(10u, anim_decoder_->FrameDelayMs(cur_idx));
    anim_frame_idx_ = cur_idx + 1u;
    return delay;
}

uint32_t ViewerMediaBridge::AnimFrameDelayMs() const noexcept {
    return anim_decoder_ ? anim_decoder_->FrameDelayMs(anim_frame_idx_) : 0u;
}

uint8_t ViewerMediaBridge::AnimFrameDisposal() const noexcept {
    return anim_decoder_ ? anim_decoder_->FrameDisposalMode(anim_frame_idx_) : 0u;
}

void ViewerMediaBridge::TickRetention(uint64_t now_ms) noexcept {
    if (webview_host_) {
        webview_host_->TickRetention(now_ms);
    }
}

qv::pal::ExplorerCursorState ViewerMediaBridge::QueryExplorerCursorDeferred(std::string_view dir_utf8) {
    return qv::pal::QueryExplorerCursorForDir(dir_utf8, 2048u);
}

bool ViewerMediaBridge::TryOpenArchiveFirstImage(std::string_view archive_path_utf8,
                                                 qv::pal::IPlatform& platform,
                                                 std::vector<uint8_t>& out_bytes,
                                                 std::string& out_entry_ext,
                                                 const qv::core::FormatRegistry* fmt_reg) {
    out_bytes.clear();
    out_entry_ext.clear();
    auto src = platform.OpenByteSource(archive_path_utf8, true);
    if (!src) return false;
    auto vfs = qv::codecs::OpenArchive(*src);
    if (!vfs.has_value() || !(*vfs)) return false;
    const size_t count = (*vfs)->EntryCount();
    for (size_t i = 0; i < count; ++i) {
        const auto* entry = (*vfs)->EntryAt(i);
        if (!entry || entry->uncomp_size == 0 || entry->uncomp_size > 64u * 1024u * 1024u) continue;
        const std::string_view eext = ExtOfPath(entry->name_utf8);
        const bool ok_ext = fmt_reg ? (fmt_reg->IsPlaylistImage(eext) || fmt_reg->IsDocument(eext))
                                    : qv::core::IsSupportedExtension(eext);
        if (!ok_ext) continue;
        out_bytes.resize(entry->uncomp_size);
        auto ex = (*vfs)->ExtractEntry(i, out_bytes);
        if (ex.has_value() && *ex > 0) {
            out_bytes.resize(*ex);
            out_entry_ext.assign(eext);
            return true;
        }
        out_bytes.clear();
    }
    return false;
}

} // namespace qv::app
