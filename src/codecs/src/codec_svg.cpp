#include "qv_codecs/decoder.h"
#include "qv_codecs/svg_classifier.h"
#include "qv_core/str_util.h"
#include <lunasvg.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace qv::codecs {

namespace {

constexpr uint32_t kSvgMinLongEdge = 16u;
constexpr uint32_t kSvgMaxLongEdge = 3840u;
constexpr uint32_t kSvgDefaultLongEdge = 2048u;
constexpr size_t   kMaxSvgInputBytes = 64u * 1024u * 1024u;
constexpr size_t   kDomCacheSlots = 2u;

uint64_t HashBytesFnv1a64(std::span<const uint8_t> data) noexcept {
    uint64_t h = 14695981039346656037ull;
    if (data.size() <= 65536u) {
        for (uint8_t b : data) {
            h ^= b;
            h *= 1099511628211ull;
        }
        return h;
    }
    const size_t n = data.size();
    const size_t ranges[3][2] = {
        {0u, 8192u},
        {n / 2u - 4096u, n / 2u + 4096u},
        {n - 8192u, n}
    };
    for (const auto& r : ranges) {
        for (size_t i = r[0]; i < r[1]; ++i) {
            h ^= data[i];
            h *= 1099511628211ull;
        }
    }
    h ^= static_cast<uint64_t>(n);
    h *= 1099511628211ull;
    return h;
}

bool IsSvgExtension(std::string_view ext) noexcept {
    return qv::core::EqualsIgnoreCaseAscii(ext, ".svg") ||
           qv::core::EqualsIgnoreCaseAscii(ext, ".svgz");
}

bool LooksLikeSvgPrefix(std::span<const uint8_t> head) noexcept {
    size_t i = 0;
    if (head.size() >= 3u && head[0] == 0xEF && head[1] == 0xBB && head[2] == 0xBF) i = 3u;
    while (i < head.size() && (head[i] == ' ' || head[i] == '\t' || head[i] == '\r' || head[i] == '\n')) {
        ++i;
    }
    if (i >= head.size() || head[i] != '<') return false;
    const std::string_view sv(reinterpret_cast<const char*>(head.data() + i), head.size() - i);
    return sv.find("<svg") != std::string_view::npos ||
           sv.find("<SVG") != std::string_view::npos ||
           sv.find("<?xml") != std::string_view::npos ||
           sv.find("<!DOCTYPE svg") != std::string_view::npos;
}

// Converts LunaSVG/PlutoVG premultiplied ARGB32 (little-endian B,G,R,A) in-place to Straight BGRA8.
// Explicitly zeroes RGB when alpha == 0 to eliminate dark halo artifacts on bilinear filtering.
void UnpremultiplyBgraInPlace(qv::core::PixelFrame& frame) noexcept {
    bool has_alpha = false;
    for (uint32_t y = 0; y < frame.height; ++y) {
        uint8_t* row = frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride;
        for (uint32_t x = 0; x < frame.width; ++x) {
            uint8_t* px = row + static_cast<size_t>(x) * 4u;
            const uint8_t a = px[3];
            if (a == 0u) {
                px[0] = 0u;
                px[1] = 0u;
                px[2] = 0u;
                has_alpha = true;
            } else if (a < 255u) {
                const uint32_t half = a / 2u;
                px[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(px[0]) * 255u + half) / a));
                px[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(px[1]) * 255u + half) / a));
                px[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(px[2]) * 255u + half) / a));
                has_alpha = true;
            }
        }
    }
    frame.color.has_alpha = has_alpha;
    frame.color.is_premultiplied = false;
}

struct CachedSvgDoc {
    uint64_t                           key_hash = 0;
    size_t                             raw_size = 0;
    uint64_t                           lru_stamp = 0;
    std::shared_ptr<lunasvg::Document> doc;
    float                              intrinsic_w = 0.0f;
    float                              intrinsic_h = 0.0f;
    bool                               has_mask = false; // Guard against LunaSVG 3.5 applyMask() unclipped bbox alloc
    std::mutex                         render_mtx;
};

class LunaSvgDecoder final : public IDecoder {
public:
    std::string_view Name() const noexcept override { return "LunaSVG"; }

