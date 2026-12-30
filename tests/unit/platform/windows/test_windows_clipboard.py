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
#include <cstring>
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

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <server_http.hpp>

#include "src/single_flight.h"

using namespace std::literals;

using DWORD = unsigned long;
using HANDLE = void *;
using HGLOBAL = HANDLE;
constexpr unsigned CF_UNICODETEXT = 13;
constexpr unsigned GMEM_MOVEABLE = 2;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_ACCESS_DENIED = 5, ERROR_BUSY = 170, WAIT_TIMEOUT = 258, ERROR_TIMEOUT = 1460;
unsigned long long ticks = 0;
unsigned read_duration_ms = 0, impersonation_duration_ms = 0;
DWORD session_id = 7, direct_error = ERROR_ACCESS_DENIED, lock_error = ERROR_SUCCESS;
const std::wstring unicode_text = L"caf\u00e9 \u6c34\r\n";
const std::string utf8_text = "caf\xc3\xa9 \xe6\xb0\xb4\r\n";
std::wstring text = unicode_text;
bool system_user = true, deny_direct_read = false, has_text = true;
bool deny_format_query = false, publish_text_after_read = false;
unsigned deny_next_direct_reads = 0;
bool deny_direct_open = false, delay_token_query = false, delay_retry_read = false;
bool delay_second_token_query = false;
bool slow_token_query = false;
bool reject_retry_open = false, repeat_read_error = false;
bool has_token = true, allow_impersonation = true, allow_revert = true;
std::atomic_bool opened = false;
bool locked = false, token_open = false;
thread_local bool impersonating = false;
unsigned open_attempts = 0, reads = 0, closes = 0, token_queries = 0, impersonations = 0;
unsigned writes = 0;
std::size_t paste_bytes = 0;
bool shutting_down = false, observe_worker_exit = false;
thread_local DWORD last_error = ERROR_SUCCESS;
std::promise<void> recovery_entered, release_recovery, recovery_cleaned_up;
auto recovery_released = release_recovery.get_future();
std::promise<void> second_recovery_entered, release_second_recovery;
auto second_recovery_released = release_second_recovery.get_future();
std::promise<void> repeated_read_entered, release_repeated_read;
auto repeated_read_released = release_repeated_read.get_future();
bool hold_repeated_read = false, busy_followup = false;
unsigned direct_opens = 0;
unsigned delayed_reads = 0;
int token, data;
std::vector<char> write_buffer;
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
    if (paste_bytes && value == std::wstring(paste_bytes, L'x')) {
      return std::string(paste_bytes, 'x');
    }
    assert(value.empty() || value == unicode_text);
    return value.empty() ? std::string {} : utf8_text;
  }
  std::wstring from_utf8(const std::string &value) {
    if (paste_bytes) {
      assert(value == std::string(paste_bytes, 'x'));
      return std::wstring(paste_bytes, L'x');
    }
    assert(value == "write request\r\n");
    return L"write request\r\n";
  }
}

unsigned long long GetTickCount64() { return ticks; }
DWORD GetLastError() { return last_error; }
void SetLastError(DWORD error) { last_error = error; }
bool OpenClipboard(void *window) {
  assert(!window);
  ++open_attempts;
  if (!impersonating) {
    ++direct_opens;
  }
  if ((!impersonating && (deny_direct_open || (busy_followup && direct_opens == 3))) ||
      (impersonating && reject_retry_open) || opened.exchange(true)) {
    last_error = ERROR_BUSY;
    return false;
  }
  last_error = 99;
  return true;
}
HANDLE GetClipboardData(unsigned format) {
  assert(opened && format == CF_UNICODETEXT);
  ++reads;
  if (!impersonating && hold_repeated_read && direct_opens == 4) {
    repeated_read_entered.set_value();
    repeated_read_released.wait();
  }
  if (impersonating && delay_retry_read) {
    if (++delayed_reads == 1) {
      recovery_entered.set_value();
      recovery_released.wait();
    } else if (delayed_reads == 2 && !delay_second_token_query) {
      second_recovery_entered.set_value();
      second_recovery_released.wait();
    }
  }
  ticks += read_duration_ms;
  bool fail_read = deny_direct_read && (!impersonating || repeat_read_error);
  if (!impersonating && deny_next_direct_reads != 0) {
    --deny_next_direct_reads;
    fail_read = true;
  }
  if (fail_read) {
    if (direct_error != ERROR_SUCCESS) {
      last_error = direct_error;
    }
    return nullptr;
  }
  return has_text ? &data : nullptr;
}
bool IsClipboardFormatAvailable(unsigned format) {
  assert(opened && format == CF_UNICODETEXT);
  if (deny_format_query && !impersonating) {
    last_error = ERROR_ACCESS_DENIED;
    return false;
  }
  return has_text;
}
void *GlobalLock(HANDLE handle) {
  assert(opened && (handle == &data || handle == &write_buffer) && !locked);
  if (lock_error != ERROR_SUCCESS) {
    last_error = lock_error;
    return nullptr;
  }
  locked = true;
  return handle == &data ? static_cast<void *>(text.data()) : write_buffer.data();
}
void GlobalUnlock(HANDLE handle) {
  assert(opened && (handle == &data || handle == &write_buffer) && locked);
  locked = false;
}
void CloseClipboard() {
  assert(opened && !locked);
  opened = false;
  ++closes;
  if (publish_text_after_read && closes == 1) {
    has_text = true;
  }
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
    if (slow_token_query) {
      ticks += 100;
    }
  } else if (delay_second_token_query && token_queries == 2) {
    second_recovery_entered.set_value();
    second_recovery_released.wait();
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
  assert(impersonating);
  impersonating = !allow_revert;
  return allow_revert;
}
void OutputDebugStringA(const char *message) {
  assert(!allow_revert && std::string_view {message}.starts_with("Failed to revert impersonation"));
}
void CloseHandle(HANDLE handle) {
  assert(handle == &token && token_open && !impersonating);
  token_open = false;
  if (shutting_down || (observe_worker_exit && (!delay_second_token_query || token_queries == 2))) {
    recovery_cleaned_up.set_value_at_thread_exit();
  }
}

