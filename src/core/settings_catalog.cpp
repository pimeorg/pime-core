#include "settings_catalog.hpp"

#include <string_view>
#include <utility>

namespace pime::core {

namespace {

pime_text text_view(const std::string& value) {
    pime_text text{};
    text.size = sizeof(pime_text);
    text.version = PIME_ABI_MAJOR;
    text.text = value.data();
    text.text_len = static_cast<uint32_t>(value.size());
    return text;
}

}  // namespace

uint32_t setting_type_code(const std::string& type) {
    if (type == "int") return PIME_SETTING_INT;
    if (type == "enum") return PIME_SETTING_ENUM;
    if (type == "string") return PIME_SETTING_STRING;
    if (type == "secret") return PIME_SETTING_SECRET;
    return PIME_SETTING_BOOL;
}

uint32_t setting_scope_code(const std::string& scope) {
    return scope == "general" ? PIME_SETTING_SCOPE_GENERAL
                              : PIME_SETTING_SCOPE_ADVANCED;
}

void SettingCatalogEntry::materialize(pime_setting_desc* out) const {
    if (!out) return;
    out->size = sizeof(pime_setting_desc);
    out->version = PIME_ABI_MAJOR;
    out->owner = owner.data();
    out->owner_len = static_cast<uint32_t>(owner.size());
    out->key = key.data();
    out->key_len = static_cast<uint32_t>(key.size());
    out->type = type;
    out->scope = scope;
    out->apply = apply;
    out->reserved = 0;
    out->order = order;

    out->default_value.size = sizeof(pime_setting_value);
    out->default_value.version = PIME_ABI_MAJOR;
    out->default_value.type = type;
    out->default_value.boolean = 0;
    out->default_value.integer = 0;
    out->default_value.text = nullptr;
    out->default_value.text_len = 0;
    out->default_value.reserved = 0;
    if (has_default) {
        if (type == PIME_SETTING_BOOL) {
            out->default_value.boolean = default_value.as_bool() ? 1 : 0;
        } else if (type == PIME_SETTING_INT) {
            out->default_value.integer = default_value.as_int();
        } else {
            const std::string_view text = default_value.as_text();
            out->default_value.text = text.data();
            out->default_value.text_len = static_cast<uint32_t>(text.size());
        }
    }

    out->has_default = has_default ? 1 : 0;
    out->has_min = has_min ? 1 : 0;
    out->min_value = min_value;
    out->has_max = has_max ? 1 : 0;
    out->reserved2 = 0;
    out->max_value = max_value;

    if (values_view.size() != values.size()) {
        values_view.clear();
        values_view.reserve(values.size());
        for (const auto& value : values) values_view.push_back(text_view(value));
    }
    if (value_labels_view.size() != value_labels.size()) {
        value_labels_view.clear();
        value_labels_view.reserve(value_labels.size());
        for (const auto& value : value_labels)
            value_labels_view.push_back(text_view(value));
    }
    out->values = values_view.empty() ? nullptr : values_view.data();
    out->value_count = static_cast<uint32_t>(values_view.size());
    out->value_labels =
        value_labels_view.empty() ? nullptr : value_labels_view.data();
    out->value_label_count = static_cast<uint32_t>(value_labels_view.size());

    out->label = label.data();
    out->label_len = static_cast<uint32_t>(label.size());
    out->description = description.data();
    out->description_len = static_cast<uint32_t>(description.size());
}

void SettingCatalog::add_spec(const std::string& owner, uint32_t apply,
                              const codec::SettingSpec& spec) {
    SettingCatalogEntry entry;
    entry.owner = owner;
    entry.key = spec.key;
    entry.type = setting_type_code(spec.type);
    entry.scope = setting_scope_code(spec.scope);
    entry.apply = apply;
    entry.order = spec.order;
    entry.has_default = spec.has_default;
    entry.default_value = spec.default_value;
    entry.has_min = spec.has_min;
    entry.min_value = spec.min_value;
    entry.has_max = spec.has_max;
    entry.max_value = spec.max_value;
    entry.values = spec.values;
    entry.value_labels = spec.value_labels;
    entry.label = spec.label;
    entry.description = spec.description;
    entries_.push_back(std::move(entry));
}

const SettingCatalogEntry* SettingCatalog::find(const std::string& owner,
                                                const std::string& key) const {
    for (const auto& entry : entries_) {
        if (entry.owner == owner && entry.key == key) return &entry;
    }
    return nullptr;
}

}  // namespace pime::core
