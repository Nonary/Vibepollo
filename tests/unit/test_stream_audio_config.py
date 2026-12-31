"""Exercise RTSP and WebRTC Stream Audio with fake routing, mail, and capture.

The fixture compiles the production decisions up to audio device setup. It does
not open sockets or audio devices. VIBEPOLLO_TEST_SOURCE selects a source tree
for running the same behavioral assertions against an older revision.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(os.environ.get("VIBEPOLLO_TEST_SOURCE", Path(__file__).resolve().parents[2]))


def read(path):
    return (ROOT / "src" / path).read_text()


def between(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def function(source, start):
    return between(source, start, "\n  }\n") + "\n  }\n"


def matching_lines(source, *needles):
    return "\n".join(line for line in source.splitlines() if any(needle in line for needle in needles))


def fixture():
    cfg, http, proc, audio, rtsp, stream = map(
        read, ("config.cpp", "nvhttp.cpp", "process.cpp", "audio.cpp", "rtsp.cpp", "stream.cpp")
    )
    hot_apply = between(cfg, "  void apply_config_now(", "        if (sunshine.session_history_enabled")
    base = matching_lines(hot_apply, "const auto base_stream_audio =", "g_base_stream_audio.store(")
    resolver = ""
    if "bool stream_audio_for_session(" in cfg:
        resolver = function(cfg, "  static bool stream_audio_from_vars(")
        resolver += function(cfg, "  bool stream_audio_for_session(")
    retained = ""
    if "proc_t::active_app_config_override(" in proc:
        retained = function(proc, "  std::optional<std::string> proc_t::active_app_config_override(")
    if "proc_t::retain_app_stream_audio_override(" in proc:
        retained += function(proc, "  void proc_t::retain_app_stream_audio_override(")
    catalog_header = read("process_catalog.h")
    catalog_source = read("process_catalog.cpp")
    catalog_types = between(catalog_header, "  struct state_view_t {", "\n  // Caller owns both state mutexes")
    catalog_publish = function(catalog_source, "  void update_apps(") + function(catalog_source, "  void publish(")
    utility = read("utility.h")
    number_parser = function(utility, "  inline std::int64_t from_chars(") + function(utility, "  inline std::int64_t from_view(")
    launch = between(http, "      // Build the requested layer", "      if (!update_runtime_overrides &&")
    resume_start = http.index("    const bool joining_existing_game_output =")
    resume = between(http[resume_start:], "    std::unordered_map<std::string, std::string> requested_runtime_overrides;",
                     "\n#ifdef _WIN32")
    reapply = between(http[resume_start:], "    if (no_active_sessions && !secondary_game_client) {",
                      "    const bool is_input_only =")
    admission = between(http[resume_start:], "    const bool session_admitted = rtsp_stream::launch_session_raise(",
                        "#ifdef _WIN32\n    if (retained_recovery_pending)")
    admission = admission.replace("\n#endif\n", "\n", 1)
    capture = between(audio, "  void capture(safe::mail_t", "    auto stream =")
    capture_declaration = matching_lines(read("audio.h"), "void capture(safe::mail_t")
    rtsp_capture = between(stream, '    BOOST_LOG(debug) << "Start capturing Audio"sv;\n', "\n  }").split("\n", 1)[1]
    request_setting = matching_lines(http, "request_stream_audio = config::stream_audio_for_session(")
    session_setting = matching_lines(http, "launch_session->stream_audio = *request_stream_audio")
    inherited_setting = matching_lines(http, "launch_session->stream_audio_inherited =").splitlines()

    def handoff(index, indent):
        inherited = [line for line in inherited_setting if line.startswith(indent + "launch_session")]
        if not request_setting:
            return ""
        return "\n".join([request_setting.splitlines()[index], session_setting.splitlines()[index], *inherited])

    worker = between(rtsp, "        auto _hot_apply_gate = config::acquire_apply_read_gate();",
                     "        config.gen1_framegen_fix =")
    recheck = worker[worker.index("\n") + 1:]

    startup = between(stream, "      session.pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;",
                      "      session.videoThread = std::thread {videoThread, &session")
    spawn = between(startup, "      if (!session.audio_disabled)", "\n      }") + "\n      }\n"
    allocation = between(stream, "      session->input_only =\n        launch_session.input_only",
                         "      session->config.monitor.input_only")
    web = between(read("webrtc_stream.cpp"), "    std::optional<std::string> start_webrtc_capture(",
                  "    void release_webrtc_teardown_reservation(")
    web_layers = between(web, "      std::unordered_map<std::string, std::string> requested_runtime_overrides;",
                         "      if ((rtsp_active || capture_already_active)")
    web_apply = between(web, "      if (!rtsp_active && !capture_already_active) {",
                        "      auto stream_start_params =")
    web_audio = between(web, "      bool stream_audio;", "      auto mail =")
    web_commit = between(web, "      stream::session::arm_shared_runtime_cleanup(",
                         "      return std::nullopt;")
    web_start = function(read("webrtc_capture_owner.h"), "  template<class StartThreads>\n  void start_capture_with_audio_hold(")
    return r'''
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
using namespace std::literals;
using Vars = std::unordered_map<std::string, std::string>;
namespace amf::lifecycle { std::string_view canonical_encoder_name(std::string_view value) { return value; } }
namespace nvenc { std::string_view canonical_encoder_name(std::string_view value) { return value; } }
namespace config {
struct { bool stream = true; } audio;
const auto default_audio = audio;
struct { bool remote_monitor_mute_audio = false; } video;
''' + matching_lines(cfg, "std::atomic_bool g_base_stream_audio") + "\n" + "".join(
        function(cfg, "  " + name) for name in ("void string_f(", "bool to_bool(", "void bool_f(", "void merge_config_overrides(")
    ) + resolver + r'''
void install(Vars vars, const Vars &owner) {
    // Emulate file + CLI inputs, and copy the production base publication
    // before and after merging the active owner's process-wide override.
''' + matching_lines(base, "const auto base_stream_audio") + r'''
    merge_config_overrides(vars, owner);
    audio = default_audio;
''' + matching_lines(cfg, 'bool_f(vars, "stream_audio", audio.stream);') + "\n" + matching_lines(
        base, "g_base_stream_audio.store"
    ) + r'''
}

Vars base_settings, runtime_overrides;
void set_runtime_config_overrides(Vars overrides) { runtime_overrides = std::move(overrides); }
void apply_config_now(std::reference_wrapper<int>) { install(base_settings, runtime_overrides); }
std::mutex apply_gate;
auto acquire_apply_read_gate() { return std::unique_lock {apply_gate}; }
}
namespace remote_session {
enum class role_e { game, input, monitor };
''' + function(read("remote_session.cpp"), "  bool uses_audio(") + r'''
}
namespace util {
''' + number_parser + r'''
}
namespace proc {
struct ctx_t {
    Vars config_overrides;
    std::string id = "1", uuid = "active-app";
};
namespace catalog {
using environment_t = int;
''' + catalog_types + catalog_publish + r'''
}
struct proc_t {
    std::atomic<int> _app_id {1};
    ctx_t _app;
    mutable std::mutex _apps_mutex;
    std::vector<ctx_t> apps;
    catalog::environment_t environment {};
    std::optional<catalog::environment_t> pending_environment;
    std::unordered_set<std::string> stream_environment_keys;

    // Catalog lookup is a boundary. Publication below uses the production code.
    std::optional<ctx_t> resolve_app(int app_id) const {
        const auto it = std::find_if(apps.begin(), apps.end(), [&](const ctx_t &app) {
            return app.id == std::to_string(app_id);
        });
        return it == apps.end() ? std::nullopt : std::optional<ctx_t> {*it};
    }
    void publish_apps(std::vector<ctx_t> entries) {
        catalog::publish({_app_id, environment, pending_environment, stream_environment_keys, apps, _app, _apps_mutex},
                         {0, std::move(entries)}, [](auto) { std::abort(); });
    }
    void publish_app(Vars overrides) { publish_apps({ctx_t {std::move(overrides)}}); }
    std::optional<std::string> active_app_config_override(int app_id, const std::string &key) const;
    void retain_app_stream_audio_override(int app_id, const ctx_t &app);
} proc;
''' + retained + r'''
}
struct Client { Vars config_overrides; };
struct RequestIdentity { std::string uuid = "paired"; };
struct Launch {
    remote_session::role_e role = remote_session::role_e::game;
    bool input_only = false;
''' + matching_lines(read("rtsp.h"), "bool stream_audio =", "bool stream_audio_inherited =") + r'''
    Launch clone() const {
        Launch target;
        auto *snapshot = &target;
        snapshot->role = role;
        snapshot->input_only = input_only;
''' + matching_lines(rtsp, "snapshot->stream_audio =", "snapshot->stream_audio_inherited =") + r'''
        return target;
    }
};

namespace rtsp_stream {
bool accept = true;
bool launch_session_raise(const Launch *) { return accept; }
}
struct ResponseTree {
    template<class T> void put(const char *, T) {}
};
enum class ResumeAdmission { join, owner, rejected, secondary };

#define BOOST_LOG(level) std::clog
auto get_arg(int, const char *, const char *) { return ""; }
auto resolve_known_client_uuid_from_launch_id(const char *) { return std::string {}; }
auto get_client_snapshot_by_uuid(const std::string &) { return static_cast<const Client *>(nullptr); }
Launch prepare(bool is_resume, const Client *verified_client, int appid = 1,
               ResumeAdmission mode = ResumeAdmission::join) {
    const RequestIdentity request_client_identity;
    const int args = 0, current_appid = proc::proc._app_id.load();
    const std::string appuuid_str, current_app_uuid = proc::proc._app.uuid;
    auto requested_app = proc::proc.resolve_app(appid);
    Launch result;
    [[maybe_unused]] auto *launch_session = &result;
    [[maybe_unused]] std::optional<bool> request_stream_audio;
    if (is_resume) {
''' + resume + r'''
        const bool no_active_sessions = mode != ResumeAdmission::join;
        const bool secondary_game_client = mode == ResumeAdmission::secondary;
        [[maybe_unused]] bool runtime_overrides_reapplied = false;
        int request_audio_hold = 0;
''' + reapply + handoff(-1, "    ") + r'''
        rtsp_stream::accept = mode != ResumeAdmission::rejected;
        ResponseTree tree;
        [&] {
''' + admission + r'''
        }();
    } else {
''' + launch + "\n" + handoff(0, "      ") + r'''
    }
    return result;
}
namespace mail { constexpr int shutdown = 0; }
namespace safe {
struct Mail {
    bool captured = false;
    template<class T> Mail *event(int) { return this; }
    void view() {}
    bool peek() const { return false; }
};
using mail_t = std::shared_ptr<Mail>;
}
namespace audio {
struct config_t { bool input_only = false; };
''' + capture_declaration + r'''
''' + capture + r'''
    (void) channel_data;
    if (mail->captured) std::abort();
    mail->captured = true;
}
}
struct Stream {
    bool input_only = false, audio_disabled = false;
    std::thread audioThread;
    struct { std::shared_ptr<void> channel; } audio;
    struct { audio::config_t audio; } config;
    safe::mail_t mail = std::make_shared<safe::Mail>();
''' + matching_lines(stream, "std::shared_ptr<void> audio_context_guard;") + r'''
};
void audioThread(Stream *session) {
''' + rtsp_capture + r'''
}
bool starts_capture(const Launch &pending) {
    auto snapshot = pending.clone();
    [[maybe_unused]] auto *launch_session = &snapshot;
    // Configuration installation and startup happen in a controlled order.
''' + recheck + r'''
    Stream session, *allocated = &session;
    {
        auto *session = allocated;
        const auto &launch_session = snapshot;
''' + allocation + r'''
    }
    session.config.audio.input_only = session.input_only;
''' + spawn + r'''
    if (session.audioThread.joinable()) session.audioThread.join();
    return session.mail->captured;
}
void check_after_catalog_deletion(bool join_via_resume, const Vars &base, const Vars &original, const Vars &edited,
                                  const Client &owner_client = {}, ResumeAdmission mode = ResumeAdmission::owner) {
    config::base_settings = base;
    proc::proc._app.config_overrides = original;
    config::install(base, original);
    proc::proc.publish_app(edited);
    const auto owner = prepare(true, &owner_client, 1, mode);
    proc::proc.publish_apps({});
    const Client joiner;
    const auto joined = prepare(join_via_resume, &joiner, 0);
    if (mode != ResumeAdmission::rejected) {
        std::cout << starts_capture(owner);
    }
    std::cout << starts_capture(joined);
}

namespace nvhttp {
Vars browser_overrides;
Vars get_client_config_overrides(const std::string &) { return browser_overrides; }
}
namespace stream::session {
void arm_shared_runtime_cleanup(int) {}
}
namespace webrtc_stream {
struct CaptureThreadOwner {
    std::shared_ptr<void> audio_context_guard;
    std::thread audio_thread;
    std::latch teardown {1};
    std::atomic_uint pending_session_creations {0};
    bool captured = false;

    ~CaptureThreadOwner() {
        teardown.count_down();
        if (audio_thread.joinable()) {
            audio_thread.join();
        }
    }
};
''' + web_start + r'''
}

enum class WebStart { fresh, failure, shares_rtsp };
struct CaptureStartFailure {};
void start_browser_capture(webrtc_stream::CaptureThreadOwner &webrtc_capture, WebStart mode) {
    const int current_app_id = proc::proc._app_id.load();
    const int effective_app_id = current_app_id;
    const bool rtsp_active = mode == WebStart::shares_rtsp;
    const bool capture_already_active = false;
    const struct { std::optional<std::string> client_uuid = "browser"; } options;
    bool runtime_overrides_applied = false;
    int request_audio_hold = 0;
''' + web_layers + web_apply + web_audio + r'''
    struct {
        std::shared_ptr<void> audio_context_guard;
        int virtual_display_guid_bytes = 0;
    } launch;
    auto *launch_session = &launch;
    webrtc_stream::start_capture_with_audio_hold(webrtc_capture, launch_session->audio_context_guard, [&] {
        if (mode == WebStart::failure) {
            throw CaptureStartFailure {};
        }
        std::promise<bool> ready;
        auto result = ready.get_future();
        auto mail = std::make_shared<safe::Mail>();
        webrtc_capture.audio_thread = std::thread([&webrtc_capture, mail, stream_audio, ready = std::move(ready)]() mutable {
            audio::capture(mail, {}, nullptr, stream_audio);
            ready.set_value(mail->captured);
            webrtc_capture.teardown.wait();
        });
        webrtc_capture.captured = result.get();
    });
''' + web_commit + r'''
}

void check_after_browser_resume(bool join_via_resume, const Vars &base, const Vars &original, const Vars &edited,
                               const Client &browser = {}, const Client &joiner = {}, WebStart mode = WebStart::fresh) {
    config::base_settings = base;
    proc::proc._app.config_overrides = original;
    config::install(base, original);
    proc::proc.publish_app(edited);
    nvhttp::browser_overrides = browser.config_overrides;
    webrtc_stream::CaptureThreadOwner capture;
    try {
        start_browser_capture(capture, mode);
        if (mode == WebStart::failure) std::abort();
        std::cout << capture.captured;
    } catch (const CaptureStartFailure &) {
        if (mode != WebStart::failure) throw;
        config::install(base, original);
    }
    proc::proc.publish_apps({});
    std::cout << starts_capture(prepare(join_via_resume, &joiner, 0));
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const bool resume = std::string_view(argv[1]) == "resume";
    const std::string_view scenario = argv[2];
    const Client inherited {}, muted {{{"stream_audio", "disabled"}}}, enabled {{{"stream_audio", "enabled"}}};
    if (scenario == "muted-first" || scenario == "enabled-first") {
        const auto &first = scenario == "muted-first" ? muted : enabled;
        const auto &second = scenario == "muted-first" ? enabled : muted;
        config::install({}, first.config_overrides);
        const auto owner = prepare(false, &first);
        std::cout << starts_capture(owner) << starts_capture(prepare(resume, &second));
    } else if (scenario == "base-off" || scenario == "reload-window") {
        config::install(muted.config_overrides, {});
        const auto owner = prepare(false, &inherited);
        const auto joiner = prepare(resume, &inherited);
        std::cout << starts_capture(owner);
        if (scenario == "reload-window") config::audio = config::default_audio;
        std::cout << starts_capture(joiner);
    } else if (scenario == "completed-mute") {
        config::install({}, enabled.config_overrides);
        const auto joiner = prepare(resume, &inherited);
        config::install(muted.config_overrides, enabled.config_overrides);
        std::cout << starts_capture(joiner);
    } else if (scenario == "explicit-enable") {
        config::install({}, {});
        const auto client_enable = prepare(resume, &enabled);
        proc::proc.publish_app(enabled.config_overrides);
        const auto app_enable = prepare(resume, &inherited);
        config::install(muted.config_overrides, {});
        std::cout << starts_capture(client_enable) << starts_capture(app_enable);
    } else if (scenario == "completed-enable") {
        config::install(muted.config_overrides, {});
        const auto joiner = prepare(resume, &inherited);
        config::install({}, {});
        std::cout << starts_capture(joiner);
    } else if (scenario == "zero-id") {
        config::install({}, muted.config_overrides);
        proc::proc._app.config_overrides = muted.config_overrides;
        std::cout << starts_capture(prepare(false, &inherited, 0))
                  << starts_capture(prepare(false, &enabled, 0));
        proc::proc._app.config_overrides.clear();
        std::cout << starts_capture(prepare(false, &inherited, 0));
    } else if (scenario == "new-mute" || scenario == "remove-mute" || scenario == "nonpositive") {
        const bool add_mute = scenario == "new-mute";
        const bool remove_mute = scenario == "remove-mute";
        proc::proc._app.config_overrides = add_mute ? Vars {} : muted.config_overrides;
        const Vars edited = remove_mute ? Vars {} : muted.config_overrides;
        proc::proc.publish_app(edited);
        // The owner resumes with the edited settings. Leave the base enabled.
        config::install({}, edited);
        const auto owner = prepare(true, &inherited);
        const auto joiner = prepare(false, &inherited, scenario == "nonpositive" ? -1 : 0);
        std::cout << starts_capture(owner) << starts_capture(joiner);
    } else if (scenario == "withdraw-enable-then-delete") {
        check_after_catalog_deletion(resume, muted.config_overrides, enabled.config_overrides, {});
    } else if (scenario == "new-mute-then-delete") {
        check_after_catalog_deletion(resume, {}, {}, muted.config_overrides);
    } else if (scenario == "remove-mute-then-delete") {
        check_after_catalog_deletion(resume, {}, muted.config_overrides, {});
    } else if (scenario == "client-enable-then-delete") {
        check_after_catalog_deletion(resume, muted.config_overrides, enabled.config_overrides, {}, enabled);
    } else if (scenario == "rejected-resume-then-delete") {
        check_after_catalog_deletion(resume, muted.config_overrides, enabled.config_overrides, {}, inherited, ResumeAdmission::rejected);
    } else if (scenario == "secondary-resume-then-delete") {
        check_after_catalog_deletion(resume, muted.config_overrides, enabled.config_overrides, {}, inherited, ResumeAdmission::secondary);
    } else if (scenario == "web-withdraw-enable") {
        check_after_browser_resume(resume, muted.config_overrides, enabled.config_overrides, {});
    } else if (scenario == "web-add-mute") {
        check_after_browser_resume(resume, {}, {}, muted.config_overrides);
    } else if (scenario == "web-remove-mute") {
        check_after_browser_resume(resume, {}, muted.config_overrides, {});
    } else if (scenario == "web-client-only-mute") {
        check_after_browser_resume(resume, {}, {}, {}, muted);
    } else if (scenario == "web-client-only-enable") {
        check_after_browser_resume(resume, muted.config_overrides, {}, {}, enabled);
    } else if (scenario == "web-explicit-joiner") {
        check_after_browser_resume(resume, {}, {}, muted.config_overrides, inherited, enabled);
    } else if (scenario == "web-failed-start") {
        check_after_browser_resume(resume, muted.config_overrides, enabled.config_overrides, {}, inherited, inherited, WebStart::failure);
    } else if (scenario == "web-rtsp-shared") {
        check_after_browser_resume(resume, muted.config_overrides, enabled.config_overrides, {}, inherited, inherited, WebStart::shares_rtsp);
    } else if (scenario == "retained-app") {
        config::install({}, enabled.config_overrides);
        proc::proc._app.config_overrides = muted.config_overrides;
        std::cout << starts_capture(prepare(resume, &inherited))
                  << starts_capture(prepare(resume, &enabled));
    } else if (scenario == "role-vetoes") {
        config::install({}, {});
        auto input = prepare(resume, &enabled);
        input.role = remote_session::role_e::input;
        auto monitor = prepare(resume, &enabled);
        monitor.role = remote_session::role_e::monitor;
        config::video.remote_monitor_mute_audio = true;
        std::cout << starts_capture(input) << starts_capture(monitor);
    } else return 2;
}
'''


class StreamAudioConfig(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory(prefix="stream-audio-")
        cls.addClassCleanup(directory.cleanup)
        cpp = Path(directory.name) / "test.cpp"
        cls.binary = cpp.with_suffix("")
        cpp.write_text(fixture())
        subprocess.run(["c++", "-std=c++20", "-pthread", str(cpp), "-o", str(cls.binary)],
                       check=True, timeout=30)

    def check_capture(self, scenario, expected, routes=("launch", "resume")):
        for route in routes:
            with self.subTest(route=route):
                result = subprocess.run([self.binary, route, scenario], check=True, text=True,
                                        capture_output=True, timeout=5)
                self.assertEqual(result.stdout, expected)

    def test_muted_first(self):
        self.check_capture("muted-first", "01")

    def test_enabled_first(self):
        self.check_capture("enabled-first", "10")

    def test_global_disabled(self):
        self.check_capture("base-off", "00")

    def test_queued_session_ignores_reload_defaults(self):
        self.check_capture("reload-window", "00")

    def test_completed_mute(self):
        self.check_capture("completed-mute", "0")

    def test_explicit_enable_survives_base_change(self):
        self.check_capture("explicit-enable", "11")

    def test_completed_enable_preserves_queued_mute(self):
        self.check_capture("completed-enable", "0")

    def test_zero_id_app_mute(self):
        self.check_capture("zero-id", "011", routes=("launch",))

    def test_new_mute(self):
        self.check_capture("new-mute", "00", routes=("launch",))

    def test_remove_mute(self):
        self.check_capture("remove-mute", "11", routes=("launch",))

    def test_nonpositive(self):
        self.check_capture("nonpositive", "00", routes=("launch",))

    def test_withdraw_enable_then_delete(self):
        self.check_capture("withdraw-enable-then-delete", "00")

    def test_new_mute_then_delete(self):
        self.check_capture("new-mute-then-delete", "00")

    def test_remove_mute_then_delete(self):
        self.check_capture("remove-mute-then-delete", "11")

    def test_owner_client_enable_is_not_retained(self):
        self.check_capture("client-enable-then-delete", "10")

    def test_rejected_resume_preserves_retained_setting(self):
        self.check_capture("rejected-resume-then-delete", "1")

    def test_secondary_resume_preserves_retained_setting(self):
        self.check_capture("secondary-resume-then-delete", "01")

    def test_web_withdraw_enable(self):
        self.check_capture("web-withdraw-enable", "00")

    def test_web_add_mute(self):
        self.check_capture("web-add-mute", "00")

    def test_web_remove_mute(self):
        self.check_capture("web-remove-mute", "11")

    def test_web_client_only_mute(self):
        self.check_capture("web-client-only-mute", "01")

    def test_web_client_only_enable(self):
        self.check_capture("web-client-only-enable", "10")

    def test_explicit_joiner(self):
        self.check_capture("web-explicit-joiner", "01")

    def test_web_failed_start_preserves_retained_setting(self):
        self.check_capture("web-failed-start", "1")

    def test_web_shared_start_preserves_retained_setting(self):
        self.check_capture("web-rtsp-shared", "11")

    def test_deleted_app_still_supplies_its_override(self):
        self.check_capture("retained-app", "01")

    def test_role_vetoes(self):
        self.check_capture("role-vetoes", "00")


if __name__ == "__main__":
    unittest.main()
