#!/usr/bin/env python3
"""Exercise production disconnect bodies with deterministic, socket-free stubs.

Prepared for issue #510. --emit-only generates the C++ translation unit without
using a build slot. The unmodified baseline is expected to fail several cases.
The fixture models ENet's queue-discard contract, not network delivery or ACKs.
"""

import argparse
import pathlib
import re
import subprocess
import tempfile


def block(source, marker):
    """Extract one unambiguous C++ block, ignoring braces in strings/comments."""
    if source.count(marker) != 1:
        raise ValueError(f"Expected exactly one production marker: {marker!r}")
    start = source.index(marker)
    opening = source.index("{", start)
    scrubbed = re.sub(
        r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda match: " " * len(match[0]),
        source,
        flags=re.DOTALL,
    )
    depth = 0
    for end in range(opening, len(source)):
        depth += (scrubbed[end] == "{") - (scrubbed[end] == "}")
        if depth == 0:
            return source[start : end + 1]
    raise ValueError(f"Unbalanced production block: {marker!r}")


def program(root, revision=None):
    def read(path):
        if revision:
            return subprocess.check_output(["git", "-C", str(root), "show", f"{revision}:{path}"], text=True)
        return (root / path).read_text()

    stream = read("src/stream.cpp")
    header = read("src/stream.h")
    rtsp = read("src/rtsp.cpp")
    rtsp_header = read("src/rtsp.h")
    nvhttp = read("src/nvhttp.cpp")
    process = read("src/process.cpp")
    route = block(rtsp, "client_disconnect_result_t disconnect_client(")
    pause = block(process, "void proc_t::pause(bool stream_lifecycle_lock_held)")
    pause = pause[:pause.index('    BOOST_LOG(info) << "Session pausing for app')]
    pause += "    ++pause_continued;\n  }"
    termination_setup = stream[stream.index("    std::uint32_t termination_reason ="):
                               stream.index("    auto send_termination =")]
    packet_types = block(stream, "static const short packetTypes[] =") + ";"
    if "STEAM_HAPTIC_PACKET_TYPE" in packet_types:
        # The fork's control table also carries the Steam Controller extension types;
        # take their values from the protocol header instead of repeating them here.
        steam = read("src/steam_controller_protocol.h")
        packet_types = "".join(f"#define {name} {value}\n" for name, value in
                               re.findall(r"#define (STEAM_\w+_PACKET_TYPE) (0x[0-9A-Fa-f]+)", steam)) + packet_types
    process_header = read("src/process.h")
    pause_gate = ("if (proc::proc.rtsp_pause == proc::rtsp_pause_e::ready" if "enum class rtsp_pause_e" in process_header
                  else "if (!rtsp_pending && !webrtc_active)")
    control_loop = stream[stream.index("    while (!shutdown_event->peek() && !broadcast_shutdown_event->peek()) {"):]
    poll_start = control_loop.index("{") + 1
    poll_end = control_loop.index("      const bool launch_or_startup_pending")
    dispatch = control_loop[control_loop.index("          auto session = *pos;"):
                            control_loop.index("            auto &feedback_queue =")]
    registry_methods = (
        "bool session_raise(", "bool has_pending_launch_or_startup(",
        "void finalize_expired_launch_sessions(", "void arm_launch_timer()", "void session_clear(",
        "std::vector<std::array<std::uint8_t, 16>> expire_launch_sessions_locked(",
        "void wait_for_launch_timer_locked(", "bool has_other_pending_launch_or_startup(",
        "static void note_virtual_display_guid(", "void arm_launch_timer_locked()", "void cancel_pending_launches(",
        "void stop()", "void iterate()", "int total_startup_count()", "int startup_count()",
    )
    def registry_method(marker):
        start = rtsp.index("    " + marker)
        end = rtsp.index("\n    }", start) + len("\n    }")
        return rtsp[start:end]

    registry = "\n".join(registry_method(marker) for marker in registry_methods)
    if "void attach_launch_session(" in rtsp:
        registry += "\n" + block(rtsp, "void attach_launch_session(")
    shutdown_loop = next(line.strip() for line in rtsp.splitlines()
                         if line.strip().startswith("while (!shutdown_event->peek()"))
    shutdown_condition = shutdown_loop.removeprefix("while (").removesuffix(") {")
    replacement_start = nvhttp.rindex("        std::unique_lock normal_transition_lock",
                                     0, nvhttp.index("// A cached tile or a retry"))
    replacement = nvhttp[replacement_start:
                         nvhttp.index("        const bool no_active_sessions =", replacement_start)]
    snippets = {
        "PAUSE_STATE": block(process_header, "enum class rtsp_pause_e") + ";" if "enum class rtsp_pause_e" in process_header else "",
        "PAUSE_FIELD": "rtsp_pause_e rtsp_pause = rtsp_pause_e::ready;" if "enum class rtsp_pause_e" in process_header else "",
        "RTSP_POST": block(rtsp, "template<class Function>\n    void post("),
        "RTSP_SHUTDOWN_CONDITION": shutdown_condition,
        "LAUNCH_REGISTRY": registry.replace("std::chrono::steady_clock::now()", "fixture_now"),
        "INPUT_REPLACEMENT": replacement,
        "CONTROL_ITERATE": block(stream, "void control_server_t::iterate("),
        "GET_CONTROL_SESSION": block(stream, "session_t *control_server_t::get_session("),
        "LAUNCH_SESSION_CLEAR": block(rtsp, "void launch_session_clear(uint32_t launch_session_id)"),
        "PUBLISH_CALL": "stream::session::notify_tracked_game_exit();" if "void notify_tracked_game_exit()" in stream else "",
        "CONTROL_POLL": control_loop[poll_start:poll_end],
        "CONTROL_DISPATCH": dispatch + "}\n",
        "APP_EXIT_GRACE": next((line for line in stream.splitlines() if "constexpr auto app_exit_termination_grace" in line), ""),
        "APP_EXIT_DECLARATION": "static void stop_for_app_exit(session_t &);" if "static void stop_for_app_exit" in stream else "",
        "APP_EXIT_STOP": block(stream, "static void stop_for_app_exit(session_t &session) {")
                         if "static void stop_for_app_exit" in stream else "",
        "PUBLISH_GAME_EXIT": block(stream, "void notify_tracked_game_exit()")
                             if "void notify_tracked_game_exit()" in stream else "",

        "STATE": block(header, "enum class state_e : int") + ";",
        "REASON": block(stream, "enum class stop_reason_e") + ";" if "enum class stop_reason_e" in stream else "",
        "REASON_FIELD": "std::atomic<stop_reason_e> stop_reason {stop_reason_e::none};" if "enum class stop_reason_e" in stream else "",
        "REQUEST_STOP": block(stream, "static void request_stop(session_t &session,") if "static void request_stop(" in stream else "",
        "WIRE_HEADER": block(stream, "struct control_header_v2") + ";",
        "WIRE_TERMINATION": block(stream, "struct control_terminate_t") + ";",
        "WIRE_ENCRYPTED": block(stream, "typedef struct control_encrypted_t") + " *control_encrypted_p;",
        "ENCODE": block(stream, "template<std::size_t max_payload_size>"),
        "PACKET_TYPES": packet_types,
        "SEND_METHOD": block(stream, "int send(const std::string_view &payload, net::peer_t peer, bool haptics = false"),
        "FLUSH_METHOD": block(stream, "void flush()"),
        "STOP": block(stream, "void stop(session_t &session)"),
        "GRACEFUL_STOP": block(stream, "void graceful_stop(session_t &session)"),
        "UPDATE_DEVICE": block(stream, "bool update_device_info(session_t &session,"),
        "SEND_TERMINATION": termination_setup + block(stream, "auto send_termination =") + ";",
        "DISCONNECT": block(route, "for (auto &slot : to_cleanup)"),
        "NVHTTP_DISCONNECT": block(nvhttp, "bool disconnect_client(const std::string &uuid)"),
        "RTSP_DECLARATION": re.search(
            r"client_disconnect_result_t disconnect_client_sessions_with_result\([^;]+;",
            rtsp_header,
        ).group(),
        "RTSP_WITH_RESULT": block(rtsp, "client_disconnect_result_t disconnect_client_sessions_with_result("),
        "RTSP_WITHOUT_RESULT": block(rtsp, "bool disconnect_client_sessions("),
        "PAUSE_GATE": block(stream, pause_gate),
        "PAUSE_ADMISSION": pause,
    }
    template = pathlib.Path(__file__).with_suffix(".cpp.in").read_text()
    for name, body in snippets.items():
        token = f"/* PRODUCTION_{name} */"
        if template.count(token) != 1:
            raise ValueError(f"Expected exactly one fixture token: {token}")
        template = template.replace(token, body)
    if "/* PRODUCTION_" in template:
        raise ValueError("Unreplaced fixture token")
    return template


