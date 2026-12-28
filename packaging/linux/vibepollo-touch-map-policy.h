#pragma once

#include <stdbool.h>
#include <string.h>

// Conditional mapping leaves a different, existing assignment in place.
#define TOUCH_MAP_ASSIGNMENT_UNCHANGED 4

enum touch_map_assignment_action {
  TOUCH_MAP_WRITE,
  TOUCH_MAP_ALREADY_MAPPED,
  TOUCH_MAP_KEEP_ASSIGNMENT,
  TOUCH_MAP_ASSIGNMENT_UNKNOWN,
};

static inline enum touch_map_assignment_action touch_map_choose_assignment(
    const char *assigned, const char *output, int prior_count, const char *const *prior_outputs) {
  if (assigned && !strcmp(assigned, output)) return TOUCH_MAP_ALREADY_MAPPED;
  if (!prior_count) return TOUCH_MAP_WRITE;
  if (!assigned) return TOUCH_MAP_ASSIGNMENT_UNKNOWN;
  for (int i = 0; i < prior_count; ++i) {
    if (!strcmp(assigned, prior_outputs[i])) return TOUCH_MAP_WRITE;
  }
  return TOUCH_MAP_KEEP_ASSIGNMENT;
}

// Keep the broker verb limited to an event node and a connector, never a
// caller-selected D-Bus object, interface or property.
static inline bool touch_map_arguments_are_safe(const char *node, const char *output) {
  if (!node || strncmp(node, "event", 5) || !node[5] || strlen(node) > 16 ||
      !output || !output[0] || strlen(output) > 128) return false;
  for (const char *p = node + 5; *p; ++p) if (*p < '0' || *p > '9') return false;
  for (const char *p = output; *p; ++p) {
    if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
          (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.')) return false;
  }
  return true;
}

static inline bool touch_map_request_is_safe(int argc, char *const *argv) {
  if (argc < 3) return false;
  for (int i = 2; i < argc; ++i) {
    if (!touch_map_arguments_are_safe(argv[1], argv[i])) return false;
  }
  return true;
}
