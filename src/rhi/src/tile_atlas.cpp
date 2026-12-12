#include "rhi_internal.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace qv::rhi::detail {

TileAtlasPool::TileAtlasPool(qv::core::MemoryBudgetGovernor* governor) noexcept
    : governor_(governor) {}

TileAtlasPool::~TileAtlasPool() {
    ReleaseAll();
}

uint32_t TileAtlasPool::ComputeTargetSlices() const noexcept {
    if (!governor_) return kMaxAtlasSlices;
    const size_t cap_bytes = governor_->GetStats(qv::core::BudgetDomain::GpuVramPool).hard_cap_bytes;
    constexpr size_t kIgpuThresholdBytes = 384ull * 1024ull * 1024ull;
    return (cap_bytes <= kIgpuThresholdBytes) ? kMinAtlasSlices : kMaxAtlasSlices;
}

uint32_t TileAtlasPool::Capacity() const noexcept {
    if (active_capacity_ > 0u) return active_capacity_;
    return ComputeTargetSlices() * kTilesPerSlice;
}

bool TileAtlasPool::EnsureAtlasCreated(ID3D11Device* device) noexcept {
    if (atlas_tex_ && atlas_srv_) return true;
    if (!device) return false;

    const uint32_t tex_w = kAtlasTilesX * qv::core::kTileSizePx;
    const uint32_t tex_h = kAtlasTilesY * qv::core::kTileSizePx;
    uint32_t slices = ComputeTargetSlices();
    size_t vram = static_cast<size_t>(tex_w) * tex_h * 4u * slices;
    if (governor_ && !governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, vram)) {
        if (slices > kMinAtlasSlices) {
            slices = kMinAtlasSlices;
            vram = static_cast<size_t>(tex_w) * tex_h * 4u * slices;
            if (!governor_->TryAcquire(qv::core::BudgetDomain::GpuVramPool, vram)) return false;
        } else {
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = tex_w;
    td.Height = tex_h;
    td.MipLevels = 1;
    td.ArraySize = slices;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&td, nullptr, atlas_tex_.Put()))) {
        if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, vram);
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MostDetailedMip = 0;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.FirstArraySlice = 0;
    sd.Texture2DArray.ArraySize = slices;
    if (FAILED(device->CreateShaderResourceView(atlas_tex_.Get(), &sd, atlas_srv_.Put()))) {
        atlas_tex_.Reset();
        if (governor_) governor_->Release(qv::core::BudgetDomain::GpuVramPool, vram);
        return false;
    }

    active_slices_ = slices;
    active_capacity_ = slices * kTilesPerSlice;
    atlas_vram_bytes_ = vram;
    return true;
}

TileAtlasPool::IndirectionSlot* TileAtlasPool::FindIndirectionByOwner(uint64_t owner_id) noexcept {
    for (auto& s : indirections_) {
        if (s.owner_id == owner_id) return &s;
    }
    return nullptr;
}

TileAtlasPool::IndirectionSlot* TileAtlasPool::GetOrCreateIndirection(uint64_t owner_id) {
    if (auto* existing = FindIndirectionByOwner(owner_id)) return existing;
    IndirectionSlot ns{};
    ns.owner_id = owner_id;
    ns.handle = next_indir_handle_++;
    indirections_.push_back(std::move(ns));
    return &indirections_.back();
}

ID3D11ShaderResourceView* TileAtlasPool::IndirectionSrv(RhiTextureHandle handle) const noexcept {
    if (handle == kInvalidTexture) return nullptr;
    for (const auto& s : indirections_) {
        if (s.handle == handle) return s.srv.Get();
    }
    return nullptr;
}

bool TileAtlasPool::EnsureIndirectionCreated(IndirectionSlot& slot, ID3D11Device* device,
                                             uint32_t grid_w, uint32_t grid_h) noexcept {
    const uint32_t w = std::clamp(grid_w, 1u, 1024u);
    const uint32_t h = std::clamp(grid_h, 1u, 1024u);
    if (slot.tex && slot.srv && slot.w == w && slot.h == h) {
        return true;
    }
    if (!device) return false;

    slot.srv.Reset();
    slot.tex.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = kIndirLevels;
    td.Format = DXGI_FORMAT_R16G16B16A16_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&td, nullptr, slot.tex.Put()))) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MostDetailedMip = 0;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.FirstArraySlice = 0;
    sd.Texture2DArray.ArraySize = kIndirLevels;
    if (FAILED(device->CreateShaderResourceView(slot.tex.Get(), &sd, slot.srv.Put()))) {
        slot.tex.Reset();
        return false;
    }

    slot.w = w;
    slot.h = h;
    return true;
}

