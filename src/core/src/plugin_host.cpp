#include "qv_core/plugin_host.h"
#include "qv_core/str_util.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <new>

namespace qv::core {

namespace {

using PfnQvxInit     = bool (*)(const QVX_HostServices*, const QVX_PluginHeader**);
using PfnQvxShutdown = void (*)();

size_t ClampPow2Alignment(size_t req) noexcept {
    size_t a = std::clamp<size_t>(req, 64u, 4096u);
    size_t p = 64u;
    while (p < a && p < 4096u) p <<= 1u;
    return p;
}

uint8_t* HostAllocBuffer(void*, size_t size_bytes, size_t alignment) noexcept {
    if (size_bytes == 0u || size_bytes > kMaxQvxFrameBytes) return nullptr;
    const size_t align = ClampPow2Alignment(alignment);
    const size_t total = size_bytes + align + sizeof(void*);
    if (total < size_bytes) return nullptr;
    void* raw = ::operator new(total, std::nothrow);
    if (!raw) return nullptr;
    const uintptr_t base = reinterpret_cast<uintptr_t>(raw) + sizeof(void*);
    const uintptr_t aligned = (base + align - 1u) & ~(static_cast<uintptr_t>(align) - 1u);
    reinterpret_cast<void**>(aligned)[-1] = raw;
    return reinterpret_cast<uint8_t*>(aligned);
}

void HostFreeBuffer(void*, uint8_t* ptr) noexcept {
    if (!ptr) return;
    void* raw = reinterpret_cast<void**>(ptr)[-1];
    ::operator delete(raw);
}

bool IsValidHeaderAbi(uint32_t abi_ver) noexcept {
    const uint32_t maj = (abi_ver >> 16u) & 0xFFFFu;
    const uint32_t min = (abi_ver >> 8u) & 0xFFu;
    return maj == kRequiredAbiMajor && min == kRequiredAbiMinor;
}

struct HostPathCtx {
    std::string*       plugin_dir = nullptr;
    std::string*       data_dir = nullptr;
    void*              host_impl = nullptr;
    const std::string* plugin_id = nullptr;
};

struct CommandBindSlot {
    void*       host_impl = nullptr;
    std::string plugin_id{};
    std::string raw_cmd_id{};
};

} // namespace

void CachedDecoderDoc::Release() noexcept {
    if (ref_count.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
        if (vtable && vtable->close_document && doc) {
            std::lock_guard<std::mutex> lk(doc_mtx);
            vtable->close_document(doc);
            doc = nullptr;
        }
        if (plugin_active_docs) {
            plugin_active_docs->fetch_sub(1, std::memory_order_release);
        }
        delete this;
    }
}

void PluginHostFreeBuffer(void* alloc_ctx, void* ptr) noexcept { HostFreeBuffer(alloc_ctx, static_cast<uint8_t*>(ptr)); }

class PluginHost final : public IPluginHost {
public:
    PluginHost(IPluginLoader* loader, const IFileSystem* fs, ConfigStore* cfg_store) noexcept
        : loader_(loader), registry_(loader, fs), config_store_(cfg_store) {}

    ~PluginHost() override {
        ShutdownAllSafe();
    }

    bool ScanManifestsStatic(const std::vector<PluginRootDir>& roots,
                             std::string_view data_root_utf8,
                             std::string_view lang_bcp47) override {
        std::lock_guard<std::mutex> lk(mtx_);
        active_lang_.assign(lang_bcp47);
        return registry_.ScanManifestsStatic(roots, data_root_utf8, lang_bcp47);
    }

    void SetLanguage(std::string_view lang_bcp47) override {
        std::vector<const QVX_PluginHeader*> headers;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            active_lang_.assign(lang_bcp47);
            registry_.SetLanguage(lang_bcp47);
            for (const auto& s : slots_) {
                if (s->is_loaded && !s->shutdown_called && s->header && s->header->set_language) {
                    headers.push_back(s->header);
                }
            }
        }
        const std::string lang_z(lang_bcp47);
        for (const auto* h : headers) (void)h->set_language(lang_z.c_str());
    }

