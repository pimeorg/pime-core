/*
 * Lua 5.4 plugin runtime. Third-party headers are confined to this directory.
 *
 * Lua tables map one-to-one to CBOR maps/arrays; capability calls go through
 * the same host bridge envelope as the WASM and native runtimes. The state is
 * created with a bounded allocator and an instruction-count hook.
 */
#include "plugin_instance.hpp"

#include <pime/hal.h>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "capabilities/cap_context.hpp"
#include "codec/cbor.hpp"
#include "codec/json.hpp"
#include "platform/platform.hpp"
#include "phl/context_cache.hpp"
#include "util/result.hpp"

namespace pime::host {

namespace {

using codec::Value;

constexpr const char* kSelf = "pime.self";
constexpr uint32_t kHookInstructions = 10000;

class LuaInstance : public PluginInstance {
public:
    LuaInstance(std::string dir, const cap::PluginCapContext* caps,
                HostBridge* bridge, std::string alias, uint64_t generation,
                uint32_t memory_mb, uint64_t instructions)
        : dir_(std::move(dir)),
          caps_(caps),
          bridge_(bridge),
          alias_(std::move(alias)),
          generation_(generation),
          memory_mb_(memory_mb),
          memory_limit_(static_cast<size_t>(memory_mb) * 1024u * 1024u),
          instruction_budget_(instructions),
          instructions_(instructions) {}

    ~LuaInstance() override { shutdown(); }

    pime_status init(const std::vector<uint8_t>& config) override {
        const pime_status opened = open_state();
        if (opened != PIME_OK) return opened;

        Value config_value;
        if (codec::decode(config.data(), config.size(), &config_value) ==
            PIME_OK) {
            push_value(state_, config_value);
        } else {
            lua_newtable(state_);
        }
        lua_setglobal(state_, "pime_config");
        lua_getglobal(state_, "pime");
        if (!lua_istable(state_, -1)) {
            lua_pop(state_, 1);
            return PIME_CORRUPT;
        }
        lua_getfield(state_, -1, "process");
        if (lua_isfunction(state_, -1))
            ref_process_ = luaL_ref(state_, LUA_REGISTRYINDEX);
        else
            lua_pop(state_, 1);
        lua_getfield(state_, -1, "on_event");
        if (lua_isfunction(state_, -1))
            ref_on_event_ = luaL_ref(state_, LUA_REGISTRYINDEX);
        else
            lua_pop(state_, 1);

        lua_createtable(state_, 0, 1);
        lua_pushcfunction(state_, &LuaInstance::lazy_input_index);
        lua_setfield(state_, -2, "__index");
        ref_lazy_mt_ = luaL_ref(state_, LUA_REGISTRYINDEX);

        lua_getfield(state_, -1, "init");
        if (lua_isfunction(state_, -1)) {
            lua_remove(state_, -2);
            lua_getglobal(state_, "pime_config");
            if (!protected_call(1, 0)) return PIME_CORRUPT;
        } else {
            lua_pop(state_, 2);
        }
        return PIME_OK;
    }

    pime_status process(const uint8_t* in, uint32_t in_len,
                        std::vector<uint8_t>* out) override {
        return call_output("process", in, in_len, out);
    }

    pime_status on_event(const uint8_t* evt, uint32_t evt_len,
                         std::vector<uint8_t>* out) override {
        return call_output("on_event", evt, evt_len, out);
    }

    void set_session(uint64_t session_id, bool secure,
                     uint32_t host_caps) override {
        session_id_ = session_id;
        secure_ = secure;
        host_caps_ = host_caps;
    }

    /* Each plugin thread gets its own lua_State; the entry function runs
     * there with the thread id as argument until it returns. State is not
     * shared between threads: use thread messages, channels or the
     * workspace to communicate. */
    phl::PluginThread::Entry thread_entry(const std::string& entry,
                                          std::string* error) override;

    void run_thread(const std::string& entry, uint64_t tid);

    void shutdown() override {
        if (!state_) return;
        lua_getglobal(state_, "pime");
        if (lua_istable(state_, -1)) {
            lua_getfield(state_, -1, "shutdown");
            if (lua_isfunction(state_, -1)) {
                lua_remove(state_, -2);
                protected_call(0, 0);
            } else {
                lua_pop(state_, 2);
            }
        } else {
            lua_pop(state_, 1);
        }
        lua_close(state_);
        state_ = nullptr;
        ref_process_ = LUA_NOREF;
        ref_on_event_ = LUA_NOREF;
        ref_lazy_mt_ = LUA_NOREF;
        ref_frame_config_ = LUA_NOREF;
        cached_cfg_wire_.clear();
    }

    bool alive() const override { return state_ != nullptr; }

    /* Creates the sandboxed state and loads plugin.lua into it. The module
     * top level runs once per state (main state and every plugin thread). */
    pime_status open_state() {
        state_ = lua_newstate(&LuaInstance::allocate, this);
        if (!state_) return PIME_NO_MEMORY;
        luaL_openlibs(state_);

        /* Remove anything that touches the filesystem, processes or the
         * package loader. */
        for (const char* name : {"dofile", "loadfile", "load", "require",
                                 "collectgarbage", "io", "os", "package",
                                 "debug"}) {
            lua_pushnil(state_);
            lua_setglobal(state_, name);
        }

        lua_pushlightuserdata(state_, this);
        lua_setfield(state_, LUA_REGISTRYINDEX, kSelf);
        register_api(state_);

        lua_sethook(state_, &LuaInstance::hook, LUA_MASKCOUNT,
                    kHookInstructions);

        const std::string path = platform::path_join(dir_, "plugin.lua");
        std::string text;
        if (platform::read_text_file(path, &text) != PIME_OK)
            return PIME_NOT_FOUND;
        if (luaL_loadbuffer(state_, text.data(), text.size(), "plugin.lua") !=
            LUA_OK) {
            error_ = lua_tostring(state_, -1);
            lua_pop(state_, 1);
            return PIME_CORRUPT;
        }
        if (!protected_call(0, 0)) return PIME_CORRUPT;
        return PIME_OK;
    }

    HostCallContext context() const {
        HostCallContext call;
        call.alias = alias_;
        call.generation = generation_;
        call.session_id = session_id_;
        call.secure = secure_;
        call.host_caps = host_caps_;
        call.caps = caps_;
        call.instance = const_cast<LuaInstance*>(this);
        return call;
    }

    pime_status invoke_value(HostKind kind, uint8_t op, const Value& request,
                             Value* result) {
        std::vector<uint8_t> encoded;
        codec::encode(request, &encoded);
        std::vector<uint8_t> reply;
        pime_status status =
            bridge_->invoke(context(), kind, op, encoded.data(),
                            static_cast<uint32_t>(encoded.size()), &reply);
        *result = Value::null();
        Value envelope;
        if (!reply.empty() &&
            codec::decode(reply.data(), reply.size(), &envelope) == PIME_OK) {
            if (const Value* value = envelope.find("status");
                value && value->is_number())
                status = static_cast<pime_status>(value->as_uint());
            if (const Value* value = envelope.find("result")) *result = *value;
        }
        return status;
    }

    pime_status emit(uint64_t session_id, const uint8_t* data, uint32_t len) {
        return bridge_->emit(session_id, alias_, generation_, data, len);
    }

    lua_State* state() const { return state_; }

    bool protected_call(int args, int results) {
        instruction_budget_ = instructions_;
        const int status = lua_pcall(state_, args, results, 0);
        if (status != LUA_OK) {
            const char* message = lua_tostring(state_, -1);
            error_ = message ? message : "lua error";
            lua_pop(state_, 1);
        }
        return status == LUA_OK;
    }

    static LuaInstance* self_of(lua_State* L) {
        lua_getfield(L, LUA_REGISTRYINDEX, kSelf);
        auto* self = static_cast<LuaInstance*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        return self;
    }

private:
    static void* allocate(void* ud, void* pointer, size_t old_size,
                          size_t new_size) {
        auto* self = static_cast<LuaInstance*>(ud);
        if (new_size == 0) {
            std::free(pointer);
            self->used_ = self->used_ > old_size ? self->used_ - old_size : 0;
            return nullptr;
        }
        const size_t base_used = self->used_ > (pointer ? old_size : 0)
                                     ? (self->used_ - (pointer ? old_size : 0))
                                     : 0;
        const size_t next_used = base_used + new_size;
        if (self->memory_limit_ && next_used > self->memory_limit_) {
            /* Dynamic watermark expansion: call_output runs proactive GC at 75%
             * of memory_limit_, so growing the watermark avoids artificial OOM. */
            const size_t doubled = self->memory_limit_ * 2u;
            self->memory_limit_ = next_used > doubled ? next_used : doubled;
        }
        void* result = std::realloc(pointer, new_size);
        if (result) {
            self->used_ = next_used;
        }
        return result;
    }

    static void hook(lua_State* L, lua_Debug*) {
        LuaInstance* self = self_of(L);
        if (!self || self->instruction_budget_ == 0) return;
        if (self->instruction_budget_ <= kHookInstructions) {
            self->instruction_budget_ = 0;
            luaL_error(L, "instruction limit exceeded");
            return;
        }
        self->instruction_budget_ -= kHookInstructions;
    }

    static bool cbor_read_arg(const uint8_t** pp, const uint8_t* end,
                              uint8_t info, uint64_t* out) {
        if (info < 24) {
            *out = info;
            return true;
        }
        size_t n = 0;
        if (info == 24) n = 1;
        else if (info == 25) n = 2;
        else if (info == 26) n = 4;
        else if (info == 27) n = 8;
        else return false;
        if (static_cast<size_t>(end - *pp) < n) return false;
        uint64_t v = 0;
        for (size_t i = 0; i < n; ++i) v = (v << 8) | (*pp)[i];
        *pp += n;
        *out = v;
        return true;
    }

