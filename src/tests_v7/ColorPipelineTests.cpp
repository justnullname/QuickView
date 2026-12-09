#include <gtest/gtest.h>
#include "qv_codecs/color_math.h"
#include "qv_codecs/color_pipeline.h"
#include "qv_codecs/decoder.h"
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace qv::codecs;
using namespace qv::core;
using namespace qv::pal;
using namespace qv::rhi;

// Minimal synthetic valid ICC header (with 'acsp' signature and 0 tags) for validator tests.
std::vector<uint8_t> MakeSyntheticIccHeader(uint32_t device_class_be, bool valid_acsp = true) {
    std::vector<uint8_t> buf(132u, 0u);
    buf[0] = 0; buf[1] = 0; buf[2] = 0; buf[3] = 132u; // Profile size
    buf[12] = static_cast<uint8_t>((device_class_be >> 24u) & 0xFFu);
    buf[13] = static_cast<uint8_t>((device_class_be >> 16u) & 0xFFu);
    buf[14] = static_cast<uint8_t>((device_class_be >> 8u) & 0xFFu);
    buf[15] = static_cast<uint8_t>(device_class_be & 0xFFu);
    if (valid_acsp) {
        buf[36] = 'a'; buf[37] = 'c'; buf[38] = 's'; buf[39] = 'p';
    }
    return buf;
}

bool WaitForGpuReady(IRhiDevice& rhi, int max_ms = 5000) {
    const auto t0 = std::chrono::steady_clock::now();
    while (!rhi.IsGpuReady()) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count() > max_ms) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

PixelFrame MakeOwnedBgraFrame(uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    PixelFrame f{};
    f.width = w;
    f.height = h;
    f.source_width = w;
    f.source_height = h;
    f.format = PixelFormat::BGRA8;
    f.color.has_alpha = (a < 255u);
    f.color.is_premultiplied = false;
    const size_t stride = static_cast<size_t>(w) * 4u;
    uint8_t* buf = AllocFrameBytes(stride * h);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* p = buf + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u;
            p[0] = b; p[1] = g; p[2] = r; p[3] = a;
        }
    }
    f.planes[0] = {buf, w, h, static_cast<uint32_t>(stride)};
    f.free_fn = &FreeFrameBytes;
    f.total_cpu_bytes = stride * h;
    return f;
}

TEST(ColorPipelineTests, IccValidatorRejectsCorruptAndInputClass) {
    // Too short
    std::vector<uint8_t> tiny(64u, 0u);
    EXPECT_FALSE(ValidateIccProfileBytes(tiny.data(), tiny.size(), false));

    // Missing 'acsp' signature
    auto bad_sig = MakeSyntheticIccHeader(0x6D6E7472u /*'mntr'*/, false);
    EXPECT_FALSE(ValidateIccProfileBytes(bad_sig.data(), bad_sig.size(), false));

    // Valid monitor profile header
    auto ok_mntr = MakeSyntheticIccHeader(0x6D6E7472u /*'mntr'*/, true);
    EXPECT_TRUE(ValidateIccProfileBytes(ok_mntr.data(), ok_mntr.size(), false));
    EXPECT_TRUE(ValidateIccProfileBytes(ok_mntr.data(), ok_mntr.size(), true));

    // Input-class ('scnr') profile must be rejected for soft-proof / gamut warning (audit 02#10)
    auto scnr = MakeSyntheticIccHeader(0x73636E72u /*'scnr'*/, true);
    EXPECT_TRUE(ValidateIccProfileBytes(scnr.data(), scnr.size(), false));
    EXPECT_FALSE(ValidateIccProfileBytes(scnr.data(), scnr.size(), true));

    // Tag table out-of-bounds must be rejected
    auto oob_tag = MakeSyntheticIccHeader(0x6D6E7472u, true);
    oob_tag.resize(144u, 0u);
    oob_tag[131] = 1u; // tag_count = 1
    // Tag offset = 500 (> 144), size = 20
    oob_tag[136] = 0u; oob_tag[137] = 0u; oob_tag[138] = 1u; oob_tag[139] = 244u;
    oob_tag[140] = 0u; oob_tag[141] = 0u; oob_tag[142] = 0u; oob_tag[143] = 20u;
    EXPECT_FALSE(ValidateIccProfileBytes(oob_tag.data(), oob_tag.size(), false));
}

