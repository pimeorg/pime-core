#include "test_framework.hpp"

#include <pime/core.h>
#include <pime/plugin.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "codec/cbor.hpp"

using namespace pime;

namespace {

struct SinkState {
    int commits = 0;
    int compositions = 0;
    int hides = 0;
    int notifies = 0;
    std::string last_commit;
    std::string last_composition;
};

pime_status sink_commit(void* ud, const pime_text* text) {
    auto* state = static_cast<SinkState*>(ud);
    if (!state || !text) return PIME_INVALID;
    state->commits++;
    state->last_commit.assign(text->text ? text->text : "", text->text_len);
    return PIME_OK;
}

pime_status sink_composition(void* ud, const pime_composition* composition) {
    auto* state = static_cast<SinkState*>(ud);
    if (!state || !composition) return PIME_INVALID;
    state->compositions++;
    state->last_composition.assign(
        composition->text ? composition->text : "", composition->text_len);
    return PIME_OK;
}

pime_status sink_hide(void* ud) {
    if (!ud) return PIME_INVALID;
    static_cast<SinkState*>(ud)->hides++;
    return PIME_OK;
}

pime_status sink_notify(void* ud, pime_status) {
    if (!ud) return PIME_INVALID;
    static_cast<SinkState*>(ud)->notifies++;
    return PIME_OK;
}

pime_status sink_show(void* ud, const pime_candidate_list*) {
    (void)ud;
    return PIME_OK;
}

std::filesystem::path make_temp_dir() {
    std::random_device device;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("pime-core-test-" + std::to_string(stamp) + "-" +
         std::to_string(device()));
    std::filesystem::create_directories(dir);
    return dir;
}

#if defined(_WIN32)
constexpr const char* kPluginName = "plugin.dll";
#elif defined(__APPLE__)
constexpr const char* kPluginName = "plugin.dylib";
#else
constexpr const char* kPluginName = "plugin.so";
#endif

std::string manifest_text() {
    return
        "id: test.ime\n"
        "version: 1.0.0\n"
        "abi: { major: 1, minor: 0 }\n"
        "min_core: \"1.0.0\"\n"
        "state_schema: 1\n"
        "store_schema: 0\n"
        "runtime: native\n"
        "trusted: true\n"
        "role: parse\n"
        "platforms: [windows-x64, linux-x64, macos-arm64, macos-x64]\n"
        "entry: pime_process\n"
        "capabilities: [input.read, output.emit, log]\n"
        "requires: []\n"
        "limits:\n"
        "  state_kb: 64\n"
        "  workspace_kb: 256\n"
        "  max_frame_bytes: 65536\n"
        "settings:\n"
        "  - { key: flag_on, type: bool, default: true, label: 开关, scope: general, order: 10 }\n"
        "  - { key: page_size, type: int, default: 5, min: 1, max: 9, label: 每页候选, scope: general, order: 20 }\n"
        "  - { key: mode, type: enum, values: [a, b], default: a, label: 模式, scope: advanced, order: 30, value_labels: [甲, 乙] }\n";
}

std::vector<uint8_t> generation_config() {
    codec::Value plugin = codec::Value::map_v();
    plugin.set("id", codec::Value::text_v("test.ime"));
    plugin.set("role", codec::Value::text_v("parse"));
    plugin.set("settings", codec::Value::map_v());
    codec::Value list = codec::Value::array_v();
    list.push(std::move(plugin));
    codec::Value root = codec::Value::map_v();
    root.set("plugins", std::move(list));
    std::vector<uint8_t> encoded;
    codec::encode(root, &encoded);
    return encoded;
}

pime_text text_of(std::string& storage) {
    pime_text text{};
    text.size = sizeof(text);
    text.version = PIME_ABI_MAJOR;
    text.text = storage.data();
    text.text_len = static_cast<uint32_t>(storage.size());
    return text;
}

pime_key_event key_of(std::string& storage, uint32_t keycode) {
    pime_key_event key{};
    key.size = sizeof(key);
    key.version = PIME_ABI_MAJOR;
    key.keycode = keycode;
    key.action = PIME_KEY_DOWN;
    key.text = storage.data();
    key.text_len = static_cast<uint32_t>(storage.size());
    key.time_ms = 1;
    return key;
}

struct Fixture {
    std::filesystem::path base;
    std::filesystem::path package;
    std::filesystem::path plugins;
    std::filesystem::path data;
    SinkState sink;
    pime_core* core = nullptr;
    pime_session* session = nullptr;
    uint64_t generation = 0;

