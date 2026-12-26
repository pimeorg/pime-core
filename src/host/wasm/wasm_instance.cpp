/*
 * WAMR-backed WASM plugin runtime. Third-party headers are confined to this
 * directory; everything crossing into the core goes through PluginInstance.
 *
 * Data model: frames and capability requests/responses are CBOR, exactly as in
 * the native and Lua runtimes. The guest gets a scratch region for input and
 * one pooled output buffer per instance; both are re-used across calls.
 */
#include "plugin_instance.hpp"

#include <wasm_export.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "capabilities/cap_context.hpp"
#include "codec/cbor.hpp"
#include "platform/platform.hpp"

namespace pime::host {

class WasmInstance;

WasmInstance* own(wasm_exec_env_t env);

namespace {

using codec::Value;

constexpr uint32_t kMinimumOut = 64 * 1024;
constexpr uint32_t kMaxFrame = 16 * 1024 * 1024;

std::once_flag g_once;
extern NativeSymbol g_symbols[];
constexpr uint32_t g_symbol_count = 38;

}  // namespace

class WasmInstance : public PluginInstance {
public:
    WasmInstance(std::string dir, const cap::PluginCapContext* caps,
                 HostBridge* bridge, std::string alias, uint64_t generation,
                 uint32_t max_frame, uint32_t memory_mb)
        : dir_(std::move(dir)),
          caps_(caps),
          bridge_(bridge),
          alias_(std::move(alias)),
          generation_(generation),
          max_frame_(max_frame ? max_frame : kMinimumOut),
          memory_mb_(memory_mb) {}

    ~WasmInstance() override { shutdown(); }

    pime_status init(const std::vector<uint8_t>& config) override {
        std::call_once(g_once, [] {
            wasm_runtime_init();
            wasm_runtime_register_natives(
                "env", g_symbols, g_symbol_count);
        });

        std::vector<uint8_t> bytes;
        const std::string path = platform::path_join(dir_, "plugin.wasm");
        pime_status st = platform::read_file(path, &bytes);
        if (st != PIME_OK) return st;
        if (bytes.empty()) return PIME_CORRUPT;

        char error[256] = {};
        module_ = wasm_runtime_load(bytes.data(), static_cast<uint32_t>(bytes.size()),
                                    error, sizeof(error));
        if (!module_) return PIME_CORRUPT;

        /* No fixed app heap: plugins allocate from the linear memory grown on
         * demand by pime_host_alloc (and the core uses the same allocator for
         * frame buffers). The manifest memory_mb is the dynamic cap. */
        instance_ = wasm_runtime_instantiate(module_, 64 * 1024, 0, error,
                                             sizeof(error));
        if (!instance_) {
            wasm_runtime_unload(module_);
            module_ = nullptr;
            return PIME_CORRUPT;
        }
        if (!init_allocator()) {
            wasm_runtime_deinstantiate(instance_);
            instance_ = nullptr;
            wasm_runtime_unload(module_);
            module_ = nullptr;
            return PIME_CORRUPT;
        }

        func_init_ = wasm_runtime_lookup_function(instance_, "pime_init");
        func_process_ = wasm_runtime_lookup_function(instance_, "pime_process");
        func_event_ = wasm_runtime_lookup_function(instance_, "pime_on_event");
        func_shutdown_ = wasm_runtime_lookup_function(instance_, "pime_shutdown");
        func_scratch_ptr_ =
            wasm_runtime_lookup_function(instance_, "pime_scratch_ptr");
        func_scratch_cap_ =
            wasm_runtime_lookup_function(instance_, "pime_scratch_cap");
        if (!func_init_ || !func_process_) return PIME_CORRUPT;

        exec_env_ = wasm_runtime_create_exec_env(instance_, 64 * 1024);
        if (!exec_env_) return PIME_NO_MEMORY;
        wasm_runtime_set_user_data(exec_env_, this);

        scratch_ptr_ = call_u32(func_scratch_ptr_);
        scratch_cap_ = call_u32(func_scratch_cap_);

        out_cap_ = std::min(std::max(max_frame_, kMinimumOut), kMaxFrame);
        out_offset_ = guest_alloc(out_cap_, 8);
        out_len_offset_ = guest_alloc(sizeof(uint32_t), 8);
        if (!out_offset_ || !out_len_offset_) return PIME_NO_MEMORY;

        const uint32_t config_offset =
            copy_in(config.data(), static_cast<uint32_t>(config.size()));
        if (!config_offset && !config.empty()) return PIME_NO_MEMORY;
        uint32_t argv[2] = {config_offset, static_cast<uint32_t>(config.size())};
        if (!wasm_runtime_call_wasm(exec_env_, func_init_, 2, argv))
            return PIME_CORRUPT;
        return static_cast<pime_status>(argv[0]);
    }

    pime_status process(const uint8_t* in, uint32_t in_len,
                        std::vector<uint8_t>* out) override {
        const uint8_t* ptr = nullptr;
        uint32_t len = 0;
        const pime_status st = call_frame_view(func_process_, in, in_len, &ptr, &len);
        if (st != PIME_OK) return st;
        out->assign(ptr, ptr + len);
        return PIME_OK;
    }

    pime_status process_view(const uint8_t* in, uint32_t in_len,
                             std::vector<uint8_t>*, const uint8_t** out_ptr,
                             uint32_t* out_len) override {
        return call_frame_view(func_process_, in, in_len, out_ptr, out_len);
    }

    pime_status on_event(const uint8_t* evt, uint32_t evt_len,
                         std::vector<uint8_t>* out) override {
        if (!func_event_) return PIME_UNSUPPORTED;
        const uint8_t* ptr = nullptr;
        uint32_t len = 0;
        const pime_status st = call_frame_view(func_event_, evt, evt_len, &ptr, &len);
        if (st != PIME_OK) return st;
        out->assign(ptr, ptr + len);
        return PIME_OK;
    }

    void set_session(uint64_t session_id, bool secure,
                     uint32_t host_caps) override {
        session_id_ = session_id;
        secure_ = secure;
        host_caps_ = host_caps;
    }

    void shutdown() override {
        if (instance_ && exec_env_ && func_shutdown_) {
            uint32_t argv[1] = {0};
            wasm_runtime_call_wasm(exec_env_, func_shutdown_, 0, argv);
        }
        if (exec_env_) {
            wasm_runtime_destroy_exec_env(exec_env_);
            exec_env_ = nullptr;
        }
        if (instance_) {
            wasm_runtime_deinstantiate(instance_);
            instance_ = nullptr;
        }
        native_mem_base_ = nullptr;
        if (module_) {
            wasm_runtime_unload(module_);
            module_ = nullptr;
        }
    }

    bool alive() const override { return instance_ != nullptr; }

    /* Plugin-facing dynamic memory (pime_host_alloc/free). */
    uint32_t host_alloc(uint32_t size, uint32_t align) {
        return guest_alloc(size, align);
    }
    void host_free(uint32_t offset) { guest_free(offset); }

    /* ---- bridge helpers used by host imports --------------------------- */

    HostCallContext context() const {
        HostCallContext call;
        call.alias = alias_;
        call.generation = generation_;
        call.session_id = session_id_;
        call.secure = secure_;
        call.host_caps = host_caps_;
        call.caps = caps_;
        call.instance = const_cast<WasmInstance*>(this);
        return call;
    }

    pime_status invoke_raw(HostKind kind, uint8_t op, const uint8_t* in,
                           uint32_t in_len, std::vector<uint8_t>* reply) {
        return bridge_->invoke(context(), kind, op, in, in_len, reply);
    }

