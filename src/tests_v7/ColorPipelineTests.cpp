#include <gtest/gtest.h>
#include "qv_codecs/color_math.h"
#include "qv_codecs/color_pipeline.h"
#include "qv_core/memory_governor.h"
#include "qv_core/mip_pyramid.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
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

} // namespace