    bool setup() {
        base = make_temp_dir();
        package = base / "package";
        plugins = base / "plugins";
        data = base / "data";
        std::filesystem::create_directories(package);
        std::filesystem::copy_file(TEST_PLUGIN_PATH, package / kPluginName);
        {
            std::ofstream manifest(package / "manifest.yaml", std::ios::binary);
            manifest << manifest_text();
        }

        pime_core_config config{};
        config.size = sizeof(config);
        config.version = PIME_ABI_MAJOR;
        const std::string plugin_dir = plugins.string();
        const std::string data_dir = data.string();
        config.plugin_dir = plugin_dir.c_str();
        config.plugin_dir_len = static_cast<uint32_t>(plugin_dir.size());
        config.data_dir = data_dir.c_str();
        config.data_dir_len = static_cast<uint32_t>(data_dir.size());
        config.flags = PIME_FLAG_ALLOW_INSECURE;
        config.log_level = PIME_LOG_ERROR;
        config.memory_budget_mb = 64;

        pime_host_sink host_sink{};
        host_sink.size = sizeof(host_sink);
        host_sink.version = PIME_ABI_MAJOR;
        host_sink.set_composition = &sink_composition;
        host_sink.commit = &sink_commit;
        host_sink.show_candidates = &sink_show;
        host_sink.hide_candidates = &sink_hide;
        host_sink.notify = &sink_notify;

        core = pime_core_create(&config, &host_sink, &sink);
        if (!core) return false;
        const std::string package_dir = package.string();
        if (pime_plugin_load(core, package_dir.c_str(),
                             static_cast<uint32_t>(package_dir.size())) !=
            PIME_OK)
            return false;
        const std::vector<uint8_t> chain = generation_config();
        if (pime_generation_build(core, chain.data(),
                                  static_cast<uint32_t>(chain.size()),
                                  &generation) != PIME_OK)
            return false;
        if (pime_generation_activate(core, generation) != PIME_OK) return false;
        session = pime_session_create(core, nullptr);
        return session != nullptr;
    }

    ~Fixture() {
        if (session) pime_session_destroy(session);
        if (core) pime_core_destroy(core);
        std::error_code error;
        std::filesystem::remove_all(base, error);
    }
};

}  // namespace

