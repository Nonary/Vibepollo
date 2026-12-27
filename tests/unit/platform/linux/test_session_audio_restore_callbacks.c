// Exercise the production worker callbacks with a monotonic clock and fake
// PipeWire delivery. No running desktop or audio device is needed.
#include "packaging/linux/vibepollo-session-protocol.h"
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define PW_ID_CORE 0

struct pw_main_loop;
struct pw_core;
struct pw_registry;
struct pw_metadata;
struct spa_hook { int unused; };

static uint64_t now_ms;
static const char *writes[2];
static size_t write_count;

static int fake_clock_gettime(clockid_t clock, struct timespec *now) {
  assert(clock == CLOCK_MONOTONIC);
  now->tv_sec = now_ms / 1000;
  now->tv_nsec = (now_ms % 1000) * 1000000;
  return 0;
}

static void pw_main_loop_quit(struct pw_main_loop *loop) {
  (void) loop;
}

static int pw_core_sync(struct pw_core *core, uint32_t id, int sequence) {
  (void) core;
  assert(id == PW_ID_CORE);
  return sequence + 1;
}

static int pw_metadata_set_property(struct pw_metadata *metadata, uint32_t subject, const char *name,
                                    const char *type, const char *value) {
  (void) metadata;
  assert(subject == 0);
  assert(!strcmp(name, "default.configured.audio.sink") && !strcmp(type, "Spa:String:JSON"));
  assert(write_count < 2);
  if (!strcmp(value, "{\"name\":\"hdmi\"}")) {
    writes[write_count++] = "hdmi";
  } else {
    assert(!strcmp(value, "{\"name\":\"usb\"}"));
    writes[write_count++] = "usb";
  }
  return 0;
}

#define clock_gettime fake_clock_gettime
#include "worker_callbacks.inc"
#undef clock_gettime

static void restore(unsigned observe_ms, unsigned echo_ms, unsigned sync_ms,
                    unsigned restore_ms, uint64_t cutoff_ms, bool promote, bool newer) {
  struct restore state = {.stage = OBSERVE, .sequence = 1, .status = -1,
                          .expected = "headset", .host = "hdmi", .original = "usb",
                          .cutoff_ms = cutoff_ms};
  write_count = 0;
  now_ms = observe_ms;
  property(&state, 0, key, "Spa:String:JSON", "{\"name\":\"headset\"}");
  done(&state, PW_ID_CORE, 1);
  assert(write_count == 1 && !strcmp(writes[0], promote ? "hdmi" : "usb"));
  if (promote) {
    now_ms += echo_ms;
    property(&state, 0, key, "Spa:String:JSON", "{\"name\":\"hdmi\"}");
    now_ms += sync_ms;
    if (newer) property(&state, 0, key, "Spa:String:JSON", "{\"name\":\"controller\"}");
    done(&state, PW_ID_CORE, 2);
    if (newer) {
      assert(write_count == 1 && state.status == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
      return;
    }
    assert(write_count == 2 && !strcmp(writes[1], "usb"));
  }
  now_ms += restore_ms;
  assert(now_ms < cutoff_ms);
  property(&state, 0, key, "Spa:String:JSON", "{\"name\":\"usb\"}");
  done(&state, PW_ID_CORE, promote ? 3 : 2);
  assert(state.status == 0);
}

int main(void) {
  restore(1450, 2150, 100, 2150, 6400, true, false);
  restore(1600, 2150, 100, 2150, 6800, true, false);
  restore(1650, 1650, 0, 1650, 6700, true, false);
  restore(2400, 2150, 100, 2150, 6700, false, false);
  restore(1650, 1650, 0, 1650, 6700, true, true);

  struct restore state = {.stage = OBSERVE, .sequence = 1, .status = -1,
                          .expected = "headset", .host = "hdmi", .original = "usb",
                          .cutoff_ms = 6700};
  write_count = 0;
  property(&state, 0, key, "Spa:String:JSON", "{\"name\":\"controller\"}");
  done(&state, PW_ID_CORE, 1);
  assert(write_count == 0 && state.status == 0);
}
