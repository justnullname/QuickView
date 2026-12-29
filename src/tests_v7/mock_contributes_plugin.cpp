#include "qvx_core.h"
#include "qvx_decoder.h"
#include "qvx_processor.h"
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

namespace {

const QVX_HostServices* g_host = nullptr;
std::mutex g_mtx;
std::string g_last_cmd;
std::string g_last_ctx;
std::string g_str_val = "hello";
float g_bool_val = 1.0f;
float g_int_val = 32.0f;
float g_float_val = 1.5f;
float g_enum_val = 0.0f;
std::atomic<int32_t> g_open_count{0};
std::atomic<int32_t> g_close_count{0};
std::atomic<int32_t> g_shutdown_count{0};

const QVX_ParamOption kEnumOpts[2] = {
    {0, "Fast"},
    {1, "Quality"},
};

QVX_ParamDesc g_params[7] = {};

void InitParams() noexcept {
    g_params[0] = {};
    g_params[0].struct_size = sizeof(QVX_ParamDesc);
    g_params[0].id = "mock_bool";
    g_params[0].label = "Mock Toggle";
    g_params[0].group = "General";
    g_params[0].type = QVX_PARAM_TYPE_BOOL;
    g_params[0].bool_param.default_val = true;

    g_params[1] = {};
    g_params[1].struct_size = sizeof(QVX_ParamDesc);
    g_params[1].id = "mock_int";
    g_params[1].label = "Mock Int";
    g_params[1].group = "General";
    g_params[1].type = QVX_PARAM_TYPE_INT;
    g_params[1].int_param = {0, 128, 8, 32, "%d"};

    g_params[2] = {};
    g_params[2].struct_size = sizeof(QVX_ParamDesc);
    g_params[2].id = "mock_float";
    g_params[2].label = "Mock Float";
    g_params[2].group = "Tuning";
    g_params[2].type = QVX_PARAM_TYPE_FLOAT;
    g_params[2].float_param = {0.0f, 4.0f, 0.25f, 1.5f, "%.2f"};

    g_params[3] = {};
    g_params[3].struct_size = sizeof(QVX_ParamDesc);
    g_params[3].id = "preset";
    g_params[3].label = "Mock Preset";
    g_params[3].group = "Tuning";
    g_params[3].type = QVX_PARAM_TYPE_ENUM;
    g_params[3].enum_param = {0, 2u, kEnumOpts};

    g_params[4] = {};
    g_params[4].struct_size = sizeof(QVX_ParamDesc);
    g_params[4].id = "mock_str";
    g_params[4].label = "Mock String";
    g_params[4].group = "Tuning";
    g_params[4].type = QVX_PARAM_TYPE_STRING;
    g_params[4].string_param = {"hello", 64u};

    g_params[5] = {};
    g_params[5].struct_size = sizeof(QVX_ParamDesc);
    g_params[5].id = "mock_cond_int";
    g_params[5].label = "Conditional Int";
    g_params[5].group = "Tuning";
    g_params[5].type = QVX_PARAM_TYPE_INT;
    g_params[5].int_param = {0, 64, 4, 16, "%d"};
    g_params[5].visible_if = "mock_bool=1";

    g_params[6] = {};
    g_params[6].struct_size = sizeof(QVX_ParamDesc);
    g_params[6].id = "mock_action";
    g_params[6].label = "Run Action";
    g_params[6].group = "Tuning";
    g_params[6].type = QVX_PARAM_TYPE_ACTION;
}

struct MockDoc { int id = 0; };

int32_t MockOpenDoc(const char*, const uint8_t*, size_t, QVX_DecoderDoc* out_doc) {
    if (!out_doc) return QVX_E_INVALIDARG;
    auto* d = new MockDoc{g_open_count.fetch_add(1) + 1};
    *out_doc = d;
    return QVX_OK;
}

void MockCloseDoc(QVX_DecoderDoc doc) {
    if (!doc) return;
    g_close_count.fetch_add(1);
    delete static_cast<MockDoc*>(doc);
}

int32_t MockGetPageInfo(QVX_DecoderDoc, uint32_t idx, QVX_DecoderPageInfo* out_info) {
    if (!out_info) return QVX_E_INVALIDARG;
    out_info->struct_size = sizeof(QVX_DecoderPageInfo);
    out_info->page_count = 1u;
    out_info->page_index = idx;
    out_info->page_width_dip = 64.0f;
    out_info->page_height_dip = 64.0f;
    return QVX_OK;
}

int32_t MockDecodePage(QVX_DecoderDoc, uint32_t, const QVX_DecoderDecodeParams* params,
                       const QVX_CancelToken*, QVX_DecoderFrame* out_frame) {
    if (!out_frame || !g_host || !g_host->alloc_buffer) return QVX_E_INVALIDARG;
    const bool want_yuv = params && params->struct_size >= sizeof(QVX_DecoderDecodeParams) && params->prefer_yuv_output;
    if (want_yuv && out_frame->struct_size >= QVX_DECODER_FRAME_V3_3_SIZE) {
        uint8_t* y = g_host->alloc_buffer(g_host->host_ctx, 16u, 64u);
        uint8_t* uv = g_host->alloc_buffer(g_host->host_ctx, 8u, 64u);
        if (!y || !uv) { if (y) g_host->free_buffer(g_host->host_ctx, y); if (uv) g_host->free_buffer(g_host->host_ctx, uv); return QVX_E_OUTOFMEMORY; }
        std::memset(y, 128, 16u); std::memset(uv, 128, 8u);
        out_frame->pixels = y; out_frame->width = 4u; out_frame->height = 4u; out_frame->stride = 4u;
        out_frame->format = QVX_PIXFMT_NV12;
        out_frame->uv_pixels = uv; out_frame->uv_stride = 4u;
        out_frame->yuv_matrix = 2u; out_frame->yuv_full_range = 1u;
        return QVX_OK;
    }
    uint8_t* px = g_host->alloc_buffer(g_host->host_ctx, 4u * 4u * 4u, 64u);
    if (!px) return QVX_E_OUTOFMEMORY;
    std::memset(px, 0xFF, 64u);
    out_frame->pixels = px;
    out_frame->width = 4u;
    out_frame->height = 4u;
    out_frame->stride = 16u;
    out_frame->format = QVX_PIXFMT_BGRA8888;
    return QVX_OK;
}

const QVX_Decoder_VTable kDecoderVt = {
    sizeof(QVX_Decoder_VTable),
    QVX_DECODER_INTERFACE_VERSION,
    nullptr,
    &MockOpenDoc,
    &MockCloseDoc,
    &MockGetPageInfo,
    &MockDecodePage,
    nullptr,
    nullptr,
    nullptr
};

const void* GetInterface(uint32_t iface_id, uint32_t iface_ver) {
    if (iface_id == QVX_IFACE_DECODER && iface_ver == QVX_DECODER_INTERFACE_VERSION) {
        return &kDecoderVt;
    }
    return nullptr;
}

int32_t SetLanguage(const char*) { return QVX_OK; }
uint32_t GetParamCount() { return 7u; }
const QVX_ParamDesc* GetParamDesc(uint32_t idx) { return (idx < 7u) ? &g_params[idx] : nullptr; }

int32_t SetParamNumber(const char* param_id, float value) {
    if (!param_id) return QVX_E_INVALIDARG;
    std::lock_guard<std::mutex> lk(g_mtx);
    if (std::strcmp(param_id, "mock_bool") == 0) g_bool_val = value;
    else if (std::strcmp(param_id, "mock_int") == 0) g_int_val = value;
    else if (std::strcmp(param_id, "mock_float") == 0) g_float_val = value;
    else if (std::strcmp(param_id, "preset") == 0) g_enum_val = value;
    else return QVX_E_INVALIDARG;
    return QVX_OK;
}

int32_t SetParamString(const char* param_id, const char* utf8_value) {
    if (!param_id || !utf8_value) return QVX_E_INVALIDARG;
    std::lock_guard<std::mutex> lk(g_mtx);
    if (std::strcmp(param_id, "mock_str") == 0) g_str_val.assign(utf8_value);
    else return QVX_E_INVALIDARG;
    return QVX_OK;
}

int32_t ExecuteCommand(const char* cmd_id, const char* ctx_json_utf8) {
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_last_cmd = cmd_id ? cmd_id : "";
        g_last_ctx = ctx_json_utf8 ? ctx_json_utf8 : "";
    }
    if (g_host && g_host->struct_size >= offsetof(QVX_HostServices, show_osd) + sizeof(void*) && g_host->show_osd) {
        g_host->show_osd(g_host->host_ctx, "mock_osd_ok", 1800u, -1.0f, false);
    }
    return QVX_OK;
}

