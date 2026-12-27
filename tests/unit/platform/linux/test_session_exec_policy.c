#define _GNU_SOURCE

#include <stdio.h>
#include <unistd.h>

static int broker_fixture_execv(const char *path, char *const arguments[]);

int vibepollo_session_broker_entrypoint(int argc, char **argv);
#define main vibepollo_session_broker_entrypoint
#define execv broker_fixture_execv
#include "../../../../packaging/linux/vibepollo-session-broker.c"
#undef execv
#undef main

static bool user_service_fixture = false;

// Exercise the real exec_user_service()/supervise_user_service() argv path
// without contacting the host's user manager. The manager fixture applies
// --setenv literally and executes the requested shell command. Cleanup is an
// isolated not-found unit fixture; no real application unit is modified.
static int broker_fixture_execv(const char *path, char *const arguments[]) {
  if (!user_service_fixture) return execv(path, arguments);
  if (!strcmp(path, "/usr/bin/systemctl")) {
    if (arguments[3] && !strcmp(arguments[3], "show")) {
      static const char state[] = "LoadState=not-found\nMainPID=0\nControlGroup=\n";
      if (write(STDOUT_FILENO, state, sizeof(state) - 1) != (ssize_t) sizeof(state) - 1) _exit(126);
    }
    _exit(0);
  }
  if (strcmp(path, "/usr/bin/systemd-run")) return execv(path, arguments);
  size_t index = 1;
  for (; arguments[index] && strcmp(arguments[index], "--"); ++index) {
    if (!strcmp(arguments[index], "--setenv")) {
      const char *assignment = arguments[++index];
      const char *separator = assignment ? strchr(assignment, '=') : NULL;
      if (!separator) _exit(126);
      char *name = strndup(assignment, (size_t) (separator - assignment));
      if (!name || setenv(name, separator + 1, 1)) _exit(126);
      free(name);
    } else if (!strcmp(arguments[index], "--unit") ||
               !strcmp(arguments[index], "--working-directory")) {
      if (!arguments[++index]) _exit(126);
    }
  }
  if (!arguments[index] || !arguments[index + 1] ||
      strcmp(arguments[index + 1], application_supervisor_path) ||
      !arguments[index + 2] || strcmp(arguments[index + 2], "--") ||
      !arguments[index + 3]) _exit(126);
  return execv(arguments[index + 3], &arguments[index + 3]);
}

#include "test_session_display_request.h"
#include "../../../../packaging/linux/vibepollo-session-capture-client.h"

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expression); \
    return 1; \
  } \
} while (0)

static int check_kwin_capture_channel(void) {
  CHECK(vibepollo_session_capture_mode_valid(4096, 2160, 120));
  CHECK(vibepollo_session_capture_mode_valid(2160, 4096, 120));
  CHECK(!vibepollo_session_capture_mode_valid(4096, 2161, 30));
  CHECK(!vibepollo_session_capture_mode_valid(UINT32_MAX, UINT32_MAX, 1));
  struct session_identity identity = {0};
  strcpy(identity.backend, "kwin");
  strcpy(identity.role, "desktop");
  char *argv[] = {"broker", "kwin-capture", "Virtual-8", "3840", "2160", "120", NULL};
  CHECK(kwin_capture_request(6, argv, &identity));
  argv[2] = "DP-1";
  CHECK(!kwin_capture_request(6, argv, &identity));
  argv[2] = "Virtual-01";
  CHECK(!kwin_capture_request(6, argv, &identity));
  argv[2] = "Virtual-1";
  argv[3] = "99999";
  CHECK(!kwin_capture_request(6, argv, &identity));
  argv[3] = "1920";
  strcpy(identity.role, "greeter");
  CHECK(!kwin_capture_request(6, argv, &identity));
  strcpy(identity.role, "desktop");
  strcpy(identity.backend, "hyprland-kms");
  CHECK(!kwin_capture_request(6, argv, &identity));

  int control[2], frame[2];
  CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, control));
  CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, frame));
  CHECK(send_capture_channel(control[1], frame[1], 42));
  CHECK(vibepollo_receive_capture_channel(control[0], 43) < 0);
  int untyped[2];
  CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, untyped));
  CHECK(send_capture_channel(control[1], untyped[0], 42));
  CHECK(vibepollo_receive_capture_channel(control[0], 42) < 0);
  close(untyped[0]);
  close(untyped[1]);
  CHECK(send_capture_channel(control[1], frame[1], 42));
  int received = vibepollo_receive_capture_channel(control[0], 42);
  CHECK(received >= 0 && (fcntl(received, F_GETFD) & FD_CLOEXEC));
  close(frame[1]);
  char sample;
  CHECK(write(frame[0], "F", 1) == 1 && read(received, &sample, 1) == 1 && sample == 'F');
  CHECK(write(received, "A", 1) == 1 && read(frame[0], &sample, 1) == 1 && sample == 'A');
  close(received);
  close(frame[0]);
  close(control[0]);
  close(control[1]);
  return 0;
}