    void SetCallbacks(const PluginHostCallbacks& cb) noexcept override {
        std::lock_guard<std::mutex> lk(cb_mtx_);
        const bool all_null = !cb.on_osd && !cb.get_context_json && !cb.on_file_changed && !cb.on_host_action;
        if (all_null && cb.ctx != nullptr) {
            if (callbacks_.ctx == cb.ctx) callbacks_ = PluginHostCallbacks{};
            return;
        }
        callbacks_ = cb;
    }

    const std::vector<PluginDescriptor>& Plugins() const noexcept override { return registry_.Plugins(); }
    const PluginDescriptor* FindPlugin(std::string_view id) const noexcept override { return registry_.Find(id); }
    bool HasAnyDecoder() const noexcept override { return registry_.HasAnyDecoder(); }
    bool HasOverrideDecoder() const noexcept override { return registry_.HasOverrideDecoder(); }
    bool LastScanUsedCache() const noexcept override { return registry_.LastScanUsedCache(); }

    bool EnsurePluginLoaded(std::string_view plugin_id) override {
        if (!loader_ || shutting_down_.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        if (shutting_down_.load(std::memory_order_acquire)) return false;
        if (auto* existing = FindSlotLocked(plugin_id)) {
            return existing->is_loaded && !existing->shutdown_called;
        }
        const PluginDescriptor* desc = registry_.Find(plugin_id);
        if (!desc || desc->incompatible_abi) return false;
        if (config_store_) {
            for (const auto& pc : config_store_->Config().plugin_configs) {
                if (pc.plugin_id == plugin_id && !pc.enabled) return false;
            }
        }

        void* mod = loader_->LoadPluginModule(desc->entry_abs_path);
        if (!mod) return false;
        auto fn_init = reinterpret_cast<PfnQvxInit>(loader_->ResolveSymbol(mod, "qvx_init"));
        auto fn_shut = reinterpret_cast<PfnQvxShutdown>(loader_->ResolveSymbol(mod, "qvx_shutdown"));
        if (!fn_init || !fn_shut) {
            loader_->FreePluginModule(mod);
            return false;
        }

        auto slot = std::make_unique<LoadedSlot>();
        slot->plugin_id = desc->id;
        slot->plugin_dir = std::make_unique<std::string>(desc->plugin_dir);
        std::string data_root = registry_.DataRootUtf8();
        if (!data_root.empty()) {
            data_root.push_back('\\');
            data_root.append(SanitizePluginDataDirName(desc->id));
            (void)loader_->EnsureDirUtf8(data_root);
        }
        slot->data_dir = std::make_unique<std::string>(std::move(data_root));
        slot->path_ctx = HostPathCtx{slot->plugin_dir.get(), slot->data_dir.get(), this, &slot->plugin_id};
        slot->services = BuildHostServices(&slot->path_ctx);

        const QVX_PluginHeader* hdr = nullptr;
        const bool ok_init = fn_init(&slot->services, &hdr);
        const bool valid_hdr = ok_init && hdr &&
                               hdr->struct_size >= QVX_PLUGIN_HEADER_V3_0_SIZE &&
                               IsValidHeaderAbi(hdr->abi_version) &&
                               hdr->plugin_id && desc->id == hdr->plugin_id;
        if (!valid_hdr) {
            if (ok_init) fn_shut();
            loader_->FreePluginModule(mod);
            return false;
        }

        slot->module_handle = mod;
        slot->fn_shutdown = fn_shut;
        slot->header = hdr;
        slot->is_loaded = true;
        slot->ever_initialized = true; // NEVER FreePluginModule hereafter!
        if ((hdr->supported_interfaces & (1u << QVX_IFACE_DECODER)) != 0u && hdr->get_interface) {
            slot->decoder_vt = static_cast<const QVX_Decoder_VTable*>(
                hdr->get_interface(QVX_IFACE_DECODER, QVX_DECODER_INTERFACE_VERSION));
        }
        if (hdr->set_language && !active_lang_.empty()) {
            (void)hdr->set_language(active_lang_.c_str());
        }
        ApplyPersistedParamsLocked(*slot);
        slots_.push_back(std::move(slot));
        return true;
    }

    bool IsPluginLoaded(std::string_view plugin_id) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        const auto* s = FindSlotLocked(plugin_id);
        return s && s->is_loaded && !s->shutdown_called;
    }

