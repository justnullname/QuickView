#include "rhi_internal.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace qv::rhi {

namespace detail {

namespace {

uint64_t HashIconId64(std::string_view s) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h | 0x8000000000000000ull; // Distinguish icon namespace from DWrite font hashes
}

uint64_t HashGlyphKey(const GlyphKey& k) noexcept {
    uint64_t h = k.font_face_hash;
    const uint64_t packed = (static_cast<uint64_t>(k.glyph_id) << 32u) |
                            (static_cast<uint64_t>(k.font_size_px_x4) << 16u) |
                            (static_cast<uint64_t>(k.subpixel_bin) << 8u) |
                            static_cast<uint64_t>(k.is_cleartype ? 1u : 0u);
    h ^= packed * 0x9E3779B97F4A7C15ull;
    h ^= h >> 30u;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27u;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 31u;
    return h;
}

} // namespace

GlyphIconAtlas::GlyphIconAtlas(uint32_t width, uint32_t height) noexcept
    : width_(std::max<uint32_t>(64u, width)),
      height_(std::max<uint32_t>(64u, height)) {
    cpu_pixels_.assign(static_cast<size_t>(width_) * height_, 0u);
}

GlyphIconAtlas::~GlyphIconAtlas() {
    ReleaseGpuResources();
}

bool GlyphIconAtlas::InitializeGpu(ID3D11Device* device) noexcept {
    ReleaseGpuResources();
    if (!device) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = cpu_pixels_.data();
    init.SysMemPitch = width_;

    if (FAILED(device->CreateTexture2D(&td, &init, gpu_tex_.Put()))) {
        return false;
    }
    if (FAILED(device->CreateShaderResourceView(gpu_tex_.Get(), nullptr, gpu_srv_.Put()))) {
        gpu_tex_.Reset();
        return false;
    }
    dirty_full_upload_ = false;
    dirty_rects_.clear();
    return true;
}

void GlyphIconAtlas::ReleaseGpuResources() noexcept {
    gpu_srv_.Reset();
    gpu_tex_.Reset();
}

void GlyphIconAtlas::BeginFrame() noexcept {
    ++frame_tick_;
}

void GlyphIconAtlas::SyncToGpu(ID3D11DeviceContext* ctx) noexcept {
    if (!ctx || !gpu_tex_) return;
    if (dirty_full_upload_) {
        ctx->UpdateSubresource(gpu_tex_.Get(), 0u, nullptr, cpu_pixels_.data(), width_, width_ * height_);
        dirty_full_upload_ = false;
        dirty_rects_.clear();
        return;
    }
    for (const auto& r : dirty_rects_) {
        if (r.w == 0 || r.h == 0) continue;
        D3D11_BOX box{};
        box.left = r.x;
        box.top = r.y;
        box.front = 0u;
        box.right = r.x + r.w;
        box.bottom = r.y + r.h;
        box.back = 1u;
        const uint8_t* src = cpu_pixels_.data() + static_cast<size_t>(r.y) * width_ + r.x;
        ctx->UpdateSubresource(gpu_tex_.Get(), 0u, &box, src, width_, 0u);
    }
    dirty_rects_.clear();
}

bool GlyphIconAtlas::RegisterVectorIcon(const IconPathDesc& desc) {
    if (desc.icon_id.empty() || desc.svg_path_d.empty()) return false;
    for (auto& ic : icons_) {
        if (ic.icon_id == desc.icon_id) {
            ic.svg_path_d = std::string(desc.svg_path_d);
            ic.viewbox_size = (desc.viewbox_size > 0.0f) ? desc.viewbox_size : 24.0f;
            return true;
        }
    }
    RegisteredIcon rec{};
    rec.icon_id = std::string(desc.icon_id);
    rec.svg_path_d = std::string(desc.svg_path_d);
    rec.viewbox_size = (desc.viewbox_size > 0.0f) ? desc.viewbox_size : 24.0f;
    icons_.push_back(std::move(rec));
    return true;
}

GlyphKey GlyphIconAtlas::MakeIconKey(std::string_view icon_id, float size_px) noexcept {
    const uint32_t px_dim = static_cast<uint32_t>(std::clamp<long>(std::lround(size_px), 8L, 128L));
    GlyphKey key{};
    key.font_face_hash = HashIconId64(icon_id);
    key.glyph_id = px_dim;
    key.font_size_px_x4 = static_cast<uint16_t>(px_dim * 4u);
    return key;
}

