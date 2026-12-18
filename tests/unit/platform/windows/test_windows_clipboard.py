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
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

using DWORD = unsigned long;
using HANDLE = void *;
constexpr unsigned CF_UNICODETEXT = 13;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_ACCESS_DENIED = 5;
const std::wstring unicode_text = L"caf\u00e9 \u6c34\r\n";
std::wstring text = unicode_text;
bool system_user = true, deny_direct_read = false, has_text = true;
bool has_token = true, allow_impersonation = true, allow_revert = true;
bool opened = false, locked = false, impersonating = false, token_open = false;
unsigned reads = 0, closes = 0, token_queries = 0;
DWORD last_error = ERROR_SUCCESS;
int token, data;
enum class log_level { debug, warning, fatal };
log_level debug = log_level::debug, warning = log_level::warning, fatal = log_level::fatal;
std::ostringstream log_messages;
std::ostream &log(log_level) { return log_messages; }
#define BOOST_LOG(level) log(level)

namespace platf {
  bool is_running_as_system() { return system_user; }
}

DWORD GetLastError() { return last_error; }
void SetLastError(DWORD error) { last_error = error; }
bool OpenClipboard(void *window) {
  assert(!window && !opened);
  opened = true;
  last_error = 99;
  return true;
}
HANDLE GetClipboardData(unsigned format) {
  assert(opened && format == CF_UNICODETEXT);
  ++reads;
  if (deny_direct_read && !impersonating) {
    last_error = ERROR_ACCESS_DENIED;
    return nullptr;
  }
  return has_text ? &data : nullptr;
}
void *GlobalLock(HANDLE handle) {
  assert(opened && handle == &data && !locked);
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
  *session = 7;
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
  system_user = mode != "interactive-miss";
  deny_direct_read = mode != "direct" && mode != "empty-text";
  has_text = mode != "missing-format";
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
  if (mode == "direct" || mode == "empty-text" || mode == "interactive-miss") {
    assert(reads == 1 && token_queries == 0);
    assert(result == (mode == "direct" ? unicode_text : L""));
  } else {
    assert(result == (mode == "retry" ? unicode_text : L""));
    assert(token_queries == 1);
    assert(reads == (has_token && allow_impersonation ? 2u : 1u));
    assert(log_messages.str().find("GetClipboardData(CF_UNICODETEXT) failed: 5") != std::string::npos);
    if (mode == "missing-format") {
      assert(log_messages.str().find("GetClipboardData(CF_UNICODETEXT) failed: 0") != std::string::npos);
    }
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
        self.run_scenario("retry")

    def test_direct_reads_do_not_impersonate(self):
        for mode in ("direct", "empty-text", "interactive-miss"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_failed_retry_returns_empty_and_releases_resources(self):
        for mode in ("missing-format", "missing-token", "impersonation-failed"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_failed_revert_stops_the_process(self):
        self.run_scenario("revert-failed", expected_exit=17)
