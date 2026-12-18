"""Exercise the production Windows clipboard reader with deterministic Win32 fakes."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[4]
FAKES = r"""
#include <cassert>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

using DWORD = unsigned long;
using HANDLE = void *;
constexpr unsigned CF_UNICODETEXT = 13;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_ACCESS_DENIED = 5, ERROR_BUSY = 170, WAIT_TIMEOUT = 258, ERROR_TIMEOUT = 1460;
unsigned long long ticks = 0;
unsigned read_duration_ms = 0, impersonation_duration_ms = 0;
DWORD session_id = 7, direct_error = ERROR_ACCESS_DENIED, lock_error = ERROR_SUCCESS;
const std::wstring unicode_text = L"caf\u00e9 \u6c34\r\n";
std::wstring text = unicode_text;
bool system_user = true, deny_direct_read = false, has_text = true;
bool reject_retry_open = false, repeat_read_error = false;
bool has_token = true, allow_impersonation = true, allow_revert = true;
bool opened = false, locked = false, impersonating = false, token_open = false;
unsigned open_attempts = 0, reads = 0, closes = 0, token_queries = 0;
DWORD last_error = ERROR_SUCCESS;
int token, data;
enum class log_level { debug, warning, fatal };
log_level debug = log_level::debug, warning = log_level::warning, fatal = log_level::fatal;
unsigned warnings = 0;
std::ostringstream warning_messages, other_messages;
std::ostream &log(log_level level) {
  if (level == log_level::warning) {
    ++warnings;
    return warning_messages;
  }
  return other_messages;
}
#define BOOST_LOG(level) log(level)

namespace platf {
  bool is_running_as_system() { return system_user; }
}

unsigned long long GetTickCount64() { return ticks; }
DWORD GetLastError() { return last_error; }
void SetLastError(DWORD error) { last_error = error; }
bool OpenClipboard(void *window) {
  assert(!window && !opened);
  ++open_attempts;
  if (impersonating && reject_retry_open) {
    last_error = ERROR_BUSY;
    return false;
  }
  opened = true;
  last_error = 99;
  return true;
}
HANDLE GetClipboardData(unsigned format) {
  assert(opened && format == CF_UNICODETEXT);
  ++reads;
  ticks += read_duration_ms;
  if (deny_direct_read && (!impersonating || repeat_read_error)) {
    if (direct_error != ERROR_SUCCESS) {
      last_error = direct_error;
    }
    return nullptr;
  }
  return has_text ? &data : nullptr;
}
void *GlobalLock(HANDLE handle) {
  assert(opened && handle == &data && !locked);
  if (lock_error != ERROR_SUCCESS) {
    last_error = lock_error;
    return nullptr;
  }
  locked = true;
  return text.data();
}
void GlobalUnlock(HANDLE handle) {
  assert(opened && handle == &data && locked);
  locked = false;
}
void CloseClipboard() {
  assert(opened && !locked);
  opened = false;
  ++closes;
  last_error = 98;
}

