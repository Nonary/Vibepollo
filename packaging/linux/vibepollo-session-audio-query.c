#include <pulse/pulseaudio.h>

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sink_reply {
  char name[128];
  bool available;
  bool complete;
};

static bool port_is_selectable(const pa_sink_port_info *port) {
  return port && (port->available == PA_PORT_AVAILABLE_YES ||
                  port->available == PA_PORT_AVAILABLE_UNKNOWN);
}

static bool route_is_selectable(const pa_sink_info *sink) {
  if (sink->active_port) return port_is_selectable(sink->active_port);
  if (sink->n_ports == 0) return true; // Virtual sinks do not need a port.
  if (!sink->ports) return false;
  for (uint32_t index = 0; index < sink->n_ports; ++index) {
    if (port_is_selectable(sink->ports[index])) return true;
  }
  return false;
}

static void inspect_sink(pa_context *context, const pa_sink_info *sink, int end, void *userdata) {
  (void) context;
  struct sink_reply *reply = userdata;
  if (end) {
    reply->complete = end > 0;
    return;
  }
  if (!sink || !sink->name) return;
  size_t length = strlen(sink->name);
  if (!length || length >= sizeof(reply->name) ||
      strspn(sink->name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") != length) return;
  memcpy(reply->name, sink->name, length + 1);
  reply->available = route_is_selectable(sink);
}

int main(int argc, char **argv) {
#ifdef SESSION_AUDIO_PIPEWIRE
  if (argc == 2 && !strcmp(argv[1], "supports-restore")) return 0;
  if ((argc == 5 || argc == 6) && !strcmp(argv[1], "restore")) {
    extern int restore_session_preference(const char *, const char *, const char *, unsigned long);
    unsigned long cutoff = 0;
    if (argc == 6) {
      char *end;
      errno = 0;
      cutoff = strtoul(argv[5], &end, 10);
      if (!cutoff || errno || *end || strspn(argv[5], "0123456789") != strlen(argv[5])) return 2;
    }
    return restore_session_preference(argv[2], argv[3], argv[4], cutoff);
  }
#endif
  if (argc != 3) return 2;
  const bool by_index = !strcmp(argv[1], "index");
  unsigned long index = 0;
  if (by_index) {
    char *end;
    errno = 0;
    index = strtoul(argv[2], &end, 10);
    if (strspn(argv[2], "0123456789") != strlen(argv[2]) || end == argv[2] ||
        errno || index >= PA_INVALID_INDEX) return 2;
  } else if (strcmp(argv[1], "name") || !argv[2][0]) {
    return 2;
  }

  // This read-only worker is run as the desktop user and bounded by the
  // session command deadline. Avoid starting a server just to query it.
  pa_mainloop *loop = pa_mainloop_new();
  if (!loop) return 1;
  pa_context *context = pa_context_new(pa_mainloop_get_api(loop), "vibepollo-session-audio-query");
  struct sink_reply reply = {0};
  int status = 1;
  if (!context || pa_context_connect(context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0) goto done;
  while (pa_context_get_state(context) != PA_CONTEXT_READY) {
    if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(context)) || pa_mainloop_iterate(loop, 1, NULL) < 0) goto done;
  }

  pa_operation *operation = by_index ?
    pa_context_get_sink_info_by_index(context, (uint32_t) index, inspect_sink, &reply) :
    pa_context_get_sink_info_by_name(context, argv[2], inspect_sink, &reply);
  if (!operation) goto done;
  while (pa_operation_get_state(operation) == PA_OPERATION_RUNNING &&
         pa_context_get_state(context) == PA_CONTEXT_READY) {
    if (pa_mainloop_iterate(loop, 1, NULL) < 0) break;
  }
  if (pa_operation_get_state(operation) == PA_OPERATION_DONE && reply.complete && reply.name[0]) {
    status = printf("%s\n%s\n", reply.name, reply.available ? "available" : "unavailable") < 0;
  }
  pa_operation_unref(operation);
done:
  if (context) pa_context_unref(context);
  pa_mainloop_free(loop);
  return status;
}
