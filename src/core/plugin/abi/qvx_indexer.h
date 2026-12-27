#pragma once
/*
 * QuickView Indexer Plugin Interface ABI (QVX_IFACE_INDEXER, Pure C11 / C++23)
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// ============================================================================
// qvx_indexer.h - Persistent Library Indexer Interface (Duplicate / Search)
// ============================================================================
// Design Principles:
// 1. Pure C ABI: POD structs only, no STL/exceptions/RTTI across DLL boundary.
// 2. DOD Flat Arrays: Hit entries and UTF-8 string pool are flat contiguous
//    buffers owned by the plugin until free_result().
// 3. Reader/Writer Separation: Viewer windows open lightweight read-only
//    contexts (< 0.1ms point lookup); a single headless --indexer-worker
//    process owns scanning, watching, and atomic DB commits.
// ============================================================================

#include "qvx_core.h"

#define QVX_INDEXER_INTERFACE_VERSION 0x00030000u // 3.0.0

#ifdef __cplusplus
extern "C" {
#endif

// Opaque indexer context handle
typedef void* QVX_IndexerContext;

// High-level indexer category
typedef enum QVX_IndexerKind {
    QVX_INDEXER_KIND_UNKNOWN    = 0,
    QVX_INDEXER_KIND_SIMILARITY = 1, // Exact & visual near-duplicate / similarity search
    QVX_INDEXER_KIND_SEMANTIC   = 2, // Text-to-image / semantic search
    QVX_INDEXER_KIND_TAGGER     = 3  // Auto-tagging / classification index
} QVX_IndexerKind;

// Indexer capability flags
typedef enum QVX_IndexerCaps {
    QVX_INDEXER_CAP_NONE              = 0,
    QVX_INDEXER_CAP_WATCH_DIR         = 1u << 0,
    QVX_INDEXER_CAP_INCREMENTAL       = 1u << 1,
    QVX_INDEXER_CAP_QUERY_BY_PATH     = 1u << 2,
    QVX_INDEXER_CAP_QUERY_BY_IMAGE    = 1u << 3,
    QVX_INDEXER_CAP_QUERY_BY_TEXT     = 1u << 4,
    QVX_INDEXER_CAP_COLOR_VARIANT     = 1u << 5,
    QVX_INDEXER_CAP_BACKGROUND_WORKER = 1u << 6,
    QVX_INDEXER_CAP_GPU               = 1u << 7
} QVX_IndexerCaps;

// Query dispatch mode
typedef enum QVX_IndexQueryKind {
    QVX_INDEX_QUERY_BY_PATH    = 1,
    QVX_INDEX_QUERY_BY_IMAGE   = 2,
    QVX_INDEX_QUERY_BY_TEXT    = 3,
    QVX_INDEX_QUERY_ALL_GROUPS = 4
} QVX_IndexQueryKind;

// File mutation events pushed by host or watcher
typedef enum QVX_IndexFileEventKind {
    QVX_INDEX_FILE_CREATED  = 1,
    QVX_INDEX_FILE_MODIFIED = 2,
    QVX_INDEX_FILE_DELETED  = 3,
    QVX_INDEX_FILE_RENAMED  = 4
} QVX_IndexFileEventKind;

// Worker execution state
typedef enum QVX_IndexWorkerState {
    QVX_INDEX_STATE_IDLE     = 0,
    QVX_INDEX_STATE_SCANNING = 1,
    QVX_INDEX_STATE_WATCHING = 2,
    QVX_INDEX_STATE_PAUSED   = 3,
    QVX_INDEX_STATE_ERROR    = 4
} QVX_IndexWorkerState;

// Per-hit classification flags
typedef enum QVX_IndexHitFlags {
    QVX_INDEX_HIT_NONE          = 0,
    QVX_INDEX_HIT_EXACT_MATCH   = 1u << 0,
    QVX_INDEX_HIT_VISUAL_MATCH  = 1u << 1,
    QVX_INDEX_HIT_COLOR_VARIANT = 1u << 2
} QVX_IndexHitFlags;

// Preset / Model descriptor exposed by indexer plugins
typedef struct QVX_IndexerPresetInfo {
    uint32_t    struct_size;        // sizeof(QVX_IndexerPresetInfo)
    const char* preset_id;          // Unique preset/model ID
    const char* display_name;       // Localized UTF-8 display name
    const char* description;        // Localized UTF-8 description
    const char* required_asset_id;  // Links to QVX_AssetDesc::asset_id (NULL if built-in)
    bool        is_installed;       // True if required weights/assets are locally present
    uint64_t    asset_size_bytes;   // Asset download size hint (0 if embedded)
    const char* asset_download_url; // Optional download URL override
    const char* asset_sha256;       // Optional SHA-256 hex digest
} QVX_IndexerPresetInfo;

// Snapshot of worker progress and database statistics
typedef struct QVX_IndexerStatus {
    uint32_t struct_size;       // sizeof(QVX_IndexerStatus)
    uint32_t state;             // QVX_IndexWorkerState
    uint64_t indexed_files;     // Completed records in DB
    uint64_t total_files;       // Discovered candidate files in current pass
    uint64_t pending_files;     // Remaining pending records
    uint64_t failed_files;      // Poison-skipped or failed records
    float    progress;          // [0.0, 1.0]
    char     current_item[260]; // Current file path summary (UTF-8)
} QVX_IndexerStatus;

// Query request passed to query()
typedef struct QVX_IndexerQuery {
    uint32_t           struct_size;         // sizeof(QVX_IndexerQuery)
    QVX_IndexQueryKind kind;
    const char*        file_path_utf8;      // Used by BY_PATH
    const char*        text_query_utf8;     // Used by BY_TEXT
    const uint8_t*     image_pixels;        // Used by BY_IMAGE (tight or strided buffer)
    uint32_t           image_width;
    uint32_t           image_height;
    uint32_t           image_stride;
    QVX_PixelFormat    image_format;
    float              min_score;           // [0.0, 1.0] threshold
    uint32_t           max_results;         // 0 = plugin default limit
    bool               allow_color_variant; // True to include structural matches with differing colors
    QVX_CancelToken    cancel;              // Optional cancellation token
} QVX_IndexerQuery;

// Flat hit entry referencing UTF-8 string pool
typedef struct QVX_IndexerHit {
    uint32_t path_utf8_offset;
    uint32_t path_utf8_len;
    uint32_t badge_utf8_offset; // Optional UI badge, e.g. "100%" / "99.4%"
    uint32_t badge_utf8_len;
    float    visual_score;      // [0.0, 1.0]
    float    color_score;       // [0.0, 1.0]
    uint32_t group_id;
    uint32_t flags;             // Bitwise OR of QVX_IndexHitFlags
} QVX_IndexerHit;

// Flat contiguous query result owned by plugin until free_result()
typedef struct QVX_IndexerResult {
    uint32_t              struct_size;     // sizeof(QVX_IndexerResult)
    uint32_t              hit_count;
    const QVX_IndexerHit* hits;
    uint32_t              utf8_pool_bytes;
    const char*           utf8_pool;
    void*                 plugin_private;  // Opaque handle released in free_result()
} QVX_IndexerResult;

// Execution policy passed to headless run_worker()
typedef struct QVX_IndexerWorkerConfig {
    uint32_t struct_size;              // sizeof(QVX_IndexerWorkerConfig)
    bool     continue_after_host_exit; // Keep running until queue drains when host exits
    bool     skip_cloud_placeholders;  // Skip offline/cloud-only placeholder files
    bool     full_rescan;              // Force re-verification of existing entries
    uint32_t max_memory_mb;            // Soft memory budget hint (0 = plugin default)
    uint32_t parent_pid;               // Spawning host PID (0 if detached/standalone)
} QVX_IndexerWorkerConfig;

// Asynchronous worker status/progress callback
typedef void (*QVX_IndexerEventFn)(uint32_t event_type, const QVX_IndexerStatus* status, void* user_data);

// Indexer Virtual Function Table
typedef struct QVX_Indexer_VTable {
    uint32_t        struct_size; // sizeof(QVX_Indexer_VTable)
    QVX_IndexerKind kind;
    uint32_t        caps;        // Bitwise OR of QVX_IndexerCaps

    // Preset / Model Enumeration
    uint32_t                     (*get_preset_count)(void);
    const QVX_IndexerPresetInfo* (*get_preset_info)(uint32_t index);

    // Context Lifecycle (read_only=true for viewer queries, false for worker)
    QVX_IndexerContext (*create_context)(const char* preset_id, bool read_only);
    void               (*destroy_context)(QVX_IndexerContext ctx);

    // Watch Directories & Index State
    int32_t (*set_watch_roots)(QVX_IndexerContext ctx, const char* const* utf8_dirs, uint32_t count);
    int32_t (*get_status)(QVX_IndexerContext ctx, QVX_IndexerStatus* out_status);
    void    (*on_file_event)(QVX_IndexerContext ctx, const char* file_path_utf8, uint32_t event_kind);
    int32_t (*clear_index)(QVX_IndexerContext ctx);

    // Fast Point Lookup / Search (called on viewer background thread)
    int32_t (*query)(QVX_IndexerContext ctx, const QVX_IndexerQuery* query, QVX_IndexerResult* out_result);
    void    (*free_result)(QVX_IndexerContext ctx, QVX_IndexerResult* result);

    // Blocking Worker Loop (called inside headless --indexer-worker process)
    int32_t (*run_worker)(
        QVX_IndexerContext             ctx,
        const QVX_IndexerWorkerConfig* cfg,
        QVX_CancelToken                cancel,
        QVX_IndexerEventFn             on_event,
        void*                          user_data
    );

    // Optional Localization
    int32_t (*set_language)(const char* lang_code);
} QVX_Indexer_VTable;

#ifdef __cplusplus
}
#endif
