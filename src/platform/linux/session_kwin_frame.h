#pragma once

#include "kwin_capture_relay.h"
#include "packaging/linux/vibepollo-session-protocol.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <memory>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace platf::session_kwin_capture {
  enum class control_e { current, pending, revoked };

  inline control_e read_control(int control, std::uint64_t epoch) {
    // A terminal broker packet or hangup revokes the capture even if
    // pixels from that session are still waiting in the frame socket.
    alignas(vibepollo_session_message) std::array<char, sizeof(vibepollo_session_message) + VIBEPOLLO_SESSION_PROTOCOL_OUTPUT_CHUNK> buf;
    for (int i = 0; i < 8; ++i) {
      iovec data {buf.data(), buf.size()};
      msghdr msg {};
      msg.msg_iov = &data;
      msg.msg_iovlen = 1;
      const auto n = recvmsg(control, &msg, MSG_DONTWAIT | MSG_TRUNC);
      if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? control_e::current : control_e::revoked;
      if ((msg.msg_flags & MSG_CTRUNC) || n < static_cast<ssize_t>(sizeof(vibepollo_session_message)) || static_cast<std::size_t>(n) > buf.size()) return control_e::revoked;
      vibepollo_session_message header {};
      std::memcpy(&header, buf.data(), sizeof(header));
      if (header.magic != VIBEPOLLO_SESSION_PROTOCOL_MAGIC || header.version != VIBEPOLLO_SESSION_PROTOCOL_VERSION ||
          header.generation != epoch || header.type != VIBEPOLLO_SESSION_STDERR || header.reserved || header.argument_count ||
          header.payload_length != static_cast<std::size_t>(n) - sizeof(header)) return control_e::revoked;
    }
    return control_e::pending;
  }

  // The worker runs as the session user. Validate all metadata, ancillary fds
  // and immutability before mapping any pixel memory in the machine host.
  inline std::shared_ptr<std::uint8_t> receive_frame(int channel, std::uint64_t sequence, unsigned width, unsigned height) {
    kwin_capture_relay::frame_t packet {};
    alignas(cmsghdr) unsigned char ancillary[CMSG_SPACE(4 * sizeof(int))] {};
    iovec iov {&packet, sizeof(packet)};
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ancillary;
    msg.msg_controllen = sizeof(ancillary);
    const auto bytes = recvmsg(channel, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (bytes < 0) return {};
    int image_fd = -1;
    bool valid = bytes == sizeof(packet) && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
    for (auto *header = CMSG_FIRSTHDR(&msg); header; header = CMSG_NXTHDR(&msg, header)) {
      if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS || header->cmsg_len < CMSG_LEN(0)) {
        valid = false;
        continue;
      }
      const auto payload = header->cmsg_len - CMSG_LEN(0);
      if (payload != sizeof(int) || image_fd >= 0) valid = false;
      for (std::size_t offset = 0; offset + sizeof(int) <= payload; offset += sizeof(int)) {
        int fd;
        std::memcpy(&fd, CMSG_DATA(header) + offset, sizeof(fd));
        if (image_fd < 0) image_fd = fd;
        else close(fd);
      }
    }
    if (image_fd < 0) return {};
    struct stat info {};
    constexpr int seals_needed = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    const int seals = fcntl(image_fd, F_GET_SEALS);
    valid = valid && vibepollo_session_capture_mode_valid(width, height, 1) &&
      packet.magic == kwin_capture_relay::magic && packet.version == kwin_capture_relay::version && !packet.reserved &&
      sequence != 0 && packet.sequence == sequence && packet.width == width && packet.height == height &&
      packet.stride == width * 4 && (packet.fourcc == DRM_FORMAT_ARGB8888 || packet.fourcc == DRM_FORMAT_XRGB8888) &&
      seals >= 0 && (seals & seals_needed) == seals_needed && !fstat(image_fd, &info) && S_ISREG(info.st_mode);
    const auto length = static_cast<std::size_t>(packet.stride) * height;
    void *mapped = MAP_FAILED;
    if (valid && info.st_size >= 0 && static_cast<std::uint64_t>(info.st_size) == length) {
      mapped = mmap(nullptr, length, PROT_READ, MAP_SHARED, image_fd, 0);
    }
    close(image_fd);
    if (mapped == MAP_FAILED) return {};
    std::shared_ptr<std::uint8_t> image(static_cast<std::uint8_t *>(mapped), [length](std::uint8_t *data) { munmap(data, length); });
    iovec acknowledgement {&sequence, sizeof(sequence)};
    msghdr reply {};
    reply.msg_iov = &acknowledgement;
    reply.msg_iovlen = 1;
    if (sendmsg(channel, &reply, MSG_NOSIGNAL | MSG_DONTWAIT) != sizeof(sequence)) return {};
    return image;
  }
}
