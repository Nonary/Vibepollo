#define _GNU_SOURCE

#undef NDEBUG
#include <assert.h>
#include <sys/socket.h>
#include <syslog.h>

static ssize_t receive_fixture(int fd, struct msghdr *message, int flags);
static void log_fixture(int priority, const char *message, ...);

#define main session_exec_entrypoint
#define recvmsg receive_fixture
#define syslog log_fixture
#include "../../../../packaging/linux/vibepollo-session-exec.c"
#undef syslog
#undef recvmsg
#undef main

static unsigned warnings;
static struct vibepollo_session_message reply;

static ssize_t receive_fixture(int fd, struct msghdr *message, int flags) {
  assert(fd == 42 && flags == 0 && message->msg_iovlen == 1);
  assert(message->msg_iov->iov_len >= sizeof(reply));
  memcpy(message->msg_iov->iov_base, &reply, sizeof(reply));
  return sizeof(reply);
}

static void log_fixture(int priority, const char *message, ...) {
  assert(priority == LOG_WARNING);
  assert(strstr(message, "broker operation"));
  ++warnings;
}

static void check_status(const char *operation, int status, unsigned expected_warnings) {
  request_operation = operation;
  reply = (struct vibepollo_session_message) {
    .magic = VIBEPOLLO_SESSION_PROTOCOL_MAGIC,
    .version = VIBEPOLLO_SESSION_PROTOCOL_VERSION,
    .type = VIBEPOLLO_SESSION_EXIT,
    .generation = 7,
    .status = status,
  };
  warnings = 0;
  assert(relay_responses(42, 7) == status);
  assert(warnings == expected_warnings);
}

int main(int argc, char **argv) {
  const char *test = argc == 2 ? argv[1] : "all";
  if (!strcmp(test, "keep") || !strcmp(test, "all")) {
    check_status("touch-map", 4, 0);
    check_status("touch-map", 4, 0);
  }
  if (!strcmp(test, "success") || !strcmp(test, "all")) {
    check_status("touch-map", 0, 0);
    check_status("touch-map", 5, 0);
  }
  if (!strcmp(test, "failure") || !strcmp(test, "all")) {
    check_status("touch-map", 1, 1);
    check_status("app", 4, 1);
    check_status("app", 5, 1);
  }
  printf("Session-exec touch-map relay assertions passed (%s)\n", test);
  return 0;
}