std::atomic<int32_t> g_info_row_calls{0};
std::atomic<int32_t> g_info_row_frees{0};

int32_t MockQueryInfoRows(const char* file_path_utf8, const QVX_CancelToken*, QVX_InfoRowList* out_rows) {
    if (!out_rows || out_rows->struct_size < sizeof(QVX_InfoRowList) || !file_path_utf8) return QVX_E_INVALIDARG;
    g_info_row_calls.fetch_add(1);
    auto* storage = new QVX_InfoRow[1]{};
    storage[0].struct_size = sizeof(QVX_InfoRow);
    storage[0].key_utf8 = "Prompt";
    storage[0].value_utf8 = "a mountain sunrise";
    storage[0].copy_utf8 = "prompt:a mountain sunrise";
    out_rows->row_count = 1u;
    out_rows->rows = storage;
    out_rows->plugin_private = storage;
    return QVX_OK;
}

void MockFreeInfoRows(QVX_InfoRowList* rows) {
    if (!rows || !rows->plugin_private) return;
    g_info_row_frees.fetch_add(1);
    delete[] static_cast<QVX_InfoRow*>(rows->plugin_private);
    rows->plugin_private = nullptr;
    rows->rows = nullptr;
    rows->row_count = 0u;
}

const QVX_PluginHeader kHeader = {
    sizeof(QVX_PluginHeader),
    QVX_ABI_VERSION_CURRENT,
    "com.quickview.mock.contributes",
    "Mock Contributes Plugin",
    "QuickView Test",
    "1.2.3",
    QVX_FLAG_NONE, // Intentionally non-thread-safe to exercise 2-slot LRU lease!
    (1u << QVX_IFACE_DECODER),
    &GetInterface,
    &SetLanguage,
    &GetParamCount,
    &GetParamDesc,
    &SetParamNumber,
    &SetParamString,
    nullptr,
    nullptr,
    nullptr,
    &ExecuteCommand,
    &MockQueryInfoRows,
    &MockFreeInfoRows
};

} // namespace

