"""Compose the production startup branches with controlled Windows and file APIs."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(os.environ.get("VIBEPOLLO_TEST_SOURCE", Path(__file__).resolve().parents[2]))


def between(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def function(source, signature):
    return between(source, signature, "\n  }") + "\n  }\n"


def fixture():
    source = (ROOT / "src/config.cpp").read_text()
    main = (ROOT / "src/main.cpp").read_text()
    header = (ROOT / "src/config.h").read_text()
    utility = (ROOT / "src/utility.h").read_text()
    first_reader = next(line for line in source.splitlines() if "std::string> read_config_file(" in line)
    # The simulated stream distinguishes the real path and string constructors.
    readers = between(source, first_reader, "  int parse(").replace("std::ifstream", "profile_stream")
    parts = {
        "MACROS": "\n".join(between(utility, "#define " + name + "(", "\n\n")
                             for name in ("KITTY_WHILE_LOOP", "TUPLE_2D", "TUPLE_EL_REF", "TUPLE_EL")),
        "PARSER": between(source, "  bool endline(", "\n  template<typename T, typename F>"),
        "READERS": readers,
        "PARSE": function(source, "  int parse(").replace("std::this_thread::sleep_for(", "fixture_sleep("),
        "COMMAND_NAME": "\n".join(line for line in header.splitlines() if "constexpr std::string_view nvprefs_undo_command" in line),
        "REPAIR": function((ROOT / "src/state_storage.cpp").read_text(), "  bool repair_config_file_permissions(")
        if "repair_config_file_permissions" in readers else "",
        "STARTUP_STATUS": between(main, "  // parse config file", "  auto log_deinit_guard"),
        "POST_PARSE": between(main, "#ifdef _WIN32\n  " +
                              ("if (config::sunshine.cmd.name !=" if "if (config::sunshine.cmd.name !=" in main
                               else "statefile::repair_config_permissions();"),
                              "#ifdef __APPLE__"),
        "COMMANDS": between(main, "std::map<std::string_view", "#ifdef _WIN32\nLRESULT"),
        "UNDO": function((ROOT / "src/entry_handler.cpp").read_text(), "  int restore_nvprefs_undo()"),
    }
    template = Path(__file__).with_suffix(".cpp.in").read_text()
    for key, value in parts.items():
        template = template.replace("@" + key + "@", value)
    return template


class Startup(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.output = Path(temp.name)
        source = cls.output / "startup.cpp"
        source.write_text(fixture())
        for platform in ("linux", "windows"):
            subprocess.run(["c++", "-std=c++23", "-I", str(ROOT), "-DMODEL_" + platform.upper(),
                            str(source), "-o", str(cls.output / platform)], check=True)

    def run_case(self, platform, case, expected):
        with tempfile.TemporaryDirectory(dir=self.output) as directory:
            run = subprocess.run([str(self.output / platform), case, directory],
                                 capture_output=True, text=True, check=True)
        self.assertEqual(tuple(map(int, run.stdout.split())), expected, run.stderr)

    def test_native_accented_path(self):
        self.run_case("windows", "accent", (0, 1, 0, 0, 1, 0))

    def test_native_ascii_control(self):
        result = (0, 1, 0, 0, 1, 0)
        self.run_case("windows", "readable", result)
        self.run_case("windows", "accent_utf8", result)

    def test_native_fresh_path(self):
        self.run_case("windows", "fresh", (0, 1, 0, 0, 1, 0))

    def test_undo_unreadable(self):
        self.run_case("windows", "undo_locked", (0, 0, 0, 1, 0, 0))

    def test_undo_readable(self):
        self.run_case("windows", "undo_readable", (0, 0, 0, 1, 0, 0))

    def test_undo_driver_unavailable(self):
        self.run_case("windows", "undo_no_driver", (0, 0, 0, 0, 0, 0))

    def test_exit_on_failed_read(self):
        self.run_case("linux", "locked", (1, 0, 0, 0, 1, 0))

    def test_exit_controls(self):
        self.run_case("linux", "help", (0, 0, 0, 0, 0, 1))
        self.run_case("linux", "readable", (0, 1, 0, 0, 1, 0))
        self.run_case("windows", "shortcut", (0, 0, 1, 0, 2, 1))

    def test_exit_failed_creation(self):
        self.run_case("linux", "cannot_create", (1, 0, 0, 0, 0, 0))

    def test_acl_recovery(self):
        self.run_case("windows", "recoverable", (0, 1, 1, 0, 2, 0))

    def test_acl_readable_control(self):
        self.run_case("windows", "readable", (0, 1, 0, 0, 1, 0))

    def test_acl_persistent_failure(self):
        self.run_case("windows", "locked", (1, 0, 1, 0, 2, 0))
        self.run_case("windows", "custom_locked", (1, 0, 0, 0, 1, 0))


if __name__ == "__main__":
    unittest.main()
