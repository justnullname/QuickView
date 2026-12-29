#include "viewer_plugin_decoder.h"
#include "viewer_session.h"
#include "qv_codecs/color_math.h"
#include "qv_core/format_registry.h"
#include "qv_core/str_util.h"
#include "qv_core/supported_extensions.h"
#include "qv_pal/platform.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <mutex>

namespace qv::app {

namespace {

std::string_view ExtOfPathLocal(std::string_view p) noexcept {
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    return p.substr(dot);
}

qv::core::PixelFormat MapQvxPixFmt(QVX_PixelFormat fmt) noexcept {
    switch (fmt) {
        case QVX_PIXFMT_BGRA8888: return qv::core::PixelFormat::BGRA8;
        case QVX_PIXFMT_BGRX8888: return qv::core::PixelFormat::BGRX8;
        case QVX_PIXFMT_RGBA8888: return qv::core::PixelFormat::RGBA8;
        case QVX_PIXFMT_RGBA16U:  return qv::core::PixelFormat::RGBA16U;
        case QVX_PIXFMT_RGBA16F:  return qv::core::PixelFormat::RGBA16F;
        case QVX_PIXFMT_RGBA32F:  return qv::core::PixelFormat::RGBA32F;
        case QVX_PIXFMT_NV12:     return qv::core::PixelFormat::NV12;
        case QVX_PIXFMT_P010:     return qv::core::PixelFormat::P010;
        default:                  return qv::core::PixelFormat::Unknown;
    }
}

qv::core::ColorPrimaries MapQvxPrimaries(QVX_ColorPrimaries p) noexcept {
    switch (p) {
        case QVX_PRIMARIES_SRGB:       return qv::core::ColorPrimaries::SRGB;
        case QVX_PRIMARIES_DISPLAY_P3: return qv::core::ColorPrimaries::DisplayP3;
        case QVX_PRIMARIES_REC2020:    return qv::core::ColorPrimaries::Rec2020;
        case QVX_PRIMARIES_ADOBE_RGB:  return qv::core::ColorPrimaries::AdobeRGB;
        default:                       return qv::core::ColorPrimaries::Unknown;
    }
}

qv::core::TransferFn MapQvxTransfer(QVX_TransferFn t) noexcept {
    switch (t) {
        case QVX_TRANSFER_SRGB:   return qv::core::TransferFn::SRGB;
        case QVX_TRANSFER_LINEAR: return qv::core::TransferFn::Linear;
        case QVX_TRANSFER_PQ:     return qv::core::TransferFn::PQ;
        case QVX_TRANSFER_HLG:    return qv::core::TransferFn::HLG;
        default:                  return qv::core::TransferFn::Unknown;
    }
}

qv::core::YuvMatrix MapQvxYuvMatrix(uint8_t m) noexcept {
    switch (m) {
        case 1u: return qv::core::YuvMatrix::BT601;
        case 2u: return qv::core::YuvMatrix::BT709;
        case 3u: return qv::core::YuvMatrix::BT2020;
        default: return qv::core::YuvMatrix::Identity;
    }
}

bool CheckCancelFlag(void* ctx) noexcept {
    const auto* flag = static_cast<const bool*>(ctx);
    return flag && *flag;
}

void FreeViaHost(void*, uint8_t* ptr) noexcept {
    qv::core::PluginHostFreeBuffer(nullptr, ptr);
}

std::mutex g_hydrate_mtx;

} // namespace

void EnsurePluginHostHydratedForExtension(AppServices& services, std::string_view ext_utf8) noexcept {
    if (!qv::core::FormatRegistry::NeedsPreFrame0Plugin(ext_utf8, services.config_store.Config())) return;
    if (!services.platform || !services.file_system) return;
    std::lock_guard<std::mutex> lk(g_hydrate_mtx);
    if (services.plugin_host) return;
    if (!services.plugin_loader) {
        services.plugin_loader = qv::pal::CreateWin32PluginLoader();
    }
    if (!services.plugin_loader) return;
    auto host = qv::core::CreatePluginHost(
        services.plugin_loader.get(), services.file_system.get(), &services.config_store);
    std::vector<qv::core::PluginRootDir> roots;
    std::string data_root;
    services.plugin_loader->ResolvePluginRoots(
        services.platform->ExeDirUtf8(),
        services.platform->IsPackagedMsix(),
        services.platform->IsPortableMode(),
        roots, data_root);
    const auto& cfg_lang = services.config_store.Config().language_bcp47;
    const std::string_view lang = (cfg_lang.empty() || cfg_lang == "auto")
                                      ? qv::pal::DetectSystemLocaleBcp47()
                                      : std::string_view(cfg_lang);
    (void)host->ScanManifestsStatic(roots, data_root, lang);
    // Worker thread MUST NOT mutate ConfigStore; UI thread persists overrides in ViewerPluginBridge::BindToSession.
    services.format_registry.SyncFromPluginHost(*host, services.config_store);
    services.plugin_host = std::move(host);
}

bool QueryFileStampForLease(std::string_view path_utf8,
                            uint64_t& out_size,
                            uint64_t& out_mtime_100ns) noexcept {
    out_size = 0u;
    out_mtime_100ns = 0u;
    if (path_utf8.empty()) return false;
    const std::u16string wpath = qv::pal::Utf8ToUtf16(path_utf8);
    if (wpath.empty()) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(reinterpret_cast<const wchar_t*>(wpath.c_str()),
                                GetFileExInfoStandard, &fad)) {
        return false;
    }
    ULARGE_INTEGER sz{};
    sz.LowPart = fad.nFileSizeLow;
    sz.HighPart = fad.nFileSizeHigh;
    ULARGE_INTEGER mt{};
    mt.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    mt.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    out_size = sz.QuadPart;
    out_mtime_100ns = mt.QuadPart;
    return true;
}