qv::core::TileAtlasSlot TileAtlasPool::UploadTile(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                                  const qv::core::PixelFrame& tile_frame,
                                                  qv::core::TileKey key,
                                                  uint64_t owner_id) {
    (void)key;
    qv::core::TileAtlasSlot out{};
    if (!device || !ctx || !tile_frame.IsValid()) return out;
    if (tile_frame.format != qv::core::PixelFormat::BGRA8 &&
        tile_frame.format != qv::core::PixelFormat::BGRX8 &&
        tile_frame.format != qv::core::PixelFormat::RGBA8) {
        return out;
    }
    if (!EnsureAtlasCreated(device)) return out;

    const uint32_t cap = active_capacity_;
    uint32_t free_idx = cap;
    for (uint32_t i = 0; i < cap; ++i) {
        if (!slot_used_[i]) {
            free_idx = i;
            break;
        }
    }
    if (free_idx >= cap) return out;

    const uint32_t slice = free_idx / kTilesPerSlice;
    const uint32_t rem = free_idx % kTilesPerSlice;
    const uint32_t tx = rem % kAtlasTilesX;
    const uint32_t ty = rem / kAtlasTilesX;

    const uint32_t copy_w = std::min<uint32_t>(tile_frame.width, qv::core::kTileSizePx);
    const uint32_t copy_h = std::min<uint32_t>(tile_frame.height, qv::core::kTileSizePx);
    if (copy_w == 0 || copy_h == 0) return out;

    const uint8_t* src_ptr = tile_frame.planes[0].ptr;
    uint32_t src_stride = tile_frame.planes[0].stride;
    std::vector<uint8_t> swizzle_tmp;
    if (tile_frame.format == qv::core::PixelFormat::RGBA8) {
        swizzle_tmp.resize(static_cast<size_t>(copy_w) * copy_h * 4u);
        for (uint32_t y = 0; y < copy_h; ++y) {
            const uint8_t* s = src_ptr + static_cast<size_t>(y) * src_stride;
            uint8_t* d = swizzle_tmp.data() + static_cast<size_t>(y) * copy_w * 4u;
            for (uint32_t x = 0; x < copy_w; ++x) {
                d[x * 4u + 0u] = s[x * 4u + 2u];
                d[x * 4u + 1u] = s[x * 4u + 1u];
                d[x * 4u + 2u] = s[x * 4u + 0u];
                d[x * 4u + 3u] = s[x * 4u + 3u];
            }
        }
        src_ptr = swizzle_tmp.data();
        src_stride = copy_w * 4u;
    }

    D3D11_BOX box{};
    box.left = tx * qv::core::kTileSizePx;
    box.top = ty * qv::core::kTileSizePx;
    box.front = 0;
    box.right = box.left + copy_w;
    box.bottom = box.top + copy_h;
    box.back = 1;

    ctx->UpdateSubresource(atlas_tex_.Get(), slice, &box, src_ptr, src_stride, 0);

    slot_used_[free_idx] = true;
    slot_owner_[free_idx] = owner_id;
    ++total_active_slots_;
    if (auto* owner_slot = GetOrCreateIndirection(owner_id)) {
        ++owner_slot->resident_tile_count;
    }
    out.atlas_slice = static_cast<uint16_t>(slice);
    out.tile_x = static_cast<uint16_t>(tx);
    out.tile_y = static_cast<uint16_t>(ty);
    out.valid = true;
    return out;
}

