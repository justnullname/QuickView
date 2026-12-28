#pragma once
/*
 * QuickView Decoder Plugin Interface ABI (QVX_IFACE_DECODER, Pure C11 / C++23)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// ============================================================================
// qvx_decoder.h - Universal Static / Multi-Page / Vector-ROI Decoder ABI
// ============================================================================
// Design & Safety Contracts:
// 1. Pure C11 ABI: POD structs only, no STL/exceptions/RTTI across DLL boundary.
// 2. Thread-Safety Contract:
//    - If the plugin does NOT set QVX_FLAG_THREAD_SAFE in QVX_PluginHeader::flags,
//      the Host MUST serialize all calls operating on the same QVX_DecoderDoc
//      handle (and maintains a locked 2-slot LRU doc cache).
//    - Plugins SHOULD still keep probe() stateless and safe to call concurrently.
// 3. Memory Ownership Contract:
//    - QVX_DecoderFrame::pixels, icc_data, and gainmap_pixels MUST be
//      allocated via QVX_HostServices::alloc_buffer(host_ctx, size, 64).
//    - Ownership transfers to the Host upon returning QVX_OK; the Host releases
//      all buffers via QVX_HostServices::free_buffer. Plugins MUST NOT return
//      internal heap pointers or static buffers for pixels, icc_data, or gainmap_pixels.
// 4. Canvas & Coordinate Contract:
//    - Document/vector decoders MUST clear/fill opaque page backgrounds according
//      to their active theme before rasterizing transparent pages.
//    - decode_region() norm_rect is strictly [left, top, right, bottom] in
//      normalized [0.0, 1.0] logical page coordinates.
// 5. Decline / Silent Fallback Contract:
//    - Return QVX_E_DECLINED when the plugin intentionally chooses not to handle
//      a file (e.g. user disabled PDF takeover), allowing the Host to fall back
//      silently to built-in decoders without logging an error.
// ============================================================================

#include "qvx_core.h"
#include "qvx_text.h"
#include <stddef.h>

#define QVX_DECODER_INTERFACE_VERSION 0x00030000u // 3.0.0 (incremental tail fields guarded by struct_size)

#ifdef __cplusplus
extern "C" {
#endif

// Opaque opened document / image container handle
typedef void* QVX_DecoderDoc;

// Role determines how extensions integrate with QuickView navigation
typedef enum QVX_DecoderRole {
    QVX_DECODER_ROLE_UNKNOWN  = 0,
    QVX_DECODER_ROLE_IMAGE    = 1, // Included in normal folder browsing playlists (e.g. .heic/.hif)
    QVX_DECODER_ROLE_DOCUMENT = 2  // Direct open / drag-drop / Document-as-Playlist Book Mode only (e.g. .epub/.pdf)
} QVX_DecoderRole;

// Routing priority relative to QuickView's built-in decoders
typedef enum QVX_DecoderPriority {
    QVX_DECODER_PRIORITY_FALLBACK = 0, // Invoked only when built-in / WIC decoding fails
    QVX_DECODER_PRIORITY_OVERRIDE = 1  // Invoked ahead of built-in decoders (silent fallback on QVX_E_DECLINED)
} QVX_DecoderPriority;

// Decoder capability bitmask
typedef enum QVX_DecoderCaps {
    QVX_DECODER_CAP_NONE           = 0,
    QVX_DECODER_CAP_MULTIPAGE      = 1u << 0, // Supports multi-page documents (EPUB, PDF, XPS, etc.)
    QVX_DECODER_CAP_VECTOR_ROI     = 1u << 1, // Supports crisp vector re-rasterization via decode_region()
    QVX_DECODER_CAP_TILE_REGION    = 1u << 2, // Supports tiled/cropped decode via decode_region() (e.g. large HEIC grid)
    QVX_DECODER_CAP_HDR_FP16       = 1u << 3, // Can emit RGBA16F / HDR color metadata
    QVX_DECODER_CAP_HARDWARE_ACCEL = 1u << 4, // Supports GPU/hardware-accelerated decoding
    QVX_DECODER_CAP_TEXT_EXTRACT   = 1u << 5  // Supports structured native text extraction via extract_page_text()
} QVX_DecoderCaps;

// Color primaries (aligned with QuickView PixelColorInfo)
typedef enum QVX_ColorPrimaries {
    QVX_PRIMARIES_UNKNOWN    = 0,
    QVX_PRIMARIES_SRGB       = 1,
    QVX_PRIMARIES_DISPLAY_P3 = 2,
    QVX_PRIMARIES_REC2020    = 3,
    QVX_PRIMARIES_ADOBE_RGB  = 4
} QVX_ColorPrimaries;

// Transfer characteristics
typedef enum QVX_TransferFn {
    QVX_TRANSFER_UNKNOWN = 0,
    QVX_TRANSFER_SRGB    = 1,
    QVX_TRANSFER_LINEAR  = 2,
    QVX_TRANSFER_PQ      = 3,
    QVX_TRANSFER_HLG     = 4
} QVX_TransferFn;

// Lightweight probe result
typedef struct QVX_DecoderProbeInfo {
    uint32_t struct_size;     // sizeof(QVX_DecoderProbeInfo)
    bool     can_decode;      // True if plugin recognizes and can decode this file
    uint32_t page_count;      // 0 if unknown until open_document(), >= 1 if known
    char     format_name[32]; // Short ASCII display format, e.g. "EPUB", "PDF", "HEIC"
} QVX_DecoderProbeInfo;

// Per-page logical dimensions and metadata
typedef struct QVX_DecoderPageInfo {
    uint32_t struct_size;        // sizeof(QVX_DecoderPageInfo)
    uint32_t page_count;         // Total pages in opened document (>= 1)
    uint32_t page_index;         // 0-based page index queried
    float    page_width_dip;     // Logical width in DIPs (96 DPI) or native pixels
    float    page_height_dip;    // Logical height in DIPs (96 DPI) or native pixels
    uint32_t native_width_px;    // Native pixel width (0 if resolution-independent vector)
    uint32_t native_height_px;   // Native pixel height (0 if resolution-independent vector)
    char     format_name[32];    // e.g. "EPUB", "PDF", "XPS", "HEIC"
    char     format_details[96]; // e.g. "EPUB 184 pages (600x848 pt)"
} QVX_DecoderPageInfo;

// Decode request parameters for decode_page()
typedef struct QVX_DecoderDecodeParams {
    uint32_t struct_size;       // sizeof(QVX_DecoderDecodeParams)
    uint32_t target_max_edge;   // Desired max(width, height) in pixels (0 = plugin default / native)
    bool     is_thumbnail;      // True for fast thumbnail pass
    bool     prefer_hdr_fp16;   // True if host display pipeline accepts HDR RGBA16F output
    // --- Incremental v3.3 tail field (check struct_size >= sizeof(QVX_DecoderDecodeParams)) ---
    bool     prefer_yuv_output; // True if host GPU pipeline accepts native multi-plane NV12/P010 directly
} QVX_DecoderDecodeParams;

#define QVX_DECODER_PARAMS_V3_0_SIZE offsetof(QVX_DecoderDecodeParams, prefer_yuv_output)

// Decoded raster frame transferred to Host (pixels & icc_data allocated via host->alloc_buffer)
typedef struct QVX_DecoderFrame {
    uint32_t           struct_size;       // sizeof(QVX_DecoderFrame)
    uint8_t*           pixels;            // 64B-aligned buffer from host->alloc_buffer (Host frees)
    uint32_t           width;             // Decoded pixel width
    uint32_t           height;            // Decoded pixel height
    uint32_t           stride;            // Bytes per row
    QVX_PixelFormat    format;            // Expected: QVX_PIXFMT_BGRA8888 / BGRX8888 / RGBA16F
    bool               has_alpha;         // True if frame has meaningful transparency
    bool               is_premultiplied;  // True if RGB channels are alpha-premultiplied
    uint32_t           page_count;        // Total pages in document
    uint32_t           page_index;        // Decoded 0-based page index
    float              page_width_dip;    // Logical page width (DIPs)
    float              page_height_dip;   // Logical page height (DIPs)
    QVX_ColorPrimaries color_primaries;   // Color primaries (default QVX_PRIMARIES_SRGB)
    QVX_TransferFn     transfer_fn;       // Transfer curve (default QVX_TRANSFER_SRGB)
    uint32_t           nominal_bit_depth; // 8, 10, 12, or 16
    uint8_t*           icc_data;          // Optional ICC profile from host->alloc_buffer (Host frees, may be NULL)
    uint32_t           icc_size;          // Byte length of icc_data (0 if none)
    char               format_name[32];   // e.g. "EPUB", "PDF"
    char               format_details[96];// e.g. "EPUB 184 pages (600x848 pt)"
    char               loader_name[48];   // e.g. "MuPDF 1.28"

    // --- Incremental v3.1 tail fields (write ONLY when out_frame->struct_size >= sizeof(QVX_DecoderFrame)) ---
    // Native source raster dimensions (0 = equals decoded width/height).
    // Stops raster decoders from overloading page_width_dip / page_height_dip.
    uint32_t           source_width;
    uint32_t           source_height;

    // Optional HDR Gain Map auxiliary layer (8-bit grayscale, 1 byte/px, allocated via host->alloc_buffer)
    uint8_t*           gainmap_pixels;    // NULL if no gain map
    uint32_t           gainmap_width;
    uint32_t           gainmap_height;
    uint32_t           gainmap_stride;
    float              gainmap_headroom;  // Alternate HDR headroom in stops (<= 0 lets host probe or default 1.5f)
    uint32_t           gainmap_reserved;

    // --- Incremental v3.3 multi-plane YUV tail fields (write ONLY when struct_size >= QVX_DECODER_FRAME_V3_3_SIZE) ---
    // Independent host->alloc_buffer allocation for interleaved UV plane (NV12: R8G8, P010: R16G16 MSB << 6).
    // NULL for packed RGB/BGRA formats. Host frees pixels & uv_pixels independently via host->free_buffer.
    uint8_t*           uv_pixels;
    uint32_t           uv_stride;
    uint8_t            yuv_matrix;     // 0=Identity/Auto, 1=BT601, 2=BT709, 3=BT2020
    uint8_t            yuv_full_range; // 1=Full, 0=Limited
    uint8_t            yuv_reserved[2];
} QVX_DecoderFrame;

// Minimum struct_size gates for incremental tail fields:
// v3.0: baseline before source_width
// v3.1: through gainmap_reserved
// v3.3: through yuv_reserved (full multi-plane NV12/P010 support)
#define QVX_DECODER_FRAME_V3_0_SIZE offsetof(QVX_DecoderFrame, source_width)
#define QVX_DECODER_FRAME_V3_1_SIZE offsetof(QVX_DecoderFrame, uv_pixels)
#define QVX_DECODER_FRAME_V3_3_SIZE sizeof(QVX_DecoderFrame)

// Decoder Interface VTable (returned by get_interface(QVX_IFACE_DECODER, QVX_DECODER_INTERFACE_VERSION))
typedef struct QVX_Decoder_VTable {
    uint32_t struct_size;       // sizeof(QVX_Decoder_VTable)
    uint32_t interface_version; // Must match QVX_DECODER_INTERFACE_VERSION

    // Optional lightweight probe before opening (may be NULL).
    // header_bytes / header_size may be NULL / 0 when probing by path only.
    int32_t (*probe)(
        const char*           file_path_utf8,
        const uint8_t*        header_bytes,
        size_t                header_size,
        QVX_DecoderProbeInfo* out_probe
    );

    // Open a document/image from memory buffer (when mem_buf != NULL && mem_len > 0)
    // or from file_path_utf8 on disk. When opening from memory, file_path_utf8 may
    // still carry the filename/extension hint for format detection.
    int32_t (*open_document)(
        const char*     file_path_utf8,
        const uint8_t*  mem_buf,
        size_t          mem_len,
        QVX_DecoderDoc* out_doc
    );

    // Close and free an opened document handle.
    void (*close_document)(QVX_DecoderDoc doc);

    // Query page count and logical dimensions for page_index (0-based).
    int32_t (*get_page_info)(
        QVX_DecoderDoc       doc,
        uint32_t             page_index,
        QVX_DecoderPageInfo* out_info
    );

    // Decode full page or thumbnail into host-allocated QVX_DecoderFrame.
    int32_t (*decode_page)(
        QVX_DecoderDoc                 doc,
        uint32_t                       page_index,
        const QVX_DecoderDecodeParams* params,
        const QVX_CancelToken*         cancel,
        QVX_DecoderFrame*              out_frame
    );

    // Optional: Decode a normalized [0.0, 1.0] sub-region (left, top, right, bottom)
    // into a dst_width x dst_height frame (for vector ROI or large tiled images).
    // May be NULL if neither VECTOR_ROI nor TILE_REGION capability is declared.
    int32_t (*decode_region)(
        QVX_DecoderDoc         doc,
        uint32_t               page_index,
        const float            norm_rect[4],
        uint32_t               dst_width,
        uint32_t               dst_height,
        const QVX_CancelToken* cancel,
        QVX_DecoderFrame*      out_frame
    );

    // --- Incremental v3.2 tail fields (Host MUST check struct_size >= QVX_DECODER_VTABLE_V3_2_SIZE) ---
    // Extract native structured text for page_index with normalized [0.0, 1.0] page-space quads.
    // Returns QVX_OK on usable text, QVX_S_FALSE if page has no reliable text (e.g. scanned/garbled).
    int32_t (*extract_page_text)(
        QVX_DecoderDoc         doc,
        uint32_t               page_index,
        const QVX_CancelToken* cancel,
        QVX_TextResult*        out_text
    );
    void (*free_page_text)(
        QVX_DecoderDoc  doc,
        QVX_TextResult* text
    );
} QVX_Decoder_VTable;

#define QVX_DECODER_VTABLE_V3_2_SIZE (offsetof(QVX_Decoder_VTable, free_page_text) + sizeof(void*))

#ifdef __cplusplus
}
#endif