    static bool cbor_skip_item(const uint8_t** pp, const uint8_t* end,
                               int depth) {
        if (depth > 64 || *pp >= end) return false;
        const uint8_t initial = *(*pp)++;
        const uint8_t major = initial >> 5;
        const uint8_t info = initial & 0x1F;
        if (major == 7) {
            if (info == 20 || info == 21 || info == 22) return true;
            const size_t n = (info == 25) ? 2 : ((info == 26) ? 4 : ((info == 27) ? 8 : 0));
            if (!n || static_cast<size_t>(end - *pp) < n) return false;
            *pp += n;
            return true;
        }
        uint64_t arg = 0;
        if (!cbor_read_arg(pp, end, info, &arg)) return false;
        if (major == 0 || major == 1) return true;
        if (major == 2 || major == 3) {
            if (arg > static_cast<uint64_t>(end - *pp)) return false;
            *pp += static_cast<size_t>(arg);
            return true;
        }
        if (major == 4) {
            for (uint64_t i = 0; i < arg; ++i)
                if (!cbor_skip_item(pp, end, depth + 1)) return false;
            return true;
        }
        if (major == 5) {
            for (uint64_t i = 0; i < arg * 2; ++i)
                if (!cbor_skip_item(pp, end, depth + 1)) return false;
            return true;
        }
        if (major == 6) return cbor_skip_item(pp, end, depth + 1);
        return false;
    }

    static bool cbor_push_lua(lua_State* L, const uint8_t** pp,
                              const uint8_t* end, int depth,
                              LuaInstance* root_owner = nullptr) {
        if (depth > 64 || *pp >= end) return false;
        const uint8_t initial = *(*pp)++;
        const uint8_t major = initial >> 5;
        const uint8_t info = initial & 0x1F;
        if (major == 7) {
            if (info == 20) { lua_pushboolean(L, 0); return true; }
            if (info == 21) { lua_pushboolean(L, 1); return true; }
            if (info == 22) { lua_pushnil(L); return true; }
            if (info == 25) {
                if (end - *pp < 2) return false;
                uint16_t half = static_cast<uint16_t>((*pp)[0] << 8) | (*pp)[1];
                *pp += 2;
                const int exp = (half >> 10) & 0x1F;
                const int mant = half & 0x3FF;
                double val = (exp == 0) ? mant * 5.960464477539063e-8
                           : (exp == 31) ? (mant ? NAN : INFINITY)
                           : (mant + 1024) * std::ldexp(1.0, exp - 25);
                lua_pushnumber(L, val);
                return true;
            }
            if (info == 26) {
                if (end - *pp < 4) return false;
                uint32_t bits = (uint32_t((*pp)[0]) << 24) |
                                (uint32_t((*pp)[1]) << 16) |
                                (uint32_t((*pp)[2]) << 8) | (*pp)[3];
                *pp += 4;
                float f = 0.0f;
                std::memcpy(&f, &bits, sizeof(f));
                lua_pushnumber(L, f);
                return true;
            }
            if (info == 27) {
                if (end - *pp < 8) return false;
                uint64_t bits = 0;
                for (int i = 0; i < 8; ++i) bits = (bits << 8) | (*pp)[i];
                *pp += 8;
                double d = 0.0;
                std::memcpy(&d, &bits, sizeof(d));
                lua_pushnumber(L, d);
                return true;
            }
            return false;
        }
        uint64_t arg = 0;
        if (!cbor_read_arg(pp, end, info, &arg)) return false;
        switch (major) {
            case 0:
                lua_pushinteger(L, static_cast<lua_Integer>(arg));
                return true;
            case 1:
                lua_pushinteger(
                    L, static_cast<lua_Integer>(-1 - static_cast<int64_t>(arg)));
                return true;
            case 2:
            case 3:
                if (arg > static_cast<uint64_t>(end - *pp)) return false;
                lua_pushlstring(L, reinterpret_cast<const char*>(*pp),
                                static_cast<size_t>(arg));
                *pp += static_cast<size_t>(arg);
                return true;
            case 4: {
                if (arg > 16u * 1024u * 1024u || !lua_checkstack(L, 8))
                    return false;
                lua_createtable(L, static_cast<int>(arg), 0);
                for (uint64_t i = 0; i < arg; ++i) {
                    if (!cbor_push_lua(L, pp, end, depth + 1)) {
                        lua_pop(L, 1);
                        return false;
                    }
                    lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
                }
                return true;
            }
            case 5: {
                if (arg > 16u * 1024u * 1024u || !lua_checkstack(L, 8))
                    return false;
                lua_createtable(L, 0, static_cast<int>(arg));
                for (uint64_t i = 0; i < arg; ++i) {
                    if (root_owner && depth == 0 && *pp < end) {
                        const uint8_t b0 = (*pp)[0];
                        if (b0 == 0x69 && end - *pp >= 10 &&
                            std::memcmp(*pp + 1, "workspace", 9) == 0) {
                            *pp += 10;
                            const uint8_t* ws_start = *pp;
                            if (i + 1 == arg) {
                                /* workspace is the last key: O(1) slice! */
                                *pp = end;
                            } else if (!cbor_skip_item(pp, end, depth + 1)) {
                                lua_pop(L, 1);
                                return false;
                            }
                            root_owner->ws_slice_start_ = ws_start;
                            root_owner->ws_slice_end_ = *pp;
                            continue;
                        }
                        if (b0 == 0x67 && end - *pp >= 8 &&
                            std::memcmp(*pp + 1, "context", 7) == 0) {
                            *pp += 8;
                            const uint8_t* ctx_start = *pp;
                            if (!cbor_skip_item(pp, end, depth + 1)) {
                                lua_pop(L, 1);
                                return false;
                            }
                            root_owner->ctx_slice_start_ = ctx_start;
                            root_owner->ctx_slice_end_ = *pp;
                            continue;
                        }
                        if (b0 == 0x66 && end - *pp >= 7 &&
                            std::memcmp(*pp + 1, "config", 6) == 0) {
                            *pp += 7;
                            const uint8_t* cfg_start = *pp;
                            if (!cbor_skip_item(pp, end, depth + 1)) {
                                lua_pop(L, 1);
                                return false;
                            }
                            root_owner->cfg_slice_start_ = cfg_start;
                            root_owner->cfg_slice_end_ = *pp;
                            continue;
                        }
                    }
                    if (!cbor_push_lua(L, pp, end, depth + 1)) {
                        lua_pop(L, 1);
                        return false;
                    }
                    if (!cbor_push_lua(L, pp, end, depth + 1)) {
                        lua_pop(L, 2);
                        return false;
                    }
                    lua_rawset(L, -3);
                }
                if (root_owner && depth == 0 &&
                    (root_owner->ws_slice_start_ ||
                     root_owner->ctx_slice_start_ ||
                     root_owner->cfg_slice_start_)) {
                    if (root_owner->ref_lazy_mt_ != LUA_NOREF) {
                        lua_rawgeti(L, LUA_REGISTRYINDEX,
                                    root_owner->ref_lazy_mt_);
                    } else {
                        lua_createtable(L, 0, 1);
                        lua_pushcfunction(L, &LuaInstance::lazy_input_index);
                        lua_setfield(L, -2, "__index");
                    }
                    lua_setmetatable(L, -2);
                }
                return true;
            }
            case 6:
                return cbor_push_lua(L, pp, end, depth + 1);
            default:
                return false;
        }
    }

    static int lazy_input_index(lua_State* L) {
        size_t klen = 0;
        const char* k = lua_tolstring(L, 2, &klen);
        if (!k) {
            lua_pushnil(L);
            return 1;
        }
        LuaInstance* self = self_of(L);
        if (!self) {
            lua_pushnil(L);
            return 1;
        }
        const uint8_t* p = nullptr;
        const uint8_t* e = nullptr;
        bool is_cfg = false;
        if (klen == 9 && std::memcmp(k, "workspace", 9) == 0) {
            p = self->ws_slice_start_;
            e = self->ws_slice_end_;
            self->ws_slice_start_ = nullptr;
            self->ws_slice_end_ = nullptr;
        } else if (klen == 7 && std::memcmp(k, "context", 7) == 0) {
            p = self->ctx_slice_start_;
            e = self->ctx_slice_end_;
            self->ctx_slice_start_ = nullptr;
            self->ctx_slice_end_ = nullptr;
        } else if (klen == 6 && std::memcmp(k, "config", 6) == 0) {
            p = self->cfg_slice_start_;
            e = self->cfg_slice_end_;
            self->cfg_slice_start_ = nullptr;
            self->cfg_slice_end_ = nullptr;
            is_cfg = true;
        } else {
            lua_pushnil(L);
            return 1;
        }
        if (!p || p >= e) {
            lua_newtable(L);
        } else if (is_cfg && self->ref_frame_config_ != LUA_NOREF &&
                   static_cast<size_t>(e - p) == self->cached_cfg_wire_.size() &&
                   std::memcmp(p, self->cached_cfg_wire_.data(),
                               self->cached_cfg_wire_.size()) == 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, self->ref_frame_config_);
        } else {
            const uint8_t* start = p;
            if (!cbor_push_lua(L, &p, e, 1) || p != e) {
                lua_newtable(L);
            } else if (is_cfg) {
                if (self->ref_frame_config_ != LUA_NOREF)
                    luaL_unref(L, LUA_REGISTRYINDEX, self->ref_frame_config_);
                lua_pushvalue(L, -1);
                self->ref_frame_config_ = luaL_ref(L, LUA_REGISTRYINDEX);
                self->cached_cfg_wire_.assign(start, e);
            }
        }
        lua_pushvalue(L, 2);
        lua_pushvalue(L, -2);
        lua_rawset(L, 1);
        return 1;
    }

    static void cbor_write_head(std::vector<uint8_t>* out, uint8_t major,
                                uint64_t value) {
        const uint8_t m = static_cast<uint8_t>(major << 5);
        if (value < 24) {
            out->push_back(static_cast<uint8_t>(m | value));
        } else if (value < 0x100) {
            out->push_back(static_cast<uint8_t>(m | 24));
            out->push_back(static_cast<uint8_t>(value));
        } else if (value < 0x10000) {
            out->push_back(static_cast<uint8_t>(m | 25));
            out->push_back(static_cast<uint8_t>(value >> 8));
            out->push_back(static_cast<uint8_t>(value));
        } else if (value < 0x100000000ull) {
            out->push_back(static_cast<uint8_t>(m | 26));
            for (int i = 3; i >= 0; --i)
                out->push_back(static_cast<uint8_t>(value >> (i * 8)));
        } else {
            out->push_back(static_cast<uint8_t>(m | 27));
            for (int i = 7; i >= 0; --i)
                out->push_back(static_cast<uint8_t>(value >> (i * 8)));
        }
    }