TEST(ColorPipelineTests, SrgbIdentityBypassAnd33vs65LutAccuracyAndLru) {
    auto pipe = CreateLcmsColorPipeline();
    ASSERT_NE(pipe, nullptr);

    ColorMeta srgb_meta{};
    srgb_meta.primaries = ColorPrimaries::SRGB;
    srgb_meta.transfer = TransferFn::SRGB;

    DisplayColorProfile sdr_disp{};
    sdr_disp.is_hdr_active = false;
    sdr_disp.sdr_white_nits = 80.0f;
    sdr_disp.max_luminance_nits = 80.0f;

    ColorTransformConfig cfg{};
    cfg.cms_enabled = true;

    // 1. sRGB -> sRGB must hit zero-cost identity bypass
    const auto& id_lut = pipe->AcquireLut3D(srgb_meta, sdr_disp, cfg);
    EXPECT_TRUE(id_lut.is_identity);
    EXPECT_TRUE(id_lut.rgba16f_data.empty());

    // 2. DisplayP3 -> sRGB 33^3 LUT accuracy & timing log (no strict <1ms assert under ASan)
    ColorMeta p3_meta{};
    p3_meta.primaries = ColorPrimaries::DisplayP3;
    p3_meta.transfer = TransferFn::SRGB;

    const auto t0 = std::chrono::steady_clock::now();
    const auto& p3_lut = pipe->AcquireLut3D(p3_meta, sdr_disp, cfg);
    const double bake_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    std::printf("[M2-C1] 33^3 DisplayP3->sRGB LUT bake: %.3f ms\n", bake_ms);

    EXPECT_FALSE(p3_lut.is_identity);
    EXPECT_EQ(p3_lut.dim, 33u);
    ASSERT_EQ(p3_lut.rgba16f_data.size(), 33u * 33u * 33u * 4u);

    // Check black (0,0,0), white (32,32,32) and saturated green (0,32,0)
    const auto sample_lut = [](const BakedLut3D& lut, uint32_t r, uint32_t g, uint32_t b, int ch) {
        const size_t idx = ((static_cast<size_t>(b) * lut.dim + g) * lut.dim + r) * 4u + ch;
        return HalfToFloat(lut.rgba16f_data[idx]);
    };
    EXPECT_NEAR(sample_lut(p3_lut, 0, 0, 0, 0), 0.0f, 0.01f);
    EXPECT_NEAR(sample_lut(p3_lut, 32, 32, 32, 0), 1.0f, 0.01f);
    EXPECT_NEAR(sample_lut(p3_lut, 32, 32, 32, 1), 1.0f, 0.01f);
    EXPECT_NEAR(sample_lut(p3_lut, 32, 32, 32, 2), 1.0f, 0.01f);
    // DisplayP3 pure green mapped to sRGB clips/saturates near (0, ~1.0, 0)
    EXPECT_GT(sample_lut(p3_lut, 0, 32, 0, 1), 0.90f);

    // 3. Soft-proof + gamut warning with corrupt/input ICC must be rejected cleanly
    ColorTransformConfig bad_proof = cfg;
    bad_proof.soft_proof_enabled = true;
    bad_proof.gamut_warning_enabled = true;
    auto input_icc = MakeSyntheticIccHeader(0x73636E72u /*'scnr'*/, true);
    bad_proof.proof_icc_bytes = input_icc.data();
    bad_proof.proof_icc_size = static_cast<uint32_t>(input_icc.size());
    bad_proof.proof_icc_hash64 = HashIccBytes64(input_icc.data(), input_icc.size());

    const auto& rej_lut = pipe->AcquireLut3D(p3_meta, sdr_disp, bad_proof);
    EXPECT_TRUE(rej_lut.proof_rejected);

    // 4. Built-in 65^3 soft-proof / gamut warning (Rec2020 -> sRGB gamut check)
    ColorMeta rec2020_meta{};
    rec2020_meta.primaries = ColorPrimaries::Rec2020;
    rec2020_meta.transfer = TransferFn::SRGB;
    ColorTransformConfig gw_cfg = cfg;
    gw_cfg.soft_proof_enabled = true;
    gw_cfg.gamut_warning_enabled = true;
    const auto& gw_lut = pipe->AcquireLut3D(rec2020_meta, sdr_disp, gw_cfg);
    EXPECT_EQ(gw_lut.dim, 65u);
    EXPECT_TRUE(gw_lut.has_gamut_mask);
    ASSERT_EQ(gw_lut.rgba16f_data.size(), 65u * 65u * 65u * 4u);
    // Neutral mid-gray must be in-gamut (alpha == 0), extreme Rec2020 green must be out-of-gamut (alpha == 1)
    EXPECT_NEAR(sample_lut(gw_lut, 32, 32, 32, 3), 0.0f, 0.01f);
    EXPECT_GT(sample_lut(gw_lut, 0, 64, 0, 3), 0.5f);

    // 5. LRU cache must stay bounded at <= 16 slots
    EXPECT_LE(pipe->CacheEntryCount(), 16u);
    EXPECT_GE(pipe->CacheEntryCount(), 2u);
}

TEST(ColorPipelineTests, HdrLuminanceClampsAndCrossMonitorDebounce) {
    // Audit 02#11: SDR white <= 0 -> 80 nits; HDR active peak < 400 -> 1000 nits
    DisplayColorState st{};
    st.is_hdr_active = true;
    st.sdr_white_nits = 0.0f;
    st.max_luminance_nits = 250.0f;
    EXPECT_FLOAT_EQ(st.EffectiveSdrWhiteNits(), 80.0f);
    EXPECT_FLOAT_EQ(st.EffectivePeakNits(0.0f), 1000.0f);
    EXPECT_NEAR(st.HdrHeadroomStops(0.0f), std::log2(1000.0f / 80.0f), 1e-4f);

    // Manual override wins
    EXPECT_FLOAT_EQ(st.EffectivePeakNits(600.0f), 600.0f);

    // DisplayColorProfile parity
    DisplayColorProfile prof{};
    prof.is_hdr_active = true;
    prof.sdr_white_nits = -10.0f;
    prof.max_luminance_nits = 120.0f;
    EXPECT_FLOAT_EQ(prof.EffectiveSdrWhiteNits(), 80.0f);
    EXPECT_FLOAT_EQ(prof.EffectivePeakNits(0.0f), 1000.0f);

    // Cross-monitor GainMap reload debounce: >= 250ms AND >= 0.05 stops
    CrossMonitorReloadDebouncer db{};
    EXPECT_FALSE(db.ShouldTriggerReload(0.0f, 1000u));    // Baseline seeded
    EXPECT_FALSE(db.ShouldTriggerReload(0.03f, 1500u));   // Delta < 0.05 stops
    EXPECT_FALSE(db.ShouldTriggerReload(1.0f, 1100u));    // Time < 250ms
    EXPECT_TRUE(db.ShouldTriggerReload(1.0f, 1300u));     // Time >= 250ms & delta >= 0.05 stops
    EXPECT_FALSE(db.ShouldTriggerReload(1.02f, 2000u));   // Delta < 0.05 stops from 1.0

    // Primary monitor query via dynamic-loaded DXGI/QueryDisplayConfig/WinRT must succeed safely
    auto mon = CreateWin32DisplayColorMonitor();
    ASSERT_NE(mon, nullptr);
    DisplayColorState live{};
    (void)mon->QueryForPrimaryMonitor(live);
    EXPECT_GE(live.EffectiveSdrWhiteNits(), 80.0f - 1e-3f);
}