bool GlyphIconAtlas::ResolveUvRect(const GlyphKey& key, float out_uv_rect[4]) const noexcept {
    if (!out_uv_rect) return false;
    const uint32_t idx = LookupEntryIndex(key);
    if (idx == kEmptySlot) return false;
    const auto& e = entries_[idx];
    const float inv_w = 1.0f / static_cast<float>(width_);
    const float inv_h = 1.0f / static_cast<float>(height_);
    out_uv_rect[0] = static_cast<float>(e.x) * inv_w;
    out_uv_rect[1] = static_cast<float>(e.y) * inv_h;
    out_uv_rect[2] = static_cast<float>(e.x + e.w) * inv_w;
    out_uv_rect[3] = static_cast<float>(e.y + e.h) * inv_h;
    return true;
}

bool GlyphIconAtlas::AcquireIconQuad(std::string_view icon_id, float x, float y, float size_px,
                                     uint32_t color_rgba8, GlyphQuad& out_quad) {
    const GlyphKey key = MakeIconKey(icon_id, size_px);
    const uint32_t px_dim = key.glyph_id;

    if (const Entry* existing = FindAndTouch(key)) {
        FillQuad(*existing, x, y, color_rgba8, out_quad);
        return true;
    }

    const RegisteredIcon* found = nullptr;
    for (const auto& ic : icons_) {
        if (ic.icon_id == icon_id) {
            found = &ic;
            break;
        }
    }
    if (!found) return false;

    std::vector<uint8_t> alpha;
    if (!RasterizeSvgPathAlpha(found->svg_path_d, found->viewbox_size, px_dim, px_dim, 4u, alpha)) {
        return false;
    }
    return AcquireGlyphQuad(key, alpha.data(), px_dim, px_dim, px_dim, x, y, color_rgba8, out_quad);
}

bool GlyphIconAtlas::TryAcquireCachedGlyphQuad(const GlyphKey& key,
                                               float origin_x, float origin_y,
                                               uint32_t color_rgba8,
                                               GlyphQuad& out_quad) noexcept {
    if (const Entry* existing = FindAndTouch(key)) {
        const float dx = std::floor(origin_x + existing->bearing_x + 0.5f);
        const float dy = std::floor(origin_y + existing->bearing_y + 0.5f);
        FillQuad(*existing, dx, dy, color_rgba8, out_quad);
        return true;
    }
    return false;
}

bool GlyphIconAtlas::AcquireGlyphQuadWithBearing(const GlyphKey& key, const uint8_t* alpha_pixels,
                                                 uint32_t w, uint32_t h, uint32_t stride,
                                                 float origin_x, float origin_y,
                                                 float glyph_bearing_x, float glyph_bearing_y,
                                                 uint32_t color_rgba8, GlyphQuad& out_quad) {
    const float dx = std::floor(origin_x + glyph_bearing_x + 0.5f);
    const float dy = std::floor(origin_y + glyph_bearing_y + 0.5f);
    const uint64_t misses_before = miss_count_;
    if (!AcquireGlyphQuad(key, alpha_pixels, w, h, stride, dx, dy, color_rgba8, out_quad)) {
        return false;
    }
    if (miss_count_ > misses_before && !entries_.empty() && entries_.back().key == key) {
        entries_.back().bearing_x = glyph_bearing_x;
        entries_.back().bearing_y = glyph_bearing_y;
    }
    return true;
}

bool GlyphIconAtlas::AcquireGlyphQuad(const GlyphKey& key, const uint8_t* alpha_pixels,
                                      uint32_t w, uint32_t h, uint32_t stride,
                                      float bearing_x, float bearing_y,
                                      uint32_t color_rgba8, GlyphQuad& out_quad) {
    if (const Entry* existing = FindAndTouch(key)) {
        FillQuad(*existing, bearing_x, bearing_y, color_rgba8, out_quad);
        return true;
    }

    ++miss_count_;
    if (!alpha_pixels || w == 0u || h == 0u || stride < w) {
        return false;
    }
    if (w + kGutterPx * 2u > width_ || h + kGutterPx * 2u > height_) {
        return false;
    }

    uint32_t dst_x = 0u, dst_y = 0u;
    if (!AllocateShelfRect(w + kGutterPx, h + kGutterPx, dst_x, dst_y)) {
        EvictLruAndCompact(w + kGutterPx, h + kGutterPx);
        if (!AllocateShelfRect(w + kGutterPx, h + kGutterPx, dst_x, dst_y)) {
            return false;
        }
    }

    // Blit into CPU mirror with 1px zeroed gutter to prevent bilinear bleed.
    const uint32_t clear_w = std::min(width_ - dst_x, w + kGutterPx);
    const uint32_t clear_h = std::min(height_ - dst_y, h + kGutterPx);
    for (uint32_t row = 0; row < clear_h; ++row) {
        std::memset(cpu_pixels_.data() + static_cast<size_t>(dst_y + row) * width_ + dst_x, 0, clear_w);
    }
    for (uint32_t row = 0; row < h; ++row) {
        std::memcpy(cpu_pixels_.data() + static_cast<size_t>(dst_y + row) * width_ + dst_x,
                    alpha_pixels + static_cast<size_t>(row) * stride,
                    w);
    }

    if (!dirty_full_upload_) {
        dirty_rects_.push_back(DirtyRect{dst_x, dst_y, clear_w, clear_h});
    }

    Entry e{};
    e.key = key;
    e.x = dst_x;
    e.y = dst_y;
    e.w = w;
    e.h = h;
    e.last_used_frame = frame_tick_;
    entries_.push_back(e);
    InsertIntoIndexTable(static_cast<uint32_t>(entries_.size() - 1u));

    FillQuad(e, bearing_x, bearing_y, color_rgba8, out_quad);
    return true;
}