bool AdoptQvxDecoderFrame(QVX_DecoderFrame& qf,
                          qv::core::PixelFrame& out,
                          bool is_thumbnail) noexcept {
    out.Release();
    if (!qv::core::ValidateQvxDecoderFrame(qf, &FreeViaHost, nullptr)) {
        return false;
    }
    const qv::core::PixelFormat pf = MapQvxPixFmt(qf.format);
    if (pf == qv::core::PixelFormat::Unknown) {
        FreeViaHost(nullptr, qf.pixels);
        FreeViaHost(nullptr, qf.icc_data);
        if (qf.struct_size >= QVX_DECODER_FRAME_V3_1_SIZE) FreeViaHost(nullptr, qf.gainmap_pixels);
        if (qf.struct_size >= QVX_DECODER_FRAME_V3_3_SIZE) FreeViaHost(nullptr, qf.uv_pixels);
        return false;
    }

    out.width = qf.width;
    out.height = qf.height;
    out.format = pf;
    out.exif_orientation = 1u;
    out.is_partial_preview = is_thumbnail;
    out.planes[0].ptr = qf.pixels;
    out.planes[0].width = qf.width;
    out.planes[0].height = qf.height;
    out.planes[0].stride = qf.stride;
    size_t total_bytes = static_cast<size_t>(qf.stride) * static_cast<size_t>(qf.height);

    if (qf.struct_size >= QVX_DECODER_FRAME_V3_1_SIZE && qf.source_width > 0u && qf.source_height > 0u) {
        out.source_width = qf.source_width;
        out.source_height = qf.source_height;
    } else {
        out.source_width = qf.width;
        out.source_height = qf.height;
    }

    if (pf == qv::core::PixelFormat::NV12 || pf == qv::core::PixelFormat::P010) {
        const uint32_t uv_w = (qf.width + 1u) / 2u;
        const uint32_t uv_h = (qf.height + 1u) / 2u;
        out.planes[1].ptr = qf.uv_pixels;
        out.planes[1].width = uv_w;
        out.planes[1].height = uv_h;
        out.planes[1].stride = qf.uv_stride;
        out.color.yuv_matrix = MapQvxYuvMatrix(qf.yuv_matrix);
        out.color.yuv_full_range = (qf.yuv_full_range != 0u);
        total_bytes += static_cast<size_t>(qf.uv_stride) * static_cast<size_t>(uv_h);
    }

    out.color.primaries = MapQvxPrimaries(qf.color_primaries);
    out.color.transfer = MapQvxTransfer(qf.transfer_fn);
    out.color.nominal_bits = static_cast<uint8_t>(std::clamp<uint32_t>(qf.nominal_bit_depth ? qf.nominal_bit_depth : 8u, 8u, 32u));
    out.color.has_alpha = qf.has_alpha;
    out.color.is_premultiplied = qf.is_premultiplied;

    if (qf.icc_data && qf.icc_size > 0u) {
        out.owned_icc_buf = qf.icc_data;
        out.color.icc_bytes = qf.icc_data;
        out.color.icc_size = qf.icc_size;
        total_bytes += qf.icc_size;
    }

    if (qf.struct_size >= QVX_DECODER_FRAME_V3_1_SIZE && qf.gainmap_pixels &&
        qf.gainmap_width > 0u && qf.gainmap_height > 0u) {
        auto gm = std::make_unique<qv::core::GainMapData>();
        gm->width = qf.gainmap_width;
        gm->height = qf.gainmap_height;
        gm->stride = qf.gainmap_stride;
        gm->channels = 1u;
        gm->hdr_capacity_max = (qf.gainmap_headroom > 0.0f) ? qf.gainmap_headroom : 1.5f;
        gm->pixels = qf.gainmap_pixels;
        gm->byte_size = static_cast<size_t>(qf.gainmap_stride) * static_cast<size_t>(qf.gainmap_height);
        total_bytes += gm->byte_size;
        out.gain_map = std::move(gm);
    }

    out.alloc_ctx = nullptr;
    out.free_fn = &qv::core::PluginHostFreeBuffer;
    out.total_cpu_bytes = total_bytes;

    // Clear transferred pointers so caller never double-frees.
    qf.pixels = nullptr;
    qf.icc_data = nullptr;
    if (qf.struct_size >= QVX_DECODER_FRAME_V3_1_SIZE) qf.gainmap_pixels = nullptr;
    if (qf.struct_size >= QVX_DECODER_FRAME_V3_3_SIZE) qf.uv_pixels = nullptr;

    const bool is_hdr_like =
        (out.color.transfer == qv::core::TransferFn::PQ ||
         out.color.transfer == qv::core::TransferFn::HLG ||
         out.color.transfer == qv::core::TransferFn::Linear ||
         out.format == qv::core::PixelFormat::RGBA16F ||
         out.format == qv::core::PixelFormat::RGBA32F ||
         out.gain_map != nullptr);
    if (is_hdr_like && !is_thumbnail && out.color.scanned_peak_scrgb <= 0.0f) {
        out.color.scanned_peak_scrgb = qv::codecs::EstimateFramePeakScRgb(out, out.color.transfer, 99.9f);
    }
    return true;
}