TEST(ColorPipelineTests, GainMapWeightAndNonFinitePeakSanitization) {
    GainMapData gm{};
    gm.hdr_capacity_min = 0.0f;
    gm.hdr_capacity_max = 2.0f;
    gm.base_is_hdr = false;
    // Headroom <= 0.01 stops -> skip GainMap composition (weight == 0)
    EXPECT_FLOAT_EQ(ComputeGainMapWeight(gm, 0.005f), 0.0f);
    EXPECT_NEAR(ComputeGainMapWeight(gm, 1.0f), 0.5f, 1e-5f);
    EXPECT_NEAR(ComputeGainMapWeight(gm, 3.0f), 1.0f, 1e-5f);

    // Non-finite values in RGBA16F must be skipped in peak estimation (audit 02#12)
    PixelFrame hdr{};
    hdr.width = 4;
    hdr.height = 4;
    hdr.format = PixelFormat::RGBA16F;
    const size_t stride = 4u * 8u;
    uint8_t* raw = AllocFrameBytes(stride * 4u);
    auto* hp = reinterpret_cast<uint16_t*>(raw);
    for (uint32_t i = 0; i < 16u; ++i) {
        hp[i * 4u + 0u] = FloatToHalf(2.0f);
        hp[i * 4u + 1u] = FloatToHalf(2.0f);
        hp[i * 4u + 2u] = FloatToHalf(2.0f);
        hp[i * 4u + 3u] = FloatToHalf(1.0f);
    }
    // Inject NaN, +Inf, -Inf, negative
    hp[0] = 0x7E00u; // NaN
    hp[4] = 0x7C00u; // +Inf
    hp[8] = 0xFC00u; // -Inf
    hp[12] = FloatToHalf(-5.0f);
    hdr.planes[0] = {raw, 4, 4, static_cast<uint32_t>(stride)};
    hdr.free_fn = &FreeFrameBytes;
    hdr.total_cpu_bytes = stride * 4u;

    const float peak = EstimateFramePeakScRgb(hdr, TransferFn::Linear, 100.0f);
    EXPECT_TRUE(std::isfinite(peak));
    EXPECT_NEAR(peak, 2.0f, 0.1f);
}