TEST(core_native_plugin_end_to_end) {
    Fixture fixture;
    CHECK(fixture.setup());
    if (!fixture.session) return;

    pime_context context{};
    context.size = sizeof(context);
    context.version = PIME_ABI_MAJOR;
    context.field_type = PIME_FIELD_TEXT;
    context.input_type = PIME_INPUT_KEYBOARD;
    context.page_size = 5;
    context.host_caps = PIME_HOST_SURROUNDING | PIME_HOST_SECURE |
                        PIME_HOST_CANDIDATES;
    std::string locale = "zh-CN";
    context.locale = locale.data();
    context.locale_len = static_cast<uint32_t>(locale.size());
    CHECK(pime_core_context(fixture.session, &context) == PIME_OK);

    std::string a = "a";
    pime_key_event key = key_of(a, 'a');
    int handled = 0;
    CHECK(pime_core_key(fixture.session, &key, &handled) == PIME_OK);
    CHECK(handled == 1);
    CHECK_EQ(fixture.sink.commits, 1);
    CHECK_EQ(fixture.sink.last_commit, std::string("A"));
    CHECK_EQ(fixture.sink.compositions, 1);
    CHECK_EQ(fixture.sink.last_composition, std::string("A"));

    std::string b = "b";
    key = key_of(b, 'b');
    CHECK(pime_core_key(fixture.session, &key, &handled) == PIME_OK);
    CHECK(handled == 1);
    CHECK_EQ(fixture.sink.commits, 2);
    CHECK_EQ(fixture.sink.last_commit, std::string("B"));

    std::string hi = "hi";
    pime_text text = text_of(hi);
    CHECK(pime_core_text(fixture.session, &text) == PIME_OK);
    CHECK_EQ(fixture.sink.commits, 3);
    CHECK_EQ(fixture.sink.last_commit, std::string("HI"));

    CHECK(pime_core_secure(fixture.session, 1) == PIME_OK);
    std::string x = "x";
    key = key_of(x, 'x');
    handled = 1;
    CHECK(pime_core_key(fixture.session, &key, &handled) == PIME_OK);
    CHECK(handled == 0);
    CHECK_EQ(fixture.sink.commits, 3);

    CHECK(pime_core_secure(fixture.session, 0) == PIME_OK);
    CHECK(pime_core_reset(fixture.session) == PIME_OK);
    CHECK_EQ(fixture.sink.hides, 1);

    CHECK(pime_core_network_changed(fixture.core, PIME_NET_ONLINE) == PIME_OK);
    pime_core_pump(fixture.core);
    CHECK(pime_core_audio_focus(fixture.core, PIME_FOCUS_GAINED) == PIME_OK);
    CHECK(pime_core_memory_warning(fixture.core, PIME_MEMORY_WARNING) == PIME_OK);
    CHECK(pime_core_pause(fixture.core) == PIME_OK);
    CHECK(pime_core_resume(fixture.core) == PIME_OK);

    uint32_t required = 0;
    CHECK(pime_plugin_list(fixture.core, nullptr, 0, &required) ==
          PIME_BUFFER_TOO_SMALL);
    std::vector<uint8_t> list(required);
    CHECK(pime_plugin_list(fixture.core, list.data(), required, &required) ==
          PIME_OK);
    codec::Value decoded;
    CHECK(codec::decode(list.data(), list.size(), &decoded) == PIME_OK);
    CHECK(decoded.is_array());
    CHECK(decoded.array.size() == 1);
}

TEST(core_generation_swap) {
    Fixture fixture;
    CHECK(fixture.setup());
    if (!fixture.core) return;

    const std::vector<uint8_t> chain = generation_config();
    uint64_t second = 0;
    CHECK(pime_generation_build(fixture.core, chain.data(),
                                static_cast<uint32_t>(chain.size()),
                                &second) == PIME_OK);
    CHECK(second != fixture.generation);
    CHECK(pime_generation_activate(fixture.core, second) == PIME_OK);

    if (fixture.session) {
        std::string c = "c";
        pime_key_event key = key_of(c, 'c');
        int handled = 0;
        CHECK(pime_core_key(fixture.session, &key, &handled) == PIME_OK);
        CHECK(handled == 1);
        CHECK_EQ(fixture.sink.last_commit, std::string("C"));
    }

    CHECK(pime_generation_retire(fixture.core, fixture.generation) == PIME_OK);
    CHECK(pime_generation_retire(fixture.core, second) == PIME_BUSY);
    CHECK(pime_generation_activate(fixture.core, second) == PIME_OK);
}

TEST(core_plugin_unload_busy) {
    Fixture fixture;
    CHECK(fixture.setup());
    if (!fixture.core) return;
    pime_plugin_ref ref{};
    ref.size = sizeof(ref);
    ref.version = PIME_ABI_MAJOR;
    const std::string id = "test.ime";
    ref.id = id.data();
    ref.id_len = static_cast<uint32_t>(id.size());
    CHECK(pime_plugin_unload(fixture.core, &ref) == PIME_BUSY);
    CHECK(pime_plugin_enable(fixture.core, &ref, 0) == PIME_OK);
    CHECK(pime_plugin_enable(fixture.core, &ref, 1) == PIME_OK);
}