GlyphAtlasStats GlyphIconAtlas::GetStats() const noexcept {
    GlyphAtlasStats st{};
    st.width = width_;
    st.height = height_;
    st.entry_count = static_cast<uint32_t>(entries_.size());
    st.shelf_count = static_cast<uint32_t>(shelves_.size());
    st.eviction_count = eviction_count_;
    st.hit_count = hit_count_;
    st.miss_count = miss_count_;
    return st;
}

uint32_t GlyphIconAtlas::LookupEntryIndex(const GlyphKey& key) const noexcept {
    if (index_table_.empty()) return kEmptySlot;
    const uint32_t mask = static_cast<uint32_t>(index_table_.size() - 1u);
    uint32_t slot = static_cast<uint32_t>(HashGlyphKey(key)) & mask;
    for (;;) {
        const uint32_t entry_idx = index_table_[slot];
        if (entry_idx == kEmptySlot) return kEmptySlot;
        if (entries_[entry_idx].key == key) return entry_idx;
        slot = (slot + 1u) & mask;
    }
}

void GlyphIconAtlas::InsertIntoIndexTable(uint32_t entry_idx) {
    if (index_table_.empty() || (entries_.size() * 10u) >= (index_table_.size() * 7u)) {
        RebuildIndexTable();
        return;
    }
    const uint32_t mask = static_cast<uint32_t>(index_table_.size() - 1u);
    uint32_t slot = static_cast<uint32_t>(HashGlyphKey(entries_[entry_idx].key)) & mask;
    while (index_table_[slot] != kEmptySlot) {
        slot = (slot + 1u) & mask;
    }
    index_table_[slot] = entry_idx;
}

void GlyphIconAtlas::RebuildIndexTable() {
    if (entries_.empty()) {
        index_table_.clear();
        return;
    }
    size_t cap = 64u;
    while (cap * 7u <= entries_.size() * 10u) {
        cap <<= 1u;
    }
    index_table_.assign(cap, kEmptySlot);
    const uint32_t mask = static_cast<uint32_t>(cap - 1u);
    for (uint32_t i = 0u; i < static_cast<uint32_t>(entries_.size()); ++i) {
        uint32_t slot = static_cast<uint32_t>(HashGlyphKey(entries_[i].key)) & mask;
        while (index_table_[slot] != kEmptySlot) {
            slot = (slot + 1u) & mask;
        }
        index_table_[slot] = i;
    }
}

const GlyphIconAtlas::Entry* GlyphIconAtlas::FindAndTouch(const GlyphKey& key) noexcept {
    const uint32_t idx = LookupEntryIndex(key);
    if (idx == kEmptySlot) return nullptr;
    auto& e = entries_[idx];
    e.last_used_frame = frame_tick_;
    ++hit_count_;
    return &e;
}

bool GlyphIconAtlas::AllocateShelfRect(uint32_t req_w, uint32_t req_h,
                                       uint32_t& out_x, uint32_t& out_y) noexcept {
    // Best-height-fit shelf search
    int best_idx = -1;
    uint32_t best_waste = 0xFFFFFFFFu;
    for (size_t i = 0; i < shelves_.size(); ++i) {
        const auto& s = shelves_[i];
        if (s.height >= req_h && (width_ - s.cursor_x) >= req_w) {
            const uint32_t waste = s.height - req_h;
            if (waste < best_waste) {
                best_waste = waste;
                best_idx = static_cast<int>(i);
            }
        }
    }
    if (best_idx >= 0) {
        auto& s = shelves_[static_cast<size_t>(best_idx)];
        out_x = s.cursor_x;
        out_y = s.y;
        s.cursor_x += req_w;
        return true;
    }

    if (next_shelf_y_ + req_h > height_) {
        return false;
    }
    Shelf ns{};
    ns.y = next_shelf_y_;
    ns.height = req_h;
    ns.cursor_x = req_w;
    next_shelf_y_ += req_h;
    shelves_.push_back(ns);
    out_x = 0u;
    out_y = ns.y;
    return true;
}

