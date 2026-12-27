#!/usr/bin/env python3
"""Exercise the brokered Linux audio control and shared lifecycle without an audio server."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class SessionAudioRestore(unittest.TestCase):
    def test_isolated_pipewire_restore(self):
        import shutil
        import time
        if not all(shutil.which(tool) for tool in ("pipewire", "pw-metadata", "pkg-config", "cc")):
            self.skipTest("PipeWire development and command line tools are optional")
        packages = ["pkg-config", "--cflags", "--libs", "libpulse", "libpipewire-0.3"]
        flags = subprocess.run(packages, capture_output=True, text=True)
        if flags.returncode:
            self.skipTest("PipeWire or PulseAudio development headers unavailable")
        packaging = Path(__file__).resolve().parents[4] / "packaging" / "linux"
        with tempfile.TemporaryDirectory(prefix="session-pw-") as tmp:
            worker = Path(tmp) / "worker"
            subprocess.run(["cc", "-DSESSION_AUDIO_PIPEWIRE", "vibepollo-session-audio-query.c",
                            "vibepollo-session-audio-restore.c", *flags.stdout.split(), "-o", worker],
                           cwd=packaging, check=True, timeout=30)
            subprocess.run([worker, "supports-restore"], check=True, timeout=5)
            query = Path(tmp) / "query"
            subprocess.run(["cc", "vibepollo-session-audio-query.c", *flags.stdout.split(), "-o", query],
                           cwd=packaging, check=True, timeout=30)
            self.assertEqual(subprocess.run([query, "supports-restore"], timeout=5).returncode, 2)
            name = "session-audio-test"
            config = Path(tmp) / "test.conf"
            config.write_text("""