TEST(ColorPipelineTests, UberShaderP010GainMapLut3dTileAtlasAndAnalysisCs) {
    auto gov = CreateMemoryBudgetGovernor();
    auto rhi = CreateD3D11RhiDevice(gov.get());
    ASSERT_NE(rhi, nullptr);
    ASSERT_TRUE(rhi->BeginAsyncInit(nullptr, true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    // 1. P010 (10-bit MSB-aligned YUV 4:2:0) upload & Bicubic + EASU render
    PixelFrame p010{};
    p010.width = 16;
    p010.height = 16;
    p010.format = PixelFormat::P010;
    p010.color.yuv_matrix = YuvMatrix::BT709;
    p010.color.yuv_full_range = true;
    uint8_t* y_buf = AllocFrameBytes(16u * 16u * 2u);
    uint8_t* uv_buf = AllocFrameBytes(8u * 8u * 4u);
    auto* y16 = reinterpret_cast<uint16_t*>(y_buf);
    auto* uv16 = reinterpret_cast<uint16_t*>(uv_buf);
    for (size_t i = 0; i < 256u; ++i) y16[i] = static_cast<uint16_t>(512u << 6u); // mid-gray Y
    for (size_t i = 0; i < 128u; ++i) uv16[i] = static_cast<uint16_t>(512u << 6u); // neutral UV
    p010.planes[0] = {y_buf, 16, 16, 32};
    p010.planes[1] = {uv_buf, 8, 8, 32};
    p010.free_fn = &FreeFrameBytes;
    p010.total_cpu_bytes = 512u + 256u;

    RhiTextureHandle h_p010 = rhi->UploadPixelFrame(p010, false);
    ASSERT_NE(h_p010, kInvalidTexture);

    UberCanvasUniforms u{};
    u.viewport_size[0] = 32.0f; u.viewport_size[1] = 32.0f;
    u.image_size[0] = 16.0f;    u.image_size[1] = 16.0f;
    u.zoom_scale = 2.0f;
    u.input_pix_fmt = static_cast<uint32_t>(PixelFormat::P010);
    u.yuv_matrix = PackYuvMatrixUniform(YuvMatrix::BT709, true);
    u.filter_mode = static_cast<uint32_t>(SampleFilterMode::Fsr1Easu);
    std::vector<uint8_t> out_px(32u * 32u * 4u, 0u);
    ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(32, 32, h_p010, kInvalidTexture, kInvalidTexture, nullptr, u, out_px.data()));
    const size_t mid = (16u * 32u + 16u) * 4u;
    EXPECT_NEAR(out_px[mid + 0], 128, 8);
    EXPECT_NEAR(out_px[mid + 1], 128, 8);
    EXPECT_NEAR(out_px[mid + 2], 128, 8);

    // 2. Mismatched GainMap dimensions + gamma < 0.001 clamp + NaN/Inf RGBA16F sanitization
    PixelFrame gm_frame = MakeOwnedBgraFrame(16, 16, 128, 128, 128, 255);
    gm_frame.gain_map = std::make_unique<GainMapData>();
    gm_frame.gain_map->width = 4;  // Mismatched 4x4 vs 16x16 base!
    gm_frame.gain_map->height = 4;
    gm_frame.gain_map->stride = 4;
    gm_frame.gain_map->channels = 1;
    gm_frame.gain_map->gain_map_min[0] = 0.0f; gm_frame.gain_map->gain_map_min[1] = 0.0f; gm_frame.gain_map->gain_map_min[2] = 0.0f;
    gm_frame.gain_map->gain_map_max[0] = 1.0f; gm_frame.gain_map->gain_map_max[1] = 1.0f; gm_frame.gain_map->gain_map_max[2] = 1.0f;
    gm_frame.gain_map->gamma[0] = 0.0f; gm_frame.gain_map->gamma[1] = -2.0f; gm_frame.gain_map->gamma[2] = 0.0001f; // Clamped to >= 0.001
    gm_frame.gain_map->pixels = AllocFrameBytes(16u);
    std::memset(gm_frame.gain_map->pixels, 255, 16u);
    gm_frame.gain_map->byte_size = 16u;

    RhiTextureHandle h_gm = rhi->UploadPixelFrame(gm_frame, false);
    ASSERT_NE(h_gm, kInvalidTexture);
    u.input_pix_fmt = static_cast<uint32_t>(PixelFormat::BGRA8);
    u.filter_mode = static_cast<uint32_t>(SampleFilterMode::Bicubic);
    u.flags = UBER_FLAG_HAS_GAIN_MAP | UBER_FLAG_HDR_CONTENT | UBER_FLAG_APPLY_TONEMAP;
    u.gain_map_weight = 1.0f;
    u.transfer_fn = static_cast<uint32_t>(TransferFn::SRGB);
    u.display_peak_scrgb = 1.0f;
    SolveToneMapSpline(160.0f, 80.0f, 80.0f, 1.0f, 0.0f, 0.18f, 0.75f, 0u, u.tone_map_params);
    ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(32, 32, h_gm, kInvalidTexture, kInvalidTexture, nullptr, u, out_px.data()));
    EXPECT_GT(out_px[mid + 0], 140); // Boosted by GainMap & safely tone-mapped

    // 3. 3D LUT + ImageAnalysisCS (256-bucket histogram + coarse/fine gamut overflow)
    auto pipe = CreateLcmsColorPipeline();
    ColorMeta rec2020{};
    rec2020.primaries = ColorPrimaries::Rec2020;
    rec2020.transfer = TransferFn::SRGB;
    DisplayColorProfile disp{};
    ColorTransformConfig cfg{};
    cfg.soft_proof_enabled = true;
    cfg.gamut_warning_enabled = true;
    const auto& lut = pipe->AcquireLut3D(rec2020, disp, cfg);
    RhiTextureHandle h_lut = rhi->CreateOrUpdateLut3D(lut.dim, lut.rgba16f_data.data());
    ASSERT_NE(h_lut, kInvalidTexture);

    PixelFrame green_frame = MakeOwnedBgraFrame(16, 16, 0, 255, 0, 255);
    RhiTextureHandle h_green = rhi->UploadPixelFrame(green_frame, false);
    ASSERT_NE(h_green, kInvalidTexture);

    const ImageAnalysisResult analysis = rhi->RunImageAnalysis(h_green, h_lut, true);
    EXPECT_TRUE(analysis.succeeded);
    EXPECT_EQ(analysis.total_pixels, 256u);
    EXPECT_EQ(analysis.hist_g[255], 256u);
    EXPECT_GT(analysis.gamut_coarse_oob_pixels, 0u);
    EXPECT_TRUE(analysis.ran_fine_pass);
    EXPECT_GT(analysis.gamut_fine_oob_pixels, 0u);

    // 4. TileAtlas + 9-level TileIndirectionLUT parent fallback
    auto pyr = CreateMipPyramid();
    pyr->Reset(1024, 1024, 1);
    PixelFrame tile_lod1 = MakeOwnedBgraFrame(512, 512, 220, 40, 60, 255);
    TileKey parent_key{0, 0, 1};
    TileAtlasSlot slot = rhi->UploadTileToAtlas(tile_lod1, parent_key);
    ASSERT_TRUE(slot.valid);
    pyr->MarkTileGpuResident(parent_key, 1, slot);
    TileIndirectionView tview = rhi->UpdateTileIndirection(1024, 1024, 1, *pyr);
    ASSERT_NE(tview.tile_atlas_tex, kInvalidTexture);
    ASSERT_NE(tview.indirection_lut_tex, kInvalidTexture);

    UberCanvasUniforms tu{};
    tu.viewport_size[0] = 64.0f; tu.viewport_size[1] = 64.0f;
    tu.image_size[0] = 1024.0f;  tu.image_size[1] = 1024.0f; // Logical 1024x1024 vs 16x16 base tex!
    tu.zoom_scale = 1.0f;
    tu.input_pix_fmt = static_cast<uint32_t>(PixelFormat::BGRA8);
    tu.flags = UBER_FLAG_USE_TILE_ATLAS;
    std::vector<uint8_t> tile_out(64u * 64u * 4u, 0u);
    ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(64, 64, h_green, kInvalidTexture, kInvalidTexture, &tview, tu, tile_out.data()));
    const size_t tmid = (32u * 64u + 32u) * 4u;
    EXPECT_GT(tile_out[tmid + 0], 180); // Red from LOD1 TileAtlas overrides green base texture!
    EXPECT_LT(tile_out[tmid + 1], 80);

    rhi->EvictTileSlot(slot);
    rhi->ReleaseTexture(h_green);
    rhi->ReleaseTexture(h_lut);
    rhi->ReleaseTexture(h_gm);
    rhi->ReleaseTexture(h_p010);
}

