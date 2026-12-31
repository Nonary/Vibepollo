"""Compose listener startup and launch code with deterministic I/O adapters."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def section(source, start, end, offset=0):
    first = source.index(start, offset)
    return source[first:source.index(end, first + len(start))]


TLS_PROGRAM = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "src/https_listener_startup.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <stdio.h>
#endif

using namespace std::literals;
struct Log { auto &operator<<(const auto &) { return *this; } } log_sink;
#define BOOST_LOG(level) log_sink

std::string read(const std::string &path) {
  std::ifstream file(path);
  std::string contents;
  if (!std::getline(file, contents)) throw std::runtime_error("TLS file unavailable");
  return contents;
}

namespace config {
  struct { std::string pkey = "profile/host-private", cert = "profile/host-public"; } nvhttp;
}

void write_pair(std::string_view id) {
  std::ofstream(config::nvhttp.pkey) << id;
  std::ofstream(config::nvhttp.cert) << id;
}

// Run restores at precise I/O boundaries without relying on thread timing or
// the account running the tests being subject to directory permissions.
std::function<void()> before_lock, during_generation, before_publish, before_certificate;
bool deny_after_key = false;
bool links_unsupported = false;
namespace fs {
  using namespace std::filesystem;
  bool remove(const path &target, std::error_code &ec) {
    if (deny_after_key && std::filesystem::exists(config::nvhttp.pkey)) {
      ec = std::make_error_code(std::errc::permission_denied);
      return false;
    }
    return std::filesystem::remove(target, ec);
  }
  void create_hard_link(const path &source, const path &target, std::error_code &ec) {
    if (target == config::nvhttp.pkey && before_publish) before_publish();
    if (target == config::nvhttp.cert && before_certificate) before_certificate();
    if (links_unsupported) {
      ec = std::make_error_code(std::errc::operation_not_supported);
      return;
    }
    std::filesystem::create_hard_link(source, target, ec);
  }
}

namespace file_handler {
  @PUBLISH@
  std::error_code publish_no_replace(const fs::path &source, const fs::path &target) {
    if (deny_after_key && target == config::nvhttp.cert) return std::make_error_code(std::errc::permission_denied);
    return native_publish_no_replace(source, target);
  }
  bool fail_cert_once = false;
  int write_file(const char *path, const std::string &contents) {
    if (path == config::nvhttp.pkey && before_publish) before_publish();
    if (path == config::nvhttp.cert && before_certificate) before_certificate();
    if (path == config::nvhttp.cert && deny_after_key) return -1;
    if (std::string_view(path).starts_with(config::nvhttp.cert) && std::exchange(fail_cert_once, false)) return -1;
    return (std::ofstream(path) << contents) ? 0 : -1;
  }
  std::string read_file(const char *path) {
    return fs::exists(path) ? read(path) : "";
  }
}

namespace util {
  struct hex {
    std::string value;
    std::string to_string() const { return value; }
  };
  template<class F> struct fail_guard {
    F rollback;
    bool active = true;
    ~fail_guard() { if (active) rollback(); }
    void disable() { active = false; }
  };
}

namespace uuid_util {
  struct uuid_t {
    static uuid_t generate() { return {}; }
    std::string string() const { return "new-host"; }
  };
}
namespace nvhttp::state_policy {
  @METADATA@
  bool normalize_snapshot(nlohmann::json &) { return true; }
  @SNAPSHOT@
}

// The selector and writer are independent of the TLS filesystem. An existing
// UUID represents an identity already selected from the primary or backup.
namespace statefile {
  @STATE_DECL@
  enum class json_load_result_e { missing, loaded, failed };
  enum class Storage { writable, write_denied, selection_denied, missing_on_readback };
  Storage storage = Storage::writable;
  std::string identity;
  unsigned writes = 0;
  unsigned selections = 0;
  std::function<void()> on_selection;
  bool secure_private_directory(const std::string &) { return true; }
  std::mutex &state_mutex() {
    static std::mutex mutex;
    if (before_lock) before_lock();
    return mutex;
  }
  namespace pt { struct ptree {}; }
  auto load_primary_state(pt::ptree &) {
    ++selections;
    if (on_selection) on_selection();
    if (storage == Storage::selection_denied) return json_load_result_e::failed;
    return identity.empty() ? json_load_result_e::missing : json_load_result_e::loaded;
  }
  std::string sunshine_state_path() { return "state.json"; }
  std::string sunshine_state_backup_path() { return "state.json.bak"; }
  auto load_json(const std::string &, nlohmann::json &tree) {
    if (storage == Storage::missing_on_readback) return json_load_result_e::missing;
    tree["root"]["uniqueid"] = identity;
    return json_load_result_e::loaded;
  }
  std::function<void()> during_write;
  void write_json_atomic_direct(const std::string &path, const nlohmann::json &tree) {
    if (storage == Storage::write_denied) throw std::runtime_error("write denied");
    std::ofstream(path) << tree.at("root").at("uniqueid").get<std::string>();
    if (during_write) during_write();
  }
  @CREATE_SNAPSHOT@
  void write_primary_json(const nlohmann::json &tree, bool create_only) {
    if (create_only) create_pairing_snapshot(sunshine_state_path(), tree);
    else write_json_atomic_direct(sunshine_state_path(), tree);
    identity = tree.at("root").at("uniqueid");
    ++writes;
  }
  @STATE_INIT@
}

namespace nvhttp {
  @RECOVERY_STATE@
  @RECOVERY_CONTROL@
  unsigned loads = 0;
  bool load_state() {
    ++loads;
    auto parse_state = [](const auto &tree) -> std::optional<bool> {
      if (tree.contains("root") && tree["root"].contains("uniqueid")) return true;
      return std::nullopt;
    };
    nlohmann::json tree;
    @SELECTION@
    return true;
  }
  struct RecoveryShutdown {
    std::chrono::seconds elapsed {};
    bool view(std::chrono::seconds delay) {
      assert(pairing_initialization_available());
      // Confirm just as the retry interval reaches its five-minute cap.
      if (elapsed == 465s) {
        assert(initialize_pairing());
        assert(!pairing_initialization_available() && !initialize_pairing());
      }
      elapsed += delay;
      return elapsed > 465s + 1s;
    }
  };
  void recover(RecoveryShutdown *shutdown_event) {
    @STATE_WAIT@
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

namespace http { unsigned generated = 0; }
namespace crypto {
  using sha256_t = std::string;
  sha256_t hash(const std::string &bytes) { return bytes; }
  struct creds_t { std::string x509, pkey; };
  creds_t gen_creds(std::string_view, int) {
    assert(!statefile::identity.empty());
    ++http::generated;
    if (during_generation) during_generation();
    return {"generated", "generated"};
  }
}

namespace http {
  bool finish_pairing_bootstrap();
  @HTTP_PRIVATE@
  @TLS_GENERATE@
  int init() {
    const bool clean_slate = false;
@HTTP_INIT@
  }
  @HTTP_FINISH@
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

  struct { unsigned short port = 47990; } config;
  struct Io {
    unsigned runs = 0;
    void run() { ++runs; }
  } io;
  Io *io_service = &io;
  bool open = false;
  unsigned attempts = 0;
  void start(auto ready) {
    assert(!open);
    open = true;
    if (++attempts == 1) {
      throw boost::system::system_error(make_error_code(boost::system::errc::address_in_use));
    }
    ready(config.port);
  }
  void stop() { open = false; }
};
bool temp_available = false;
unsigned temp_attempts = 0;
std::unique_ptr<https_server_t> make_bootstrap_config_server() {
  ++temp_attempts;
  if (!temp_available) throw std::runtime_error("temporary directory unavailable");
  return std::make_unique<https_server_t>("temporary");
}

namespace platf { void set_thread_name(std::string_view) {} }
std::string get_web_ui_url() { return {}; }
void start_configuration(Shutdown *shutdown_event, std::string &served_id, bool conflict = false) {
  using namespace confighttp;
@CONFIG_RETRY@
  served_id = server.id;
  if (conflict) {
@CONFIG_LISTENER@
    accept_and_run();
    assert(server.attempts == 2 && server.io.runs == 1);
  }
}

int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string_view test = argv[1];
  using namespace statefile;
  fs::create_directory("profile");
  if (test == "InFlightPairAtShutdown") {
    std::mutex pairing_sessions_mutex;
    std::vector<int> map_id_sess;
    // stop() prevents new dispatch but an already executing pair handler
    // can store the deferred PIN response up to the point that join returns.
    struct Listener {
      std::function<void()> finish;
      void join() { finish(); }
    } ssl {[] {}}, tcp {[&] {
      std::lock_guard lock(pairing_sessions_mutex);
      map_id_sess.push_back(1);
    }};
    @PAIR_SHUTDOWN@
    assert(map_id_sess.empty());
    return 0;
  }
  if (test == "FreshInstallBindConflict") {
    assert(http::init() == 0 && writes == 1);
    Shutdown shutdown;
    shutdown.on_wait = [&] {
      // NVHTTP starts after the UI's first bind attempt and before its retry.
      assert(!shutdown.peek() && nvhttp::load_state());
    };
    std::string served_id;
    start_configuration(&shutdown, served_id, true);
    assert(shutdown.waits == 1 && nvhttp::loads == 1 && served_id == "generated");
    assert(http::init() == 0 && nvhttp::load_state());
    assert(identity == "new-host" && writes == 1 && http::generated == 1);
    return 0;
  }
  if (test == "ConfirmedRecoveryDuringBackoff") {
    write_pair("existing");
    assert(http::init() == 0 && identity.empty());
    assert(!nvhttp::pairing_initialization_available() && !nvhttp::initialize_pairing());
    nvhttp::RecoveryShutdown shutdown;
    nvhttp::recover(&shutdown);
    assert(shutdown.elapsed == 466s && nvhttp::loads == 7);
    assert(identity == "new-host" && writes == 1 && !nvhttp::pairing_initialization_available());
    return 0;
  }
  if (test == "RecoveryRechecksSelection") {
    write_pair("existing");
    assert(!nvhttp::load_state() && nvhttp::pairing_initialization_available());
    storage = Storage::selection_denied;
    assert(!nvhttp::initialize_pairing() && !nvhttp::load_state());
    assert(!nvhttp::pairing_initialization_available() && writes == 0);
    storage = Storage::writable;
    assert(!nvhttp::load_state() && nvhttp::pairing_initialization_available());
    identity = "restored";
    assert(!nvhttp::initialize_pairing() && nvhttp::load_state());
    assert(!nvhttp::pairing_initialization_available() && identity == "restored" && writes == 0);
    return 0;
  }
  links_unsupported = test == "RestartWithoutHardLinks" || test == "RestoreWithoutHardLinks";
  if (test == "RestoreWithoutHardLinks") {
    before_publish = [] { write_pair("restored"); };
    assert(http::init() == 0 && !http::pairing_bootstrap_pending());
    assert(read(config::nvhttp.pkey) == "restored" && read(config::nvhttp.cert) == "restored");
    assert(std::distance(fs::directory_iterator("profile"), fs::directory_iterator{}) == 2);
    return 0;
  }
  if (test == "RestartAfterKeyPublication" || test == "RestartWithoutHardLinks") {
    if (!fs::exists(config::nvhttp.pkey)) {
      deny_after_key = true;
      assert(http::init() == 0 && http::pairing_bootstrap_pending());
      assert(writes == 1 && fs::exists(config::nvhttp.pkey) && !fs::exists(config::nvhttp.cert));
    } else {
      identity = "new-host";
      assert(http::init() == 0 && !http::pairing_bootstrap_pending());
      assert(read(config::nvhttp.cert) == "generated" && writes == 0 && http::generated == 0);
      assert(std::distance(fs::directory_iterator("profile"), fs::directory_iterator{}) == 2);
    }
    return 0;
  }
  if (test == "FirstTlsWriteFailure") {
    file_handler::fail_cert_once = true;
    assert(http::init() == 0 && http::pairing_bootstrap_pending());
    assert(writes == 1 && !fs::exists(config::nvhttp.pkey) && !fs::exists(config::nvhttp.cert));
    assert(http::finish_pairing_bootstrap() && !http::pairing_bootstrap_pending());
    assert(writes == 1 && http::generated == 2);
    return 0;
  }
  if (test == "RestoreDuringFirstSelection") {
    before_lock = [] { write_pair("restored"); };
    assert(http::init() == 0 && !http::pairing_bootstrap_pending());
    assert(identity.empty() && writes == 0 && http::generated == 0);
    assert(read(config::nvhttp.cert) == "restored" && read(config::nvhttp.pkey) == "restored");
    return 0;
  }
  if (test == "BackupDuringFirstWrite") {
    during_write = [] { std::ofstream(sunshine_state_backup_path()) << "backup-host"; };
    assert(initialize_pairing_state() != pairing_initialization_e::initialized);
    assert(writes == 0 && !fs::exists(sunshine_state_path()) && read(sunshine_state_backup_path()) == "backup-host");
    return 0;
  }
  if (test == "ConcurrentFirstWrite") {
    // Both installers selected an absent primary. The other one commits
    // while this one is staging its first identity.
    during_write = [] {
      identity = "other-host";
      std::ofstream(sunshine_state_path()) << identity;
    };
    assert(initialize_pairing_state() != pairing_initialization_e::initialized);
    assert(identity == "other-host" && writes == 0 && read(sunshine_state_path()) == identity);
    return 0;
  }
  if (test == "IdentityRestoredBeforeCommit") {
    const auto restore = [] {
      statefile::identity = "restored-host";
      return false;  // TLS files have not arrived yet.
    };
    assert(initialize_pairing_state(restore) == pairing_initialization_e::selection_failed);
    assert(initialize_pairing_state() == pairing_initialization_e::already_initialized);
    assert(identity == "restored-host" && writes == 0);
    return 0;
  }
  if (test == "MissingAfterSelection") {
    identity = "restored-host";
    storage = Storage::missing_on_readback;
    assert(!nvhttp::load_state() && !nvhttp::pairing_initialization_available());
    assert(initialize_pairing_state() == pairing_initialization_e::selection_failed);
    assert(identity == "restored-host" && writes == 0);
    storage = Storage::writable;
    assert(nvhttp::load_state());
    return 0;
  }
  if (test == "TlsRestoredBeforeCommit") {
    on_selection = [] { if (selections == 2) write_pair("restored"); };
    assert(http::init() == 0 && !http::pairing_bootstrap_pending());
    assert(identity.empty() && writes == 0 && http::generated == 0);
    return 0;
  }
  if (test == "TlsDisappearsBetweenRetries") {
    std::ofstream(config::nvhttp.pkey) << "existing";
    assert(http::init() == 0 && http::pairing_bootstrap_pending());
    // A restore moves the old key aside before installing the matching pair.
    std::filesystem::remove(config::nvhttp.pkey);
    assert(!http::finish_pairing_bootstrap());
    assert(identity.empty() && writes == 0 && http::generated == 0);
    write_pair("restored");
    assert(http::finish_pairing_bootstrap() && !http::pairing_bootstrap_pending());
    assert(identity.empty() && !nvhttp::load_state() && nvhttp::pairing_initialization_available());
    return 0;
  }
  if (test == "ExistingTlsNoIdentity") {
    write_pair("existing");
    assert(http::init() == 0 && !http::pairing_bootstrap_pending());
    assert(identity.empty() && writes == 0 && http::generated == 0);
    assert(initialize_pairing_state() == pairing_initialization_e::initialized);
    assert(http::init() == 0 && writes == 1 && http::generated == 0);
    return 0;
  }
  if (test == "IncompleteTlsOnEntry") {
    std::ofstream(config::nvhttp.pkey) << "existing";
    assert(http::init() == 0 && http::pairing_bootstrap_pending());
    assert(read(config::nvhttp.pkey) == "existing" && !fs::exists(config::nvhttp.cert));
    std::ofstream(config::nvhttp.cert) << "existing";
    assert(http::finish_pairing_bootstrap());
    assert(identity.empty() && writes == 0 && http::generated == 0);
    return 0;
  }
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

  const bool late_restore = test == "RestoreDuringGeneration" || test == "RestoreBeforePublication" ||
                            test == "RestoreBeforeCertificate";
  storage = test == "BackupReturnsWithTls" || test == "SelectionRetry" || late_restore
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
  } else if (test == "TlsDuringStateWait") {
    storage = Storage::writable;
    before_lock = [] { write_pair("restored"); };
    assert(http::finish_pairing_bootstrap());
    assert(read(config::nvhttp.cert) == "restored" && read(config::nvhttp.pkey) == "restored");
    assert(identity.empty() && writes == 0 && http::generated == 0);
    before_lock = {};
    assert(initialize_pairing_state() == pairing_initialization_e::initialized);
    assert(writes == 1 && initialize_pairing_state() == pairing_initialization_e::already_initialized);
  } else if (late_restore) {
    storage = Storage::writable;
    identity = "backup-host";
    auto restore = [] { write_pair("restored"); };
    if (test == "RestoreDuringGeneration") during_generation = restore;
    if (test == "RestoreBeforePublication") before_publish = restore;
    if (test == "RestoreBeforeCertificate") before_certificate = restore;
    assert(http::finish_pairing_bootstrap());
    assert(identity == "backup-host" && writes == 0 && http::generated == 1);
    assert(read(config::nvhttp.cert) == "restored" && read(config::nvhttp.pkey) == "restored");
    assert(!http::pairing_bootstrap_pending());
  } else if (test == "DeniedCleanup" || test == "ReplacedKeyAfterFailure" ||
             test == "RestoredAfterFailure" || test == "LostStagedCertificate") {
    storage = Storage::writable;
    deny_after_key = true;
    assert(!http::finish_pairing_bootstrap() && http::pairing_bootstrap_pending());
    assert(read(config::nvhttp.pkey) == "generated" && !fs::exists(config::nvhttp.cert));
    deny_after_key = false;
    if (test == "ReplacedKeyAfterFailure") {
      std::ofstream(config::nvhttp.pkey) << "restored";
      assert(!http::finish_pairing_bootstrap());
      assert(read(config::nvhttp.pkey) == "restored" && !fs::exists(config::nvhttp.cert));
    }
    if (test == "LostStagedCertificate") {
      for (const auto &file : fs::directory_iterator("profile")) {
        if (file.path().generic_string().starts_with(config::nvhttp.cert)) std::filesystem::remove(file.path());
      }
    }
    const bool restored = test == "ReplacedKeyAfterFailure" || test == "RestoredAfterFailure";
    if (restored) write_pair("restored");
    assert(http::finish_pairing_bootstrap());
    const auto expected = restored ? "restored" : "generated";
    assert(read(config::nvhttp.pkey) == expected && read(config::nvhttp.cert) == expected);
    assert(!http::pairing_bootstrap_pending() && identity == "new-host" && writes == 1 && http::generated == 1);
    assert(std::distance(fs::directory_iterator("profile"), fs::directory_iterator{}) == 2);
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
namespace pt { using ptree = Tree; }
@REQUIRE_LISTENER@
void prepare_remote(Tree &tree) {
@REMOTE_GATE@
  tree.put("prepared", 1);
}
void prepare_resume(Tree &tree) {
@RESUME_GATE@
  tree.put("prepared", 1);
}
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
  if (test == "RemoteAdmission" || test == "ResumeAdmission") {
    const auto prepare = test == "RemoteAdmission" ? prepare_remote : prepare_resume;
    prepare(response);
    assert(!response.values.contains("prepared"));
    assert(response.values.at("root.<xmlattr>.status_code") == 409);
    assert(response.values.at("root.resume") == 0);
    listening = true;
    prepare(response);
    assert(response.values.at("prepared") == 1);
  } else if (test == "ExplicitTeardown") {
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
    "FreshInstallBindConflict", "InFlightPairAtShutdown", "ConfirmedRecoveryDuringBackoff", "RecoveryRechecksSelection",
    "RestartWithoutHardLinks", "RestoreWithoutHardLinks", "ConcurrentFirstWrite", "BackupDuringFirstWrite",
    "RestartAfterKeyPublication", "IdentityRestoredBeforeCommit", "TlsDisappearsBetweenRetries",
    "MissingAfterSelection", "TlsRestoredBeforeCommit",
    "FirstTlsWriteFailure", "RestoreDuringFirstSelection", "ExistingTlsNoIdentity", "IncompleteTlsOnEntry",
    "ExistingTlsOnEntry", "HealthyWithoutTemp", "NoTempAfterRecovery", "TemporaryWhilePending", "ShutdownBeforeRecovery",
    "DelayedWrite", "SelectionRetry", "BackupReturnsWithTls", "PrimaryAndTlsReturn", "OnlyTlsReturns",
    "IncompleteTls", "FailedTlsWriteRecovers",
    "TlsDuringStateWait", "RestoreDuringGeneration", "RestoreBeforePublication", "RestoreBeforeCertificate",
    "DeniedCleanup", "ReplacedKeyAfterFailure", "RestoredAfterFailure", "LostStagedCertificate",
)
LAUNCH_CASES = ("BlockedLaunch", "ListeningLaunch", "StoppedBeforeAdmission", "ExplicitTeardown",
                "RemoteAdmission", "ResumeAdmission")


def make_program(read_source, group):
    if group == "tls":
        http = read_source("httpcommon.cpp")
        config = read_source("confighttp.cpp")
        policy = read_source("paired_state_policy.h")
        nvhttp = read_source("nvhttp.cpp")
        return (TLS_PROGRAM
                .replace("@METADATA@", section(policy, "  inline bool valid_pairing_metadata(", "\n\n"))
                .replace("@SNAPSHOT@", section(policy, "  inline bool can_initialize_pairing_snapshot(", "\n}  // namespace"))
                .replace("@PAIR_SHUTDOWN@", nvhttp.split("    pairing_expiry_worker.join();", 1)[1].split("    https_server.stop();", 1)[0])
                .replace("@RECOVERY_STATE@", section(nvhttp, "    enum class pairing_recovery_e", "    std::atomic<uint32_t>"))
                .replace("@RECOVERY_CONTROL@", section(nvhttp, "  bool pairing_initialization_available()", "  void start()"))
                .replace("@SELECTION@", section(nvhttp, "      const auto primary = statefile::load_primary_state(tree);", "      if (!parsed->collapsed.empty())"))
                .replace("@STATE_WAIT@", section(nvhttp, "      std::chrono::seconds retry_delay = 15s;", "\n    } else {", nvhttp.index("  void start() {")))
                .replace("@STATE_DECL@", section(read_source("state_storage.h"), "  enum class pairing_initialization_e", "\n  /**"))
                .replace("@STATE_INIT@", section(read_source("state_storage.cpp"), "  json_load_result_e load_primary_state(nlohmann::json &tree)", "  bool load_json_for_update("))
                .replace("@HTTP_PRIVATE@", section(http, "  static int write_creds(", "\n#ifdef _WIN32"))
                .replace("@HTTP_INIT@", section(http, "\n\n", "\n  }", http.index("    switch (user_creds_state")))
                .replace("@HTTP_FINISH@", section(http, "  bool pairing_bootstrap_pending", "  void refresh_origin_acl"))
                .replace("@CREATE_SNAPSHOT@", section(read_source("state_storage.cpp"), "    void create_pairing_snapshot(", "\n  }"))
                .replace("@PUBLISH@", section(read_source("file_handler.cpp"), "  std::error_code publish_no_replace(", "\n  int write_file(")
                         .replace("std::filesystem::create_hard_link", "fs::create_hard_link")
                         .replace("publish_no_replace(", "native_publish_no_replace("))
                .replace("@TLS_GENERATE@", section(http, "  static int write_creds(", "  bool download_file(", http.index("  bool pairing_bootstrap_pending")))
                .replace("@CONFIG_LISTENER@", section(config, "    auto accept_and_run =", "    api_token_manager.load_api_tokens();"))
                .replace("@CONFIG_RETRY@", section(config, "\n\n", "    configure_https_listener_diagnostics(", config.index("    auto address_family =", config.index("  void start() {")))))

    nvhttp = read_source("nvhttp.cpp")
    rtsp = read_source("rtsp.cpp")
    permission = nvhttp.index("permission_denied_status_message(verified_client, perm_label)", nvhttp.index("      auto required_perm = PERM::launch;"))
    guard_end = nvhttp.index("\n      }\n", permission) + len("\n      }\n")
    admission = nvhttp.rindex("      if (!rtsp_stream::launch_session_raise(launch_session)) {")
    listening_accessor = section(rtsp, "    bool is_listening() const {", "\n\n") if "    bool is_listening() const {" in rtsp else ""
    listener_ready = section(rtsp, "  bool listener_ready() {", "\n\n") if "  bool listener_ready() {" in rtsp else ""
    require_listener = section(nvhttp, "    bool require_rtsp_listener(", "\n\n") if "    bool require_rtsp_listener(" in nvhttp else ""
    remote = nvhttp.index("Unsupported remote session control")
    resume = nvhttp.index("// Keep the resume gate explicit")
    return (LAUNCH_PROGRAM
            .replace("@REQUIRE_LISTENER@", require_listener)
            .replace("@REMOTE_GATE@", section(nvhttp, "\n\n", "        std::unique_lock normal_transition_lock", remote))
            .replace("@RESUME_GATE@", section(nvhttp, "\n\n", "    std::unique_lock normal_transition_lock", resume))
            .replace("@LISTENING_ACCESSOR@", listening_accessor)
            .replace("@LISTENER_READY@", listener_ready)
            .replace("@SESSION_GATE@", section(rtsp, "        if (!listening.load", "        const auto now", rtsp.index("    bool session_raise(")))
            .replace("@LAUNCH_GATE@", nvhttp[guard_end:nvhttp.index("\n        if (\n          current_appid > 0", guard_end)])
            .replace("@APP_EXECUTE@", section(nvhttp, "          auto err = proc::proc.execute", "\n        }\n      } else"))
            .replace("@FINAL_ADMISSION@", nvhttp[admission:nvhttp.index("\n      }", admission) + len("\n      }")]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c++")
    parser.add_argument("--json-include", default="")
    parser.add_argument("--boost-include", default="")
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
            includes = [f"-I{path}" for path in (args.json_include + ";" + args.boost_include).split(";") if path]
            subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", *includes,
                            "-I", str(root), str(source), "-o", str(binary)], check=True)
            for case in selected:
                work = build / case
                work.mkdir()
                subprocess.run([str(binary), case], cwd=work, check=True)
                if case in ("RestartAfterKeyPublication", "RestartWithoutHardLinks"):
                    subprocess.run([str(binary), case], cwd=work, check=True)
                print(f"PASS: {case}", flush=True)


if __name__ == "__main__":
    main()
