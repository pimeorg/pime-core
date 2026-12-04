#include "hal_internal.hpp"

#include <cstddef>
#include <new>

using namespace pime;

namespace {

bool session_ok(const pime_session* session, const pime_session** out) {
    if (!session || !session->impl || !session->core) return false;
    if (out) *out = session;
    return true;
}

pime_text empty_text() {
    pime_text text{};
    text.size = sizeof(text);
    text.version = PIME_ABI_MAJOR;
    return text;
}

}  // namespace

extern "C" {

pime_session* pime_session_create(pime_core* core,
                                  const pime_session_config* config) {
    if (!core || !core->impl) return nullptr;

    pime_session_config resolved{};
    resolved.size = sizeof(resolved);
    resolved.version = PIME_ABI_MAJOR;
    if (config) {
        if (!hal::struct_ok(config->size, config->version,
                            sizeof(pime_session_config)))
            return nullptr;
        resolved = *config;
    }

    pime_status status = PIME_OK;
    pime::core::Session* session = core->impl->create_session(resolved, &status);
    if (!session || status != PIME_OK) return nullptr;

    pime_session* wrapper = new (std::nothrow) pime_session();
    if (!wrapper) {
        core->impl->destroy_session(session);
        return nullptr;
    }
    wrapper->core = core->impl;
    wrapper->impl = session;
    return wrapper;
}

void pime_session_destroy(pime_session* session) {
    if (!session) return;
    if (session->core && session->impl)
        session->core->destroy_session(session->impl);
    delete session;
}

uint64_t pime_session_id(const pime_session* session) {
    if (!session || !session->impl) return 0;
    return session->impl->id;
}

pime_status pime_core_key(pime_session* session, const pime_key_event* event,
                          int* handled) {
    if (handled) *handled = 0;
    if (!session_ok(session, nullptr) || !event) return PIME_INVALID;
    /* `flags` was appended to the struct; callers built against the shorter
     * layout still pass, with the flags treated as zero. */
    if (!hal::struct_ok(event->size, event->version,
                        offsetof(pime_key_event, flags)))
        return PIME_INVALID;
    if (event->action > PIME_KEY_REPEAT) return PIME_INVALID;
    if (event->text_len && !event->text) return PIME_INVALID;

    pime_key_event key{};
    key.size = sizeof(key);
    key.version = event->version;
    key.keycode = event->keycode;
    key.modifiers = event->modifiers;
    key.action = event->action;
    key.text = event->text;
    key.text_len = event->text_len;
    key.time_ms = event->time_ms;
    if (event->size >= sizeof(pime_key_event)) key.flags = event->flags;

    bool result = false;
    pime_status status =
        session->core->key(session->impl, key, &result);
    if (handled) *handled = result ? 1 : 0;
    return status;
}

pime_status pime_core_touch(pime_session* session,
                            const pime_touch_event* event, int* handled) {
    if (handled) *handled = 0;
    if (!session_ok(session, nullptr) || !event) return PIME_INVALID;
    if (!hal::struct_ok(event->size, event->version, sizeof(pime_touch_event)))
        return PIME_INVALID;
    if (event->phase > PIME_TOUCH_CANCEL) return PIME_INVALID;
    if (event->point_count > 4096) return PIME_INVALID;
    if (event->point_count && !event->points) return PIME_INVALID;

    bool result = false;
    pime_status status =
        session->core->touch(session->impl, *event, &result);
    if (handled) *handled = result ? 1 : 0;
    return status;
}

pime_status pime_core_text(pime_session* session, const pime_text* text) {
    if (!session_ok(session, nullptr) || !text) return PIME_INVALID;
    if (!hal::valid_text(*text)) return PIME_INVALID;
    return session->core->text(session->impl, *text);
}

pime_status pime_core_candidate(pime_session* session,
                                const pime_candidate_event* event) {
    if (!session_ok(session, nullptr) || !event) return PIME_INVALID;
    if (!hal::struct_ok(event->size, event->version,
                        sizeof(pime_candidate_event)))
        return PIME_INVALID;
    return session->core->candidate(session->impl, *event);
}

pime_status pime_core_surrounding(pime_session* session,
                                  const pime_text* before,
                                  const pime_text* after) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    if (before && !hal::valid_text(*before)) return PIME_INVALID;
    if (after && !hal::valid_text(*after)) return PIME_INVALID;
    const pime_text empty = empty_text();
    return session->core->surrounding(session->impl,
                                      before ? *before : empty,
                                      after ? *after : empty);
}