    static void lua_encode_cbor(lua_State* L, int index,
                                std::vector<uint8_t>* out, int depth) {
        if (depth > 64) {
            out->push_back(0xF6);
            return;
        }
        index = lua_absindex(L, index);
        switch (lua_type(L, index)) {
            case LUA_TNIL:
            case LUA_TNONE:
                out->push_back(0xF6);
                return;
            case LUA_TBOOLEAN:
                out->push_back(lua_toboolean(L, index) ? 0xF5 : 0xF4);
                return;
            case LUA_TNUMBER: {
                if (lua_isinteger(L, index)) {
                    const lua_Integer v = lua_tointeger(L, index);
                    if (v < 0)
                        cbor_write_head(out, 1, static_cast<uint64_t>(-1 - v));
                    else
                        cbor_write_head(out, 0, static_cast<uint64_t>(v));
                } else {
                    out->push_back(0xFB);
                    const double d = lua_tonumber(L, index);
                    uint64_t bits = 0;
                    std::memcpy(&bits, &d, sizeof(bits));
                    for (int i = 7; i >= 0; --i)
                        out->push_back(static_cast<uint8_t>(bits >> (i * 8)));
                }
                return;
            }
            case LUA_TSTRING: {
                size_t len = 0;
                const char* data = lua_tolstring(L, index, &len);
                cbor_write_head(out, 2, len);
                if (len) {
                    const size_t off = out->size();
                    out->resize(off + len);
                    std::memcpy(out->data() + off, data, len);
                }
                return;
            }
            case LUA_TTABLE: {
                if (!lua_checkstack(L, 6)) {
                    out->push_back(0xF6);
                    return;
                }
                const lua_Unsigned length = lua_rawlen(L, index);
                bool array = length > 0;
                size_t count = 0;
                lua_pushnil(L);
                while (lua_next(L, index)) {
                    ++count;
                    if (lua_type(L, -2) != LUA_TNUMBER) array = false;
                    lua_pop(L, 1);
                }
                if (array && count == length) {
                    cbor_write_head(out, 4, length);
                    for (lua_Unsigned i = 1; i <= length; ++i) {
                        lua_rawgeti(L, index, static_cast<lua_Integer>(i));
                        lua_encode_cbor(L, -1, out, depth + 1);
                        lua_pop(L, 1);
                    }
                    return;
                }
                cbor_write_head(out, 5, count);
                lua_pushnil(L);
                while (lua_next(L, index)) {
                    if (lua_type(L, -2) == LUA_TSTRING) {
                        size_t klen = 0;
                        const char* k = lua_tolstring(L, -2, &klen);
                        cbor_write_head(out, 3, klen);
                        if (klen) {
                            const size_t off = out->size();
                            out->resize(off + klen);
                            std::memcpy(out->data() + off, k, klen);
                        }
                    } else {
                        const std::string k = to_string(L, -2);
                        cbor_write_head(out, 3, k.size());
                        if (!k.empty()) {
                            const size_t off = out->size();
                            out->resize(off + k.size());
                            std::memcpy(out->data() + off, k.data(), k.size());
                        }
                    }
                    lua_encode_cbor(L, -1, out, depth + 1);
                    lua_pop(L, 1);
                }
                return;
            }
            default:
                out->push_back(0xF6);
                return;
        }
    }

    struct PushFrameArgs {
        LuaInstance* self;
        const uint8_t* in;
        uint32_t in_len;
        bool ok;
    };

    static int l_protected_push_frame(lua_State* L) {
        auto* args = static_cast<PushFrameArgs*>(lua_touserdata(L, 1));
        const uint8_t* p = args->in;
        const uint8_t* end = args->in ? (args->in + args->in_len) : nullptr;
        if (!p || !cbor_push_lua(L, &p, end, 0, args->self) || p != end) {
            args->ok = false;
            return 0;
        }
        args->ok = true;
        return 1;
    }

    pime_status call_output(const char* name, const uint8_t* in,
                            uint32_t in_len, std::vector<uint8_t>* out) {
        if (!state_) return PIME_CLOSED;
        if (memory_limit_ > 0 && used_ * 4 >= memory_limit_ * 3) {
            lua_gc(state_, LUA_GCCOLLECT, 0);
        }
        const int base_top = lua_gettop(state_);
        auto reset_slices = [&]() {
            ws_slice_start_ = ws_slice_end_ = nullptr;
            ctx_slice_start_ = ctx_slice_end_ = nullptr;
            cfg_slice_start_ = cfg_slice_end_ = nullptr;
        };
        const int cached_ref =
            (std::strcmp(name, "process") == 0) ? ref_process_
            : (std::strcmp(name, "on_event") == 0) ? ref_on_event_
                                                   : LUA_NOREF;
        if (cached_ref != LUA_NOREF) {
            lua_rawgeti(state_, LUA_REGISTRYINDEX, cached_ref);
        } else {
            lua_getglobal(state_, "pime");
            if (!lua_istable(state_, -1)) {
                lua_settop(state_, base_top);
                return PIME_CORRUPT;
            }
            lua_getfield(state_, -1, name);
            if (!lua_isfunction(state_, -1)) {
                lua_settop(state_, base_top);
                return PIME_UNSUPPORTED;
            }
            lua_remove(state_, -2);
        }
        reset_slices();
        PushFrameArgs push_args{this, in, in_len, false};
        lua_pushcfunction(state_, &LuaInstance::l_protected_push_frame);
        lua_pushlightuserdata(state_, &push_args);
        instruction_budget_ = instructions_;
        const int push_st = lua_pcall(state_, 1, 1, 0);
        if (push_st != LUA_OK || !push_args.ok) {
            reset_slices();
            lua_settop(state_, base_top);
            if (push_st == LUA_ERRMEM) {
                lua_gc(state_, LUA_GCCOLLECT, 0);
                return PIME_NO_MEMORY;
            }
            return PIME_CORRUPT;
        }
        const bool ok = protected_call(1, 1);
        reset_slices();
        if (!ok) {
            lua_settop(state_, base_top);
            if (memory_limit_ > 0 && used_ * 5 >= memory_limit_ * 4) {
                lua_gc(state_, LUA_GCCOLLECT, 0);
            }
            return PIME_CORRUPT;
        }
        if (!lua_istable(state_, -1)) {
            lua_settop(state_, base_top);
            return PIME_CORRUPT;
        }
        out->clear();
        out->reserve(128);
        lua_encode_cbor(state_, -1, out, 0);
        lua_settop(state_, base_top);
        return PIME_OK;
    }

    static Value to_value(lua_State* L, int index) {
        index = lua_absindex(L, index);
        switch (lua_type(L, index)) {
            case LUA_TNIL:
            case LUA_TNONE:
                return Value::null();
            case LUA_TBOOLEAN:
                return Value::boolean_v(lua_toboolean(L, index) != 0);
            case LUA_TNUMBER: {
                if (lua_isinteger(L, index)) {
                    const lua_Integer value = lua_tointeger(L, index);
                    if (value < 0) return Value::int_v(value);
                    return Value::uint_v(static_cast<uint64_t>(value));
                }
                return Value::float_v(lua_tonumber(L, index));
            }
            case LUA_TSTRING: {
                /* Lua strings carry arbitrary bytes (PCM, gzip, Opus, JSON);
                 * CBOR byte strings are the only lossless mapping. Text fields
                 * are produced by the explicit string_field helpers above. */
                size_t length = 0;
                const char* data = lua_tolstring(L, index, &length);
                return Value::bytes(std::string_view(data, length));
            }
            case LUA_TTABLE: {
                const lua_Unsigned length = lua_rawlen(L, index);
                bool array = length > 0;
                lua_pushnil(L);
                while (lua_next(L, index)) {
                    if (lua_type(L, -2) != LUA_TNUMBER) array = false;
                    lua_pop(L, 1);
                }
                if (array) {
                    Value result = Value::array_v();
                    for (lua_Unsigned i = 1; i <= length; ++i) {
                        lua_rawgeti(L, index, static_cast<lua_Integer>(i));
                        result.push(to_value(L, -1));
                        lua_pop(L, 1);
                    }
                    return result;
                }
                Value result = Value::map_v();
                lua_pushnil(L);
                while (lua_next(L, index)) {
                    Value key = to_value(L, -2);
                    if (!key.is_text()) key = Value::text_v(to_string(L, -2));
                    result.set(key.as_text(), to_value(L, -1));
                    lua_pop(L, 1);
                }
                return result;
            }
            default:
                return Value::null();
        }
    }

    static std::string to_string(lua_State* L, int index) {
        switch (lua_type(L, index)) {
            case LUA_TSTRING: {
                size_t length = 0;
                const char* data = lua_tolstring(L, index, &length);
                return std::string(data, length);
            }
            case LUA_TNUMBER: {
                lua_pushvalue(L, index);
                const char* data = lua_tostring(L, -1);
                std::string text = data ? data : "";
                lua_pop(L, 1);
                return text;
            }
            default:
                return std::string();
        }
    }

    static void push_value(lua_State* L, const Value& value) {
        switch (value.type) {
            case codec::Type::Null:
                lua_pushnil(L);
                break;
            case codec::Type::Bool:
                lua_pushboolean(L, value.boolean);
                break;
            case codec::Type::UInt:
                lua_pushinteger(L, static_cast<lua_Integer>(value.uint_value));
                break;
            case codec::Type::Int:
                lua_pushinteger(L, static_cast<lua_Integer>(value.int_value));
                break;
            case codec::Type::Float:
                lua_pushnumber(L, value.float_value);
                break;
            case codec::Type::Text:
            case codec::Type::Bytes:
                lua_pushlstring(L, value.text.data(), value.text.size());
                break;
            case codec::Type::Array: {
                lua_createtable(L, static_cast<int>(value.array.size()), 0);
                int index = 1;
                for (const auto& item : value.array) {
                    push_value(L, item);
                    lua_rawseti(L, -2, index++);
                }
                break;
            }
            case codec::Type::Map: {
                lua_createtable(L, 0, static_cast<int>(value.map.size()));
                for (const auto& entry : value.map) {
                    push_value(L, entry.first);
                    push_value(L, entry.second);
                    lua_rawset(L, -3);
                }
                break;
            }
        }
    }

