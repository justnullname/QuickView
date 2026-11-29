/*
 * Mock QVX v3 Indexer Plugin for Unit & Integration Testing
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "Plugin/qvx_sdk.hpp"

namespace {

constexpr const char* kPluginId = "com.quickview.test.mock_indexer";

const QVX_HostServices* g_host = nullptr;
std::mutex g_stateMutex;
std::vector<std::string> g_deletedPaths;
std::string g_probeDecodePath;

struct MockIndexerContext {
    bool readOnly = true;
    std::vector<std::string> watchRoots;
    QVX_IndexerStatus status{ sizeof(QVX_IndexerStatus), QVX_INDEX_STATE_IDLE, 2, 2, 0, 0, 1.0f, {} };
};

struct MockIndexerResultBuf {
    std::vector<QVX_IndexerHit> hits;
    std::string utf8Pool;
};

bool IsDeletedLocked(const char* path) {
    if (!path) return false;
    for (const auto& d : g_deletedPaths) {
        if (_stricmp(d.c_str(), path) == 0) return true;
    }
    return false;
}

uint32_t Indexer_GetPresetCount() {
    return 1;
}

const QVX_IndexerPresetInfo* Indexer_GetPresetInfo(uint32_t index) {
    static const QVX_IndexerPresetInfo kPreset = {
        sizeof(QVX_IndexerPresetInfo),
        "mock_similarity_default",
        "Mock Similarity Default",
        "Deterministic in-memory mock similarity indexer",
        nullptr,
        true,
        0,
        nullptr,
        nullptr
    };
    return (index == 0) ? &kPreset : nullptr;
}

QVX_IndexerContext Indexer_CreateContext(const char* preset_id, bool read_only) {
    (void)preset_id;
    auto* ctx = new (std::nothrow) MockIndexerContext{};
    if (ctx) {
        ctx->readOnly = read_only;
    }
    return ctx;
}

void Indexer_DestroyContext(QVX_IndexerContext ctx) {
    delete static_cast<MockIndexerContext*>(ctx);
}

int32_t Indexer_SetWatchRoots(QVX_IndexerContext ctx, const char* const* utf8_dirs, uint32_t count) {
    auto* c = static_cast<MockIndexerContext*>(ctx);
    if (!c) return QVX_E_INVALIDARG;
    c->watchRoots.clear();
    if (utf8_dirs && count > 0) {
        for (uint32_t i = 0; i < count; ++i) {
            if (utf8_dirs[i]) c->watchRoots.emplace_back(utf8_dirs[i]);
        }
    }
    return QVX_OK;
}

int32_t Indexer_GetStatus(QVX_IndexerContext ctx, QVX_IndexerStatus* out_status) {
    auto* c = static_cast<MockIndexerContext*>(ctx);
    if (!c || !out_status || out_status->struct_size < sizeof(QVX_IndexerStatus)) {
        return QVX_E_INVALIDARG;
    }
    *out_status = c->status;
    return QVX_OK;
}

void Indexer_OnFileEvent(QVX_IndexerContext ctx, const char* file_path_utf8, uint32_t event_kind) {
    (void)ctx;
    if (!file_path_utf8) return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (event_kind == QVX_INDEX_FILE_DELETED) {
        if (!IsDeletedLocked(file_path_utf8)) {
            g_deletedPaths.emplace_back(file_path_utf8);
        }
    } else if (event_kind == QVX_INDEX_FILE_CREATED || event_kind == QVX_INDEX_FILE_MODIFIED) {
        for (auto it = g_deletedPaths.begin(); it != g_deletedPaths.end();) {
            if (_stricmp(it->c_str(), file_path_utf8) == 0) {
                it = g_deletedPaths.erase(it);
            } else {
                ++it;
            }
        }
    }
}

int32_t Indexer_ClearIndex(QVX_IndexerContext ctx) {
    auto* c = static_cast<MockIndexerContext*>(ctx);
    if (!c) return QVX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_deletedPaths.clear();
    c->status.indexed_files = 0;
    c->status.total_files = 0;
    return QVX_OK;
}

int32_t Indexer_Query(QVX_IndexerContext ctx, const QVX_IndexerQuery* query, QVX_IndexerResult* out_result) {
    auto* c = static_cast<MockIndexerContext*>(ctx);
    if (!c || !query || !out_result ||
        query->struct_size < sizeof(QVX_IndexerQuery) ||
        out_result->struct_size < sizeof(QVX_IndexerResult)) {
        return QVX_E_INVALIDARG;
    }
    if (qvx::IsCancelled(query)) return QVX_E_ABORT;

    auto* buf = new (std::nothrow) MockIndexerResultBuf{};
    if (!buf) return QVX_E_OUTOFMEMORY;

    struct Candidate {
        const char* path;
        const char* badge;
        float visual;
        float color;
        uint32_t groupId;
        uint32_t flags;
    };
    static constexpr Candidate kCandidates[] = {
        { "C:\\mock\\exact_dup.jpg", "100%", 1.00f, 1.00f, 1, QVX_INDEX_HIT_EXACT_MATCH },
        { "C:\\mock\\color_variant.jpg", "96%", 0.96f, 0.40f, 1, QVX_INDEX_HIT_VISUAL_MATCH | QVX_INDEX_HIT_COLOR_VARIANT }
    };

    std::lock_guard<std::mutex> lock(g_stateMutex);
    for (const auto& cand : kCandidates) {
        if (IsDeletedLocked(cand.path)) continue;
        if (cand.visual < query->min_score) continue;
        if (!query->allow_color_variant && ((cand.flags & QVX_INDEX_HIT_COLOR_VARIANT) != 0 || cand.color < 0.80f)) {
            continue;
        }
        if (query->max_results > 0 && buf->hits.size() >= query->max_results) break;

        QVX_IndexerHit hit{};
        hit.path_utf8_offset = static_cast<uint32_t>(buf->utf8Pool.size());
        hit.path_utf8_len = static_cast<uint32_t>(std::strlen(cand.path));
        buf->utf8Pool.append(cand.path);
        buf->utf8Pool.push_back('\0');

        hit.badge_utf8_offset = static_cast<uint32_t>(buf->utf8Pool.size());
        hit.badge_utf8_len = static_cast<uint32_t>(std::strlen(cand.badge));
        buf->utf8Pool.append(cand.badge);
        buf->utf8Pool.push_back('\0');

        hit.visual_score = cand.visual;
        hit.color_score = cand.color;
        hit.group_id = cand.groupId;
        hit.flags = cand.flags;
        buf->hits.push_back(hit);
    }

    out_result->hit_count = static_cast<uint32_t>(buf->hits.size());
    out_result->hits = buf->hits.empty() ? nullptr : buf->hits.data();
    out_result->utf8_pool_bytes = static_cast<uint32_t>(buf->utf8Pool.size());
    out_result->utf8_pool = buf->utf8Pool.empty() ? nullptr : buf->utf8Pool.data();
    out_result->plugin_private = buf;
    return QVX_OK;
}

void Indexer_FreeResult(QVX_IndexerContext ctx, QVX_IndexerResult* result) {
    (void)ctx;
    if (!result) return;
    delete static_cast<MockIndexerResultBuf*>(result->plugin_private);
    result->hit_count = 0;
    result->hits = nullptr;
    result->utf8_pool_bytes = 0;
    result->utf8_pool = nullptr;
    result->plugin_private = nullptr;
}

int32_t Indexer_RunWorker(
    QVX_IndexerContext ctx,
    const QVX_IndexerWorkerConfig* cfg,
    QVX_CancelToken cancel,
    QVX_IndexerEventFn on_event,
    void* user_data)
{
    auto* c = static_cast<MockIndexerContext*>(ctx);
    if (!c || !cfg || cfg->struct_size < sizeof(QVX_IndexerWorkerConfig)) {
        return QVX_E_INVALIDARG;
    }
    if (c->readOnly) return QVX_E_INVALIDARG;
    if (qvx::IsCancelled(cancel)) return QVX_E_ABORT;

    c->status.state = QVX_INDEX_STATE_SCANNING;
    c->status.progress = 0.5f;
    if (on_event) on_event(1, &c->status, user_data);

    std::string probe;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        probe = g_probeDecodePath;
    }
    if (!probe.empty() && g_host && g_host->decode_thumbnail) {
        uint8_t* pixels = nullptr;
        uint32_t w = 0, h = 0, stride = 0;
        const int32_t dr = g_host->decode_thumbnail(g_host->host_ctx, probe.c_str(), 256, &pixels, &w, &h, &stride);
        if (pixels && g_host->free_buffer) {
            g_host->free_buffer(g_host->host_ctx, pixels);
        }
        if (dr == QVX_S_FALSE) {
            c->status.failed_files = 0; // Skipped cloud placeholder cleanly
        }
    }

    c->status.state = QVX_INDEX_STATE_IDLE;
    c->status.progress = 1.0f;
    if (on_event) on_event(2, &c->status, user_data);
    return QVX_OK;
}

uint32_t Common_GetParamCount() {
    return 1;
}

const QVX_ParamDesc* Common_GetParamDesc(uint32_t index) {
    if (index != 0) return nullptr;
    static const QVX_ParamDesc kDesc = qvx::MakeStringParam(
        "probe_decode_path",
        "Probe Decode Path",
        "Optional path probed during mock worker run",
        ""
    );
    return &kDesc;
}

int32_t Common_SetParamString(const char* param_id, const char* utf8_value) {
    if (!param_id) return QVX_E_INVALIDARG;
    if (std::strcmp(param_id, "probe_decode_path") == 0) {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_probeDecodePath = utf8_value ? utf8_value : "";
        return QVX_OK;
    }
    return QVX_E_INVALIDARG;
}

constexpr QVX_Indexer_VTable g_indexerVTable = {
    sizeof(QVX_Indexer_VTable),
    QVX_INDEXER_KIND_SIMILARITY,
    QVX_INDEXER_CAP_WATCH_DIR | QVX_INDEXER_CAP_INCREMENTAL | QVX_INDEXER_CAP_QUERY_BY_PATH |
        QVX_INDEXER_CAP_COLOR_VARIANT | QVX_INDEXER_CAP_BACKGROUND_WORKER,
    &Indexer_GetPresetCount,
    &Indexer_GetPresetInfo,
    &Indexer_CreateContext,
    &Indexer_DestroyContext,
    &Indexer_SetWatchRoots,
    &Indexer_GetStatus,
    &Indexer_OnFileEvent,
    &Indexer_ClearIndex,
    &Indexer_Query,
    &Indexer_FreeResult,
    &Indexer_RunWorker,
    nullptr
};

const void* QvxGetInterface(uint32_t interfaceId, uint32_t interfaceVersion) noexcept {
    if (interfaceId == QVX_IFACE_INDEXER && interfaceVersion == QVX_INDEXER_INTERFACE_VERSION) {
        return &g_indexerVTable;
    }
    return nullptr;
}

constexpr QVX_PluginHeader g_pluginHeader = {
    sizeof(QVX_PluginHeader),
    QVX_ABI_VERSION,
    kPluginId,
    "Mock Similarity Indexer",
    "QuickView Tests",
    "1.0.0",
    QVX_FLAG_THREAD_SAFE,
    (1u << QVX_IFACE_INDEXER),
    &QvxGetInterface,
    nullptr,
    &Common_GetParamCount,
    &Common_GetParamDesc,
    nullptr,
    &Common_SetParamString,
    nullptr,
    nullptr,
    nullptr
};

} // namespace

extern "C" QVX_API bool qvx_init(const QVX_HostServices* host, const QVX_PluginHeader** outHeader) {
    if (!outHeader) return false;
    g_host = host;
    *outHeader = &g_pluginHeader;
    return true;
}

extern "C" QVX_API void qvx_shutdown(void) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_deletedPaths.clear();
    g_probeDecodePath.clear();
    g_host = nullptr;
}
