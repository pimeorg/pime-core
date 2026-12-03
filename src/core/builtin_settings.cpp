#include "builtin_settings.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace pime::core {

namespace {

/* Concise builder: a built-in is always a fully-specified SettingSpec. */
void add(SettingCatalog& catalog, const char* key, const char* type,
         codec::Value def, std::vector<std::string> values,
         std::vector<std::string> value_labels, bool has_min, int64_t min_value,
         bool has_max, int64_t max_value, const char* label, const char* desc,
         const char* scope, int64_t order, uint32_t apply) {
    codec::SettingSpec spec;
    spec.key = key;
    spec.type = type;
    spec.default_value = std::move(def);
    spec.has_default = true;
    spec.values = std::move(values);
    spec.value_labels = std::move(value_labels);
    spec.has_min = has_min;
    spec.min_value = min_value;
    spec.has_max = has_max;
    spec.max_value = max_value;
    spec.label = label;
    spec.description = desc;
    spec.scope = scope;
    spec.order = order;
    catalog.add_spec(kSettingOwnerCore, apply, spec);
}

SettingCatalog make_builtins() {
    SettingCatalog catalog;

    /* ----- host / appearance / engine settings (apply immediately) ----- */
    add(catalog, "theme", "enum", codec::Value::text_v("system"),
        {"system", "light", "dark"}, {"跟随系统", "浅色", "深色"}, false, 0,
        false, 0, "主题", "候选窗口与气泡的深浅色", "general", 10,
        PIME_SETTING_APPLY_IMMEDIATE);
    add(catalog, "candidate_vertical", "bool", codec::Value::boolean_v(false),
        {}, {}, false, 0, false, 0, "竖排候选", "候选条纵向排列", "general", 20,
        PIME_SETTING_APPLY_IMMEDIATE);
    add(catalog, "candidate_font", "int", codec::Value::uint_v(15), {}, {}, true,
        12, true, 24, "候选字号", "候选文字大小（DIP）", "general", 30,
        PIME_SETTING_APPLY_IMMEDIATE);
    add(catalog, "chain", "string", codec::Value::text_v("pinyin.cbor"), {}, {},
        false, 0, false, 0, "当前方案", "活动方案包 id", "general", 5,
        PIME_SETTING_APPLY_IMMEDIATE);
    add(catalog, "prefetch_budget", "int", codec::Value::uint_v(64), {}, {}, true,
        0, true, 4096, "预取预算", "一次预取构建的候选上限", "advanced", 10,
        PIME_SETTING_APPLY_IMMEDIATE);
    add(catalog, "candidate_budget", "int", codec::Value::uint_v(4096), {}, {},
        true, 1, true, 65536, "候选上限", "单次请求的候选数量硬上限", "advanced",
        20, PIME_SETTING_APPLY_IMMEDIATE);

    /* ----- per-session runtime knob (apply per session) ----- */
    add(catalog, "page_size", "int", codec::Value::uint_v(5), {}, {}, true, 1,
        true, 20, "每页候选数", "当前会话的候选分页大小", "general", 40,
        PIME_SETTING_APPLY_SESSION);

    return catalog;
}

}  // namespace

const SettingCatalog& builtin_settings() {
    static const SettingCatalog catalog = make_builtins();
    return catalog;
}

}  // namespace pime::core