TEST(ColorPipelineTests, WinVmemBoundedHotSlotReuseAndDrain) {
    ResetHotVmemForTesting();

    // 1. 4 MiB allocation -> free -> re-alloc must hit hot slot with 0 extra OS commit
    constexpr size_t kFourMiB = 4u * 1024u * 1024u;
    void* p1 = AllocHotVmemBytes(kFourMiB);
    ASSERT_NE(p1, nullptr);
    std::memset(p1, 0x5A, 4096u);
    FreeHotVmemBytes(p1);

    HotVmemStats st = GetHotVmemStats();
    EXPECT_EQ(st.cached_slot_count, 1u);
    EXPECT_GE(st.cached_bytes, kFourMiB);

    void* p2 = AllocHotVmemBytes(kFourMiB);
    ASSERT_NE(p2, nullptr);
    st = GetHotVmemStats();
    EXPECT_EQ(st.hit_count, 1u);
    EXPECT_EQ(st.cached_slot_count, 0u);
    FreeHotVmemBytes(p2);

    // 2. Idle TTL expiration (> 2000ms) must MEM_RELEASE immediately
    TrimExpiredHotVmemSlots(SteadyClockMs() + 5000u, 2000u);
    st = GetHotVmemStats();
    EXPECT_EQ(st.cached_slot_count, 0u);
    EXPECT_EQ(st.cached_bytes, 0u);
    EXPECT_GE(st.release_count, 1u);

    // 3. Oversized (> 96 MiB) allocation must bypass hot slots & release immediately on free
    constexpr size_t kOversize = 100u * 1024u * 1024u;
    void* p_big = AllocHotVmemBytes(kOversize);
    ASSERT_NE(p_big, nullptr);
    FreeHotVmemBytes(p_big);
    st = GetHotVmemStats();
    EXPECT_EQ(st.cached_slot_count, 0u);
    EXPECT_EQ(st.cached_bytes, 0u);

    // 4. MemoryBudgetGovernor standby trim must drain hot slots via PressureTrimmer
    auto gov = CreateMemoryBudgetGovernor();
    gov->RegisterPressureTrimmer(&TrimWin32HotVmemSlots, nullptr);
    void* p3 = AllocHotVmemBytes(kFourMiB);
    ASSERT_NE(p3, nullptr);
    FreeHotVmemBytes(p3);
    EXPECT_EQ(GetHotVmemStats().cached_slot_count, 1u);
    gov->TrimAllForStandby();
    EXPECT_EQ(GetHotVmemStats().cached_slot_count, 0u);
    EXPECT_EQ(GetHotVmemStats().cached_bytes, 0u);
}