bool EmptyClipboard() {
  assert(opened);
  return true;
}
HGLOBAL GlobalAlloc(unsigned flags, std::size_t size) {
  assert(opened && flags == GMEM_MOVEABLE);
  write_buffer.resize(size);
  return &write_buffer;
}
void GlobalFree(HGLOBAL handle) {
  assert(opened && handle == &write_buffer);
  write_buffer.clear();
}
HANDLE SetClipboardData(unsigned format, HGLOBAL handle) {
  assert(opened && !locked && format == CF_UNICODETEXT && handle == &write_buffer);
  const auto expected = paste_bytes ? std::wstring(paste_bytes, L'x') : std::wstring {L"write request\r\n"};
  // The production copy uses the Win32 byte count, including on this Linux fixture.
  assert(write_buffer.size() == (expected.size() + 1) * 2);
  assert(std::memcmp(write_buffer.data(), expected.c_str(), write_buffer.size()) == 0);
  ++writes;
  text = paste_bytes ? expected : std::wstring {};
  return handle;
}
"""

HTTP_FAKES = r"""
struct clipboard_clock_t : std::chrono::steady_clock {
  static inline std::atomic<rep> elapsed {0};
  static time_point now() noexcept { return time_point {duration {elapsed.load()}}; }
};
struct clipboard_wait_traits_t : boost::asio::wait_traits<clipboard_clock_t> {
  using boost::asio::wait_traits<clipboard_clock_t>::to_wait_duration;
  static auto to_wait_duration(const clipboard_clock_t::duration &wait) {
    return std::min(wait, clipboard_clock_t::duration {1ms});
  }
};
using clipboard_timer_t = boost::asio::basic_waitable_timer<clipboard_clock_t, clipboard_wait_traits_t>;
struct reply_t {
  SimpleWeb::StatusCode status;
  std::string content;
  std::string headers;
  bool close;
  std::string prefetched;
};
namespace SimpleWeb {
  enum class clipboard_peer_t { silent, closed, readable };

  // Run real TLS over two byte queues so the test needs no listener or Win32 clipboard.
  struct ClipboardTlsWire {
    using lowest_layer_type = ClipboardTlsWire;
    using executor_type = io_context::executor_type;
    io_context &io;
    std::string &incoming, &outgoing;

    auto &lowest_layer() { return *this; }
    auto get_executor() { return io.get_executor(); }

    template<class Buffers>
    std::size_t read_some(const Buffers &buffers, error_code &ec) {
      const auto count = asio::buffer_copy(buffers, asio::buffer(incoming));
      incoming.erase(0, count);
      ec = count ? error_code {} : asio::error::would_block;
      return count;
    }

    template<class Buffers>
    std::size_t write_some(const Buffers &buffers, error_code &ec) {
      const auto count = asio::buffer_size(buffers);
      const auto offset = outgoing.size();
      outgoing.resize(offset + count);
      asio::buffer_copy(asio::buffer(outgoing.data() + offset, count), buffers);
      ec.clear();
      return count;
    }
  };

  struct ClipboardTls {
    std::string to_server, to_client;
    asio::ssl::context server_context = make_server_context();
    asio::ssl::context client_context {asio::ssl::context::tls_client};
    asio::ssl::stream<ClipboardTlsWire> server, client;

    static asio::ssl::context make_server_context() {
      asio::ssl::context context {asio::ssl::context::tls_server};
      context.use_certificate_chain_file("clipboard-test-cert");
      context.use_private_key_file("clipboard-test-private", asio::ssl::context::pem);
      return context;
    }

    explicit ClipboardTls(io_context &io):
        server(ClipboardTlsWire {io, to_server, to_client}, server_context),
        client(ClipboardTlsWire {io, to_client, to_server}, client_context) {
      const auto handshake = [](auto &stream, auto role) {
        error_code ec;
        stream.handshake(role, ec);
        assert(!ec || ec == asio::error::would_block);
        return !ec;
      };
      using role = asio::ssl::stream_base;
      bool client_ready = false, server_ready = false;
      for (int round = 0; round < 8 && !(client_ready && server_ready); ++round) {
        client_ready = client_ready || handshake(client, role::client);
        server_ready = server_ready || handshake(server, role::server);
      }
      assert(client_ready && server_ready && to_server.empty());
    }

    void close_notify() {
      error_code ec;
      client.shutdown(ec);
      assert(ec == asio::error::would_block && (SSL_get_shutdown(client.native_handle()) & SSL_SENT_SHUTDOWN));
      assert(!to_server.empty());
    }
  };

  struct ClipboardTestSocket {
    io_context &io;
    std::shared_ptr<std::promise<void>> closed;
    std::shared_ptr<clipboard_peer_t> peer;
    ClipboardTls *tls;
    bool nonblocking = false;

    ~ClipboardTestSocket() { assert(!nonblocking); }
    auto get_executor() { return io.get_executor(); }
    auto &lowest_layer() { return *this; }
    auto &next_layer() { return *this; }
    bool non_blocking() const { return nonblocking; }
    void non_blocking(bool mode, error_code &) { nonblocking = mode; }
    std::size_t read_some(const asio::mutable_buffer &buffer, error_code &ec) {
      assert(nonblocking);
      if (tls) {
        return tls->server.read_some(buffer, ec);
      }
      if (peer && *peer == clipboard_peer_t::readable) {
        *static_cast<char *>(buffer.data()) = 'x';
        *peer = clipboard_peer_t::silent;
        ec.clear();
        return 1;
      }
      ec = asio::error::would_block;
      if (peer && *peer == clipboard_peer_t::closed) {
        ec = asio::error::eof;
      }
      return 0;
    }
    void shutdown(asio::ip::tcp::socket::shutdown_type, error_code &) {
      if (closed) closed->set_value();
    }
    void cancel(error_code &) {}
  };
  using ClipboardTestResponse = ServerBase<ClipboardTestSocket>::Response;
  using ClipboardTestRequest = ServerBase<ClipboardTestSocket>::Request;

  template<>
  class Server<ClipboardTestSocket>: public ServerBase<ClipboardTestSocket> {
  public:
    // Request transport checks from nvhttp_server.h.
    static auto make_session(io_context &io, long timeout, std::shared_ptr<std::promise<void>> closed,
                             std::shared_ptr<clipboard_peer_t> peer, const std::string &content, ClipboardTls *tls) {
      auto connection = std::make_shared<Connection>(std::make_shared<ScopeRunner>(), io, std::move(closed), std::move(peer), tls);
      auto session = std::make_shared<Session>((std::numeric_limits<std::size_t>::max)(), connection);
      session->request->query_string = "type=text";
      std::ostream body {&session->request->content_streambuf};
      body << content;
      connection->set_timeout(timeout);
      return session;
    }

