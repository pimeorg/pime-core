/*
 * Core lifecycle, sessions, input and platform lifecycle.
 */
#ifndef PIME_CORE_H
#define PIME_CORE_H

#include "hal.h"
#include "settings.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pime_core pime_core;
typedef struct pime_session pime_session;

PIME_API pime_core* pime_core_create(const pime_core_config* config,
                                     const pime_host_sink* sink, void* ud);
PIME_API void pime_core_destroy(pime_core* core);
PIME_API void pime_core_pump(pime_core* core);
PIME_API void pime_core_abi(uint32_t* major, uint32_t* minor);
PIME_API void pime_core_version(uint32_t* major, uint32_t* minor,
                                uint32_t* patch);
PIME_API const char* pime_status_string(pime_status status);
PIME_API void pime_log_set_level(pime_core* core, pime_log_level level);
PIME_API void pime_log_set_plugin_level(pime_core* core, const char* plugin_id,
                                        pime_log_level level);

/* sessions */
PIME_API pime_session* pime_session_create(pime_core* core,
                                           const pime_session_config* config);
PIME_API void pime_session_destroy(pime_session* session);
PIME_API uint64_t pime_session_id(const pime_session* session);

/* host -> core input (owner thread) */
PIME_API pime_status pime_core_key(pime_session* session,
                                   const pime_key_event* event, int* handled);
PIME_API pime_status pime_core_touch(pime_session* session,
                                     const pime_touch_event* event,
                                     int* handled);
PIME_API pime_status pime_core_text(pime_session* session,
                                    const pime_text* text);
PIME_API pime_status pime_core_candidate(pime_session* session,
                                         const pime_candidate_event* event);
PIME_API pime_status pime_core_surrounding(pime_session* session,
                                           const pime_text* before,
                                           const pime_text* after);
/* Updates the surrounding text carried by frame.context without dispatching
 * an event. Hosts that read the caret context per key use this so a chain run
 * does not cost a prediction pass. */
PIME_API pime_status pime_core_surrounding_hint(pime_session* session,
                                                const pime_text* before,
                                                const pime_text* after);
PIME_API pime_status pime_core_context(pime_session* session,
                                       const pime_context* context);
/* Updates the per-key candidate budget carried by frame.context without
 * dispatching an event. 0 restores the plugin's configured maximum. */
PIME_API pime_status pime_core_candidate_budget(pime_session* session,
                                                uint32_t budget);
/* Effective setting of the active generation, after manifest defaults and
 * chain overrides. found=0 when the alias or key is unknown. The text variant
 * uses the two-call pattern. */
PIME_API pime_status pime_core_setting_uint(pime_core* core, const char* alias,
                                            uint32_t alias_len, const char* key,
                                            uint32_t key_len, uint64_t* out,
                                            int* found);
PIME_API pime_status pime_core_setting_text(pime_core* core, const char* alias,
                                            uint32_t alias_len, const char* key,
                                            uint32_t key_len, char* out,
                                            uint32_t cap, uint32_t* out_len,
                                            int* found);
PIME_API pime_status pime_core_focus(pime_session* session, int focused);
PIME_API pime_status pime_core_secure(pime_session* session, int secure);
PIME_API pime_status pime_core_reset(pime_session* session);
PIME_API pime_status pime_core_audio_in(pime_session* session,
                                        const pime_audio_frame* frame);

/* voice input control (owner thread). Dispatches a `voice` event to the
 * active chain; recognize plugins start/stop capture on it. */
#define PIME_VOICE_START 0u
#define PIME_VOICE_STOP 1u
#define PIME_VOICE_CANCEL 2u
PIME_API pime_status pime_core_voice(pime_session* session, uint32_t action);

/* Clipboard events (owner thread). The host owns the platform clipboard and
 * forwards what it reads; plugins keep the history and build the list.
 * UPDATE carries the UTF-8 text that just landed on the clipboard; OPEN asks
 * the chain for the candidate list (the user pressed the clipboard hotkey);
 * SEARCH carries the query the user typed into that list; CLOSE dismisses it.
 * `text` is used by UPDATE and SEARCH only. */
#define PIME_CLIPBOARD_UPDATE 0u
#define PIME_CLIPBOARD_OPEN 1u
#define PIME_CLIPBOARD_CLOSE 2u
#define PIME_CLIPBOARD_SEARCH 3u
/* COMMAND carries an implementation-defined text payload (the Windows host
 * sends a flat k=v record) for entry mutations: note/edit, batch pin/delete,
 * import, a fetched URL title, clear-unpinned and similar. The chain decides
 * what it understands; an unknown payload is ignored. */
#define PIME_CLIPBOARD_COMMAND 7u
PIME_API pime_status pime_core_clipboard(pime_session* session,
                                         uint32_t action,
                                         const pime_text* text);

/* Clipboard panel commands (owner thread). `index` is the position in the
 * plugin's current filtered list; `filter` is the active tab (0 all, 1 text,
 * 2 links, 3 files, 4 pinned). The plugin updates its store and re-emits the
 * list through the usual candidates command. */
#define PIME_CLIPBOARD_PIN 4u
#define PIME_CLIPBOARD_DELETE 5u
#define PIME_CLIPBOARD_FILTER 6u
PIME_API pime_status pime_core_clipboard_action(pime_session* session,
                                                uint32_t action,
                                                uint32_t index,
                                                uint32_t filter);

/* platform lifecycle (owner thread) */
PIME_API pime_status pime_core_pause(pime_core* core);
PIME_API pime_status pime_core_resume(pime_core* core);
PIME_API pime_status pime_core_memory_warning(pime_core* core, uint32_t level);
PIME_API pime_status pime_core_network_changed(pime_core* core, uint32_t state);
PIME_API pime_status pime_core_audio_focus(pime_core* core, uint32_t focus);
PIME_API pime_status pime_core_audio_route(pime_core* core, uint32_t route);
PIME_API pime_status pime_core_permission(pime_core* core,
                                          const char* capability,
                                          uint32_t len, int granted);

/* Host-side plugin store access (owner thread).
 *
 * The host is the trust root and may inspect or seed a plugin's private KV
 * namespace directly: the desktop settings UI uses this to manage the user
 * dictionary that pime-pinyin-rank reads. `alias` is the chain alias (the
 * plugin id unless the chain overrides it). `limit` 0 scans everything.
 * The callback receives pointers valid only for the duration of the call. */
typedef void (*pime_store_entry_fn)(void* ud, const char* key, uint32_t key_len,
                                    const char* value, uint32_t value_len);
PIME_API pime_status pime_core_store_scan(pime_core* core,
                                          const char* alias, uint32_t alias_len,
                                          const char* prefix, uint32_t prefix_len,
                                          uint32_t limit,
                                          pime_store_entry_fn fn, void* ud);
PIME_API pime_status pime_core_store_set(pime_core* core,
                                         const char* alias, uint32_t alias_len,
                                         const char* key, uint32_t key_len,
                                         const char* value, uint32_t value_len);
PIME_API pime_status pime_core_store_del(pime_core* core,
                                         const char* alias, uint32_t alias_len,
                                         const char* key, uint32_t key_len,
                                         int* deleted);
PIME_API pime_status pime_core_store_flush(pime_core* core,
                                           const char* alias, uint32_t alias_len);
/* Writes every dirty namespace. A long-running host should call this
 * periodically; the store otherwise only reaches disk at shutdown. */
PIME_API pime_status pime_core_store_flush_all(pime_core* core);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PIME_CORE_H */