TEST(ColorPipelineTests, FourClassHdrRoutingAndScRgbSwapChainToggle) {
    ColorTransformConfig cfg{};
    cfg.tone_map_algo = ToneMapAlgo::Spline;

    // 1. AbsolutePhotometric on SDR display -> 203 nits target peak (203/80 scRGB)
    DisplayColorProfile sdr_disp{};
    sdr_disp.is_hdr_active = false;
    sdr_disp.sdr_white_nits = 80.0f;
    sdr_disp.max_luminance_nits = 80.0f;
    auto r_abs_sdr = ComputeHdrRouting(HdrContentKind::AbsolutePhotometric, 12.5f, 1000.0f, nullptr, sdr_disp, cfg);
    EXPECT_FALSE(r_abs_sdr.hdr_output_active);
    EXPECT_TRUE(r_abs_sdr.apply_tonemap);
    EXPECT_NEAR(r_abs_sdr.display_peak_scrgb, 203.0f / 80.0f, 1e-4f);

    // 2. RelativeSceneLinear <= 1.05 on HDR display -> scaled by sdr_white/80, no tonemap
    DisplayColorProfile hdr_disp{};
    hdr_disp.is_hdr_active = true;
    hdr_disp.sdr_white_nits = 240.0f;
    hdr_disp.max_luminance_nits = 1000.0f;
    auto r_rel_sdr = ComputeHdrRouting(HdrContentKind::RelativeSceneLinear, 1.02f, 0.0f, nullptr, hdr_disp, cfg);
    EXPECT_TRUE(r_rel_sdr.hdr_output_active);
    EXPECT_FALSE(r_rel_sdr.apply_tonemap);
    EXPECT_NEAR(r_rel_sdr.exposure_gain, 240.0f / 80.0f, 1e-4f);

    // 3. RelativeSceneLinear > 1.05 on HDR display -> HDR path, exposure_gain = 1.0
    auto r_rel_hdr = ComputeHdrRouting(HdrContentKind::RelativeSceneLinear, 5.0f, 0.0f, nullptr, hdr_disp, cfg);
    EXPECT_TRUE(r_rel_hdr.apply_tonemap);
    EXPECT_FLOAT_EQ(r_rel_hdr.exposure_gain, 1.0f);

    // 4. UltraHdrPending on SDR display (headroom <= 0.01) -> GainMap skipped (weight == 0)
    GainMapData gm{};
    auto r_gm_sdr = ComputeHdrRouting(HdrContentKind::UltraHdrPending, 1.0f, 0.0f, &gm, sdr_disp, cfg);
    EXPECT_FLOAT_EQ(r_gm_sdr.gain_map_weight, 0.0f);
    EXPECT_FLOAT_EQ(r_gm_sdr.display_peak_scrgb, 1.0f);

    // 5. Dynamic SwapChain 8-bit BGRA8 <-> 16-bit FP16 scRGB (G10_NONE_P709) toggle on real HWND
    WindowCreateDesc wdesc{};
    wdesc.width = 64; wdesc.height = 64;
    WindowCallbacks cb{};
    auto win = CreateWin32Window(wdesc, cb);
    ASSERT_NE(win, nullptr);
    auto rhi = CreateD3D11RhiDevice(nullptr);
    ASSERT_TRUE(rhi->BeginAsyncInit(win->NativeHandle(), true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    rhi->ResizeWindow(win->NativeHandle(), 64, 64, false);
    EXPECT_FALSE(rhi->IsSwapChainHdrScRgb(win->NativeHandle()));

    rhi->ResizeWindow(win->NativeHandle(), 64, 64, true);
    EXPECT_TRUE(rhi->IsSwapChainHdrScRgb(win->NativeHandle()));

    rhi->ResizeWindow(win->NativeHandle(), 64, 64, false);
    EXPECT_FALSE(rhi->IsSwapChainHdrScRgb(win->NativeHandle()));
    win->Close();
}

TEST(ColorPipelineTests, Rgba32fUploadAndLinearRender) {
    auto rhi = CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);
    ASSERT_TRUE(rhi->BeginAsyncInit(nullptr, true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    PixelFrame f32{};
    f32.width = 16; f32.height = 16;
    f32.source_width = 16; f32.source_height = 16;
    f32.format = PixelFormat::RGBA32F;
    f32.color.transfer = TransferFn::Linear;
    f32.color.nominal_bits = 32;
    const size_t bytes = 16u * 16u * 16u;
    uint8_t* buf = AllocFrameBytes(bytes);
    ASSERT_NE(buf, nullptr);
    auto* fp = reinterpret_cast<float*>(buf);
    for (size_t i = 0; i < 256u; ++i) {
        fp[i * 4u + 0u] = 0.5f;  // R linear -> ~188 sRGB
        fp[i * 4u + 1u] = 0.1f;  // G linear -> ~89 sRGB
        fp[i * 4u + 2u] = 0.02f; // B linear -> ~38 sRGB
        fp[i * 4u + 3u] = 1.0f;
    }
    f32.planes[0] = {buf, 16, 16, 16u * 16u};
    f32.free_fn = &FreeFrameBytes;
    f32.total_cpu_bytes = bytes;

    const RhiTextureHandle h = rhi->UploadPixelFrame(f32, false);
    ASSERT_NE(h, kInvalidTexture);

    UberCanvasUniforms u{};
    u.viewport_size[0] = 16.0f; u.viewport_size[1] = 16.0f;
    u.image_size[0] = 16.0f;    u.image_size[1] = 16.0f;
    u.zoom_scale = 1.0f;
    u.input_pix_fmt = static_cast<uint32_t>(PixelFormat::RGBA32F);
    u.transfer_fn = static_cast<uint32_t>(TransferFn::Linear);
    u.display_peak_scrgb = 1.0f;
    std::vector<uint8_t> out(16u * 16u * 4u, 0u);
    ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(16, 16, h, kInvalidTexture, kInvalidTexture, nullptr, u, out.data()));
    const size_t mid = (8u * 16u + 8u) * 4u;
    EXPECT_GT(out[mid + 0], 170);
    EXPECT_LT(out[mid + 2], 60);
    EXPECT_EQ(out[mid + 3], 255);
    rhi->ReleaseTexture(h);
}

TEST(ColorPipelineTests, DualTrackHdrSdrPhotometricGroundTruth) {
    // 1. SDR monitor reporting 270 nits EDID MaxLuminance + 80 nits SDR white (real-machine case).
    DisplayColorProfile sdr_disp{};
    sdr_disp.is_hdr_active = false;
    sdr_disp.max_luminance_nits = 270.0f;
    sdr_disp.sdr_white_nits = 80.0f;

    ColorTransformConfig ccfg{};
    ccfg.cms_enabled = true;
    ccfg.tone_map_algo = ToneMapAlgo::Spline;

    // PQ 1000-nit content on SDR monitor must tone-map to BT.2408 203 nits (NOT 270 nits!).
    const auto pq_sdr = ComputeHdrRouting(
        HdrContentKind::AbsolutePhotometric, 12.5f, 1000.0f, nullptr, sdr_disp, ccfg);
    EXPECT_FALSE(pq_sdr.hdr_output_active);
    EXPECT_TRUE(pq_sdr.apply_tonemap);
    EXPECT_NEAR(pq_sdr.display_peak_scrgb, 203.0f / 80.0f, 1e-4f);

    float tm[16]{};
    const float target_disp_nits = pq_sdr.display_peak_scrgb * 80.0f;
    SolveToneMapSpline(pq_sdr.content_peak_scrgb * 80.0f, target_disp_nits, 80.0f,
                       1.0f, 0.0f, 0.85f, 0.5f, 0u, tm);

    auto eval_spline_srgb255 = [&](float l_scrgb) -> float {
        const float cp = tm[0], dp = tm[1], src_piv = tm[2], dst_piv = tm[3];
        const float pa = tm[4], pb = tm[5], qa = tm[6], qb = tm[7], qc = tm[8];
        float mapped = l_scrgb;
        if (cp > dp + 1e-5f) {
            const float x = LinearScRgbToPq(l_scrgb) - src_piv;
            float tpq = dst_piv;
            if (x > 0.0f) {
                const float cx = std::min(x, LinearScRgbToPq(cp) - src_piv);
                tpq = ((qa * cx + qb) * cx + qc) * cx + dst_piv;
            } else {
                const float cx = std::max(x, -src_piv);
                tpq = (pa * cx + pb) * cx + dst_piv;
            }
            mapped = PqToLinearScRgb(std::clamp(tpq, 0.0f, LinearScRgbToPq(dp)));
        }
        return LinearToSrgb(mapped / pq_sdr.display_peak_scrgb) * 255.0f;
    };

    // Verify libplacebo pl_tone_map_spline dynamic knee (src_pivot != dst_pivot, Pa != 0)
    // and strictly monotonic highlight separation across 10..1000 nits on SDR 203 nits.
    EXPECT_NE(tm[2], tm[3]);
    EXPECT_NE(tm[4], 0.0f);
    const float s10   = eval_spline_srgb255(10.0f / 80.0f);
    const float s20   = eval_spline_srgb255(20.0f / 80.0f);
    const float s100  = eval_spline_srgb255(100.0f / 80.0f);
    const float s203  = eval_spline_srgb255(203.0f / 80.0f);
    const float s400  = eval_spline_srgb255(400.0f / 80.0f);
    const float s600  = eval_spline_srgb255(600.0f / 80.0f);
    const float s1000 = eval_spline_srgb255(1000.0f / 80.0f);
    EXPECT_LT(s10, s20);
    EXPECT_LT(s20, s100);
    EXPECT_LT(s100, s203);
    EXPECT_LT(s203, s400);
    EXPECT_LT(s400, s600);
    EXPECT_LT(s600, s1000);
    EXPECT_GT(s1000 - s400, 15.0f); // Highlights retain rich headroom, never flat-clipped
    EXPECT_LT(s400, 235.0f);

    // 2. Scene-linear EXR (peak = 10.0 scRGB = 800 nits) on SDR monitor MUST activate tone-mapping to 203 nits.
    const auto exr_sdr = ComputeHdrRouting(
        HdrContentKind::RelativeSceneLinear, 10.0f, 800.0f, nullptr, sdr_disp, ccfg);
    EXPECT_TRUE(exr_sdr.apply_tonemap);
    EXPECT_NEAR(exr_sdr.display_peak_scrgb, 203.0f / 80.0f, 1e-4f);
    SolveToneMapSpline(exr_sdr.content_peak_scrgb * 80.0f, exr_sdr.display_peak_scrgb * 80.0f, 80.0f,
                       1.0f, 0.0f, 0.85f, 0.5f, 0u, tm);
    EXPECT_GT(eval_spline_srgb255(0.18f), 50.0f);
    EXPECT_LT(eval_spline_srgb255(0.18f), eval_spline_srgb255(0.50f));
    EXPECT_LT(eval_spline_srgb255(0.50f), eval_spline_srgb255(1.00f));

    // 3. HDR scRGB monitor (1000 nits peak, 200 nits SDR white): PQ & HDR EXR keep exposure_gain = 1.0 (1.0 = 80 nits).
    DisplayColorProfile hdr_disp{};
    hdr_disp.is_hdr_active = true;
    hdr_disp.max_luminance_nits = 1000.0f;
    hdr_disp.sdr_white_nits = 200.0f;
    const auto pq_hdr = ComputeHdrRouting(
        HdrContentKind::AbsolutePhotometric, 12.5f, 1000.0f, nullptr, hdr_disp, ccfg);
    EXPECT_TRUE(pq_hdr.hdr_output_active);
    EXPECT_FLOAT_EQ(pq_hdr.exposure_gain, 1.0f);
    EXPECT_NEAR(pq_hdr.display_peak_scrgb, 1000.0f / 80.0f, 1e-4f);

    const auto exr_hdr = ComputeHdrRouting(
        HdrContentKind::RelativeSceneLinear, 10.0f, 800.0f, nullptr, hdr_disp, ccfg);
    EXPECT_TRUE(exr_hdr.hdr_output_active);
    EXPECT_FLOAT_EQ(exr_hdr.exposure_gain, 1.0f);
    EXPECT_TRUE(exr_hdr.apply_tonemap);
}

TEST(ColorPipelineTests, Batch1RealFilesDecodePeakAndGpuReadback) {
#ifdef QV_TEST_IMG_DIR
    const std::string root = QV_TEST_IMG_DIR;
    auto platform = CreateWin32Platform();
    ASSERT_NE(platform, nullptr);
    auto codecs = CreateDefaultCodecRegistry();
    ASSERT_NE(codecs, nullptr);
    auto gov = CreateMemoryBudgetGovernor();
    auto rhi = CreateD3D11RhiDevice(gov.get());
    ASSERT_NE(rhi, nullptr);
    ASSERT_TRUE(rhi->BeginAsyncInit(nullptr, true));
    ASSERT_TRUE(WaitForGpuReady(*rhi));

    auto run_file = [&](const std::string& rel_utf8, bool prefer_hdr_fp16, bool allow_yuv,
                        bool render_sdr_check) {
        const std::string full = root + "/" + rel_utf8;
        auto src = platform->OpenByteSource(full, true);
        if (!src) {
            std::printf("[Batch1] SKIP missing: %s\n", rel_utf8.c_str());
            return;
        }
        const size_t dot = full.find_last_of('.');
        const std::string ext = (dot != std::string::npos) ? full.substr(dot) : "";

        DecodeRequest req{};
        req.prefer_hdr_fp16 = prefer_hdr_fp16;
        req.allow_yuv_output = allow_yuv;

        const auto t0 = std::chrono::steady_clock::now();
        auto dec = codecs->DecodeAuto(*src, ext, req);
        const auto t1 = std::chrono::steady_clock::now();
        ASSERT_TRUE(dec.has_value()) << full;

        auto& f = *dec;
        const float peak = EstimateFramePeakScRgb(f, f.color.transfer, 99.9f);
        const auto t2 = std::chrono::steady_clock::now();
        const double dec_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double scan_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        std::printf("[Batch1] %s | %ux%u fmt=%u tf=%u prim=%u | dec=%.1fms scan=%.1fms total=%.1fms peak=%.3f scRGB (%.0f nits)\n",
                    rel_utf8.c_str(), f.width, f.height,
                    static_cast<unsigned>(f.format), static_cast<unsigned>(f.color.transfer),
                    static_cast<unsigned>(f.color.primaries),
                    dec_ms, scan_ms, dec_ms + scan_ms, peak, peak * 80.0f);

        if (render_sdr_check) {
            DisplayColorProfile sdr_disp{};
            sdr_disp.is_hdr_active = false;
            sdr_disp.sdr_white_nits = 80.0f;
            sdr_disp.max_luminance_nits = 80.0f;
            ColorTransformConfig ccfg{};
            ccfg.tone_map_algo = ToneMapAlgo::Spline;

            const HdrContentKind kind = (f.color.transfer == TransferFn::PQ || f.color.transfer == TransferFn::HLG)
                                            ? HdrContentKind::AbsolutePhotometric
                                            : HdrContentKind::RelativeSceneLinear;
            const float hint = (f.color.max_cll_nits > 0.0f) ? f.color.max_cll_nits
                                                             : std::max(peak * 80.0f, 1000.0f);
            const auto routing = ComputeHdrRouting(kind, peak, hint, nullptr, sdr_disp, ccfg);
            EXPECT_TRUE(routing.apply_tonemap) << rel_utf8;
            EXPECT_EQ(routing.effective_algo, ToneMapAlgo::Spline) << rel_utf8;
            EXPECT_GT(peak, 2.6f) << rel_utf8;

            RhiTextureHandle tex = rhi->UploadPixelFrame(f, false);
            ASSERT_NE(tex, kInvalidTexture) << rel_utf8;

            const uint32_t rw = 256u, rh = 144u;
            UberCanvasUniforms u{};
            u.viewport_size[0] = static_cast<float>(rw);
            u.viewport_size[1] = static_cast<float>(rh);
            u.image_size[0] = static_cast<float>(f.width);
            u.image_size[1] = static_cast<float>(f.height);
            u.zoom_scale = std::min(static_cast<float>(rw) / f.width, static_cast<float>(rh) / f.height);
            u.input_pix_fmt = static_cast<uint32_t>(f.format);
            u.yuv_matrix = PackYuvMatrixUniform(f.color.yuv_matrix, f.color.yuv_full_range);
            u.transfer_fn = static_cast<uint32_t>(f.color.transfer);
            u.exposure_gain = routing.exposure_gain;
            u.paper_white_scrgb = routing.paper_white_scrgb;
            u.display_peak_scrgb = routing.display_peak_scrgb;
            u.flags = UBER_FLAG_HDR_CONTENT | UBER_FLAG_APPLY_TONEMAP;
            if (f.color.primaries != ColorPrimaries::Unknown && f.color.primaries != ColorPrimaries::SRGB) {
                const auto m = MultiplyColorMatrices(GetXyzToRgbMatrix(ColorPrimaries::SRGB),
                                                     GetRgbToXyzMatrix(f.color.primaries));
                u.color_matrix[0] = m.m[0][0]; u.color_matrix[1] = m.m[0][1]; u.color_matrix[2] = m.m[0][2];
                u.color_matrix[4] = m.m[1][0]; u.color_matrix[5] = m.m[1][1]; u.color_matrix[6] = m.m[1][2];
                u.color_matrix[8] = m.m[2][0]; u.color_matrix[9] = m.m[2][1]; u.color_matrix[10] = m.m[2][2];
            }
            const float target_disp_nits = std::max(1.0f, routing.display_peak_scrgb * 80.0f);
            const float cont_peak_nits = std::max(target_disp_nits, routing.content_peak_scrgb * 80.0f);
            SolveToneMapSpline(cont_peak_nits, target_disp_nits, 80.0f, routing.exposure_clamped,
                               0.0f, ccfg.desat_threshold, ccfg.desat_strength,
                               static_cast<uint32_t>(routing.effective_algo), u.tone_map_params);

            std::vector<uint8_t> rgba(static_cast<size_t>(rw) * rh * 4u, 0u);
            ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(
                rw, rh, tex, kInvalidTexture, kInvalidTexture, nullptr, u, rgba.data())) << rel_utf8;
            rhi->ReleaseTexture(tex);

            // Compute non-clipped highlight statistics across the rendered frame.
            uint32_t white_clipped = 0, mid_bright = 0;
            uint8_t max_l = 0, min_l = 255;
            for (size_t i = 0; i < static_cast<size_t>(rw) * rh; ++i) {
                const uint8_t r = rgba[i * 4u + 0u];
                const uint8_t g = rgba[i * 4u + 1u];
                const uint8_t b = rgba[i * 4u + 2u];
                const uint8_t l = static_cast<uint8_t>((r * 54u + g * 183u + b * 19u) >> 8u);
                if (l > max_l) max_l = l;
                if (l < min_l) min_l = l;
                if (r >= 253u && g >= 253u && b >= 253u) white_clipped++;
                if (l >= 140u && l <= 245u) mid_bright++;
            }
            const float clip_pct = 100.0f * static_cast<float>(white_clipped) / static_cast<float>(rw * rh);
            std::printf("[Batch1-GPU] %s | luma=[%u..%u] midBrightPx=%u whiteClip=%.2f%%\n",
                        rel_utf8.c_str(), min_l, max_l, mid_bright, clip_pct);
            EXPECT_LT(clip_pct, 15.0f) << rel_utf8 << " highlights blown out to white!";
            EXPECT_GT(mid_bright, 500u) << rel_utf8 << " missing mid/highlight tonal gradation!";
        }
    };

    run_file("Hdr/bug/Winter-HDR/1.png", true, false, false);
    run_file("格式测试/sample_5184×3456 (2).hdr", true, false, false);
    run_file("Hdr/test/PQ_10_to_1000nits.avif", true, true, true);
    run_file("Hdr/test/sunrise-PQ-CICP.avif", true, true, true);
    run_file("Hdr/test/sunrise-PQ.jxl", true, false, true);
#endif
}

} // namespace