namespace {

struct CapturedSetting {
    std::string owner;
    std::string key;
    std::string label;
    uint32_t type = 0;
    uint32_t scope = 0;
    uint32_t apply = 0;
    int64_t order = 0;
    int64_t min_value = 0;
    int64_t max_value = 0;
    std::string default_text;
    std::vector<std::string> values;
    std::vector<std::string> value_labels;
};

void capture_desc(void* ud, const pime_setting_desc* desc) {
    auto* out = static_cast<std::vector<CapturedSetting>*>(ud);
    CapturedSetting item;
    item.owner.assign(desc->owner ? desc->owner : "", desc->owner_len);
    item.key.assign(desc->key ? desc->key : "", desc->key_len);
    item.label.assign(desc->label ? desc->label : "", desc->label_len);
    item.type = desc->type;
    item.scope = desc->scope;
    item.apply = desc->apply;
    item.order = desc->order;
    item.min_value = desc->min_value;
    item.max_value = desc->max_value;
    if (desc->default_value.text)
        item.default_text.assign(desc->default_value.text,
                                 desc->default_value.text_len);
    for (uint32_t i = 0; i < desc->value_count; ++i)
        item.values.emplace_back(desc->values[i].text ? desc->values[i].text : "",
                                 desc->values[i].text_len);
    for (uint32_t i = 0; i < desc->value_label_count; ++i)
        item.value_labels.emplace_back(
            desc->value_labels[i].text ? desc->value_labels[i].text : "",
            desc->value_labels[i].text_len);
    out->push_back(std::move(item));
}

const CapturedSetting* find_setting(const std::vector<CapturedSetting>& all,
                                    const std::string& owner,
                                    const std::string& key) {
    for (const auto& item : all)
        if (item.owner == owner && item.key == key) return &item;
    return nullptr;
}

pime_setting_value make_value() {
    pime_setting_value value{};
    value.size = sizeof(value);
    value.version = PIME_ABI_MAJOR;
    return value;
}

}  // namespace