    /* Invokes and decodes {status, result, error}. */
    pime_status invoke_value(HostKind kind, uint8_t op, const Value& request,
                             Value* result) {
        std::vector<uint8_t> encoded;
        codec::encode(request, &encoded);
        std::vector<uint8_t> reply;
        pime_status st = invoke_raw(kind, op, encoded.data(),
                                    static_cast<uint32_t>(encoded.size()),
                                    &reply);
        *result = Value::null();
        Value envelope;
        if (!reply.empty() &&
            codec::decode(reply.data(), reply.size(), &envelope) == PIME_OK) {
            if (const Value* status = envelope.find("status");
                status && status->is_number())
                st = static_cast<pime_status>(status->as_uint());
            if (const Value* value = envelope.find("result"))
                *result = *value;
        }
        return st;
    }

    uint32_t id_from(HostKind kind, uint8_t op, const Value& request,
                     const char* field) {
        Value result;
        if (invoke_value(kind, op, request, &result) != PIME_OK) return 0;
        const Value* value = result.find(field);
        return static_cast<uint32_t>(
            value && value->is_number() ? value->as_uint() : result.as_uint());
    }

    /* Copies a reply envelope into the guest buffer. */
    static pime_status copy_envelope(const std::vector<uint8_t>& reply,
                                     uint8_t* out, uint32_t cap,
                                     uint32_t* out_len, pime_status status) {
        if (out_len) *out_len = static_cast<uint32_t>(reply.size());
        if (reply.size() > cap) return PIME_BUFFER_TOO_SMALL;
        if (!reply.empty()) {
            if (!out) return PIME_INVALID;
            std::memcpy(out, reply.data(), reply.size());
        }
        return status;
    }

    pime_status emit(uint64_t session_id, const uint8_t* data, uint32_t len) {
        return bridge_->emit(session_id, alias_, generation_, data, len);
    }

    /* Asset map: put the asset bytes in guest linear memory exactly once and
     * hand the guest the offset as a pointer. No separate host buffer, no
     * per-chunk CBOR copies; the plugin reads the data in place. */
    pime_status map_asset(const uint8_t* in, uint32_t in_len, uint8_t* out,
                          uint32_t cap, uint32_t* out_len) {
        auto fail = [&](pime_status code) -> pime_status {
            Value response = Value::map_v();
            response.set("status", Value::uint_v(static_cast<uint64_t>(code)));
            Value error = Value::map_v();
            error.set("code", Value::uint_v(static_cast<uint64_t>(code)));
            error.set("message", Value::text_v("asset map failed"));
            response.set("error", std::move(error));
            std::vector<uint8_t> reply;
            codec::encode(response, &reply);
            return copy_envelope(reply, out, cap, out_len, code);
        };
        if (!instance_) return PIME_CLOSED;
        Value request = Value::map_v();
        if (in_len) {
            if (!in) return PIME_INVALID;
            if (codec::decode(in, in_len, &request) != PIME_OK ||
                !request.is_map())
                return PIME_INVALID;
        }
        const Value* hv = request.find("handle");
        if (!hv) hv = request.find("h");
        const uint64_t handle = (hv && hv->is_number()) ? hv->as_uint() : 0;
        /* Permission + size: the Size op runs the same capability check and
         * does not read the payload. */
        std::vector<uint8_t> meta;
        pime_status st =
            invoke_raw(HostKind::Asset, static_cast<uint8_t>(AssetOp::Size),
                       in, in_len, &meta);
        if (st != PIME_OK) return copy_envelope(meta, out, cap, out_len, st);
        uint64_t asize = 0;
        Value envelope;
        if (codec::decode(meta.data(), meta.size(), &envelope) == PIME_OK) {
            const Value* result = envelope.find("result");
            const Value* size = result ? result->find("size") : nullptr;
            if (size && size->is_number()) asize = size->as_uint();
        }
        if (handle == 0 || asize == 0 || asize > 0xFFFFFFFFull)
            return fail(PIME_INVALID);
        const uint32_t off = guest_alloc(static_cast<uint32_t>(asize), 8);
        if (!off) return fail(PIME_NO_MEMORY);
        void* native = wasm_runtime_addr_app_to_native(instance_, off);
        if (!native) {
            guest_free(off);
            return fail(PIME_NO_MEMORY);
        }
        uint32_t got = 0;
        st = bridge_->asset_stream(handle, native, static_cast<uint32_t>(asize),
                                   &got);
        if (st != PIME_OK || got != asize) {
            guest_free(off);
            return fail(st != PIME_OK ? st : PIME_IO);
        }
        Value response = Value::map_v();
        response.set("status", Value::uint_v(0));
        Value result = Value::map_v();
        result.set("ptr",
                   Value::uint_v(static_cast<uint64_t>(
                       static_cast<uint32_t>(off))));
        result.set("size", Value::uint_v(asize));
        response.set("result", std::move(result));
        std::vector<uint8_t> reply;
        codec::encode(response, &reply);
        return copy_envelope(reply, out, cap, out_len, PIME_OK);
    }

    /* Direct zero-allocation AssetOp::Read straight into guest linear memory. */
    pime_status read_asset(const uint8_t* in, uint32_t in_len, uint8_t* out,
                           uint32_t cap, uint32_t* out_len, bool* handled) {
        *handled = false;
        if (!instance_ || !in || in_len == 0) return PIME_INVALID;
        auto read_arg = [](const uint8_t** pp, const uint8_t* e, uint8_t info,
                           uint64_t* val) -> bool {
            if (info < 24) {
                *val = info;
                return true;
            }
            size_t n = 0;
            if (info == 24) n = 1;
            else if (info == 25) n = 2;
            else if (info == 26) n = 4;
            else if (info == 27) n = 8;
            else return false;
            if (static_cast<size_t>(e - *pp) < n) return false;
            uint64_t v = 0;
            for (size_t i = 0; i < n; ++i) v = (v << 8) | (*pp)[i];
            *pp += n;
            *val = v;
            return true;
        };
        const uint8_t* p = in;
        const uint8_t* e = in + in_len;
        const uint8_t init = *p++;
        if ((init >> 5) != 5) return PIME_INVALID;
        uint64_t pairs = 0;
        if (!read_arg(&p, e, init & 0x1F, &pairs) || pairs > 8)
            return PIME_INVALID;
        uint64_t handle = 0;
        uint64_t offset = 0;
        uint64_t length = 65536;
        for (uint64_t i = 0; i < pairs; ++i) {
            if (p >= e) return PIME_INVALID;
            const uint8_t kh = *p++;
            if ((kh >> 5) != 3) return PIME_INVALID;
            uint64_t klen = 0;
            if (!read_arg(&p, e, kh & 0x1F, &klen) ||
                static_cast<uint64_t>(e - p) < klen)
                return PIME_INVALID;
            const char* kptr = reinterpret_cast<const char*>(p);
            p += klen;
            if (p >= e) return PIME_INVALID;
            const uint8_t vh = *p++;
            if ((vh >> 5) != 0) return PIME_INVALID;
            uint64_t v = 0;
            if (!read_arg(&p, e, vh & 0x1F, &v)) return PIME_INVALID;
            if ((klen == 6 && std::memcmp(kptr, "handle", 6) == 0) ||
                (klen == 1 && kptr[0] == 'h')) {
                handle = v;
            } else if (klen == 6 && std::memcmp(kptr, "offset", 6) == 0) {
                offset = v;
            } else if (klen == 3 && std::memcmp(kptr, "len", 3) == 0) {
                length = v;
            } else {
                return PIME_INVALID;
            }
        }
        if (p != e || length == 0 || length > 4u * 1024u * 1024u ||
            offset > 0xFFFFFFFFull)
            return PIME_INVALID;
        if (bridge_->check(context(), "asset.read") != PIME_OK)
            return PIME_DENIED;
        uint32_t total_size = 0;
        if (bridge_->asset_size(handle, &total_size) != PIME_OK ||
            offset > total_size)
            return PIME_INVALID;
        const uint32_t rem = total_size - static_cast<uint32_t>(offset);
        const uint32_t take =
            rem < static_cast<uint32_t>(length) ? rem
                                                : static_cast<uint32_t>(length);
        uint8_t hdr[24] = {
            0xA2,
            0x66, 's', 't', 'a', 't', 'u', 's',
            0x00,
            0x66, 'r', 'e', 's', 'u', 'l', 't',
        };
        uint32_t hdr_len = 16;
        if (take < 24) {
            hdr[hdr_len++] = static_cast<uint8_t>(0x40 | take);
        } else if (take < 0x100) {
            hdr[hdr_len++] = 0x58;
            hdr[hdr_len++] = static_cast<uint8_t>(take);
        } else if (take < 0x10000) {
            hdr[hdr_len++] = 0x59;
            hdr[hdr_len++] = static_cast<uint8_t>(take >> 8);
            hdr[hdr_len++] = static_cast<uint8_t>(take);
        } else {
            hdr[hdr_len++] = 0x5A;
            hdr[hdr_len++] = static_cast<uint8_t>(take >> 24);
            hdr[hdr_len++] = static_cast<uint8_t>(take >> 16);
            hdr[hdr_len++] = static_cast<uint8_t>(take >> 8);
            hdr[hdr_len++] = static_cast<uint8_t>(take);
        }
        const uint32_t total_reply = hdr_len + take;
        *handled = true;
        if (out_len) *out_len = total_reply;
        if (total_reply > cap) return PIME_BUFFER_TOO_SMALL;
        if (!out) return PIME_INVALID;
        std::memcpy(out, hdr, hdr_len);
        if (take > 0) {
            uint32_t got = 0;
            const pime_status st = bridge_->asset_read(
                context(), handle, static_cast<uint32_t>(offset), take,
                out + hdr_len, cap - hdr_len, &got);
            if (st != PIME_OK || got != take) {
                *handled = false;
                return st;
            }
        }
        return PIME_OK;
    }