pime_status pime_core_surrounding_hint(pime_session* session,
                                       const pime_text* before,
                                       const pime_text* after) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    if (before && !hal::valid_text(*before)) return PIME_INVALID;
    if (after && !hal::valid_text(*after)) return PIME_INVALID;
    const pime_text empty = empty_text();
    return session->core->surrounding_hint(session->impl,
                                           before ? *before : empty,
                                           after ? *after : empty);
}

pime_status pime_core_context(pime_session* session,
                              const pime_context* context) {
    if (!session_ok(session, nullptr) || !context) return PIME_INVALID;
    /* max_candidates was appended after host_caps: accept a struct that ends
     * at host_caps and treat the missing budget as "plugin default". */
    if (!hal::struct_ok(context->size, context->version,
                        offsetof(pime_context, max_candidates)))
        return PIME_INVALID;
    if ((context->app_id_len && !context->app_id) ||
        (context->locale_len && !context->locale))
        return PIME_INVALID;
    pime_context resolved = {};
    resolved.size = sizeof(resolved);
    resolved.version = context->version;
    resolved.app_id = context->app_id;
    resolved.app_id_len = context->app_id_len;
    resolved.field_type = context->field_type;
    resolved.input_type = context->input_type;
    resolved.locale = context->locale;
    resolved.locale_len = context->locale_len;
    resolved.page_size = context->page_size;
    resolved.host_caps = context->host_caps;
    if (context->size >= offsetof(pime_context, max_candidates) +
                              sizeof(context->max_candidates))
        resolved.max_candidates = context->max_candidates;
    return session->core->context(session->impl, resolved);
}

pime_status pime_core_candidate_budget(pime_session* session, uint32_t budget) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    return session->core->candidate_budget(session->impl, budget);
}

pime_status pime_core_focus(pime_session* session, int focused) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    return session->core->focus(session->impl, focused != 0);
}

pime_status pime_core_secure(pime_session* session, int secure) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    return session->core->secure(session->impl, secure != 0);
}

pime_status pime_core_reset(pime_session* session) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    return session->core->reset(session->impl);
}

pime_status pime_core_audio_in(pime_session* session,
                               const pime_audio_frame* frame) {
    if (!session_ok(session, nullptr) || !frame) return PIME_INVALID;
    if (!hal::valid_audio(*frame)) return PIME_INVALID;
    return session->core->audio_in(session->impl, *frame);
}

pime_status pime_core_voice(pime_session* session, uint32_t action) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    return session->core->voice(session->impl, action);
}

pime_status pime_core_clipboard(pime_session* session, uint32_t action,
                                const pime_text* text) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    if (action > PIME_CLIPBOARD_SEARCH && action != PIME_CLIPBOARD_COMMAND)
        return PIME_INVALID;
    if (text && !hal::valid_text(*text)) return PIME_INVALID;
    if ((action == PIME_CLIPBOARD_UPDATE || action == PIME_CLIPBOARD_SEARCH) &&
        !text)
        return PIME_INVALID;
    std::string content;
    if (text && text->text && text->text_len)
        content.assign(text->text, text->text_len);
    return session->core->clipboard(session->impl, action, content);
}

pime_status pime_core_clipboard_action(pime_session* session, uint32_t action,
                                       uint32_t index, uint32_t filter) {
    if (!session_ok(session, nullptr)) return PIME_INVALID;
    if (action < PIME_CLIPBOARD_PIN || action > PIME_CLIPBOARD_FILTER)
        return PIME_INVALID;
    return session->core->clipboard_action(session->impl, action, index,
                                           filter);
}

}  // extern "C"
