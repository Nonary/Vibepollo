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

        # Keep the production adapter intact. The fixture supplies just the
        # session command transport, microphone process, and speaker tables.
        production = (
            section("    std::string trim_session_output(", "    session_command_result_t run_session_command(")
            + section("    auto query_session_audio(", "    std::optional<std::string> session_channel_mapping(")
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


if __name__ == "__main__":
    unittest.main()