context.properties = { core.daemon = true core.name = session-audio-test support.dbus = false }
context.spa-libs = { support.* = support/libspa-support }
context.modules = [
 { name = libpipewire-module-protocol-native }
 { name = libpipewire-module-metadata }
 { name = libpipewire-module-access }
]
context.objects = [ { factory = metadata args = { metadata.name = default } } ]
""")
            # Both ends run in the isolated directory. Use a relative socket
            # path so a long TMPDIR does not exceed sockaddr_un.sun_path.
            env = dict(os.environ, XDG_RUNTIME_DIR=tmp, XDG_CONFIG_HOME=tmp,
                       PIPEWIRE_RUNTIME_DIR=".", PIPEWIRE_REMOTE=name)
            def run(*command):
                return subprocess.check_output(command, cwd=tmp, env=env, text=True, timeout=4)

            server = subprocess.Popen(["pipewire", "-c", config], cwd=tmp, env=env, stderr=subprocess.PIPE)
            try:
                for _ in range(100):
                    if (Path(tmp) / name).is_socket() or server.poll() is not None:
                        break
                    time.sleep(0.02)
                if server.poll() is not None:
                    reason = server.stderr.read().decode(errors="replace")
                    if "Operation not permitted" in reason or "Permission denied" in reason:
                        self.skipTest("Temporary PipeWire socket is unavailable")
                    self.fail(reason)
                self.assertTrue((Path(tmp) / name).is_socket())
                key = "default.configured.audio.sink"
                for initial, expected in [("headset", "usb"), ("controller", "controller")]:
                    run("pw-metadata", "0", key, '{"name": "' + initial + '"}', "Spa:String:JSON")
                    cutoff = int(time.monotonic() * 1000) + 6000
                    run(worker, "restore", "headset", "hdmi", "usb", str(cutoff))
                    self.assertIn('"' + expected + '"', run("pw-metadata", "0", key))
            finally:
                server.terminate()
                try:
                    server.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()
                server.stderr.close()

    def test_recovered_and_asymmetric(self):
        for case in ("capture-slow-discovery-real-combined", "capture-slow-discovery-real-stalled",
                     "shutdown-usb-paired-timeout", "shutdown-usb-paired-switch",
                     "shutdown-usb-asymmetric-paired", "routing-pulse-reconnect", "shutdown-usb-delivery-newer", "shutdown-usb-verify-late",
                     "shutdown-hdmi-verify-late", "shutdown-usb-2000", "shutdown-usb-jitter1810",
                     "routing-pulse-recovered", "routing-pulse-numeric", "routing-pulse-mixed",
                     "shutdown-hdmi-guard", "shutdown-usb-asymmetric", "shutdown-usb-near",
                     "shutdown-usb-slowwrite", "shutdown-usb-fast-newer", "shutdown-usb-near-newer",
                     "shutdown-hdmi-gone", "shutdown-hdmi-gone-newer"):
            with self.subTest(case=case):
                self.scenario(case)

    @classmethod
    def setUpClass(cls):
        fixture = Path(__file__).resolve().with_suffix(".cpp")
        root = fixture.parents[4]
        source_root = Path(os.environ.get("VIBEPOLLO_TEST_SOURCE_ROOT", root))
        source = Path(os.environ.get("VIBEPOLLO_TEST_AUDIO_SOURCE", source_root / "src/platform/linux/audio.cpp")).read_text()

        def section(start, end):
            begin = source.find(start)
            return "" if begin == -1 else source[begin:source.index(end, begin)]

        # Compile the production command runner and adapter with fake broker
        # replies, time, and microphone boundaries.
        production = (
            section("    struct session_command_result_t {", "    std::optional<std::string> session_channel_mapping(")
            + section("    class session_audio_control_t final:", "  }  // namespace")
        )
        temporary = tempfile.TemporaryDirectory(prefix="session-audio-restore-")
        cls.addClassCleanup(temporary.cleanup)
        build = Path(temporary.name)
        (build / "session_audio_control.inc").write_text(production)
        capture = "  void capture(" + (source_root / "src/audio.cpp").read_text().split("  void capture(", 1)[1]
        acquire_ref = next(line for line in capture.splitlines() if line.strip().startswith("auto ref ="))
        (build / "capture_audio_ref.inc").write_text(acquire_ref + "\n")
        (build / "capture_audio_startup.inc").write_text(
            capture.split("    // Capture takes place on this thread", 1)[0] + "    (void) channel_data;\n  }\n"
        )
        process = (source_root / "src/process.cpp").read_text()
        instance_start = process.find("  void proc_t::publish_app_instance(")
        instance_end = process.index("  void proc_t::terminate(")
        (build / "close_app_instance.inc").write_text(
            "" if instance_start == -1 else process[instance_start:instance_end]
        )
        def function(source, start):
            begin = source.index(start)
            return source[begin:source.index("\n  }", begin) + len("\n  }")]

        process_header = (source_root / "src/process.h").read_text()
        has_app_metadata = "struct app_metadata_t" in process_header
        (build / "app_metadata_type.inc").write_text(
            function(process_header, "  struct app_metadata_t") + ";\n" if has_app_metadata else ""
        )
        has_snapshot = "class app_metadata_snapshot_t" in process_header
        cls.baseline_without_snapshot = source_root.resolve() != root.resolve() and not has_snapshot
        (build / "app_metadata_snapshot.inc").write_text(
            function(process_header, "  class app_metadata_snapshot_t") + ";\n" if has_snapshot else ""
        )
        (build / "app_metadata_member.inc").write_text(
            next((line for line in process_header.splitlines() if line.endswith(" _app_metadata;")), "") + "\n"
        )
        (build / "app_metadata_getters.inc").write_text(
            function(process, "  std::string proc_t::get_last_run_app_name(") + "\n" +
            function(process, "  std::string proc_t::get_running_app_uuid(") + "\n"
        )
        (build / "clear_app_metadata.inc").write_text("\n".join(
            line for line in process.splitlines()
            if line.strip() in ("_app_id = -1;", "_app_name.clear();", "_app = {};") or
            "_app_metadata.store(nullptr" in line or line.strip() == "_app_metadata.publish(nullptr, 0);"
        ))
        config_http = Path(os.environ.get("VIBEPOLLO_TEST_CONFIG_HTTP_SOURCE", source_root / "src/confighttp.cpp")).read_text()
        close_app_start = config_http.index("  void closeApp(")
        close_app_end = config_http.index("\n  }", close_app_start) + len("\n  }")
        (build / "close_app.inc").write_text(config_http[close_app_start:close_app_end])
        (build / "app_polling.inc").write_text(
            function(config_http, "  void getSessionStatus(") + "\n" +
            "void add_current_app(nlohmann::json &file_tree) {\n" +
            next(line for line in config_http.splitlines() if 'file_tree["current_app"] =' in line) + "\n}\n"
        )
        pools_start = config_http.index("    thread_pool_util::ThreadPool blocking_route_pool;")
        pools_end = config_http.index("    clear_token_route_catalog();", pools_start)
        routes_start = config_http.index("    auto register_api_route =", pools_end)
        routes_end = config_http.index('    register_api_route("^/api/pin$', routes_start)
        close_route_start = config_http.rindex("\n", 0, config_http.index('"^/api/apps/close$"')) + 1
        close_route_end = config_http.index("\n    register_", close_route_start)
        close_route = config_http[close_route_start:close_route_end]
        nightly_start = config_http.rindex("\n", 0, config_http.index('"^/api/updates/nightly-metadata$"')) + 1
        nightly_route = config_http[nightly_start:config_http.index("\n", nightly_start)]
        (build / "close_app_routes.inc").write_text(
            config_http[pools_start:pools_end] + config_http[routes_start:routes_end] + close_route + "\n" + nightly_route
        )
        cls.binary = build / "session-audio-restore"
        flags = ["-std=c++23", "-pthread", "-Wall", "-Wextra", "-Werror"]
        if instance_start != -1:
            flags += ["-DFIXTURE_APP_INSTANCE"]
        if has_app_metadata:
            flags += ["-DFIXTURE_APP_METADATA"]
        if has_snapshot:
            flags += ["-DFIXTURE_APP_SNAPSHOT"]
        if include := os.environ.get("AUDIO_SNAPSHOT_JSON_INCLUDE_DIR"):
            flags += ["-I", include]
        gio = subprocess.check_output(["pkg-config", "--cflags", "--libs", "gio-2.0"], text=True).split()
        subprocess.run([os.environ.get("CXX", "c++"), *flags, "-I", str(source_root), "-I", str(root),
                        "-I", str(root / "src"), "-I", str(build), str(fixture),
                        str(source_root / "src/audio_context.cpp"), *gio, "-o", str(cls.binary)],
                       check=True, timeout=60)

    def scenario(self, name):
        with self.subTest(scenario=name):
            result = subprocess.run([self.binary, name], capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_query_only_shutdown_restores_preference(self):
        self.scenario("shutdown-usb-no-worker")

    def test_query_only_shutdown_preserves_newer_choice(self):
        self.scenario("shutdown-usb-no-worker-newer")

    def test_query_only_shutdown_restores_hdmi_history(self):
        self.scenario("shutdown-usb-query-only")
        self.scenario("shutdown-usb-query-only-fast")

    def test_query_only_shutdown_with_time_preserves_newer_choice(self):
        self.scenario("shutdown-usb-query-only-newer")

    def test_paired_shutdown_with_slow_echo_retains_usb(self):
        self.scenario("shutdown-usb-staged-slow")

    def test_paired_shutdown_fits_three_separate_stages(self):
        self.scenario("shutdown-usb-staged-uniform")

    def test_paired_shutdown_preserves_intervening_choice(self):
        self.scenario("shutdown-usb-staged-switch")

    def test_paired_shutdown_prioritizes_usb_in_short_window(self):
        self.scenario("shutdown-usb-staged-short")

    def test_paired_worker_callbacks_with_independent_delays(self):
        fixture = Path(__file__).resolve().with_name("test_session_audio_restore_callbacks.c")
        root = fixture.parents[4]
        worker = (root / "packaging/linux/vibepollo-session-audio-restore.c").read_text()
        with tempfile.TemporaryDirectory(prefix="audio-callbacks-") as tmp:
            path = Path(tmp)
            (path / "worker_callbacks.inc").write_text(
                worker[worker.index("static const char key"):worker.index("static const struct pw_metadata_events")] +
                worker[worker.index("static void done("):worker.index("static void on_error(")]
            )
            binary = path / "callbacks"
            subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                            "-I", root, "-I", path, fixture, "-o", binary], check=True, timeout=30)
            subprocess.run([binary], check=True, timeout=5)

    def test_query_only_capability_timing_does_not_change_the_route(self):
        self.scenario("shutdown-usb-query-only-buffered-newer")
        self.scenario("shutdown-usb-query-only-inflight-newer")
        for timing in ("near", "boundary", "expired"):
            for selection in ("", "-newer"):
                self.scenario("shutdown-usb-query-only-slow-capability-" + timing + selection)

    def test_reconnect_and_shutdown_schedules(self):
        for case in ("late-owned-last-reply-removal", "late-owned-last-reply-removal-newer",
                     "shutdown-usb-query-only-slow-capability", "shutdown-usb-query-only-slow-capability-newer",
                     "late-owned-last-reply", "late-owned-last-reply-newer", "shutdown-usb-paired-available-slow-support",
                     "retained-refresh-long", "retained-refresh-transients", "retained-refresh-preexisting-long",
                     "late-owned-first-stalled", "shutdown-usb-no-worker-latency", "shutdown-usb-paired-available",
                     "shutdown-usb-query-only-delayed-jitter"):
            with self.subTest(case=case):
                self.scenario(case)

    def test_discovery_and_teardown_budgets(self):
        for case in ("native-stereo-slow-metadata-delayed", "native-stereo-slow-metadata-delayed-newer",
                     "late-owned-delayed-read", "late-owned-delayed-read-newer", "late-owned-delayed-both",
                     "shutdown-usb-query-only-delayed", "shutdown-usb-query-only-delayed-newer",
                     "retained-refresh-preexisting-default", "retained-refresh-preexisting-stall"):
            self.scenario(case)

    def test_late_shutdown_without_modules_restores_hdmi(self):
        self.scenario("late-no-modules")

    def test_late_shutdown_without_modules_preserves_newer_choice(self):
        self.scenario("late-no-modules-newer")

    def test_late_shutdown_with_modules_restores_hdmi(self):
        self.scenario("late-owned")

    def test_late_shutdown_with_modules_preserves_newer_choice(self):
        self.scenario("late-owned-newer")

    def test_late_shutdown_with_modules_requires_ownership(self):
        self.scenario("late-owned-stalled")

    def test_failed_retained_refresh_defers_module_teardown(self):
        self.scenario("retained-refresh-failed")

    def test_failed_retained_refresh_preserves_reused_module(self):
        self.scenario("retained-refresh-failed-reused")

    def test_retained_refresh_recreates_disappeared_stereo(self):
        self.scenario("retained-refresh-missing")

    def test_retained_refresh_reuses_live_owned_stereo(self):
        self.scenario("retained-refresh-healthy")
        self.scenario("retained-refresh-default-slow")

    def test_retained_refresh_leaves_replacement_stereo_unowned(self):
        self.scenario("retained-refresh-replaced")

    def test_retained_refresh_recovers_from_transient_reads(self):
        for scenario in ("retained-refresh-inventory", "retained-refresh-malformed-reused",
                         "retained-refresh-slow", "retained-refresh-default"):
            self.scenario(scenario)

    def test_recovered_native_stereo_restores_hdmi(self):
        self.scenario("native-stereo-mixed")

    def test_prompt_native_stereo_restores_hdmi(self):
        self.scenario("native-stereo-prompt")

    def test_recovered_native_stereo_with_slow_metadata_restores_hdmi(self):
        self.scenario("native-stereo-slow-metadata")

    def test_recovered_native_stereo_with_slow_metadata_preserves_newer_choice(self):
        self.scenario("native-stereo-slow-metadata-newer")

    def test_recovered_native_stereo_preserves_newer_choice(self):
        self.scenario("native-stereo-mixed-newer")

    def test_restore_with_incomplete_inventory_and_recoverable_broker_errors(self):
        for case in ("routing-index-stale-details", "routing-fast-error", "fallback-ack-applied-reads",
                     "transient-ownership-outage-removal", "transient-ownership-outage-removal-newer",
                     "fallback-temporary-shutdown-asymmetric", "fallback-temporary-shutdown-lookup"):
            with self.subTest(case=case):
                self.scenario(case)

    def test_discovery_progresses_with_combined_slow_replies(self):
        self.scenario("capture-slow-discovery-combined")

    def test_discovery_progresses_with_stalled_server_identification(self):
        self.scenario("capture-slow-discovery-stalled")
        self.scenario("capture-slow-discovery-real-metadata-slow")

    def test_discovery_preserves_responsive_pipewire_and_native_capture(self):
        self.scenario("capture-slow-discovery-fast")
        self.scenario("capture-slow-discovery-native")

    def test_discovery_retry_does_not_write_after_disconnect(self):
        self.scenario("capture-slow-discovery-cancel")

    def test_clipped_settlement_preserves_later_manual_choice(self):
        self.scenario("settle-assignment-manual-130")

    def test_settlement_preserves_manual_choice_with_slower_reads(self):
        self.scenario("settle-assignment-manual-140")

    def test_settlement_recovers_applied_and_unreadable_routes(self):
        for case in ("settle-assignment-applied", "settle-assignment-unreadable", "settle-assignment-different"):
            self.scenario(case)

    def test_shutdown_inventory_jitter_preserves_required_hdmi_write(self):
        self.scenario("shutdown-hdmi-jitter")

    def test_shutdown_inventory_jitter_preserves_usb_and_hdmi_fallback(self):
        self.scenario("shutdown-usb-jitter")

    def test_shutdown_preserves_hdmi_and_usb_under_uniform_delays(self):
        self.scenario("shutdown-hdmi-uniform")
        self.scenario("shutdown-usb-uniform")

    def test_shutdown_bounds_inventory_wait_and_preserves_newer_choices(self):
        for case in ("shutdown-hdmi-timeout", "shutdown-hdmi-newer", "shutdown-usb-newer"):
            self.scenario(case)

    def test_restore_with_short_shutdown_and_discovery_recovery(self):
        for case in ("routing-pulse-long", "routing-index-stale-unavailable",
                     "fallback-persistent-tight-headset", "fallback-persistent-tight-overlap",
                     "fallback-persistent-tight-feasible", "fallback-persistent-tight-no-list",
                     "lost-ack-deferred-applied-outage",
                     "routing-snapshot-combined", "fallback-ack-returned-tight-inventory",
                     "fallback-ack-returned-tight-write",
                     "fallback-persistent-tight-virtual", "persistent-restore-write-tight",
                     "fallback-host-write-reject-tight-virtual", "fallback-ack-returned-tight"):
            self.scenario(case)

    def test_slow_and_stale_route_replies(self):
        for case in ("routing-pulse-relay", "routing-snapshot-relay", "routing-index-stale-short",
                     "fallback-persistent-drained-virtual", "persistent-restore-write-slow",
                     "persistent-restore-write-details", "fallback-host-write-reject-slow-virtual",
                     "fallback-ack-applied-stale"):
            with self.subTest(case=case):
                self.scenario(case)

    def test_staged_discovery_and_guarded_restore_under_combined_delays(self):
        for case in ("routing-index-combined", "routing-index-replaced", "routing-pulse-delayed",
                     "fallback-ack-applied-unknown-reads", "fallback-ack-returned-timeout-slow",
                     "fallback-ack-returned-slow", "fallback-ack-returned-slow-newer",
                     "fallback-temporary-shutdown-slower"):
            self.scenario(case)

    def test_first_client_reserves_discovery_until_claim_or_cancellation(self):
        self.scenario("routing-clients")
        self.scenario("routing-clients-cancel")
        self.scenario("routing-clients-retry")
        self.scenario("routing-clients-retry-cancel")

    def test_index_can_recover_after_bulk_timeout_or_resumable_outage(self):
        self.scenario("routing-index")
        self.scenario("routing-index-reconnect")
        self.scenario("routing-index-outage")

    def test_audio_recovery_with_delayed_service_and_current_inventory(self):
        for case in ("routing-index-stale", "routing-slow-controller", "routing-metadata-returns",
                     "routing-active-returns", "transient-ownership-outage-extended",
                     "transient-ownership-outage-extended-newer", "fallback-ack-applied-absent",
                     "fallback-ack-applied-pactl", "join-unload-slow-broker"):
            with self.subTest(case=case):
                self.scenario(case)

    def test_slow_snapshot_with_returning_device_and_metadata_rejection(self):
        self.scenario("routing-snapshot")
        self.scenario("routing-snapshot-reject")

    def test_lost_acknowledgement_does_not_overrun_join(self):
        self.scenario("routing-slow-ack")
        self.scenario("persistent-late-ack-two-stale")

    def test_unprovable_native_ownership_preserves_the_current_output(self):
        self.scenario("routing-pulse-fallback")
        self.scenario("routing-pulse-selected")

    def test_delayed_broker_and_full_shutdown_drain(self):
        for scenario in ("routing-snapshot-slow", "routing-wire-slow", "join-unload-slow",
                         "fallback-inspection-virtual", "fallback-temporary-shutdown-full"):
            self.scenario(scenario)

    def test_slow_terminal_reads_writes_unloads_and_shutdown(self):
        self.scenario("routing-pulse-retry")
        self.scenario("routing-wire-retry")
        self.scenario("routing-pulse-slow")
        self.scenario("fallback-temporary-shutdown-drain")

    def test_metadata_snapshot_survives_transfer_and_clear(self):
        if self.baseline_without_snapshot:
            self.skipTest("Selected baseline predates snapshot transfer")
        self.scenario("metadata-transfer")

    def test_hdmi_returns_after_terminal_cleanup(self):
        self.scenario("delayed-hdmi")

    def test_new_preference_can_be_inactive(self):
        self.scenario("new-preference")

    def test_automatic_policy_is_restored(self):
        self.scenario("automatic")

    def test_rejected_automatic_restore_requires_ownership_for_fallback(self):
        self.scenario("automatic-delete-rejected")
        self.scenario("automatic-delete-newer")
        self.scenario("automatic-delete-unknown")

    def test_preference_is_restored_without_effective_default(self):
        self.scenario("empty-effective")

    def test_pulse_audio_still_restores_present_output(self):
        self.scenario("pulse")

    def test_pulse_audio_preserves_new_output(self):
        self.scenario("pulse-new-output")

    def test_failed_assignment_does_not_restore(self):
        self.scenario("assignment-failed")

    def test_each_snapshot_read_has_time_for_a_slow_broker_reply(self):
        self.scenario("slow-delayed-hdmi")

    def test_transient_ownership_read_is_retried(self):
        self.scenario("retry-owned")
        self.scenario("retry-owned-pulse")

    def test_retry_respects_newer_unavailable_preference(self):
        self.scenario("retry-new-preference")

    def test_persistently_unavailable_ownership_is_bounded(self):
        self.scenario("retry-unavailable")
        self.scenario("retry-timeout")

    def test_confirmed_assignment_recovers_after_two_fast_ownership_failures(self):
        self.scenario("retry-double-owned-virtual")
        self.scenario("retry-double-owned-pulse")
        self.scenario("retry-double-new-preference")

    def test_transient_ownership_outage(self):
        self.scenario("transient-ownership-outage")
        self.scenario("transient-ownership-outage-newer")
        self.scenario("transient-ownership-outage-long")
        self.scenario("transient-ownership-outage-long-newer")

    def test_hdmi_returned_before_final_write(self):
        for case in ("timeout", "timeout-newer", "rejected", "rejected-newer", "unknown"):
            with self.subTest(case=case):
                self.scenario("fallback-ack-returned-" + case)

    def test_slow_ownership_read_restores_only_the_owned_route(self):
        self.scenario("restore-delay")
        self.scenario("persistent-restore-delay")
        self.scenario("persistent-restore-delay-new")
        self.scenario("persistent-restore-delay-700")
        self.scenario("persistent-restore-delay-700-new")
        self.scenario("persistent-restore-delay-800")
        self.scenario("persistent-restore-delay-800-new")
        self.scenario("persistent-restore-delay-980")
        self.scenario("persistent-restore-delay-980-new")
        self.scenario("persistent-restore-delay-first-only")

    def test_uniformly_slow_ownership_read_preserves_newer_choices(self):
        for mode in ("", "-pulse"):
            for delay in (1250, 1600):
                self.scenario(f"persistent-restore-delay-{delay}{mode}")
                self.scenario(f"persistent-restore-delay-{delay}{mode}-new")

    def test_slow_terminal_metadata_read_restores_only_owned_output(self):
        self.scenario("persistent-restore-delay-1900")
        self.scenario("persistent-restore-delay-1900-new")

    def test_slow_pulse_ownership_read_restores_only_owned_output(self):
        self.scenario("persistent-restore-delay-1900-pulse")
        self.scenario("persistent-restore-delay-1900-pulse-new")

    def test_terminal_ownership_read_has_a_retry_after_a_timeout(self):
        self.scenario("persistent-restore-delay-first-timeout")
        self.scenario("persistent-restore-delay-first-timeout-new")

    def test_clear_default_uses_the_configured_preference_for_ownership(self):
        self.scenario("wire-clear")
        self.scenario("wire-clear-new")
        self.scenario("wire-clear-immediate")

    def test_clear_without_metadata_uses_automatic_output_and_preserves_newer_choices(self):
        self.scenario("pulse-clear")
        self.scenario("pulse-clear-new")
        self.scenario("pulse-clear-immediate")
        self.scenario("wire-clear-no-metadata")
        self.scenario("wire-clear-no-metadata-new")

    def test_numeric_sink_is_restored_by_resolved_name(self):
        self.scenario("numeric-owned")
        self.scenario("numeric-owned-pulse")

    def test_missing_numeric_sink_does_not_change_routing(self):
        self.scenario("numeric-missing")

    def test_numeric_resolution_retries_transient_inventory_failure(self):
        self.scenario("numeric-inventory-transient")
        self.scenario("numeric-inventory-timeout")

    def test_slow_numeric_inventory_does_not_prevent_assignment(self):
        self.scenario("numeric-delay")
        self.scenario("numeric-short-slow")
        self.scenario("numeric-short-slow-older")
        self.scenario("numeric-short-slow-1050")
        self.scenario("numeric-short-slow-1050-older")
        self.scenario("numeric-short-slow-missing")

    def test_numeric_assignment_can_use_detailed_inventory_after_short_list_times_out(self):
        self.scenario("numeric-noinfo")
        self.scenario("numeric-noinfo-pulse")
        self.scenario("numeric-noinfo-new")
        self.scenario("numeric-noinfo-new-pulse")

    def test_targeted_numeric_lookup_survives_bulk_inventory_failure(self):
        self.scenario("numeric-noinfo-targeted")
        self.scenario("numeric-noinfo-targeted-pulse")
        self.scenario("numeric-noinfo-new-targeted")
        self.scenario("numeric-noinfo-new-targeted-pulse")
        self.scenario("numeric-noinfo-unverified")

    def test_slow_targeted_index_lookup_resolves_before_writing(self):
        self.scenario("numeric-noinfo-targeted-slow")
        self.scenario("numeric-noinfo-new-targeted-slow")
        self.scenario("numeric-noinfo-targeted-slower")
        self.scenario("numeric-noinfo-new-targeted-slower")
        self.scenario("numeric-noinfo-old-slow")

    def test_uniformly_slow_numeric_lookup_resolves_before_capture(self):
        self.scenario("numeric-noinfo-targeted-1600-slow")
        self.scenario("numeric-noinfo-new-targeted-1600-slow")

    def test_slow_numeric_sink(self):
        self.scenario("numeric-noinfo-all-slow")
        self.scenario("numeric-noinfo-details-1900-slow")
        self.scenario("numeric-noinfo-targeted-1900-slow")
        self.scenario("numeric-slow-reused")

    def test_numeric_sink_preserves_newer_output(self):
        self.scenario("numeric-new-output")
        self.scenario("numeric-new-output-pulse")

    def test_applied_assignment_with_lost_ack_is_restored(self):
        self.scenario("lost-ack-applied")
        self.scenario("lost-ack-applied-pulse")

    def test_lost_ack_without_owned_route_does_not_restore(self):
        self.scenario("lost-ack-unapplied")
        self.scenario("lost-ack-new-preference")
        self.scenario("lost-ack-applied-then-new-preference")

    def test_lost_ack_rechecks_an_initially_unchanged_preference(self):
        self.scenario("persistent-late-ack-visible")
        self.scenario("persistent-late-ack-visible-new")
        self.scenario("persistent-late-ack-unapplied")

    def test_failed_late_ack_recheck_defers_to_terminal_ownership(self):
        self.scenario("persistent-late-ack-recheck")
        self.scenario("persistent-late-ack-recheck-new")

    def test_interrupted_worker_assignment_is_reconciled_without_replay(self):
        self.scenario("worker-signal")
        self.scenario("worker-signal-new")
        self.scenario("worker-signal-unapplied-later")

    def test_lost_ack_reconciles_at_terminal_after_immediate_reads_fail(self):
        self.scenario("lost-ack-deferred-applied")
        self.scenario("lost-ack-deferred-applied-pulse")

    def test_deferred_reconciliation_requires_current_ownership(self):
        self.scenario("lost-ack-deferred-unapplied")
        self.scenario("lost-ack-deferred-new-preference")
        self.scenario("lost-ack-deferred-unavailable")

    def test_stale_owned_virtual_preference_restores_captured_hdmi(self):
        self.scenario("stale-virtual-stereo")
        self.scenario("stale-virtual-surround")

    def test_stale_owned_virtual_preference_without_host_uses_automatic_policy(self):
        self.scenario("stale-virtual-no-host")

    def test_virtual_sink_recovery_respects_other_owners(self):
        self.scenario("preexisting-virtual")
        self.scenario("stale-virtual-new-preference")

    def test_stale_auto_null_uses_captured_host_or_automatic_policy(self):
        self.scenario("stale-auto-null")
        self.scenario("stale-auto-null-no-host")

    def test_persistent_streaming_sink_restores_fallback_and_preference(self):
        self.scenario("fallback-persistent-virtual")
        self.scenario("fallback-persistent-headset")

    def test_available_preference_keeps_host_ahead_of_persistent_stream_sink(self):
        self.scenario("fallback-preferred-available")
        self.scenario("fallback-returns-virtual")
        self.scenario("fallback-returns-headset")

    def test_unknown_preferred_route_does_not_prevent_promoting_verified_host(self):
        self.scenario("fallback-noinfo-virtual")
        self.scenario("fallback-noinfo-headset")
        self.scenario("fallback-preferred-unknown")
        self.scenario("fallback-enumerated-preferred-malformed")
        self.scenario("fallback-new-virtual")

    def test_owned_module_restores_fallback_and_preference(self):
        self.scenario("fallback-temporary")
        self.scenario("fallback-temporary-replug")
        self.scenario("fallback-temporary-unload")
        self.scenario("fallback-temporary-newer")

    def test_restore_promotes_only_an_observed_host_fallback(self):
        self.scenario("fallback-host-absent")

    def test_targeted_host_route_lookup_survives_bulk_inventory_failure(self):
        self.scenario("fallback-inventory-unavailable")
        self.scenario("fallback-inventory-unavailable-virtual")
        self.scenario("fallback-inventory-unavailable-disconnected")
        self.scenario("fallback-inventory-unavailable-newer")
        self.scenario("fallback-inventory-malformed")
        self.scenario("fallback-host-write-reject-noinfo-virtual")

    def test_slow_targeted_host_lookup_preserves_fallback_and_newer_choice(self):
        self.scenario("fallback-inventory-slow-targeted-virtual")
        self.scenario("fallback-inventory-slow-targeted-new-virtual")
        self.scenario("fallback-inventory-slow-targeted-1250-virtual")
        self.scenario("fallback-inventory-slow-targeted-1250-new-virtual")
        self.scenario("fallback-inventory-slow-targeted-1250-disconnected-virtual")

    def test_uniformly_slow_host_lookups_preserve_only_available_owned_fallbacks(self):
        self.scenario("fallback-inventory-slow-targeted-1600-virtual")
        self.scenario("fallback-inventory-slow-targeted-1600-new-virtual")
        self.scenario("fallback-inventory-slow-targeted-1600-disconnected-virtual")

    def test_rtsp_watchdog_covers_capture_and_excludes_terminal_audio_cleanup(self):
        self.scenario("fallback-join-success")
        self.scenario("fallback-join-rejected")
        self.scenario("fallback-join-stalled")
        self.scenario("join-unload-stall")

    def test_early_disconnect_during_audio_setup(self):
        self.scenario("startup-disconnect-virtual")
        self.scenario("startup-disconnect-numeric")

    def test_disconnect_during_numeric_resolution_skips_assignment(self):
        self.scenario("disconnect-during-index-resolution")

    def test_retained_shutdown_restores_routing_and_removes_modules_in_budget(self):
        self.scenario("fallback-temporary-shutdown-fast")
        self.scenario("fallback-temporary-shutdown-slow")

    def test_retained_shutdown_reserves_time_for_unloads_when_routing_times_out(self):
        self.scenario("fallback-temporary-shutdown-budget-exhausted")

    def test_direct_audio_final_release_stays_under_rtsp_watchdog(self):
        self.scenario("direct-join-healthy")
        self.scenario("direct-join-server-loss")

    def test_queued_close_does_not_terminate_a_replacement(self):
        self.scenario("close-replacement")
        self.scenario("close-relaunch")

    def test_close_while_polling_apps_and_status(self):
        self.scenario("close-polling")

    def test_close_app_keeps_other_requests_responsive_during_audio_cleanup(self):
        self.scenario("fallback-close-fast-virtual")
        self.scenario("fallback-close-delayed-virtual")
        self.scenario("fallback-close-delayed-new-virtual")

    def test_close_app_finishes_while_nightly_metadata_is_pending(self):
        self.scenario("close-nightly-busy")

    def test_close_app_waits_for_slow_retained_audio_cleanup(self):
        self.scenario("fallback-close-uniform")

    def test_terminal_inventory_retries_failure_and_timeout(self):
        self.scenario("fallback-inventory-retry-headset")
        self.scenario("fallback-inventory-retry-virtual")
        self.scenario("fallback-inventory-timeout-headset")
        self.scenario("fallback-inventory-timeout-virtual")
        self.scenario("fallback-persistent-noinfo")
        self.scenario("fallback-persistent-slow")
        self.scenario("fallback-inventory-slow-details-virtual")
        self.scenario("fallback-inventory-slow-details-new-virtual")
        self.scenario("fallback-inventory-slow-details-disconnected-virtual")
        self.scenario("fallback-inventory-slow-details-1050-virtual")
        self.scenario("fallback-inventory-slow-details-1050-new-virtual")
        self.scenario("fallback-inventory-slow-details-1050-disconnected-virtual")

    def test_rejected_final_metadata_write_requires_ownership_for_fallback(self):
        self.scenario("persistent-restore-write-rejected")
        self.scenario("persistent-restore-write-rejected-changed")
        self.scenario("persistent-restore-write-rejected-disconnected")
        self.scenario("persistent-restore-write-unknown")
        self.scenario("stale-auto-null-reject-virtual")

    def test_rejected_intermediate_host_write_uses_guarded_fallback(self):
        self.scenario("fallback-host-write-reject-virtual")
        self.scenario("fallback-ack-rejected")

    def test_slow_metadata_write_restores_only_an_owned_output(self):
        self.scenario("persistent-slow-write-800")
        self.scenario("persistent-slow-write")
        self.scenario("persistent-slow-write-ack")
        self.scenario("persistent-slow-write-new")
        self.scenario("persistent-slow-write-1600")
        self.scenario("persistent-slow-write-1600-new")
        self.scenario("persistent-slow-write-1900")
        self.scenario("persistent-slow-write-1900-new")

    def test_stalled_metadata_write_releases_terminal_cleanup_without_replay(self):
        self.scenario("persistent-restore-stall")
        self.scenario("persistent-restore-stall-new")
        self.scenario("fallback-stall-virtual")
        self.scenario("persistent-restore-delay")

    def test_listed_preference_with_unavailable_active_port_uses_host(self):
        self.scenario("fallback-route-unavailable-headset")
        self.scenario("fallback-route-unavailable-virtual")

    def test_captured_host_with_unknown_active_port_availability_is_restored(self):
        self.scenario("fallback-host-unknown")
        self.scenario("fallback-host-unknown-virtual")

    def test_unavailable_or_unverified_host_port_keeps_one_write(self):
        self.scenario("fallback-host-disconnected")
        self.scenario("fallback-host-port-missing")
        self.scenario("fallback-host-port-malformed")

    def test_enumerated_host_ports_can_restore_fallback(self):
        self.scenario("fallback-enumerated-host-available")
        self.scenario("fallback-enumerated-host-available-virtual")
        self.scenario("fallback-enumerated-host-unknown")
        self.scenario("fallback-enumerated-host-unknown-virtual")

    def test_disconnected_enumerated_preferred_ports_use_host(self):
        self.scenario("fallback-enumerated-preferred-disconnected")
        self.scenario("fallback-enumerated-preferred-disconnected-virtual")

    def test_selectable_enumerated_preferred_ports_keep_host_fallback(self):
        self.scenario("fallback-enumerated-preferred-available")
        self.scenario("fallback-enumerated-preferred-unknown")

    def test_disconnected_or_malformed_enumerated_ports_keep_one_write(self):
        self.scenario("fallback-enumerated-host-disconnected")
        self.scenario("fallback-enumerated-host-malformed")

    def test_lost_intermediate_ack_preserves_hdmi_preference(self):
        self.scenario("fallback-ack-applied-headset")
        self.scenario("fallback-ack-applied-virtual")

    def test_intermediate_ack_reconciliation_requires_ownership(self):
        self.scenario("fallback-ack-unapplied")
        self.scenario("fallback-ack-unverified")
        self.scenario("fallback-ack-newer")

    def test_new_selection_between_restoration_writes_is_preserved(self):
        self.scenario("fallback-newer")
        self.scenario("fallback-host-unknown-newer")
        self.scenario("fallback-enumerated-host-newer")

    def test_same_stream_recovers_from_read_only_discovery_outage(self):
        for case in ("index", "preference", "index-cancel", "preference-cancel"):
            with self.subTest(case=case):
                self.scenario("capture-retry-" + case)

    def test_hidden_preference_and_delayed_cleanup(self):
        for case in ("routing-controller-hidden", "routing-late-unload", "fallback-persistent-slow-both"):
            with self.subTest(case=case):
                self.scenario(case)

    def test_late_ownership_or_unload_uses_the_available_retry_time(self):
        for case in ("routing-wire-late", "routing-pulse-late", "join-unload-late"):
            with self.subTest(case=case):
                self.scenario(case)

    def test_unavailable_effective_output_needs_a_restorable_preference(self):
        for mode in ("server-late", "preference-late", "no-metadata"):
            with self.subTest(mode=mode):
                self.scenario("routing-snapshot-" + mode)

    def test_numeric_discovery_recovers_during_the_same_assignment(self):
        self.scenario("routing-index-recover")

    def test_slow_discovery_does_not_consume_the_host_write_budget(self):
        self.scenario("fallback-persistent-delayed-details")

    def test_retained_shutdown_overlaps_removal_after_a_nightly_drain(self):
        self.scenario("fallback-temporary-shutdown-nightly")
        self.scenario("fallback-temporary-shutdown-short")

    def test_startup_retries_server_identification_and_preference(self):
        self.scenario("snapshot-server-failure")
        self.scenario("snapshot-server-timeout")
        self.scenario("snapshot-preference-failure")
        self.scenario("snapshot-preference-timeout")

    def test_retried_snapshot_preserves_automatic_and_newer_selection(self):
        self.scenario("snapshot-preference-automatic")
        self.scenario("snapshot-preference-newer")

    def test_older_broker_can_restore_effective_default(self):
        self.scenario("older-broker")


if __name__ == "__main__":
    unittest.main()