    // Serialize with the bundled writer and keep the transport alive like the server does.
    static std::shared_ptr<ClipboardTestResponse> make_response(std::shared_ptr<Session> session, std::promise<reply_t> reply) {
      return {new ClipboardTestResponse(std::move(session), 0), [reply = std::move(reply)](auto *response) mutable {
        if (response->size()) {
          std::ostringstream buffer;
          buffer << response->rdbuf();
          const auto wire = std::move(buffer).str();
          const auto end = wire.find("\r\n\r\n");
          assert(wire.starts_with("HTTP/1.1 ") && end != std::string::npos);
          const auto status = static_cast<StatusCode>(std::stoi(wire.substr(9, 3)));
          const auto buffered = response->session->request->streambuf->data();
          reply.set_value({status, wire.substr(end + 4), wire.substr(0, end + 2), response->close_connection_after_response,
                           {asio::buffers_begin(buffered), asio::buffers_end(buffered)}});
        }
        delete response;
      }};
    }
  };
}
using SunshineHTTPSServer = SimpleWeb::Server<SimpleWeb::ClipboardTestSocket>;
using resp_https_t = std::shared_ptr<SimpleWeb::ClipboardTestResponse>;
using req_https_t = std::shared_ptr<SimpleWeb::ClipboardTestRequest>;
struct SunshineHTTPS {};
template<class T>
void print_req(const req_https_t &) {}
enum class PERM { _allow_view, clipboard_read, clipboard_set };
struct client_t {
  std::string name = "Client", uuid = "connected-client";
};
using verified_client_t = std::shared_ptr<client_t>;
std::atomic_bool connected = true, authorized = true;
auto get_verified_cert(const req_https_t &) { return std::make_shared<client_t>(); }
bool has_client_perm(const verified_client_t &, PERM perm) { return perm == PERM::_allow_view || authorized; }
void log_permission_denied(std::string_view, std::string_view, const std::shared_ptr<client_t> &) {}
std::string get_arg(const SimpleWeb::CaseInsensitiveMultimap &args, const std::string &key) { return args.find(key)->second; }
namespace stream {
  struct session_t {
    std::string uuid = "connected-client";
  };
  namespace session {
    enum class state_e { RUNNING };
    state_e state(session_t &) { return state_e::RUNNING; }
    std::string uuid(const session_t &session) { return session.uuid; }
  }
}
namespace rtsp_stream {
  std::mutex sessions_mutex;
  std::function<void()> after_registry_unlock;
  struct registry_t {
    std::vector<std::shared_ptr<stream::session_t>> sessions;
    struct guard_t {
      std::unique_lock<std::mutex> lock {sessions_mutex};
      ~guard_t() {
        auto after_unlock = std::exchange(after_registry_unlock, {});
        lock.unlock();
        if (after_unlock) {
          after_unlock();
        }
      }
    };
    guard_t lock() { return {}; }
    registry_t *operator->() {
      static registry_t disconnected;
      return connected ? this : &disconnected;
    }
  } _session_state {{std::make_shared<stream::session_t>()}};
  auto &sessions = _session_state.sessions;
  // Registry queries are extracted from rtsp.cpp below.
"""

DISPATCH_SETUP = r"""
  https_server.resource["^/other$"]["GET"] = [](auto response, auto) {
    response->write("other response");
  };
  auto work = boost::asio::make_work_guard(*https_server.io_service);
  std::thread https_io([&] { https_server.io_service->run(); });
  const auto send = [&](const char *method, const char *path = "^/actions/clipboard$", std::size_t bytes = 0,
                        long transport_timeout = 0, std::shared_ptr<std::promise<void>> closed = {},
                        std::shared_ptr<SimpleWeb::clipboard_peer_t> peer = {}, SimpleWeb::ClipboardTls *tls = nullptr) {
    std::promise<reply_t> reply;
    auto result = reply.get_future();
    const bool reading = std::string_view {method} == "GET";
    boost::asio::post(*https_server.io_service, [&, handler = https_server.resource.at(path).at(method),
                                                  reply = std::move(reply), closed = std::move(closed), peer = std::move(peer),
                                                  bytes, reading, transport_timeout, tls]() mutable {
      using Server = SimpleWeb::Server<SimpleWeb::ClipboardTestSocket>;
      const auto content = bytes ? std::string(bytes, 'x') : (reading ? "" : "write request\n");
      auto session = Server::make_session(*https_server.io_service, transport_timeout, std::move(closed), std::move(peer), content, tls);
      auto request = session->request;
      handler(Server::make_response(std::move(session), std::move(reply)), std::move(request));
    });
    return result;
  };
"""

DISPATCH_CHECKS = r"""
  using SimpleWeb::StatusCode;
  const auto take = [](auto &future) {
    assert(future.wait_for(1s) == std::future_status::ready);
    auto reply = future.get();
    const auto length = "\r\nContent-Length: " + std::to_string(reply.content.size()) + "\r\n";
    if (reply.headers.find(length) == std::string::npos) {
      std::cerr << "Incorrect Content-Length for status " << static_cast<int>(reply.status) << '\n';
      std::abort();
    }
    if (reply.status >= StatusCode::client_error_bad_request) {
      assert(reply.content.empty() && reply.close);
    }
    return reply;
  };
  if (mode.starts_with("teardown-")) {
    std::promise<void> registry_unlocked, session_released, release_join;
    auto wait_for_unlock = registry_unlocked.get_future();
    auto wait_for_release = session_released.get_future().share();
    auto wait_for_join = release_join.get_future();
    std::once_flag release_once;
    const auto signal_release = [&] {
      std::call_once(release_once, [&] { session_released.set_value(); });
    };
    std::thread::id join_thread;
    rtsp_stream::sessions.front() = {new stream::session_t, [&](auto *session) {
      join_thread = std::this_thread::get_id();
      signal_release();
      wait_for_join.wait();
      delete session;
    }};
    const bool recheck = mode == "teardown-recheck";
    std::future<reply_t> pending;
    if (recheck) {
      auto clipboard = send("GET");
      assert(recovery_entered.get_future().wait_for(2s) == std::future_status::ready);
      pending = send("POST");
      auto barrier = send("GET", "^/other$");
      take(barrier);
      clipboard_clock_t::elapsed += clipboard_clock_t::duration {251ms}.count();
      assert(take(clipboard).content.empty());
    } else {
      deny_direct_read = false;
    }

    std::thread teardown([&] {
      wait_for_unlock.wait();
      std::shared_ptr<stream::session_t> removed;
      {
        std::lock_guard lock {rtsp_stream::sessions_mutex};
        removed = std::move(rtsp_stream::sessions.front());
        rtsp_stream::sessions.clear();
      }
      removed.reset();
      signal_release();
    });
    {
      std::lock_guard lock {rtsp_stream::sessions_mutex};
      rtsp_stream::after_registry_unlock = [&] {
        registry_unlocked.set_value();
        wait_for_release.wait();
      };
    }
    if (recheck) {
      release_recovery.set_value();
    } else {
      pending = send(mode == "teardown-post" ? "POST" : "GET");
    }
    assert(wait_for_release.wait_for(2s) == std::future_status::ready);
    auto unrelated = send("GET", "^/other$");
    const auto teardown_id = teardown.get_id();
    const bool responsive = unrelated.wait_for(1s) == std::future_status::ready;
    release_join.set_value();
    teardown.join();
    const auto reply = take(pending);
    stop_server();
    assert(responsive && "Final session release blocked an unrelated HTTPS request");
    assert(join_thread == teardown_id);
    assert(reply.status == StatusCode::success_ok);
    return 0;
  }
  auto clipboard = send("GET");
  if (mode == "fresh-write-absent") {
    // Observe dispatch before advancing the clock or sending the paste.
    auto barrier = send("GET", "^/other$");
    take(barrier);
    const bool retry_started = clipboard.wait_for(0s) != std::future_status::ready;
    if (retry_started) {
      assert(recovery_entered.get_future().wait_for(1s) == std::future_status::ready);
    }
    auto write = send("POST");
    if (retry_started) {
      // The fake owner published text after the first read and holds rendering
      // during the retry. Let the queued paste reach its deadline.
      barrier = send("GET", "^/other$");
      take(barrier);
      clipboard_clock_t::elapsed += clipboard_clock_t::duration {30s}.count();
    }
    const auto read = take(clipboard);
    const auto written = take(write);
    if (retry_started) {
      release_recovery.set_value();
      assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
      std::cerr << "Absent Unicode started recovery. POST returned " << static_cast<int>(written.status)
                << " with " << writes << " clipboard writes.\n";
    }
    stop_server();
    assert(read.status == StatusCode::success_ok && read.content.empty());
    assert(!retry_started && written.status == StatusCode::success_ok && writes == 1);
    assert(token_queries == 0 && reads == 1 && closes == 2);
    return 0;
  }
  assert(recovery_entered.get_future().wait_for(2s) == std::future_status::ready);
  if (mode == "lookup-free-clipboard") {
    auto write = send("POST");
    assert(take(write).status == StatusCode::success_ok && writes == 1);
    assert(clipboard.wait_for(0s) == std::future_status::timeout);
    // Allow the recovery to exit without reading the clipboard the paste changed.
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {250ms}.count();
    assert(take(clipboard).content.empty());
    release_recovery.set_value();
    assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
    stop_server();
    return 0;
  }
  if (shutting_down) {
    auto pending = send("POST");
    auto unrelated = send("GET", "^/other$");
    assert(unrelated.wait_for(1s) == std::future_status::ready);
    auto stopped = std::async(std::launch::async, stop_server);
    const auto status = stopped.wait_for(1s);
    assert(status == std::future_status::ready && "Shutdown waited for GetClipboardData");
    stopped.get();
    // Both response owners must be released before the server goes away.
    for (auto *result : {&clipboard, &pending}) {
      assert(result->wait_for(0s) == std::future_status::ready);
      try {
        result->get();
        assert(false && "A clipboard request wrote during shutdown");
      } catch (const std::future_error &error) {
        assert(error.code() == std::future_errc::broken_promise);
      }
    }
    return 0;
  }
  const bool early = mode.starts_with("early-");
  if (early || mode.starts_with("fresh-")) {
    const auto check_expired = [&] {
      const auto expired = take(clipboard);
      assert(expired.status == StatusCode::success_ok && expired.content.empty() && opened);
    };
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {early ? 249ms : 251ms}.count();
    if (!early) {
      check_expired();
    }

    deny_direct_open = false;
    deny_direct_read = false;
    const bool writing = mode.find("-write-") != std::string_view::npos;
    auto fresh = send(writing ? "POST" : "GET");
    auto unrelated = send("GET", "^/other$");
    assert(take(unrelated).content == "other response");
    assert(fresh.wait_for(0s) == std::future_status::timeout && opened);

    const bool stalled = mode == "fresh-write-stalled";
    const auto wait = stalled ? 30s : 650ms - (early ? 249ms : 251ms);
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {wait}.count();
    if (early) {
      check_expired();
    }
    if (stalled) {
      assert(take(fresh).status == StatusCode::server_error_service_unavailable && opened);
      release_recovery.set_value();
      assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
      stop_server();
      assert(writes == 0);
      return 0;
    }
    release_recovery.set_value();
    const auto reply = take(fresh);
    assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
    stop_server();
    if (reply.status != StatusCode::success_ok) {
      std::cerr << "Queued request returned " << static_cast<int>(reply.status) << " with " << writes << " clipboard writes.\n";
      return 1;
    }
    assert(reply.content == (writing ? std::string {} : utf8_text));
    assert(writes == (writing ? 1u : 0u));
    return 0;
  }
  if (mode.starts_with("stream-")) {
    const bool replaced = mode == "stream-replaced";
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {300ms}.count();
    assert(take(clipboard).content.empty());
    deny_direct_read = false;
    auto read = send("GET");
    auto write = send("POST");
    auto unrelated = send("GET", "^/other$");
    assert(take(unrelated).content == "other response");
    assert(read.wait_for(0s) == std::future_status::timeout);
    assert(write.wait_for(0s) == std::future_status::timeout);
    // Keep the removed object alive to model other teardown owners.
    std::shared_ptr<stream::session_t> removed;
    {
      std::lock_guard lock {rtsp_stream::sessions_mutex};
      removed = rtsp_stream::sessions.front();
      rtsp_stream::sessions.erase(rtsp_stream::sessions.begin());
    }
    if (replaced) {
      auto disconnected = send("GET");
      assert(take(disconnected).status == StatusCode::client_error_forbidden);
    }
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {2700ms}.count();
    {
      std::lock_guard lock {rtsp_stream::sessions_mutex};
      rtsp_stream::sessions.push_back(std::make_shared<stream::session_t>());
    }
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {2s}.count();
    release_recovery.set_value();
    const auto read_reply = take(read);
    const auto write_reply = take(write);
    if (replaced) {
      assert(read_reply.status == StatusCode::client_error_forbidden && read_reply.content.empty());
      assert(write_reply.status == StatusCode::client_error_forbidden);
      assert(reads == 2 && writes == 0);
      auto fresh = send("GET");
      assert(take(fresh).content == utf8_text);
    } else {
      assert(read_reply.status == StatusCode::success_ok && read_reply.content == utf8_text);
      assert(write_reply.status == StatusCode::success_ok && writes == 1);
    }
    stop_server();
    return 0;
  }
  if (mode.starts_with("transport-")) {
    using SimpleWeb::clipboard_peer_t;
    const bool expired = mode == "transport-expired";
    const bool pipelined = mode.starts_with("transport-tls-pipelined");
    const bool probe_limit = mode.starts_with("transport-tls-pipelined-limit");
    const bool disconnected = mode == "transport-closed" || mode == "transport-tls-close" ||
                              (pipelined && mode.ends_with("-close"));
    auto next_request = "GET /other HTTP/1.1\r\nHost: localhost\r\nX-Test: " +
                              std::string((probe_limit ? 65 : 20) * 1024, 'x') + "\r\n\r\n";
    if (mode == "transport-tls-pipelined-limit-exact") {
      next_request.resize(64 * 1024 - 4);
      next_request += "\r\n\r\n";
    }
    std::optional<SimpleWeb::ClipboardTls> tls;
    if (mode.starts_with("transport-tls-")) {
      tls.emplace(*https_server.io_service);
    }
    auto peer = std::make_shared<clipboard_peer_t>(mode == "transport-readable" ? clipboard_peer_t::readable : clipboard_peer_t::silent);
    auto closed = std::make_shared<std::promise<void>>();
    auto shutdown = closed->get_future();
    auto write = send("POST", "^/actions/clipboard$", 0, expired ? 1 : 300, closed, peer, tls ? &*tls : nullptr);
    auto unrelated = send("GET", "^/other$");
    assert(take(unrelated).content == "other response");
    assert(opened && write.wait_for(0s) == std::future_status::timeout);
    if (expired) {
      assert(shutdown.wait_for(2s) == std::future_status::ready);
    }
    std::promise<void> resume_https;
    if (pipelined) {
      boost::asio::write(tls->client, boost::asio::buffer(next_request));
    }
    if (disconnected) {
      if (tls) {
        tls->close_notify();
      } else {
        *peer = clipboard_peer_t::closed;
      }
      // Hold completion on HTTPS until the reader releases the clipboard and a local copy wins it.
      boost::asio::post(*https_server.io_service, [resume = resume_https.get_future()] { resume.wait(); });
    }
    release_recovery.set_value();
    if (disconnected) {
      assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
      assert(!opened && shutdown.wait_for(0s) == std::future_status::timeout);
      text = L"newer local copy";
      resume_https.set_value();
    }
    assert(take(clipboard).content == utf8_text);
    const auto reply = take(write);
    stop_server();
    assert((!disconnected || text == L"newer local copy") && "Deferred paste overwrote a newer local copy");
    const bool rejected = expired || disconnected;
    assert(writes == (rejected ? 0u : 1u));
    assert(reply.status == (rejected ? StatusCode::client_error_request_timeout : StatusCode::success_ok));
    if (pipelined && !rejected) {
      assert(reply.prefetched.size() <= next_request.size());
      auto request = reply.prefetched;
      request.resize(next_request.size());
      boost::asio::read(tls->server, boost::asio::buffer(request.data() + reply.prefetched.size(),
                                                       request.size() - reply.prefetched.size()));
      assert(request == next_request);
    }
    return 0;
  }
  if (mode.starts_with("chained-")) {
    const bool resume_lookup = mode == "chained-lookup-repeat-return";
    const bool late_paste = mode == "chained-lookup-late-paste";
    const bool reads_only = mode.starts_with("chained-lookup-reads-only");
    const bool stalled_followup = mode == "chained-lookup-stalled" || late_paste || (hold_repeated_read && !resume_lookup);
    const bool retry_followup = mode == "chained-lookup-retry" || stalled_followup || reads_only || resume_lookup;
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {300ms}.count();
    assert(take(clipboard).content.empty());
    auto read = send("GET");
    std::future<reply_t> followup;
    if (delay_second_token_query) {
      followup = send("GET");
    }
    std::future<reply_t> write;
    if (!late_paste && !reads_only) {
      write = send("POST");
    }
    auto unrelated = send("GET", "^/other$");
    assert(take(unrelated).content == "other response");
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {350ms}.count();
    release_recovery.set_value();
    assert(second_recovery_entered.get_future().wait_for(1s) == std::future_status::ready);
    assert(read.wait_for(0s) == std::future_status::timeout);
    if (delay_second_token_query && !retry_followup) {
      deny_direct_read = false;
    }
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {400ms}.count();
    const auto expired = take(read);
    assert(expired.status == StatusCode::success_ok && expired.content.empty());
    unrelated = send("GET", "^/other$");
    take(unrelated);
    if (hold_repeated_read) {
      assert(direct_opens == 3 && followup.wait_for(0s) == std::future_status::timeout);
      if (resume_lookup) {
        deny_direct_read = false;
        release_second_recovery.set_value();
        assert(repeated_read_entered.get_future().wait_for(1s) == std::future_status::ready);
      } else {
        clipboard_clock_t::elapsed += clipboard_clock_t::duration {300ms}.count();
      }
      unrelated = send("GET", "^/other$");
      assert(unrelated.wait_for(1s) == std::future_status::ready && "A repeated clipboard read blocked HTTPS");
      assert(take(unrelated).content == "other response");
      if (resume_lookup) {
        assert(followup.wait_for(0s) == std::future_status::timeout);
        assert(write.wait_for(0s) == std::future_status::timeout);
        release_repeated_read.set_value();
      }
      assert(write.wait_for(1s) == std::future_status::ready && "The queued paste did not resume");
      const auto next = take(followup);
      assert(next.status == StatusCode::success_ok && next.content == (resume_lookup ? utf8_text : ""));
      assert(take(write).status == StatusCode::success_ok && writes == 1);
      assert(direct_opens == (resume_lookup ? 4u : 3u) + writes);
      if (!resume_lookup) {
        release_second_recovery.set_value();
      }
      assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
      stop_server();
      return 0;
    }
    if (reads_only) {
      assert(!opened && followup.wait_for(0s) == std::future_status::timeout);
      // The follow-up already missed. Make the next new read miss and the last read succeed.
      deny_direct_read = false;
      deny_next_direct_reads = 1;
      auto needs_retry = send("GET");
      auto fresh = send("GET");
      unrelated = send("GET", "^/other$");
      take(unrelated);
      clipboard_clock_t::elapsed += clipboard_clock_t::duration {251ms}.count();
      if (fresh.wait_for(1s) != std::future_status::ready) {
        std::cerr << "The readable GET waited past the short grace period during a stalled token lookup.\n";
        stop_server();
        release_second_recovery.set_value();
        assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
        return 1;
      }
      const auto direct = take(fresh);
      assert(direct.status == StatusCode::success_ok && direct.content == utf8_text);
      assert(followup.wait_for(0s) == std::future_status::timeout);
      assert(needs_retry.wait_for(0s) == std::future_status::timeout);
      if (mode == "chained-lookup-reads-only-expire") {
        const auto before = warnings;
        clipboard_clock_t::elapsed += clipboard_clock_t::duration {30s}.count();
        assert(take(followup).status == StatusCode::server_error_service_unavailable);
        assert(take(needs_retry).status == StatusCode::server_error_service_unavailable);
        assert(warnings == before + 2);
        release_second_recovery.set_value();
        assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
        stop_server();
        return 0;
      }
      deny_direct_read = true;
      release_second_recovery.set_value();
      for (auto *pending : {&followup, &needs_retry}) {
        const auto recovered = take(*pending);
        assert(recovered.status == StatusCode::success_ok && recovered.content == utf8_text);
      }
      stop_server();
      assert(token_queries == 4 && impersonations == 3 && writes == 0 && !opened && !token_open);
      return 0;
    }
    if (delay_second_token_query && !retry_followup) {
      const bool completed = followup.wait_for(0s) == std::future_status::ready &&
                             write.wait_for(0s) == std::future_status::ready;
      if (!completed) {
        clipboard_clock_t::elapsed += clipboard_clock_t::duration {30s}.count();
      }
      const auto next = take(followup);
      const auto written = take(write);
      const bool success = completed && next.status == StatusCode::success_ok && next.content == utf8_text &&
                           written.status == StatusCode::success_ok && writes == 1;
      if (!success) {
        std::cerr << "While token lookup was blocked, queued GET returned " << static_cast<int>(next.status)
                  << " with " << next.content.size() << " bytes and POST returned " << static_cast<int>(written.status)
                  << " with " << writes << " clipboard writes.\n";
      }
      stop_server();
      release_second_recovery.set_value();
      assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
      assert(token_queries == 2 && impersonations == 1 && !opened && !token_open);
      return success ? 0 : 1;
    }
    if (late_paste) {
      write = send("POST");
      unrelated = send("GET", "^/other$");
      take(unrelated);
    }
    assert(opened == !delay_second_token_query);
    assert(write.wait_for(0s) == std::future_status::timeout && writes == 0);
    if (retry_followup) {
      assert(followup.wait_for(0s) == std::future_status::timeout);
    }
    if (stalled_followup) {
      clipboard_clock_t::elapsed += clipboard_clock_t::duration {300ms}.count();
      const bool completed = write.wait_for(1s) == std::future_status::ready;
      if (!completed) {
        clipboard_clock_t::elapsed += clipboard_clock_t::duration {30s}.count();
      }
      const auto next = take(followup);
      const auto written = take(write);
      const bool success = completed && next.status == StatusCode::success_ok && next.content.empty() &&
                           written.status == StatusCode::success_ok && writes == 1;
      if (!success) {
        std::cerr << "While token lookup was blocked, queued GET returned " << static_cast<int>(next.status)
                  << " and POST returned " << static_cast<int>(written.status) << " with " << writes << " clipboard writes.\n";
      }
      release_second_recovery.set_value();
      assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
      stop_server();
      assert(token_queries == 2 && impersonations == 1 && !opened && !token_open);
      return success ? 0 : 1;
    }
    release_second_recovery.set_value();
    if (retry_followup) {
      const auto next = take(followup);
      assert(next.status == StatusCode::success_ok && next.content == utf8_text);
      assert(token_queries == 3 && impersonations == 2);
    }
    const auto written = take(write);
    stop_server();
    assert(written.status == StatusCode::success_ok && writes == 1);
    return 0;
  }
  if (mode.starts_with("paste-")) {
    const bool get_first = mode == "paste-get-first";
    const bool get_last = mode == "paste-get-last";
    paste_bytes = 1024 * 1024 + (mode != "paste-at-limit");
    std::future<reply_t> read;
    if (get_first || get_last) {
      deny_direct_read = false;
    }
    if (get_first) {
      read = send("GET");
    }
    auto write = send("POST", "^/actions/clipboard$", paste_bytes);
    if (get_last) {
      read = send("GET");
    }
    auto extra = send("POST");
    auto unrelated = send("GET", "^/other$");
    assert(take(unrelated).content == "other response");
    if (write.wait_for(0s) == std::future_status::ready) {
      std::cerr << "Solitary paste returned " << static_cast<int>(write.get().status) << " before recovery released the clipboard.\n";
      paste_bytes = 0;
      release_recovery.set_value();
      take(clipboard);
      stop_server();
      return 1;
    }
    assert(take(extra).status == StatusCode::server_error_service_unavailable);

    clipboard_clock_t::elapsed += clipboard_clock_t::duration {100ms}.count();
    release_recovery.set_value();
    const auto retried = take(clipboard);
    assert(retried.status == StatusCode::success_ok && retried.content == utf8_text);
    const auto written = take(write);
    if (read.valid()) {
      const auto reply = take(read);
      assert(reply.status == StatusCode::success_ok);
      assert(reply.content == (get_first ? utf8_text : std::string(paste_bytes, 'x')));
    }
    stop_server();
    assert(written.status == StatusCode::success_ok && writes == 1);
    return 0;
  }
  if (mode.ends_with("-expire")) {
    std::vector<std::future<reply_t>> writes_waiting;
    std::future<reply_t> queued_read, large_write;
    if (delay_retry_read) {
      large_write = send("POST", "^/actions/clipboard$", 700 * 1024);
      auto oversized = send("POST", "^/actions/clipboard$", 500 * 1024);
      queued_read = send("GET");
      for (int i = 0; i < 15; ++i) {
        writes_waiting.push_back(send("POST"));
      }
      assert(take(oversized).status == StatusCode::server_error_service_unavailable);
      assert(take(writes_waiting.back()).status == StatusCode::server_error_service_unavailable);
      assert(large_write.wait_for(0s) == std::future_status::timeout);
      assert(queued_read.wait_for(0s) == std::future_status::timeout);
    }
    assert(clipboard.wait_for(0s) == std::future_status::timeout);
    clipboard_clock_t::elapsed += clipboard_clock_t::duration {1s}.count();
    const auto expired = take(clipboard);
    assert(expired.status == StatusCode::success_ok && expired.content.empty());
    if (delay_retry_read) {
      auto unrelated = send("GET", "^/other$");
      assert(take(unrelated).content == "other response");
      assert(queued_read.wait_for(0s) == std::future_status::timeout);
      assert(large_write.wait_for(0s) == std::future_status::timeout);
      clipboard_clock_t::elapsed += clipboard_clock_t::duration {29s}.count();
      assert(take(queued_read).status == StatusCode::server_error_service_unavailable);
      assert(take(large_write).status == StatusCode::server_error_service_unavailable);
      writes_waiting.pop_back();
      for (auto &pending : writes_waiting) {
        assert(take(pending).status == StatusCode::server_error_service_unavailable);
      }
    }
    deny_direct_read = false;
    auto fresh = send("GET");
    release_recovery.set_value();
    assert(take(fresh).content == utf8_text);
    assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
    stop_server();
    assert(writes == 0 && reads == (delay_retry_read ? 3u : 2u));
    return 0;
  }
  const bool overlap = mode.starts_with("overlap-");
  std::future<reply_t> second_read, write;
  if (overlap) {
    deny_direct_read = false;
    deny_direct_open = false;
    second_read = send("GET");
    write = send("POST");
  }
  auto unrelated = send("GET", "^/other$");
  if (unrelated.wait_for(1s) != std::future_status::ready) {
    std::cerr << "The unrelated HTTPS request was blocked by clipboard recovery.\n";
    release_recovery.set_value();
    stop_server();
    return 1;
  }
  assert(unrelated.get().content == "other response");
  assert(clipboard.wait_for(0s) == std::future_status::timeout);
  if (mode.ends_with("-disconnect") || mode.ends_with("-revoke")) {
    connected = !mode.ends_with("-disconnect");
    authorized = !mode.ends_with("-revoke");
    const auto denied = connected ? StatusCode::client_error_unauthorized : StatusCode::client_error_forbidden;
    auto fresh = send("GET");
    assert(take(fresh).status == denied);
    release_recovery.set_value();
    const auto original = take(clipboard);
    assert(original.status == denied && original.content.empty());
    if (overlap) {
      assert(take(second_read).status == denied);
      assert(take(write).status == denied);
    }
    stop_server();
    assert(open_attempts == (overlap ? 2u : 1u));
    assert(reads == (overlap ? 2u : 1u));
    assert(writes == 0);
    return 0;
  }
  if (delay_token_query) {
    deny_direct_open = false;
    auto busy = send("GET");
    assert(take(busy).content.empty());
    assert(warnings == 1 && warning_messages.str() == "GetClipboardData(CF_UNICODETEXT) failed: 5");
    // Direct reads still complete while the one recovery slot is occupied.
    deny_direct_read = false;
    auto direct = send("GET");
    assert(direct.wait_for(1s) == std::future_status::ready && direct.get().content == utf8_text);
    text.clear();
    auto empty = send("GET");
    assert(empty.wait_for(1s) == std::future_status::ready && empty.get().content.empty());
    assert(warnings == 1);
  }
  const bool waited = !overlap || (second_read.wait_for(0s) == std::future_status::timeout &&
                                  write.wait_for(0s) == std::future_status::timeout);
  release_recovery.set_value();
  assert(clipboard.wait_for(1s) == std::future_status::ready);
  assert(clipboard.get().content == (delay_token_query ? std::string {} : utf8_text));
  if (delay_token_query) {
    assert(warnings == 2 && warning_messages.str().ends_with("OpenClipboard failed: 170"));
  }
  assert(token_queries == 1 && !impersonating && !token_open);
  assert(impersonations == (delay_token_query ? 0u : 1u));
  const auto expected_reads = delay_token_query ? 3u : (mode.ends_with("-busy") ? 1u : 2u);
  if (overlap) {
    assert(second_read.wait_for(1s) == std::future_status::ready);
    const auto second = second_read.get();
    assert(write.wait_for(1s) == std::future_status::ready);
    const auto written = write.get();
    if (!waited || second.status != SimpleWeb::StatusCode::success_ok || second.content != utf8_text ||
        written.status != SimpleWeb::StatusCode::success_ok || writes != 1) {
      std::cerr << "Overlapping GET returned " << second.content.size() << " bytes, POST returned "
                << static_cast<int>(written.status) << ", SetClipboardData was called " << writes << " time(s).\n";
      stop_server();
      return 1;
    }
  }
  stop_server();
  assert(reads == expected_reads + (overlap ? 1u : 0u));
  assert(closes == reads + writes);
  return 0;
}
"""

CHECKS = r"""
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view mode = argv[1];
  if (mode.starts_with("delayed-") || mode.starts_with("overlap-") || mode.starts_with("shutdown-") ||
      mode.starts_with("lookup-") || mode.starts_with("fresh-") || mode.starts_with("early-") ||
      mode.starts_with("transport-") ||
      mode.starts_with("paste-") || mode.starts_with("stream-") || mode.starts_with("teardown-") || mode.starts_with("chained-")) {
    const auto result = check_dispatch(mode);
    if (shutting_down && result == 0) {
      // The server and its route state have both been destroyed.
      release_recovery.set_value();
      assert(recovery_cleaned_up.get_future().wait_for(1s) == std::future_status::ready);
      assert(!opened && !locked && !token_open && writes == 0);
    }
    return result;
  }
  const bool interactive = mode == "interactive-miss" || mode == "interactive-lock";
  const bool slow_owner = mode == "slow-owner";
  const bool reported_timeout = mode == "reported-timeout" || mode == "reported-wait-timeout";
  const bool late_setup = mode == "late-setup";
  const bool missing_format = mode == "missing-format";
  deny_format_query = mode == "availability-denied";
  const bool recovered = mode == "retry" || mode == "retry-no-error" || deny_format_query;
  const bool direct_success = mode == "direct" || mode == "empty-text";
  system_user = !interactive;
  deny_direct_read = !direct_success && mode != "interactive-lock" && !missing_format;
  has_text = !missing_format && !slow_owner && !reported_timeout;
  session_id = mode == "session-zero" ? 0 : 7;
  read_duration_ms = slow_owner ? 100 : 0;
  impersonation_duration_ms = late_setup ? 100 : 0;
  if (slow_owner || mode == "retry-no-error" || missing_format || deny_format_query) {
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
  const bool skip_user = direct_success || interactive || session_id == 0 || slow_owner || reported_timeout || missing_format;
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
  } else if (repeat_read_error || missing_format) {
    assert(message == first_failure);
  }
}
"""


class WindowsClipboardTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        misc = (ROOT / "src/platform/windows/misc.cpp").read_text()
        start = misc.index("\nstatic std::string ensureCrLf(const std::string &utf8Str) {")
        clipboard_io = misc[start:]
        start = misc.index("\n  std::string\n    get_clipboard() {")
        adapter = misc[start:misc.index("\n  bool getFileVersionInfo(", start)]
        misc_header = (ROOT / "src/platform/windows/misc.h").read_text()
        start = misc_header.index("namespace platf {")
        declarations = misc_header[start:misc_header.index("  /// Interface resolved", start)] + "}\n"
        utility = (ROOT / "src/utility.h").read_text()
        start = utility.index("  template<class T>\n  class FailGuard")
        guard = utility[start:utility.index("\n  template<class T>\n  void append_struct", start)]
        task_pool = (ROOT / "src/task_pool.h").read_text().split("namespace task_pool_util {", 1)[1]
        thread_pool = (ROOT / "src/thread_pool.h").read_text().split("namespace thread_pool_util {", 1)[1]
        nvhttp = (ROOT / "src/nvhttp.cpp").read_text()
        prev_end = "\n    response->close_connection_after_response = true;\n  }"
        start = nvhttp.rindex(prev_end, 0, nvhttp.index("  void getClipboard(")) + len(prev_end)
        handler = nvhttp[start:nvhttp.index("\n  void setBitrate(", start)]
        handler = handler.replace("SimpleWeb::asio::steady_timer", "clipboard_timer_t")
        server = (ROOT / "src/nvhttp_server.h").read_text()
        start = server.index("    static bool request_content_expired(")
        transport_guard = server[start:server.index("\n  };", start)]
        http_fakes = HTTP_FAKES.replace("    // Request transport checks from nvhttp_server.h.", transport_guard)
        rtsp = (ROOT / "src/rtsp.cpp").read_text()
        start = rtsp.index("    std::vector<std::shared_ptr<stream::session_t>>\n      get_sessions_snapshot()")
        registry_queries = rtsp[start:rtsp.index("\n  private:", start)] + "}\n"
        start = nvhttp.index("    auto metrics_busy =")
        pool_setup = nvhttp[nvhttp.index("\n", start):nvhttp.index("    // Verify certificates", start)]
        start = nvhttp.index("    auto run_on_blocking_pool =")
        submit = nvhttp[start:nvhttp.index("    // Reserve before enqueueing", start)]
        start = nvhttp.index('    https_server.resource["^/cancel$"]["GET"]')
        end = nvhttp.index('    https_server.resource["^/bitrate$"]["GET"]', start)
        route = nvhttp[nvhttp.index("\n    };", start) + len("\n    };"):end]
        start = nvhttp.index("    metrics_route_pool.join();")
        shutdown = nvhttp[nvhttp.index("\n", start):nvhttp.index("    webrtc_stream::shutdown_all_sessions();", start)]
        dispatch = r"""
