"""Compose listener startup and launch code with deterministic I/O adapters."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def section(source, start, end, offset=0):
    first = source.index(start, offset)
    return source[first:source.index(end, first + len(start))]


TLS_PROGRAM = r'''
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include "src/startup_retry.h"

using namespace std::literals;
namespace fs = std::filesystem;
struct Log { auto &operator<<(const auto &) { return *this; } } log_sink;
#define BOOST_LOG(level) log_sink

std::string read(const std::string &path) {
  std::ifstream file(path);
  std::string contents;
  if (!std::getline(file, contents)) throw std::runtime_error("TLS file unavailable");
  return contents;
}

namespace config {
  struct { std::string pkey = "credentials/host.key", cert = "credentials/host.crt"; } nvhttp;
}

void write_pair(std::string_view id) {
  std::ofstream(config::nvhttp.pkey) << id;
  std::ofstream(config::nvhttp.cert) << id;
}

// The selector and writer are independent of the TLS filesystem. An existing
// UUID represents an identity already selected from the primary or backup.
namespace statefile {
  enum class pairing_initialization_e { initialized, already_initialized, selection_failed, write_failed };
  enum class Storage { writable, write_denied, selection_denied };
  Storage storage = Storage::writable;
  std::string identity;
  unsigned writes = 0;
  bool secure_private_directory(const std::string &) { return true; }
  auto initialize_pairing_state() {
    using Result = pairing_initialization_e;
    if (storage == Storage::selection_denied) return Result::selection_failed;
    if (!identity.empty()) return Result::already_initialized;
    if (storage == Storage::write_denied) return Result::write_failed;
    identity = "new-host";
    ++writes;
    return Result::initialized;
  }
}

namespace boost::asio::ssl {
  struct context {
    enum Method { tls_server };
    enum Format { pem };
    explicit context(Method) {}
    std::string cert, key;
    void use_certificate_chain_file(const std::string &file) { cert = read(file); }
    void use_private_key_file(const std::string &file, Format) { key = read(file); }
    const context *native_handle() const { return this; }
  };
}
[[maybe_unused]] int SSL_CTX_check_private_key(const boost::asio::ssl::context *tls) {
  return tls->cert == tls->key;
}

namespace file_handler {
  bool fail_cert_once = false;
  int write_file(const char *path, const std::string &contents) {
    if (path == config::nvhttp.cert && std::exchange(fail_cert_once, false)) return -1;
    return (std::ofstream(path) << contents) ? 0 : -1;
  }
  std::string read_file(const char *path) {
    return fs::exists(path) ? read(path) : "";
  }
}

namespace util {
  template<class F> struct fail_guard {
    F rollback;
    bool active = true;
    ~fail_guard() { if (active) rollback(); }
    void disable() { active = false; }
  };
}

namespace http { unsigned generated = 0; }
namespace crypto {
  struct credentials { std::string x509, pkey; };
  credentials gen_creds(std::string_view, int) {
    assert(!statefile::identity.empty());
    ++http::generated;
    return {"generated", "generated"};
  }
}

namespace http {
  int create_creds(const std::string &, const std::string &);
  @HTTP_PRIVATE@
  int init() {
    const bool clean_slate = false;
@HTTP_INIT@
  }
  @HTTP_FINISH@
  @TLS_GENERATE@
}

struct Shutdown {
  unsigned waits = 0;
  bool stopped = false;
  std::function<void()> on_wait;
  bool peek() const { return stopped; }
  bool view(std::chrono::seconds delay) {
    assert(delay == startup::retry_delay);
    ++waits;
    if (on_wait) on_wait();
    return stopped || waits == 3;
  }
};

struct https_server_t {
  std::string id;
  explicit https_server_t(std::string id): id(std::move(id)) {}
  https_server_t(const std::string &cert, const std::string &key): id(read(cert)) {
    if (id != read(key)) throw std::runtime_error("TLS pair mismatch");
  }
};
bool temp_available = false;
unsigned temp_attempts = 0;
std::unique_ptr<https_server_t> make_bootstrap_config_server() {
  ++temp_attempts;
  if (!temp_available) throw std::runtime_error("temporary directory unavailable");
  return std::make_unique<https_server_t>("temporary");
}

void start_configuration(Shutdown *shutdown_event, std::string &served_id) {
@CONFIG_RETRY@
  served_id = server.id;
}

int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view test = argv[1];
  using namespace statefile;
  fs::create_directory("credentials");
  if (test == "ExistingTlsOnEntry") {
    identity = "existing-host";
    write_pair("existing");
    assert(http::init() == 0);
    Shutdown shutdown;
    std::string served_id;
    start_configuration(&shutdown, served_id);
    assert(served_id == "existing" && !temp_attempts && !shutdown.waits);
    assert(identity == "existing-host" && writes == 0 && http::generated == 0);
    return 0;
  }
  if (test == "HealthyWithoutTemp") {
    assert(http::init() == 0);
    Shutdown shutdown;
    std::string served_id;
    start_configuration(&shutdown, served_id);
    assert(served_id == "generated" && !temp_attempts && !shutdown.waits && writes == 1);
    return 0;
  }

  storage = test == "BackupReturnsWithTls" || test == "SelectionRetry"
    ? Storage::selection_denied : Storage::write_denied;
  assert(http::init() == 0);
  assert(identity.empty() && !fs::exists(config::nvhttp.pkey));

  if (test == "NoTempAfterRecovery" || test == "DelayedWrite" || test == "SelectionRetry") {
    Shutdown shutdown;
    std::string served_id;
    shutdown.on_wait = [&] {
      storage = Storage::writable;
      assert(http::finish_pairing_bootstrap());
    };
    start_configuration(&shutdown, served_id);
    assert(served_id == "generated" && temp_attempts == 1 && shutdown.waits == 1);
    assert(writes == 1 && http::generated == 1);
  } else if (test == "FailedTlsWriteRecovers") {
    storage = Storage::writable;
    file_handler::fail_cert_once = true;
    assert(!http::finish_pairing_bootstrap());
    assert(!fs::exists(config::nvhttp.pkey) && !fs::exists(config::nvhttp.cert));
    assert(writes == 1 && http::generated == 1);
    assert(http::finish_pairing_bootstrap());
    assert(writes == 1 && http::generated == 2);
    assert(read(config::nvhttp.cert) == "generated" && read(config::nvhttp.pkey) == "generated");
  } else if (test == "TemporaryWhilePending" || test == "ShutdownBeforeRecovery") {
    temp_available = test == "TemporaryWhilePending";
    Shutdown shutdown;
    shutdown.on_wait = [&] { shutdown.stopped = true; };
    std::string served_id;
    start_configuration(&shutdown, served_id);
    assert(served_id == (temp_available ? "temporary" : ""));
    assert(shutdown.waits == (temp_available ? 0 : 1));
    assert(identity.empty() && !fs::exists(config::nvhttp.pkey));
  } else {
    assert(test == "BackupReturnsWithTls" || test == "PrimaryAndTlsReturn" ||
           test == "OnlyTlsReturns" || test == "IncompleteTls");
    storage = Storage::writable;
    if (test == "BackupReturnsWithTls" || test == "PrimaryAndTlsReturn") identity = "restored-host";
    const auto original_identity = identity;
    if (test == "IncompleteTls") {
      std::ofstream(config::nvhttp.pkey) << "restored";
      assert(!http::finish_pairing_bootstrap());
      assert(!fs::exists(config::nvhttp.cert) && read(config::nvhttp.pkey) == "restored");
      std::ofstream(config::nvhttp.cert) << "mismatched";
      assert(!http::finish_pairing_bootstrap());
      assert(read(config::nvhttp.cert) == "mismatched");
      assert(identity.empty() && writes == 0);
    }
    write_pair("restored");
    assert(http::finish_pairing_bootstrap());
    assert(read(config::nvhttp.cert) == "restored" && read(config::nvhttp.pkey) == "restored");
    assert(identity == original_identity && writes == 0 && http::generated == 0);
    Shutdown shutdown;
    std::string served_id;
    start_configuration(&shutdown, served_id);
    assert(served_id == "restored" && temp_attempts == 0);
  }
}
'''


LAUNCH_PROGRAM = r'''
#include <atomic>
#include <cassert>
#include <map>
#include <memory>
#include <string>
#include <string_view>

std::atomic_bool listening {false};
unsigned executions = 0, detached = 0, terminations = 0, admitted = 0;
bool stop_after_execute = false;
namespace rtsp_stream {
  struct Server {
@LISTENING_ACCESSOR@
  } server;
@LISTENER_READY@
  bool launch_session_raise(const auto &) {
@SESSION_GATE@
    ++admitted;
    return true;
  }
}
namespace proc {
  constexpr int terminate_app_id = 2;
  struct {
    void terminate(bool, bool, bool, bool, bool = false) { ++terminations; }
    int execute(int, const auto &, bool) {
      ++executions;
      ++detached;
      if (stop_after_execute) listening = false;
      return 0;
    }
  } proc;
}
struct Tree {
  std::map<std::string, int> values;
  void put(const char *key, int value) { values[key] = value; }
  void put(const char *, const char *) {}
};
constexpr std::string_view TERMINATE_APP_UUID = "terminate";
void launch(Tree &tree, int appid) {
  const std::string appuuid_str;
  const bool is_input_only = false;
  const auto launch_session = std::make_shared<int>(1);
  const auto requested_app = std::make_shared<int>(1);
@LAUNCH_GATE@
  }
@APP_EXECUTE@
  tree.put("root.<xmlattr>.status_code", 200);
  tree.put("root.gamesession", 1);
@FINAL_ADMISSION@
}
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view test = argv[1];
  Tree response;
  if (test == "ExplicitTeardown") {
    launch(response, proc::terminate_app_id);
    assert(response.values.at("root.<xmlattr>.status_code") == 410);
    assert(!executions && !detached && terminations == 1 && !admitted);
  } else if (test == "BlockedLaunch") {
    launch(response, 1);
    assert(response.values.at("root.<xmlattr>.status_code") == 409);
    assert(response.values.at("root.gamesession") == 0);
    assert(!executions && !detached && !terminations && !admitted);
  } else {
    assert(test == "ListeningLaunch" || test == "StoppedBeforeAdmission");
    listening = true;
    stop_after_execute = test == "StoppedBeforeAdmission";
    launch(response, 1);
    assert(response.values.at("root.<xmlattr>.status_code") == (stop_after_execute ? 409 : 200));
    assert(response.values.at("root.gamesession") == (stop_after_execute ? 0 : 1));
    assert(executions == 1 && detached == 1);
    assert(terminations == unsigned(stop_after_execute) && admitted == unsigned(!stop_after_execute));
  }
}
'''


TLS_CASES = (
    "ExistingTlsOnEntry", "HealthyWithoutTemp", "NoTempAfterRecovery", "TemporaryWhilePending", "ShutdownBeforeRecovery",
    "DelayedWrite", "SelectionRetry", "BackupReturnsWithTls", "PrimaryAndTlsReturn", "OnlyTlsReturns",
    "IncompleteTls", "FailedTlsWriteRecovers",
)
LAUNCH_CASES = ("BlockedLaunch", "ListeningLaunch", "StoppedBeforeAdmission", "ExplicitTeardown")


def make_program(read_source, group):
    if group == "tls":
        http = read_source("httpcommon.cpp")
        config = read_source("confighttp.cpp")
        return (TLS_PROGRAM
                .replace("@HTTP_PRIVATE@", section(http, "  namespace {\n", "\n#ifdef _WIN32", http.index("namespace http {")))
                .replace("@HTTP_INIT@", section(http, "    const bool has_key", "\n  }", http.index("  int init()")))
                .replace("@HTTP_FINISH@", section(http, "  bool pairing_bootstrap_pending", "  void refresh_origin_acl"))
                .replace("@TLS_GENERATE@", section(http, "  int create_creds(", "  bool download_file("))
                .replace("@CONFIG_RETRY@", section(config, "\n\n", "    configure_https_listener_diagnostics(", config.index("    auto address_family =", config.index("  void start() {")))))

    nvhttp = read_source("nvhttp.cpp")
    rtsp = read_source("rtsp.cpp")
    permission = nvhttp.index("permission_denied_status_message(verified_client, perm_label)", nvhttp.index("      auto required_perm = PERM::launch;"))
    guard_end = nvhttp.index("\n      }\n", permission) + len("\n      }\n")
    admission = nvhttp.rindex("      if (!rtsp_stream::launch_session_raise(launch_session)) {")
    listening_accessor = section(rtsp, "    bool is_listening() const {", "\n\n") if "    bool is_listening() const {" in rtsp else ""
    listener_ready = section(rtsp, "  bool listener_ready() {", "\n\n") if "  bool listener_ready() {" in rtsp else ""
    return (LAUNCH_PROGRAM
            .replace("@LISTENING_ACCESSOR@", listening_accessor)
            .replace("@LISTENER_READY@", listener_ready)
            .replace("@SESSION_GATE@", section(rtsp, "        if (!listening.load", "        const auto now", rtsp.index("    bool session_raise(")))
            .replace("@LAUNCH_GATE@", nvhttp[guard_end:nvhttp.index("\n        if (\n          current_appid > 0", guard_end)])
            .replace("@APP_EXECUTE@", section(nvhttp, "          auto err = proc::proc.execute", "\n        }\n      } else"))
            .replace("@FINAL_ADMISSION@", nvhttp[admission:nvhttp.index("\n      }", admission) + len("\n      }")]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c++")
    parser.add_argument("--case", choices=TLS_CASES + LAUNCH_CASES)
    parser.add_argument("--revision", help="Read the tested source from a local Git revision")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]

    def read_source(name):
        path = f"src/{name}"
        if args.revision:
            return subprocess.check_output(["git", "-C", str(root), "show", f"{args.revision}:{path}"], text=True)
        return (root / path).read_text()

    with tempfile.TemporaryDirectory(prefix="listener-recovery-") as directory:
        build = Path(directory)
        for group, cases in (("tls", TLS_CASES), ("launch", LAUNCH_CASES)):
            selected = [case for case in cases if not args.case or case == args.case]
            if not selected:
                continue
            source = build / f"{group}.cpp"
            source.write_text(make_program(read_source, group))
            binary = build / f"{group}.exe"
            subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror",
                            "-I", str(root), str(source), "-o", str(binary)], check=True)
            for case in selected:
                work = build / case
                work.mkdir()
                subprocess.run([str(binary), case], cwd=work, check=True)
                print(f"PASS: {case}", flush=True)


if __name__ == "__main__":
    main()