void GlyphIconAtlas::EvictLruAndCompact(uint32_t needed_w, uint32_t needed_h) {
    if (entries_.empty()) return;

    // Sort by recency (newest first) and evict oldest 50% (minimum 1 entry) to guarantee headroom.
    std::vector<size_t> order(entries_.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [this](size_t a, size_t b) {
        return entries_[a].last_used_frame > entries_[b].last_used_frame;
    });

    size_t current_frame_count = 0u;
    for (const auto& e : entries_) {
        if (e.last_used_frame == frame_tick_) {
            ++current_frame_count;
        }
    }
    const size_t keep_target = std::max(entries_.size() / 2u, current_frame_count);
    std::vector<uint8_t> new_pixels(static_cast<size_t>(width_) * height_, 0u);
    std::vector<Shelf> new_shelves;
    uint32_t new_next_y = 0u;
    std::vector<Entry> kept;
    kept.reserve(keep_target);

    auto alloc_in_new = [&](uint32_t rw, uint32_t rh, uint32_t& ox, uint32_t& oy) -> bool {
        for (auto& s : new_shelves) {
            if (s.height >= rh && (width_ - s.cursor_x) >= rw) {
                ox = s.cursor_x;
                oy = s.y;
                s.cursor_x += rw;
                return true;
            }
        }
        if (new_next_y + rh + needed_h > height_) return false;
        if (new_next_y + rh > height_) return false;
        Shelf ns{new_next_y, rh, rw};
        new_next_y += rh;
        new_shelves.push_back(ns);
        ox = 0u;
        oy = ns.y;
        return true;
    };

    (void)needed_w;
    for (size_t idx_pos = 0; idx_pos < keep_target; ++idx_pos) {
        const Entry& old = entries_[order[idx_pos]];
        uint32_t nx = 0u, ny = 0u;
        if (!alloc_in_new(old.w + kGutterPx, old.h + kGutterPx, nx, ny)) {
            break;
        }
        for (uint32_t row = 0; row < old.h; ++row) {
            std::memcpy(new_pixels.data() + static_cast<size_t>(ny + row) * width_ + nx,
                        cpu_pixels_.data() + static_cast<size_t>(old.y + row) * width_ + old.x,
                        old.w);
        }
        Entry ne = old;
        ne.x = nx;
        ne.y = ny;
        kept.push_back(ne);
    }

    const size_t evicted = entries_.size() - kept.size();
    eviction_count_ += static_cast<uint64_t>(evicted);
    cpu_pixels_.swap(new_pixels);
    shelves_.swap(new_shelves);
    next_shelf_y_ = new_next_y;
    entries_.swap(kept);
    RebuildIndexTable();
    ++compaction_epoch_;
    dirty_full_upload_ = true;
    dirty_rects_.clear();
}

void GlyphIconAtlas::FillQuad(const Entry& e, float dst_x, float dst_y,
                              uint32_t color_rgba8, GlyphQuad& out) const noexcept {
    const float inv_w = 1.0f / static_cast<float>(width_);
    const float inv_h = 1.0f / static_cast<float>(height_);
    out.dst_rect[0] = dst_x;
    out.dst_rect[1] = dst_y;
    out.dst_rect[2] = static_cast<float>(e.w);
    out.dst_rect[3] = static_cast<float>(e.h);
    out.uv_rect[0] = static_cast<float>(e.x) * inv_w;
    out.uv_rect[1] = static_cast<float>(e.y) * inv_h;
    out.uv_rect[2] = static_cast<float>(e.x + e.w) * inv_w;
    out.uv_rect[3] = static_cast<float>(e.y + e.h) * inv_h;
    out.color_rgba8 = color_rgba8;
    out.is_lcd_cleartype = e.key.is_cleartype ? 1u : 0u;
}

} // namespace detail

std::unique_ptr<IGlyphAtlas> CreateCpuGlyphAtlasForTesting(uint32_t width, uint32_t height) {
    return std::make_unique<detail::GlyphIconAtlas>(width, height);
}

} // namespace qv::rhi
