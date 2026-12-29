#pragma once
// ============================================================================
// qvx_sdk.hpp - Pure C++23 Header-Only Plugin SDK (QVX v3.3)
// ============================================================================
// Zero <wrl> / zero QuickView/ legacy deps; -fno-exceptions / -fno-rtti safe.
// ============================================================================

#include "qvx_core.h"
#include "qvx_decoder.h"
#include "qvx_processor.h"
#include "qvx_analyzer.h"
#include "qvx_indexer.h"
#include "qvx_shell_ext.h"
#include "qvx_peek.h"

namespace qvx {

inline bool IsCancelled(const QVX_CancelToken& t) noexcept { return t.check_cancel && t.check_cancel(t.user_data); }
inline bool IsCancelled(const QVX_CancelToken* t) noexcept { return t && IsCancelled(*t); }
inline bool IsCancelled(const QVX_ProcExecuteParams* p) noexcept { return p && IsCancelled(p->cancel); }
inline bool IsCancelled(const QVX_AnalyzerInput* i) noexcept { return i && IsCancelled(i->cancel); }
inline bool IsCancelled(const QVX_IndexerQuery* q) noexcept { return q && IsCancelled(q->cancel); }

template <typename TContext, void (*DestroyFn)(TContext)>
class UniqueContext {
public:
    constexpr UniqueContext() noexcept = default;
    explicit UniqueContext(TContext ctx) noexcept : ctx_(ctx) {}
    ~UniqueContext() noexcept { Reset(); }
    UniqueContext(const UniqueContext&) = delete;
    UniqueContext& operator=(const UniqueContext&) = delete;
    UniqueContext(UniqueContext&& o) noexcept : ctx_(o.ctx_) { o.ctx_ = nullptr; }
    UniqueContext& operator=(UniqueContext&& o) noexcept {
        if (this != &o) { Reset(); ctx_ = o.ctx_; o.ctx_ = nullptr; }
        return *this;
    }
    void Reset(TContext next = nullptr) noexcept {
        if (ctx_ == next) return;
        if (ctx_ && DestroyFn) DestroyFn(ctx_);
        ctx_ = next;
    }
    [[nodiscard]] TContext Get() const noexcept { return ctx_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ctx_ != nullptr; }
private:
    TContext ctx_ = nullptr;
};

constexpr inline QVX_ParamDesc MakeToggleParam(
    const char* id, const char* label, const char* tooltip, bool default_val,
    const char* visible_for_preset = nullptr, const char* group = nullptr,
    const char* visible_if = nullptr) noexcept {
    QVX_ParamDesc d{};
    d.struct_size = sizeof(QVX_ParamDesc);
    d.id = id; d.label = label; d.tooltip = tooltip; d.group = group;
    d.visible_for_preset = visible_for_preset; d.type = QVX_PARAM_TYPE_BOOL;
    d.bool_param.default_val = default_val; d.visible_if = visible_if;
    return d;
}

constexpr inline QVX_ParamDesc MakeIntSliderParam(
    const char* id, const char* label, const char* tooltip,
    int32_t min_val, int32_t max_val, int32_t default_val,
    int32_t step = 1, const char* format_str = "%d",
    const char* visible_for_preset = nullptr, const char* group = nullptr,
    const char* visible_if = nullptr) noexcept {
    QVX_ParamDesc d{};
    d.struct_size = sizeof(QVX_ParamDesc);
    d.id = id; d.label = label; d.tooltip = tooltip; d.group = group;
    d.visible_for_preset = visible_for_preset; d.type = QVX_PARAM_TYPE_INT;
    d.int_param = {min_val, max_val, step, default_val, format_str}; d.visible_if = visible_if;
    return d;
}

constexpr inline QVX_ParamDesc MakeFloatParam(
    const char* id, const char* label, const char* tooltip,
    float min_val, float max_val, float default_val,
    float step = 0.01f, const char* format_str = "%.2f",
    const char* visible_for_preset = nullptr, const char* group = nullptr,
    const char* visible_if = nullptr) noexcept {
    QVX_ParamDesc d{};
    d.struct_size = sizeof(QVX_ParamDesc);
    d.id = id; d.label = label; d.tooltip = tooltip; d.group = group;
    d.visible_for_preset = visible_for_preset; d.type = QVX_PARAM_TYPE_FLOAT;
    d.float_param = {min_val, max_val, step, default_val, format_str}; d.visible_if = visible_if;
    return d;
}

constexpr inline QVX_ParamDesc MakeSliderParam(
    const char* id, const char* label, const char* tooltip,
    float min_val, float max_val, float default_val,
    float step = 0.01f, const char* format_str = "%.2f",
    const char* visible_for_preset = nullptr, const char* group = nullptr,
    const char* visible_if = nullptr) noexcept {
    return MakeFloatParam(id, label, tooltip, min_val, max_val, default_val,
                          step, format_str, visible_for_preset, group, visible_if);
}

constexpr inline QVX_ParamDesc MakeEnumParam(
    const char* id, const char* label, const char* tooltip,
    int32_t default_val, uint32_t option_count, const QVX_ParamOption* options,
    const char* visible_for_preset = nullptr, const char* group = nullptr,
    const char* visible_if = nullptr) noexcept {
    QVX_ParamDesc d{};
    d.struct_size = sizeof(QVX_ParamDesc);
    d.id = id; d.label = label; d.tooltip = tooltip; d.group = group;
    d.visible_for_preset = visible_for_preset; d.type = QVX_PARAM_TYPE_ENUM;
    d.enum_param = {default_val, option_count, options}; d.visible_if = visible_if;
    return d;
}

constexpr inline QVX_ParamDesc MakeStringParam(
    const char* id, const char* label, const char* tooltip,
    const char* default_val, uint32_t max_len = 256u,
    const char* visible_for_preset = nullptr, const char* group = nullptr,
    const char* visible_if = nullptr) noexcept {
    QVX_ParamDesc d{};
    d.struct_size = sizeof(QVX_ParamDesc);
    d.id = id; d.label = label; d.tooltip = tooltip; d.group = group;
    d.visible_for_preset = visible_for_preset; d.type = QVX_PARAM_TYPE_STRING;
    d.string_param = {default_val, max_len}; d.visible_if = visible_if;
    return d;
}

constexpr inline QVX_ParamDesc MakeActionParam(
    const char* id, const char* label, const char* tooltip,
    const char* visible_for_preset = nullptr, const char* group = nullptr,
    const char* visible_if = nullptr) noexcept {
    QVX_ParamDesc d{};
    d.struct_size = sizeof(QVX_ParamDesc);
    d.id = id; d.label = label; d.tooltip = tooltip; d.group = group;
    d.visible_for_preset = visible_for_preset; d.type = QVX_PARAM_TYPE_ACTION;
    d.visible_if = visible_if;
    return d;
}

} // namespace qvx