    pime_status time_query_direct(uint32_t kind, uint64_t* out) {
        return bridge_->time_query(context(), kind, out);
    }

    /* Direct zero-Value fast path for StoreOp::Get/Set/Del/Scan/Flush straight
     * into guest linear memory. Falls back to invoke_raw on unknown keys/ops. */
    pime_status store_direct(uint8_t op, const uint8_t* in, uint32_t in_len,
                             uint8_t* out, uint32_t cap, uint32_t* out_len,
                             bool* handled) {
        *handled = false;
        const auto sop = static_cast<StoreOp>(op);
        if (sop != StoreOp::Get && sop != StoreOp::Set &&
            sop != StoreOp::Del && sop != StoreOp::Scan &&
            sop != StoreOp::Flush) {
            return PIME_OK;
        }
        auto read_arg = [](const uint8_t** pp, const uint8_t* e, uint8_t info,
                           uint64_t* val) -> bool {
            if (info < 24) { *val = info; return true; }
            size_t n = (info == 24) ? 1 : (info == 25) ? 2 : (info == 26) ? 4 : (info == 27) ? 8 : 0;
            if (!n || static_cast<size_t>(e - *pp) < n) return false;
            uint64_t v = 0;
            for (size_t i = 0; i < n; ++i) v = (v << 8) | (*pp)[i];
            *pp += n;
            *val = v;
            return true;
        };
        auto put_head = [](uint8_t* buf, uint32_t cap_b, uint32_t* pos,
                           uint8_t major, uint64_t v) {
            auto push = [&](uint8_t b) {
                if (*pos < cap_b && buf) buf[*pos] = b;
                ++(*pos);
            };
            const uint8_t m = static_cast<uint8_t>(major << 5);
            if (v < 24) {
                push(static_cast<uint8_t>(m | v));
            } else if (v <= 0xff) {
                push(static_cast<uint8_t>(m | 24));
                push(static_cast<uint8_t>(v));
            } else if (v <= 0xffff) {
                push(static_cast<uint8_t>(m | 25));
                push(static_cast<uint8_t>(v >> 8));
                push(static_cast<uint8_t>(v));
            } else {
                push(static_cast<uint8_t>(m | 26));
                for (int s = 24; s >= 0; s -= 8)
                    push(static_cast<uint8_t>(v >> s));
            }
        };
        auto put_bytes = [](uint8_t* buf, uint32_t cap_b, uint32_t* pos,
                            const void* src, size_t n) {
            if (n > 0 && buf && *pos + n <= cap_b) {
                std::memcpy(buf + *pos, src, n);
            }
            *pos += static_cast<uint32_t>(n);
        };
        auto put_text = [&](uint8_t* buf, uint32_t cap_b, uint32_t* pos,
                            std::string_view s) {
            put_head(buf, cap_b, pos, 3, s.size());
            put_bytes(buf, cap_b, pos, s.data(), s.size());
        };

        std::string_view key_sv;
        std::string_view val_sv;
        std::string_view prefix_sv;
        uint64_t limit = 1000;
        bool has_val = false;
        if (in_len > 0) {
            if (!in) return PIME_INVALID;
            const uint8_t* p = in;
            const uint8_t* e = in + in_len;
            const uint8_t init = *p++;
            if ((init >> 5) != 5) return PIME_OK;
            uint64_t pairs = 0;
            if (!read_arg(&p, e, init & 0x1F, &pairs) || pairs > 8) return PIME_OK;
            for (uint64_t i = 0; i < pairs; ++i) {
                if (p >= e) return PIME_OK;
                const uint8_t kh = *p++;
                if ((kh >> 5) != 3) return PIME_OK;
                uint64_t klen = 0;
                if (!read_arg(&p, e, kh & 0x1F, &klen) ||
                    static_cast<uint64_t>(e - p) < klen) return PIME_OK;
                const std::string_view k(reinterpret_cast<const char*>(p),
                                         static_cast<size_t>(klen));
                p += static_cast<size_t>(klen);
                if (p >= e) return PIME_OK;
                const uint8_t vh = *p++;
                const uint8_t vm = vh >> 5;
                uint64_t varg = 0;
                if (!read_arg(&p, e, vh & 0x1F, &varg)) return PIME_OK;
                if (vm == 3 || vm == 2) {
                    if (varg > static_cast<uint64_t>(e - p)) return PIME_OK;
                    const std::string_view sv(reinterpret_cast<const char*>(p),
                                              static_cast<size_t>(varg));
                    p += static_cast<size_t>(varg);
                    if (k == "key" || k == "k") key_sv = sv;
                    else if (k == "value" || k == "v") { val_sv = sv; has_val = true; }
                    else if (k == "prefix") prefix_sv = sv;
                    else return PIME_OK;
                } else if (vm == 0 && k == "limit") {
                    limit = varg;
                } else {
                    return PIME_OK;
                }
            }
            if (p != e) return PIME_OK;
        }

        const HostCallContext ctx = context();
        if (sop == StoreOp::Get) {
            std::string val;
            bool found = false;
            const pime_status st = bridge_->store_get_direct(ctx, key_sv, &val, &found);
            if (st != PIME_OK) return PIME_OK; /* fallback encodes error envelope */
            *handled = true;
            uint32_t pos = 0;
            static constexpr uint8_t kPrefix[16] = {
                0xA2, 0x66, 's','t','a','t','u','s', 0x00,
                0x66, 'r','e','s','u','l','t'
            };
            put_bytes(out, cap, &pos, kPrefix, 16);
            put_head(out, cap, &pos, 5, 2);
            put_text(out, cap, &pos, "found");
            const uint8_t bf = found ? 0xF5 : 0xF4;
            put_bytes(out, cap, &pos, &bf, 1);
            put_text(out, cap, &pos, "value");
            put_text(out, cap, &pos, val);
            if (out_len) *out_len = pos;
            return pos > cap ? PIME_BUFFER_TOO_SMALL : PIME_OK;
        }
        if (sop == StoreOp::Set) {
            if (!has_val) return PIME_OK;
            const pime_status st = bridge_->store_set_direct(ctx, key_sv, std::string(val_sv));
            if (st != PIME_OK) return PIME_OK;
            *handled = true;
            static constexpr uint8_t kOkEmptyMap[17] = {
                0xA2, 0x66, 's','t','a','t','u','s', 0x00,
                0x66, 'r','e','s','u','l','t', 0xA0
            };
            if (out_len) *out_len = 17;
            if (17 > cap) return PIME_BUFFER_TOO_SMALL;
            if (!out) return PIME_INVALID;
            std::memcpy(out, kOkEmptyMap, 17);
            return PIME_OK;
        }
        if (sop == StoreOp::Del) {
            bool deleted = false;
            const pime_status st = bridge_->store_del_direct(ctx, key_sv, &deleted);
            if (st != PIME_OK) return PIME_OK;
            *handled = true;
            uint32_t pos = 0;
            static constexpr uint8_t kPrefix[16] = {
                0xA2, 0x66, 's','t','a','t','u','s', 0x00,
                0x66, 'r','e','s','u','l','t'
            };
            put_bytes(out, cap, &pos, kPrefix, 16);
            put_head(out, cap, &pos, 5, 1);
            put_text(out, cap, &pos, "deleted");
            const uint8_t bd = deleted ? 0xF5 : 0xF4;
            put_bytes(out, cap, &pos, &bd, 1);
            if (out_len) *out_len = pos;
            return pos > cap ? PIME_BUFFER_TOO_SMALL : PIME_OK;
        }
        if (sop == StoreOp::Scan) {
            std::vector<std::pair<std::string, std::string>> items;
            const pime_status st = bridge_->store_scan_direct(
                ctx, prefix_sv, static_cast<uint32_t>(limit), &items);
            if (st != PIME_OK) return PIME_OK;
            *handled = true;
            if (items.empty()) {
                static constexpr uint8_t kOkEmptyArr[17] = {
                    0xA2, 0x66, 's','t','a','t','u','s', 0x00,
                    0x66, 'r','e','s','u','l','t', 0x80
                };
                if (out_len) *out_len = 17;
                if (17 > cap) return PIME_BUFFER_TOO_SMALL;
                if (!out) return PIME_INVALID;
                std::memcpy(out, kOkEmptyArr, 17);
                return PIME_OK;
            }
            uint32_t pos = 0;
            static constexpr uint8_t kPrefix[16] = {
                0xA2, 0x66, 's','t','a','t','u','s', 0x00,
                0x66, 'r','e','s','u','l','t'
            };
            put_bytes(out, cap, &pos, kPrefix, 16);
            put_head(out, cap, &pos, 4, items.size());
            for (const auto& kv : items) {
                static constexpr uint8_t kItemHead[3] = {0xA2, 0x61, 'k'};
                put_bytes(out, cap, &pos, kItemHead, 3);
                put_text(out, cap, &pos, kv.first);
                static constexpr uint8_t kValHead[2] = {0x61, 'v'};
                put_bytes(out, cap, &pos, kValHead, 2);
                put_text(out, cap, &pos, kv.second);
            }
            if (out_len) *out_len = pos;
            return pos > cap ? PIME_BUFFER_TOO_SMALL : PIME_OK;
        }
        if (sop == StoreOp::Flush) {
            const pime_status st = bridge_->store_flush_direct(ctx);
            if (st != PIME_OK) return PIME_OK;
            *handled = true;
            static constexpr uint8_t kOkEmptyMap[17] = {
                0xA2, 0x66, 's','t','a','t','u','s', 0x00,
                0x66, 'r','e','s','u','l','t', 0xA0
            };
            if (out_len) *out_len = 17;
            if (17 > cap) return PIME_BUFFER_TOO_SMALL;
            if (!out) return PIME_INVALID;
            std::memcpy(out, kOkEmptyMap, 17);
            return PIME_OK;
        }
        return PIME_OK;
    }