    const QVX_PluginHeader* GetLoadedHeader(std::string_view plugin_id) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        const auto* s = FindSlotLocked(plugin_id);
        return (s && s->is_loaded && !s->shutdown_called) ? s->header : nullptr;
    }

    bool QueryPluginParams(std::string_view plugin_id, std::vector<PluginParamReflect>& out_params) const override {
        out_params.clear();
        std::lock_guard<std::mutex> lk(mtx_);
        const auto* s = FindSlotLocked(plugin_id);
        if (!s || !s->is_loaded || !s->header || !s->header->get_param_count || !s->header->get_param_desc) return false;
        const uint32_t cnt = std::min<uint32_t>(s->header->get_param_count(), 64u);
        out_params.reserve(cnt);
        for (uint32_t i = 0u; i < cnt; ++i) {
            const QVX_ParamDesc* pd = s->header->get_param_desc(i);
            if (!pd || pd->struct_size < QVX_PARAM_DESC_V3_0_SIZE || !pd->id) continue;
            PluginParamReflect pr{};
            pr.id.assign(pd->id);
            pr.label_utf8 = pd->label ? pd->label : pd->id;
            if (pd->tooltip) pr.tooltip_utf8.assign(pd->tooltip);
            if (pd->group) pr.group_utf8.assign(pd->group);
            if (pd->visible_for_preset) pr.visible_for_preset.assign(pd->visible_for_preset);
            if (pd->struct_size >= sizeof(QVX_ParamDesc) && pd->visible_if) {
                pr.visible_if.assign(pd->visible_if);
            }
            pr.type = pd->type;
            if (pd->type == QVX_PARAM_TYPE_BOOL) pr.bool_default = pd->bool_param.default_val;
            else if (pd->type == QVX_PARAM_TYPE_INT) {
                pr.int_min = pd->int_param.min_val; pr.int_max = pd->int_param.max_val;
                pr.int_step = std::max<int32_t>(1, pd->int_param.step); pr.int_default = pd->int_param.default_val;
                if (pd->int_param.format_str) pr.format_str.assign(pd->int_param.format_str);
            } else if (pd->type == QVX_PARAM_TYPE_FLOAT) {
                pr.float_min = pd->float_param.min_val; pr.float_max = pd->float_param.max_val;
                pr.float_step = (pd->float_param.step > 0.0f) ? pd->float_param.step : 0.05f;
                pr.float_default = pd->float_param.default_val;
                if (pd->float_param.format_str) pr.format_str.assign(pd->float_param.format_str);
            } else if (pd->type == QVX_PARAM_TYPE_ENUM) {
                pr.enum_default = pd->enum_param.default_val;
                const uint32_t oc = pd->enum_param.options ? std::min<uint32_t>(pd->enum_param.option_count, 64u) : 0u;
                for (uint32_t k = 0u; k < oc; ++k) pr.enum_options.push_back({pd->enum_param.options[k].value, pd->enum_param.options[k].label ? pd->enum_param.options[k].label : ""});
            } else if (pd->type == QVX_PARAM_TYPE_STRING) {
                if (pd->string_param.default_val) pr.str_default.assign(pd->string_param.default_val);
                pr.str_max_len = (pd->string_param.max_len > 0u) ? pd->string_param.max_len : 256u;
            }
            out_params.push_back(std::move(pr));
        }
        return true;
    }

    bool QueryPluginPresets(std::string_view plugin_id,
                            std::vector<PluginPresetReflect>& out_presets,
                            PluginSlotCaps* out_caps) const override {
        const QVX_PluginHeader* hdr = GetLoadedHeader(plugin_id);
        return QueryPluginPresetsFromHeader(hdr, out_presets, out_caps);
    }

    bool ApplyPluginParamNumber(std::string_view plugin_id, std::string_view param_id, float value) override {
        const QVX_PluginHeader* hdr = nullptr;
        { std::lock_guard<std::mutex> lk(mtx_); if (auto* s = FindSlotLocked(plugin_id); s && s->is_loaded && !s->shutdown_called) hdr = s->header; }
        if (!hdr || !hdr->set_param_number) return false;
        const bool ok = hdr->set_param_number(std::string(param_id).c_str(), value) == QVX_OK;
        if (ok) InvalidateDecoderCache(plugin_id);
        return ok;
    }

    bool ApplyPluginParamString(std::string_view plugin_id, std::string_view param_id, std::string_view val) override {
        const QVX_PluginHeader* hdr = nullptr;
        { std::lock_guard<std::mutex> lk(mtx_); if (auto* s = FindSlotLocked(plugin_id); s && s->is_loaded && !s->shutdown_called) hdr = s->header; }
        if (!hdr || !hdr->set_param_string) return false;
        const bool ok = hdr->set_param_string(std::string(param_id).c_str(), std::string(val).c_str()) == QVX_OK;
        if (ok) InvalidateDecoderCache(plugin_id);
        return ok;
    }

    size_t BindContributesToCommandBus(CommandBus& bus) override {
        std::lock_guard<std::mutex> lk(mtx_);
        bus.UnregisterByPrefix(kExtCommandPrefix);
        // Never clear cmd_bind_slots_ (append-only lifetime owned by PluginHost):
        // multiple windows share one PluginHost, so clearing would UAF prior windows' CommandBus slots.
        size_t count = 0u;
        for (const auto& p : registry_.Plugins()) {
            if (p.incompatible_abi) continue;
            if (config_store_) {
                if (const auto* pc = config_store_->Config().FindPluginConfig(p.id); pc && !pc->enabled) {
                    continue;
                }
            }
            for (const auto& c : p.commands) {
                CommandBindSlot* slot_ptr = nullptr;
                for (const auto& existing : cmd_bind_slots_) {
                    if (existing->plugin_id == p.id && existing->raw_cmd_id == c.raw_id) {
                        slot_ptr = existing.get();
                        break;
                    }
                }
                if (!slot_ptr) {
                    auto bs = std::make_unique<CommandBindSlot>();
                    bs->host_impl = this;
                    bs->plugin_id = p.id;
                    bs->raw_cmd_id = c.raw_id;
                    slot_ptr = bs.get();
                    cmd_bind_slots_.push_back(std::move(bs));
                }
                CommandDesc cd{};
                cd.key = c.id;
                cd.title_i18n_key = c.title_utf8;
                cd.icon_id = c.icon_id;
                cd.group = CommandGroup::Plugin;
                cd.required_mask = c.required_mask;
                cd.forbidden_mask = c.forbidden_mask;
                cd.user_ctx = slot_ptr;
                cd.invoke = [](void* uctx, const CommandContext& cctx) -> bool {
                    auto* b = static_cast<CommandBindSlot*>(uctx);
                    if (!b || !b->host_impl) return false;
                    return static_cast<PluginHost*>(b->host_impl)->ExecuteContributedCommand(
                               b->plugin_id, b->raw_cmd_id, cctx.param_json_utf8) == QVX_OK;
                };
                if (bus.RegisterCommand(cd) != kInvalidCommandId) {
                    ++count;
                }
            }
        }
        return count;
    }

    int32_t ExecuteContributedCommand(std::string_view plugin_id,
                                      std::string_view cmd_id,
                                      std::string_view ctx_json_utf8) override {
        if (!EnsurePluginLoaded(plugin_id)) return QVX_E_FAIL;
        const QVX_PluginHeader* hdr = GetLoadedHeader(plugin_id);
        constexpr uint32_t kNeedSize = static_cast<uint32_t>(offsetof(QVX_PluginHeader, execute_command) + sizeof(void*));
        if (!hdr || hdr->struct_size < kNeedSize || !hdr->execute_command) {
            return QVX_E_NOTIMPL;
        }
        const std::string cmd_z(cmd_id);
        const std::string ctx_z(ctx_json_utf8);
        return hdr->execute_command(cmd_z.c_str(), ctx_z.c_str());
    }

    DecoderDocLease AcquireDecoderLease(std::string_view plugin_id,
                                        std::string_view file_path_utf8,
                                        uint64_t file_size,
                                        uint64_t mtime_100ns) override {
        if (shutting_down_.load(std::memory_order_acquire) || !EnsurePluginLoaded(plugin_id)) return {};
        const QVX_Decoder_VTable* vt = nullptr;
        std::atomic<int32_t>* active_ctr = nullptr;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            LoadedSlot* s = FindSlotLocked(plugin_id);
            if (!s || !s->is_loaded || s->shutdown_called || !s->decoder_vt || !s->decoder_vt->open_document) {
                return {};
            }
            vt = s->decoder_vt;
            active_ctr = &s->active_leases;
            // Increment active_leases BEFORE releasing locks to guard against ShutdownAllSafe.
            active_ctr->fetch_add(1, std::memory_order_acq_rel);
        }

        // 1. Check 2-slot LRU cache first.
        uint64_t gen_snapshot = 0u;
        {
            std::lock_guard<std::mutex> lk(cache_mtx_);
            gen_snapshot = cache_gen_;
            for (size_t i = 0u; i < kDecoderLruCacheSlots; ++i) {
                CachedDecoderDoc* e = decoder_cache_[i];
                if (e && e->plugin_id == plugin_id && e->file_path_utf8 == file_path_utf8 &&
                    e->file_size == file_size && e->mtime_100ns == mtime_100ns) {
                    e->AddRef();
                    if (i > 0u) std::swap(decoder_cache_[0], decoder_cache_[i]);
                    active_ctr->fetch_sub(1, std::memory_order_release);
                    return DecoderDocLease(e);
                }
            }
        }

        // 2. Open document strictly OUTSIDE cache lock!
        QVX_DecoderDoc doc = nullptr;
        const std::string path_z(file_path_utf8);
        if (vt->open_document(path_z.c_str(), nullptr, 0u, &doc) != QVX_OK || !doc) {
            active_ctr->fetch_sub(1, std::memory_order_release);
            return {};
        }

        auto* entry = new (std::nothrow) CachedDecoderDoc(
            std::string(plugin_id), std::string(file_path_utf8), file_size, mtime_100ns, vt, doc, active_ctr);
        if (!entry) {
            if (vt->close_document) vt->close_document(doc);
            active_ctr->fetch_sub(1, std::memory_order_release);
            return {};
        }

        // 3. Insert into 2-slot LRU cache if generation unchanged; evict outside lock.
        CachedDecoderDoc* evicted = nullptr;
        {
            std::lock_guard<std::mutex> lk(cache_mtx_);
            if (cache_gen_ == gen_snapshot && !shutting_down_.load(std::memory_order_acquire)) {
                entry->AddRef();
                evicted = decoder_cache_[1];
                decoder_cache_[1] = decoder_cache_[0];
                decoder_cache_[0] = entry;
            }
        }
        if (evicted) evicted->Release();
        return DecoderDocLease(entry);
    }

    void InvalidateDecoderCache(std::string_view plugin_id) noexcept override {
        std::array<CachedDecoderDoc*, kDecoderLruCacheSlots> evicted{};
        size_t ecnt = 0u;
        {
            std::lock_guard<std::mutex> lk(cache_mtx_);
            ++cache_gen_;
            for (auto& slot : decoder_cache_) {
                if (slot && (plugin_id.empty() || slot->plugin_id == plugin_id)) {
                    evicted[ecnt++] = slot;
                    slot = nullptr;
                }
            }
        }
        for (size_t i = 0u; i < ecnt; ++i) evicted[i]->Release();
    }
    const PluginDescriptor* FindDecoderForExtension(std::string_view ext_lower, QVX_DecoderPriority prio, const ConfigStore* cfg_store) const noexcept override {
        return registry_.FindDecoderForExtension(ext_lower, prio, cfg_store);
    }
    const PluginDescriptor* FindPluginByInterface(uint32_t iface_id, std::string_view preferred_id, const ConfigStore* cfg_store) const noexcept override {
        return registry_.FindPluginByInterface(iface_id, preferred_id, cfg_store);
    }
    void CollectDynamicDecoderExtensions(QVX_DecoderRole role, std::vector<std::string>& out_exts) const override {
        registry_.CollectDynamicDecoderExtensions(role, out_exts);
    }
    bool DecodePluginMemoryStream(std::string_view plugin_id, std::string_view virtual_name_utf8, const uint8_t* mem_buf, size_t mem_len,
                                  uint32_t page_index, const QVX_DecoderDecodeParams& params, const QVX_CancelToken* cancel,
                                  QVX_DecoderFrame& out_frame, uint32_t* out_page_count) override {
        if (!mem_buf || mem_len == 0u || shutting_down_.load(std::memory_order_acquire) || !EnsurePluginLoaded(plugin_id)) return false;
        const QVX_Decoder_VTable* vt = nullptr; std::atomic<int32_t>* active_ctr = nullptr;
        {
            std::lock_guard<std::mutex> lk(mtx_); LoadedSlot* s = FindSlotLocked(plugin_id);
            if (!s || !s->is_loaded || s->shutdown_called || !s->decoder_vt || !s->decoder_vt->open_document || !s->decoder_vt->decode_page) return false;
            vt = s->decoder_vt; active_ctr = &s->active_leases; active_ctr->fetch_add(1, std::memory_order_acq_rel);
        }
        QVX_DecoderDoc doc = nullptr;
        const bool opened = (vt->open_document(std::string(virtual_name_utf8).c_str(), mem_buf, mem_len, &doc) == QVX_OK && doc);
        bool ok = false;
        if (opened) {
            if (out_page_count && vt->get_page_info) {
                QVX_DecoderPageInfo pi{}; pi.struct_size = sizeof(pi);
                if (vt->get_page_info(doc, page_index, &pi) == QVX_OK && pi.page_count > 0u) *out_page_count = pi.page_count;
            }
            ok = (vt->decode_page(doc, page_index, &params, cancel, &out_frame) == QVX_OK);
            if (vt->close_document) vt->close_document(doc);
        }
        active_ctr->fetch_sub(1, std::memory_order_release);
        return ok;
    }
    bool QueryPluginInfoRows(std::string_view file_path_utf8, std::string_view ext_lower, const std::atomic<bool>* cancel_flag,
                             std::vector<PluginInfoRowCopy>& out_rows) override {
        out_rows.clear();
        if (file_path_utf8.empty() || shutting_down_.load(std::memory_order_acquire)) return false;
        const auto matches = registry_.CollectMatchingInfoRowPlugins(ext_lower, config_store_);
        if (matches.empty()) return false;
        struct CancelCtx { const std::atomic<bool>* flag; std::chrono::steady_clock::time_point deadline; } cctx{cancel_flag, std::chrono::steady_clock::now() + std::chrono::milliseconds(200)};
        const QVX_CancelToken tok{[](void* c) -> bool { auto* x = static_cast<CancelCtx*>(c); return (x->flag && x->flag->load(std::memory_order_acquire)) || std::chrono::steady_clock::now() >= x->deadline; }, &cctx};
        const std::string path_z(file_path_utf8);
        for (const auto& pid : matches) {
            if (tok.check_cancel(&cctx) || !EnsurePluginLoaded(pid)) break;
            const QVX_PluginHeader* hdr = GetLoadedHeader(pid);
            if (!hdr || hdr->struct_size < QVX_PLUGIN_HEADER_V3_3_INFO_ROWS_SIZE || !hdr->query_info_rows || !hdr->free_info_rows) continue;
            QVX_InfoRowList list{}; list.struct_size = sizeof(list);
            if (hdr->query_info_rows(path_z.c_str(), &tok, &list) == QVX_OK && list.rows) {
                const uint32_t rc = std::min<uint32_t>(list.row_count, 64u);
                for (uint32_t i = 0u; i < rc; ++i) {
                    const auto& row = list.rows[i];
                    if (row.struct_size < sizeof(QVX_InfoRow) || !row.key_utf8 || !row.value_utf8) continue;
                    out_rows.push_back({row.key_utf8, row.value_utf8, row.copy_utf8 ? row.copy_utf8 : row.value_utf8});
                }
                hdr->free_info_rows(&list);
            }
        }
        return !out_rows.empty();
    }
    void ShutdownAllSafe() noexcept override {
        shutting_down_.store(true, std::memory_order_release);
        InvalidateDecoderCache({});
        std::vector<PfnQvxShutdown> to_shutdown;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& s : slots_) {
                if (!s->ever_initialized || s->shutdown_called || !s->fn_shutdown) continue;
                if (s->active_leases.load(std::memory_order_acquire) > 0) { s->skipped_shutdown = true; continue; }
                s->shutdown_called = true; s->is_loaded = false;
                to_shutdown.push_back(s->fn_shutdown);
            }
        }
        for (auto fn : to_shutdown) fn(); // NEVER FreePluginModule on initialized plugins.
    }
    size_t InitializedModuleCount() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_); size_t n = 0u;
        for (const auto& s : slots_) if (s->ever_initialized) ++n;
        return n;
    }
    int32_t ActiveLeaseCount(std::string_view plugin_id) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        const auto* s = FindSlotLocked(plugin_id);
        return s ? s->active_leases.load(std::memory_order_acquire) : 0;
    }
    bool DidSkipShutdownForActiveLease(std::string_view plugin_id) const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        const auto* s = FindSlotLocked(plugin_id);
        return s && s->skipped_shutdown;
    }
    const QVX_HostServices* HostServices() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        return slots_.empty() ? nullptr : &slots_.front()->services;
    }