    /* ---- registration ------------------------------------------------- */

    static void register_api(lua_State* L);
    static int l_workspace_set(lua_State* L);
    static int l_workspace_get(lua_State* L);
    static int l_store_set(lua_State* L);
    static int l_store_get(lua_State* L);
    static int l_store_delete(lua_State* L);
    static int l_store_batch(lua_State* L);
    static int l_store_scan(lua_State* L);
    static int l_store_scan_next(lua_State* L);
    static int l_store_quota(lua_State* L);
    static int l_store_flush(lua_State* L);
    static int l_asset_open(lua_State* L);
    static int l_asset_size(lua_State* L);
    static int l_asset_read(lua_State* L);
    static int l_asset_close(lua_State* L);
    static int l_config_get(lua_State* L);
    static int l_config_list(lua_State* L);
    static int l_config_snapshot(lua_State* L);
    static int l_time(lua_State* L);
    static int l_random_bytes(lua_State* L);
    static int l_timer_start(lua_State* L);
    static int l_timer_cancel(lua_State* L);
    static int l_caps_has(lua_State* L);
    static int l_caps_list(lua_State* L);
    static int l_log(lua_State* L);
    static int l_net_request(lua_State* L);
    static int l_net_result(lua_State* L);
    static int l_net_open(lua_State* L);
    static int l_net_send(lua_State* L);
    static int l_net_close(lua_State* L);
    static int l_compress(lua_State* L);
    static int l_json_encode(lua_State* L);
    static int l_json_decode(lua_State* L);
    static int l_crypto(lua_State* L);
    static int l_crypto_unsupported(lua_State* L);
    static int l_audio(lua_State* L);
    static int l_ml_load(lua_State* L);
    static int l_ml_run(lua_State* L);
    static int l_ml_run_async(lua_State* L);
    static int l_ml_cancel(lua_State* L);
    static int l_ml_free(lua_State* L);
    static int l_thread_create(lua_State* L);
    static int l_thread_call(lua_State* L);
    static int l_emit(lua_State* L);
    static int l_ctx(lua_State* L);
    static int l_channel_create(lua_State* L);
    static int l_channel_call(lua_State* L);
    static int l_sync_mutex(lua_State* L);
    static int l_sync_condvar(lua_State* L);
    static int l_sync_method(lua_State* L);
    static int l_shm_create(lua_State* L);
    static int l_shm_method(lua_State* L);

    /* Pushes the reply to a call, or nil + error name. */
    static int push_result(lua_State* L, pime_status status,
                           const Value& result) {
        if (status != PIME_OK) {
            lua_pushnil(L);
            lua_pushstring(L, status_name(status));
            return 2;
        }
        push_value(L, result);
        return 1;
    }

    static int push_bytes_result(lua_State* L, pime_status status,
                                 const Value& result) {
        return push_result(L, status, result);
    }

    static LuaInstance* require(lua_State* L) {
        LuaInstance* self = self_of(L);
        if (!self) luaL_error(L, "pime state missing");
        return self;
    }

    static Value string_field(lua_State* L, int index) {
        return Value::text_v(to_string(L, index));
    }

    static uint64_t handle_arg(lua_State* L, int index) {
        return static_cast<uint64_t>(lua_tointeger(L, index));
    }

    std::string dir_;
    const cap::PluginCapContext* caps_ = nullptr;
    HostBridge* bridge_ = nullptr;
    std::string alias_;
    uint64_t generation_ = 0;
    uint32_t memory_mb_ = 0;
    lua_State* state_ = nullptr;
    size_t used_ = 0;
    size_t memory_limit_ = 0;
    uint64_t instruction_budget_ = 0;
    uint64_t instructions_ = 0;
    std::string error_;
    uint64_t session_id_ = 0;
    bool secure_ = false;
    uint32_t host_caps_ = 0;
    const uint8_t* ws_slice_start_ = nullptr;
    const uint8_t* ws_slice_end_ = nullptr;
    const uint8_t* ctx_slice_start_ = nullptr;
    const uint8_t* ctx_slice_end_ = nullptr;
    const uint8_t* cfg_slice_start_ = nullptr;
    const uint8_t* cfg_slice_end_ = nullptr;
    int ref_process_ = LUA_NOREF;
    int ref_on_event_ = LUA_NOREF;
    int ref_lazy_mt_ = LUA_NOREF;
    int ref_frame_config_ = LUA_NOREF;
    std::vector<uint8_t> cached_cfg_wire_;
};

}  // namespace
namespace {

void register_table(lua_State* L, const char* name, const luaL_Reg* entries) {
    lua_newtable(L);
    luaL_setfuncs(L, entries, 0);
    lua_setfield(L, -2, name);
}

}  // namespace

/* ---- threads ---------------------------------------------------------- */

phl::PluginThread::Entry LuaInstance::thread_entry(const std::string& entry,
                                                   std::string* error) {
    if (entry.empty()) {
        if (error) *error = "empty thread entry";
        return {};
    }
    auto thread_state = std::make_shared<LuaInstance>(
        dir_, caps_, bridge_, alias_, generation_, memory_mb_, instructions_);
    thread_state->session_id_ = session_id_;
    thread_state->secure_ = secure_;
    thread_state->host_caps_ = host_caps_;
    return [thread_state, entry](phl::PluginThread& thread) {
        thread_state->run_thread(entry, thread.id());
    };
}

void LuaInstance::run_thread(const std::string& entry, uint64_t tid) {
    if (open_state() != PIME_OK) return;
    lua_getglobal(state_, entry.c_str());
    if (!lua_isfunction(state_, -1)) {
        error_ = "thread entry not found: " + entry;
        lua_pop(state_, 1);
        lua_close(state_);
        state_ = nullptr;
        return;
    }
    lua_pushinteger(state_, static_cast<lua_Integer>(tid));
    protected_call(1, 0);
    lua_close(state_);
    state_ = nullptr;
}

/* ---- workspace / store ----------------------------------------------- */

int LuaInstance::l_workspace_set(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("key", string_field(L, 1));
    request.set("value", to_value(L, 2));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Workspace,
                              static_cast<uint8_t>(WorkspaceOp::Set), request,
                              &result),
        result);
}

int LuaInstance::l_workspace_get(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("key", string_field(L, 1));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Workspace,
                              static_cast<uint8_t>(WorkspaceOp::Get), request,
                              &result),
        result);
}

int LuaInstance::l_store_set(lua_State* L) {
    LuaInstance* self = require(L);
    if (lua_type(L, 1) == LUA_TSTRING && lua_type(L, 2) == LUA_TSTRING) {
        size_t klen = 0, vlen = 0;
        const char* k = lua_tolstring(L, 1, &klen);
        const char* v = lua_tolstring(L, 2, &vlen);
        const pime_status st = self->bridge_->store_set_direct(
            self->context(), std::string_view(k, klen), std::string(v, vlen));
        if (st != PIME_UNSUPPORTED) {
            if (st != PIME_OK) {
                lua_pushnil(L);
                lua_pushstring(L, status_name(st));
                return 2;
            }
            lua_newtable(L);
            return 1;
        }
    }
    Value request = Value::map_v();
    request.set("key", string_field(L, 1));
    request.set("value", to_value(L, 2));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Store, static_cast<uint8_t>(StoreOp::Set),
                              request, &result),
        result);
}

int LuaInstance::l_store_get(lua_State* L) {
    LuaInstance* self = require(L);
    if (lua_type(L, 1) == LUA_TSTRING) {
        size_t klen = 0;
        const char* k = lua_tolstring(L, 1, &klen);
        std::string val;
        bool found = false;
        const pime_status st = self->bridge_->store_get_direct(
            self->context(), std::string_view(k, klen), &val, &found);
        if (st != PIME_UNSUPPORTED) {
            if (st != PIME_OK) {
                lua_pushnil(L);
                lua_pushstring(L, status_name(st));
                return 2;
            }
            if (!found) {
                lua_pushnil(L);
                return 1;
            }
            lua_pushlstring(L, val.data(), val.size());
            return 1;
        }
    }
    Value request = Value::map_v();
    request.set("key", string_field(L, 1));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Store, static_cast<uint8_t>(StoreOp::Get), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* found = result.find("found");
    if (!found || !found->as_bool()) {
        lua_pushnil(L);
        return 1;
    }
    const Value* value = result.find("value");
    push_value(L, value ? *value : Value::null());
    return 1;
}

int LuaInstance::l_store_delete(lua_State* L) {
    LuaInstance* self = require(L);
    if (lua_type(L, 1) == LUA_TSTRING) {
        size_t klen = 0;
        const char* k = lua_tolstring(L, 1, &klen);
        bool deleted = false;
        const pime_status st = self->bridge_->store_del_direct(
            self->context(), std::string_view(k, klen), &deleted);
        if (st != PIME_UNSUPPORTED) {
            if (st != PIME_OK) {
                lua_pushnil(L);
                lua_pushstring(L, status_name(st));
                return 2;
            }
            lua_createtable(L, 0, 1);
            lua_pushboolean(L, deleted ? 1 : 0);
            lua_setfield(L, -2, "deleted");
            return 1;
        }
    }
    Value request = Value::map_v();
    request.set("key", string_field(L, 1));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Store, static_cast<uint8_t>(StoreOp::Del),
                              request, &result),
        result);
}

int LuaInstance::l_store_batch(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("ops", to_value(L, 1));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Store,
                              static_cast<uint8_t>(StoreOp::Batch), request,
                              &result),
        result);
}

int LuaInstance::l_store_scan(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("prefix", string_field(L, 1));
    if (!lua_isnoneornil(L, 2))
        request.set("limit", Value::uint_v(
                                 static_cast<uint64_t>(lua_tointeger(L, 2))));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Store, static_cast<uint8_t>(StoreOp::Scan), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_createtable(L, 0, 2);
    push_value(L, result);
    lua_setfield(L, -2, "data");
    lua_pushinteger(L, 1);
    lua_setfield(L, -2, "i");
    lua_pushcclosure(L, l_store_scan_next, 1);
    return 1;
}

