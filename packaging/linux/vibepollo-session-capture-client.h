#ifndef VIBEPOLLO_SESSION_CAPTURE_CLIENT_H
#define VIBEPOLLO_SESSION_CAPTURE_CLIENT_H

#include "vibepollo-session-protocol.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static inline int64_t vibepollo_capture_clock_ms(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return -1;
  return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static inline int vibepollo_capture_wait_fd(int fd, short events, int64_t deadline) {
  struct pollfd watch = {fd, events, 0};
  for (;;) {
    int64_t now = vibepollo_capture_clock_ms();
    if (now < 0) return -1;
    if (now >= deadline) { errno = ETIMEDOUT; return -1; }
    int64_t remaining = deadline - now;
    int result = poll(&watch, 1, remaining > INT_MAX ? INT_MAX : (int)remaining);
    if (result > 0) {
      if (watch.revents & events) return 0;
      errno = ECONNRESET;
      return -1;
    }
    if (result < 0 && errno != EINTR) return -1;
  }
}

/* A fixed ACK carrying only the private endpoint created by the broker.
 * Close every fd delivered on malformed or truncated messages. */
static inline int vibepollo_receive_capture_channel(int control_fd, uint64_t generation) {
  struct vibepollo_session_message header;
  union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(4 * sizeof(int))]; } ancillary;
  struct iovec iov = {&header, sizeof(header)};
  struct msghdr message;
  memset(&message, 0, sizeof(message));
  message.msg_iov = &iov;
  message.msg_iovlen = 1;
  message.msg_control = ancillary.bytes;
  message.msg_controllen = sizeof(ancillary.bytes);
  ssize_t n = recvmsg(control_fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
  if (n < 0) return -1;
  int fd = -1;
  int count = 0;
  bool valid = n == sizeof(header) && !(message.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
  for (struct cmsghdr *c = CMSG_FIRSTHDR(&message); c != NULL; c = CMSG_NXTHDR(&message, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) {
      valid = false;
      continue;
    }
    size_t bytes = c->cmsg_len - CMSG_LEN(0);
    for (size_t i = 0; i + sizeof(fd) <= bytes; i += sizeof(fd)) {
      int next;
      memcpy(&next, CMSG_DATA(c) + i, sizeof(next));
      if (count++ == 0) fd = next;
      else close(next);
    }
    if (bytes != sizeof(fd)) valid = false;
  }
  int socket_type = 0, domain = 0;
  socklen_t size = sizeof(socket_type);
  if (valid && count == 1 && header.magic == VIBEPOLLO_SESSION_PROTOCOL_MAGIC &&
      header.version == VIBEPOLLO_SESSION_PROTOCOL_VERSION &&
      header.type == VIBEPOLLO_SESSION_CAPTURE_CHANNEL && header.generation == generation &&
      !header.payload_length && !header.argument_count && !header.status && !header.reserved &&
      !getsockopt(fd, SOL_SOCKET, SO_TYPE, &socket_type, &size) && socket_type == SOCK_SEQPACKET &&
      !getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size) && domain == AF_UNIX) return fd;
  if (fd >= 0) close(fd);
  errno = n == 0 ? ECONNRESET : EPROTO;
  return -1;
}

/* The caller holds both nonblocking, close-on-exec descriptors for the whole
 * capture. Closing the control fd cancels the session-owned capture worker. */
static inline int vibepollo_open_kwin_capture(uint64_t generation, const char *connector,
                                              unsigned width, unsigned height, unsigned fps,
                                              unsigned timeout_ms, int *control_fd, int *frame_fd) {
  if (!control_fd || !frame_fd || control_fd == frame_fd) { errno = EINVAL; return -1; }
  *control_fd = *frame_fd = -1;
  if (!generation || !connector || strnlen(connector, 20) >= 20 || !timeout_ms ||
      !vibepollo_session_capture_mode_valid(width, height, fps)) { errno = EINVAL; return -1; }
  char args[96];
  int length = snprintf(args, sizeof(args), "kwin-capture%c%s%c%u%c%u%c%u", 0, connector, 0, width, 0, height, 0, fps);
  if (length < 0 || length >= (int)sizeof(args)) { errno = EINVAL; return -1; }
  struct vibepollo_session_message header = {
    VIBEPOLLO_SESSION_PROTOCOL_MAGIC, VIBEPOLLO_SESSION_PROTOCOL_VERSION, VIBEPOLLO_SESSION_REQUEST,
    (uint32_t)length + 1, 5, generation, 0, 0
  };
  struct iovec vectors[2] = {{&header, sizeof(header)}, {args, header.payload_length}};
  struct msghdr message;
  memset(&message, 0, sizeof(message));
  message.msg_iov = vectors;
  message.msg_iovlen = 2;
  struct sockaddr_un address;
  memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  memcpy(address.sun_path, VIBEPOLLO_SESSION_BROKER_SOCKET, sizeof(VIBEPOLLO_SESSION_BROKER_SOCKET));
  int64_t start = vibepollo_capture_clock_ms();
  if (start < 0) return -1;
  int64_t deadline = start + timeout_ms;
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -1;
  struct ucred peer;
  socklen_t peer_size = sizeof(peer);
  int endpoint = -1;
  int error = 0;
  socklen_t error_size = sizeof(error);
  if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0 &&
      (errno != EINPROGRESS || vibepollo_capture_wait_fd(fd, POLLOUT, deadline) < 0)) goto fail;
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_size) < 0) goto fail;
  if (error) { errno = error; goto fail; }
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) < 0) goto fail;
  if (peer_size != sizeof(peer) || peer.pid <= 0 || peer.uid || peer.gid) { errno = EPERM; goto fail; }
  for (;;) {
    if (vibepollo_capture_wait_fd(fd, POLLOUT, deadline) < 0) goto fail;
    ssize_t n = sendmsg(fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n == (ssize_t)(sizeof(header) + header.payload_length)) break;
    if (n >= 0) { errno = EIO; goto fail; }
    if (errno != EINTR && errno != EAGAIN) goto fail;
  }
  do {
    if (vibepollo_capture_wait_fd(fd, POLLIN, deadline) < 0) goto fail;
    endpoint = vibepollo_receive_capture_channel(fd, generation);
  } while (endpoint < 0 && (errno == EINTR || errno == EAGAIN));
  if (endpoint < 0) goto fail;
  *control_fd = fd;
  *frame_fd = endpoint;
  return 0;
fail:
  error = errno;
  close(fd);
  errno = error;
  return -1;
}
#endif