bool TryDecodeWithPlugin(qv::core::IPluginHost* host,
                         const qv::core::ConfigStore* cfg_store,
                         std::string_view file_path_utf8,
                         const uint8_t* mem_buf,
                         size_t mem_len,
                         std::string_view ext_utf8,
                         const qv::codecs::DecodeRequest& req,
                         QVX_DecoderPriority prio,
                         qv::core::PixelFrame& out_frame,
                         PluginDecodeMeta& out_meta) noexcept {
    out_meta = PluginDecodeMeta{};
    if (!host) return false;
    const std::string_view eff_ext = !ext_utf8.empty() ? ext_utf8 : ExtOfPathLocal(file_path_utf8);
    if (eff_ext.empty()) return false;

    const qv::core::PluginDescriptor* desc = host->FindDecoderForExtension(eff_ext, prio, cfg_store);
    if (!desc) return false;

    QVX_DecoderDecodeParams params{};
    params.struct_size = sizeof(QVX_DecoderDecodeParams);
    params.target_max_edge = req.target_max_edge;
    params.is_thumbnail = req.is_thumbnail;
    params.prefer_hdr_fp16 = true;
    params.prefer_yuv_output = req.allow_yuv_output && !req.is_thumbnail;

    QVX_CancelToken cancel{};
    cancel.check_cancel = &CheckCancelFlag;
    cancel.user_data = const_cast<bool*>(req.cancel_flag);

    QVX_DecoderFrame qf{};
    qf.struct_size = QVX_DECODER_FRAME_V3_3_SIZE;
    uint32_t page_count = 1u;
    int32_t rc = QVX_E_FAIL;

    if (mem_buf != nullptr && mem_len > 0u) {
        const std::string vname = !file_path_utf8.empty() ? std::string(file_path_utf8) : (std::string("stream") + std::string(eff_ext));
        if (!host->DecodePluginMemoryStream(desc->id, vname, mem_buf, mem_len, req.page_index, params, &cancel, qf, &page_count)) {
            return false;
        }
        rc = QVX_OK;
    } else {
        if (file_path_utf8.empty()) return false;
        uint64_t fsz = 0u, mtime = 0u;
        (void)QueryFileStampForLease(file_path_utf8, fsz, mtime);
        auto lease = host->AcquireDecoderLease(desc->id, file_path_utf8, fsz, mtime);
        if (!lease || !lease->vtable || !lease->vtable->decode_page) return false;
        std::lock_guard<std::mutex> lk(lease->doc_mtx);
        if (lease->vtable->get_page_info) {
            QVX_DecoderPageInfo pi{};
            pi.struct_size = sizeof(pi);
            if (lease->vtable->get_page_info(lease->doc, req.page_index, &pi) == QVX_OK && pi.page_count > 0u) {
                page_count = pi.page_count;
            }
        }
        rc = lease->vtable->decode_page(lease->doc, req.page_index, &params, &cancel, &qf);
    }

    if (rc == QVX_E_DECLINED) {
        out_meta.declined = true;
        return false;
    }
    if (rc == QVX_E_OUTOFMEMORY) {
        out_meta.budget_exceeded = true;
        return false;
    }
    if (rc != QVX_OK) {
        return false;
    }
    if (qf.page_count > 0u) page_count = qf.page_count;
    out_meta.plugin_id = desc->id;
    out_meta.loader_name.assign(qf.loader_name[0] ? qf.loader_name : desc->display_name_utf8.c_str());
    out_meta.format_details.assign(qf.format_details);
    out_meta.page_count = page_count;
    out_meta.page_index = qf.page_index;
    out_meta.role = desc->decoder.role;
    out_meta.caps = desc->decoder.caps;

    if (!AdoptQvxDecoderFrame(qf, out_frame, req.is_thumbnail)) {
        return false;
    }
    out_meta.ok = true;
    return true;
}

