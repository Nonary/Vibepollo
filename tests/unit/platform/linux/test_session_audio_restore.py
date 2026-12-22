#!/usr/bin/env python3
"""Exercise the brokered Linux audio control and shared lifecycle without an audio server."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class SessionAudioRestore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fixture = Path(__file__).resolve().with_suffix(".cpp")
        root = fixture.parents[4]
        source = Path(os.environ.get("VIBEPOLLO_TEST_AUDIO_SOURCE", root / "src/platform/linux/audio.cpp")).read_text()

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
        config_http = Path(os.environ.get("VIBEPOLLO_TEST_CONFIG_HTTP_SOURCE", root / "src/confighttp.cpp")).read_text()
        close_app_start = config_http.index("  void closeApp(")
        close_app_end = config_http.index("\n  }", close_app_start) + len("\n  }")
        (build / "close_app.inc").write_text(config_http[close_app_start:close_app_end])
        routes_start = config_http.index("    auto register_api_route =")
        routes_end = config_http.index('    register_api_route("^/api/pin$', routes_start)
        close_routes = [line for line in config_http.splitlines() if '"^/api/apps/close$"' in line]
        (build / "close_app_routes.inc").write_text(
            config_http[routes_start:routes_end] + "    (void) register_blocking_api_route;\n" + "\n".join(close_routes)
        )
        cls.binary = build / "session-audio-restore"
        flags = ["-std=c++23", "-pthread", "-Wall", "-Wextra", "-Werror"]
        if include := os.environ.get("AUDIO_SNAPSHOT_JSON_INCLUDE_DIR"):
            flags += ["-I", include]
        gio = subprocess.check_output(["pkg-config", "--cflags", "--libs", "gio-2.0"], text=True).split()
        subprocess.run([os.environ.get("CXX", "c++"), *flags, "-I", str(root), "-I", str(build),
                        str(fixture), str(root / "src/audio_context.cpp"), *gio, "-o", str(cls.binary)],
                       check=True, timeout=60)

    def scenario(self, name):
        with self.subTest(scenario=name):
            result = subprocess.run([self.binary, name], capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)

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

    def test_terminal_ownership_read_has_a_retry_after_a_timeout(self):
        self.scenario("persistent-restore-delay-first-timeout")
        self.scenario("persistent-restore-delay-first-timeout-new")

    def test_clear_default_uses_the_configured_preference_for_ownership(self):
        self.scenario("wire-clear")
        self.scenario("wire-clear-new")
        self.scenario("wire-clear-immediate")

    def test_untrackable_clear_preserves_host_and_newer_choices(self):
        self.scenario("pulse-clear")
        self.scenario("pulse-clear-new")
        self.scenario("pulse-clear-immediate")
        self.scenario("wire-clear-no-metadata")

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

    def test_close_app_keeps_other_requests_responsive_during_audio_cleanup(self):
        self.scenario("fallback-close-fast-virtual")
        self.scenario("fallback-close-delayed-virtual")
        self.scenario("fallback-close-delayed-new-virtual")

    def test_terminal_inventory_retries_failure_and_timeout(self):
        self.scenario("fallback-inventory-retry-headset")
        self.scenario("fallback-inventory-retry-virtual")
        self.scenario("fallback-inventory-timeout-headset")
        self.scenario("fallback-inventory-timeout-virtual")
        self.scenario("fallback-persistent-noinfo")
        self.scenario("fallback-persistent-slow")

    def test_rejected_final_metadata_write_requires_ownership_for_fallback(self):
        self.scenario("persistent-restore-write-rejected")
        self.scenario("persistent-restore-write-rejected-changed")
        self.scenario("persistent-restore-write-rejected-disconnected")
        self.scenario("persistent-restore-write-unknown")
        self.scenario("stale-auto-null-reject-virtual")

    def test_rejected_intermediate_host_write_uses_guarded_fallback(self):
        self.scenario("fallback-host-write-reject-virtual")
        self.scenario("fallback-ack-rejected")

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