extern "C" {

QVX_API bool qvx_init(const QVX_HostServices* host, const QVX_PluginHeader** out_header) {
    if (!host || !out_header) return false;
    InitParams();
    g_host = host;
    g_open_count.store(0);
    g_close_count.store(0);
    g_shutdown_count.store(0);
    *out_header = &kHeader;
    return true;
}

QVX_API void qvx_shutdown(void) {
    g_shutdown_count.fetch_add(1);
    g_host = nullptr;
}

// Test inspection hooks (queried via GetProcAddress in PluginHostV7Tests).
QVX_API int32_t mock_get_open_count(void) { return g_open_count.load(); }
QVX_API int32_t mock_get_close_count(void) { return g_close_count.load(); }
QVX_API int32_t mock_get_shutdown_count(void) { return g_shutdown_count.load(); }
QVX_API int32_t mock_get_info_row_calls(void) { return g_info_row_calls.load(); }
QVX_API int32_t mock_get_info_row_frees(void) { return g_info_row_frees.load(); }
QVX_API float mock_get_float_val(void) { std::lock_guard<std::mutex> lk(g_mtx); return g_float_val; }
QVX_API const char* mock_get_last_cmd(void) { std::lock_guard<std::mutex> lk(g_mtx); return g_last_cmd.c_str(); }
QVX_API const char* mock_get_str_val(void) { std::lock_guard<std::mutex> lk(g_mtx); return g_str_val.c_str(); }

} // extern "C"
