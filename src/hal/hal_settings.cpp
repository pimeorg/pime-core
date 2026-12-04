#include "hal_internal.hpp"

#include <pime/settings.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codec/cbor.hpp"
#include "codec/manifest.hpp"
#include "core/builtin_settings.hpp"
#include "core/settings_catalog.hpp"
#include "platform/platform.hpp"

using namespace pime;

namespace {

/* codec::Value -> public tagged value, shaped by the descriptor type. */
void value_to_public(uint32_t type, const codec::Value& value,
                     pime_setting_value* out) {
    out->size = sizeof(pime_setting_value);
    out->version = PIME_ABI_MAJOR;
    out->type = type;
    out->boolean = 0;
    out->integer = 0;
    out->text = nullptr;
    out->text_len = 0;
    out->reserved = 0;
    if (type == PIME_SETTING_BOOL) {
        out->boolean = value.as_bool() ? 1 : 0;
    } else if (type == PIME_SETTING_INT) {
        out->integer = value.as_int();
    } else {
        /* `value` is a temporary owned by the call site; a pointer into it
         * would dangle as soon as pime_core_setting_value_get returns. Keep
         * the text until the next lookup on this thread. */
        static thread_local std::string scratch;
        const std::string_view text = value.as_text();
        scratch.assign(text.data(), text.size());
        out->text = scratch.data();
        out->text_len = static_cast<uint32_t>(scratch.size());
    }
}

/* public tagged value -> codec::Value, validating against the descriptor type. */
bool public_to_value(uint32_t type, const pime_setting_value& in,
                     codec::Value* out) {
    if (type == PIME_SETTING_BOOL) {
        if (in.boolean != 0 && in.boolean != 1) return false;
        *out = codec::Value::boolean_v(in.boolean != 0);
        return true;
    }
    if (type == PIME_SETTING_INT) {
        *out = codec::Value::int_v(in.integer);
        return true;
    }
    if (in.text_len && !in.text) return false;
    *out = codec::Value::text_v(
        std::string_view(in.text ? in.text : "", in.text_len));
    return true;
}

}  // namespace