    static WasmInstance* from(wasm_exec_env_t env) { return own(env); }

private:
    uint8_t* mem_ptr(uint64_t offset) const {
        return native_mem_base_ ? (native_mem_base_ + offset)
                                : static_cast<uint8_t*>(
                                      wasm_runtime_addr_app_to_native(
                                          instance_, offset));
    }

    void refresh_mem_base() {
        native_mem_base_ = instance_
                               ? static_cast<uint8_t*>(
                                     wasm_runtime_addr_app_to_native(instance_, 0))
                               : nullptr;
    }

    pime_status call_frame_view(wasm_function_inst_t func, const uint8_t* in,
                                uint32_t in_len, const uint8_t** out_ptr,
                                uint32_t* out_size) {
        if (!instance_ || !exec_env_ || !func) return PIME_CLOSED;
        uint64_t in_offset = 0;
        if (in_len && in) {
            if (scratch_ptr_ && scratch_cap_ >= in_len) {
                std::memcpy(mem_ptr(scratch_ptr_), in, in_len);
                in_offset = scratch_ptr_;
            } else {
                if (in_len > in_cap_) {
                    if (in_offset_) guest_free(static_cast<uint32_t>(in_offset_));
                    const uint32_t next_cap = std::max(in_len, in_cap_ * 2);
                    in_offset_ = guest_alloc(next_cap, 8);
                    in_cap_ = in_offset_ ? next_cap : 0;
                }
                if (!in_offset_) return PIME_NO_MEMORY;
                in_offset = in_offset_;
                std::memcpy(mem_ptr(in_offset), in, in_len);
            }
        }
        set_out_len(0);
        uint32_t argv[5] = {static_cast<uint32_t>(in_offset), in_len,
                            static_cast<uint32_t>(out_offset_), out_cap_,
                            static_cast<uint32_t>(out_len_offset_)};
        bool ok = wasm_runtime_call_wasm(exec_env_, func, 5, argv);
        pime_status st = ok ? static_cast<pime_status>(argv[0]) : PIME_CORRUPT;

        if (st == PIME_BUFFER_TOO_SMALL) {
            const uint32_t needed = out_len();
            if (needed > kMaxFrame) {
                st = PIME_FULL;
            } else if (needed > out_cap_) {
                guest_free(static_cast<uint32_t>(out_offset_));
                out_cap_ = needed;
                out_offset_ = guest_alloc(out_cap_, 8);
                if (!out_offset_) {
                    st = PIME_NO_MEMORY;
                } else {
                    argv[2] = static_cast<uint32_t>(out_offset_);
                    argv[3] = out_cap_;
                    ok = wasm_runtime_call_wasm(exec_env_, func, 5, argv);
                    st = ok ? static_cast<pime_status>(argv[0]) : PIME_CORRUPT;
                }
            }
        }

        if (st != PIME_OK) return st;

        const uint32_t length = out_len();
        if (length > out_cap_) return PIME_CORRUPT;
        *out_ptr = mem_ptr(out_offset_);
        *out_size = length;
        return PIME_OK;
    }

    static uint32_t align_up(uint32_t value, uint32_t align) {
        return (value + align - 1) & ~(align - 1);
    }

    bool init_allocator() {
        wasm_memory_inst_t memory = wasm_runtime_get_default_memory(instance_);
        if (!memory) return false;
        page_bytes_ = static_cast<uint32_t>(
            wasm_memory_get_bytes_per_page(memory));
        if (page_bytes_ == 0) return false;
        const uint64_t cur_pages = wasm_memory_get_cur_page_count(memory);
        const uint64_t base = cur_pages * page_bytes_;
        if (base > 0xFFFFFFFFull) return false;
        heap_base_ = static_cast<uint32_t>(base);
        heap_end_ = heap_base_;
        memory_bytes_ = heap_base_;
        const uint64_t max_pages = wasm_memory_get_max_page_count(memory);
        uint64_t cap = heap_base_;
        if (memory_mb_ > 0) {
            cap += static_cast<uint64_t>(memory_mb_) * 1024u * 1024u;
        }
        if (max_pages > 0 && cap > max_pages * page_bytes_)
            cap = max_pages * page_bytes_;
        if (cap > 0xFFFFFFFFull) cap = 0xFFFFFFFFull;
        heap_cap_ = static_cast<uint32_t>(cap);
        heap_blocks_.clear();
        refresh_mem_base();
        return heap_cap_ > heap_base_;
    }

