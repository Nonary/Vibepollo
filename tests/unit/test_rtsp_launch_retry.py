"""Exercise RTSP pending admission and reservation with a fixed launch clock."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def extract(source, signature, indent="    "):
    start = source.index(indent + signature)
    closing = "\n" + indent + "}"
    return source[start:source.index(closing, start) + len(closing)]


class RtspLaunchRetry(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = Path(os.environ.get("RTSP_TEST_SOURCE", ROOT))
        source = (root / "src/rtsp.cpp").read_text()
        methods = "\n".join(extract(source, signature) for signature in (
            "bool session_raise(",
            "route_candidates_t launch_route_candidates(",
            "std::shared_ptr<launch_session_t> reserve_encrypted_launch_session(",
            "bool claim_launch_startup(",
            "bool retain_pending_runtime_holds(",
            "void arm_launch_timer_locked(",
            "void release_launch_startup_claim(",
            "void retire_failed_monitor_start_locked(",
            "std::vector<std::array<std::uint8_t, 16>> expire_launch_sessions_locked(",
        ))
        entries = "\n".join(extract(source, signature) + ";" for signature in (
            "struct launch_session_entry_t {",
            "struct route_candidates_t {",
        ))
        methods = methods.replace("std::chrono::steady_clock::now()", "launch_time")
        template = Path(__file__).with_suffix(".cpp.in").read_text()
        temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temporary.cleanup)
        work = Path(temporary.name)
        cpp = work / "rtsp_launch_retry.cpp"
        cls.binary = work / "rtsp_launch_retry"
        start = source.index("        bool failed_before_control_registration", source.index("    const auto response_socket = socket;"))
        end = source.index("        // Ownership is published", start)
        worker = source.index("        if (!admitted || !server->retain_pending_runtime_holds(")
        worker_end = source.index("          server->post(", worker)
        forward = extract(source, "bool launch_session_raise(", "  ").splitlines()[1]
        forward = forward.replace("server.session_raise", "registry.session_raise")
        nvhttp = (root / "src/nvhttp.cpp").read_text()
        route = nvhttp.index("      const auto configured_apps = remote_configured_catalogue", nvhttp.index("    void launch("))
        begin = nvhttp.rindex("      auto appid_str =", 0, route)
        cached_target = nvhttp[begin:nvhttp.index("      // Synthetic controls", route)]
        handoff = extract(nvhttp, "if (decision.resume && decision.resume_role == remote_session::role_e::game", "        ")
        resume = nvhttp.index("const bool launched_from_applist, const std::uint64_t trace_id")
        args = nvhttp.index("    auto args =", resume)
        args = nvhttp[args:nvhttp.index("\n", args)]
        catalogue = (root / "src/remote_session.cpp").read_text()
        identity = catalogue[catalogue.index("    bool contains("):catalogue.index("    std::string ranked_title(")]
        cached = catalogue[catalogue.index("  void cached_game_tiles_t::remember("):
                           catalogue.index("  std::optional<std::string_view> synthetic_artwork_filename(")]
        lookup = "\n".join((
            "namespace remote_session { namespace {", identity, "}",
            extract(catalogue, "control_e identify(const std::int32_t id, const std::string_view uuid)", "  "),
            extract(catalogue, "std::string synthetic_uuid(", "  "),
            extract(catalogue, "dispatch_t dispatch(", "  "),
            cached, "}",
        ))
        selection = nvhttp.index("      auto requested_app = proc::proc.resolve_app(appid_str, appuuid_str);")
        selection_end = nvhttp.index("      auto current_app_uuid", selection)
        app_start = nvhttp.index('        BOOST_LOG(info) << "Launching input only session..."sv;')
        app_start = nvhttp.rindex("#endif", 0, app_start) + len("#endif")
        app_end = nvhttp.index('      tree.put("root.<xmlattr>.status_code", 200);', app_start)
        admission = nvhttp.index("      if (!paired_client_uuid_enabled(", app_end)
        admission_end = nvhttp.index("#if", admission)
        host_audio = nvhttp.index('      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));', selection)
        cpp.write_text(template.replace("@ENTRIES@", entries).replace("@METHODS@", methods)
                       .replace("@STARTUP_RESULT@", source[start:end]).replace("@CACHED_TARGET@", cached_target)
                       .replace("@RESUME_HANDOFF@", handoff).replace("@RESUME_ARGS@", args)
                       .replace("@CACHED_LOOKUP@", lookup)
                       .replace("@APP_SELECTION@", nvhttp[selection:selection_end].rstrip())
                       .replace("@APP_START@", nvhttp[app_start:app_end].strip("\n"))
                       .replace("@APP_ADMISSION@", nvhttp[admission:admission_end].rstrip())
                       .replace("@WORKER_ADMISSION@", source[worker:worker_end].rstrip())
                       .replace("@RAISE_FORWARD@", forward)
                       .replace("@HOST_AUDIO@", nvhttp[host_audio:nvhttp.index("\n", host_audio)]))
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++23", "-pthread", "-I", str(root),
            str(cpp), str(root / "src/audio_policy.cpp"), "-o", str(cls.binary),
        ], check=True)

    def test_retry_reuses_prepared_launch_past_original_deadline(self):
        subprocess.run([str(self.binary), "retry"], check=True, timeout=10)

    def test_retry_preserves_reserved_cipher_and_startup_claim(self):
        subprocess.run([str(self.binary), "reserved"], check=True, timeout=10)

    def test_independent_attempts_and_plaintext(self):
        subprocess.run([str(self.binary), "independent"], check=True, timeout=10)

    def test_retry_after_unpublished_game_failure(self):
        subprocess.run([str(self.binary), "failed-start"], check=True, timeout=10)

    def test_changed_command_preferences(self):
        subprocess.run([str(self.binary), "commands"], check=True, timeout=10)

    def test_updated_launch_preferences(self):
        subprocess.run([str(self.binary), "video"], check=True, timeout=10)

    def test_different_key_id_same_game(self):
        subprocess.run([str(self.binary), "key-id"], check=True, timeout=10)

    def test_cached_tile_idle_then_running(self):
        subprocess.run([str(self.binary), "cached-tile"], check=True, timeout=10)

    def test_alias_reserved_conflict(self):
        subprocess.run([str(self.binary), "alias-conflict"], check=True, timeout=10)

    def test_new_game_admission_failure(self):
        subprocess.run([str(self.binary), "new-game-conflict"], check=True, timeout=10)

    def test_retry_before_failed_start(self):
        subprocess.run([str(self.binary), "retry-before-failure"], check=True, timeout=10)

    def test_exclusive_successful_startup(self):
        subprocess.run([str(self.binary), "startup-success"], check=True, timeout=10)

    def test_failure_without_retry_does_not_renew(self):
        subprocess.run([str(self.binary), "failure-without-retry"], check=True, timeout=10)

    def test_updated_controller(self):
        subprocess.run([str(self.binary), "controller"], check=True, timeout=10)

    def test_updated_audio(self):
        subprocess.run([str(self.binary), "audio"], check=True, timeout=10)

    def test_changed_limiter_override(self):
        subprocess.run([str(self.binary), "limiter"], check=True, timeout=10)

    def test_queued_past_original_deadline(self):
        subprocess.run([str(self.binary), "queued-expiry"], check=True, timeout=10)

    def test_expiry_before_worker(self):
        subprocess.run([str(self.binary), "expiry-first"], check=True, timeout=10)

    def test_canceled_launch(self):
        subprocess.run([str(self.binary), "canceled"], check=True, timeout=10)

    def test_filtered_commands_before_failure(self):
        subprocess.run([str(self.binary), "filtered-commands"], check=True, timeout=10)

    def test_commands_unchanged_on_recovery(self):
        subprocess.run([str(self.binary), "same-commands"], check=True, timeout=10)

    def test_no_failure_keeps_original_snapshot(self):
        subprocess.run([str(self.binary), "keep-commands"], check=True, timeout=10)

    def test_relaunch_after_exit(self):
        subprocess.run([str(self.binary), "relaunch"], check=True, timeout=10)

    def test_options_only(self):
        subprocess.run([str(self.binary), "options"], check=True, timeout=10)

    def test_alias_host_audio(self):
        subprocess.run([str(self.binary), "host-audio"], check=True, timeout=10)

    def test_unchanged_host_audio(self):
        subprocess.run([str(self.binary), "same-host-audio"], check=True, timeout=10)

    def test_denied_then_retry(self):
        subprocess.run([str(self.binary), "denied-then-retry"], check=True, timeout=10)

    def test_denied_next(self):
        subprocess.run([str(self.binary), "denied-next"], check=True, timeout=10)

    def test_expired_new_iv(self):
        subprocess.run([str(self.binary), "expired-new-iv"], check=True, timeout=10)

    def test_prefs_failure(self):
        subprocess.run([str(self.binary), "prefs-failure"], check=True, timeout=10)

    def test_prefs_timeout(self):
        subprocess.run([str(self.binary), "prefs-timeout"], check=True, timeout=10)

    def test_prefs_success(self):
        subprocess.run([str(self.binary), "prefs-success"], check=True, timeout=10)

    def test_via_resume_tile(self):
        subprocess.run([str(self.binary), "via-resume"], check=True, timeout=10)

    def test_plain_relaunch(self):
        subprocess.run([str(self.binary), "plain-relaunch"], check=True, timeout=10)

    def test_synthetic_relaunch(self):
        subprocess.run([str(self.binary), "synthetic-relaunch"], check=True, timeout=10)
