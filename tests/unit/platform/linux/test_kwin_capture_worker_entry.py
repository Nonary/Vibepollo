"""The internal capture verb must not start the host or accept a caller's socket."""
import os
import socket
import subprocess
import sys


def check(output):
    result = subprocess.run(
        [sys.argv[1], "--session-kwin-capture", "Virtual-1", "640", "360", "60"],
        stdout=output, stderr=subprocess.PIPE, timeout=5, check=False,
        env={**os.environ, "WAYLAND_DISPLAY": "nonexistent-kwin-test-socket"},
    )
    if result.returncode != 126:
        raise AssertionError(f"capture worker returned {result.returncode}: {result.stderr!r}")


if os.geteuid() != 0:
    check(subprocess.PIPE)
    reader, writer = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    with reader, writer:
        check(writer)
