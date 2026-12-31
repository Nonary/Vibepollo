"""Exercise native AMF PreAnalysis configuration with a fake property store."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[4]


def extract(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


class PreAnalysis(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory(prefix="amf-preanalysis-")
        cls.addClassCleanup(directory.cleanup)
        work = Path(directory.name)
        amf = (ROOT / "src/amf/amf_d3d11.cpp").read_text()
        header = (ROOT / "src/amf/amf_d3d11.h").read_text()
        pieces = {
            "state.inc": extract(header, "    bool preanalysis_enabled", "    bool enforce_hrd_enabled"),
            "configure.inc": (
                extract(amf, "    preanalysis_enabled = false;", "    auto set_optional_max_au_size")
                + extract(amf, "    auto set_verified_bool", "    // A refused or rounded slice count")
                + extract(amf, "    // AMD's TranscodePipeline sample", "    // Sunshine's legacy AMF path")
            ),
            "verify.inc": extract(amf, "    // Some runtimes accept a property before Init",
                                  "    // Verify against the same effective limit"),
            "surface_flags.inc": extract(amf, "    input_surface_desc.BindFlags =", "\n\n"),
            "surface_count.inc": extract(amf, "    active_input_surface_count = lifecycle::initial_input_surface_count",
                                         "\n    if (!ensure_input_surface_count"),
        }
        for name, code in pieces.items():
            (work / name).write_text(code)
        sdk = ROOT / "third-party/build-deps/third-party/FFmpeg/AMF/amf/public/include"
        fixture = Path(__file__).with_name("fixtures") / "amf_preanalysis_harness.cpp"
        cls.binary = work / "check-preanalysis"
        subprocess.run([
            os.environ.get("CXX", "g++"), "-std=c++20", "-I", str(ROOT), "-I", str(sdk),
            "-I", str(work), str(fixture), "-o", str(cls.binary),
        ], check=True, timeout=30)

    def check(self, scenario, expected, *, logs=(), absent_logs=(), **settings):
        for codec in ("h264", "hevc"):
            with self.subTest(codec=codec, scenario=scenario, **settings):
                result = subprocess.run([
                    str(self.binary), codec, scenario,
                    *(f"{key}={value}" for key, value in settings.items()),
                ], check=True, capture_output=True, text=True, timeout=5)
                self.assertEqual(result.stdout.strip(), expected, result.stderr)
                for message in logs:
                    self.assertIn(message, result.stderr)
                for message in absent_logs:
                    self.assertNotIn(message, result.stderr)

    def test_read_only_peak_vbr_keeps_preanalysis(self):
        # Final RC, PA state, lookahead setting, initial pool size, shader binding.
        self.check("read-only-peak", "2 1 1 6 1")

    def test_explicit_peak_vbr_keeps_preanalysis(self):
        self.check("explicit-peak", "2 1 1 6 1",
                   absent_logs=("failed to apply PreAnalysis", "continuing with the driver default"))

    def test_refused_required_preanalysis_reports_failure(self):
        self.check("explicit-peak", "configure rejected", pa_write="read-only-off",
                   logs=("warning: AMF: failed to apply PreAnalysis (",),
                   absent_logs=("continuing with the driver default",))
        self.check("explicit-peak", "configure rejected", lookahead="read-only",
                   logs=("warning: AMF: failed to apply PreAnalysis lookahead depth (",),
                   absent_logs=("continuing with the driver default",))

    def test_peak_vbr_preset_can_suppress_preanalysis(self):
        self.check("read-only-peak", "2 0 0 4 0", pa_write="read-only-off",
                   logs=("warning: AMF: disabling PreAnalysis because its controls are unavailable",),
                   absent_logs=("failed to apply PreAnalysis", "continuing with the driver default"))
        self.check("read-only-peak", "2 0 0 4 0", lookahead="read-only",
                   logs=("warning: AMF: disabling PreAnalysis because its controls are unavailable",),
                   absent_logs=("failed to apply PreAnalysis", "continuing with the driver default"))
        self.check("read-only-peak", "verify rejected", lookahead="read-only", pa_after="private")

    def test_cbr_guard_and_peak_vbr_boundaries(self):
        self.check("accepted-cbr", "cbr 0 0 4 0")
        self.check("read-only-cbr", "cbr 0 0 4 0")
        self.check("read-only-peak", "2 0 0 4 0", rc_read="private")
        self.check("read-only-peak", "2 0 0 4 0", capability="absent", pa_write="absent")
        self.check("read-only-peak", "2 0 0 4 0", pa_write="absent")
        self.check("read-only-peak", "2 0 0 4 0", lookahead="absent")
        self.check("read-only-peak", "verify rejected", rc_after="cbr")
        self.check("read-only-peak", "verify rejected", rc_after="private")

    def test_disable_requires_post_init_confirmation(self):
        self.check("accepted-cbr", "verify rejected", pa_write="read-only-on", pa_after="private")
        self.check("accepted-cbr", "verify rejected", pa_after="failed")

    def test_confirmed_disable_is_accepted(self):
        self.check("accepted-cbr", "cbr 0 0 4 0")
        self.check("accepted-cbr", "cbr 0 0 4 0", pa_write="read-only-on", pa_after="off")
        self.check("accepted-cbr", "cbr 0 0 4 0", pa_write="read-only-off", pa_after="off")

    def test_disable_verification_boundaries(self):
        self.check("accepted-cbr", "cbr 0 0 4 0", pa_write="absent")
        self.check("accepted-cbr", "verify rejected", pa_after="on")
        self.check("accepted-cbr", "configure rejected", pa_write="failed")


class PreAnalysisSetup(unittest.TestCase):
    def test_setup_without_enter_class_context(self):
        class CompatiblePreAnalysis(PreAnalysis):
            @classmethod
            def enterClassContext(cls, context):
                raise AttributeError("enterClassContext is unavailable on Python 3.10")

        self.addCleanup(CompatiblePreAnalysis.doClassCleanups)
        CompatiblePreAnalysis.setUpClass()
        binary = CompatiblePreAnalysis.binary
        self.assertTrue(binary.is_file())
        CompatiblePreAnalysis().test_read_only_peak_vbr_keeps_preanalysis()
        CompatiblePreAnalysis.doClassCleanups()
        self.assertFalse(binary.parent.exists())

    def test_setup_cleans_up_after_compiler_error(self):
        class FailingPreAnalysis(PreAnalysis):
            pass

        self.addCleanup(FailingPreAnalysis.doClassCleanups)
        with mock.patch.object(subprocess, "run", side_effect=subprocess.CalledProcessError(1, "g++")):
            with self.assertRaises(subprocess.CalledProcessError):
                FailingPreAnalysis.setUpClass()
        work = FailingPreAnalysis.binary.parent
        self.assertTrue(work.is_dir())
        FailingPreAnalysis.doClassCleanups()
        self.assertFalse(work.exists())


if __name__ == "__main__":
    unittest.main()
