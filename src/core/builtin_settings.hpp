#ifndef PIME_CORE_BUILTIN_SETTINGS_HPP
#define PIME_CORE_BUILTIN_SETTINGS_HPP

#include "settings_catalog.hpp"

namespace pime::core {

/* Core-owned settings (host/appearance/engine) declared once, process-wide.
 * They are not tied to a generation: their values live in Core::host_settings_
 * and changes apply immediately. Built lazily and immutable afterwards, so the
 * materialized pointers stay stable for the process lifetime. */
const SettingCatalog& builtin_settings();

}  // namespace pime::core

#endif