int LuaInstance::l_store_scan_next(lua_State* L) {
    lua_getfield(L, lua_upvalueindex(1), "data");
    lua_getfield(L, lua_upvalueindex(1), "i");
    const lua_Integer index = lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_rawgeti(L, -1, index);
    if (lua_isnil(L, -1)) {
        lua_pushnil(L);
        return 1;
    }
    lua_getfield(L, -1, "k");
    lua_getfield(L, -2, "v");
    lua_pushinteger(L, index + 1);
    lua_setfield(L, lua_upvalueindex(1), "i");
    return 2;
}

int LuaInstance::l_store_quota(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Store, static_cast<uint8_t>(StoreOp::Quota), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* used = result.find("used");
    const Value* limit = result.find("limit");
    lua_pushinteger(L, static_cast<lua_Integer>(used ? used->as_uint() : 0));
    lua_pushinteger(L, static_cast<lua_Integer>(limit ? limit->as_uint() : 0));
    return 2;
}

int LuaInstance::l_store_flush(lua_State* L) {
    LuaInstance* self = require(L);
    const pime_status dst = self->bridge_->store_flush_direct(self->context());
    if (dst != PIME_UNSUPPORTED) {
        if (dst != PIME_OK) {
            lua_pushnil(L);
            lua_pushstring(L, status_name(dst));
            return 2;
        }
        lua_pushboolean(L, 1);
        return 1;
    }
    Value request = Value::map_v();
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Store, static_cast<uint8_t>(StoreOp::Flush), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

/* ---- asset ------------------------------------------------------------ */

int LuaInstance::l_asset_open(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("path", string_field(L, 1));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Asset, static_cast<uint8_t>(AssetOp::Open), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* handle = result.find("handle");
    lua_pushinteger(L, static_cast<lua_Integer>(handle ? handle->as_uint() : 0));
    return 1;
}

int LuaInstance::l_asset_size(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("handle", Value::uint_v(handle_arg(L, 1)));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Asset, static_cast<uint8_t>(AssetOp::Size), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* size = result.find("size");
    lua_pushinteger(L, static_cast<lua_Integer>(size ? size->as_uint() : 0));
    return 1;
}

int LuaInstance::l_asset_read(lua_State* L) {
    LuaInstance* self = require(L);
    uint8_t op = static_cast<uint8_t>(AssetOp::Read);
    if (lua_isinteger(L, lua_upvalueindex(1)))
        op = static_cast<uint8_t>(lua_tointeger(L, lua_upvalueindex(1)));
    Value request = Value::map_v();
    request.set("handle", Value::uint_v(handle_arg(L, 1)));
    request.set("offset", Value::uint_v(
                             static_cast<uint64_t>(lua_tointeger(L, 2))));
    request.set("len", Value::uint_v(
                           static_cast<uint64_t>(lua_tointeger(L, 3))));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Asset, op, request, &result), result);
}

int LuaInstance::l_asset_close(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("handle", Value::uint_v(handle_arg(L, 1)));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Asset, static_cast<uint8_t>(AssetOp::Close), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

/* ---- config ----------------------------------------------------------- */

int LuaInstance::l_config_get(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("key", string_field(L, 1));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Config, static_cast<uint8_t>(ConfigOp::Get), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* found = result.find("found");
    if (!found || !found->as_bool()) {
        lua_pushnil(L);
        return 1;
    }
    const Value* value = result.find("value");
    push_value(L, value ? *value : Value::null());
    return 1;
}

int LuaInstance::l_config_list(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("prefix", string_field(L, 1));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Config,
                              static_cast<uint8_t>(ConfigOp::List), request,
                              &result),
        result);
}

int LuaInstance::l_config_snapshot(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Config, static_cast<uint8_t>(ConfigOp::Snapshot), request,
        &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* id = result.find("id");
    lua_pushinteger(L, static_cast<lua_Integer>(id ? id->as_uint() : 0));
    return 1;
}

/* ---- time / random / timer / caps ------------------------------------ */

int LuaInstance::l_time(lua_State* L) {
    LuaInstance* self = require(L);
    const uint32_t kind =
        static_cast<uint32_t>(lua_tointeger(L, lua_upvalueindex(1)));
    uint64_t val = 0;
    const pime_status dst = self->bridge_->time_query(self->context(), kind, &val);
    if (dst != PIME_UNSUPPORTED) {
        if (dst != PIME_OK) {
            lua_pushnil(L);
            lua_pushstring(L, status_name(dst));
            return 2;
        }
        lua_pushinteger(L, static_cast<lua_Integer>(val));
        return 1;
    }
    Value request = Value::map_v();
    request.set("kind", Value::uint_v(kind));
    Value result;
    const pime_status status =
        self->invoke_value(HostKind::Time, 0, request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* value = result.find("value");
    lua_pushinteger(L, static_cast<lua_Integer>(value ? value->as_uint() : 0));
    return 1;
}

int LuaInstance::l_random_bytes(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("len", Value::uint_v(
                           static_cast<uint64_t>(lua_tointeger(L, 1))));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Random, 0, request, &result), result);
}

int LuaInstance::l_timer_start(lua_State* L) {
    LuaInstance* self = require(L);
    const bool repeat = lua_toboolean(L, lua_upvalueindex(1)) != 0;
    Value request = Value::map_v();
    request.set(repeat ? "interval_ms" : "delay_ms",
                Value::uint_v(static_cast<uint64_t>(lua_tointeger(L, 1))));
    request.set("event_id", string_field(L, 2));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Timer,
        static_cast<uint8_t>(repeat ? TimerOp::Every : TimerOp::After),
        request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* id = result.find("id");
    lua_pushinteger(L, static_cast<lua_Integer>(id ? id->as_uint() : 0));
    return 1;
}

int LuaInstance::l_timer_cancel(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("id", Value::uint_v(handle_arg(L, 1)));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Timer, static_cast<uint8_t>(TimerOp::Cancel), request,
        &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

int LuaInstance::l_caps_has(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Caps, static_cast<uint8_t>(CapsOp::Query), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const std::string wanted = to_string(L, 1);
    bool found = false;
    if (const Value* list = result.find("capabilities");
        list && list->is_array()) {
        for (const auto& item : list->array)
            if (std::string(item.as_text()) == wanted) found = true;
    }
    lua_pushboolean(L, found);
    return 1;
}

int LuaInstance::l_caps_list(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Caps, static_cast<uint8_t>(CapsOp::Query), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* list = result.find("capabilities");
    push_value(L, list ? *list : Value::array_v());
    return 1;
}

/* ---- log -------------------------------------------------------------- */

int LuaInstance::l_log(lua_State* L) {
    LuaInstance* self = require(L);
    int level = PIME_LOG_INFO;
    /* Called through the pime.log table's __call, the table itself is the
     * first argument; the level/tag/message start one slot later. */
    int tag_index = 1;
    int msg_index = 2;
    if (lua_toboolean(L, lua_upvalueindex(2))) {
        level = static_cast<int>(lua_tointeger(L, lua_upvalueindex(1)));
    } else {
        const int first = lua_istable(L, 1) ? 2 : 1;
        if (lua_type(L, first) == LUA_TNUMBER) {
            level = static_cast<int>(lua_tointeger(L, first));
        } else {
            const std::string name = to_string(L, first);
            if (name == "error") level = PIME_LOG_ERROR;
            else if (name == "warn") level = PIME_LOG_WARN;
            else if (name == "debug") level = PIME_LOG_DEBUG;
            else if (name == "trace") level = PIME_LOG_TRACE;
            else level = PIME_LOG_INFO;
        }
        tag_index = first + 1;
        msg_index = first + 2;
    }
    Value request = Value::map_v();
    request.set("level", Value::uint_v(static_cast<uint64_t>(level)));
    request.set("tag", string_field(L, tag_index));
    request.set("message", string_field(L, msg_index));
    Value result;
    const pime_status status =
        self->invoke_value(HostKind::Log, 0, request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    return 0;
}

/* ---- net -------------------------------------------------------------- */

int LuaInstance::l_net_request(lua_State* L) {
    LuaInstance* self = require(L);
    const Value request = to_value(L, 1);
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Net, static_cast<uint8_t>(NetOp::Http), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* id = result.find("request");
    lua_pushinteger(L, static_cast<lua_Integer>(id ? id->as_uint() : 0));
    return 1;
}

int LuaInstance::l_net_result(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("request", Value::uint_v(handle_arg(L, 1)));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Net,
                              static_cast<uint8_t>(NetOp::Result), request,
                              &result),
        result);
}

int LuaInstance::l_net_open(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("proto", string_field(L, 1));
    request.set("url", string_field(L, 2));
    if (!lua_isnoneornil(L, 3)) request.set("options", to_value(L, 3));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Net, static_cast<uint8_t>(NetOp::Open), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* id = result.find("id");
    lua_pushinteger(L, static_cast<lua_Integer>(id ? id->as_uint() : 0));
    return 1;
}

int LuaInstance::l_net_send(lua_State* L) {
    LuaInstance* self = require(L);
    bool binary = lua_tointeger(L, lua_upvalueindex(1)) != 0;
    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "binary");
        if (!lua_isnil(L, -1)) binary = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    Value request = Value::map_v();
    request.set("id", Value::uint_v(handle_arg(L, 1)));
    request.set("data", to_value(L, 2));
    request.set("binary", Value::boolean_v(binary));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Net, static_cast<uint8_t>(NetOp::Send), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

int LuaInstance::l_net_close(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("id", Value::uint_v(handle_arg(L, 1)));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Net, static_cast<uint8_t>(NetOp::Close), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

/* ---- compress --------------------------------------------------------- */

int LuaInstance::l_compress(lua_State* L) {
    LuaInstance* self = require(L);
    const int op = static_cast<int>(lua_tointeger(L, lua_upvalueindex(1)));
    Value request = Value::map_v();
    request.set("data", to_value(L, 1));
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Compress, static_cast<uint8_t>(op),
                              request, &result),
        result);
}

/* ---- json ------------------------------------------------------------- */

int LuaInstance::l_json_encode(lua_State* L) {
    const Value value = to_value(L, 1);
    std::string text;
    codec::encode_json(value, &text);
    lua_pushlstring(L, text.data(), text.size());
    return 1;
}