    bool grow_memory(uint32_t end) {
        if (end <= memory_bytes_) return true;
        if (end > heap_cap_ || page_bytes_ == 0) return false;
        const uint64_t need = static_cast<uint64_t>(end) - memory_bytes_;
        const uint64_t pages = (need + page_bytes_ - 1) / page_bytes_;
        if (memory_bytes_ + pages * page_bytes_ > heap_cap_) return false;
        if (!wasm_runtime_enlarge_memory(instance_, pages)) return false;
        memory_bytes_ += static_cast<uint32_t>(pages * page_bytes_);
        refresh_mem_base();
        return true;
    }

    uint32_t guest_alloc(uint32_t size, uint32_t align) {
        if (!instance_ || size == 0) return 0;
        if (align < 8 || (align & (align - 1)) != 0) align = 8;
        if (size > UINT32_MAX - align) return 0;
        const uint32_t rounded = align_up(size, 8);

        for (size_t i = 0; i < heap_blocks_.size(); ++i) {
            HeapBlock block = heap_blocks_[i];
            if (!block.free) continue;
            const uint32_t start = align_up(block.offset, align);
            if (start < block.offset) continue;
            const uint32_t end = start + rounded;
            if (end < start || end > block.offset + block.size) continue;

            /* Keep heap_blocks_ sorted by offset so guest_free coalesces in O(1). */
            const bool has_prefix = start > block.offset;
            const bool has_suffix = end < block.offset + block.size;
            if (!has_prefix && !has_suffix) {
                heap_blocks_[i].free = false;
            } else if (!has_prefix && has_suffix) {
                heap_blocks_[i] = HeapBlock{start, rounded, false};
                heap_blocks_.insert(
                    heap_blocks_.begin() + static_cast<ptrdiff_t>(i + 1),
                    HeapBlock{end, block.offset + block.size - end, true});
            } else if (has_prefix && !has_suffix) {
                heap_blocks_[i] =
                    HeapBlock{block.offset, start - block.offset, true};
                heap_blocks_.insert(
                    heap_blocks_.begin() + static_cast<ptrdiff_t>(i + 1),
                    HeapBlock{start, rounded, false});
            } else {
                heap_blocks_[i] =
                    HeapBlock{block.offset, start - block.offset, true};
                HeapBlock tail[2] = {
                    HeapBlock{start, rounded, false},
                    HeapBlock{end, block.offset + block.size - end, true},
                };
                heap_blocks_.insert(
                    heap_blocks_.begin() + static_cast<ptrdiff_t>(i + 1), tail,
                    tail + 2);
            }
            return start;
        }

        const uint32_t start = align_up(heap_end_, align);
        const uint32_t end = start + rounded;
        if (end < start || !grow_memory(end)) return 0;
        if (start > heap_end_) {
            if (!heap_blocks_.empty() && heap_blocks_.back().free &&
                heap_blocks_.back().offset + heap_blocks_.back().size ==
                    heap_end_) {
                heap_blocks_.back().size += start - heap_end_;
            } else {
                heap_blocks_.push_back(
                    HeapBlock{heap_end_, start - heap_end_, true});
            }
        }
        heap_blocks_.push_back(HeapBlock{start, rounded, false});
        heap_end_ = end;
        return start;
    }

    void guest_free(uint32_t offset) {
        if (!offset || offset < heap_base_ || offset >= heap_end_) return;
        auto it = std::lower_bound(
            heap_blocks_.begin(), heap_blocks_.end(), offset,
            [](const HeapBlock& b, uint32_t off) { return b.offset < off; });
        if (it == heap_blocks_.end() || it->offset != offset || it->free) return;
        it->free = true;
        size_t idx = static_cast<size_t>(it - heap_blocks_.begin());
        if (idx + 1 < heap_blocks_.size() && heap_blocks_[idx + 1].free &&
            heap_blocks_[idx].offset + heap_blocks_[idx].size ==
                heap_blocks_[idx + 1].offset) {
            heap_blocks_[idx].size += heap_blocks_[idx + 1].size;
            heap_blocks_.erase(heap_blocks_.begin() +
                               static_cast<ptrdiff_t>(idx + 1));
        }
        if (idx > 0 && heap_blocks_[idx - 1].free &&
            heap_blocks_[idx - 1].offset + heap_blocks_[idx - 1].size ==
                heap_blocks_[idx].offset) {
            heap_blocks_[idx - 1].size += heap_blocks_[idx].size;
            heap_blocks_.erase(heap_blocks_.begin() +
                               static_cast<ptrdiff_t>(idx));
        }
    }

    uint32_t copy_in(const uint8_t* data, uint32_t len) {
        if (!len || !data) return 0;
        if (scratch_ptr_ && scratch_cap_ >= len) {
            std::memcpy(wasm_runtime_addr_app_to_native(instance_, scratch_ptr_),
                        data, len);
            return static_cast<uint32_t>(scratch_ptr_);
        }
        const uint32_t offset = guest_alloc(len, 8);
        if (!offset) return 0;
        std::memcpy(wasm_runtime_addr_app_to_native(instance_, offset), data,
                    len);
        return offset;
    }

    void set_out_len(uint32_t value) {
        if (!instance_ || !out_len_offset_) return;
        *reinterpret_cast<uint32_t*>(mem_ptr(out_len_offset_)) = value;
    }

    uint32_t out_len() const {
        if (!instance_ || !out_len_offset_) return 0;
        return *reinterpret_cast<const uint32_t*>(mem_ptr(out_len_offset_));
    }

    uint32_t call_u32(wasm_function_inst_t func) {
        if (!func || !instance_) return 0;
        wasm_exec_env_t env = wasm_runtime_create_exec_env(instance_, 16 * 1024);
        if (!env) return 0;
        uint32_t argv[1] = {0};
        const bool ok = wasm_runtime_call_wasm(env, func, 0, argv);
        wasm_runtime_destroy_exec_env(env);
        return ok ? argv[0] : 0;
    }

    std::string dir_;
    const cap::PluginCapContext* caps_ = nullptr;
    HostBridge* bridge_ = nullptr;
    std::string alias_;
    uint64_t generation_ = 0;
    uint32_t max_frame_ = 0;
    uint32_t memory_mb_ = 0;

    struct HeapBlock {
        uint32_t offset;
        uint32_t size;
        bool free;
    };
    uint32_t heap_base_ = 0;
    uint32_t heap_end_ = 0;
    uint32_t heap_cap_ = 0;
    uint32_t memory_bytes_ = 0;
    uint32_t page_bytes_ = 0;
    std::vector<HeapBlock> heap_blocks_;

    wasm_module_t module_ = nullptr;
    wasm_module_inst_t instance_ = nullptr;
    wasm_exec_env_t exec_env_ = nullptr;
    wasm_function_inst_t func_init_ = nullptr;
    wasm_function_inst_t func_process_ = nullptr;
    wasm_function_inst_t func_event_ = nullptr;
    wasm_function_inst_t func_shutdown_ = nullptr;
    wasm_function_inst_t func_scratch_ptr_ = nullptr;
    wasm_function_inst_t func_scratch_cap_ = nullptr;

    uint64_t scratch_ptr_ = 0;
    uint32_t scratch_cap_ = 0;
    uint64_t in_offset_ = 0;
    uint32_t in_cap_ = 0;
    uint64_t out_offset_ = 0;
    uint64_t out_len_offset_ = 0;
    uint32_t out_cap_ = 0;
    uint8_t* native_mem_base_ = nullptr;

