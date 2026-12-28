#pragma once

#include "vibepollo-touch-map-policy.h"
#include <gio/gio.h>

// All D-Bus work runs as the selected unprivileged session user. In particular,
// never link GIO or connect to a session bus in the capability-bearing broker.
static int touch_map_device(GDBusConnection *bus, const char *owner, const char *node, const char *output,
                            int prior_count, const char *const *prior_outputs, bool *attempted_write) {
  char path[96];
  g_snprintf(path, sizeof(path), "/org/kde/KWin/InputDevice/%s", node);
  GVariant *reply = g_dbus_connection_call_sync(
    bus, owner, path, "org.freedesktop.DBus.Properties", "GetAll",
    g_variant_new("(s)", "org.kde.KWin.InputDevice"), G_VARIANT_TYPE("(a{sv})"),
    G_DBUS_CALL_FLAGS_NO_AUTO_START, 200, NULL, NULL);
  if (!reply) return 1; // The new uinput device may not be registered yet.
  GVariant *properties;
  g_variant_get(reply, "(@a{sv})", &properties);
  guint vendor = 0, product = 0;
  gboolean touch = FALSE;
  const char *name = NULL, *sysname = NULL, *assigned = NULL;
  const bool ours = g_variant_lookup(properties, "vendor", "u", &vendor) && vendor == 0xBEEF &&
    g_variant_lookup(properties, "product", "u", &product) && product == 0xDEAD &&
    g_variant_lookup(properties, "touch", "b", &touch) && touch &&
    g_variant_lookup(properties, "sysName", "&s", &sysname) && !strcmp(sysname, node) &&
    g_variant_lookup(properties, "name", "&s", &name) &&
    (!strcmp(name, "Touch passthrough") || g_str_has_prefix(name, "Touch passthrough (seat"));
  if (ours) g_variant_lookup(properties, "outputName", "&s", &assigned);
  const enum touch_map_assignment_action action = touch_map_choose_assignment(assigned, output, prior_count, prior_outputs);
  g_variant_unref(properties);
  g_variant_unref(reply);
  if (!ours) return 126; // Never change a physical input device.
  if (action == TOUCH_MAP_ALREADY_MAPPED) return prior_count && *attempted_write ? TOUCH_MAP_ASSIGNMENT_WRITTEN : 0;
  if (action == TOUCH_MAP_KEEP_ASSIGNMENT) return TOUCH_MAP_ASSIGNMENT_UNCHANGED;
  if (action == TOUCH_MAP_ASSIGNMENT_UNKNOWN) return 1;
  // If Set or its readback loses its reply, a later GetAll can confirm the write.
  *attempted_write = true;
  reply = g_dbus_connection_call_sync(
    bus, owner, path, "org.freedesktop.DBus.Properties", "Set",
    g_variant_new("(ssv)", "org.kde.KWin.InputDevice", "outputName", g_variant_new_string(output)),
    G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 200, NULL, NULL);
  if (!reply) return 1;
  g_variant_unref(reply);
  reply = g_dbus_connection_call_sync(
    bus, owner, path, "org.freedesktop.DBus.Properties", "Get",
    g_variant_new("(ss)", "org.kde.KWin.InputDevice", "outputName"), G_VARIANT_TYPE("(v)"),
    G_DBUS_CALL_FLAGS_NO_AUTO_START, 200, NULL, NULL);
  if (!reply) return 1;
  GVariant *assigned_value;
  g_variant_get(reply, "(v)", &assigned_value);
  const bool mapped = g_variant_is_of_type(assigned_value, G_VARIANT_TYPE_STRING) &&
    !strcmp(g_variant_get_string(assigned_value, NULL), output);
  g_variant_unref(assigned_value);
  g_variant_unref(reply);
  if (!mapped) return 1;
  return prior_count ? TOUCH_MAP_ASSIGNMENT_WRITTEN : 0;
}

static int touch_map_once(GDBusConnection *bus, const char *node, const char *output,
                          int prior_count, const char *const *prior_outputs, bool *attempted_write) {
  // Pin validation, mutation and readback to one compositor. A replacement
  // must never receive a Set authorized against the preceding owner's device.
  GVariant *reply = g_dbus_connection_call_sync(
    bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner",
    g_variant_new("(s)", "org.kde.KWin"), G_VARIANT_TYPE("(s)"),
    G_DBUS_CALL_FLAGS_NONE, 200, NULL, NULL);
  if (!reply) return 1;
  const char *owner = NULL;
  g_variant_get(reply, "(&s)", &owner);
  const int result = touch_map_device(bus, owner, node, output, prior_count, prior_outputs, attempted_write);
  g_variant_unref(reply);
  return result;
}

static int touch_map_run(int argc, char *const *argv) {
  if (!touch_map_request_is_safe(argc, argv)) return 126;
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  if (!bus) return 1;
  GVariant *owner = g_dbus_connection_call_sync(
    bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
    g_variant_new("(s)", "org.kde.KWin"), G_VARIANT_TYPE("(b)"),
    G_DBUS_CALL_FLAGS_NONE, 200, NULL, NULL);
  const bool owner_queried = owner != NULL;
  gboolean available = FALSE;
  if (owner) {
    g_variant_get(owner, "(b)", &available);
    g_variant_unref(owner);
  }
  if (!available) {
    g_object_unref(bus);
    return owner_queried ? TOUCH_MAP_UNSUPPORTED : 1;
  }
  const gint64 deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
  int result;
  bool attempted_write = false;
  do {
    result = touch_map_once(bus, argv[1], argv[2], argc - 3, (const char *const *) (argv + 3), &attempted_write);
    if (result != 1) break;
    g_usleep(50000);
  } while (g_get_monotonic_time() < deadline);
  g_object_unref(bus);
  return result;
}
