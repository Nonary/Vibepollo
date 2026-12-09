"""Compile the macOS launch/resume display policy without Apple frameworks."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', default='clang++')
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
# The host keeps the launcher's cwd for relative app and profile paths.
startup = (root / 'src/main.cpp').read_text()
assert 'config::parse(argc, argv)' in startup
startup_without_steamos = re.sub(r'#ifdef SUNSHINE_BUILD_STEAMOS\n.*?\n#endif', '', startup, flags=re.S)
assert 'std::filesystem::current_path(' not in startup_without_steamos
macos_platform = (root / 'src/platform/macos/misc.mm').read_text()
assert 'NSBundle.mainBundle.resourceURL.fileSystemRepresentation' in macos_platform

source = (root / 'src/nvhttp.cpp').read_text()
assert source.count('prepare_macos_launch_display(*launch_session);') == 2
assert source.count('launch_session->macos_virtual_display_requested = macos_virtual_display_requested(*launch_session);') == 2
resolve = re.search(r'    bool macos_virtual_display_requested\([^\n]+\n.*?\n    }', source, re.S).group()
prepare = re.search(r'    void prepare_macos_launch_display\([^\n]+\n.*?\n    }', source, re.S).group()
role = re.search(r'enum class role_e[^;]+;', (root / 'src/remote_session.h').read_text()).group()
base = r"""
#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <optional>
namespace remote_session { @ROLE@ }
namespace config {
struct video_t {
  enum class virtual_display_mode_e { disabled, per_client };
  virtual_display_mode_e virtual_display_mode = virtual_display_mode_e::per_client;
} video;
}
using mode = config::video_t::virtual_display_mode_e;
using role = remote_session::role_e;
namespace rtsp_stream {
struct launch_session_t {
  remote_session::role_e role = remote_session::role_e::game;
  std::optional<mode> virtual_display_mode_override;
  std::optional<bool> client_virtual_display_override;
  bool macos_virtual_display_requested = false;
  bool secondary_game_client = false;
};
}
int holds = 0;
int releases = 0;
bool active = false;
int requested_display_config(const rtsp_stream::launch_session_t &) { return 42; }
namespace platf::macos_virtual_display {
void hold_for_launch(int value) { assert(value == 42); ++holds; }
void end_launch_hold() { ++releases; }
void end_pause_hold() { ++releases; }
std::optional<unsigned> active_display_id() { return active ? std::optional<unsigned>{42} : std::nullopt; }
}
@RESOLVE@
@PREPARE@
int main() {
  rtsp_stream::launch_session_t session;
  assert(macos_virtual_display_requested(session));
  session.virtual_display_mode_override = mode::disabled;
  assert(!macos_virtual_display_requested(session));
  prepare_macos_launch_display(session);
  assert(holds == 0 && releases == 2);

  session.virtual_display_mode_override = mode::per_client;
  session.client_virtual_display_override = false;
  assert(!macos_virtual_display_requested(session));

  active = true;
  session.secondary_game_client = true;
  prepare_macos_launch_display(session);
  assert(holds == 0 && releases == 2);

  session.secondary_game_client = false;
  session.client_virtual_display_override = true;
  session.macos_virtual_display_requested = macos_virtual_display_requested(session);
  for (const auto capture_role : {role::game, role::monitor}) {
    session.role = capture_role;
    prepare_macos_launch_display(session);
  }
  session.role = role::input;
  prepare_macos_launch_display(session);
  assert(holds == 2 && releases == 2);
}
""".replace('@ROLE@', role).replace('@RESOLVE@', resolve).replace('@PREPARE@', prepare)
with tempfile.TemporaryDirectory(prefix='macos-launch-role-') as directory:
    harness = Path(directory) / 'role.cpp'
    harness.write_text(base)
    binary = harness.with_suffix('')
    subprocess.run(
        [args.compiler, '-std=c++23', '-Wall', '-Wextra', '-Werror',
         '-fsanitize=address,undefined', str(harness), '-o', str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
