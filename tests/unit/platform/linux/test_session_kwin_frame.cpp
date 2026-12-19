#include "../../../tests_common.h"
#include "src/platform/linux/session_kwin_frame.h"
#include "src/platform/linux/session_kwin_connector.h"
#include <filesystem>
#include <vector>

namespace {
  using namespace platf;
  class SessionKwinFrame : public testing::Test {
  protected:
    int channel[2] {-1, -1};
    int fd = -1;
    kwin_capture_relay::frame_t packet {kwin_capture_relay::magic, kwin_capture_relay::version, 0, 1, 64, 64, 256, DRM_FORMAT_XRGB8888};
    void SetUp() override {
      ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, channel), 0);
      fd = memfd_create("capture-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
      ASSERT_GE(fd, 0);
      ASSERT_EQ(ftruncate(fd, packet.stride * packet.height), 0);
    }
    void TearDown() override {
      if (fd >= 0) close(fd);
      for (int socket : channel) if (socket >= 0) close(socket);
    }
    void seal() {
      ASSERT_EQ(fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW), 0);
    }
    void send_packet(unsigned descriptors = 1) {
      ASSERT_LE(descriptors, 8U);
      alignas(cmsghdr) unsigned char control[CMSG_SPACE(8 * sizeof(int))] {};
      iovec entry {&packet, sizeof(packet)};
      msghdr msg {};
      msg.msg_iov = &entry;
      msg.msg_iovlen = 1;
      if (descriptors) {
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(descriptors * sizeof(int));
        cmsghdr *header = CMSG_FIRSTHDR(&msg);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(descriptors * sizeof(int));
        for (unsigned i = 0; i < descriptors; ++i) std::memcpy(CMSG_DATA(header) + i * sizeof(int), &fd, sizeof(int));
      }
      ASSERT_EQ(sendmsg(channel[0], &msg, MSG_NOSIGNAL), sizeof(packet));
    }
    std::shared_ptr<std::uint8_t> read() {
      return session_kwin_capture::receive_frame(channel[1], 1, 64, 64);
    }
  };

  TEST_F(SessionKwinFrame, AcceptedImmutableFrameRetainsPixelsAfterAcknowledgement) {
    std::uint8_t marker = 109;
    ASSERT_EQ(pwrite(fd, &marker, sizeof(marker), 0), 1);
    seal();
    send_packet();
    auto frame = read();
    ASSERT_TRUE(frame);
    std::uint64_t seq = 0;
    ASSERT_EQ(::read(channel[0], &seq, sizeof(seq)), sizeof(seq));
    ASSERT_EQ(seq, 1);
    close(fd);
    fd = -1;
    EXPECT_EQ(*frame, marker);
  }

  TEST_F(SessionKwinFrame, RefusesMutableOrWrongSizedMemory) {
    send_packet();
    EXPECT_FALSE(read());
    ASSERT_EQ(ftruncate(fd, 8), 0);
    seal();
    send_packet();
    EXPECT_FALSE(read());
  }

  TEST_F(SessionKwinFrame, RejectsReplayedSequenceWrongGeometryAndHdrPixels) {
    seal();
    ++packet.sequence;
    send_packet();
    EXPECT_FALSE(read());
    --packet.sequence;
    ++packet.height;
    send_packet();
    EXPECT_FALSE(read());
    --packet.height;
    packet.fourcc = DRM_FORMAT_ABGR2101010;
    send_packet();
    EXPECT_FALSE(read());
    std::uint64_t seq;
    EXPECT_EQ(::read(channel[0], &seq, sizeof(seq)), -1);
    EXPECT_EQ(errno, EAGAIN);
  }

  TEST_F(SessionKwinFrame, ClosesUnexpectedAndTruncatedDescriptorLists) {
    seal();
    auto count = [] { return std::distance(std::filesystem::directory_iterator("/proc/self/fd"), std::filesystem::directory_iterator()); };
    const auto before = count();
    for (const auto descriptors : {0U, 2U, 8U}) {
      send_packet(descriptors);
      EXPECT_FALSE(read());
      EXPECT_EQ(before, count());
    }
  }

  TEST_F(SessionKwinFrame, DiagnosticBacklogPreservesTheSessionUntilRevocation) {
    using session_kwin_capture::control_e;
    vibepollo_session_message message {};
    message.magic = VIBEPOLLO_SESSION_PROTOCOL_MAGIC;
    message.version = VIBEPOLLO_SESSION_PROTOCOL_VERSION;
    message.type = VIBEPOLLO_SESSION_STDERR;
    message.generation = 23;
    for (int i = 0; i < 17; ++i) ASSERT_EQ(::write(channel[0], &message, sizeof(message)), sizeof(message));
    EXPECT_EQ(session_kwin_capture::read_control(channel[1], 23), control_e::pending);
    EXPECT_EQ(session_kwin_capture::read_control(channel[1], 23), control_e::pending);
    EXPECT_EQ(session_kwin_capture::read_control(channel[1], 23), control_e::current);
    for (int i = 0; i < 9; ++i) ASSERT_EQ(::write(channel[0], &message, sizeof(message)), sizeof(message));
    message.type = VIBEPOLLO_SESSION_EXIT;
    ASSERT_EQ(::write(channel[0], &message, sizeof(message)), sizeof(message));
    EXPECT_EQ(session_kwin_capture::read_control(channel[1], 23), control_e::pending);
    EXPECT_EQ(session_kwin_capture::read_control(channel[1], 23), control_e::revoked);
    message.type = VIBEPOLLO_SESSION_STDERR;
    ASSERT_EQ(::write(channel[0], &message, sizeof(message)), sizeof(message));
    EXPECT_EQ(session_kwin_capture::read_control(channel[1], 24), control_e::revoked);
    close(channel[0]);
    channel[0] = -1;
    EXPECT_EQ(session_kwin_capture::read_control(channel[1], 23), control_e::revoked);
  }

  TEST(SessionKwinConnector, RequiresUniqueManagedKernelOutput) {
    namespace fs = std::filesystem;
    char temporary[] = "/tmp/vibepollo-kwin-identity-XXXXXX";
    ASSERT_NE(mkdtemp(temporary), nullptr);
    const fs::path root {temporary};
    const auto cleanup = std::shared_ptr<void>(nullptr, [&](void *) { fs::remove_all(root); });
    const auto drm = root / "class/drm";
    const auto managed = root / "devices/faux/vibeshine/drm/card7/card7-Virtual-2";
    const auto foreign = root / "devices/pci/drm/card1/card1-Virtual-2";
    fs::create_directories(drm);
    fs::create_directories(managed);
    fs::create_directories(foreign);
    EXPECT_FALSE(session_kwin_capture::unique_managed_connector("Virtual-2", root));
    fs::create_directory_symlink(foreign, drm / foreign.filename());
    EXPECT_FALSE(session_kwin_capture::unique_managed_connector("Virtual-2", root));
    fs::create_directory_symlink(managed, drm / managed.filename());
    EXPECT_FALSE(session_kwin_capture::unique_managed_connector("Virtual-2", root));
    fs::remove(drm / foreign.filename());
    EXPECT_EQ(session_kwin_capture::unique_managed_connector("Virtual-2", root), managed);
    fs::remove(drm / managed.filename());
    fs::create_directory_symlink(foreign, drm / managed.filename());
    EXPECT_FALSE(session_kwin_capture::unique_managed_connector("Virtual-2", root));
  }
}
