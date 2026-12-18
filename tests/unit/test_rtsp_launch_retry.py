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
            "void session_clear(",
            "bool retain_pending_runtime_holds(",
            "void arm_launch_timer_locked(",
            "void release_launch_startup_claim(",
            "void retire_failed_monitor_start_locked(",
            "void finalize_expired_launch_sessions(",
            "std::vector<std::array<std::uint8_t, 16>> expire_launch_sessions_locked(",
        ))
        for signature in ("void collect_superseded_game_launches_locked(", "void retire_pending_game_launches(",
                          "static std::optional<int> configured_lossless_rtss_limit("):
            if "    " + signature in source:
                methods += "\n" + extract(source, signature)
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
        forward = "\n".join(extract(source, "bool launch_session_raise(", "  ").splitlines()[1:-1])
        forward = forward.replace("server.session_raise", "registry.session_raise")
        active_game_sig = "static game_execution_t active_game_execution("
        active_game = extract(source, active_game_sig, "  ") if active_game_sig in source else ""
        rtsp_header = (root / "src/rtsp.h").read_text()
        game_identity = extract(rtsp_header, "struct game_execution_t {", "  ") + ";" if active_game else "struct game_execution_t {};"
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
            extract(catalogue, "bool is_secondary_game_client(", "  "),
            extract(catalogue, "std::string_view stream_start_response_key(", "  "),
            cached, "}",
        ))
        selection = nvhttp.index("      auto requested_app = proc::proc.resolve_app(appid_str, appuuid_str);")
        selection_end = nvhttp.index("      auto current_app_uuid", selection)
        app_start = nvhttp.index('        BOOST_LOG(info) << "Launching input only session..."sv;')
        app_start = nvhttp.rindex("#endif", 0, app_start) + len("#endif")
        app_end = nvhttp.index('      tree.put("root.<xmlattr>.status_code", 200);', app_start)
        admission = nvhttp.index("      if (!paired_client_uuid_enabled(", app_end)
        admission_end = nvhttp.index("#if", admission)
        playback = nvhttp.index('= util::from_view(get_arg(args, "localAudioPlayMode"));', selection)
        playback_line = nvhttp[nvhttp.rindex("\n", 0, playback) + 1:nvhttp.index("\n", playback)]
        make_launch = "auto launch_session = make_launch_session_from_snapshot("
        playback_arg = nvhttp.index(make_launch, playback) + len(make_launch)
        resume_pick = "    const bool use_requested_host_audio ="
        resume_body = nvhttp[resume:]
        if resume_pick in resume_body:
            start_audio = resume_body.index(resume_pick)
            resume_audio = resume_body[start_audio:resume_body.index("#ifdef _WIN32", start_audio)].rstrip()
        else:
            resume_audio = extract(resume_body, 'if (no_active_sessions && args.find("localAudioPlayMode"s)')
        inherited = next((line for line in resume_body.splitlines() if "launch_session->host_audio_inherited =" in line), "")
        stream_source = (root / "src/stream.cpp").read_text()
        limiter = stream_source.index("      const bool first_frame_limiter_session =")
        limiter_check = stream_source[limiter:stream_source.index(";", limiter) + 1]
        secondary = nvhttp.index("    launch_session->secondary_game_client = secondary_game_client;", resume)
        resume_secondary = nvhttp[secondary:nvhttp.index("\n", secondary)]
        submit = source.index("}, intake_ticket", end)
        catches = source.index("    } catch (const std::exception &e)", submit)
        catches_end = source.index("\n\n    return true;", catches)
        process = (root / "src/process.cpp").read_text()
        lossless_end = process.index("    _app_prep_begin =", process.index("    std::optional<double> effective_lossless_target"))
        lossless_start = process.rindex("    }\n", 0, process.index("    std::optional<double> effective_lossless_target")) + len("    }\n")
        web = (root / "src/confighttp.cpp").read_text()
        web_start = web.index("          auto err = proc::proc.execute(app, launch_session);", web.index("  void launchApp("))
        web_end = web.index("          return;", web_start)
        retire = "void retire_pending_game_launches("
        retire_start = source.find("\n  " + retire)
        retire_forward = extract(source[retire_start:], retire, "  ").splitlines()[1] if retire_start >= 0 else "    (void) appid;"
        response = nvhttp.index("remote_session::stream_start_response_key(launched_from_applist)", resume)
        response_line = nvhttp[nvhttp.rindex("\n", 0, response) + 1:nvhttp.index("\n", response)]
        resume_admit = nvhttp.index("    const bool session_admitted = rtsp_stream::launch_session_raise(", response)
        resume_admit_end = nvhttp.index("#ifdef _WIN32", resume_admit)
        resume_admit_code = nvhttp[resume_admit:resume_admit_end].replace("#endif\n", "")
        cpp.write_text(template.replace("@ENTRIES@", entries).replace("@METHODS@", methods)
                       .replace("@WEB_EXECUTE@", web[web_start:web_end].rstrip())
                       .replace("@RETIRE_FORWARD@", retire_forward.replace("server.", "registry."))
                       .replace("@RESUME_RESPONSE@", response_line)
                       .replace("@RESUME_ADMISSION@", resume_admit_code.rstrip())
                       .replace("@STARTUP_RESULT@", source[start:end]).replace("@CACHED_TARGET@", cached_target)
                       .replace("@RESUME_HANDOFF@", handoff).replace("@RESUME_ARGS@", args)
                       .replace("@CACHED_LOOKUP@", lookup)
                       .replace("@APP_SELECTION@", nvhttp[selection:selection_end].rstrip())
                       .replace("@APP_START@", nvhttp[app_start:app_end].strip("\n"))
                       .replace("@APP_ADMISSION@", nvhttp[admission:admission_end].rstrip())
                       .replace("@WORKER_ADMISSION@", source[worker:worker_end].rstrip())
                       .replace("@RAISE_FORWARD@", forward)
                       .replace("@ACTIVE_GAME@", active_game)
                       .replace("@GAME_IDENTITY@", game_identity)
                       .replace("@HOST_AUDIO@", playback_line)
                       .replace("@PLAYBACK_ARG@", nvhttp[playback_arg:nvhttp.index(",", playback_arg)])
                       .replace("@RESUME_AUDIO@", resume_audio)
                       .replace("@RESUME_INHERITED@", inherited)
                       .replace("@RESUME_SECONDARY@", resume_secondary)
                       .replace("@LIMITER_CHECK@", limiter_check)
                       .replace("@ANNOUNCE_CATCHES@", source[catches:catches_end])
                       .replace("@LOSSLESS_PREP@", process[lossless_start:lossless_end].rstrip()))
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++23", "-pthread", "-I", str(root),
            str(cpp), str(root / "src/audio_policy.cpp"), str(root / "src/rtsp_pending_policy.cpp"), "-o", str(cls.binary),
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

    def test_queue_failure_recovers_filtered_retry(self):
        subprocess.run([str(self.binary), "queue-failure"], check=True, timeout=10)

    def test_queue_failure_alone_does_not_renew(self):
        subprocess.run([str(self.binary), "queue-failure-alone"], check=True, timeout=10)

    def test_lossless_automatic_target_rejects_changed_rate(self):
        subprocess.run([str(self.binary), "lossless-retarget"], check=True, timeout=10)

    def test_lossless_automatic_target_keeps_unchanged_rate(self):
        subprocess.run([str(self.binary), "lossless-unchanged"], check=True, timeout=10)

    def test_lossless_explicit_limit_keeps_configured_value(self):
        subprocess.run([str(self.binary), "lossless-explicit"], check=True, timeout=10)

    def test_audio_conflict_preserves_shared_playback(self):
        subprocess.run([str(self.binary), "host-audio-conflict"], check=True, timeout=10)

    def test_permission_increase_cannot_add_same_key_route(self):
        subprocess.run([str(self.binary), "permission-increase"], check=True, timeout=10)

    def test_renamed_device_retries_with_new_name(self):
        subprocess.run([str(self.binary), "rename"], check=True, timeout=10)

    def test_unchanged_device_name(self):
        subprocess.run([str(self.binary), "same-name"], check=True, timeout=10)

    def test_allocation_failure_retry(self):
        for scenario in ("allocation-before", "allocation-after", "allocation-alone"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_web_relaunch_retires_previous_execution(self):
        for scenario in ("web-relaunch", "web-same-iv"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_secondary_playback_preference_preserves_owner_retry(self):
        for scenario in ("mixed-audio", "same-audio"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_resume_admission_sets_correct_response_indicator(self):
        for scenario in ("xml-permission", "xml-launch-conflict", "xml-resume-conflict", "xml-launch-success"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_options_only_can_refresh_device_name(self):
        subprocess.run([str(self.binary), "options-name"], check=True, timeout=10)

    def test_web_retirement_finalizes_idle_runtime(self):
        for scenario in ("web-final", "web-peer", "web-protected", "no-web"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_viewer_resume_preserves_own_playback(self):
        for scenario in ("viewer-reserved", "viewer-unreserved", "viewer-same", "viewer-expired"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_alias_joins_have_correct_limiter_ownership(self):
        for scenario in ("viewer-limiter", "owner-limiter"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_recovered_retry_uses_new_name(self):
        for scenario in ("rename-alloc", "rename-pacing", "rename-timeout", "rename-success"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_published_startup_rejects_unusable_retries(self):
        for scenario in ("published", "published-then-attached", "attached", "after-timeout", "distinct-key"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_active_game_identity_survives_catalog_changes(self):
        for scenario in ("refreshed-art", "deleted-but-running", "web-art", "new-execution"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)

    def test_changed_explicit_lossless_limit_conflicts(self):
        for scenario in ("lossless-changed-limit", "lossless-reserved-limit", "lossless-removed-limit"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.binary), scenario], check=True, timeout=10)
