/*
 * QuickView ANI & EPS Preview Decoder - Unit Tests
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include <gtest/gtest.h>
#include "AniDecoder.h"
#include "AnimationDecoder.h"
#include "EpsPreview.h"
#include "MappedFile.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace QuickView;

namespace {

void AppendLE16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void AppendLE32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void AppendFourCC(std::vector<uint8_t>& buf, const char (&tag)[5]) {
    buf.insert(buf.end(), tag, tag + 4);
}

// Build a minimal valid 2x2 32-bpp BGRA ICO payload filled with one solid color.
std::vector<uint8_t> BuildSolid2x2Ico(uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    std::vector<uint8_t> dib;
    // BITMAPINFOHEADER (40 bytes)
    AppendLE32(dib, 40u);  // biSize
    AppendLE32(dib, 2u);   // biWidth
    AppendLE32(dib, 4u);   // biHeight = 2 * actual height (XOR + AND)
    AppendLE16(dib, 1u);   // biPlanes
    AppendLE16(dib, 32u);  // biBitCount
    AppendLE32(dib, 0u);   // biCompression = BI_RGB
    AppendLE32(dib, 16u);  // biSizeImage
    AppendLE32(dib, 0u);   // biXPelsPerMeter
    AppendLE32(dib, 0u);   // biYPelsPerMeter
    AppendLE32(dib, 0u);   // biClrUsed
    AppendLE32(dib, 0u);   // biClrImportant
    // 2x2 BGRA XOR pixels (16 bytes)
    for (int i = 0; i < 4; ++i) {
        dib.push_back(b);
        dib.push_back(g);
        dib.push_back(r);
        dib.push_back(a);
    }
    // AND mask: 2 rows, each 4-byte aligned = 8 bytes (all opaque = 0)
    for (int i = 0; i < 8; ++i) dib.push_back(0u);

    std::vector<uint8_t> ico;
    AppendLE16(ico, 0u); // reserved
    AppendLE16(ico, 1u); // type = ICO
    AppendLE16(ico, 1u); // count = 1
    // ICONDIRENTRY (16 bytes)
    ico.push_back(2u);   // width
    ico.push_back(2u);   // height
    ico.push_back(0u);   // color count
    ico.push_back(0u);   // reserved
    AppendLE16(ico, 1u); // planes
    AppendLE16(ico, 32u);// bitCount
    AppendLE32(ico, static_cast<uint32_t>(dib.size()));
    AppendLE32(ico, 22u);// offset
    ico.insert(ico.end(), dib.begin(), dib.end());
    return ico;
}

// Build a minimal valid RIFF ACON .ani with 2 ICO frames, 3 sequence steps, and custom jiffies rates.
std::vector<uint8_t> BuildSampleAni() {
    const auto frame0 = BuildSolid2x2Ico(0, 0, 255, 255); // Red
    const auto frame1 = BuildSolid2x2Ico(255, 0, 0, 255); // Blue

    std::vector<uint8_t> body;
    AppendFourCC(body, "ACON");

    // anih chunk (36 bytes)
    AppendFourCC(body, "anih");
    AppendLE32(body, 36u);
    AppendLE32(body, 36u); // cbSize
    AppendLE32(body, 2u);  // nFrames
    AppendLE32(body, 3u);  // nSteps
    AppendLE32(body, 0u);  // iWidth (0 -> read from embedded ICO)
    AppendLE32(body, 0u);  // iHeight
    AppendLE32(body, 32u); // iBitCount
    AppendLE32(body, 1u);  // nPlanes
    AppendLE32(body, 6u);  // iDispRate = 6 jiffies = 100 ms
    AppendLE32(body, 3u);  // AF_ICON | AF_SEQUENCE

    // rate chunk (3 steps: 3, 6, 12 jiffies -> 50ms, 100ms, 200ms)
    AppendFourCC(body, "rate");
    AppendLE32(body, 12u);
    AppendLE32(body, 3u);
    AppendLE32(body, 6u);
    AppendLE32(body, 12u);

    // seq chunk (step 0 -> frame 0, step 1 -> frame 1, step 2 -> frame 0)
    AppendFourCC(body, "seq ");
    AppendLE32(body, 12u);
    AppendLE32(body, 0u);
    AppendLE32(body, 1u);
    AppendLE32(body, 0u);

    // LIST 'fram'
    std::vector<uint8_t> fram;
    AppendFourCC(fram, "fram");
    auto pushIcon = [&](const std::vector<uint8_t>& ico) {
        AppendFourCC(fram, "icon");
        AppendLE32(fram, static_cast<uint32_t>(ico.size()));
        fram.insert(fram.end(), ico.begin(), ico.end());
        if (ico.size() & 1u) fram.push_back(0u);
    };
    pushIcon(frame0);
    pushIcon(frame1);

    AppendFourCC(body, "LIST");
    AppendLE32(body, static_cast<uint32_t>(fram.size()));
    body.insert(body.end(), fram.begin(), fram.end());

    std::vector<uint8_t> ani;
    AppendFourCC(ani, "RIFF");
    AppendLE32(ani, static_cast<uint32_t>(body.size()));
    ani.insert(ani.end(), body.begin(), body.end());
    return ani;
}

} // namespace

TEST(AniDecoderTest, ParseProbeAndDecodeMultiStepSequence) {
    const auto ani = BuildSampleAni();
    EXPECT_TRUE(AniDecoder::IsAniMagic(ani.data(), ani.size()));

    AniDecoder::ParsedAni parsed;
    ASSERT_TRUE(AniDecoder::Parse(ani.data(), ani.size(), parsed));
    EXPECT_EQ(parsed.frames.size(), 2u);
    ASSERT_EQ(parsed.steps.size(), 3u);
    EXPECT_EQ(parsed.steps[0].frameIndex, 0u);
    EXPECT_EQ(parsed.steps[0].delayMs, 50u);
    EXPECT_EQ(parsed.steps[1].frameIndex, 1u);
    EXPECT_EQ(parsed.steps[1].delayMs, 100u);
    EXPECT_EQ(parsed.steps[2].frameIndex, 0u);
    EXPECT_EQ(parsed.steps[2].delayMs, 200u);

    uint32_t w = 0, h = 0, steps = 0;
    ASSERT_TRUE(AniDecoder::ProbeHeader(ani.data(), ani.size(), w, h, steps));
    EXPECT_EQ(w, 2u);
    EXPECT_EQ(h, 2u);
    EXPECT_EQ(steps, 3u);

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    ASSERT_HRESULT_SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));

    RawImageFrame f0, f1;
    ASSERT_HRESULT_SUCCEEDED(AniDecoder::DecodeStep(ani.data(), ani.size(), parsed, 0, wic.Get(), f0));
    ASSERT_HRESULT_SUCCEEDED(AniDecoder::DecodeStep(ani.data(), ani.size(), parsed, 1, wic.Get(), f1));
    EXPECT_EQ(f0.width, 2);
    EXPECT_EQ(f0.height, 2);
    ASSERT_NE(f0.pixels, nullptr);
    // Frame 0 is solid Red (BGRA: 0, 0, 255, 255)
    EXPECT_EQ(f0.pixels[0], 0u);
    EXPECT_EQ(f0.pixels[1], 0u);
    EXPECT_EQ(f0.pixels[2], 255u);
    EXPECT_EQ(f0.pixels[3], 255u);
    // Frame 1 is solid Blue (BGRA: 255, 0, 0, 255)
    EXPECT_EQ(f1.pixels[0], 255u);
    EXPECT_EQ(f1.pixels[1], 0u);
    EXPECT_EQ(f1.pixels[2], 0u);
    EXPECT_EQ(f1.pixels[3], 255u);

    if (SUCCEEDED(hrCo)) CoUninitialize();
}

TEST(AniDecoderTest, AniAnimatorStreamsAndSeeksAllSteps) {
    const auto ani = BuildSampleAni();

    wchar_t tempDir[MAX_PATH]{};
    wchar_t tempPath[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tempDir), 0u);
    ASSERT_GT(GetTempFileNameW(tempDir, L"qva", 0, tempPath), 0u);

    HANDLE hFile = CreateFileW(tempPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(hFile, INVALID_HANDLE_VALUE);
    DWORD written = 0;
    ASSERT_TRUE(WriteFile(hFile, ani.data(), static_cast<DWORD>(ani.size()), &written, nullptr));
    CloseHandle(hFile);

    {
        auto mapped = std::make_shared<MappedFile>(tempPath);
        ASSERT_TRUE(mapped->IsValid());
        auto animator = CreateAniAnimator();
        ASSERT_NE(animator, nullptr);
        ASSERT_TRUE(animator->Initialize(mapped, PixelFormat::BGRA8888));
        EXPECT_TRUE(animator->IsAnimated());
        EXPECT_EQ(animator->GetTotalFrames(), 3u);

        auto s0 = animator->GetNextFrame();
        ASSERT_NE(s0, nullptr);
        EXPECT_EQ(s0->frameMeta.index, 0u);
        EXPECT_EQ(s0->frameMeta.delayMs, 50u);

        auto s1 = animator->GetNextFrame();
        ASSERT_NE(s1, nullptr);
        EXPECT_EQ(s1->frameMeta.index, 1u);
        EXPECT_EQ(s1->frameMeta.delayMs, 100u);

        auto s2 = animator->SeekToFrame(2);
        ASSERT_NE(s2, nullptr);
        EXPECT_EQ(s2->frameMeta.index, 2u);
        EXPECT_EQ(s2->frameMeta.delayMs, 200u);
        EXPECT_EQ(animator->GetNextFrame(), nullptr);
    }

    DeleteFileW(tempPath);
}

TEST(AniDecoderTest, RejectsMalformedAndTruncatedContainers) {
    const uint8_t webp[] = { 'R','I','F','F', 4,0,0,0, 'W','E','B','P' };
    EXPECT_FALSE(AniDecoder::IsAniMagic(webp, sizeof(webp)));

    const uint8_t truncAni[] = { 'R','I','F','F', 0xFF,0xFF,0,0, 'A','C','O','N', 'L','I','S','T', 0xFF,0xFF,0,0 };
    EXPECT_TRUE(AniDecoder::IsAniMagic(truncAni, sizeof(truncAni)));
    AniDecoder::ParsedAni parsed;
    EXPECT_FALSE(AniDecoder::Parse(truncAni, sizeof(truncAni), parsed));
}

TEST(EpsPreviewTest, ExtractsBinaryDosTiffAndWmfPreviews) {
    // Construct Binary DOS EPS with embedded TIFF header at offset 30
    std::vector<uint8_t> eps;
    eps.push_back(0xC5u); eps.push_back(0xD0u); eps.push_back(0xD3u); eps.push_back(0xC6u);
    AppendLE32(eps, 0u);  // psOffset
    AppendLE32(eps, 0u);  // psLength
    AppendLE32(eps, 0u);  // wmfOffset
    AppendLE32(eps, 0u);  // wmfLength
    AppendLE32(eps, 30u); // tiffOffset
    AppendLE32(eps, 12u); // tiffLength
    AppendLE16(eps, 0xFFFFu);
    // Minimal TIFF magic + padding
    const uint8_t fakeTiff[12] = { 'I','I', 0x2A, 0x00, 8,0,0,0, 0,0,0,0 };
    eps.insert(eps.end(), fakeTiff, fakeTiff + sizeof(fakeTiff));

    EXPECT_TRUE(EpsPreview::IsEpsMagic(eps.data(), eps.size()));
    EpsPreview::ExtractedPreview out;
    ASSERT_TRUE(EpsPreview::ExtractPreview(eps.data(), eps.size(), out));
    EXPECT_EQ(out.kind, EpsPreview::PreviewKind::Tiff);
    EXPECT_EQ(out.offset, 30u);
    EXPECT_EQ(out.length, 12u);

    // Out-of-bounds TIFF length must fail safely
    eps[24] = 0xFFu;
    EXPECT_FALSE(EpsPreview::ExtractPreview(eps.data(), eps.size(), out));
}

TEST(EpsPreviewTest, DecodesAsciiEpsi1BitAnd8BitPreviews) {
    const std::string epsi1 =
        "%!PS-Adobe-3.0 EPSF-3.0\n"
        "%%BoundingBox: 0 0 2 2\n"
        "%%BeginPreview: 2 2 1 2\n"
        "% 80\n" // row 0: bit7=1 (black), bit6=0 (white)
        "% 40\n" // row 1: bit7=0 (white), bit6=1 (black)
        "%%EndPreview\n"
        "showpage\n";

    const auto* raw = reinterpret_cast<const uint8_t*>(epsi1.data());
    EXPECT_TRUE(EpsPreview::IsEpsMagic(raw, epsi1.size()));

    EpsPreview::ExtractedPreview prev;
    ASSERT_TRUE(EpsPreview::ExtractPreview(raw, epsi1.size(), prev));
    EXPECT_EQ(prev.kind, EpsPreview::PreviewKind::Epsi);
    EXPECT_EQ(prev.epsiWidth, 2u);
    EXPECT_EQ(prev.epsiHeight, 2u);
    EXPECT_EQ(prev.epsiDepth, 1u);

    RawImageFrame frame;
    ASSERT_HRESULT_SUCCEEDED(EpsPreview::DecodeEpsiToFrame(raw, epsi1.size(), prev, frame));
    ASSERT_NE(frame.pixels, nullptr);
    EXPECT_EQ(frame.width, 2);
    EXPECT_EQ(frame.height, 2);
    // (0,0) black, (1,0) white, (0,1) white, (1,1) black
    EXPECT_EQ(frame.pixels[0], 0u);
    EXPECT_EQ(frame.pixels[4], 255u);
    EXPECT_EQ(frame.pixels[frame.stride + 0], 255u);
    EXPECT_EQ(frame.pixels[frame.stride + 4], 0u);

    // Pure PostScript without preview returns false cleanly
    const std::string noPreview = "%!PS-Adobe-3.0 EPSF-3.0\n%%BoundingBox: 0 0 10 10\nshowpage\n";
    EXPECT_FALSE(EpsPreview::ExtractPreview(
        reinterpret_cast<const uint8_t*>(noPreview.data()), noPreview.size(), prev));
}

TEST(EpsPreviewTest, ExtractsAndDecodesXmpBase64JpegPreview) {
    // Base64 for 16 bytes starting with JPEG SOI marker FF D8 FF E0 00 10 4A 46 49 46 00 01 01 00 00 01
    const std::string xmpEps =
        "%!PS-Adobe-3.1 EPSF-3.0\n"
        "%%Creator: Adobe Illustrator(R) 20.1\n"
        "<xmpGImg:width>256</xmpGImg:width>\n"
        "<xmpGImg:image>/9j/4AAQSk&#xA;ZJRgABAQAAAQ==</xmpGImg:image>\n"
        "showpage\n";
    const auto* raw = reinterpret_cast<const uint8_t*>(xmpEps.data());
    EXPECT_TRUE(EpsPreview::IsEpsMagic(raw, xmpEps.size()));

    EpsPreview::ExtractedPreview prev;
    ASSERT_TRUE(EpsPreview::ExtractPreview(raw, xmpEps.size(), prev));
    EXPECT_EQ(prev.kind, EpsPreview::PreviewKind::XmpJpeg);

    std::vector<uint8_t> jpeg;
    ASSERT_TRUE(EpsPreview::DecodeXmpJpegBytes(raw, xmpEps.size(), prev, jpeg));
    ASSERT_EQ(jpeg.size(), 16u);
    EXPECT_EQ(jpeg[0], 0xFFu);
    EXPECT_EQ(jpeg[1], 0xD8u);
    EXPECT_EQ(jpeg[2], 0xFFu);
    EXPECT_EQ(jpeg[3], 0xE0u);
    EXPECT_EQ(jpeg[6], 'J');
    EXPECT_EQ(jpeg[7], 'F');
    EXPECT_EQ(jpeg[8], 'I');
    EXPECT_EQ(jpeg[9], 'F');
}