private:
    struct LoadedSlot {
        std::string plugin_id{}; std::unique_ptr<std::string> plugin_dir{}; std::unique_ptr<std::string> data_dir{};
        HostPathCtx path_ctx{}; QVX_HostServices services{}; void* module_handle = nullptr;
        PfnQvxShutdown fn_shutdown = nullptr; const QVX_PluginHeader* header = nullptr; const QVX_Decoder_VTable* decoder_vt = nullptr;
        bool is_loaded = false, ever_initialized = false, shutdown_called = false, skipped_shutdown = false;
        std::atomic<int32_t> active_leases{0};
    };

    LoadedSlot* FindSlotLocked(std::string_view id) const noexcept {
        for (const auto& s : slots_) if (s->plugin_id == id) return s.get();
        return nullptr;
    }

    void ApplyPersistedParamsLocked(const LoadedSlot& slot) noexcept {
        if (!config_store_ || !slot.header) return;
        for (const auto& pc : config_store_->Config().plugin_configs) {
            if (pc.plugin_id != slot.plugin_id) continue;
            for (const auto& pr : pc.params) {
                if (pr.is_string && slot.header->set_param_string) {
                    (void)slot.header->set_param_string(pr.key.c_str(), pr.str_val.c_str());
                } else if (!pr.is_string && slot.header->set_param_number) {
                    (void)slot.header->set_param_number(pr.key.c_str(), pr.num_val);
                }
            }
            break;
        }
    }

    static QVX_HostServices BuildHostServices(HostPathCtx* pctx) noexcept {
        QVX_HostServices hs{};
        hs.struct_size = sizeof(QVX_HostServices); hs.abi_version = QVX_ABI_VERSION_CURRENT;
        hs.get_plugin_dir = [](void* c) -> const char* { auto* p = static_cast<HostPathCtx*>(c); return (p && p->plugin_dir) ? p->plugin_dir->c_str() : ""; };
        hs.get_data_dir = [](void* c) -> const char* { auto* p = static_cast<HostPathCtx*>(c); return (p && p->data_dir) ? p->data_dir->c_str() : ""; };
        hs.alloc_buffer = &HostAllocBuffer; hs.free_buffer = &HostFreeBuffer;
        hs.log = [](void*, int32_t, const char*) {}; hs.host_ctx = pctx;
        hs.show_osd = [](void* c, const char* utf8, uint32_t dur_ms, float prog, bool crit) {
            auto* p = static_cast<HostPathCtx*>(c); if (!p || !p->host_impl || !utf8) return;
            auto* self = static_cast<PluginHost*>(p->host_impl); std::lock_guard<std::mutex> lk(self->cb_mtx_);
            if (self->callbacks_.on_osd) self->callbacks_.on_osd(self->callbacks_.ctx, utf8, dur_ms, prog, crit);
        };
        hs.get_context_json = [](void* c, char* out, uint32_t cap) -> int32_t {
            auto* p = static_cast<HostPathCtx*>(c); if (!p || !p->host_impl || !out || cap == 0u) return QVX_E_INVALIDARG;
            auto* self = static_cast<PluginHost*>(p->host_impl); std::lock_guard<std::mutex> lk(self->cb_mtx_);
            return self->callbacks_.get_context_json ? self->callbacks_.get_context_json(self->callbacks_.ctx, out, cap) : QVX_E_NOTIMPL;
        };
        hs.notify_file_changed = [](void* c, const char* utf8) {
            auto* p = static_cast<HostPathCtx*>(c); if (!p || !p->host_impl || !utf8) return;
            auto* self = static_cast<PluginHost*>(p->host_impl); std::lock_guard<std::mutex> lk(self->cb_mtx_);
            if (self->callbacks_.on_file_changed) self->callbacks_.on_file_changed(self->callbacks_.ctx, utf8);
        };
        hs.request_host_action = [](void* c, const char* action, const char* json) -> int32_t {
            auto* p = static_cast<HostPathCtx*>(c); if (!p || !p->host_impl || !p->plugin_id || !action) return QVX_E_INVALIDARG;
            auto* self = static_cast<PluginHost*>(p->host_impl);
            decltype(PluginHostCallbacks::on_host_action) fn = nullptr; void* uctx = nullptr;
            { std::lock_guard<std::mutex> lk(self->cb_mtx_); fn = self->callbacks_.on_host_action; uctx = self->callbacks_.ctx; }
            return fn ? fn(uctx, *p->plugin_id, action, json ? json : "") : QVX_E_NOTIMPL;
        };
        return hs;
    }

    IPluginLoader*                                loader_ = nullptr;
    PluginRegistry                                registry_;
    ConfigStore*                                  config_store_ = nullptr;
    std::string                                   active_lang_{"en-US"};
    mutable std::mutex                            mtx_;
    std::vector<std::unique_ptr<LoadedSlot>>      slots_;
    std::vector<std::unique_ptr<CommandBindSlot>> cmd_bind_slots_;
    std::mutex                                    cb_mtx_;
    PluginHostCallbacks                           callbacks_{};
    std::mutex                                    cache_mtx_;
    uint64_t                                      cache_gen_ = 1u;
    std::array<CachedDecoderDoc*, kDecoderLruCacheSlots> decoder_cache_{};
    std::atomic<bool>                             shutting_down_{false};
};

std::unique_ptr<IPluginHost> CreatePluginHost(IPluginLoader* loader,
                                              const IFileSystem* fs,
                                              ConfigStore* config_store) {
    return std::make_unique<PluginHost>(loader, fs, config_store);
}

} // namespace qv::core