CASES = (
    "pyrowave_stall",
    "pyrowave_capture_stall",
    "pyrowave_sparse",
    "devices_disconnect",
    "devices_disconnect_multiple_monitors",
    "request_ownership",
    "graceful_delivery",
    "transport_failure",
    "failure_wins",
    "graceful_wins",
    "pending_peer",
    "send_failure",
    "publication_interleaving",
    "permission_revocation",
    "permission_update",
    "other_client_survives",
    "administrative_revoke",
    "encrypted_legacy",
    "encrypted_v2",
    "encryption_failure",
    "paused_application",
    "configured_termination",
    "racing_failure_wins",
    "racing_graceful_wins",
    "tracked_exit_peer_disconnect",
    "tracked_exit_deadline",
    "tracked_exit_flush",
    "tracked_exit_transport_failure",
    "late_monitor_attach",
    "disconnect_before_attachment_cleanup",
    "disconnect_after_attachment_cleanup",
    "terminate_before_attachment_cleanup",
    "separate_pending_launch_blocks_pause",
    "attached_input_expires_before_queued_clear_admission",
    "attached_input_expires_before_queued_clear_timer",
    "shutdown_with_attachment_cleanup_queued",
    "attachment_cleanup_retries_after_terminal_abort",
    "announce_response_accounting",
    "capacity_full",
    "capacity_queued",
    "capacity_drained",
    "capacity_deferred_holds_bounded",
    "attachment_cleanup_after_id_reuse",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repository", nargs="?", type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parents[2])
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--revision", help="Read production bodies from this local git revision")
    parser.add_argument("--emit-only", type=pathlib.Path,
                        help="Write generated source; do not compile or execute")
    args = parser.parse_args()
    generated = program(args.repository, args.revision)
    if args.emit_only:
        args.emit_only.write_text(generated)
        print(f"Prepared {len(CASES)} lifecycle cases in {args.emit_only}; not compiled or run")
        return
    with tempfile.TemporaryDirectory(prefix="disconnect-lifecycle-") as directory:
        source = pathlib.Path(directory) / "test.cpp"
        binary = pathlib.Path(directory) / "test"
        source.write_text(generated)
        include_directory = args.repository / "src"
        if args.revision:
            # Keep optional collaborators at the same revision as the bodies.
            include_directory = pathlib.Path(directory)
            for name in ("rtsp_launch_registry.h", "rtsp_pending_policy.h", "rtsp_pending_policy.cpp",
                         "remote_session.h", "virtual_display_capacity.h", "display_target_lease.h"):
                (include_directory / name).write_text(subprocess.check_output(
                    ["git", "-C", str(args.repository), "show", f"{args.revision}:src/{name}"], text=True))
            header_path = "src/host_stream_control.h"
            if subprocess.check_output(["git", "-C", str(args.repository), "ls-tree", "--name-only",
                                        args.revision, header_path], text=True).strip():
                (include_directory / "host_stream_control.h").write_text(subprocess.check_output(
                    ["git", "-C", str(args.repository), "show", f"{args.revision}:{header_path}"], text=True))
        subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        "-I", str(args.repository), "-iquote", str(include_directory),
                        str(source), "-o", str(binary)], check=True)
        failed = []
        for case in CASES:
            result = subprocess.run([str(binary), case], check=False, capture_output=True, text=True)
            print(f"{'FAIL' if result.returncode else 'PASS'} {case}: "
                  f"{(result.stdout + result.stderr).strip()}")
            if result.returncode:
                failed.append(case)
        if failed:
            raise SystemExit(f"{len(failed)} failed lifecycle cases: {', '.join(failed)}")


if __name__ == "__main__":
    main()