void TileAtlasPool::EvictSlot(qv::core::TileAtlasSlot slot) noexcept {
    if (!slot.valid || active_capacity_ == 0u) return;
    if (slot.atlas_slice >= active_slices_ || slot.tile_x >= kAtlasTilesX || slot.tile_y >= kAtlasTilesY) {
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(slot.atlas_slice) * kTilesPerSlice +
                         static_cast<uint32_t>(slot.tile_y) * kAtlasTilesX +
                         static_cast<uint32_t>(slot.tile_x);
    if (idx < active_capacity_ && slot_used_[idx]) {
        const uint64_t owner_id = slot_owner_[idx];
        slot_used_[idx] = false;
        slot_owner_[idx] = 0u;
        if (total_active_slots_ > 0u) --total_active_slots_;
        if (auto* owner_slot = FindIndirectionByOwner(owner_id)) {
            if (owner_slot->resident_tile_count > 0u) --owner_slot->resident_tile_count;
        }
    }
}

TileIndirectionView TileAtlasPool::UpdateIndirection(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                                     uint32_t logical_w, uint32_t logical_h,
                                                     uint8_t base_min_lod,
                                                     const qv::core::MipPyramid& pyramid,
                                                     uint64_t owner_id) {
    TileIndirectionView view{};
    if (!device || !ctx || logical_w == 0 || logical_h == 0) return view;
    if (!EnsureAtlasCreated(device)) return view;

    IndirectionSlot* slot = GetOrCreateIndirection(owner_id);
    if (!slot) return view;

    const uint32_t grid_w = std::max<uint32_t>(1u, (logical_w + qv::core::kTileSizePx - 1u) / qv::core::kTileSizePx);
    const uint32_t grid_h = std::max<uint32_t>(1u, (logical_h + qv::core::kTileSizePx - 1u) / qv::core::kTileSizePx);
    const bool indir_recreated = (!slot->tex || !slot->srv ||
                                  slot->w != std::clamp(grid_w, 1u, 1024u) ||
                                  slot->h != std::clamp(grid_h, 1u, 1024u));
    if (!EnsureIndirectionCreated(*slot, device, grid_w, grid_h)) return view;

    // Single-lock compact snapshot of all GPU-resident tiles (<= 256 entries), eliminating O(grid * 9) lock storm!
    pyramid.SnapshotGpuResidentTiles(snapshot_buf_);

    uint16_t cur_nonempty_mask = 0u;
    for (const auto& r : snapshot_buf_) {
        if (r.key.level < kIndirLevels && r.key.x < slot->w && r.key.y < slot->h) {
            cur_nonempty_mask |= static_cast<uint16_t>(1u << r.key.level);
        }
    }

    const size_t slice_cells = static_cast<size_t>(slot->w) * slot->h;
    if (indir_cpu_buf_.size() != slice_cells) indir_cpu_buf_.resize(slice_cells);
    const uint16_t upload_mask = indir_recreated
                                     ? static_cast<uint16_t>((1u << kIndirLevels) - 1u)
                                     : static_cast<uint16_t>(cur_nonempty_mask | slot->prev_nonempty_lod_mask);

    for (uint8_t lod = 0; lod < kIndirLevels; ++lod) {
        if ((upload_mask & (1u << lod)) == 0u) continue;
        std::memset(indir_cpu_buf_.data(), 0, slice_cells * sizeof(TileIndirectionEntry));
        if ((cur_nonempty_mask & (1u << lod)) != 0u) {
            for (const auto& r : snapshot_buf_) {
                if (r.key.level == lod && r.key.x < slot->w && r.key.y < slot->h) {
                    indir_cpu_buf_[static_cast<size_t>(r.key.y) * slot->w + r.key.x] =
                        TileIndirectionEntry{r.slot.atlas_slice, r.slot.tile_x, r.slot.tile_y, 1u};
                }
            }
        }
        ctx->UpdateSubresource(slot->tex.Get(), lod, nullptr, indir_cpu_buf_.data(),
                               slot->w * static_cast<uint32_t>(sizeof(TileIndirectionEntry)), 0);
    }
    slot->prev_nonempty_lod_mask = cur_nonempty_mask;

    view.tile_atlas_tex = kAtlasSyntheticHandle;
    view.indirection_lut_tex = slot->handle;
    view.atlas_tiles_x = kAtlasTilesX;
    view.atlas_tiles_y = kAtlasTilesY;
    view.indirection_width = slot->w;
    view.indirection_height = slot->h;
    view.base_min_lod = base_min_lod;
    view.max_lod = qv::core::kMaxLodLevel;
    return view;
}

bool TileAtlasPool::ReleaseIndirection(uint64_t owner_id) noexcept {
    bool released_any = false;
    for (uint32_t i = 0; i < active_capacity_; ++i) {
        if (slot_used_[i] && slot_owner_[i] == owner_id) {
            slot_used_[i] = false;
            slot_owner_[i] = 0u;
            if (total_active_slots_ > 0u) --total_active_slots_;
            released_any = true;
        }
    }
    for (auto it = indirections_.begin(); it != indirections_.end(); ++it) {
        if (it->owner_id == owner_id) {
            it->srv.Reset();
            it->tex.Reset();
            indirections_.erase(it);
            released_any = true;
            break;
        }
    }
    if (total_active_slots_ == 0u && indirections_.empty() && atlas_tex_) {
        ReleaseAtlasTextureOnly();
        released_any = true;
    }
    return released_any;
}

void TileAtlasPool::ReleaseAtlasTextureOnly() noexcept {
    if (governor_ && atlas_vram_bytes_ > 0) {
        governor_->Release(qv::core::BudgetDomain::GpuVramPool, atlas_vram_bytes_);
    }
    atlas_vram_bytes_ = 0;
    atlas_srv_.Reset();
    atlas_tex_.Reset();
    active_slices_ = 0;
    active_capacity_ = 0;
    total_active_slots_ = 0;
    indir_cpu_buf_.clear();
    snapshot_buf_.clear();
    std::memset(slot_used_, 0, sizeof(slot_used_));
    std::memset(slot_owner_, 0, sizeof(slot_owner_));
}

void TileAtlasPool::ReleaseAll() noexcept {
    for (auto& s : indirections_) {
        s.srv.Reset();
        s.tex.Reset();
    }
    indirections_.clear();
    ReleaseAtlasTextureOnly();
}

} // namespace qv::rhi::detail