int LuaInstance::l_json_decode(lua_State* L) {
    const std::string text = to_string(L, 1);
    Value value;
    const pime_status status = codec::decode_json(text, &value);
    if (status != PIME_OK) {
        lua_pushnil(L);
        lua_pushstring(L, status_name(status));
        return 2;
    }
    push_value(L, value);
    return 1;
}

/* ---- crypto ----------------------------------------------------------- */

int LuaInstance::l_crypto(lua_State* L) {
    LuaInstance* self = require(L);
    const std::string name = lua_tostring(L, lua_upvalueindex(1));
    Value request = Value::map_v();
    uint8_t op = 0;
    if (name == "digest") {
        request.set("alg", string_field(L, 1));
        request.set("data", to_value(L, 2));
    } else if (name == "mac") {
        op = 1;
        request.set("alg", string_field(L, 1));
        request.set("key", to_value(L, 2));
        request.set("data", to_value(L, 3));
    } else if (name == "cipher" || name == "encrypt") {
        op = 2;
        request.set("alg", string_field(L, 1));
        request.set("key", to_value(L, 2));
        request.set("iv", to_value(L, 3));
        request.set("aad", to_value(L, 4));
        request.set("plaintext", to_value(L, 5));
    } else if (name == "decrypt") {
        op = 3;
        request.set("alg", string_field(L, 1));
        request.set("key", to_value(L, 2));
        request.set("iv", to_value(L, 3));
        request.set("aad", to_value(L, 4));
        request.set("ciphertext", to_value(L, 5));
        request.set("tag", to_value(L, 6));
    } else if (name == "random") {
        op = 4;
        request.set("len", Value::uint_v(
                               static_cast<uint64_t>(lua_tointeger(L, 1))));
    } else if (name == "verify") {
        op = 5;
        request.set("key", to_value(L, 1));
        request.set("alg", string_field(L, 2));
        request.set("data", to_value(L, 3));
        request.set("sig", to_value(L, 4));
    } else if (name == "sign") {
        op = 6;
        request.set("key", to_value(L, 1));
        request.set("alg", string_field(L, 2));
        request.set("data", to_value(L, 3));
    } else if (name == "kdf") {
        op = 7;
        request.set("alg", string_field(L, 1));
        request.set("key", to_value(L, 2));
        request.set("salt", to_value(L, 3));
        request.set("info", to_value(L, 4));
        request.set("len", Value::uint_v(
                               static_cast<uint64_t>(lua_tointeger(L, 5))));
    } else if (name == "x509_verify") {
        op = 8;
        request.set("cert", to_value(L, 1));
        request.set("ca", to_value(L, 2));
    } else {
        lua_pushnil(L);
        lua_pushstring(L, status_name(PIME_UNSUPPORTED));
        return 2;
    }
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Crypto, op, request, &result), result);
}

int LuaInstance::l_crypto_unsupported(lua_State* L) {
    (void)L;
    lua_pushnil(L);
    lua_pushstring(L, status_name(PIME_UNSUPPORTED));
    return 2;
}

/* ---- audio ------------------------------------------------------------ */

int LuaInstance::l_audio(lua_State* L) {
    LuaInstance* self = require(L);
    const int op = static_cast<int>(lua_tointeger(L, lua_upvalueindex(1)));
    Value request = Value::map_v();
    if (op == 6) {
        Value frame = to_value(L, 1);
        if (frame.is_map()) request = frame;
        const Value* format = request.find("format");
        if (format) {
            if (const Value* rate = format->find("rate"))
                request.set("from_rate", *rate);
            if (const Value* channels = format->find("channels"))
                request.set("from_channels", *channels);
            if (const Value* value = format->find("format"))
                request.set("from_format", *value);
        }
        const Value to = to_value(L, 2);
        if (const Value* rate = to.find("rate")) request.set("to_rate", *rate);
        if (const Value* channels = to.find("channels"))
            request.set("to_channels", *channels);
        if (const Value* value = to.find("format"))
            request.set("to_format", *value);
    } else {
        const Value first = to_value(L, 1);
        if (first.is_map()) request = first;
        if (!lua_isnoneornil(L, 2)) {
            const Value options = to_value(L, 2);
            if (options.is_map())
                for (const auto& entry : options.map)
                    request.set(entry.first.as_text(), entry.second);
        }
    }
    Value result;
    return push_result(
        L, self->invoke_value(HostKind::Audio, static_cast<uint8_t>(op),
                              request, &result),
        result);
}

/* ---- ml --------------------------------------------------------------- */

int LuaInstance::l_ml_load(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("model", string_field(L, 1));
    if (!lua_isnoneornil(L, 2)) request.set("options", to_value(L, 2));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Ml, static_cast<uint8_t>(MlOp::Load), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* session = result.find("session");
    lua_pushinteger(L,
                    static_cast<lua_Integer>(session ? session->as_uint() : 0));
    return 1;
}

int LuaInstance::l_ml_run(lua_State* L) {
    LuaInstance* self = require(L);
    const Value tensor = to_value(L, 2);
    std::vector<uint8_t> encoded;
    codec::encode(tensor, &encoded);
    Value request = Value::map_v();
    request.set("session", Value::uint_v(handle_arg(L, 1)));
    request.set("in", Value::bytes(std::string_view(
                           reinterpret_cast<const char*>(encoded.data()),
                           encoded.size())));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Ml, static_cast<uint8_t>(MlOp::Run), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    if (result.is_text() || result.is_bytes()) {
        Value decoded;
        const std::string_view bytes = result.as_bytes();
        if (codec::decode(
                reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                &decoded) == PIME_OK) {
            push_value(L, decoded);
            return 1;
        }
    }
    push_value(L, result);
    return 1;
}

int LuaInstance::l_ml_run_async(lua_State* L) {
    LuaInstance* self = require(L);
    const Value tensor = to_value(L, 2);
    std::vector<uint8_t> encoded;
    codec::encode(tensor, &encoded);
    Value request = Value::map_v();
    request.set("session", Value::uint_v(handle_arg(L, 1)));
    request.set("in", Value::bytes(std::string_view(
                           reinterpret_cast<const char*>(encoded.data()),
                           encoded.size())));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Ml, static_cast<uint8_t>(MlOp::RunAsync), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* job = result.find("job");
    lua_pushinteger(L, static_cast<lua_Integer>(job ? job->as_uint() : 0));
    return 1;
}