DWORD GetCurrentProcessId() { return 42; }
bool ProcessIdToSessionId(DWORD pid, DWORD *session) {
  assert(pid == 42);
  *session = session_id;
  return true;
}
bool WTSQueryUserToken(DWORD session, HANDLE *result) {
  assert(session == 7 && !opened && !token_open);
  ++token_queries;
  if (!has_token) {
    return false;
  }
  token_open = true;
  *result = &token;
  return true;
}
bool ImpersonateLoggedOnUser(HANDLE handle) {
  assert(handle == &token && token_open && !impersonating);
  ticks += impersonation_duration_ms;
  impersonating = allow_impersonation;
  return impersonating;
}
bool RevertToSelf() {
  assert(impersonating && !opened && !locked);
  impersonating = !allow_revert;
  return allow_revert;
}
void CloseHandle(HANDLE handle) {
  assert(handle == &token && token_open && !impersonating);
  token_open = false;
}
"""

CHECKS = r"""
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view mode = argv[1];
  const bool interactive = mode == "interactive-miss" || mode == "interactive-lock";
  const bool slow_owner = mode == "slow-owner";
  const bool reported_timeout = mode == "reported-timeout" || mode == "reported-wait-timeout";
  const bool late_setup = mode == "late-setup";
  const bool recovered = mode == "retry" || mode == "retry-no-error";
  const bool direct_success = mode == "direct" || mode == "empty-text";
  system_user = !interactive;
  deny_direct_read = !direct_success && mode != "interactive-lock";
  has_text = mode != "missing-format" && !slow_owner && !reported_timeout;
  session_id = mode == "session-zero" ? 0 : 7;
  read_duration_ms = slow_owner ? 100 : 0;
  impersonation_duration_ms = late_setup ? 100 : 0;
  if (slow_owner || mode == "retry-no-error") {
    direct_error = ERROR_SUCCESS;
  } else if (mode == "reported-timeout") {
    direct_error = ERROR_TIMEOUT;
  } else if (mode == "reported-wait-timeout") {
    direct_error = WAIT_TIMEOUT;
  }
  if (mode == "interactive-lock") {
    lock_error = ERROR_ACCESS_DENIED;
  }
  reject_retry_open = mode == "retry-open-failure";
  repeat_read_error = mode == "retry-same-failure";
  has_token = mode != "missing-token";
  allow_impersonation = mode != "impersonation-failed";
  allow_revert = mode != "revert-failed";
  if (mode == "empty-text") {
    text.clear();
  }
  if (!allow_revert) {
    std::set_terminate([] {
      assert(impersonating && !opened && !locked);
      std::_Exit(17);
    });
  }

  const auto result = getClipboardData();
  assert(!opened && !locked && !token_open && !impersonating);
  assert(closes == reads);
  const bool skip_user = direct_success || interactive || session_id == 0 || slow_owner || reported_timeout;
  const bool read_as_user = !skip_user && has_token && allow_impersonation && !late_setup;
  if (slow_owner) {
    std::cerr << "Slow owner: " << reads << " read(s), " << ticks << " ms of simulated time\n";
    assert(reads == 1 && ticks == 100);
  }
  assert(open_attempts == (read_as_user ? 2u : 1u));
  assert(reads == (read_as_user && !reject_retry_open ? 2u : 1u));
  assert(token_queries == (skip_user ? 0u : 1u));
  assert(result == (mode == "direct" || recovered ? unicode_text : L""));
  const bool success = direct_success || recovered;
  assert(warnings == (success ? 0u : 1u));
  if (success) {
    assert(other_messages.str().empty());
    return 0;
  }

  const auto *operation = mode == "interactive-lock" ? "GlobalLock for clipboard text" : "GetClipboardData(CF_UNICODETEXT)";
  const auto first_failure = std::string {operation} + " failed: " + std::to_string(lock_error ? lock_error : direct_error);
  const auto message = warning_messages.str();
  assert(message.starts_with(first_failure));
  if (reject_retry_open) {
    assert(message.find("OpenClipboard failed: " + std::to_string(ERROR_BUSY)) != std::string::npos);
  } else if (mode == "missing-format") {
    assert(message.find("GetClipboardData(CF_UNICODETEXT) failed: 0") != std::string::npos);
  } else if (repeat_read_error) {
    assert(message == first_failure);
  }
}
"""


class WindowsClipboardTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        misc = (ROOT / "src/platform/windows/misc.cpp").read_text()
        start = misc.index("static std::wstring getClipboardData() {")
        reader = misc[start:misc.index("\nstatic int setClipboardData(", start)]
        utility = (ROOT / "src/utility.h").read_text()
        start = utility.index("  template<class T>\n  class FailGuard")
        guard = utility[start:utility.index("\n  template<class T>\n  void append_struct", start)]
        temporary = tempfile.TemporaryDirectory(prefix="clipboard-test-")
        cls.addClassCleanup(temporary.cleanup)
        source = Path(temporary.name) / "test.cpp"
        cls.binary = Path(temporary.name) / "test.exe"
        source.write_text(FAKES + "\nnamespace util {\n" + guard + "}\n" + reader + CHECKS)
        subprocess.run(["c++", "-std=c++23", "-Wall", "-Wextra", "-Werror",
                        str(source), "-o", str(cls.binary)], check=True, timeout=30)

    def run_scenario(self, name, expected_exit=0):
        result = subprocess.run([str(self.binary), name], cwd=self.binary.parent,
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, expected_exit, result.stderr)

    def test_system_read_retries_as_session_user(self):
        for mode in ("retry", "retry-no-error"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_timeout_or_exhausted_budget_skips_second_read(self):
        for mode in ("slow-owner", "reported-timeout", "reported-wait-timeout", "late-setup"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_direct_reads_do_not_impersonate(self):
        for mode in ("direct", "empty-text"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_terminal_direct_read_warns_once(self):
        for mode in ("interactive-miss", "interactive-lock", "session-zero"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_failed_retry_returns_empty_and_releases_resources(self):
        for mode in ("missing-token", "impersonation-failed"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_failed_retry_preserves_clipboard_errors(self):
        for mode in ("retry-open-failure", "missing-format", "retry-same-failure"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_failed_revert_stops_the_process(self):
        self.run_scenario("revert-failed", expected_exit=17)
