#ifndef PIME_CORE_SETTINGS_CATALOG_HPP
#define PIME_CORE_SETTINGS_CATALOG_HPP

#include <pime/settings.h>

#include <cstdint>
#include <string>
#include <vector>

#include "codec/cbor.hpp"
#include "codec/manifest.hpp"

namespace pime::core {

/* Reserved owner for core-owned (built-in / session) settings. Mirrors
 * PIME_SETTING_OWNER_CORE; "$" is not a legal plugin alias char. */
inline constexpr const char* kSettingOwnerCore = PIME_SETTING_OWNER_CORE;

/* One immutable catalog entry. Owns every UTF-8 string so the pime_setting_desc
 * pointers stay valid for as long as the catalog lives (the generation, or the
 * process for built-ins). */
struct SettingCatalogEntry {
    std::string owner;
    std::string key;
    uint32_t type = PIME_SETTING_BOOL;
    uint32_t scope = PIME_SETTING_SCOPE_ADVANCED;
    uint32_t apply = PIME_SETTING_APPLY_GENERATION;
    int64_t order = 1000;
    bool has_default = false;
    codec::Value default_value;
    bool has_min = false;
    int64_t min_value = 0;
    bool has_max = false;
    int64_t max_value = 0;
    std::vector<std::string> values;
    std::vector<std::string> value_labels;
    std::string label;
    std::string description;

    /* Pointer views filled once by materialize(); the backing strings above do
     * not move after the catalog is built, so these pointers stay stable. */
    mutable std::vector<pime_text> values_view;
    mutable std::vector<pime_text> value_labels_view;

    /* Fill `out` (an empty pime_setting_desc) with pointers into this entry. */
    void materialize(pime_setting_desc* out) const;
};

/* String forms (manifest uses strings) -> ABI enum codes. */
uint32_t setting_type_code(const std::string& type);
uint32_t setting_scope_code(const std::string& scope);

class SettingCatalog {
public:
    /* Append one plugin setting from a parsed manifest spec. */
    void add_spec(const std::string& owner, uint32_t apply,
                  const codec::SettingSpec& spec);

    const SettingCatalogEntry* find(const std::string& owner,
                                    const std::string& key) const;
    const std::vector<SettingCatalogEntry>& entries() const { return entries_; }

private:
    std::vector<SettingCatalogEntry> entries_;
};

}  // namespace pime::core

#endif
