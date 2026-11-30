#include "hal_internal.hpp"

#include <pime/manifest.h>

#include <cstring>
#include <string_view>

#include "codec/cbor.hpp"
#include "codec/manifest.hpp"
#include "platform/platform.hpp"

using namespace pime;

extern "C" {

pime_status pime_manifest_describe(const char* path, uint32_t path_len,
                                   uint8_t* out, uint32_t cap,
                                   uint32_t* out_len) {
    if (!out_len) return PIME_INVALID;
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

    codec::Value root = codec::Value::map_v();
    root.set("id", codec::Value::text_v(manifest.id));
    root.set("version", codec::Value::text_v(manifest.version));
    root.set("role", codec::Value::text_v(manifest.role));
    if (const codec::Value* v = manifest.raw.find("description"))
        root.set("description", *v);
    if (const codec::Value* v = manifest.raw.find("after"))
        root.set("after", *v);
    if (const codec::Value* v = manifest.raw.find("after_set"))
        root.set("after_set", *v);

    codec::Value settings = codec::Value::array_v();
    for (const auto& spec : manifest.settings) {
        codec::Value entry = codec::Value::map_v();
        entry.set("key", codec::Value::text_v(spec.key));
        entry.set("type", codec::Value::text_v(spec.type));
        if (spec.has_default) entry.set("default", spec.default_value);
        if (spec.has_min) entry.set("min", codec::Value::int_v(spec.min_value));
        if (spec.has_max) entry.set("max", codec::Value::int_v(spec.max_value));
        codec::Value values = codec::Value::array_v();
        for (const auto& value : spec.values)
            values.push(codec::Value::text_v(value));
        entry.set("values", std::move(values));
        if (!spec.label.empty())
            entry.set("label", codec::Value::text_v(spec.label));
        if (!spec.description.empty())
            entry.set("description", codec::Value::text_v(spec.description));
        entry.set("scope", codec::Value::text_v(spec.scope));
        entry.set("order", codec::Value::int_v(spec.order));
        if (!spec.value_labels.empty()) {
            codec::Value labels = codec::Value::array_v();
            for (const auto& label : spec.value_labels)
                labels.push(codec::Value::text_v(label));
            entry.set("value_labels", std::move(labels));
        }
        settings.push(std::move(entry));
    }
    root.set("settings", std::move(settings));

    std::vector<uint8_t> encoded;
    codec::encode(root, &encoded);
    *out_len = static_cast<uint32_t>(encoded.size());
    if (encoded.size() > cap) return PIME_BUFFER_TOO_SMALL;
    if (!encoded.empty()) {
        if (!out) return PIME_INVALID;
        std::memcpy(out, encoded.data(), encoded.size());
    }
    return PIME_OK;
}

} /* extern "C" */