bool TryDecodePluginRegion(qv::core::IPluginHost* host,
                           std::string_view plugin_id,
                           std::string_view file_path_utf8,
                           uint32_t page_index,
                           const float norm_rect[4],
                           uint32_t dst_width,
                           uint32_t dst_height,
                           const bool* cancel_flag,
                           qv::core::PixelFrame& out_frame) noexcept {
    out_frame.Release();
    if (!host || plugin_id.empty() || file_path_utf8.empty() || !norm_rect || !dst_width || !dst_height) {
        return false;
    }
    uint64_t fsz = 0u, mtime = 0u;
    (void)QueryFileStampForLease(file_path_utf8, fsz, mtime);
    auto lease = host->AcquireDecoderLease(plugin_id, file_path_utf8, fsz, mtime);
    if (!lease || !lease->vtable || !lease->vtable->decode_region) return false;

    QVX_CancelToken cancel{};
    cancel.check_cancel = &CheckCancelFlag;
    cancel.user_data = const_cast<bool*>(cancel_flag);

    QVX_DecoderFrame qf{};
    qf.struct_size = QVX_DECODER_FRAME_V3_3_SIZE;
    int32_t rc = QVX_E_FAIL;
    {
        std::lock_guard<std::mutex> lk(lease->doc_mtx);
        rc = lease->vtable->decode_region(lease->doc, page_index, norm_rect, dst_width, dst_height, &cancel, &qf);
    }
    if (rc != QVX_OK) return false;
    return AdoptQvxDecoderFrame(qf, out_frame, false);
}

