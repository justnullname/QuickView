#pragma once
/*
 * QuickView Analyzer Plugin Interface ABI (QVX_IFACE_ANALYZER, Pure C11 / C++23)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// ============================================================================
// qvx_analyzer.h - Structured Visual Analysis Interface (OCR, Barcode, etc.)
// ============================================================================
// Design Principles:
// 1. Pure C ABI: POD structs only, no STL/exceptions/RTTI across DLL boundary.
// 2. DOD Flat Arrays: Result lines, tokens, and UTF-8 string pool are flat
//    contiguous buffers owned by the plugin until free_result().
// 3. Normalized Coordinates: All quads and ROIs are normalized [0.0, 1.0] in
//    visual image space, invariant to downsampling or DPI scaling.
// ============================================================================

#include "qvx_core.h"
#include "qvx_text.h"

#define QVX_ANALYZER_INTERFACE_VERSION 0x00030000u // 3.0.0

#ifdef __cplusplus
extern "C" {
#endif

// Opaque analyzer context handle (owns inference runtime, weights, scratch memory)
typedef void* QVX_AnalyzerContext;

// High-level analyzer category
typedef enum QVX_AnalyzerKind {
    QVX_ANALYZER_KIND_UNKNOWN = 0,
    QVX_ANALYZER_KIND_OCR     = 1,
    QVX_ANALYZER_KIND_BARCODE = 2
} QVX_AnalyzerKind;

// Analyzer capability flags
typedef enum QVX_AnalyzerCaps {
    QVX_ANALYZER_CAP_NONE          = 0,
    QVX_ANALYZER_CAP_OCR           = 1u << 0,
    QVX_ANALYZER_CAP_BARCODE       = 1u << 1,
    QVX_ANALYZER_CAP_MULTI_LANG    = 1u << 2,
    QVX_ANALYZER_CAP_GPU           = 1u << 3,
    QVX_ANALYZER_CAP_VERTICAL_TEXT = 1u << 4,
    QVX_ANALYZER_CAP_ROI           = 1u << 5
} QVX_AnalyzerCaps;

// Per-line semantic and layout flags (binary-compatible aliases of QVX_TextSpanFlags)
typedef enum QVX_AnalyzerSpanFlags {
    QVX_ANALYZER_FLAG_NONE     = QVX_TEXT_FLAG_NONE,
    QVX_ANALYZER_FLAG_VERTICAL = QVX_TEXT_FLAG_VERTICAL,
    QVX_ANALYZER_FLAG_RTL      = QVX_TEXT_FLAG_RTL,
    QVX_ANALYZER_FLAG_URL      = QVX_TEXT_FLAG_URL,
    QVX_ANALYZER_FLAG_BARCODE  = QVX_TEXT_FLAG_BARCODE,
    QVX_ANALYZER_FLAG_PARA_END = QVX_TEXT_FLAG_PARA_END
} QVX_AnalyzerSpanFlags;

// Preset / Model descriptor exposed by analyzer plugins
typedef struct QVX_AnalyzerPresetInfo {
    uint32_t    struct_size;        // sizeof(QVX_AnalyzerPresetInfo)
    const char* preset_id;          // Unique preset/model ID
    const char* display_name;       // Localized UTF-8 display name
    const char* description;        // Localized UTF-8 description
    const char* required_asset_id;  // Links to QVX_AssetDesc::asset_id (NULL if built-in)
    bool        is_installed;       // True if required weights/assets are locally present
    uint64_t    asset_size_bytes;   // Asset download size hint (0 if embedded)
    const char* asset_download_url; // Optional download URL override
    const char* asset_sha256;       // Optional SHA-256 hex digest
} QVX_AnalyzerPresetInfo;

// Input frame and execution hints for analyze()
typedef struct QVX_AnalyzerInput {
    uint32_t             struct_size;       // sizeof(QVX_AnalyzerInput)
    const uint8_t*       pixels;            // Tight or strided pixel buffer
    uint32_t             width;             // Full visual width in pixels
    uint32_t             height;            // Full visual height in pixels
    uint32_t             stride;            // Bytes per row (>= width * 4 for BGRA8)
    QVX_PixelFormat      format;            // Expected: QVX_PIXFMT_BGRA8888
    bool                 has_roi;           // True to analyze only normalized roi_norm
    float                roi_norm[4];       // { left, top, right, bottom } in [0.0, 1.0]
    const char*          language_hint;     // BCP-47 tag (e.g. "zh-Hans", "en-US") or NULL for auto
    QVX_CancelToken      cancel;            // Cancellation token polled during inference
    QVX_ProgressCallback on_progress;       // Optional progress callback
    void*                progress_user_data;
} QVX_AnalyzerInput;

// Shared structured-text POD aliases (exact layout equivalence with qvx_text.h)
typedef QVX_TextToken  QVX_AnalyzerToken;
typedef QVX_TextLine   QVX_AnalyzerLine;
typedef QVX_TextResult QVX_AnalyzerResult;

// Analyzer Virtual Function Table
typedef struct QVX_Analyzer_VTable {
    uint32_t struct_size; // sizeof(QVX_Analyzer_VTable)

    uint32_t (*get_caps)(void);

    // Preset / Model Enumeration
    uint32_t                      (*get_preset_count)(void);
    const QVX_AnalyzerPresetInfo* (*get_preset_info)(uint32_t index);

    // Context Lifecycle
    QVX_AnalyzerContext (*create_context)(const char* preset_id);
    void                (*destroy_context)(QVX_AnalyzerContext ctx);

    // Synchronous Analysis (called from host worker thread)
    int32_t (*analyze)(
        QVX_AnalyzerContext       ctx,
        const QVX_AnalyzerInput*  input,
        QVX_AnalyzerResult*       out_result
    );
    void (*free_result)(QVX_AnalyzerContext ctx, QVX_AnalyzerResult* result);

    // Optional Dynamic Parameters (may also be mirrored on QVX_PluginHeader)
    uint32_t             (*get_param_count)(void);
    const QVX_ParamDesc* (*get_param_desc)(uint32_t index);
    int32_t              (*get_param_value)(QVX_AnalyzerContext ctx, const char* param_id, float* out_val);
    int32_t              (*set_param_value)(QVX_AnalyzerContext ctx, const char* param_id, float val);
    int32_t              (*get_param_string)(QVX_AnalyzerContext ctx, const char* param_id, char* out_buf, uint32_t buf_bytes);
    int32_t              (*set_param_string)(QVX_AnalyzerContext ctx, const char* param_id, const char* utf8_val);

    // Optional Asset Descriptors
    uint32_t             (*get_asset_count)(void);
    const QVX_AssetDesc* (*get_asset_desc)(uint32_t index);

    // Optional Localization
    int32_t (*set_language)(const char* lang_code);
} QVX_Analyzer_VTable;

#ifdef __cplusplus
}
#endif