    uint64_t session_id_ = 0;
    bool secure_ = false;
    uint32_t host_caps_ = 0;
};

WasmInstance* own(wasm_exec_env_t env) {
    return static_cast<WasmInstance*>(wasm_runtime_get_user_data(env));
}

namespace {

uint8_t crypto_op(const Value& request) {
    const Value* name = request.find("op");
    if (!name || !name->is_text()) return 0;
    const std::string_view op = name->as_text();
    if (op == "mac") return 1;
    if (op == "encrypt" || op == "aead_encrypt" || op == "cipher") return 2;
    if (op == "decrypt" || op == "aead_decrypt") return 3;
    if (op == "random") return 4;
    if (op == "verify") return 5;
    if (op == "sign") return 6;
    if (op == "kdf") return 7;
    if (op == "x509_verify" || op == "x509") return 8;
    return 0;
}

uint8_t audio_op(const Value& request) {
    const Value* name = request.find("op");
    if (!name || !name->is_text()) return 0;
    const std::string_view op = name->as_text();
    if (op == "capture_stop") return 1;
    if (op == "capture_read") return 2;
    if (op == "playback_start" || op == "play") return 3;
    if (op == "playback_stop") return 4;
    if (op == "playback_write") return 5;
    if (op == "convert" || op == "pcm_convert") return 6;
    if (op == "opus_encode") return 7;
    if (op == "opus_decode") return 8;
    return 0;
}

uint32_t forward_op(wasm_exec_env_t env, HostKind kind, const uint8_t* op,
                    const uint8_t* in, uint32_t in_len, uint8_t* out,
                    uint32_t cap, uint32_t* out_len) {
    WasmInstance* self = own(env);
    if (!self || !op) return PIME_INVALID;
    std::vector<uint8_t> reply;
    const pime_status st = self->invoke_raw(kind, *op, in, in_len, &reply);
    return WasmInstance::copy_envelope(reply, out, cap, out_len, st);
}

/* ---- net ------------------------------------------------------------- */

uint32_t h_net_request(wasm_exec_env_t env, const uint8_t* req, uint32_t len) {
    WasmInstance* self = own(env);
    if (!self) return 0;
    Value request = Value::map_v();
    if (len && codec::decode(req, len, &request) != PIME_OK) return 0;
    return self->id_from(HostKind::Net, static_cast<uint8_t>(NetOp::Http),
                         request, "request");
}

uint32_t h_net_result(wasm_exec_env_t env, uint32_t id, uint8_t* out,
                      uint32_t cap) {
    WasmInstance* self = own(env);
    if (!self) return 0;
    Value request = Value::map_v();
    request.set("request", Value::uint_v(id));
    std::vector<uint8_t> encoded;
    codec::encode(request, &encoded);
    std::vector<uint8_t> reply;
    const pime_status st = self->invoke_raw(
        HostKind::Net, static_cast<uint8_t>(NetOp::Result), encoded.data(),
        static_cast<uint32_t>(encoded.size()), &reply);
    uint32_t out_len = 0;
    WasmInstance::copy_envelope(reply, out, cap, &out_len, st);
    return out_len;
}

uint32_t h_net_open(wasm_exec_env_t env, const char* proto, const char* url,
                    uint32_t url_len) {
    WasmInstance* self = own(env);
    if (!self || !proto) return 0;
    Value request = Value::map_v();
    request.set("proto", Value::text_v(proto));
    request.set("url", Value::text_v(std::string_view(url ? url : "", url_len)));
    return self->id_from(HostKind::Net, static_cast<uint8_t>(NetOp::Open),
                         request, "id");
}

uint32_t h_net_send(wasm_exec_env_t env, uint32_t id, const uint8_t* data,
                    uint32_t len) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("id", Value::uint_v(id));
    request.set("data",
                Value::bytes(std::string_view(reinterpret_cast<const char*>(data),
                                              len)));
    Value result;
    return self->invoke_value(HostKind::Net,
                              static_cast<uint8_t>(NetOp::Send), request,
                              &result);
}

uint32_t h_net_close(wasm_exec_env_t env, uint32_t id) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("id", Value::uint_v(id));
    Value result;
    return self->invoke_value(HostKind::Net,
                              static_cast<uint8_t>(NetOp::Close), request,
                              &result);
}

/* ---- crypto / audio -------------------------------------------------- */

/* Returns the encoded length of the CBOR item starting at p. */
size_t cbor_item_size(const uint8_t* p) {
    if (!p) return 0;
    const uint8_t header = p[0];
    const uint8_t major = header >> 5;
    const uint8_t add = header & 31;
    size_t head = 1;
    uint64_t value = add;
    if (add == 24) {
        head = 2;
        value = p[1];
    } else if (add == 25) {
        head = 3;
        value = (uint64_t(p[1]) << 8) | p[2];
    } else if (add == 26) {
        head = 5;
        value = (uint64_t(p[1]) << 24) | (uint64_t(p[2]) << 16) |
                (uint64_t(p[3]) << 8) | p[4];
    } else if (add == 27) {
        head = 9;
        value = 0;
        for (int i = 1; i < 9; ++i) value = (value << 8) | p[i];
    }
    if (major == 2 || major == 3) return head + static_cast<size_t>(value);
    if (major == 6) return head + cbor_item_size(p + head);
    if (major == 4) {
        size_t total = head;
        for (uint64_t i = 0; i < value; ++i)
            total += cbor_item_size(p + total);
        return total;
    }
    if (major == 5) {
        size_t total = head;
        for (uint64_t i = 0; i < value * 2; ++i)
            total += cbor_item_size(p + total);
        return total;
    }
    return head;
}

pime_status op_request(HostKind kind, bool crypto, wasm_exec_env_t env,
                       const uint8_t* req, uint8_t* out, uint32_t cap,
                       uint32_t* out_len) {
    WasmInstance* self = own(env);
    if (!self || !req) return PIME_INVALID;
    const size_t length = cbor_item_size(req);
    if (!length) return PIME_INVALID;
    Value request;
    if (codec::decode(req, length, &request) != PIME_OK) return PIME_INVALID;
    const uint8_t op = crypto ? crypto_op(request) : audio_op(request);
    std::vector<uint8_t> reply;
    const pime_status st = self->invoke_raw(
        kind, op, req, static_cast<uint32_t>(length), &reply);
    return WasmInstance::copy_envelope(reply, out, cap, out_len, st);
}

pime_status h_crypto(wasm_exec_env_t env, const uint8_t* req, uint8_t* out,
                     uint32_t cap, uint32_t* out_len) {
    return op_request(HostKind::Crypto, true, env, req, out, cap, out_len);
}

pime_status h_audio(wasm_exec_env_t env, const uint8_t* req, uint8_t* out,
                    uint32_t cap, uint32_t* out_len) {
    return op_request(HostKind::Audio, false, env, req, out, cap, out_len);
}

/* ---- ml -------------------------------------------------------------- */

uint32_t h_ml_load(wasm_exec_env_t env, const char* model_id, uint32_t len) {
    WasmInstance* self = own(env);
    if (!self) return 0;
    Value request = Value::map_v();
    request.set("model", Value::text_v(
                             std::string_view(model_id ? model_id : "", len)));
    return self->id_from(HostKind::Ml, static_cast<uint8_t>(MlOp::Load), request,
                         "session");
}

pime_status h_ml_load_ex(wasm_exec_env_t env, const uint8_t* desc, uint32_t len,
                         uint32_t* session) {
    WasmInstance* self = own(env);
    if (!self || !session) return PIME_INVALID;
    Value request = Value::map_v();
    if (len && codec::decode(desc, len, &request) != PIME_OK)
        return PIME_INVALID;
    Value* model_id = request.find("model_id");
    if (model_id && !request.has("model")) request.set("model", *model_id);
    Value result;
    const pime_status st = self->invoke_value(
        HostKind::Ml, static_cast<uint8_t>(MlOp::Load), request, &result);
    const Value* value = result.find("session");
    *session = static_cast<uint32_t>(value ? value->as_uint() : 0);
    return st;
}