int check_dispatch(std::string_view mode) {
  const bool absent_format = mode == "fresh-write-absent";
  deny_direct_open = mode.ends_with("-busy") || mode == "delayed-token";
  deny_direct_read = !absent_format;
  has_text = !absent_format;
  publish_text_after_read = absent_format;
  if (mode.ends_with("-null") || absent_format) {
    direct_error = ERROR_SUCCESS;
  }
  slow_token_query = mode == "delayed-token";
  delay_token_query = slow_token_query || mode.starts_with("lookup-");
  delay_second_token_query = mode.starts_with("chained-lookup");
  hold_repeated_read = mode.starts_with("chained-lookup-repeat-");
  busy_followup = mode == "chained-lookup-repeat-open";
  delay_retry_read = !delay_token_query;
  shutting_down = mode.starts_with("shutdown-");
  observe_worker_exit = mode == "transport-closed" || mode == "transport-tls-close" ||
                        (mode.starts_with("transport-tls-pipelined") && mode.ends_with("-close")) || mode == "lookup-free-clipboard" || mode.ends_with("-expire") ||
                        mode.starts_with("fresh-") || mode.starts_with("early-") ||
                        (delay_second_token_query && mode != "chained-lookup-retry");
  if (mode == "stream-survives") {
    rtsp_stream::sessions.push_back(std::make_shared<stream::session_t>());
  }
  struct {
    std::map<std::string, std::map<std::string, std::function<void(resp_https_t, req_https_t)>>> resource;
    std::shared_ptr<SimpleWeb::io_context> io_service = std::make_shared<SimpleWeb::io_context>();
  } https_server;
"""
        temporary = tempfile.TemporaryDirectory(prefix="clipboard-test-")
        cls.addClassCleanup(temporary.cleanup)
        source = Path(temporary.name) / "test.cpp"
        cls.binary = Path(temporary.name) / "test.exe"
        source.write_text(FAKES + declarations + "\nnamespace util {\n" + guard + "}\n" +
                          clipboard_io + "\nnamespace platf {\n" + adapter + "}\n" +
                          "\nnamespace task_pool_util {" + task_pool +
                          "\nnamespace thread_pool_util {" + thread_pool +
                          http_fakes + registry_queries + "\n#define _WIN32\n" + handler + dispatch +
                          pool_setup + "[[maybe_unused]]\n" + submit + route + DISPATCH_SETUP +
                          "  const auto stop_server = [&] {\n"
                          "    https_server.io_service->stop();\n    https_io.join();\n" +
                          shutdown + "  };\n" + DISPATCH_CHECKS + CHECKS)
        subprocess.run(["c++", "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread", "-I", str(ROOT),
                        "-isystem", str(ROOT / "third-party/Simple-Web-Server"),
                        str(source), "-lssl", "-lcrypto", "-o", str(cls.binary)], check=True, timeout=30)

    def run_scenario(self, name, expected_exit=0):
        result = subprocess.run([str(self.binary), name], cwd=self.binary.parent,
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, expected_exit, result.stderr)

    def test_system_read_retries_as_session_user(self):
        for mode in ("retry", "retry-no-error"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_ambiguous_format_query_preserves_recovery(self):
        self.run_scenario("availability-denied")

    def test_absent_unicode_skips_recovery(self):
        self.run_scenario("missing-format")

    def test_absent_unicode_allows_paste_after_publication(self):
        self.run_scenario("fresh-write-absent")

    def test_paste_proceeds_during_token_lookup_with_free_clipboard(self):
        self.run_scenario("lookup-free-clipboard")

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
        for mode in ("retry-open-failure", "retry-same-failure"):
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

    def test_clipboard_operations_wait_for_recovery_to_release_clipboard(self):
        for mode in ("overlap-busy", "overlap-null"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_pending_clipboard_requests_recheck_stream_and_permissions(self):
        for mode in ("lookup-disconnect", "lookup-revoke", "overlap-disconnect", "overlap-revoke"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_pending_clipboard_requests_expire_and_reject_excess_work(self):
        for mode in ("lookup-expire", "overlap-expire"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_fresh_requests_survive_slow_rendering_after_get_expiry(self):
        for method in ("read", "write"):
            for failure in ("busy", "denied"):
                with self.subTest(method=method, failure=failure):
                    self.run_scenario(f"fresh-{method}-{failure}")

    def test_requests_queued_before_get_expiry_survive_slow_rendering(self):
        for method in ("read", "write"):
            for failure in ("busy", "null"):
                with self.subTest(method=method, failure=failure):
                    self.run_scenario(f"early-{method}-{failure}")

    def test_queued_requests_reject_a_replacement_stream(self):
        self.run_scenario("stream-replaced")

    def test_queued_requests_run_if_one_admitting_stream_remains(self):
        self.run_scenario("stream-survives")

    def test_final_session_release_stays_off_https(self):
        for mode in ("teardown-get", "teardown-post", "teardown-recheck"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_deferred_errors_and_direct_replies_have_content_length(self):
        for mode in ("overlap-revoke", "overlap-disconnect", "overlap-expire", "stream-survives"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_queued_paste_survives_a_second_retry(self):
        self.run_scenario("chained-retry")

    def test_queued_paste_requires_live_transport(self):
        for mode in ("transport-closed", "transport-live", "transport-readable"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_queued_paste_rejects_expired_content_transport(self):
        self.run_scenario("transport-expired")

    def test_deferred_paste_tls_close_notify(self):
        self.make_tls_certificate()
        self.run_scenario("transport-tls-close")

    def test_deferred_paste_tls_live_peer(self):
        self.make_tls_certificate()
        for mode in ("transport-tls-live", "transport-tls-pipelined"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_deferred_paste_tls_pipelined_close(self):
        self.make_tls_certificate()
        self.run_scenario("transport-tls-pipelined-close")

    def test_deferred_paste_tls_probe_limit(self):
        self.make_tls_certificate()
        for suffix in ("", "-exact", "-close"):
            with self.subTest(suffix=suffix):
                self.run_scenario("transport-tls-pipelined-limit" + suffix)

    def make_tls_certificate(self):
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-noenc", "-days", "1",
                        "-subj", "/CN=clipboard-test", "-out", "clipboard-test-cert", "-keyout", "clipboard-test-private"],
                       cwd=self.binary.parent, capture_output=True, check=True, timeout=10)

    def test_deferred_read_does_not_block_https_again(self):
        for mode in ("chained-lookup-repeat-data", "chained-lookup-repeat-open", "chained-lookup-repeat-return"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_queued_read_and_paste_resume_during_stalled_second_lookup(self):
        self.run_scenario("chained-lookup")

    def test_queued_read_can_retry_after_stalled_second_lookup_returns(self):
        self.run_scenario("chained-lookup-retry")

    def test_readable_get_can_pass_misses_during_stalled_lookup(self):
        self.run_scenario("chained-lookup-reads-only")

    def test_expired_queued_misses_preserve_their_warning(self):
        self.run_scenario("chained-lookup-reads-only-expire")

    def test_queued_paste_survives_a_stalled_lookup_and_failed_read(self):
        for mode in ("chained-lookup-stalled", "chained-lookup-late-paste"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_follow_up_wait_is_bounded_when_rendering_stalls(self):
        self.run_scenario("fresh-write-stalled")

    def test_solitary_paste_can_exceed_pending_byte_budget(self):
        for mode in ("paste-at-limit", "paste-over-limit"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_bodyless_get_and_one_large_paste_fit_in_either_order(self):
        for mode in ("paste-get-first", "paste-get-last"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)

    def test_shutdown_drops_responses_without_waiting_for_delayed_rendering(self):
        for mode in ("shutdown-busy", "shutdown-null"):
            with self.subTest(mode=mode):
                self.run_scenario(mode)
