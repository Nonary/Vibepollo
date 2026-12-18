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

    def test_numeric_sink_is_restored_by_resolved_name(self):
        self.scenario("numeric-owned")
        self.scenario("numeric-owned-pulse")

    def test_missing_numeric_sink_does_not_change_routing(self):
        self.scenario("numeric-missing")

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


if __name__ == "__main__":
    unittest.main()