TEST(core_settings_catalog_and_values) {
    Fixture fixture;
    CHECK(fixture.setup());
    if (!fixture.core) return;

    std::vector<CapturedSetting> catalog;
    CHECK(pime_core_setting_catalog(fixture.core, &capture_desc, &catalog) ==
          PIME_OK);

    /* Core built-in: enum theme, general scope, immediate apply, default
     * "system" with three choices. */
    const CapturedSetting* theme =
        find_setting(catalog, PIME_SETTING_OWNER_CORE, "theme");
    CHECK(theme != nullptr);
    if (theme) {
        CHECK_EQ(theme->type, static_cast<uint32_t>(PIME_SETTING_ENUM));
        CHECK_EQ(theme->scope, static_cast<uint32_t>(PIME_SETTING_SCOPE_GENERAL));
        CHECK_EQ(theme->apply, static_cast<uint32_t>(PIME_SETTING_APPLY_IMMEDIATE));
        CHECK_EQ(theme->default_text, std::string("system"));
        CHECK(theme->values.size() == 3u);
    }

    /* Plugin-declared enum, advanced, ordered after the general rows, with
     * manifest-supplied value labels (no host hard-coding). */
    const CapturedSetting* mode = find_setting(catalog, "test.ime", "mode");
    CHECK(mode != nullptr);
    if (mode) {
        CHECK_EQ(mode->type, static_cast<uint32_t>(PIME_SETTING_ENUM));
        CHECK_EQ(mode->scope, static_cast<uint32_t>(PIME_SETTING_SCOPE_ADVANCED));
        CHECK_EQ(mode->apply, static_cast<uint32_t>(PIME_SETTING_APPLY_GENERATION));
        CHECK_EQ(mode->order, static_cast<int64_t>(30));
        CHECK(mode->values.size() == 2u);
        CHECK(mode->value_labels.size() == 2u);
        if (mode->value_labels.size() == 2u)
            CHECK_EQ(mode->value_labels[1], std::string("乙"));
    }

    /* The core page_size built-in is session-scoped. */
    const CapturedSetting* session_page =
        find_setting(catalog, PIME_SETTING_OWNER_CORE, "page_size");
    CHECK(session_page != nullptr);
    if (session_page)
        CHECK_EQ(session_page->apply,
                 static_cast<uint32_t>(PIME_SETTING_APPLY_SESSION));

    /* Effective plugin value comes from the generation snapshot. */
    pime_setting_value value = make_value();
    int found = -1;
    CHECK(pime_core_setting_value_get(fixture.core, "test.ime", 8, "page_size",
                                      9, &value, &found) == PIME_OK);
    CHECK_EQ(found, 1);
    CHECK_EQ(value.type, static_cast<uint32_t>(PIME_SETTING_INT));
    CHECK_EQ(value.integer, static_cast<int64_t>(5));

    /* Effective built-in value comes from the immediate host store, and a set
     * round-trips. */
    pime_setting_value builtin = make_value();
    found = -1;
    CHECK(pime_core_setting_value_get(fixture.core, PIME_SETTING_OWNER_CORE, 5,
                                      "theme", 5, &builtin, &found) == PIME_OK);
    CHECK_EQ(found, 1);
    CHECK(std::string(builtin.text, builtin.text_len) == "system");

    std::string dark = "dark";
    pime_setting_value set = make_value();
    set.type = PIME_SETTING_ENUM;
    set.text = dark.data();
    set.text_len = static_cast<uint32_t>(dark.size());
    CHECK(pime_core_setting_value_set(fixture.core, PIME_SETTING_OWNER_CORE, 5,
                                      "theme", 5, &set) == PIME_OK);
    found = -1;
    CHECK(pime_core_setting_value_get(fixture.core, PIME_SETTING_OWNER_CORE, 5,
                                      "theme", 5, &builtin, &found) == PIME_OK);
    CHECK_EQ(found, 1);
    CHECK(std::string(builtin.text, builtin.text_len) == "dark");

    /* Plugin settings are frozen: setting one directly is unsupported. */
    pime_setting_value plugin_set = make_value();
    plugin_set.type = PIME_SETTING_BOOL;
    plugin_set.boolean = 0;
    CHECK(pime_core_setting_value_set(fixture.core, "test.ime", 8, "flag_on", 7,
                                      &plugin_set) == PIME_UNSUPPORTED);

    /* Descriptor lookup by (owner, key) carries the int range. */
    pime_setting_desc desc{};
    desc.size = sizeof(desc);
    desc.version = PIME_ABI_MAJOR;
    CHECK(pime_core_setting_desc(fixture.core, PIME_SETTING_OWNER_CORE, 5,
                                 "candidate_font", 14, &desc) == PIME_OK);
    CHECK_EQ(desc.type, static_cast<uint32_t>(PIME_SETTING_INT));
    CHECK_EQ(desc.min_value, static_cast<int64_t>(12));

    /* Session accessor reads the live per-session page size. */
    pime_setting_value live = make_value();
    found = -1;
    CHECK(pime_session_setting_value_get(fixture.session, PIME_SETTING_OWNER_CORE,
                                         5, "page_size", 9, &live, &found) ==
          PIME_OK);
    CHECK_EQ(found, 1);
    CHECK_EQ(live.type, static_cast<uint32_t>(PIME_SETTING_INT));

    /* A bare manifest describe needs no core instance. */
    std::vector<CapturedSetting> manifest_settings;
    const std::filesystem::path manifest_path = fixture.package / "manifest.yaml";
    const std::string manifest_str = manifest_path.string();
    CHECK(pime_manifest_settings(manifest_str.c_str(),
                                 static_cast<uint32_t>(manifest_str.size()),
                                 &capture_desc, &manifest_settings) == PIME_OK);
    const CapturedSetting* bare_mode =
        find_setting(manifest_settings, "test.ime", "mode");
    CHECK(bare_mode != nullptr);
    if (bare_mode) CHECK(bare_mode->values.size() == 2u);
}

TEST(core_permission_and_validation) {
    Fixture fixture;
    CHECK(fixture.setup());
    if (!fixture.core) return;
    CHECK(pime_core_permission(fixture.core, "log", 3, 1) == PIME_OK);
    CHECK(pime_core_permission(fixture.core, "unknown.cap", 11, 1) ==
          PIME_INVALID);
    CHECK(pime_core_network_changed(fixture.core, 99) == PIME_INVALID);
    CHECK(pime_generation_activate(fixture.core, 12345) == PIME_NOT_FOUND);
    CHECK(pime_generation_retire(fixture.core, 12345) == PIME_NOT_FOUND);
}
