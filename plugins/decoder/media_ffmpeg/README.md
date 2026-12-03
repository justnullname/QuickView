# FFmpeg Media & HEIF Decoder (`com.quickview.decoder.media_ffmpeg`)

High-performance HEIC/HEIF/HIF (and future video preview) decoder plugin for QuickView powered by **libheif** and slim **FFmpeg** (D3D11VA hardware acceleration + AVX2 SIMD software decoding).

## Features
- Works out of the box without Microsoft Store paid HEVC Video Extensions
- Full support for 8-bit/10-bit 4:2:0, 4:2:2 (Sony/Canon `.hif`), monochrome Profile 2, and ICC / PQ / HLG HDR color spaces
- Memory-safe on-demand grid tile decoding (`QVX_DECODER_CAP_TILE_REGION`) for gigapixel HEIC files (e.g. 100MB+ tiled images)
- Shared FFmpeg foundation ready for future `QVX_IFACE_MEDIA_STREAM` video preview support
