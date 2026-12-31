#!/usr/bin/env python3
"""Compile actual RTSP clear/expiry/ANNOUNCE and host terminal callers.

The entire ANNOUNCE parser, natural removal loop, expiry extraction/notification,
WebRTC close body and terminal body are unmodified production fragments. Capture,
peer, executor, socket and finalizer edges are controlled. The topology failure
case links the actual topology coordinator. This is portable source composition,
not native capture, Windows API, or physical-display proof.
"""
import argparse
import re
from pathlib import Path
import subprocess
import tempfile
p = argparse.ArgumentParser()
p.add_argument('--source', type=Path, required=True)
p.add_argument('--build-dir', type=Path, required=True)
p.add_argument('--json-include', default='')
p.add_argument('--compiler', default='g++')
p.add_argument('--boost-include', default='')
p.add_argument('--codec-check', choices=('upgrade', 'control', 'boundary', 'limit', 'limit-control', 'limit-boundary', 'limit-interrupted'))
a = p.parse_args()
root=a.source.resolve(); out=a.build_dir.resolve(); out.mkdir(parents=True, exist_ok=True)
rtsp=(root/'src/rtsp.cpp').read_text(); nv=(root/'src/nvhttp.cpp').read_text(); web=(root/'src/webrtc_stream.cpp').read_text()
stream=(root/'src/stream.cpp').read_text()
config=(root/'src/config.cpp').read_text()
utility=(root/'src/utility.h').read_text()
audio_header=(root/'src/audio.h').read_text(); audio_codec_header=(root/'src/audio_codec.h').read_text(); audio_policy=(root/'src/rtsp_audio_policy.h').read_text(); audio_source=(root/'src/audio.cpp').read_text()
def between(s, start, end):
    first = s.index(start)
    return s[first:s.index(end, first)]
def body(s, signature, indent):
    start=s.index(signature); end=s.index('\n'+indent+'}',start)+len('\n'+indent+'}')
    return s[start:end]
def constants(header, names):
    source=(root/header).read_text()
    return '\n'.join(re.search(r'constexpr int '+name+r'\s*=\s*-?\d+;', source).group() for name in names)