static int check_capture_slot_resolution(void) {
  char path[] = "/tmp/vibepollo-capture-slots-XXXXXX", slot[24];
  CHECK(mkdtemp(path));
  int pool = open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  CHECK(pool >= 0 && !mkdirat(pool, "Virtual-1", 0700));
  int name = openat(pool, "Virtual-1/drm_name", O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
  CHECK(name >= 0 && write(name, "Virtual-9\n", 10) == 10);
  close(name);
  CHECK(resolve_capture_slot(path, "Virtual-9", slot) && !strcmp(slot, "Virtual-1"));
  CHECK(!resolve_capture_slot(path, "Virtual-1", slot));
  CHECK(!mkdirat(pool, "Virtual-2", 0700));
  name = openat(pool, "Virtual-2/drm_name", O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
  CHECK(name >= 0 && write(name, "Virtual-9\n", 10) == 10);
  close(name);
  CHECK(!resolve_capture_slot(path, "Virtual-9", slot));
  int lease = openat(pool, "Virtual-1.owner", O_CREAT | O_RDONLY | O_CLOEXEC, 0600);
  CHECK(lease >= 0 && capture_lease_current(lease));
  CHECK(!unlinkat(pool, "Virtual-1.owner", 0));
  int reassigned = openat(pool, "Virtual-1.owner", O_CREAT | O_RDONLY | O_CLOEXEC, 0600);
  CHECK(reassigned >= 0 && !capture_lease_current(lease) && capture_lease_current(reassigned));
  close(reassigned);
  close(lease);
  CHECK(!unlinkat(pool, "Virtual-1.owner", 0));
  CHECK(!unlinkat(pool, "Virtual-1/drm_name", 0) && !unlinkat(pool, "Virtual-1", AT_REMOVEDIR));
  CHECK(!unlinkat(pool, "Virtual-2/drm_name", 0) && !unlinkat(pool, "Virtual-2", AT_REMOVEDIR));
  close(pool);
  CHECK(!rmdir(path));
  return 0;
}

static bool signal_test_worker(pid_t target, int signal_number) {
  return !kill(target, signal_number) || errno == ESRCH;
}

static int check_display_cancellation(void) {
  int ready[2];
  CHECK(!pipe(ready));
  const pid_t worker = fork();
  CHECK(worker >= 0);
  if (!worker) {
    close(ready[0]);
    if (setpgid(0, 0) || signal(SIGTERM, SIG_IGN) == SIG_ERR) _exit(1);
    if (write(ready[1], "r", 1) != 1) _exit(1);
    close(ready[1]);
    for (;;) pause();
  }
  close(ready[1]);
  char byte;
  CHECK(read(ready[0], &byte, 1) == 1);
  close(ready[0]);
  bool exited = false;
  int status = 0;
  const uint64_t started = monotonic_milliseconds();
  CHECK(terminate_display_worker(worker, &exited, &status, signal_test_worker));
  CHECK(exited && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
  CHECK(worker_completion_status(status, true, true) == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
  CHECK(worker_completion_status(status, false, true) == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
  CHECK(worker_completion_status(status, true, false) == 126);
  CHECK(worker_completion_status(0, false, true) == 0);
  CHECK(worker_completion_status(1 << 8, false, true) == 1);
  CHECK(monotonic_milliseconds() - started < 1000);
  errno = 0;
  CHECK(waitpid(worker, &status, WNOHANG) < 0 && errno == ECHILD);
  return 0;
}

static int check_audio_worker_completion(void) {
  char *assignment[] = {"broker", "audio-set-default", "sink-sunshine-stereo", NULL};
  char *restore[] = {"broker", "audio-default-preference", "", NULL};
  char *read[] = {"broker", "audio-default-preference", NULL};
  char *capability[] = {"broker", "audio-restore-supported", NULL};
  CHECK(!request_is_mutating(2, capability));
  char *paired[] = {"broker", "audio-restore-preference", "headset", "hdmi", "usb", NULL};
  char *timed_pair[] = {"broker", "audio-restore-preference", "headset", "hdmi", "usb", "5000", NULL};
  CHECK(worker_completion_status(SIGTERM, false, request_is_mutating(5, paired)) == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
  CHECK(worker_completion_status(SIGTERM, true, request_is_mutating(6, timed_pair)) == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
  const bool assigning = request_is_mutating(3, assignment);
  const bool restoring = request_is_mutating(3, restore);
  CHECK(worker_completion_status(SIGKILL, false, assigning) == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
  CHECK(worker_completion_status(SIGTERM, false, restoring) == VIBEPOLLO_SESSION_COMPLETION_UNKNOWN);
  CHECK(worker_completion_status(126 << 8, false, assigning) == 126);
  CHECK(worker_completion_status(137 << 8, false, assigning) == 137);
  CHECK(worker_completion_status(SIGKILL, false, request_is_mutating(2, read)) == 137);
  return 0;
}

static int check_display_request_limits(void) {
  struct display_request_fixture fixture;
  struct decoded_request request;
  unsigned char *packet = malloc(VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE + 1);
  CHECK(packet);
  CHECK(compose_eight_client_display_request(&fixture));
  CHECK(fixture.argc == 67); // three retained physical outputs plus eight clients
  const size_t composed_length = encode_display_request(&fixture, packet, VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE);
  CHECK(composed_length == fixture.message_length);
  CHECK(decode_request(packet, composed_length, &request));
  CHECK(request.argc == fixture.argc && request.header.argument_count == 66);
  CHECK(request.header.payload_length + sizeof(request.header) == composed_length);
  CHECK(request.header.generation == 42 && !request.argv[request.argc]);
  CHECK(display_apply_arguments_are_safe(request.argc, request.argv));
  for (int index = 1; index < request.argc; ++index) CHECK(!strcmp(request.argv[index], fixture.argv[index]));

  while (fixture.argc < TEST_DISPLAY_MAX_PROPERTIES + 2) {
    CHECK(append_display_property(&fixture, "output.Virtual-8.enable"));
  }
  CHECK(display_apply_arguments_are_safe(fixture.argc, fixture.argv));
  size_t length = encode_display_request(&fixture, packet, VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE);
  CHECK(length == fixture.message_length && decode_request(packet, length, &request));
  CHECK(request.argc == TEST_DISPLAY_MAX_PROPERTIES + 2 && !request.argv[request.argc]);
  CHECK(display_apply_arguments_are_safe(request.argc, request.argv));
  CHECK(append_display_property(&fixture, "output.Virtual-8.enable"));
  CHECK(!display_apply_arguments_are_safe(fixture.argc, fixture.argv));
  length = encode_display_request(&fixture, packet, VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE);
  CHECK(length && !decode_request(packet, length, &request));
  // Unsafe properties remain forbidden at the larger property budget.
  fixture.argc--;
  fixture.argv[fixture.argc] = NULL;
  fixture.argv[fixture.argc - 1] = "output.Virtual-8.enable;touch /tmp/untrusted";
  CHECK(!display_apply_arguments_are_safe(fixture.argc, fixture.argv));
  CHECK(!display_apply_arguments_are_safe(2, fixture.argv));
  CHECK(!display_apply_arguments_are_safe(3, NULL));

  // Check transport capacity for the maximum persisted restore shape;
  // property authorization remains independent of framing and count limits.
  CHECK(compose_maximum_restore_request(&fixture));
  length = encode_display_request(&fixture, packet, VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE);
  CHECK(length == fixture.message_length && length < VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE);
  CHECK(decode_request(packet, length, &request));
  CHECK(request.argc == TEST_DISPLAY_MAX_PROPERTIES + 2 && !request.argv[request.argc]);

  // A syntactically complete frame at the byte limit decodes; adding a byte
  // remains forbidden even though the request has only two wire arguments.
  const size_t half_payload = (VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE - sizeof(request.header)) / 2;
  struct vibepollo_session_message header = {
    .magic = VIBEPOLLO_SESSION_PROTOCOL_MAGIC,
    .version = VIBEPOLLO_SESSION_PROTOCOL_VERSION,
    .type = VIBEPOLLO_SESSION_REQUEST,
    .payload_length = (uint32_t) (half_payload * 2),
    .argument_count = 2,
    .generation = 42,
  };
  memcpy(packet, &header, sizeof(header));
  memset(packet + sizeof(header), 'A', half_payload * 2);
  packet[sizeof(header) + half_payload - 1] = 0;
  packet[VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE - 1] = 0;
  CHECK(decode_request(packet, VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE, &request));
  header.payload_length++;
  memcpy(packet, &header, sizeof(header));
  packet[VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE - 1] = 'A';
  packet[VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE] = 0;
  CHECK(!decode_request(packet, VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE + 1, &request));
  free(packet);
  return 0;
}

int main(void) {
  char *stream_environment[] = {
    "SUNSHINE_APP_ID=42", "SUNSHINE_APP_NAME=Literal $HOME; $(false) name=ok",
    "SUNSHINE_CLIENT_WIDTH=3840", "SUNSHINE_CLIENT_HEIGHT=2160",
    "SUNSHINE_CLIENT_FPS=59.940", "SUNSHINE_CLIENT_HDR=true",
    "SUNSHINE_CLIENT_GCMAP=65535", "SUNSHINE_CLIENT_HOST_AUDIO=false",
    "SUNSHINE_CLIENT_ENABLE_SOPS=true", "SUNSHINE_CLIENT_AUDIO_CONFIGURATION=7.1",
    "SUNSHINE_CLIENT_AUDIO_SURROUND_PARAMS=85301234567",
    "APOLLO_APP_ID=42", "APOLLO_APP_NAME=Literal $HOME; $(false) name=ok",
    "APOLLO_APP_UUID=12345678-1234-1234-1234-123456789abc", "APOLLO_APP_STATUS=STARTING",
    "APOLLO_CLIENT_UUID=unknown", "APOLLO_CLIENT_NAME=Steam Deck = OLED",
    "APOLLO_CLIENT_WIDTH=3840", "APOLLO_CLIENT_HEIGHT=2160",
    "APOLLO_CLIENT_RENDER_WIDTH=1920", "APOLLO_CLIENT_RENDER_HEIGHT=1080",
    "APOLLO_CLIENT_SCALE_FACTOR=200", "APOLLO_CLIENT_FPS=59940",
    "APOLLO_CLIENT_HDR=true", "APOLLO_CLIENT_GCMAP=65535",
    "APOLLO_CLIENT_HOST_AUDIO=false", "APOLLO_CLIENT_ENABLE_SOPS=true",
    "APOLLO_CLIENT_AUDIO_CONFIGURATION=7.1", "APOLLO_CLIENT_AUDIO_SURROUND_PARAMS=85301234567",
    "PROTON_KEEP_SONY_AUDIO_ENDPOINT_VISIBLE=1", "PROTON_SONY_WINDOWS_DEVICE_NAMES=0",
    "SUNSHINE_CLIENT_NAME=Paired Client = $HOME; $(false)"
  };
  CHECK(sizeof(stream_environment) / sizeof(stream_environment[0]) == VIBEPOLLO_STREAM_ENVIRONMENT_FIELD_COUNT);
  CHECK(vibepollo_stream_environment_is_safe(VIBEPOLLO_STREAM_ENVIRONMENT_FIELD_COUNT, stream_environment));
  CHECK(vibepollo_stream_environment_is_safe(0, NULL));
  CHECK(!vibepollo_stream_environment_is_safe(1, NULL));
  CHECK(!vibepollo_stream_environment_is_safe(VIBEPOLLO_STREAM_ENVIRONMENT_MAX_ENTRIES + 1, NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("SUNSHINE_CLIENT_FPS=60.000000", NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("SUNSHINE_CLIENT_FPS=1000.000", NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("APOLLO_CLIENT_FPS=1000000", NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("APOLLO_CLIENT_GCMAP=-2147483648", NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("APOLLO_CLIENT_WIDTH=4294967295", NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("APOLLO_CLIENT_UUID=legacy-client-id", NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("APOLLO_CLIENT_AUDIO_SURROUND_PARAMS=", NULL));
  CHECK(vibepollo_stream_environment_entry_is_safe("APOLLO_CLIENT_AUDIO_SURROUND_PARAMS=invalid layout retained as text", NULL));
  const char *statuses[] = {"STARTING", "RUNNING", "RESUMING", "PAUSING", "TERMINATING"};
  for (size_t index = 0; index < sizeof(statuses) / sizeof(statuses[0]); ++index) {
    char status[64];
    CHECK(snprintf(status, sizeof(status), "APOLLO_APP_STATUS=%s", statuses[index]) > 0);
    CHECK(vibepollo_stream_environment_entry_is_safe(status, NULL));
  }
  const char *invalid_environment[] = {
    "SUNSHINE_CLIENT_WIDTH", "=value", "PATH=/tmp/untrusted", "HOME=/tmp/untrusted",
    "LD_PRELOAD=/tmp/untrusted.so", "BASH_ENV=/tmp/untrusted", "SYSTEMD_UNIT_PATH=/tmp/untrusted",
    "XDG_RUNTIME_DIR=/tmp/untrusted", "ENABLE_HDR_WSI=1", "SUNSHINE_UNKNOWN=value",
    "SUNSHINE_CLIENT_NAME=bad\nname", "APOLLO_APP_NAME=bad\nname", "APOLLO_CLIENT_NAME=bad\tname", "APOLLO_CLIENT_UUID=bad\177id",
    "APOLLO_APP_STATUS=STOPPED", "APOLLO_CLIENT_HDR=1", "SUNSHINE_CLIENT_AUDIO_CONFIGURATION=9.1",
    "SUNSHINE_CLIENT_FPS=60.0000000", "SUNSHINE_CLIENT_FPS=0.000", "SUNSHINE_CLIENT_FPS=NaN",
    "SUNSHINE_CLIENT_FPS=60.", "SUNSHINE_CLIENT_FPS=.5", "SUNSHINE_CLIENT_FPS=+60",
    "APOLLO_CLIENT_FPS=59.940", "APOLLO_CLIENT_WIDTH=4294967296", "APOLLO_CLIENT_WIDTH=-1",
    "APOLLO_CLIENT_GCMAP=2147483648", "APOLLO_CLIENT_GCMAP=-2147483649",
    "PROTON_SONY_WINDOWS_DEVICE_NAMES=2", "PROTON_SONY_WINDOWS_DEVICE_NAMES="
  };
  for (size_t index = 0; index < sizeof(invalid_environment) / sizeof(invalid_environment[0]); ++index) {
    CHECK(!vibepollo_stream_environment_entry_is_safe(invalid_environment[index], NULL));
  }
  char *duplicate_environment[] = {"APOLLO_CLIENT_FPS=59940", "APOLLO_CLIENT_FPS=60000"};
  CHECK(!vibepollo_stream_environment_is_safe(2, duplicate_environment));
  char long_client_name[sizeof("APOLLO_CLIENT_NAME=") + 1025];
  strcpy(long_client_name, "APOLLO_CLIENT_NAME=");
  const size_t client_name_prefix = strlen(long_client_name);
  memset(long_client_name + client_name_prefix, 'x', 1024);
  long_client_name[client_name_prefix + 1024] = 0;
  CHECK(vibepollo_stream_environment_entry_is_safe(long_client_name, NULL));
  long_client_name[client_name_prefix + 1024] = 'x';
  long_client_name[client_name_prefix + 1025] = 0;
  CHECK(!vibepollo_stream_environment_entry_is_safe(long_client_name, NULL));

  struct session_identity metadata_identity = {0};
  strcpy(metadata_identity.role, "desktop");
  char *invalid_metadata_request[] = {"broker", "app", "setsid steam steam://open/bigpicture", "LD_PRELOAD=/tmp/untrusted.so", NULL};
  CHECK(execute_request(4, invalid_metadata_request, &metadata_identity, getgid()) == 126);
  invalid_metadata_request[1] = "app-wayland-hdr";
  CHECK(execute_request(4, invalid_metadata_request, &metadata_identity, getgid()) == 126);
  char *duplicate_metadata_request[] = {"broker", "app", "setsid steam steam://open/bigpicture",
    "APOLLO_CLIENT_FPS=59940", "APOLLO_CLIENT_FPS=60000", NULL};
  CHECK(execute_request(5, duplicate_metadata_request, &metadata_identity, getgid()) == 126);
  char *unexpected_metadata_request[] = {"broker", "audio-get-default", "APOLLO_CLIENT_FPS=59940", NULL};
  CHECK(execute_request(3, unexpected_metadata_request, &metadata_identity, getgid()) == 126);
  char *unauthorized_metadata_request[] = {"broker", "app", "/bin/true --unapproved-stream-fixture",
    "APOLLO_CLIENT_FPS=59940", NULL};
  CHECK(execute_request(4, unauthorized_metadata_request, &metadata_identity, getgid()) == 126);

  // Match the broker's cleared session baseline, then exercise actual argv
  // construction, fork, --setenv delivery and shell execution for prep/undo.
  strcpy(metadata_identity.home, "/tmp/vibepollo-metadata-fixture-home");
  strcpy(metadata_identity.user, "metadata-fixture");
  strcpy(metadata_identity.runtime, "/tmp/vibepollo-metadata-fixture-runtime");
  strcpy(metadata_identity.wayland_display, "wayland-0");
  metadata_identity.generation = 7;
  CHECK(!setenv("LD_PRELOAD", "/tmp/untrusted.so", 1));
  CHECK(!setenv("APOLLO_CLIENT_FPS", "poisoned-host-value", 1));
  CHECK(install_session_environment(&metadata_identity));
  CHECK(!getenv("LD_PRELOAD") && !getenv("APOLLO_CLIENT_FPS"));
  char *shell_fixture[] = {"/bin/sh", "-c",
    "test \"$SUNSHINE_CLIENT_WIDTH/$SUNSHINE_CLIENT_HEIGHT/$SUNSHINE_CLIENT_FPS\" = 3840/2160/59.940 && "
    "test \"$APOLLO_CLIENT_RENDER_WIDTH/$APOLLO_CLIENT_RENDER_HEIGHT/$APOLLO_CLIENT_FPS\" = 1920/1080/59940 && "
    "test \"$APOLLO_CLIENT_UUID\" = unknown && test \"$APOLLO_CLIENT_NAME\" = 'Steam Deck = OLED' && "
    "test \"$SUNSHINE_APP_NAME\" = 'Literal $HOME; $(false) name=ok' && test \"$APOLLO_APP_NAME\" = \"$SUNSHINE_APP_NAME\" && "
    "test \"$SUNSHINE_CLIENT_NAME\" = 'Paired Client = $HOME; $(false)' && "
    "test \"$APOLLO_CLIENT_AUDIO_CONFIGURATION/$APOLLO_CLIENT_AUDIO_SURROUND_PARAMS\" = 7.1/85301234567 && "
    "test \"$SUNSHINE_CLIENT_HDR/$APOLLO_CLIENT_HDR\" = true/true && "
    "test \"$PROTON_KEEP_SONY_AUDIO_ENDPOINT_VISIBLE/$PROTON_SONY_WINDOWS_DEVICE_NAMES\" = 1/0 && "
    "test \"$HOME/$USER\" = /tmp/vibepollo-metadata-fixture-home/metadata-fixture && "
    "test -z \"${LD_PRELOAD+x}\" && test \"$APOLLO_APP_STATUS\" = \"$1\" && "
    "test \"${ENABLE_HDR_WSI-}\" = \"$2\"",
    "--", "STARTING", "", NULL};
  user_service_fixture = true;
  CHECK(exec_user_service(&metadata_identity, NULL, shell_fixture, false, false,
                          VIBEPOLLO_STREAM_ENVIRONMENT_FIELD_COUNT, stream_environment) == 0);
  stream_environment[14] = "APOLLO_APP_STATUS=TERMINATING";
  shell_fixture[4] = "TERMINATING";
  shell_fixture[5] = "1";
  CHECK(exec_user_service(&metadata_identity, NULL, shell_fixture, false, true,
                          VIBEPOLLO_STREAM_ENVIRONMENT_FIELD_COUNT, stream_environment) == 0);
  CHECK(!getenv("APOLLO_CLIENT_FPS") && !getenv("ENABLE_HDR_WSI"));
  user_service_fixture = false;

  CHECK(!check_kwin_capture_channel());
  CHECK(!check_capture_slot_resolution());
  CHECK(!check_display_cancellation());
  CHECK(!check_audio_worker_completion());
  char *observe_request[] = {"broker", "display-observe", NULL};
  CHECK(display_observe_arguments_are_safe(2, observe_request));
  CHECK(!display_observe_arguments_are_safe(3, observe_request));
  observe_request[1] = "display-observe-extra";
  CHECK(!display_observe_arguments_are_safe(2, observe_request));
  observe_request[1] = "display-observe";
  CHECK(display_request_uses_bounded_reply(2, observe_request));
  CHECK(!display_request_is_mutating(observe_request[1]));
  observe_request[1] = "display-observe-events";
  CHECK(display_observe_arguments_are_safe(2, observe_request));
  CHECK(!display_observe_arguments_are_safe(3, observe_request));
  CHECK(!display_request_uses_bounded_reply(2, observe_request));
  CHECK(!display_request_is_mutating(observe_request[1]));
  CHECK(display_request_is_mutating("display-apply"));
  char *focus_request[] = {"broker", "managed-focus", "steam", "42", "3", "15", "0", NULL};
  CHECK(managed_focus_arguments_are_safe(7, focus_request));
  CHECK(!managed_focus_arguments_are_safe(6, focus_request));
  focus_request[2] = "playnite";
  CHECK(!managed_focus_arguments_are_safe(7, focus_request));
  focus_request[2] = "lutris";
  CHECK(managed_focus_arguments_are_safe(7, focus_request));
  focus_request[3] = "42; /bin/true";
  CHECK(!managed_focus_arguments_are_safe(7, focus_request));
  focus_request[3] = "0";
  CHECK(!managed_focus_arguments_are_safe(7, focus_request));
  focus_request[3] = "42";
  focus_request[4] = "101";
  CHECK(!managed_focus_arguments_are_safe(7, focus_request));
  focus_request[4] = "3";
  focus_request[5] = "301";
  CHECK(!managed_focus_arguments_are_safe(7, focus_request));
  focus_request[5] = "15";
  focus_request[6] = "2";
  CHECK(!managed_focus_arguments_are_safe(7, focus_request));
  focus_request[6] = "0";
  struct session_identity focus_greeter = {0};
  strcpy(focus_greeter.role, "greeter");
  CHECK(execute_request(7, focus_request, &focus_greeter, getgid()) == 126);

  CHECK(!check_display_request_limits());
  CHECK(touch_map_arguments_are_safe("event27", "Virtual-1"));
  CHECK(touch_map_arguments_are_safe("event0", "DP-3"));
  CHECK(!touch_map_arguments_are_safe("event27/../event1", "Virtual-1"));
  CHECK(!touch_map_arguments_are_safe("event", "Virtual-1"));
  CHECK(!touch_map_arguments_are_safe("event27", ""));
  CHECK(!touch_map_arguments_are_safe("event27", "Virtual-1;rm"));
  CHECK(!touch_map_arguments_are_safe("event27", "../Virtual-1"));

  CHECK(!strcmp(steam_big_picture_uri("setsid steam steam://open/bigpicture"), "steam://open/bigpicture"));
  CHECK(!strcmp(steam_big_picture_uri("setsid steam steam://close/bigpicture"), "steam://close/bigpicture"));
  CHECK(!steam_big_picture_uri(NULL));
  CHECK(!steam_big_picture_uri("setsid steam steam://open/bigpicture; touch /tmp/untrusted"));
  CHECK(!steam_big_picture_uri("setsid steam steam://open/bigpicture\n/bin/true"));
  CHECK(!steam_big_picture_uri("setsid steam steam://open/bigpicture --extra"));
  CHECK(!steam_big_picture_uri("setsid steam steam://run/42"));
  CHECK(!steam_big_picture_uri("/tmp/steam steam://open/bigpicture"));
  CHECK(steam_big_picture_request("app", "setsid steam steam://open/bigpicture"));
  CHECK(steam_big_picture_request("app-wayland-hdr", "setsid steam steam://close/bigpicture"));
  CHECK(!steam_big_picture_request("app", "setsid steam steam://run/42"));
  CHECK(!steam_big_picture_request("steam-direct", "setsid steam steam://open/bigpicture"));
  CHECK(!steam_big_picture_request(NULL, "setsid steam steam://open/bigpicture"));
  struct session_identity greeter_identity = {0};
  strcpy(greeter_identity.role, "greeter");
  char *big_picture_request[] = {"broker", "app", "", "setsid steam steam://open/bigpicture", NULL};
  CHECK(execute_request(4, big_picture_request, &greeter_identity, getgid()) == 126);
  big_picture_request[3] = "setsid steam steam://close/bigpicture";
  CHECK(execute_request(4, big_picture_request, &greeter_identity, getgid()) == 126);
  char *hdr_big_picture_request[] = {"broker", "app-wayland-hdr", "", "setsid steam steam://open/bigpicture", NULL};
  CHECK(execute_request(4, hdr_big_picture_request, &greeter_identity, getgid()) == 126);

  // Application requests carry <working-directory> <command>; no allowlist.
  char *app_request[] = {"broker", "app", "/opt/Game Folder", "/opt/Game Folder/run.sh --flag", NULL};
  CHECK(application_request_is_safe(4, app_request));
  app_request[2] = "";
  CHECK(application_request_is_safe(4, app_request));
  app_request[2] = "relative/dir";
  CHECK(!application_request_is_safe(4, app_request));
  app_request[2] = "/opt/game\nmore";
  CHECK(!application_request_is_safe(4, app_request));
  app_request[2] = "/opt/game\001";
  CHECK(!application_request_is_safe(4, app_request));
  app_request[2] = "";
  app_request[3] = "";
  CHECK(!application_request_is_safe(4, app_request));
  app_request[3] = "/usr/bin/true";
  CHECK(!application_request_is_safe(3, app_request));
  // Old two-argument requests and greeter sessions are rejected outright.
  char *legacy_app_request[] = {"broker", "app", "/usr/bin/true", NULL};
  CHECK(execute_request(3, legacy_app_request, &greeter_identity, getgid()) == 126);
  char *elevated_request[] = {"broker", "app-elevated", "", "/usr/bin/true", NULL};
  char *metadata_request[] = {"broker", "app", "", "/usr/bin/true", "APOLLO_APP_STATUS=TERMINATING", NULL};
  CHECK(application_request_is_safe(5, metadata_request));
  struct session_identity metadata_greeter = {0};
  strcpy(metadata_greeter.role, "greeter");
  CHECK(execute_request(5, metadata_request, &metadata_greeter, getgid()) == 126);
  metadata_request[1] = "app-wayland-hdr";
  CHECK(execute_request(5, metadata_request, &metadata_greeter, getgid()) == 126);
  metadata_request[1] = "app";
  metadata_request[4] = "LD_PRELOAD=unsafe";
  CHECK(!application_request_is_safe(5, metadata_request));
  metadata_request[1] = "app-elevated";
  metadata_request[4] = "APOLLO_APP_STATUS=TERMINATING";
  CHECK(!application_request_is_safe(5, metadata_request));
  CHECK(execute_request(4, elevated_request, &greeter_identity, getgid()) == 126);

  char resolved_directory[PATH_MAX] = {0};
  resolve_application_directory("/srv/games", "/usr/bin/true", resolved_directory,
                                sizeof(resolved_directory));
  CHECK(!strcmp(resolved_directory, "/srv/games"));
  resolve_application_directory("", "\"/opt/Game Folder/bin/game\" --flag", resolved_directory,
                                sizeof(resolved_directory));
  CHECK(!strcmp(resolved_directory, "/opt/Game Folder/bin"));
  resolve_application_directory("", "https://example.invalid/game", resolved_directory,
                                sizeof(resolved_directory));
  CHECK(!resolved_directory[0]);

  CHECK(artwork_request_is_safe("provider-steam-artwork:42", "provider-steam-artwork:", UINT32_MAX));
  CHECK(!artwork_request_is_safe("provider-steam-artwork:0", "provider-steam-artwork:", UINT32_MAX));
  CHECK(!artwork_request_is_safe("provider-steam-artwork:4294967296", "provider-steam-artwork:", UINT32_MAX));
  CHECK(!artwork_request_is_safe("provider-steam-artwork:42/../../etc/passwd", "provider-steam-artwork:", UINT32_MAX));
  CHECK(!artwork_request_is_safe("provider-lutris-artwork:42", "provider-steam-artwork:", UINT32_MAX));
  unsigned long number = 0;
  CHECK(!parse_number(NULL, 1, 10, &number));
  CHECK(!parse_number("", 1, 10, &number));
  CHECK(!parse_number("0", 1, 10, &number));
  CHECK(!parse_number("11", 1, 10, &number));
  CHECK(!parse_number("1x", 1, 10, &number));
  CHECK(!parse_number("+1", 0, 10, &number));
  CHECK(!parse_number("-0", 0, 10, &number));
  CHECK(!parse_number(" 1", 0, 10, &number));
  CHECK(!parse_number("1 ", 0, 10, &number));
  CHECK(!parse_number("184467440737095516160", 0, ULONG_MAX, &number));
  CHECK(parse_number("0", 0, 10, &number) && number == 0);
  CHECK(parse_number("10", 1, 10, &number) && number == 10);

  char *valid_steam_direct[] = {
    "vibepollo-session-broker", "steam-direct", "1182900",
    "mangohud-proton", "116000", "3", "1", "late", "0", "0", "1", "1", "0", "0", NULL
  };
  CHECK(steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[3] = "proton";
  valid_steam_direct[5] = "custom";
  valid_steam_direct[6] = "0";
  CHECK(steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[3] = "disabled";
  valid_steam_direct[4] = "0";
  valid_steam_direct[8] = "1";
  valid_steam_direct[9] = "1";
  CHECK(steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[9] = "2";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[9] = "0";
  valid_steam_direct[8] = "0";
  valid_steam_direct[10] = "0";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[11] = "0";
  valid_steam_direct[12] = "1";
  CHECK(steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[12] = "2";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[12] = "0";
  valid_steam_direct[10] = "1";
  CHECK(steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[11] = "2";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[11] = "0";
  valid_steam_direct[10] = "2";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[10] = "0";
  valid_steam_direct[3] = "proton";
  valid_steam_direct[4] = "116000";
  valid_steam_direct[6] = "1";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[6] = "0";
  valid_steam_direct[4] = "116.0";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[4] = "116000";
  valid_steam_direct[2] = "0";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[4] = "116000";
  valid_steam_direct[2] = "1182900";
  valid_steam_direct[12] = "0";
  valid_steam_direct[13] = "1";
  CHECK(!steam_direct_arguments_are_safe(14, valid_steam_direct));
  valid_steam_direct[12] = "1";
  CHECK(steam_direct_arguments_are_safe(14, valid_steam_direct));

  char *global_limiter[] = {
    "vibepollo-session-broker", "global-limiter", "proton", "59940", "custom", "0", "late", "sdr", "0", "1", NULL
  };
  CHECK(global_limiter_arguments_are_safe(10, global_limiter));
  CHECK(!global_limiter_arguments_are_safe(9, global_limiter));
  global_limiter[9] = "2";
  CHECK(!global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[9] = "0";
  CHECK(global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[7] = "sdr10";
  CHECK(global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[7] = "hdr";
  global_limiter[8] = "1";
  CHECK(global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[7] = "pq";
  CHECK(!global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[7] = "sdr";
  global_limiter[8] = "0";
  global_limiter[2] = "mangohud";
  global_limiter[6] = "early";
  CHECK(global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[3] = "59940;touch /tmp/untrusted";
  CHECK(!global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[3] = "0";
  CHECK(!global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[3] = "59940";
  global_limiter[4] = "/tmp/preset";
  CHECK(!global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[2] = "disabled";
  global_limiter[3] = "0";
  global_limiter[4] = "custom";
  global_limiter[6] = "late";
  global_limiter[9] = "2";
  CHECK(!global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[9] = "0";
  CHECK(global_limiter_arguments_are_safe(10, global_limiter));
  global_limiter[7] = "sdr10";
  CHECK(global_limiter_arguments_are_safe(10, global_limiter));

  CHECK(xauthority_mode_is_safe(0600));
  CHECK(xauthority_mode_is_safe(0400));
  CHECK(!xauthority_mode_is_safe(0620));
  CHECK(!xauthority_mode_is_safe(0602));
  CHECK(!xauthority_mode_is_safe(0644));

  struct session_identity xauthority_identity = {0};
  CHECK(snprintf(xauthority_identity.runtime, sizeof(xauthority_identity.runtime),
                 "/run/user/1000") > 0);
  CHECK(snprintf(xauthority_identity.xauthority, sizeof(xauthority_identity.xauthority),
                 "/run/user/1000/Xauthority") > 0);
  CHECK(xauthority_path_is_confined(&xauthority_identity));
  CHECK(snprintf(xauthority_identity.xauthority, sizeof(xauthority_identity.xauthority),
                 "/run/user/1000/../1001/Xauthority") > 0);
  CHECK(!xauthority_path_is_confined(&xauthority_identity));
  CHECK(!validate_xauthority(&xauthority_identity));
  CHECK(snprintf(xauthority_identity.xauthority, sizeof(xauthority_identity.xauthority),
                 "/run/user/1000/cache/..") > 0);
  CHECK(!xauthority_path_is_confined(&xauthority_identity));
  CHECK(!validate_xauthority(&xauthority_identity));

  CHECK(runtime_mode_is_safe(0700));
  CHECK(!runtime_mode_is_safe(0710));
  CHECK(!runtime_mode_is_safe(0770));
  CHECK(!runtime_mode_is_safe(0701));
  CHECK(!runtime_mode_is_safe(0600));

  char shell_word[PATH_MAX] = {0};
  char working_directory[PATH_MAX] = {0};
  CHECK(parse_first_shell_word("  /usr/bin/game --flag", shell_word, sizeof(shell_word)));
  CHECK(!strcmp(shell_word, "/usr/bin/game"));
  CHECK(parse_first_shell_word("'/opt/Game Folder'/bin/game --flag", shell_word, sizeof(shell_word)));
  CHECK(!strcmp(shell_word, "/opt/Game Folder/bin/game"));
  CHECK(parse_first_shell_word("/opt/Game\\ Folder/bin/game --flag", shell_word, sizeof(shell_word)));
  CHECK(!strcmp(shell_word, "/opt/Game Folder/bin/game"));
  CHECK(parse_first_shell_word("\"/opt/a\\q/bin/game\" --flag", shell_word, sizeof(shell_word)));
  CHECK(!strcmp(shell_word, "/opt/a\\q/bin/game"));
  CHECK(parse_first_shell_word("\"$HOME/bin/game\" --flag", shell_word, sizeof(shell_word)));
  CHECK(!strcmp(shell_word, "$HOME/bin/game"));
  CHECK(!parse_first_shell_word("'/opt/game", shell_word, sizeof(shell_word)));
  CHECK(!parse_first_shell_word("/opt/game\\", shell_word, sizeof(shell_word)));
  CHECK(!parse_first_shell_word("\"\" --flag", shell_word, sizeof(shell_word)));
  CHECK(!parse_first_shell_word("abcd", shell_word, 4));

  CHECK(executable_parent_directory("\"/opt/Game Folder/bin/game\" --flag",
                                    working_directory, sizeof(working_directory)));
  CHECK(!strcmp(working_directory, "/opt/Game Folder/bin"));
  CHECK(executable_parent_directory("systemd-run --version",
                                    working_directory, sizeof(working_directory)));
  CHECK(!strcmp(working_directory, "/usr/local/bin") ||
        !strcmp(working_directory, "/usr/bin") || !strcmp(working_directory, "/bin"));
  CHECK(!executable_parent_directory("https://example.invalid/game", working_directory,
                                     sizeof(working_directory)) && !working_directory[0]);
  CHECK(!executable_parent_directory("definitely-not-a-vibepollo-executable", working_directory,
                                     sizeof(working_directory)) && !working_directory[0]);
  CHECK(!executable_parent_directory("./relative-game", working_directory,
                                     sizeof(working_directory)) && !working_directory[0]);

  CHECK(wait_status_exit_code(0) == 0);
  CHECK(wait_status_exit_code(7 << 8) == 7);
  CHECK(wait_status_exit_code(SIGTERM) == 128 + SIGTERM);

  char command_output[32] = {0};
  char *const print_arguments[] = {"printf", "inactive\n", NULL};
  CHECK(run_command_bounded("/usr/bin/printf", print_arguments, 500,
                            command_output, sizeof(command_output)) == 0);
  CHECK(application_unit_name_is_safe("vibepollo-app-7-1.service"));
  CHECK(steam_launch_retry_is_safe(126, true, 0, 2));
  CHECK(!steam_launch_retry_is_safe(126, false, 0, 2));
  CHECK(!steam_launch_retry_is_safe(126, true, 1, 2));
  CHECK(!steam_launch_retry_is_safe(126, true, 0, 1));
  CHECK(!steam_launch_retry_is_safe(0, true, 0, 2));
  termination_signal = SIGTERM;
  CHECK(!steam_launch_retry_is_safe(126, true, 0, 2));
  termination_signal = 0;
  CHECK(application_unit_name_is_safe("vibepollo-app-7-1-2.service"));
  CHECK(!application_unit_name_is_safe("vibepollo-app-7.service"));
  CHECK(!application_unit_name_is_safe("vibepollo-app-7-1-x.service"));
  CHECK(!application_unit_name_is_safe("vibepollo-app-7-1.service.extra"));
  CHECK(!application_unit_name_is_safe("--all"));
  CHECK(application_cgroup_path_is_safe(
          "/user.slice/user-1000.slice/user@1000.service/app.slice/vibepollo-app-7-1.service"));
  CHECK(!application_cgroup_path_is_safe("/user.slice/../system.slice"));
  CHECK(!application_cgroup_path_is_safe("/user.slice//app.slice"));
  CHECK(unit_state_is_quiescent(
          "LoadState=not-found\nMainPID=0\nControlGroup=\n", "/sys/fs/cgroup"));
  CHECK(!unit_state_is_quiescent(
          "LoadState=not-found\nMainPID=1\nControlGroup=\n", "/sys/fs/cgroup"));
  CHECK(!unit_state_is_quiescent(
          "LoadState=loaded\nMainPID=0\nControlGroup=\n", "/sys/fs/cgroup"));
  CHECK(!stop_service_using("/usr/bin/true", "--user", "--all", 100));
  CHECK(!stop_service_using("/usr/bin/true", "--system", "--all", 100));
  CHECK(!stop_service_using("/usr/bin/true", "--global", "vibeshine-app-7-1.service", 100));
  CHECK(service_manager_is_valid("--user") && service_manager_is_valid("--system"));
  CHECK(!service_manager_is_valid("--global") && !service_manager_is_valid(NULL));
  CHECK(application_cgroup_path_is_safe("/system.slice/vibeshine-app-7-1.service"));

  char cgroup_root[] = "/tmp/vibepollo-broker-cgroup.XXXXXX";
  CHECK(mkdtemp(cgroup_root));
  char test_cgroup[PATH_MAX] = {0}, test_events[PATH_MAX] = {0};
  CHECK(snprintf(test_cgroup, sizeof(test_cgroup), "%s/test.service", cgroup_root) > 0);
  CHECK(!mkdir(test_cgroup, 0700));
  CHECK(snprintf(test_events, sizeof(test_events), "%s/cgroup.events", test_cgroup) > 0);
  int events_fd = open(test_events, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  CHECK(events_fd >= 0);
  static const char unpopulated_events[] = "populated 0\nfrozen 0\n";
  CHECK(write(events_fd, unpopulated_events, sizeof(unpopulated_events) - 1) ==
        (ssize_t) sizeof(unpopulated_events) - 1);
  close(events_fd);
  CHECK(unit_state_is_quiescent(
          "LoadState=loaded\nMainPID=0\nControlGroup=/test.service\n", cgroup_root));
  events_fd = open(test_events, O_WRONLY | O_TRUNC | O_CLOEXEC);
  CHECK(events_fd >= 0);
  static const char populated_events[] = "populated 1\nfrozen 0\n";
  CHECK(write(events_fd, populated_events, sizeof(populated_events) - 1) ==
        (ssize_t) sizeof(populated_events) - 1);
  close(events_fd);
  CHECK(!unit_state_is_quiescent(
          "LoadState=loaded\nMainPID=0\nControlGroup=/test.service\n", cgroup_root));
  CHECK(!unlink(test_events));
  CHECK(!rmdir(test_cgroup));
  CHECK(!rmdir(cgroup_root));

  int watchdog_pipe[2] = {-1, -1};
  CHECK(make_watchdog_pipe(watchdog_pipe));
  CHECK((fcntl(watchdog_pipe[0], F_GETFD) & FD_CLOEXEC) != 0);
  CHECK((fcntl(watchdog_pipe[1], F_GETFD) & FD_CLOEXEC) != 0);
  CHECK((fcntl(watchdog_pipe[0], F_GETFL) & O_ACCMODE) == O_RDONLY);
  CHECK((fcntl(watchdog_pipe[1], F_GETFL) & O_ACCMODE) == O_WRONLY);
  close(watchdog_pipe[0]);
  close(watchdog_pipe[1]);

  char *const sleep_arguments[] = {"sleep", "5", NULL};
  uint64_t bounded_started = monotonic_milliseconds();
  CHECK(bounded_started);
  CHECK(run_command_bounded("/usr/bin/sleep", sleep_arguments, 100, NULL, 0) ==
        BOUNDED_COMMAND_TIMEOUT);
  const uint64_t bounded_finished = monotonic_milliseconds();
  CHECK(bounded_finished >= bounded_started && bounded_finished - bounded_started < 1000);
  int reaped_status = 0;
  errno = 0;
  CHECK(waitpid(-1, &reaped_status, WNOHANG) < 0 && errno == ECHILD);

  int child_ready[2] = {-1, -1};
  CHECK(!pipe2(child_ready, O_CLOEXEC));
  const pid_t stubborn_child = fork();
  CHECK(stubborn_child >= 0);
  if (!stubborn_child) {
    close(child_ready[0]);
    struct sigaction ignore = {.sa_handler = SIG_IGN};
    if (sigemptyset(&ignore.sa_mask) || sigaction(SIGTERM, &ignore, NULL) ||
        write(child_ready[1], "x", 1) != 1) _exit(1);
    for (;;) pause();
  }
  close(child_ready[1]);
  char ready_byte = 0;
  CHECK(read(child_ready[0], &ready_byte, 1) == 1 && ready_byte == 'x');
  close(child_ready[0]);
  int stubborn_status = 0;
  bounded_started = monotonic_milliseconds();
  CHECK(terminate_and_reap_child(stubborn_child, SIGTERM, 50, &stubborn_status));
  CHECK(WIFSIGNALED(stubborn_status) && WTERMSIG(stubborn_status) == SIGKILL);
  CHECK(monotonic_milliseconds() - bounded_started < 1000);
  errno = 0;
  CHECK(waitpid(stubborn_child, &stubborn_status, WNOHANG) < 0 && errno == ECHILD);

  CHECK(valid_xdisplay(":0"));
  CHECK(valid_xdisplay(":12.3"));
  CHECK(!valid_xdisplay("0"));
  CHECK(!valid_xdisplay(":x"));
  CHECK(!valid_xdisplay(":0.bad"));

  const char *valid_display_arguments[] = {
    "output.Virtual-1.enable",
    "output.HDMI-A-1.disable",
    "output.DP-1.rotation.none",
    "output.DP-1.rotation.left",
    "output.DP-1.rotation.inverted",
    "output.DP-1.rotation.right",
    "output.DP-1.rotation.flipped",
    "output.DP-1.rotation.flipped90",
    "output.DP-1.rotation.flipped180",
    "output.DP-1.rotation.flipped270",
    "output.Virtual-2.mode.123",
    "output.Virtual-2.vrrpolicy.always",
    "output.Virtual-2.hdr.enable",
    "output.Virtual-2.hdr.disable",
    "output.Virtual-2.wcg.enable",
    "output.Virtual-2.wcg.disable",
    "output.DP-3.rotation.none",
    "output.DP-3.rotation.left",
    "output.DP-3.rotation.inverted",
    "output.DP-3.rotation.right",
    "output.DP-3.rotation.flipped",
    "output.DP-3.rotation.flipped90",
    "output.DP-3.rotation.flipped180",
    "output.DP-3.rotation.flipped270",
    "output.Virtual-2.scale.1.250000",
    "output.Virtual-2.position.-3840,0",
    "output.Virtual-2.priority.2",
    "output.HDMI-A-1.rotation.none",
    "output.HDMI-A-1.rotation.left",
    "output.HDMI-A-1.rotation.inverted",
    "output.HDMI-A-1.rotation.right",
    "output.HDMI-A-1.rotation.flipped",
    "output.HDMI-A-1.rotation.flipped90",
    "output.HDMI-A-1.rotation.flipped180",
    "output.HDMI-A-1.rotation.flipped270",
    "output.Virtual-2.addCustomMode.3840.2160.120000.reduced",
  };
  for (size_t index = 0; index < sizeof(valid_display_arguments) / sizeof(valid_display_arguments[0]); ++index) {
    CHECK(display_argument_is_safe(valid_display_arguments[index]));
  }

  const char *invalid_display_arguments[] = {
    "output.DP-1.wcg.enable",
    "output.Virtual-0.wcg.enable",
    "output.Virtual-2.wcg.toggle",
    "output.Virtual-2.wcg.enable.extra",
    "output.Virtual-1.enable;touch /tmp/x",
    "output.Virtual-1.scale.-1",
    "output.DP-1.rotation.foo",
    "output.DP-1.rotation.none;touch /tmp/x",
    "output.HDMI-A-1.rotation.90",
    "output.HDMI-A-1.rotation.flipped360",
    "output.HDMI-A-1.rotation.left.extra",
    "output.HDMI-A-1.rotation.none;touch /tmp/x",
    "output.HDMI-A-1.rotation.none\noutput.eDP-1.enable",
    "output.Virtual-1.mode../../bin/sh",
    "output.Virtual-1.addCustomMode.0.2160.120000.reduced",
    "output.Virtual-1.addCustomMode.3840.2160.0.reduced",
    "output.Virtual-1.position.0,0\noutput.Virtual-2.enable",
    "output.DP-3.rotation.foo",
    "output.DP-3.rotation.NONE",
    "output.DP-3.rotation.",
    "output.DP-3.rotation.none.extra",
    "output.DP-3.rotation.none;touch /tmp/x",
    "output.DP-3.rotation.none\noutput.Virtual-2.enable",
    "output.DP-3.rotation.none ",
    "--help",
  };
  for (size_t index = 0; index < sizeof(invalid_display_arguments) / sizeof(invalid_display_arguments[0]); ++index) {
    CHECK(!display_argument_is_safe(invalid_display_arguments[index]));
  }

  CHECK(sink_name_is_safe("alsa_output.pci-0000_01_00.1.hdmi-stereo@DEFAULT@"));
  CHECK(!sink_name_is_safe("sink name"));
  CHECK(!sink_name_is_safe("sink;command"));
  CHECK(!sink_name_is_safe(""));

  unsigned char mapping[8] = {0};
  char formatted_mapping[192] = {0};
  CHECK(parse_channel_mapping("0,1", 2, mapping));
  CHECK(mapping[0] == 0 && mapping[1] == 1);
  CHECK(format_channel_mapping(mapping, 2, "channel_map=", formatted_mapping, sizeof(formatted_mapping)));
  CHECK(!strcmp(formatted_mapping, "channel_map=front-left,front-right"));

  CHECK(parse_channel_mapping("1,0,2,3,5,4", 6, mapping));
  CHECK(format_channel_mapping(mapping, 6, "--channel-map=", formatted_mapping, sizeof(formatted_mapping)));
  CHECK(!strcmp(formatted_mapping,
                "--channel-map=front-right,front-left,front-center,lfe,rear-right,rear-left"));
  CHECK(parse_channel_mapping("0,0", 2, mapping));
  CHECK(format_channel_mapping(mapping, 2, "channel_map=", formatted_mapping, sizeof(formatted_mapping)));
  CHECK(!strcmp(formatted_mapping, "channel_map=front-left,front-left"));
  CHECK(!parse_channel_mapping(NULL, 2, mapping));
  CHECK(!parse_channel_mapping("0", 0, mapping));
  CHECK(!parse_channel_mapping("0,1,2,3,4,5,6,7,0", 9, mapping));
  CHECK(!parse_channel_mapping("", 2, mapping));
  CHECK(!parse_channel_mapping("0", 2, mapping));
  CHECK(!parse_channel_mapping("0,1,0", 2, mapping));
  CHECK(!parse_channel_mapping("0,,1", 2, mapping));
  CHECK(!parse_channel_mapping("0,", 2, mapping));
  CHECK(!parse_channel_mapping("-1,0", 2, mapping));
  CHECK(!parse_channel_mapping("0,2", 2, mapping));
  CHECK(!parse_channel_mapping("0,1,2,3,4,6", 6, mapping));
  CHECK(!parse_channel_mapping("0,1,2,3,4,5,6,8", 8, mapping));
  CHECK(!parse_channel_mapping("0,x", 2, mapping));
  CHECK(layout_channel_count("stereo") == 2);
  CHECK(layout_channel_count("surround51") == 6);
  CHECK(layout_channel_count("surround71") == 8);
  CHECK(layout_channel_count("unknown") == 0);
  CHECK(layout_channel_count(NULL) == 0);

  unsigned char request_packet[256] = {0};
  const char request_payload[] = "display-query";
  struct vibepollo_session_message request_header = {
    .magic = VIBEPOLLO_SESSION_PROTOCOL_MAGIC,
    .version = VIBEPOLLO_SESSION_PROTOCOL_VERSION,
    .type = VIBEPOLLO_SESSION_REQUEST,
    .payload_length = sizeof(request_payload),
    .argument_count = 1,
    .generation = 7,
  };
  memcpy(request_packet, &request_header, sizeof(request_header));
  memcpy(request_packet + sizeof(request_header), request_payload, sizeof(request_payload));
  struct decoded_request decoded = {0};
  const size_t request_length = sizeof(request_header) + sizeof(request_payload);
  CHECK(decode_request(request_packet, request_length, &decoded));
  CHECK(decoded.argc == 2 && !strcmp(decoded.argv[1], "display-query") && !decoded.argv[2]);
  CHECK(decoded.header.generation == 7);

  struct vibepollo_session_message *mutable_header =
    (struct vibepollo_session_message *) request_packet;
#define REJECT_HEADER(field, value) do { \
  const __typeof__(mutable_header->field) saved = mutable_header->field; \
  mutable_header->field = (value); \
  CHECK(!decode_request(request_packet, request_length, &decoded)); \
  mutable_header->field = saved; \
} while (0)
  REJECT_HEADER(magic, 0);
  REJECT_HEADER(version, VIBEPOLLO_SESSION_PROTOCOL_VERSION + 1);
  REJECT_HEADER(type, VIBEPOLLO_SESSION_STDOUT);
  REJECT_HEADER(status, 1);
  REJECT_HEADER(reserved, 1);
  REJECT_HEADER(generation, 0);
  REJECT_HEADER(argument_count, 0);
  REJECT_HEADER(argument_count, VIBEPOLLO_SESSION_PROTOCOL_MAX_ARGUMENTS + 1);
  REJECT_HEADER(payload_length, sizeof(request_payload) - 1);
#undef REJECT_HEADER
  request_packet[request_length - 1] = 'x';
  CHECK(!decode_request(request_packet, request_length, &decoded));
  request_packet[request_length - 1] = 0;
  request_packet[sizeof(request_header) + 1] = '\n';
  CHECK(!decode_request(request_packet, request_length, &decoded));
  request_packet[sizeof(request_header) + 1] = 'i';
  CHECK(!decode_request(request_packet, request_length + 1, &decoded));

  int peers[2] = {-1, -1};
  CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, peers));
  CHECK(peer_is_authorized(peers[0], getuid(), getgid()));
  CHECK(!peer_is_authorized(peers[0], getuid() ? 0 : 1, getgid()));
  CHECK(!peer_is_authorized(peers[0], getuid(), getgid() ? 0 : 1));
  CHECK(send(peers[1], request_packet, request_length, MSG_NOSIGNAL) ==
        (ssize_t) request_length);
  unsigned char received_request[256] = {0};
  CHECK(receive_request(peers[0], received_request, sizeof(received_request)) ==
        (ssize_t) request_length);
  CHECK(decode_request(received_request, request_length, &decoded));
  CHECK(decoded.header.generation == 7 && !strcmp(decoded.argv[1], "display-query"));
  const char output_payload[] = "bounded output";
  CHECK(send_frame(peers[0], VIBEPOLLO_SESSION_STDOUT, 7, 0,
                   output_payload, sizeof(output_payload) - 1));
  unsigned char response_packet[256] = {0};
  const ssize_t response_length = recv(peers[1], response_packet, sizeof(response_packet), 0);
  CHECK(response_length == (ssize_t) (sizeof(struct vibepollo_session_message) +
                                      sizeof(output_payload) - 1));
  struct vibepollo_session_message response_header = {0};
  memcpy(&response_header, response_packet, sizeof(response_header));
  CHECK(response_header.magic == VIBEPOLLO_SESSION_PROTOCOL_MAGIC);
  CHECK(response_header.version == VIBEPOLLO_SESSION_PROTOCOL_VERSION);
  CHECK(response_header.type == VIBEPOLLO_SESSION_STDOUT);
  CHECK(response_header.payload_length == sizeof(output_payload) - 1);
  CHECK(response_header.generation == 7 && response_header.status == 0);
  CHECK(!memcmp(response_packet + sizeof(response_header), output_payload,
                sizeof(output_payload) - 1));
  CHECK(!send_frame(peers[0], VIBEPOLLO_SESSION_STDOUT, 7, 0, output_payload,
                    VIBEPOLLO_SESSION_PROTOCOL_OUTPUT_CHUNK + 1));
  close(peers[0]);
  close(peers[1]);

  puts("PASS: session broker protocol, peer credentials, and semantic policy");
  return 0;
}
