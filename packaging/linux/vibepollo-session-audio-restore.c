// One desktop-user connection for the optional history promotion and
// mandatory preference restore. The broker bounds the entire operation.
#include "vibepollo-session-protocol.h"
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char key[] = "default.configured.audio.sink";

struct restore {
  struct pw_main_loop *loop;
  struct pw_core *core;
  struct pw_registry *registry;
  struct pw_metadata *metadata;
  struct spa_hook listener;
  int sequence, status;
  bool waiting;
  enum { FIND, OBSERVE, PROMOTE, RESTORE } stage;
  const char *expected, *host, *original;
  uint64_t cutoff_ms;
  char current[128];
};

static void finish(struct restore *r, int status) {
  r->status = status;
  pw_main_loop_quit(r->loop);
}

static int property(void *data, uint32_t subject, const char *name, const char *type, const char *value) {
  struct restore *r = data;
  if (subject || (name && strcmp(name, key))) return 0;
  r->current[0] = 0;
  if (name && type && !strcmp(type, "Spa:String:JSON") && value) {
    int end = 0;
    char sink[128];
    if (sscanf(value, " { \"name\" : \"%127[a-zA-Z0-9_.@-]\" } %n", sink, &end) == 1 && end && !value[end]) {
      strcpy(r->current, sink);
    }
  }
  // Client-exported metadata may echo a change after a core round trip.
  // Require the echo, then drain any queued changes before the next write.
  if (r->waiting) {
    r->waiting = false;
    r->sequence = pw_core_sync(r->core, PW_ID_CORE, r->sequence);
  }
  return 0;
}

static const struct pw_metadata_events events = {
  PW_VERSION_METADATA_EVENTS, .property = property
};

static void global(void *data, uint32_t id, uint32_t permissions, const char *type,
                   uint32_t version, const struct spa_dict *props) {
  struct restore *r = data;
  (void) permissions;
  if (r->stage != FIND || strcmp(type, PW_TYPE_INTERFACE_Metadata) || !props) return;
  const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
  if (!name || strcmp(name, "default")) return;
  r->metadata = pw_registry_bind(r->registry, id, type, SPA_MIN(version, (uint32_t) PW_VERSION_METADATA), 0);
  if (!r->metadata || pw_metadata_add_listener(r->metadata, &r->listener, &events, r) < 0) {
    finish(r, 1);
    return;
  }
  r->stage = OBSERVE;
  r->sequence = pw_core_sync(r->core, PW_ID_CORE, r->sequence);
}

static void done(void *data, uint32_t id, int seq) {
  struct restore *r = data;
  if (r->waiting || id != PW_ID_CORE || seq != r->sequence) return;
  if (r->stage == FIND) {
    finish(r, 1);
    return;
  }
  if (r->stage == RESTORE) {
    finish(r, strcmp(r->current, r->original) ? VIBEPOLLO_SESSION_COMPLETION_UNKNOWN : 0);
    return;
  }
  // Drain notifications before each change. Stop on a new selection,
  // including deletion, and never replay a write whose result is unclear.
  if (strcmp(r->current, r->stage == OBSERVE ? r->expected : r->host)) {
    finish(r, r->stage == OBSERVE ? 0 : VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
    return;
  }
  bool promote = r->stage == OBSERVE;
  if (r->cutoff_ms) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) {
      finish(r, r->stage == OBSERVE ? 1 : VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
      return;
    }
    const uint64_t now_ms = (uint64_t) now.tv_sec * 1000 + now.tv_nsec / 1000000;
    if (now_ms >= r->cutoff_ms) {
      finish(r, r->stage == OBSERVE ? 1 : VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
      return;
    }
    // After the fresh ownership observation, allow two 2.2-second
    // operation slots before taking the optional HDMI history step.
    promote = promote && r->cutoff_ms - now_ms >= 4400;
  }
  const char *next = promote ? r->host : r->original;
  r->stage = promote ? PROMOTE : RESTORE;
  char json[160];
  snprintf(json, sizeof(json), "{\"name\":\"%s\"}", next);
  if (pw_metadata_set_property(r->metadata, 0, key, "Spa:String:JSON", json) < 0) {
    finish(r, VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
    return;
  }
  r->waiting = true;
}

static void on_error(void *data, uint32_t id, int seq, int result, const char *message) {
  (void) id; (void) seq; (void) result; (void) message;
  struct restore *r = data;
  finish(r, r->stage >= PROMOTE ? VIBEPOLLO_SESSION_COMPLETION_UNKNOWN : 1);
}

int restore_session_preference(const char *expected, const char *host, const char *original, unsigned long cutoff_ms) {
  const char *sinks[] = {expected, host, original};
  for (size_t i = 0; i < 3; ++i) {
    size_t len = strlen(sinks[i]);
    if (!len || len > 127 || strspn(sinks[i], "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.@-") != len)
      return 1;
  }
  pw_init(NULL, NULL);
  struct restore r = {.expected = expected, .host = host, .original = original, .cutoff_ms = cutoff_ms,
                      .status = VIBEPOLLO_SESSION_COMPLETION_UNKNOWN};
  struct spa_hook registry_listener, core_listener;
  static const struct pw_registry_events registry_events = {PW_VERSION_REGISTRY_EVENTS, .global = global};
  static const struct pw_core_events core_events = {PW_VERSION_CORE_EVENTS, .done = done, .error = on_error};
  r.loop = pw_main_loop_new(NULL);
  if (!r.loop) return 1;
  struct pw_context *context = pw_context_new(pw_main_loop_get_loop(r.loop), NULL, 0);
  if (!context || !(r.core = pw_context_connect(context, NULL, 0))) return 1;
  pw_core_add_listener(r.core, &core_listener, &core_events, &r);
  r.registry = pw_core_get_registry(r.core, PW_VERSION_REGISTRY, 0);
  if (!r.registry) return 1;
  pw_registry_add_listener(r.registry, &registry_listener, &registry_events, &r);
  r.sequence = pw_core_sync(r.core, PW_ID_CORE, 0);
  pw_main_loop_run(r.loop);
  if (r.metadata) pw_proxy_destroy((struct pw_proxy *) r.metadata);
  pw_proxy_destroy((struct pw_proxy *) r.registry);
  pw_core_disconnect(r.core);
  pw_context_destroy(context);
  pw_main_loop_destroy(r.loop);
  pw_deinit();
  return r.status;
}