    bool Probe(qv::core::IByteSource& src, std::string_view ext_utf8, ProbeInfo& out_info) override {
        if (src.Size() == 0 || src.Size() > kMaxSvgInputBytes) return false;

        uint8_t head[512]{};
        const size_t got = src.ReadAt(0, head);
        if (got < 4u) return false;

        const bool ext_match = IsSvgExtension(ext_utf8);
        const bool is_gz = IsGzipStream(std::span<const uint8_t>(head, got));
        if (!ext_match && (is_gz || !LooksLikeSvgPrefix(std::span<const uint8_t>(head, got)))) {
            return false;
        }

        auto doc_res = LoadOrCacheDocument(src);
        if (!doc_res.has_value() || !(*doc_res)) return false;

        auto& entry = *doc_res;
        out_info = {};
        out_info.format = FormatKind::Svg;
        out_info.format_name = "SVG";
        out_info.is_vector = true;
        out_info.width = static_cast<uint32_t>(std::max(1L, std::lround(entry->intrinsic_w)));
        out_info.height = static_cast<uint32_t>(std::max(1L, std::lround(entry->intrinsic_h)));
        return true;
    }

    std::expected<qv::core::PixelFrame, DecodeError> Decode(
        qv::core::IByteSource& src, const DecodeRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) {
            return std::unexpected(DecodeError::Cancelled);
        }

        auto doc_res = LoadOrCacheDocument(src);
        if (!doc_res.has_value()) {
            return std::unexpected(doc_res.error());
        }
        auto entry = std::move(*doc_res);
        if (!entry || !entry->doc) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const float iw = entry->intrinsic_w;
        const float ih = entry->intrinsic_h;
        if (!(iw > 0.0f) || !(ih > 0.0f) || !std::isfinite(iw) || !std::isfinite(ih)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const uint32_t desired_long = req.target_max_edge
                                          ? std::clamp(req.target_max_edge, kSvgMinLongEdge, kSvgMaxLongEdge)
                                          : std::clamp(static_cast<uint32_t>(std::lround(std::max(iw, ih))),
                                                       kSvgMinLongEdge, kSvgDefaultLongEdge);
        const float scale = static_cast<float>(desired_long) / std::max(iw, ih);
        const uint32_t dst_w = std::clamp(static_cast<uint32_t>(std::lround(iw * scale)), 1u, kSvgMaxLongEdge);
        const uint32_t dst_h = std::clamp(static_cast<uint32_t>(std::lround(ih * scale)), 1u, kSvgMaxLongEdge);

        auto frame = qv::core::AllocateBgra8Frame(dst_w, dst_h);
        if (!frame.IsValid()) {
            return std::unexpected(DecodeError::OutOfMemory);
        }
        std::memset(frame.planes[0].ptr, 0, static_cast<size_t>(frame.planes[0].stride) * dst_h);

        lunasvg::Bitmap bmp(frame.planes[0].ptr, static_cast<int>(dst_w),
                            static_cast<int>(dst_h), static_cast<int>(frame.planes[0].stride));
        if (bmp.isNull()) {
            return std::unexpected(DecodeError::OutOfMemory);
        }

        const float sx = static_cast<float>(dst_w) / iw;
        const float sy = static_cast<float>(dst_h) / ih;
        const lunasvg::Matrix mat(sx, 0.0f, 0.0f, sy, 0.0f, 0.0f);
        {
            std::lock_guard<std::mutex> render_lock(entry->render_mtx);
            entry->doc->render(bmp, mat);
        }

        UnpremultiplyBgraInPlace(frame);
        frame.source_width = static_cast<uint32_t>(std::max(1L, std::lround(iw)));
        frame.source_height = static_cast<uint32_t>(std::max(1L, std::lround(ih)));
        return frame;
    }

