"""Exercise the Windows clipboard reader and HTTPS dispatch with deterministic fakes."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[4]
FAKES = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "src/single_flight.h"

using namespace std::literals;

using DWORD = unsigned long;
using HANDLE = void *;
constexpr unsigned CF_UNICODETEXT = 13;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_ACCESS_DENIED = 5, ERROR_BUSY = 170, WAIT_TIMEOUT = 258, ERROR_TIMEOUT = 1460;
unsigned long long ticks = 0;
unsigned read_duration_ms = 0, impersonation_duration_ms = 0;
DWORD session_id = 7, direct_error = ERROR_ACCESS_DENIED, lock_error = ERROR_SUCCESS;
const std::wstring unicode_text = L"caf\u00e9 \u6c34\r\n";
const std::string utf8_text = "caf\xc3\xa9 \xe6\xb0\xb4\r\n";
std::wstring text = unicode_text;
bool system_user = true, deny_direct_read = false, has_text = true;
bool deny_direct_open = false, delay_token_query = false, delay_retry_read = false;
bool reject_retry_open = false, repeat_read_error = false;
bool has_token = true, allow_impersonation = true, allow_revert = true;
bool opened = false, locked = false, impersonating = false, token_open = false;
unsigned open_attempts = 0, reads = 0, closes = 0, token_queries = 0, impersonations = 0;
thread_local DWORD last_error = ERROR_SUCCESS;
std::promise<void> recovery_entered, release_recovery;
auto recovery_released = release_recovery.get_future();
int token, data;
enum class log_level { debug, warning, error, fatal };
log_level debug = log_level::debug, warning = log_level::warning, error = log_level::error, fatal = log_level::fatal;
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
  void set_thread_name(const char *) {}
}

namespace utf_utils {
  std::string to_utf8(const std::wstring &value) {
    assert(value.empty() || value == unicode_text);
    return value.empty() ? std::string {} : utf8_text;
  }
}

unsigned long long GetTickCount64() { return ticks; }
DWORD GetLastError() { return last_error; }
void SetLastError(DWORD error) { last_error = error; }
bool OpenClipboard(void *window) {
  assert(!window && !opened);
  ++open_attempts;
  if ((!impersonating && deny_direct_open) || (impersonating && reject_retry_open)) {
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
  if (impersonating && delay_retry_read) {
    recovery_entered.set_value();
    recovery_released.wait();
  }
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
  if (delay_token_query) {
    recovery_entered.set_value();
    recovery_released.wait();
    ticks += 100;
  }
  if (!has_token) {
    return false;
  }
  token_open = true;
  *result = &token;
  return true;
}
bool ImpersonateLoggedOnUser(HANDLE handle) {
  assert(handle == &token && token_open && !impersonating);
  ++impersonations;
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

HTTP_FAKES = r"""
namespace SimpleWeb {
  enum class StatusCode { client_error_unauthorized, client_error_bad_request, client_error_forbidden };
}
struct response_t {
  std::promise<std::string> body;
  bool close_connection_after_response = false;
  void write(std::string value) { body.set_value(std::move(value)); }
  void write(SimpleWeb::StatusCode) { assert(false && "The fixture has permission to read text"); }
};
struct request_t {
  std::string_view parse_query_string() { return "text"; }
};
using resp_https_t = std::shared_ptr<response_t>;
using req_https_t = std::shared_ptr<request_t>;
struct SunshineHTTPS {};
template<class T>
void print_req(const req_https_t &) {}
enum class PERM { _allow_view, clipboard_read };
struct client_t {
  std::string name = "Client", uuid = "connected-client";
};
auto get_verified_cert(const req_https_t &) { return std::make_shared<client_t>(); }
bool has_client_perm(const std::shared_ptr<client_t> &, PERM) { return true; }
void log_permission_denied(std::string_view, std::string_view, const std::shared_ptr<client_t> &) {}
std::string_view get_arg(std::string_view value, std::string_view) { return value; }
namespace rtsp_stream {
  std::list<std::string> get_all_session_uuids() { return {"connected-client"}; }
}
"""

DISPATCH_CHECKS = r"""
  https_server.resource["^/other$"]["GET"] = [](auto response, auto) {
    response->write("other response");
  };
  thread_pool_util::ThreadPool https_io {1};
  auto request = std::make_shared<request_t>();
  const auto send_get = [&](const char *path) {
    auto response = std::make_shared<response_t>();
    auto result = response->body.get_future();
    https_io.push([handler = https_server.resource.at(path).at("GET"), response, request] {
      handler(response, request);
    });
    return result;
  };

  auto clipboard = send_get("^/actions/clipboard$");
  assert(recovery_entered.get_future().wait_for(2s) == std::future_status::ready);
  auto unrelated = send_get("^/other$");
  if (unrelated.wait_for(1s) != std::future_status::ready) {
    std::cerr << "The unrelated HTTPS request was blocked by clipboard recovery.\n";
    release_recovery.set_value();
    return 1;
  }
  assert(unrelated.get() == "other response");
  assert(clipboard.wait_for(0s) == std::future_status::timeout);
  if (delay_token_query) {
    auto busy = send_get("^/actions/clipboard$");
    assert(busy.wait_for(1s) == std::future_status::ready && busy.get().empty());
    // Direct reads still complete while the one recovery slot is occupied.
    deny_direct_read = false;
    auto direct = send_get("^/actions/clipboard$");
    assert(direct.wait_for(1s) == std::future_status::ready && direct.get() == utf8_text);
    text.clear();
    auto empty = send_get("^/actions/clipboard$");
    assert(empty.wait_for(1s) == std::future_status::ready && empty.get().empty());
  }
  release_recovery.set_value();
  assert(clipboard.wait_for(1s) == std::future_status::ready);
  assert(clipboard.get() == (delay_token_query ? std::string {} : utf8_text));
  assert(token_queries == 1 && !impersonating && !token_open);
  assert(impersonations == (delay_token_query ? 0u : 1u));
  const auto expected_reads = delay_token_query ? 4u : (deny_direct_open ? 1u : 2u);
  assert(reads == expected_reads);
  assert(closes == reads);
  return 0;
}
"""

CHECKS = r"""
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view mode = argv[1];
  if (mode == "delayed-token" || mode == "delayed-retry-busy" || mode == "delayed-retry-null") {
    return check_dispatch(mode);
  }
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

  const auto result = platf::get_clipboard();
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
  assert(result == (mode == "direct" || recovered ? utf8_text : ""));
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
        start = misc.rindex("\n", 0, misc.index("\n  struct read_failure_t {"))
        reader = misc[start:misc.index("\nstatic int setClipboardData(", start)]
        start = misc.index("\n  std::string\n    get_clipboard() {")
        adapter = misc[start:misc.index("\n  bool\n    set_clipboard(", start)]
        misc_header = (ROOT / "src/platform/windows/misc.h").read_text()
        start = misc_header.index("namespace platf {")
        declarations = misc_header[start:misc_header.index("  /// Interface resolved", start)] + "}\n"
        utility = (ROOT / "src/utility.h").read_text()
        start = utility.index("  template<class T>\n  class FailGuard")
        guard = utility[start:utility.index("\n  template<class T>\n  void append_struct", start)]
        task_pool = (ROOT / "src/task_pool.h").read_text().split("namespace task_pool_util {", 1)[1]
        thread_pool = (ROOT / "src/thread_pool.h").read_text().split("namespace thread_pool_util {", 1)[1]
        nvhttp = (ROOT / "src/nvhttp.cpp").read_text()
        start = nvhttp.index("\n  void setClipboard(")
        handler = nvhttp[nvhttp.rindex("\n  }", 0, nvhttp.index("  void getClipboard(")) + len("\n  }"):start]
        start = nvhttp.index("    auto metrics_busy =")
        pool_setup = nvhttp[nvhttp.index("\n", start):nvhttp.index("    // Verify certificates", start)]
        start = nvhttp.index("    auto run_on_blocking_pool =")
        submit = nvhttp[start:nvhttp.index("    // Reserve before enqueueing", start)]
        start = nvhttp.index('    https_server.resource["^/cancel$"]["GET"]')
        end = nvhttp.index('    https_server.resource["^/actions/clipboard$"]["POST"]', start)
        route = nvhttp[nvhttp.index("\n    };", start) + len("\n    };"):end]
        dispatch = r"""
int check_dispatch(std::string_view mode) {
  deny_direct_open = mode == "delayed-retry-busy";
  deny_direct_read = true;
  if (mode == "delayed-retry-null") {
    direct_error = ERROR_SUCCESS;
  }
  delay_token_query = mode == "delayed-token";
  delay_retry_read = !delay_token_query;
  struct {
    std::map<std::string, std::map<std::string, std::function<void(resp_https_t, req_https_t)>>> resource;
  } https_server;
"""
        temporary = tempfile.TemporaryDirectory(prefix="clipboard-test-")
        cls.addClassCleanup(temporary.cleanup)
        source = Path(temporary.name) / "test.cpp"
        cls.binary = Path(temporary.name) / "test.exe"
        source.write_text(FAKES + declarations + "\nnamespace util {\n" + guard + "}\n" +
                          reader + "\nnamespace platf {\n" + adapter + "}\n" +
                          "\nnamespace task_pool_util {" + task_pool +
                          "\nnamespace thread_pool_util {" + thread_pool +
                          HTTP_FAKES + "\n#define _WIN32\n" + handler + dispatch +
                          pool_setup + "[[maybe_unused]]\n" + submit + route + DISPATCH_CHECKS + CHECKS)
        subprocess.run(["c++", "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread", "-I", str(ROOT),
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

    def test_delayed_second_read_does_not_block_unrelated_https(self):
        for mode in ("delayed-retry-busy", "delayed-retry-null"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_delayed_token_lookup_does_not_block_unrelated_https(self):
        self.run_scenario("delayed-token")