pime_status h_ml_run(wasm_exec_env_t env, uint32_t id, const uint8_t* in,
                     uint32_t in_len, uint8_t* out, uint32_t cap,
                     uint32_t* out_len) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("session", Value::uint_v(id));
    request.set("in",
                Value::bytes(std::string_view(reinterpret_cast<const char*>(in),
                                              in_len)));
    std::vector<uint8_t> encoded;
    codec::encode(request, &encoded);
    std::vector<uint8_t> reply;
    const pime_status st = self->invoke_raw(
        HostKind::Ml, static_cast<uint8_t>(MlOp::Run), encoded.data(),
        static_cast<uint32_t>(encoded.size()), &reply);
    return WasmInstance::copy_envelope(reply, out, cap, out_len, st);
}

uint32_t h_ml_run_async(wasm_exec_env_t env, uint32_t id, const uint8_t* in,
                        uint32_t in_len) {
    WasmInstance* self = own(env);
    if (!self) return 0;
    Value request = Value::map_v();
    request.set("session", Value::uint_v(id));
    request.set("in",
                Value::bytes(std::string_view(reinterpret_cast<const char*>(in),
                                              in_len)));
    return self->id_from(HostKind::Ml, static_cast<uint8_t>(MlOp::RunAsync),
                         request, "job");
}

uint32_t h_ml_cancel(wasm_exec_env_t env, uint32_t job) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("job", Value::uint_v(job));
    Value result;
    return self->invoke_value(HostKind::Ml, static_cast<uint8_t>(MlOp::Cancel),
                              request, &result);
}

uint32_t h_ml_free(wasm_exec_env_t env, uint32_t id) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("session", Value::uint_v(id));
    Value result;
    return self->invoke_value(HostKind::Ml, static_cast<uint8_t>(MlOp::Free),
                              request, &result);
}

/* ---- log / metric / time / random / timer / caps --------------------- */

uint32_t h_log(wasm_exec_env_t env, uint32_t level, const char* tag,
               uint32_t tag_len, const char* msg, uint32_t msg_len) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("level", Value::uint_v(level));
    request.set("tag", Value::text_v(
                           std::string_view(tag ? tag : "", tag_len)));
    request.set("message", Value::text_v(
                               std::string_view(msg ? msg : "", msg_len)));
    Value result;
    return self->invoke_value(HostKind::Log, 0, request, &result);
}

uint64_t h_time(wasm_exec_env_t env, uint32_t kind) {
    WasmInstance* self = own(env);
    if (!self) return 0;
    uint64_t val = 0;
    const pime_status dst = self->time_query_direct(kind, &val);
    if (dst == PIME_OK) return val;
    if (dst != PIME_UNSUPPORTED) return 0;
    Value request = Value::map_v();
    request.set("kind", Value::uint_v(kind));
    Value result;
    if (self->invoke_value(HostKind::Time, 0, request, &result) != PIME_OK)
        return 0;
    const Value* value = result.find("value");
    return value && value->is_number() ? value->as_uint() : result.as_uint();
}

uint32_t h_random(wasm_exec_env_t env, uint8_t* out, uint32_t len) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    if (!out && len) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("len", Value::uint_v(len));
    Value result;
    const pime_status st =
        self->invoke_value(HostKind::Random, 0, request, &result);
    if (st != PIME_OK) return st;
    const std::string_view bytes = result.as_bytes();
    if (bytes.size() > len) return PIME_BUFFER_TOO_SMALL;
    std::memcpy(out, bytes.data(), bytes.size());
    return PIME_OK;
}

uint32_t h_timer_start(wasm_exec_env_t env, uint32_t delay_ms, uint32_t repeat,
                       const uint8_t* id, uint32_t len) {
    WasmInstance* self = own(env);
    if (!self) return 0;
    Value request = Value::map_v();
    if (repeat) {
        request.set("interval_ms", Value::uint_v(delay_ms));
    } else {
        request.set("delay_ms", Value::uint_v(delay_ms));
    }
    if (id && len)
        request.set("event_id",
                    Value::text_v(std::string_view(
                        reinterpret_cast<const char*>(id), len)));
    const uint8_t op = repeat ? static_cast<uint8_t>(TimerOp::Every)
                              : static_cast<uint8_t>(TimerOp::After);
    return self->id_from(HostKind::Timer, op, request, "id");
}

uint32_t h_timer_cancel(wasm_exec_env_t env, uint32_t id) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("id", Value::uint_v(id));
    Value result;
    return self->invoke_value(HostKind::Timer,
                              static_cast<uint8_t>(TimerOp::Cancel), request,
                              &result);
}

uint32_t h_caps(wasm_exec_env_t env, uint8_t* out, uint32_t cap,
                uint32_t* out_len) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    std::vector<uint8_t> reply;
    const pime_status st = self->invoke_raw(
        HostKind::Caps, static_cast<uint8_t>(CapsOp::Query), nullptr, 0, &reply);
    return WasmInstance::copy_envelope(reply, out, cap, out_len, st);
}

/* ---- threads --------------------------------------------------------- */

uint32_t h_thread_create(wasm_exec_env_t env, const uint8_t* desc, uint32_t len,
                         uint32_t* tid) {
    WasmInstance* self = own(env);
    if (!self || !tid) return PIME_INVALID;
    Value request = Value::map_v();
    if (len && codec::decode(desc, len, &request) != PIME_OK)
        return PIME_INVALID;
    const pime_status st = self->invoke_value(
        HostKind::Thread, static_cast<uint8_t>(ThreadOp::Create), request,
        &request);
    const Value* value = request.find("tid");
    *tid = static_cast<uint32_t>(value ? value->as_uint() : 0);
    return st;
}

uint32_t h_thread_post(wasm_exec_env_t env, uint32_t tid, const uint8_t* msg,
                       uint32_t len) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(tid));
    request.set("data",
                Value::bytes(std::string_view(reinterpret_cast<const char*>(msg),
                                              len)));
    Value result;
    return self->invoke_value(HostKind::Thread,
                              static_cast<uint8_t>(ThreadOp::Post), request,
                              &result);
}

uint32_t h_thread_recv(wasm_exec_env_t env, uint32_t tid, uint8_t* out,
                       uint32_t cap, uint32_t* out_len, uint32_t timeout_ms) {
    WasmInstance* self = own(env);
    if (!self || !out_len) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(tid));
    request.set("timeout_ms", Value::uint_v(timeout_ms));
    Value result;
    const pime_status st = self->invoke_value(
        HostKind::Thread, static_cast<uint8_t>(ThreadOp::Recv), request,
        &result);
    if (st != PIME_OK) return st;
    const std::string_view bytes = result.as_bytes();
    *out_len = static_cast<uint32_t>(bytes.size());
    if (bytes.size() > cap) return PIME_BUFFER_TOO_SMALL;
    if (!bytes.empty()) std::memcpy(out, bytes.data(), bytes.size());
    return PIME_OK;
}

uint32_t h_thread_park(wasm_exec_env_t env, uint32_t tid, uint32_t timeout_ms) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(tid));
    request.set("timeout_ms", Value::uint_v(timeout_ms));
    Value result;
    return self->invoke_value(HostKind::Thread,
                              static_cast<uint8_t>(ThreadOp::Park), request,
                              &result);
}

uint32_t h_thread_unpark(wasm_exec_env_t env, uint32_t tid) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(tid));
    Value result;
    return self->invoke_value(HostKind::Thread,
                              static_cast<uint8_t>(ThreadOp::Unpark), request,
                              &result);
}

uint32_t h_thread_close(wasm_exec_env_t env, uint32_t tid) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(tid));
    Value result;
    return self->invoke_value(HostKind::Thread,
                              static_cast<uint8_t>(ThreadOp::Close), request,
                              &result);
}

uint32_t h_thread_join(wasm_exec_env_t env, uint32_t tid, uint32_t timeout_ms) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(tid));
    request.set("timeout_ms", Value::uint_v(timeout_ms));
    Value result;
    return self->invoke_value(HostKind::Thread,
                              static_cast<uint8_t>(ThreadOp::Join), request,
                              &result);
}