extern "C" {

pime_status pime_core_setting_catalog(pime_core* core, pime_setting_desc_fn fn,
                                      void* ud) {
    if (!core || !core->impl || !fn) return PIME_INVALID;
    for (const auto& entry : core::builtin_settings().entries()) {
        pime_setting_desc desc{};
        entry.materialize(&desc);
        fn(ud, &desc);
    }
    const core::SettingCatalog* catalog = core->impl->plugin_settings();
    if (catalog) {
        for (const auto& entry : catalog->entries()) {
            pime_setting_desc desc{};
            entry.materialize(&desc);
            fn(ud, &desc);
        }
    }
    return PIME_OK;
}

pime_status pime_core_setting_desc(pime_core* core, const char* owner,
                                   uint32_t owner_len, const char* key,
                                   uint32_t key_len, pime_setting_desc* out) {
    if (!core || !core->impl || !out) return PIME_INVALID;
    if (!hal::struct_ok(out->size, out->version, sizeof(pime_setting_desc)))
        return PIME_INVALID;
    std::string owner_text;
    std::string key_text;
    pime_status status = hal::copy_text(owner, owner_len, &owner_text);
    if (status != PIME_OK) return status;
    status = hal::copy_text(key, key_len, &key_text);
    if (status != PIME_OK) return status;
    if (owner_text.empty() || key_text.empty()) return PIME_INVALID;
    const core::SettingCatalogEntry* entry =
        core->impl->find_setting(owner_text, key_text);
    if (!entry) return PIME_NOT_FOUND;
    entry->materialize(out);
    return PIME_OK;
}

pime_status pime_core_setting_value_get(pime_core* core, const char* owner,
                                        uint32_t owner_len, const char* key,
                                        uint32_t key_len, pime_setting_value* out,
                                        int* found) {
    if (!core || !core->impl || !out || !found) return PIME_INVALID;
    if (!hal::struct_ok(out->size, out->version, sizeof(pime_setting_value)))
        return PIME_INVALID;
    std::string owner_text;
    std::string key_text;
    pime_status status = hal::copy_text(owner, owner_len, &owner_text);
    if (status != PIME_OK) return status;
    status = hal::copy_text(key, key_len, &key_text);
    if (status != PIME_OK) return status;
    if (owner_text.empty() || key_text.empty()) return PIME_INVALID;

    codec::Value value;
    status = core->impl->setting_value(owner_text, key_text, &value);
    if (status == PIME_NOT_FOUND) {
        *found = 0;
        return PIME_OK;
    }
    if (status != PIME_OK) return status;
    const core::SettingCatalogEntry* entry =
        core->impl->find_setting(owner_text, key_text);
    if (!entry || entry->apply == PIME_SETTING_APPLY_SESSION) {
        /* Session values are read per session; not this accessor. */
        *found = 0;
        return PIME_OK;
    }
    value_to_public(entry->type, value, out);
    *found = 1;
    return PIME_OK;
}

pime_status pime_core_setting_value_set(pime_core* core, const char* owner,
                                        uint32_t owner_len, const char* key,
                                        uint32_t key_len,
                                        const pime_setting_value* value) {
    if (!core || !core->impl || !value) return PIME_INVALID;
    if (!hal::struct_ok(value->size, value->version, sizeof(pime_setting_value)))
        return PIME_INVALID;
    std::string owner_text;
    std::string key_text;
    pime_status status = hal::copy_text(owner, owner_len, &owner_text);
    if (status != PIME_OK) return status;
    status = hal::copy_text(key, key_len, &key_text);
    if (status != PIME_OK) return status;
    if (owner_text.empty() || key_text.empty()) return PIME_INVALID;

    /* Plugin settings are frozen into the active generation: the host must
     * rewrite the chain and reload rather than mutate them here. */
    if (owner_text != core::kSettingOwnerCore) return PIME_UNSUPPORTED;
    const core::SettingCatalogEntry* entry =
        core->impl->find_setting(owner_text, key_text);
    if (!entry) return PIME_NOT_FOUND;
    if (entry->apply == PIME_SETTING_APPLY_SESSION) return PIME_UNSUPPORTED;

    codec::Value converted;
    if (!public_to_value(entry->type, *value, &converted)) return PIME_INVALID;
    return core->impl->host_setting_set(key_text, std::move(converted));
}

pime_status pime_session_setting_value_get(pime_session* session,
                                           const char* owner, uint32_t owner_len,
                                           const char* key, uint32_t key_len,
                                           pime_setting_value* out, int* found) {
    if (!session || !session->impl || !out || !found) return PIME_INVALID;
    if (!hal::struct_ok(out->size, out->version, sizeof(pime_setting_value)))
        return PIME_INVALID;
    std::string owner_text;
    std::string key_text;
    pime_status status = hal::copy_text(owner, owner_len, &owner_text);
    if (status != PIME_OK) return status;
    status = hal::copy_text(key, key_len, &key_text);
    if (status != PIME_OK) return status;
    if (owner_text.empty() || key_text.empty()) return PIME_INVALID;
    if (owner_text != core::kSettingOwnerCore) {
        *found = 0;
        return PIME_OK;
    }
    uint32_t live = 0;
    if (key_text == "page_size") {
        live = session->impl->page_size;
    } else if (key_text == "candidate_budget") {
        live = session->impl->candidate_budget;
    } else {
        *found = 0;
        return PIME_OK;
    }
    value_to_public(PIME_SETTING_INT, codec::Value::uint_v(live), out);
    *found = 1;
    return PIME_OK;
}

pime_status pime_manifest_settings(const char* path, uint32_t path_len,
                                   pime_setting_desc_fn fn, void* ud) {
    if (!fn) return PIME_INVALID;
    std::string file;
    pime_status status = hal::copy_text(path, path_len, &file);
    if (status != PIME_OK) return status;
    if (file.empty()) return PIME_INVALID;

    std::vector<uint8_t> bytes;
    status = platform::read_file(file, &bytes);
    if (status != PIME_OK) return status;

    const codec::Manifest manifest = codec::parse_manifest(
        std::string_view(reinterpret_cast<const char*>(bytes.data()),
                         bytes.size()));
    if (!manifest.valid) return PIME_INVALID;

    core::SettingCatalog catalog;
    for (const auto& spec : manifest.settings)
        catalog.add_spec(manifest.id, PIME_SETTING_APPLY_GENERATION, spec);
    for (const auto& entry : catalog.entries()) {
        pime_setting_desc desc{};
        entry.materialize(&desc);
        fn(ud, &desc);
    }
    return PIME_OK;
}

} /* extern "C" */