bool TryDecodePluginRegionFromMemory(qv::core::IPluginHost* host,
                                     std::string_view plugin_id,
                                     std::string_view virtual_name_utf8,
                                     const uint8_t* mem_buf,
                                     size_t mem_len,
                                     uint32_t page_index,
                                     const float norm_rect[4],
                                     uint32_t dst_width,
                                     uint32_t dst_height,
                                     const bool* cancel_flag,
                                     qv::core::PixelFrame& out_frame) noexcept {
    out_frame.Release();
    if (!host || plugin_id.empty() || !mem_buf || mem_len == 0u || !norm_rect || !dst_width || !dst_height) {
        return false;
    }
    if (!host->EnsurePluginLoaded(plugin_id)) return false;
    const QVX_PluginHeader* hdr = host->GetLoadedHeader(plugin_id);
    if (!hdr || !hdr->get_interface) return false;
    const auto* vt = static_cast<const QVX_Decoder_VTable*>(
        hdr->get_interface(QVX_IFACE_DECODER, QVX_DECODER_INTERFACE_VERSION));
    if (!vt || !vt->open_document || !vt->decode_region) return false;
    QVX_DecoderDoc doc = nullptr;
    const std::string vname(virtual_name_utf8.empty() ? std::string_view("doc.pdf") : virtual_name_utf8);
    if (vt->open_document(vname.c_str(), mem_buf, mem_len, &doc) != QVX_OK || !doc) return false;

    QVX_CancelToken cancel{};
    cancel.check_cancel = &CheckCancelFlag;
    cancel.user_data = const_cast<bool*>(cancel_flag);
    QVX_DecoderFrame qf{};
    qf.struct_size = QVX_DECODER_FRAME_V3_3_SIZE;
    const int32_t rc = vt->decode_region(doc, page_index, norm_rect, dst_width, dst_height, &cancel, &qf);
    if (vt->close_document) vt->close_document(doc);
    if (rc != QVX_OK) return false;
    return AdoptQvxDecoderFrame(qf, out_frame, false);
}

bool FindTileRegionPluginForPath(qv::core::IPluginHost* host,
                                 const qv::core::ConfigStore* cfg_store,
                                 std::string_view path_utf8,
                                 std::string& out_plugin_id) noexcept {
    out_plugin_id.clear();
    if (!host || path_utf8.empty()) return false;
    const std::string_view ext = ExtOfPathLocal(path_utf8);
    if (ext.empty()) return false;
    const auto* desc = host->FindDecoderForExtension(ext, QVX_DECODER_PRIORITY_OVERRIDE, cfg_store);
    if (!desc) desc = host->FindDecoderForExtension(ext, QVX_DECODER_PRIORITY_FALLBACK, cfg_store);
    if (!desc || (desc->decoder.caps & QVX_DECODER_CAP_TILE_REGION) == 0u) return false;
    out_plugin_id = desc->id;
    return true;
}

} // namespace qv::app
