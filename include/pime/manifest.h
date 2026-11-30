/*
 * Plugin manifest inspection without a core instance.
 */
#ifndef PIME_MANIFEST_H
#define PIME_MANIFEST_H

#include "abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Parses one manifest.yaml and returns a CBOR map:
 *   {id, version, role, description, after, after_set,
 *    settings: [{key, type, default?, min?, max?, values, label,
 *                description, scope, order, value_labels}]}
 *
 * Two-call pattern: with cap too small the encoded size is written to out_len
 * and PIME_BUFFER_TOO_SMALL is returned. This is a UI helper; it does not
 * verify signatures and does not require the plugin to be installed. */
PIME_API pime_status pime_manifest_describe(const char* path, uint32_t path_len,
                                            uint8_t* out, uint32_t cap,
                                            uint32_t* out_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PIME_MANIFEST_H */