    std::expected<qv::core::PixelFrame, DecodeError> DecodeRegion(
        qv::core::IByteSource& src, const RegionRequest& req) override {
        if (req.cancel_flag && *req.cancel_flag) {
            return std::unexpected(DecodeError::Cancelled);
        }

        auto doc_res = LoadOrCacheDocument(src);
        if (!doc_res.has_value()) {
            return std::unexpected(doc_res.error());
        }
        auto entry = std::move(*doc_res);
        if (!entry || !entry->doc) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const float iw = entry->intrinsic_w;
        const float ih = entry->intrinsic_h;
        if (!(iw > 0.0f) || !(ih > 0.0f) || !std::isfinite(iw) || !std::isfinite(ih)) {
            return std::unexpected(DecodeError::CorruptData);
        }

        const float nL = std::clamp(req.norm_rect[0], 0.0f, 0.999999f);
        const float nT = std::clamp(req.norm_rect[1], 0.0f, 0.999999f);
        const float nR = std::clamp(req.norm_rect[2], nL + 1e-7f, 1.0f);
        const float nB = std::clamp(req.norm_rect[3], nT + 1e-7f, 1.0f);

        const float roi_x = nL * iw;
        const float roi_y = nT * ih;
        const float roi_w = std::max(1e-6f, (nR - nL) * iw);
        const float roi_h = std::max(1e-6f, (nB - nT) * ih);

        uint32_t dst_w = req.dst_width ? req.dst_width : 512u;
        uint32_t dst_h = req.dst_height ? req.dst_height : 512u;
        const uint32_t long_edge = std::max(dst_w, dst_h);
        if (long_edge > kSvgMaxLongEdge) {
            const float s = static_cast<float>(kSvgMaxLongEdge) / static_cast<float>(long_edge);
            dst_w = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_w) * s)));
            dst_h = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(dst_h) * s)));
        } else if (long_edge < kSvgMinLongEdge) {
            const float s = static_cast<float>(kSvgMinLongEdge) / static_cast<float>(std::max(1u, long_edge));
            dst_w = std::clamp(static_cast<uint32_t>(std::lround(static_cast<float>(dst_w) * s)), 1u, kSvgMaxLongEdge);
            dst_h = std::clamp(static_cast<uint32_t>(std::lround(static_cast<float>(dst_h) * s)), 1u, kSvgMaxLongEdge);
        }

        auto frame = qv::core::AllocateBgra8Frame(dst_w, dst_h);
        if (!frame.IsValid()) {
            return std::unexpected(DecodeError::OutOfMemory);
        }
        std::memset(frame.planes[0].ptr, 0, static_cast<size_t>(frame.planes[0].stride) * dst_h);

        // Lossless 2D affine matrix ROI transform: x' = sx * (x - roi_x), y' = sy * (y - roi_y).
        const float sx = static_cast<float>(dst_w) / roi_w;
        const float sy = static_cast<float>(dst_h) / roi_h;

        // LunaSVG 3.5 SVGMaskElement::applyMask() allocates Canvas::create(ctm.mapRect(bbox))
        // without intersecting target canvas extents. When an SVG contains <mask> and effective
        // full-document scale exceeds kSvgMaxLongEdge, render at a safe capped scale (<= 3840px)
        // and crop-scale into dst_w x dst_h so peak memory stays strictly < 64 MiB with zero OOM.
        if (entry->has_mask && (iw * sx > static_cast<float>(kSvgMaxLongEdge) ||
                                ih * sy > static_cast<float>(kSvgMaxLongEdge))) {
            const float safe_scale = static_cast<float>(kSvgMaxLongEdge) / std::max(iw, ih);
            const uint32_t safe_w = std::clamp(static_cast<uint32_t>(std::lround(iw * safe_scale)), 1u, kSvgMaxLongEdge);
            const uint32_t safe_h = std::clamp(static_cast<uint32_t>(std::lround(ih * safe_scale)), 1u, kSvgMaxLongEdge);
            auto full_safe = qv::core::AllocateBgra8Frame(safe_w, safe_h);
            if (!full_safe.IsValid()) return std::unexpected(DecodeError::OutOfMemory);
            std::memset(full_safe.planes[0].ptr, 0, static_cast<size_t>(full_safe.planes[0].stride) * safe_h);
            lunasvg::Bitmap sbmp(full_safe.planes[0].ptr, static_cast<int>(safe_w),
                                 static_cast<int>(safe_h), static_cast<int>(full_safe.planes[0].stride));
            if (sbmp.isNull()) return std::unexpected(DecodeError::OutOfMemory);
            const lunasvg::Matrix smat(static_cast<float>(safe_w) / iw, 0.0f, 0.0f,
                                       static_cast<float>(safe_h) / ih, 0.0f, 0.0f);
            {
                std::lock_guard<std::mutex> render_lock(entry->render_mtx);
                entry->doc->render(sbmp, smat);
            }
            for (uint32_t y = 0; y < dst_h; ++y) {
                const float ny = nT + (static_cast<float>(y) + 0.5f) / static_cast<float>(dst_h) * (nB - nT);
                const uint32_t sy_i = std::min(safe_h - 1u, static_cast<uint32_t>(std::clamp(ny, 0.0f, 1.0f) * static_cast<float>(safe_h)));
                const uint8_t* srow = full_safe.planes[0].ptr + static_cast<size_t>(sy_i) * full_safe.planes[0].stride;
                uint8_t* drow = frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride;
                for (uint32_t x = 0; x < dst_w; ++x) {
                    const float nx = nL + (static_cast<float>(x) + 0.5f) / static_cast<float>(dst_w) * (nR - nL);
                    const uint32_t sx_i = std::min(safe_w - 1u, static_cast<uint32_t>(std::clamp(nx, 0.0f, 1.0f) * static_cast<float>(safe_w)));
                    std::memcpy(drow + static_cast<size_t>(x) * 4u, srow + static_cast<size_t>(sx_i) * 4u, 4u);
                }
            }
        } else {
            lunasvg::Bitmap bmp(frame.planes[0].ptr, static_cast<int>(dst_w),
                                static_cast<int>(dst_h), static_cast<int>(frame.planes[0].stride));
            if (bmp.isNull()) {
                return std::unexpected(DecodeError::OutOfMemory);
            }
            const lunasvg::Matrix mat(sx, 0.0f, 0.0f, sy, -roi_x * sx, -roi_y * sy);
            {
                std::lock_guard<std::mutex> render_lock(entry->render_mtx);
                entry->doc->render(bmp, mat);
            }
        }

        UnpremultiplyBgraInPlace(frame);
        frame.source_width = static_cast<uint32_t>(std::max(1L, std::lround(iw)));
        frame.source_height = static_cast<uint32_t>(std::max(1L, std::lround(ih)));
        return frame;
    }

