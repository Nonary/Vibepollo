"""Exercise the shared APPLY budget, owned replacement retries, and capture settling."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--compiler', default='g++')
    parser.add_argument('--video-revision')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    helper = (root / 'src/platform/windows/display_helper_integration.cpp').read_text()
    start = helper.index('      g_stream_start_deadline_us.store(')
    publish = helper[start:helper.index('\n      const std::function<bool()> startup_cancellation_predicate', start)]
    start = helper.index('  std::optional<std::chrono::milliseconds> remaining_stream_start_budget() {')
    remaining = helper[start:helper.index('\n  bool reactivate_owned_virtual_display(', start)]
    video = (subprocess.check_output(['git', '-C', str(root), 'show',
                                     f'{args.video_revision}:src/video.cpp'], text=True)
             if args.video_revision else (root / 'src/video.cpp').read_text())
    start = video.index('  void reset_display(')
    end = video.index('\n  /**', start)
    retry = video[start:end].replace('std::chrono::steady_clock::now()', 'Clock::now()')
    retry = retry.replace('std::this_thread::sleep_for(delay);', 'sleep_for(delay);')
    driver = (root / 'src/platform/windows/virtual_display_sunshine.cpp').read_text()
    create = driver.index('      auto result = create_virtual_display_once(')
    start = driver.rindex('    for (int attempt = 1;', 0, create)
    end = driver.index('\n      // The launch path', start)
    owned_retry_open = driver[start:end].replace('BOOST_LOG(warning)', 'std::clog')
    start = driver.index('      if (!result) {', create)
    end = driver.index('        if (!allow_driver_recovery)', start)
    owned_retry = driver[start:end] + '      }\n'
    owned_retry = owned_retry.replace('std::this_thread::sleep_for(', 'sleep_for(')
    owned_retry = owned_retry.replace('BOOST_LOG(warning)', 'std::clog')
    program = r'''
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>
#ifndef _WIN32
#define _WIN32
#endif
using namespace std::literals;
struct Clock {
  static inline std::chrono::steady_clock::time_point time {1s};
  static auto now() { return time; }
};
std::vector<std::chrono::milliseconds> sleeps;
void sleep_for(std::chrono::milliseconds delay) { sleeps.push_back(delay); Clock::time+=delay; }
namespace display_helper_integration {
  std::atomic<std::int64_t> g_stream_start_deadline_us {0};
  enum class ApplyRetryPolicy {Full, StreamStart};
  std::int64_t now_steady_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
  }
  void publish(ApplyRetryPolicy retry_policy, std::chrono::steady_clock::time_point startup_deadline) {
@PUBLISH@
  }
@REMAINING@
  int age=0;
  int ms_since_last_apply() { return age; }
}
namespace capture_recovery {
  struct observations_t { int begin_capture() { return 7; } } state;
  auto &observations() { return state; }
}
namespace platf {
  using mem_type_e=int;
  using adapter_id_t=int;
  struct display_t { int recovery_capture_instance=0; };
  bool available=false;
  int attempts=0;
  std::shared_ptr<display_t> display(auto, auto, auto, auto) {
    ++attempts; return available ? std::make_shared<display_t>() : nullptr;
  }
}
struct config_t {};
@RETRY@
enum class OpenRecoveryBehavior { transport_only, recover_driver };
std::vector<OpenRecoveryBehavior> transport_checks;
bool fail_replacement_open = false;
bool ensure_control_transport_responsive(const char *, std::stop_token, OpenRecoveryBehavior behavior) {
  transport_checks.push_back(behavior);
  return !fail_replacement_open || transport_checks.size() == 1;
}
std::optional<std::chrono::steady_clock::time_point> owned_replacement_retry_time(
  bool preserve_peer_displays = false,
  std::stop_source *cancel_after_removal = nullptr
) {
  const auto stop_token = cancel_after_removal ? cancel_after_removal->get_token() : std::stop_token {};
  constexpr bool result = false;
  constexpr bool requested_resolution_only = false;
  constexpr int kMaxInitializationAttempts = 3;
  bool retry_owned_replacement = false;
@OWNED_RETRY_OPEN@
    if (attempt == 2) {
      return Clock::now();
    }
    retry_owned_replacement = true;
    if (cancel_after_removal) {
      cancel_after_removal->request_stop();
    }
@OWNED_RETRY@
    return std::nullopt;
  }
  return std::nullopt;
}
void check(bool condition, const char *message) {
  if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}
void setup() {
  Clock::time=std::chrono::steady_clock::time_point {1s};
  sleeps.clear(); platf::attempts=0; platf::available=false;
  display_helper_integration::age=0;
  transport_checks.clear();
  fail_replacement_open = false;
}
int main() {
  using namespace display_helper_integration;
  setup();
  publish(ApplyRetryPolicy::StreamStart, Clock::now()+250ms);
  check(remaining_stream_start_budget()==250ms,"published stream-start budget");
  std::shared_ptr<platf::display_t> output;
  reset_display(output,0,"display",{});
  check(Clock::now()==std::chrono::steady_clock::time_point{1250ms},"capture sleeps must stop at shared deadline");
  check(platf::attempts==5 && sleeps==std::vector{250ms,0ms,0ms,0ms,0ms},"bounded retry ladder");
  check(remaining_stream_start_budget()==0ms,"expired budget is clamped");
  setup();
  publish(ApplyRetryPolicy::StreamStart, Clock::now()-1ms);
  reset_display(output,0,"display",{});
  check(platf::attempts==2 && sleeps==std::vector{0ms,0ms},"expired budget must not extend retries or sleep");
  setup();
  publish(ApplyRetryPolicy::Full, Clock::now()+10s);
  check(!remaining_stream_start_budget(),"full apply clears the bounded budget");
  reset_display(output,0,"display",{});
  check(sleeps==std::vector{300ms,400ms,500ms,600ms,700ms},"unbounded apply keeps full settling ladder");
  setup(); age=6000;
  reset_display(output,0,"display",{});
  check(sleeps==std::vector{200ms,300ms},"outside post-apply window keeps normal retries");
  setup(); platf::available=true;
  publish(ApplyRetryPolicy::StreamStart, Clock::now()+250ms);
  reset_display(output,0,"display",{});
  check(output && output->recovery_capture_instance==7 && sleeps.empty(),"successful capture keeps recovery tracking");
  setup();
  const auto startup_deadline = Clock::now() + 1s;
  const auto retry_time = owned_replacement_retry_time();
  check(retry_time && *retry_time < startup_deadline,
        "owned replacement retry must leave time in the original APPLY budget");
  using enum OpenRecoveryBehavior;
  check(transport_checks == std::vector {recover_driver, recover_driver},
        "non-peer-preserving replacement can recover the driver");
  setup();
  fail_replacement_open = true;
  check(!owned_replacement_retry_time(true),
        "peer-preserving replacement must stop if transport cannot reopen");
  check(transport_checks == std::vector {recover_driver, transport_only},
        "peer-preserving replacement must reopen transport without authorizing an adapter restart");
  setup();
  std::stop_source cancelled;
  check(!owned_replacement_retry_time(false, &cancelled),
        "cancelled owned replacement must not retry");
  std::cout << "PASS: budget publication, expiry, capped retries, full apply and capture success\n";
}
'''.replace('@PUBLISH@', publish).replace('@REMAINING@', remaining).replace('@RETRY@', retry).replace('@OWNED_RETRY_OPEN@', owned_retry_open).replace('@OWNED_RETRY@', owned_retry)
    with tempfile.TemporaryDirectory(prefix='stream-start-budget-') as directory:
        source = Path(directory) / 'budget.cpp'
        source.write_text(program)
        # A forced include loads native host headers before defining _WIN32.
        # This reproduces an already-defined Windows macro on non-Windows
        # hosts without asking their standard libraries to target Windows.
        predefined = Path(directory) / 'predefined_windows.h'
        prelude = program[:program.index('#ifndef _WIN32')]
        predefined.write_text(prelude + '#ifndef _WIN32\n#define _WIN32 1\n#endif\n')
        for variant, flags in [('default', []), ('predefined-Windows', ['-include', str(predefined)])]:
            binary = Path(directory) / ('budget-' + variant)
            subprocess.run([args.compiler, '-std=c++20', '-Wall', '-Wextra', '-Werror',
                            *flags, str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
            print(f'PASS: capture budget compilation with {variant} platform macros')


if __name__ == '__main__':
    main()
