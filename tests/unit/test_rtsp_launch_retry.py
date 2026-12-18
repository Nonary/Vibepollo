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
        cpp.write_text(template.replace("@ENTRIES@", entries).replace("@METHODS@", methods))
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++23", "-pthread", "-I", str(root),
            str(cpp), "-o", str(cls.binary),
        ], check=True)

    def test_retry_reuses_prepared_launch_past_original_deadline(self):
        subprocess.run([str(self.binary), "retry"], check=True, timeout=10)

    def test_retry_preserves_reserved_cipher_and_startup_claim(self):
        subprocess.run([str(self.binary), "reserved"], check=True, timeout=10)

    def test_independent_attempts_and_plaintext(self):
        subprocess.run([str(self.binary), "independent"], check=True, timeout=10)