private:
    std::expected<std::shared_ptr<CachedSvgDoc>, DecodeError> LoadOrCacheDocument(qv::core::IByteSource& src) {
        const uint64_t total = src.Size();
        if (total == 0 || total > kMaxSvgInputBytes) {
            return std::unexpected(DecodeError::BudgetExceeded);
        }

        std::vector<uint8_t> raw_copy;
        std::span<const uint8_t> raw_view;
        if (src.IsMapped()) {
            raw_view = src.MappedView();
        } else {
            raw_copy.resize(static_cast<size_t>(total));
            if (src.ReadAt(0, raw_copy) != raw_copy.size()) {
                return std::unexpected(DecodeError::CorruptData);
            }
            raw_view = raw_copy;
        }

        const uint64_t key_hash = HashBytesFnv1a64(raw_view);
        {
            std::lock_guard<std::mutex> lk(cache_mtx_);
            for (auto& slot : cache_) {
                if (slot && slot->key_hash == key_hash && slot->raw_size == raw_view.size()) {
                    slot->lru_stamp = ++lru_counter_;
                    return slot;
                }
            }
        }

        std::vector<uint8_t> xml_bytes;
        const char* xml_ptr = nullptr;
        size_t xml_len = 0;
        if (IsGzipStream(raw_view)) {
            auto gz = InflateGzipWithLimit(raw_view, xml_bytes, kMaxGzipDecompressBytes);
            if (!gz.has_value()) {
                return std::unexpected(gz.error());
            }
            xml_ptr = reinterpret_cast<const char*>(xml_bytes.data());
            xml_len = xml_bytes.size();
        } else {
            xml_ptr = reinterpret_cast<const char*>(raw_view.data());
            xml_len = raw_view.size();
        }
        if (!xml_ptr || xml_len == 0) {
            return std::unexpected(DecodeError::CorruptData);
        }

        std::shared_ptr<lunasvg::Document> doc = lunasvg::Document::loadFromData(xml_ptr, xml_len);
        if (!doc) {
            return std::unexpected(DecodeError::CorruptData);
        }

        float w = doc->width();
        float h = doc->height();
        if (!(w > 0.0f) || !(h > 0.0f) || !std::isfinite(w) || !std::isfinite(h)) {
            const auto bb = doc->boundingBox();
            if (bb.w > 0.0f && bb.h > 0.0f && std::isfinite(bb.w) && std::isfinite(bb.h)) {
                w = bb.w;
                h = bb.h;
            } else {
                return std::unexpected(DecodeError::CorruptData);
            }
        }

        auto entry = std::make_shared<CachedSvgDoc>();
        entry->key_hash = key_hash;
        entry->raw_size = raw_view.size();
        entry->doc = std::move(doc);
        entry->intrinsic_w = w;
        entry->intrinsic_h = h;
        entry->has_mask = ClassifySvgFeatures(std::string_view(xml_ptr, xml_len)).has_mask_or_pattern;

        {
            std::lock_guard<std::mutex> lk(cache_mtx_);
            entry->lru_stamp = ++lru_counter_;
            if (cache_.size() < kDomCacheSlots) {
                cache_.push_back(entry);
            } else {
                auto oldest = std::min_element(
                    cache_.begin(), cache_.end(),
                    [](const auto& a, const auto& b) { return a->lru_stamp < b->lru_stamp; });
                *oldest = entry;
            }
        }
        return entry;
    }

    std::mutex                                 cache_mtx_;
    std::vector<std::shared_ptr<CachedSvgDoc>> cache_;
    uint64_t                                   lru_counter_ = 0;
};

} // namespace

std::unique_ptr<IDecoder> CreateSvgDecoder() {
    return std::make_unique<LunaSvgDecoder>();
}

} // namespace qv::codecs