int LuaInstance::l_ml_cancel(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("job", Value::uint_v(handle_arg(L, 1)));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Ml, static_cast<uint8_t>(MlOp::Cancel), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

int LuaInstance::l_ml_free(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("session", Value::uint_v(handle_arg(L, 1)));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Ml, static_cast<uint8_t>(MlOp::Free), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

/* ---- threads / emit --------------------------------------------------- */

int LuaInstance::l_thread_create(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = to_value(L, 1);
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Thread, static_cast<uint8_t>(ThreadOp::Create), request,
        &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* tid = result.find("tid");
    lua_pushinteger(L, static_cast<lua_Integer>(tid ? tid->as_uint() : 0));
    return 1;
}

int LuaInstance::l_thread_call(lua_State* L) {
    LuaInstance* self = require(L);
    const int op = static_cast<int>(lua_tointeger(L, lua_upvalueindex(1)));
    Value request = Value::map_v();
    request.set("tid", Value::uint_v(handle_arg(L, 1)));
    if (op == static_cast<int>(ThreadOp::Post)) {
        const Value message = to_value(L, 2);
        std::vector<uint8_t> encoded;
        codec::encode(message, &encoded);
        request.set("data", Value::bytes(std::string_view(
                                reinterpret_cast<const char*>(encoded.data()),
                                encoded.size())));
        if (!lua_isnoneornil(L, 3))
            request.set("timeout_ms",
                        Value::uint_v(static_cast<uint64_t>(
                            lua_tointeger(L, 3))));
    } else if (op == static_cast<int>(ThreadOp::Recv)) {
        request.set("timeout_ms", Value::uint_v(static_cast<uint64_t>(
                                      lua_isnoneornil(L, 2)
                                          ? 0xFFFFFFFFu
                                          : lua_tointeger(L, 2))));
    } else if (op == static_cast<int>(ThreadOp::Park) ||
               op == static_cast<int>(ThreadOp::Join)) {
        if (!lua_isnoneornil(L, 2))
            request.set("timeout_ms",
                        Value::uint_v(static_cast<uint64_t>(
                            lua_tointeger(L, 2))));
    }
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Thread, static_cast<uint8_t>(op), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    if (op == static_cast<int>(ThreadOp::Recv) &&
        (result.is_text() || result.is_bytes())) {
        Value decoded;
        const std::string_view bytes = result.as_bytes();
        if (codec::decode(
                reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                &decoded) == PIME_OK) {
            push_value(L, decoded);
            return 1;
        }
        push_value(L, result);
        return 1;
    }
    lua_pushboolean(L, 1);
    return 1;
}

int LuaInstance::l_emit(lua_State* L) {
    LuaInstance* self = require(L);
    const uint64_t session = static_cast<uint64_t>(lua_tointeger(L, 1));
    const Value output = to_value(L, 2);
    std::vector<uint8_t> encoded;
    codec::encode(output, &encoded);
    const pime_status status = self->emit(
        session, encoded.data(), static_cast<uint32_t>(encoded.size()));
    if (status != PIME_OK) return push_result(L, status, Value::null());
    lua_pushboolean(L, 1);
    return 1;
}

/* ---- ctx / channel / sync / shm -------------------------------------- */

int LuaInstance::l_ctx(lua_State* L) {
    LuaInstance* self = require(L);
    const int op = static_cast<int>(lua_tointeger(L, lua_upvalueindex(1)));
    Value request = Value::map_v();
    if (op == static_cast<int>(CtxOp::Acquire)) {
        request.set("name", string_field(L, 1));
        request.set("kind", string_field(L, 2));
        uint64_t flags = 0;
        if (!lua_isnoneornil(L, 4) && lua_istable(L, 4)) {
            lua_getfield(L, 4, "create");
            if (lua_toboolean(L, -1)) flags |= PIME_CTX_CREATE;
            lua_pop(L, 1);
            lua_getfield(L, 4, "pin");
            if (lua_toboolean(L, -1)) flags |= PIME_CTX_PIN;
            lua_pop(L, 1);
            lua_getfield(L, 4, "share");
            if (lua_toboolean(L, -1)) flags |= PIME_CTX_SHARE;
            lua_pop(L, 1);
            lua_getfield(L, 4, "schema");
            if (lua_isinteger(L, -1))
                request.set("schema",
                            Value::uint_v(static_cast<uint64_t>(
                                lua_tointeger(L, -1))));
            lua_pop(L, 1);
        }
        request.set("flags", Value::uint_v(flags));
    } else if (op == static_cast<int>(CtxOp::Drop) ||
               op == static_cast<int>(CtxOp::Info)) {
        request.set("name", string_field(L, 1));
        request.set("kind", string_field(L, 2));
    } else if (op == static_cast<int>(CtxOp::Pin)) {
        request.set("handle", Value::uint_v(handle_arg(L, 1)));
        request.set("pin", Value::boolean_v(lua_toboolean(L, 2) != 0));
    } else if (op == static_cast<int>(CtxOp::Call)) {
        request.set("handle", Value::uint_v(handle_arg(L, 1)));
        const Value input = to_value(L, 3);
        std::vector<uint8_t> encoded;
        codec::encode(input, &encoded);
        request.set("in", Value::bytes(std::string_view(
                               reinterpret_cast<const char*>(encoded.data()),
                               encoded.size())));
    } else {
        request.set("handle", Value::uint_v(handle_arg(L, 1)));
    }
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Ctx, static_cast<uint8_t>(op), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    if (op == static_cast<int>(CtxOp::Acquire)) {
        const Value* handle = result.find("handle");
        lua_pushinteger(L,
                        static_cast<lua_Integer>(handle ? handle->as_uint() : 0));
        return 1;
    }
    if (op == static_cast<int>(CtxOp::Call) && result.is_bytes()) {
        Value decoded;
        const std::string_view bytes = result.as_bytes();
        if (codec::decode(
                reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                &decoded) == PIME_OK) {
            push_value(L, decoded);
            return 1;
        }
    }
    push_value(L, result);
    return 1;
}

int LuaInstance::l_channel_create(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("capacity",
                Value::uint_v(static_cast<uint64_t>(
                    lua_isnoneornil(L, 1) ? 0 : lua_tointeger(L, 1))));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Channel, static_cast<uint8_t>(ChannelOp::Create), request,
        &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* handle = result.find("handle");
    lua_pushinteger(L, static_cast<lua_Integer>(handle ? handle->as_uint() : 0));
    return 1;
}

int LuaInstance::l_channel_call(lua_State* L) {
    LuaInstance* self = require(L);
    const int op = static_cast<int>(lua_tointeger(L, lua_upvalueindex(1)));
    Value request = Value::map_v();
    request.set("handle", Value::uint_v(handle_arg(L, 1)));
    if (op == static_cast<int>(ChannelOp::Send)) {
        Value message = to_value(L, 2);
        std::vector<uint8_t> encoded;
        codec::encode(message, &encoded);
        request.set("data", Value::bytes(std::string_view(
                                reinterpret_cast<const char*>(encoded.data()),
                                encoded.size())));
        if (!lua_isnoneornil(L, 3))
            request.set("timeout_ms",
                        Value::uint_v(static_cast<uint64_t>(
                            lua_tointeger(L, 3))));
    } else if (op == static_cast<int>(ChannelOp::Recv)) {
        if (!lua_isnoneornil(L, 2))
            request.set("timeout_ms",
                        Value::uint_v(static_cast<uint64_t>(
                            lua_tointeger(L, 2))));
    } else if (op == static_cast<int>(ChannelOp::Close)) {
        const std::string mode = to_string(L, 2);
        request.set("abort", Value::boolean_v(mode == "abort"));
    }
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Channel, static_cast<uint8_t>(op), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    if (op == static_cast<int>(ChannelOp::Recv) && result.is_map()) {
        push_value(L, result);
        return 1;
    }
    lua_pushboolean(L, 1);
    return 1;
}

int LuaInstance::l_sync_method(lua_State* L) {
    LuaInstance* self = require(L);
    const uint64_t handle =
        static_cast<uint64_t>(lua_tointeger(L, lua_upvalueindex(1)));
    const int op = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    Value request = Value::map_v();
    request.set("handle", Value::uint_v(handle));
    const int base = lua_istable(L, 1) ? 2 : 1;
    if (op == static_cast<int>(SyncOp::MutexLock)) {
        if (!lua_isnoneornil(L, base))
            request.set("timeout_ms", Value::uint_v(static_cast<uint64_t>(
                                          lua_tointeger(L, base))));
    } else if (op == static_cast<int>(SyncOp::CondvarWait)) {
        if (lua_istable(L, base)) {
            lua_getfield(L, base, "handle");
            request.set("mutex", Value::uint_v(static_cast<uint64_t>(
                                     lua_tointeger(L, -1))));
            lua_pop(L, 1);
        }
        if (!lua_isnoneornil(L, base + 1))
            request.set("timeout_ms", Value::uint_v(static_cast<uint64_t>(
                                          lua_tointeger(L, base + 1))));
    }
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Sync, static_cast<uint8_t>(op), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    lua_pushboolean(L, 1);
    return 1;
}

int LuaInstance::l_sync_mutex(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    if (!lua_isnoneornil(L, 1) && lua_istable(L, 1)) {
        lua_getfield(L, 1, "recursive");
        request.set("recursive", Value::boolean_v(lua_toboolean(L, -1) != 0));
        lua_pop(L, 1);
    }
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Sync, static_cast<uint8_t>(SyncOp::MutexCreate), request,
        &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* value = result.find("handle");
    const lua_Integer handle =
        static_cast<lua_Integer>(value ? value->as_uint() : 0);
    lua_createtable(L, 0, 3);
    lua_pushinteger(L, handle);
    lua_setfield(L, -2, "handle");
    lua_pushinteger(L, handle);
    lua_pushinteger(L, static_cast<lua_Integer>(SyncOp::MutexLock));
    lua_pushcclosure(L, l_sync_method, 2);
    lua_setfield(L, -2, "lock");
    lua_pushinteger(L, handle);
    lua_pushinteger(L, static_cast<lua_Integer>(SyncOp::MutexUnlock));
    lua_pushcclosure(L, l_sync_method, 2);
    lua_setfield(L, -2, "unlock");
    return 1;
}

int LuaInstance::l_sync_condvar(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Sync, static_cast<uint8_t>(SyncOp::CondvarCreate), request,
        &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* value = result.find("handle");
    const lua_Integer handle =
        static_cast<lua_Integer>(value ? value->as_uint() : 0);
    lua_createtable(L, 0, 4);
    lua_pushinteger(L, handle);
    lua_setfield(L, -2, "handle");
    const struct {
        const char* name;
        SyncOp op;
    } methods[] = {{"wait", SyncOp::CondvarWait},
                   {"signal", SyncOp::CondvarSignal},
                   {"broadcast", SyncOp::CondvarBroadcast}};
    for (const auto& method : methods) {
        lua_pushinteger(L, handle);
        lua_pushinteger(L, static_cast<lua_Integer>(method.op));
        lua_pushcclosure(L, l_sync_method, 2);
        lua_setfield(L, -2, method.name);
    }
    return 1;
}

int LuaInstance::l_shm_create(lua_State* L) {
    LuaInstance* self = require(L);
    Value request = Value::map_v();
    request.set("size",
                Value::uint_v(static_cast<uint64_t>(lua_tointeger(L, 1))));
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Shm, static_cast<uint8_t>(ShmOp::Create), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    const Value* value = result.find("handle");
    const lua_Integer handle =
        static_cast<lua_Integer>(value ? value->as_uint() : 0);
    lua_createtable(L, 0, 7);
    lua_pushinteger(L, handle);
    lua_setfield(L, -2, "handle");
    const struct {
        const char* name;
        ShmOp op;
    } methods[] = {{"read", ShmOp::Read},     {"write", ShmOp::Write},
                   {"resize", ShmOp::Resize}, {"map", ShmOp::Map},
                   {"unmap", ShmOp::Unmap},   {"close", ShmOp::Close}};
    for (const auto& method : methods) {
        lua_pushinteger(L, handle);
        lua_pushinteger(L, static_cast<lua_Integer>(method.op));
        lua_pushcclosure(L, l_shm_method, 2);
        lua_setfield(L, -2, method.name);
    }
    return 1;
}

int LuaInstance::l_shm_method(lua_State* L) {
    LuaInstance* self = require(L);
    const uint64_t handle =
        static_cast<uint64_t>(lua_tointeger(L, lua_upvalueindex(1)));
    const int op = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    Value request = Value::map_v();
    request.set("handle", Value::uint_v(handle));
    const int base = lua_istable(L, 1) ? 2 : 1;
    if (op == static_cast<int>(ShmOp::Read)) {
        request.set("offset", Value::uint_v(
                                  static_cast<uint64_t>(lua_tointeger(L, base))));
        request.set("len", Value::uint_v(static_cast<uint64_t>(
                               lua_tointeger(L, base + 1))));
    } else if (op == static_cast<int>(ShmOp::Write)) {
        request.set("offset", Value::uint_v(
                                  static_cast<uint64_t>(lua_tointeger(L, base))));
        request.set("data", to_value(L, base + 1));
    } else if (op == static_cast<int>(ShmOp::Resize)) {
        request.set("size", Value::uint_v(
                                static_cast<uint64_t>(lua_tointeger(L, base))));
    }
    Value result;
    const pime_status status = self->invoke_value(
        HostKind::Shm, static_cast<uint8_t>(op), request, &result);
    if (status != PIME_OK) return push_result(L, status, result);
    if (op == static_cast<int>(ShmOp::Read) ||
        op == static_cast<int>(ShmOp::Map)) {
        push_value(L, result);
        return 1;
    }
    lua_pushboolean(L, 1);
    return 1;
}

/* ---- registration ----------------------------------------------------- */

void LuaInstance::register_api(lua_State* L) {
    lua_newtable(L);

    const luaL_Reg workspace[] = {
        {"set", l_workspace_set}, {"get", l_workspace_get}, {nullptr, nullptr}};
    register_table(L, "workspace", workspace);

    const luaL_Reg store[] = {
        {"set", l_store_set},       {"get", l_store_get},
        {"delete", l_store_delete}, {"batch", l_store_batch},
        {"scan", l_store_scan},     {"quota", l_store_quota},
        {"flush", l_store_flush},   {nullptr, nullptr}};
    register_table(L, "store", store);

    const luaL_Reg asset[] = {
        {"open", l_asset_open}, {"size", l_asset_size}, {"read", l_asset_read},
        {"close", l_asset_close}, {nullptr, nullptr}};
    register_table(L, "asset", asset);
    lua_getfield(L, -1, "asset");
    lua_pushinteger(L, static_cast<lua_Integer>(AssetOp::Map));
    lua_pushcclosure(L, l_asset_read, 1);
    lua_setfield(L, -2, "map");
    lua_pop(L, 1);

    const luaL_Reg config[] = {
        {"get", l_config_get},           {"list", l_config_list},
        {"snapshot", l_config_snapshot}, {nullptr, nullptr}};
    register_table(L, "config", config);

    lua_newtable(L);
    const char* time_names[] = {"monotonic_ms", "wall_ms", "timezone_offset"};
    for (int i = 0; i < 3; ++i) {
        lua_pushinteger(L, i);
        lua_pushcclosure(L, l_time, 1);
        lua_setfield(L, -2, time_names[i]);
    }
    lua_setfield(L, -2, "time");

    lua_newtable(L);
    lua_pushcfunction(L, l_random_bytes);
    lua_setfield(L, -2, "bytes");
    lua_setfield(L, -2, "random");

    lua_newtable(L);
    lua_pushboolean(L, 0);
    lua_pushcclosure(L, l_timer_start, 1);
    lua_setfield(L, -2, "after");
    lua_pushboolean(L, 1);
    lua_pushcclosure(L, l_timer_start, 1);
    lua_setfield(L, -2, "every");
    lua_pushcfunction(L, l_timer_cancel);
    lua_setfield(L, -2, "cancel");
    lua_setfield(L, -2, "timer");

    lua_newtable(L);
    lua_pushcfunction(L, l_caps_has);
    lua_setfield(L, -2, "has");
    lua_pushcfunction(L, l_caps_list);
    lua_setfield(L, -2, "list");
    lua_setfield(L, -2, "caps");

    lua_newtable(L);
    const struct {
        const char* name;
        int level;
    } levels[] = {{"error", PIME_LOG_ERROR}, {"warn", PIME_LOG_WARN},
                  {"info", PIME_LOG_INFO},   {"debug", PIME_LOG_DEBUG}};
    for (const auto& level : levels) {
        lua_pushinteger(L, level.level);
        lua_pushboolean(L, 1);
        lua_pushcclosure(L, l_log, 2);
        lua_setfield(L, -2, level.name);
    }
    lua_newtable(L);
    lua_pushcfunction(L, l_log);
    lua_setfield(L, -2, "__call");
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "log");

    lua_newtable(L);
    lua_pushcfunction(L, l_net_request);
    lua_setfield(L, -2, "request");
    lua_pushcfunction(L, l_net_result);
    lua_setfield(L, -2, "result");
    lua_pushcfunction(L, l_net_open);
    lua_setfield(L, -2, "open");
    lua_pushcfunction(L, l_net_send);
    lua_setfield(L, -2, "send");
    lua_pushinteger(L, 0);
    lua_pushcclosure(L, l_net_send, 1);
    lua_setfield(L, -2, "send_text");
    lua_pushinteger(L, 1);
    lua_pushcclosure(L, l_net_send, 1);
    lua_setfield(L, -2, "send_binary");
    lua_pushcfunction(L, l_net_close);
    lua_setfield(L, -2, "close");
    lua_setfield(L, -2, "net");

    lua_newtable(L);
    lua_pushinteger(L, static_cast<lua_Integer>(CompressOp::Gzip));
    lua_pushcclosure(L, l_compress, 1);
    lua_setfield(L, -2, "gzip");
    lua_pushinteger(L, static_cast<lua_Integer>(CompressOp::Gunzip));
    lua_pushcclosure(L, l_compress, 1);
    lua_setfield(L, -2, "gunzip");
    lua_setfield(L, -2, "compress");

    lua_newtable(L);
    lua_pushcfunction(L, l_json_encode);
    lua_setfield(L, -2, "encode");
    lua_pushcfunction(L, l_json_decode);
    lua_setfield(L, -2, "decode");
    lua_setfield(L, -2, "json");

    lua_newtable(L);
    const char* crypto_names[] = {"digest", "mac",     "cipher", "decrypt",
                                  "random", "verify",  "sign",   "kdf",
                                  "x509_verify"};
    for (const char* name : crypto_names) {
        lua_pushstring(L, name);
        lua_pushcclosure(L, l_crypto, 1);
        lua_setfield(L, -2, name);
    }
    for (const char* name : {"key_import", "key_destroy"}) {
        lua_pushcfunction(L, l_crypto_unsupported);
        lua_setfield(L, -2, name);
    }
    lua_setfield(L, -2, "crypto");

    lua_newtable(L);
    const struct {
        const char* name;
        AudioOp op;
    } audio_functions[] = {
        {"capture_start", AudioOp::CaptureStart},
        {"capture_stop", AudioOp::CaptureStop},
        {"capture_read", AudioOp::CaptureRead},
        {"play", AudioOp::PlaybackStart},
        {"playback_start", AudioOp::PlaybackStart},
        {"playback_stop", AudioOp::PlaybackStop},
        {"playback_write", AudioOp::PlaybackWrite}};
    for (const auto& entry : audio_functions) {
        lua_pushinteger(L, static_cast<lua_Integer>(entry.op));
        lua_pushcclosure(L, l_audio, 1);
        lua_setfield(L, -2, entry.name);
    }
    lua_newtable(L);
    lua_pushinteger(L, static_cast<lua_Integer>(AudioOp::PcmConvert));
    lua_pushcclosure(L, l_audio, 1);
    lua_setfield(L, -2, "convert");
    lua_setfield(L, -2, "pcm");
    lua_newtable(L);
    lua_pushinteger(L, static_cast<lua_Integer>(AudioOp::OpusEncode));
    lua_pushcclosure(L, l_audio, 1);
    lua_setfield(L, -2, "encode");
    lua_pushinteger(L, static_cast<lua_Integer>(AudioOp::OpusDecode));
    lua_pushcclosure(L, l_audio, 1);
    lua_setfield(L, -2, "decode");
    lua_setfield(L, -2, "opus");
    lua_setfield(L, -2, "audio");

    lua_newtable(L);
    lua_pushcfunction(L, l_ml_load);
    lua_setfield(L, -2, "load");
    lua_pushcfunction(L, l_ml_run);
    lua_setfield(L, -2, "run");
    lua_pushcfunction(L, l_ml_run_async);
    lua_setfield(L, -2, "run_async");
    lua_pushcfunction(L, l_ml_cancel);
    lua_setfield(L, -2, "cancel");
    lua_pushcfunction(L, l_ml_free);
    lua_setfield(L, -2, "free");
    lua_setfield(L, -2, "ml");

    lua_newtable(L);
    lua_pushcfunction(L, l_thread_create);
    lua_setfield(L, -2, "create");
    const struct {
        const char* name;
        ThreadOp op;
    } thread_functions[] = {{"post", ThreadOp::Post},
                            {"recv", ThreadOp::Recv},
                            {"park", ThreadOp::Park},
                            {"unpark", ThreadOp::Unpark},
                            {"close", ThreadOp::Close},
                            {"join", ThreadOp::Join},
                            {"info", ThreadOp::Info}};
    for (const auto& entry : thread_functions) {
        lua_pushinteger(L, static_cast<lua_Integer>(entry.op));
        lua_pushcclosure(L, l_thread_call, 1);
        lua_setfield(L, -2, entry.name);
    }
    lua_setfield(L, -2, "thread");
    lua_pushcfunction(L, l_emit);
    lua_setfield(L, -2, "emit");

    lua_newtable(L);
    const struct {
        const char* name;
        CtxOp op;
    } ctx_functions[] = {{"acquire", CtxOp::Acquire},
                         {"release", CtxOp::Release},
                         {"pin", CtxOp::Pin},
                         {"drop", CtxOp::Drop},
                         {"info", CtxOp::Info},
                         {"call", CtxOp::Call}};
    for (const auto& entry : ctx_functions) {
        lua_pushinteger(L, static_cast<lua_Integer>(entry.op));
        lua_pushcclosure(L, l_ctx, 1);
        lua_setfield(L, -2, entry.name);
    }
    lua_setfield(L, -2, "ctx");

    lua_newtable(L);
    lua_pushcfunction(L, l_channel_create);
    lua_setfield(L, -2, "create");
    const struct {
        const char* name;
        ChannelOp op;
    } channel_functions[] = {{"send", ChannelOp::Send},
                             {"recv", ChannelOp::Recv},
                             {"close", ChannelOp::Close}};
    for (const auto& entry : channel_functions) {
        lua_pushinteger(L, static_cast<lua_Integer>(entry.op));
        lua_pushcclosure(L, l_channel_call, 1);
        lua_setfield(L, -2, entry.name);
    }
    lua_setfield(L, -2, "channel");

    lua_newtable(L);
    lua_pushcfunction(L, l_sync_mutex);
    lua_setfield(L, -2, "mutex");
    lua_pushcfunction(L, l_sync_condvar);
    lua_setfield(L, -2, "condvar");
    lua_setfield(L, -2, "sync");

    lua_newtable(L);
    lua_pushcfunction(L, l_shm_create);
    lua_setfield(L, -2, "create");
    lua_setfield(L, -2, "shm");

    lua_setglobal(L, "pime");
}

pime_status create_lua_instance(const codec::Manifest& manifest,
                                const std::string& package_dir,
                                const cap::PluginCapContext* caps,
                                HostBridge* bridge, const std::string& alias,
                                uint64_t generation,
                                std::unique_ptr<PluginInstance>* out) {
    if (!out || !caps || !bridge) return PIME_INVALID;
    *out = std::make_unique<LuaInstance>(
        package_dir, caps, bridge, alias, generation,
        manifest.limits.memory_mb, manifest.limits.instructions);
    return PIME_OK;
}

}  // namespace pime::host