uint32_t h_thread_info(wasm_exec_env_t env, uint32_t tid, uint8_t* out,
                       uint32_t cap, uint32_t* out_len) {
    WasmInstance* self = own(env);
    if (!self || !out_len) return PIME_INVALID;
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(tid));
    Value result;
    const pime_status st = self->invoke_value(
        HostKind::Thread, static_cast<uint8_t>(ThreadOp::Info), request,
        &result);
    if (st != PIME_OK) return st;
    const std::vector<uint8_t> encoded = codec::encode_to_vector(result);
    *out_len = static_cast<uint32_t>(encoded.size());
    if (encoded.size() > cap) return PIME_BUFFER_TOO_SMALL;
    if (!encoded.empty()) std::memcpy(out, encoded.data(), encoded.size());
    return PIME_OK;
}

uint32_t h_emit(wasm_exec_env_t env, uint64_t session_id, const uint8_t* data,
                uint32_t len) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    return self->emit(session_id, data, len);
}

uint32_t h_alloc(wasm_exec_env_t env, uint32_t size, uint32_t align) {
    WasmInstance* self = own(env);
    return self ? self->host_alloc(size, align) : 0;
}

uint32_t h_free(wasm_exec_env_t env, uint32_t offset) {
    WasmInstance* self = own(env);
    if (!self) return PIME_INVALID;
    self->host_free(offset);
    return PIME_OK;
}

/* ---- namespace tables ------------------------------------------------ */

uint32_t h_workspace(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
                     uint32_t in_len, uint8_t* out, uint32_t cap,
                     uint32_t* out_len) {
    return forward_op(env, HostKind::Workspace, op, in, in_len, out, cap,
                      out_len);
}
uint32_t h_store(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
                 uint32_t in_len, uint8_t* out, uint32_t cap,
                 uint32_t* out_len) {
    WasmInstance* self = own(env);
    if (self && op) {
        bool handled = false;
        const pime_status st =
            self->store_direct(*op, in, in_len, out, cap, out_len, &handled);
        if (handled) return st;
    }
    return forward_op(env, HostKind::Store, op, in, in_len, out, cap, out_len);
}
uint32_t h_asset(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
                 uint32_t in_len, uint8_t* out, uint32_t cap,
                 uint32_t* out_len) {
    WasmInstance* self = own(env);
    if (self && op) {
        if (*op == static_cast<uint8_t>(AssetOp::Read)) {
            bool handled = false;
            const pime_status st =
                self->read_asset(in, in_len, out, cap, out_len, &handled);
            if (handled) return st;
        } else if (*op == static_cast<uint8_t>(AssetOp::Map)) {
            return self->map_asset(in, in_len, out, cap, out_len);
        }
    }
    return forward_op(env, HostKind::Asset, op, in, in_len, out, cap, out_len);
}
uint32_t h_config(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
                  uint32_t in_len, uint8_t* out, uint32_t cap,
                  uint32_t* out_len) {
    return forward_op(env, HostKind::Config, op, in, in_len, out, cap, out_len);
}
uint32_t h_ctx(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
               uint32_t in_len, uint8_t* out, uint32_t cap,
               uint32_t* out_len) {
    return forward_op(env, HostKind::Ctx, op, in, in_len, out, cap, out_len);
}
uint32_t h_channel(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
                   uint32_t in_len, uint8_t* out, uint32_t cap,
                   uint32_t* out_len) {
    return forward_op(env, HostKind::Channel, op, in, in_len, out, cap,
                      out_len);
}
uint32_t h_sync(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
                uint32_t in_len, uint8_t* out, uint32_t cap,
                uint32_t* out_len) {
    return forward_op(env, HostKind::Sync, op, in, in_len, out, cap, out_len);
}
uint32_t h_shm(wasm_exec_env_t env, const uint8_t* op, const uint8_t* in,
               uint32_t in_len, uint8_t* out, uint32_t cap,
               uint32_t* out_len) {
    return forward_op(env, HostKind::Shm, op, in, in_len, out, cap, out_len);
}

NativeSymbol g_symbols[] = {
    {"pime_host_net_request", (void*)h_net_request, "(*i)i", nullptr},
    {"pime_host_net_result", (void*)h_net_result, "(i*i)i", nullptr},
    {"pime_host_net_open", (void*)h_net_open, "(**i)i", nullptr},
    {"pime_host_net_send", (void*)h_net_send, "(i*i)i", nullptr},
    {"pime_host_net_close", (void*)h_net_close, "(i)i", nullptr},
    {"pime_host_crypto", (void*)h_crypto, "(**i*)i", nullptr},
    {"pime_host_audio", (void*)h_audio, "(**i*)i", nullptr},
    {"pime_host_ml_load", (void*)h_ml_load, "(*i)i", nullptr},
    {"pime_host_ml_load_ex", (void*)h_ml_load_ex, "(*i*)i", nullptr},
    {"pime_host_ml_run", (void*)h_ml_run, "(i*i*i*)i", nullptr},
    {"pime_host_ml_run_async", (void*)h_ml_run_async, "(i*i)i", nullptr},
    {"pime_host_ml_cancel", (void*)h_ml_cancel, "(i)i", nullptr},
    {"pime_host_ml_free", (void*)h_ml_free, "(i)i", nullptr},
    {"pime_host_log", (void*)h_log, "(i*i*i)i", nullptr},
    {"pime_host_workspace", (void*)h_workspace, "(**i*i*)i", nullptr},
    {"pime_host_store", (void*)h_store, "(**i*i*)i", nullptr},
    {"pime_host_asset", (void*)h_asset, "(**i*i*)i", nullptr},
    {"pime_host_config", (void*)h_config, "(**i*i*)i", nullptr},
    {"pime_host_ctx", (void*)h_ctx, "(**i*i*)i", nullptr},
    {"pime_host_channel", (void*)h_channel, "(**i*i*)i", nullptr},
    {"pime_host_sync", (void*)h_sync, "(**i*i*)i", nullptr},
    {"pime_host_shm", (void*)h_shm, "(**i*i*)i", nullptr},
    {"pime_host_time", (void*)h_time, "(i)I", nullptr},
    {"pime_host_random", (void*)h_random, "(*i)i", nullptr},
    {"pime_host_timer_start", (void*)h_timer_start, "(ii*i)i", nullptr},
    {"pime_host_timer_cancel", (void*)h_timer_cancel, "(i)i", nullptr},
    {"pime_host_caps", (void*)h_caps, "(*i*)i", nullptr},
    {"pime_host_thread_create", (void*)h_thread_create, "(*i*)i", nullptr},
    {"pime_host_thread_post", (void*)h_thread_post, "(i*i)i", nullptr},
    {"pime_host_thread_recv", (void*)h_thread_recv, "(i*i*i)i", nullptr},
    {"pime_host_thread_park", (void*)h_thread_park, "(ii)i", nullptr},
    {"pime_host_thread_unpark", (void*)h_thread_unpark, "(i)i", nullptr},
    {"pime_host_thread_close", (void*)h_thread_close, "(i)i", nullptr},
    {"pime_host_thread_join", (void*)h_thread_join, "(ii)i", nullptr},
    {"pime_host_thread_info", (void*)h_thread_info, "(i*i*)i", nullptr},
    {"pime_host_emit", (void*)h_emit, "(I*i)i", nullptr},
    {"pime_host_alloc", (void*)h_alloc, "(ii)i", nullptr},
    {"pime_host_free", (void*)h_free, "(i)i", nullptr},
};

}  // namespace

pime_status create_wasm_instance(const codec::Manifest& manifest,
                                 const std::string& package_dir,
                                 const cap::PluginCapContext* caps,
                                 HostBridge* bridge, const std::string& alias,
                                 uint64_t generation,
                                 std::unique_ptr<PluginInstance>* out) {
    if (!out || !caps || !bridge) return PIME_INVALID;
    *out = std::make_unique<WasmInstance>(
        package_dir, caps, bridge, alias, generation,
        manifest.limits.max_frame_bytes, manifest.limits.memory_mb);
    return PIME_OK;
}

}  // namespace pime::host