codec_start = nv.index('      uint32_t codec_mode_flags = SCM_H264;')
codec_end = nv.index('      tree.put("root.ServerCodecModeSupport", codec_mode_flags);', codec_start)
fragments={
'SERVERINFO_CODECS':nv[codec_start:nv.index('\n', codec_end)],
'CONFIG_PARSER_MACROS':'\n\n'.join(between(utility, '#define '+name+'(', '\n\n') for name in ('KITTY_WHILE_LOOP', 'TUPLE_2D')),
'CONFIG_PARSER':between(config, '  bool endline(', '\n  template<typename T, typename F>'),
'CONFIG_BOOL':body(config, '  bool to_bool(', '  ')+'\n'+body(config, '  void bool_f(', '  '),
'CONFIG_CODEC_STATE':between(config, '    std::atomic<bool> g_pyrowave_legacy_protocol', '\n'),
'CONFIG_CODEC_GETTER':body(config, '  bool get_pyrowave_legacy_protocol()', '  '),
'CONFIG_CODEC_OPTION':between(config, '    bool pyrowave_legacy_protocol =', '    int_f(vars, "min_threads",'),
'CONFIG_CODEC_PUBLISH':between(config, '    g_pyrowave_legacy_protocol.store(', '\n'),
'CONFIG_READER':between(config, next(line for line in config.splitlines() if 'std::string> read_config_file(' in line), '  int parse(int argc,'),
'CONFIG_APPLIED_STATE':'\n'.join(line for line in config.splitlines()
                                 if line.endswith((' last_applied_base_config;', ' last_applied_runtime_overrides;'))),
'CONFIG_STARTUP':between(config, '      // Seed a new configuration', '      config_loaded = true;'),
'CONFIG_RELOAD':between(config, '      const auto prev_realtime_stats_poll_interval_ms', '      // Track old logging params').split('\n', 1)[1],
'CONFIG_RELOAD_INSTALL':between(config, '      auto install_effective_configuration = [&] {',
                                '        if (sunshine.session_history_enabled').split('\n', 1)[1],
'CONFIG_MERGE':body(config, '  void merge_config_overrides(', '  '),
'CONFIG_BITRATE_OPTION':next(line for line in config.splitlines() if 'int_f(vars, "max_bitrate", video.max_bitrate)' in line),
'CONFIG_PATH':between(config, '  void path_f(', '  void int_f('),
'CONFIG_LOG_OPTION':next(line for line in config.splitlines() if 'path_f(vars, "log_path",' in line),
'CONFIG_INT':body(config, '  void int_f(std::unordered_map<std::string, std::string> &vars, const std::string &name, int &input)', '  '),
'INITIAL_PAUSE':body((root/'src/process.cpp').read_text(),'  static rtsp_pause_e initial_rtsp_pause_state()','  '),
'PACKET_CONSTANTS':constants('src/config.h',('PACKETSIZE_MIN','PACKETSIZE_MAX','PACKETSIZE_SMALL','PACKETSIZE_LARGE')),
'PACING_RESULT':constants('src/stream.h',('START_PACING_REJECTED',)),
'CLAIM_STARTUP':body(rtsp,'    bool claim_launch_startup(','    '),
'RELEASE_CLAIM':body(rtsp,'    void release_launch_startup_claim(','    '),
'AUDIO_PARAMS':body(audio_header,'  struct stream_params_t {','  ')+';',
'AUDIO_CONFIG':body(audio_header,'  struct config_t {','  ')+';',
'DOLBY_CODEC':audio_codec_header[audio_codec_header.index('  enum class dolby_codec_e'):audio_codec_header.index(';',audio_codec_header.index('  enum class dolby_codec_e'))+1],
'DOLBY_CONFIGURE':body(audio_source,'  dolby_codec_e configure_dolby_audio(','  '),
'DOLBY_BITRATE':body(audio_source,'  int dolby_bitrate_kbps(','  '),
'DOLBY_NAME':body(audio_source,'  std::string_view dolby_codec_name(','  '),
'RTSP_AUDIO_POLICY':body(audio_policy,'  constexpr bool should_send_audio_codec_header(','  '),
'RTSP_AUDIO_QUALITY_POLICY':body(audio_policy,'  constexpr bool should_send_audio_quality_header(','  '),
'CLEAR':body(rtsp,'    void clear(bool all = true','    '),
'NOTE_GUID':body(rtsp,'    static void note_virtual_display_guid(','    '),
'FINISH_STARTUP':body(rtsp,'    void finish_launch_startup(','    '),
'HAS_OTHER':body(rtsp,'    bool has_other_pending_launch_or_startup(','    '),
'HAS_PENDING':body(rtsp,'    bool has_pending_launch_or_startup(','    '),
'SESSION_COUNT':body(rtsp,'    int session_count() {','    '),
'RETRY_PAUSE':body(stream,'    bool retry_deferred_last_session_pause(','    '),
'SESSION_RAISE':body(rtsp,'    bool session_raise(','    '),
'STILL_RUNNING':body(rtsp,'  static bool session_still_running(','  '),
'PAUSE_QUERY':stream[stream.index('        const bool rtsp_pending = rtsp_stream::'):stream.index('\n#ifdef _WIN32',stream.index('        const bool rtsp_pending = rtsp_stream::'))],
'CANCEL_PENDING':body(rtsp,'    void cancel_pending_launches(','    '),
'MONITOR_RECONCILIATION':'\n'.join(body(rtsp,signature,'    ') for signature in ('    void reconcile_abandoned_monitor_locked(', '    void retire_failed_monitor_start_locked(', '    void retry_abandoned_monitor(', '    void reconcile_abandoned_monitor(')),
'ARM_LOCKED':body(rtsp,'    void arm_launch_timer_locked()','    '),
'WAIT_TIMER':body(rtsp,'    void wait_for_launch_timer_locked(','    '),
'EXPIRE':body(rtsp,'    void arm_launch_timer()','    '),
'MONITOR_REPLAY':body(rtsp,'    bool has_pending_monitor_launch(','    '),
'SESSION_CLEAR':body(rtsp,'    void session_clear(','    '),
'DISCONNECT_CLIENT':body(rtsp,'    client_disconnect_result_t disconnect_client(','    '),
'DISCONNECT_ROLE':body(rtsp,'    bool disconnect_remote_role(','    '),
'EXPIRE_LOCKED':body(rtsp,'    std::vector<std::array<std::uint8_t, 16>> expire_launch_sessions_locked(','    '),
'NOTIFY_EXPIRED':body(rtsp,'    void finalize_expired_launch_sessions(','    '),
'RUN_STARTUP':body(rtsp,'    template<class Function>\n    void run_startup(','    '),
'STARTUP_FINISHED':body(rtsp,'    void finish_startup(','    '),
'INSERT_SESSION':body(rtsp,'    void insert(const std::shared_ptr<stream::session_t> &session,','    '),
'POST':body(rtsp,'    template<class Function>\n    void post(','    '),
'CSEQ_HEADER':re.search(r'  char cseq_header\[\] = "[^"]+";',rtsp).group(0),
'ANNOUNCE_ATTRIBUTES':body(rtsp,'  std::unordered_map<std::string_view, std::string_view> parse_announce_attributes(','  '),
'ANNOUNCE_PYROWAVE':body(rtsp,'  bool configure_pyrowave_announce(','  '),
'ANNOUNCE_AUDIO':body(rtsp,'  bool configure_announce_audio(','  '),
'ANNOUNCE_BITRATE':body(rtsp,'  bool adjust_announce_video_bitrate(','  '),
'ANNOUNCE_STREAM_CONFIG':body(rtsp,'  bool parse_announce_stream_config(','  '),
'ANNOUNCE_DYNAMIC_RANGE':body(rtsp,'  void configure_announce_dynamic_range(','  '),
'ANNOUNCE_VALIDATION':body(rtsp,'  bool validate_announce_video_and_encryption(','  '),
'ANNOUNCE':body(rtsp,'  bool cmd_announce(','  '),
'SNAPSHOT':body(rtsp,'  std::shared_ptr<launch_session_t> launch_session_t::clone_for_startup() const','  '),
'WEBRTC_IDLE_FINALIZE':web[web.index('      // A deferred pause can terminate'):web.index('      {\n        std::lock_guard capture_lock', web.index('      // A deferred pause can terminate'))],
'CLOSE_WEBRTC':body(web,'  bool close_session(std::string_view id)','  '),
'TERMINAL':body(nv,'  void terminate_all_streams_from_host(','  '),
}
for key, signature in [('RELEASE_HOLDS','    void release_pending_runtime_holds('),('RETAIN_HOLDS','    bool retain_pending_runtime_holds(')]:
    fragments[key]=body(rtsp,signature,'    ') if signature in rtsp else ''
template=Path(__file__).resolve().parents[1]/'support/host_stream_terminal/composition.cpp.in'
s=template.read_text()
for key, fragment in fragments.items(): s=s.replace('@'+key+'@',fragment)
cpp=out/'production-terminal-composition.cpp'; cpp.write_text(s)
exe=out/'production-terminal-composition'
cmd=[a.compiler,'-std=c++23','-Wall','-Wextra','-Werror','-Wno-sign-compare','-Wno-missing-field-initializers','-pthread','-I',str(root)]
for inc in (a.json_include+';'+a.boost_include).split(';'):
    if inc: cmd+=['-I',str(Path(inc).resolve())]
subprocess.run(cmd+[str(cpp),str(root/'src/remote_display_topology.cpp'),str(root/'src/rtsp_pending_policy.cpp'),
                    str(root/'src/pyrowave_policy.cpp'),'-o',str(exe)],check=True)
with tempfile.TemporaryDirectory(dir=out) as config_dir:
    subprocess.run([str(exe), config_dir, a.codec_check or 'all'], check=True, timeout=20)
