#pragma once
/*
 * QuickView Shared Structured Text ABI (Pure C11 / C++23)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// ============================================================================
// qvx_text.h - Unified Structured Text POD Types for Decoders & Analyzers
// ============================================================================
// Design Principles:
// 1. Pure C ABI: POD structs only, no STL/exceptions/RTTI across DLL boundary.
// 2. DOD Flat Arrays: Lines, tokens, and UTF-8 string pool are contiguous
//    buffers owned by the plugin until the corresponding free_*() call.
// 3. Normalized Coordinates: All quads are normalized [0.0, 1.0] in
//    unrotated/visual page space, invariant to downsampling or DPI scaling.
// ============================================================================

#include "qvx_core.h"

#ifdef __cplusplus
extern "C" {
#endif

// Per-line semantic and layout flags
typedef enum QVX_TextSpanFlags {
    QVX_TEXT_FLAG_NONE     = 0,
    QVX_TEXT_FLAG_VERTICAL = 1u << 0,
    QVX_TEXT_FLAG_RTL      = 1u << 1,
    QVX_TEXT_FLAG_URL      = 1u << 2,
    QVX_TEXT_FLAG_BARCODE  = 1u << 3,
    QVX_TEXT_FLAG_PARA_END = 1u << 4 // Marks logical paragraph boundary for smart copy joining
} QVX_TextSpanFlags;

// Normalized quadrilateral [0.0, 1.0] with precomputed AABB
typedef struct QVX_NormQuad {
    float x[4]; // TL, TR, BR, BL
    float y[4]; // TL, TR, BR, BL
    float min_x;
    float min_y;
    float max_x;
    float max_y;
} QVX_NormQuad;

// Word / character / sub-token span inside a line
typedef struct QVX_TextToken {
    QVX_NormQuad quad;
    uint32_t     utf8_offset;
    uint32_t     utf8_len;
    float        confidence;
    uint8_t      space_after; // 1 = insert space before next token, 0 = tight (e.g. CJK)
    uint8_t      reserved[3];
} QVX_TextToken;

// Line / region span
typedef struct QVX_TextLine {
    QVX_NormQuad quad;
    uint32_t     utf8_offset;
    uint32_t     utf8_len;
    uint32_t     token_start;
    uint32_t     token_count; // 0 = host derives simple character splits from line quad
    float        confidence;
    uint32_t     flags;       // Bitwise OR of QVX_TextSpanFlags
} QVX_TextLine;

// Flat contiguous text result owned by plugin until free_result() / free_page_text()
typedef struct QVX_TextResult {
    uint32_t            struct_size;     // sizeof(QVX_TextResult)
    float               text_angle_deg;  // Estimated page skew angle in degrees
    uint32_t            line_count;
    const QVX_TextLine* lines;
    uint32_t            token_count;
    const QVX_TextToken* tokens;
    uint32_t            utf8_pool_bytes;
    const char*         utf8_pool;
    void*               plugin_private;  // Opaque handle released in free_*()
} QVX_TextResult;

#ifdef __cplusplus
}
#endif
