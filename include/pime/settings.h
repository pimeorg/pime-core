/*
 * Public settings model.
 *
 * One descriptor + typed-value shape describes every setting, whether it is
 * declared by a plugin manifest, built into core (host/appearance settings), or
 * scoped to a single session. Hosts render the same structures everywhere and
 * never re-parse a manifest into their own schema.
 *
 * Ownership:
 *   - plugin setting     owner = the chain alias (manifest id when read bare)
 *   - core built-in      owner = PIME_SETTING_OWNER_CORE ("$core")
 *   - session setting    owner = PIME_SETTING_OWNER_CORE, apply = SESSION
 *
 * "$core" is safe as a reserved owner because plugin aliases only allow
 * [A-Za-z0-9_.-] (see core's valid_alias), so a plugin can never claim it.
 */
#ifndef PIME_SETTINGS_H
#define PIME_SETTINGS_H

#include "abi.h"
#include "hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pime_core pime_core;
typedef struct pime_session pime_session;

/* Reserved owner for settings that core itself owns (host/appearance/session). */
#define PIME_SETTING_OWNER_CORE "$core"

typedef enum pime_setting_type {
    PIME_SETTING_BOOL = 0,
    PIME_SETTING_INT = 1,
    PIME_SETTING_ENUM = 2,
    PIME_SETTING_STRING = 3,
    PIME_SETTING_SECRET = 4
} pime_setting_type;

typedef enum pime_setting_scope {
    PIME_SETTING_SCOPE_ADVANCED = 0, /* default, matches manifest default */
    PIME_SETTING_SCOPE_GENERAL = 1   /* product's main settings page */
} pime_setting_scope;

/* How a change takes effect. Lets one model describe both frozen plugin config
 * and immediately-applied host config without pretending they are the same. */
typedef enum pime_setting_apply {
    PIME_SETTING_APPLY_GENERATION = 0, /* plugin-declared: new value = rebuild */
    PIME_SETTING_APPLY_IMMEDIATE = 1,  /* core built-in: applied at once */
    PIME_SETTING_APPLY_SESSION = 2     /* per-session runtime knob */
} pime_setting_apply;

/* One typed setting value. `text` is UTF-8 and is used for ENUM/STRING/SECRET;
 * its pointer is owned by core and valid only as documented per call. */
typedef struct pime_setting_value {
    uint32_t size, version;
    uint32_t type;      /* pime_setting_type */
    int32_t boolean;    /* BOOL: 0 / 1 */
    int64_t integer;    /* INT */
    const char* text;   /* ENUM / STRING / SECRET */
    uint32_t text_len;
    uint32_t reserved;
} pime_setting_value;

/* A setting's schema plus presentation metadata. All pointers reference
 * core-owned storage; the lifetime is documented per API call. Append-only. */
typedef struct pime_setting_desc {
    uint32_t size, version;
    const char* owner;   /* plugin alias, or PIME_SETTING_OWNER_CORE */
    uint32_t owner_len;
    const char* key;
    uint32_t key_len;
    uint32_t type;       /* pime_setting_type */
    uint32_t scope;      /* pime_setting_scope */
    uint32_t apply;      /* pime_setting_apply */
    uint32_t reserved;
    int64_t order;       /* UI ordering, small first */
    pime_setting_value default_value;
    int32_t has_default;
    int32_t has_min;
    int64_t min_value;
    int32_t has_max;
    int32_t reserved2;
    int64_t max_value;
    const pime_text* values;        /* enum choices */
    uint32_t value_count;
    const pime_text* value_labels;  /* display labels, parallel to values */
    uint32_t value_label_count;
    const char* label;              /* control title */
    uint32_t label_len;
    const char* description;        /* help text */
    uint32_t description_len;
} pime_setting_desc;

typedef void (*pime_setting_desc_fn)(void* ud, const pime_setting_desc* desc);

/* Enumerate every setting visible for the active generation: "$core" built-ins
 * first, then each plugin alias's settings in chain order. The pointers in
 * `desc` are valid only for the duration of the call. Works with no active
 * generation (returns the built-ins alone). */
PIME_API pime_status pime_core_setting_catalog(pime_core* core,
                                               pime_setting_desc_fn fn, void* ud);

/* Fetch one descriptor for (owner, key). Caller sets out->size/out->version;
 * core fills the rest. String/array pointers reference core-owned storage valid
 * until the next generation change. */
PIME_API pime_status pime_core_setting_desc(pime_core* core, const char* owner,
                                            uint32_t owner_len, const char* key,
                                            uint32_t key_len,
                                            pime_setting_desc* out);

/* Effective value for (owner, key). Plugin owner => active-generation snapshot;
 * "$core" built-in => current in-memory host value. found=0 when unknown. The
 * text pointer is valid until the generation changes or the value is re-set. */
PIME_API pime_status pime_core_setting_value_get(pime_core* core,
                                                 const char* owner,
                                                 uint32_t owner_len,
                                                 const char* key,
                                                 uint32_t key_len,
                                                 pime_setting_value* out,
                                                 int* found);

/* Set one value. "$core" immediate built-ins apply now. Plugin settings return
 * PIME_UNSUPPORTED: they are frozen into the active generation, so the host
 * rewrites the chain file and reloads instead. */
PIME_API pime_status pime_core_setting_value_set(pime_core* core,
                                                 const char* owner,
                                                 uint32_t owner_len,
                                                 const char* key,
                                                 uint32_t key_len,
                                                 const pime_setting_value* value);

/* Live per-session value of a SESSION-scoped setting ($core/page_size and
 * $core/candidate_budget). Other settings are not session-scoped; use
 * pime_core_setting_value_get for those. */
PIME_API pime_status pime_session_setting_value_get(pime_session* session,
                                                    const char* owner,
                                                    uint32_t owner_len,
                                                    const char* key,
                                                    uint32_t key_len,
                                                    pime_setting_value* out,
                                                    int* found);

/* Parse one manifest.yaml and hand its settings back as descriptors without a
 * core instance (owner = manifest id, apply = GENERATION). Callback pointers are
 * valid only during the call; the host copies them. This is what lets a host
 * scan plugin packages without decoding CBOR itself. */
PIME_API pime_status pime_manifest_settings(const char* path, uint32_t path_len,
                                            pime_setting_desc_fn fn, void* ud);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PIME_SETTINGS_H */
