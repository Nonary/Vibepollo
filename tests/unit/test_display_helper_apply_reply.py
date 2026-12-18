"""Exercise display helper APPLY replies with a fake desktop and fake overlapped I/O."""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
LEGACY = (ROOT / "tools/display_settings_helper.cpp").read_text(encoding="utf-8")
PIPES = (ROOT / "src/platform/windows/ipc/pipes.cpp").read_text(encoding="utf-8")


def section(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def legacy_program():
    # Retain the real command/reply handler, the post-mutation path and its
    # adjuncts. Replace JSON, controller, clock and desktop notifications.
    worker = ""
    field = ""
    if "class ShellRefreshWorker" in LEGACY:
        worker = section(LEGACY, "  class ShellRefreshWorker", "  // Simple framed protocol")
        field = "ShellRefreshWorker shell_refresh;"
    apply = section(LEGACY, "  bool handle_apply(", "  void handle_revert(")
    signature = apply[:apply.index("{") + 1]
    apply = signature + """
      (void) payload;
      const auto cfg = *state.last_cfg;
      const auto apply_deadline = TestClock::now() + 5s;
      const bool sunshine_topology = false;
      const bool wa_hdr_toggle = true;
      const std::optional<std::string> requested_virtual_layout = "exclusive";
      std::vector<std::pair<std::string, display_device::Point>> monitor_position_overrides;
      std::vector<std::pair<std::string, std::pair<unsigned int, unsigned int>>> refresh_rate_overrides;
      if (true) {
    """ + apply[apply.index("      if (!state.controller.apply(cfg, sunshine_topology))"):]
    adjuncts = section(LEGACY, "    bool run_initial_apply_adjuncts(", "\n  };")
    reapply_start = re.search(r"^    (?:bool|void) best_effort_apply_last_cfg\(\) \{", LEGACY, re.MULTILINE)
    reapply = section(LEGACY, reapply_start.group(), "    bool verify_last_configuration_sticky")
    handler = section(LEGACY, "  void handle_frame(", "  void attempt_revert_after_disconnect(")
    program = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <latch>
#include <optional>
#include <sstream>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
#define BOOST_LOG(level) std::ostringstream()
namespace display_device {
  struct Point { int m_x, m_y; };
  struct DisplaySettingsSnapshot {};
  struct Configuration { std::string m_device_id; };
}
struct TestClock : std::chrono::steady_clock {
  static inline thread_local time_point current {};
  static time_point now() { return current; }
};

thread_local bool command_thread = false;
int apply_attempts = 0;
bool is_retry = false;
bool stable = true;
bool hdr_restored = false;
std::atomic<int> reply {-1};
std::vector<int> refresh_replies;
std::vector<int> refresh_topologies;
std::atomic<int> topology {1};
std::latch first_refresh {1};
std::latch release_refresh {1};
bool block_first_refresh = false;

void refresh_shell_after_display_change() {
  if (command_thread) {
    // Consume the budget only on the retry for the retry test.
    if (stable && (!is_retry || apply_attempts == 2)) TestClock::current += 6s;
    return;
  }
  refresh_replies.push_back(reply.load());
  refresh_topologies.push_back(topology.load());
  if (block_first_refresh && refresh_topologies.size() == 1) {
    first_refresh.count_down();
    release_refresh.wait();
  }
}

struct Controller {
  bool apply(const display_device::Configuration &, bool = false) { ++apply_attempts; return true; }
  bool blank_hdr_states(std::chrono::milliseconds, auto) { hdr_restored = true; return true; }
  bool can_reposition_device(const std::string &) { return true; }
  struct Resolution { unsigned m_width, m_height; };
  std::optional<Resolution> get_display_resolution(const std::string &) { return {}; }
  bool set_display_origin(const std::string &, display_device::Point) { return true; }
  bool set_device_refresh_rate(const std::string &, unsigned, unsigned) { return true; }
};
''' + worker + '''
struct ServiceState {
  ''' + field + r'''
  Controller controller;
  std::optional<display_device::Configuration> last_cfg {{"virtual"}};
  std::atomic<bool> retry_apply_on_topology {true};
  static constexpr auto kVerificationSettleDelay = 50ms;
  auto effective_last_cfg() { return last_cfg; }
  uint64_t current_connection_epoch() { return 1; }
  bool is_connection_epoch_current(uint64_t epoch) { return epoch == 1; }
  bool read_stable_snapshot(display_device::DisplaySettingsSnapshot &, auto, auto, auto) { return true; }
  bool wait_with_stop(std::stop_token, auto) { return true; }
  bool verify_last_configuration_sticky(std::chrono::milliseconds delay) {
    assert(hdr_restored);
    TestClock::current += delay;
    return stable && (!is_retry || apply_attempts == 2);
  }
''' + adjuncts + reapply + r'''
};

namespace platf::dxgi { struct AsyncNamedPipe {}; }
enum class MsgType { Apply, ApplyResult, Revert, Stop };
void send_framed_content(platf::dxgi::AsyncNamedPipe &, MsgType type, std::span<const uint8_t> payload) {
  assert(type == MsgType::ApplyResult);
  reply.store(payload.front());
}
void handle_revert(ServiceState &, std::atomic<bool> &, std::span<const uint8_t>) {}
void handle_misc(ServiceState &, platf::dxgi::AsyncNamedPipe &, MsgType, std::span<const uint8_t>, uint64_t) {}
''' + apply + handler + r'''
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view scenario = argv[1];
#ifdef HAS_WORKER
  if (scenario == "restore") {
    block_first_refresh = true;
    {
      ShellRefreshWorker worker;
      worker.request();
      first_refresh.wait();
      topology.store(2);
      worker.request();
      worker.request();
      release_refresh.count_down();
    }
    assert((refresh_topologies == std::vector<int> {1, 2}));
    return 0;
  }
#endif
  command_thread = true;
  is_retry = scenario == "retry";
  stable = scenario != "unstable";
  {
    ServiceState state;
    platf::dxgi::AsyncNamedPipe pipe;
    std::atomic<bool> running {true};
    handle_frame(state, pipe, MsgType::Apply, {}, running, 1);
    assert(reply == (stable ? 1 : 0));
    assert(hdr_restored);
    assert(apply_attempts == (scenario == "initial" ? 1 : 2));
    assert(TestClock::now() < TestClock::time_point {} + 5s);
  }
  assert(refresh_replies == std::vector<int> {stable ? 1 : 0});
}
'''
    if worker:
        program = "#define HAS_WORKER\n" + program
    return program.replace("std::chrono::steady_clock::", "TestClock::")


def pipe_program():
    pending = section(PIPES, "  PipeResult WinPipe::handle_pending_receive_operation(", "  void WinPipe::disconnect(")
    framing = section(PIPES, "  bool FramedPipe::try_decode_one_frame(", "  PipeResult FramedPipe::receive_latest(")
    return r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <span>
#include <string_view>
#include <vector>

namespace platf::dxgi {
#define BOOST_LOG(level) std::ostringstream()
using DWORD = unsigned long;
constexpr bool FALSE = false, TRUE = true;
constexpr DWORD WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 258, ERROR_OPERATION_ABORTED = 995,
                ERROR_BROKEN_PIPE = 109, ERROR_PIPE_NOT_CONNECTED = 233, ERROR_NO_DATA = 232;
enum class PipeResult { Success, Timeout, Disconnected, BrokenPipe, Error };

DWORD completion_error = 0;
DWORD wait_result = WAIT_TIMEOUT;
int cancellations = 0;
int completions = 0;
constexpr std::array<uint8_t, 14> wire {10, 0, 0, 0, 6, 1, 42, 0, 0, 0, 0, 0, 0, 0};
struct io_context {
  std::span<uint8_t> dst;
  auto event() { return this; }
  auto get() { return this; }
};
DWORD WaitForSingleObject(io_context *, int) { return wait_result; }
bool CancelIoEx(int *, io_context *) {
  ++cancellations;
  return completion_error == ERROR_OPERATION_ABORTED;
}
DWORD GetLastError() { return completion_error; }
bool GetOverlappedResult(int *, io_context *ctx, DWORD *count, bool wait) {
  ++completions;
  assert(wait == (wait_result == WAIT_TIMEOUT));
  if (completion_error != 0) return false;
  std::ranges::copy(wire, ctx->dst.begin());
  *count = wire.size();
  return true;
}
struct WinPipe {
  std::atomic<bool> _connected {true};
  struct { int *get() { return nullptr; } } _pipe;
  PipeResult handle_pending_receive_operation(io_context &, int, std::span<uint8_t>, size_t &);
  PipeResult receive(std::span<uint8_t> dst, size_t &count, int timeout) {
    io_context ctx {dst};
    count = 0;
    return handle_pending_receive_operation(ctx, timeout, dst, count);
  }
};
struct FramedPipe {
  WinPipe *_inner;
  std::vector<uint8_t> _rxbuf;
  bool try_decode_one_frame(std::span<uint8_t>, size_t &);
  PipeResult receive(std::span<uint8_t>, size_t &, int);
};
''' + pending + framing + r'''
}

int main(int argc, char **argv) {
  using namespace platf::dxgi;
  assert(argc == 2);
  const std::string_view scenario = argv[1];
  if (scenario == "signaled") wait_result = WAIT_OBJECT_0;
  if (scenario == "cancelled") completion_error = ERROR_OPERATION_ABORTED;
  if (scenario == "broken") completion_error = ERROR_BROKEN_PIPE;
  WinPipe pipe;
  FramedPipe framed {&pipe, {}};
  std::array<uint8_t, 32> received {};
  size_t count = 0;
  const auto result = framed.receive(received, count, 100);
  assert(completions == 1);
  assert(cancellations == (wait_result == WAIT_TIMEOUT ? 1 : 0));
  if (scenario == "cancelled") {
    assert(result == PipeResult::Timeout && count == 0 && pipe._connected);
  } else if (scenario == "broken") {
    assert(result == PipeResult::BrokenPipe && count == 0 && !pipe._connected);
  } else {
    assert(result == PipeResult::Success && count == 10);
    assert(std::ranges::equal(std::span(received).first(count), std::span(wire).subspan(4)));
  }
}
'''


class ApplyReplyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="display-helper-apply-reply-")
        cls.addClassCleanup(temp.cleanup)
        cls.directory = Path(temp.name)
        for name, program in (("legacy", legacy_program()), ("pipe", pipe_program())):
            source = cls.directory / (name + ".cpp")
            source.write_text(program, encoding="utf-8")
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++20", "-pthread",
                            str(source), "-o", str(cls.directory / (name + ".exe"))], check=True)

    def run_case(self, executable, scenario):
        result = subprocess.run([str(self.directory / (executable + ".exe")), scenario],
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_initial_apply_replies_before_shell_refresh(self):
        self.run_case("legacy", "initial")

    def test_retry_reapplies_and_verifies_before_reply_without_shell_delay(self):
        self.run_case("legacy", "retry")

    def test_unstable_display_is_rejected_and_still_gets_a_shell_refresh(self):
        self.run_case("legacy", "unstable")

    @unittest.skipUnless("class ShellRefreshWorker" in LEGACY, "worker is absent at the baseline")
    def test_restore_refresh_follows_in_flight_apply_refresh_and_drains(self):
        self.run_case("legacy", "restore")

    def test_read_completion_wins_at_poll_timeout(self):
        self.run_case("pipe", "race")

    def test_signaled_read_still_delivers_frame(self):
        self.run_case("pipe", "signaled")

    def test_pipe_break_during_cancellation_disconnects_reader(self):
        self.run_case("pipe", "broken")

    def test_cancelled_read_still_times_out(self):
        self.run_case("pipe", "cancelled")


if __name__ == "__main__":
    unittest.main()
