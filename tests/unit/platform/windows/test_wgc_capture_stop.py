#!/usr/bin/env python3
"""Compile production WGC waits/stop forwarding and the video join watchdog.

Clock and Windows IPC/process operations are boundaries, accelerated 100x.
Production budgets remain 15s (handle wait) and 10s (watchdog). All cancellation,
ownership, connection/config checkpoints and handle-wait decisions are extracted
unchanged. Usage: script repository [compiler] [original-source directory].
"""
from pathlib import Path
import argparse, re, subprocess, sys, tempfile
parser=argparse.ArgumentParser()
parser.add_argument('repository')
parser.add_argument('compiler',nargs='?',default='c++')
parser.add_argument('original_source_directory',nargs='?')
parser.add_argument('--include-directory',action='append',default=[])
args=parser.parse_args()
root=Path(args.repository).resolve();compiler=args.compiler
before=Path(args.original_source_directory) if args.original_source_directory else None
compile_includes=['-I',str(root)]
for value in args.include_directory:
    for directory in filter(None,value.split(';')):
        include=Path(directory).resolve()
        if not include.is_dir():raise RuntimeError(f'Missing replay dependency include directory: {include}')
        compile_includes.extend(['-I',str(include)])
def read(path):
    candidate=before/Path(path).name if before else root/path
    return (candidate if candidate.exists() else root/path).read_text()
ipc=read('src/platform/windows/ipc/ipc_session.cpp');h=read('src/platform/windows/ipc/ipc_session.h')
start=ipc.index('  void ipc_session_t::initialize_if_needed() {')
pre=ipc[start+len('  void ipc_session_t::initialize_if_needed() {'):ipc.index('    // Check if properly initialized',start)]
connect_start=ipc.index('    control_pipe->wait_for_client_connection(5000);')
stop_block='    if (stop_requested()) {\n      return;\n    }\n'
if ipc[:connect_start].endswith(stop_block+'\n'):connect_start-=len(stop_block)+1
connect=ipc[connect_start:ipc.index('    // Send config data to helper process')]
start=ipc.index('    if (!control_pipe->send(config_span, 5000)) {')
if ipc[:start].endswith(stop_block):start-=len(stop_block)
send=ipc[start:ipc.index('    const auto handle_wait_start',start)]
start=ipc.index('    const auto handle_wait_start')
wait=ipc[start:ipc.index('    auto cleanup_on_failure',start)].replace('std::chrono::steady_clock','TestClock')
methods=[]
for name in ('request_stop','stop_requested'):
    m=re.search(r'^    (?:void|bool) '+name+r'\([^\n]*\) (?:const )?noexcept \{[\s\S]*?^    }',h,re.M)
    methods.append(m.group() if m else ('void request_stop() noexcept {}' if name=='request_stop' else 'bool stop_requested() const noexcept {return false;}'))
video=read('src/video.cpp');start=video.index('  void end_capture_async(capture_thread_async_ctx_t &capture_thread_ctx) {')
end=video[start:video.index('\n  int start_capture_sync',start)]
display=read('src/platform/windows/display_wgc.cpp');forward=[];snapshots=[]
for cls in ('display_wgc_ipc_vram_t','display_wgc_ipc_ram_t'):
    m=re.search(r'^  void '+cls+r'::request_capture_stop\(\) noexcept \{[\s\S]*?^  }',display,re.M)
    forward.append(m.group() if m else 'void '+cls+'::request_capture_stop() noexcept {}')
    start=display.index('  capture_e '+cls+'::snapshot(')
    body=display.index('{',start)
    boundary='    timeout = effective_wgc_timeout' if 'vram' in cls else '    winrt::com_ptr<ID3D11Texture2D> gpu_tex'
    snapshots.append('capture_e '+cls+'::before_frame(bool cursor_visible) '+display[body:display.index(boundary,body)]+'    return capture_e::ok;\n  }')
stream=read('src/stream.cpp');start=stream.index('    class join_deadline_t {')
watch=stream[start:stream.index('\n  }  // namespace',start)].replace('std::chrono::seconds(10)','std::chrono::milliseconds(100)')
join_anchor=stream.index('void join(session_t &session')
start=stream.index('auto hung_stage = std::make_shared<std::atomic<const char *>>("video thread");',join_anchor)
join=stream[start:stream.index('      // Watchdog coverage ends',start)]
def extract_cpp_function(source,signature):
    start=source.index(signature);brace=source.index('{',start);depth=1;end=brace+1
    while depth:
        depth+=(source[end]=='{')-(source[end]=='}');end+=1
    return source[start:end]
audio_header=read('src/audio_context.h');audio_source=read('src/audio_context.cpp')
join_release=extract_cpp_function(audio_header,'template<class Join>\n  void join_capture_and_release(')
rtsp_join=extract_cpp_function(audio_source,'void join_rtsp_capture(')
audio_join='namespace audio {\n  enum class join_stage_e { video, audio, control };\n'+join_release+'\n'+rtsp_join+'\n}\n'
code=r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>
#include "src/thread_safe.h"
#include "src/sync.h"
using namespace std::literals;
std::ostream &test_log(std::string_view level) {
  thread_local std::ostringstream discarded;
  return level == "fatal" ? std::cerr : static_cast<std::ostream &>(discarded);
}
#define BOOST_LOG(level) test_log(#level)
std::atomic_int traps{0};
std::promise<void> breakpoint_started;
namespace lifetime {
  void debug_trap() {
    ++traps;
    std::cerr << "Watchdog breakpoint entered\n";
    breakpoint_started.set_value();
    std::promise<void> blocked;
    blocked.get_future().wait();
  }
}
using HANDLE=void*;using DWORD=unsigned;constexpr DWORD WAIT_OBJECT_0=0,WAIT_TIMEOUT=258;
struct Helper {bool live=true;HANDLE get_process_handle(){return this;}void terminate(){}};
bool GetExitCodeProcess(HANDLE,DWORD* code){*code=0;return true;}

#define CALLBACK
#if !defined(_WIN32) && !defined(__stdcall)
  #define __stdcall
#endif
using PTP_CALLBACK_INSTANCE = void *;
constexpr DWORD ERROR_PROCESS_ABORTED = 1067;
bool reject_timeout_log = false;
bool reject_fallback_worker = false;
bool reject_breakpoint_worker = false;
bool block_flush = false;
std::promise<void> flush_started;
std::function<void()> fallback_log;
std::function<void()> breakpoint;

namespace logging {
  void log_flush() {
    if (block_flush) {
      flush_started.set_value();
      std::promise<void> blocked;
      blocked.get_future().wait();
    }
  }
}

bool TrySubmitThreadpoolCallback(void (*callback)(PTP_CALLBACK_INSTANCE, void *), void *stage, void *) {
  if (reject_timeout_log) {
    return false;
  }
  if (std::strcmp(static_cast<const char *>(stage), "video thread") != 0) {
    std::_Exit(1);
  }

  if (block_flush) {
    std::thread(callback, nullptr, stage).detach();
    flush_started.get_future().wait();
  } else {
    callback(nullptr, stage);
  }
  return true;
}

std::uintptr_t start_diagnostic_thread(void *, unsigned, unsigned (__stdcall *callback)(void *), void *context, unsigned, unsigned *) {
  if (!context) {
    if (reject_breakpoint_worker) {
      return 0;
    }
    breakpoint = [callback] { callback(nullptr); };
    return reinterpret_cast<std::uintptr_t>(&breakpoint);
  }
  if (reject_fallback_worker) {
    return 0;
  }
  fallback_log = [callback, context] { callback(context); };
  return reinterpret_cast<std::uintptr_t>(&fallback_log);
}

DWORD WaitForSingleObject(HANDLE handle, DWORD timeout) {
  if (handle == &breakpoint) {
    if (timeout != 2000) {
      std::_Exit(1);
    }
    // Only the diagnostic thread is blocked. Simulate expiry of its wait budget.
    std::thread(std::move(breakpoint)).detach();
    breakpoint_started.get_future().wait();
    return WAIT_TIMEOUT;
  }
  if (handle != &fallback_log) {
    return static_cast<Helper *>(handle)->live ? WAIT_TIMEOUT : WAIT_OBJECT_0;
  }
  if (timeout != 1000) {
    std::_Exit(1);
  }

  // Schedule the fallback worker when the watchdog waits, then simulate a
  // timeout after the diagnostic reaches the blocked flush.
  std::thread(std::move(fallback_log)).detach();
  flush_started.get_future().wait();
  return WAIT_TIMEOUT;
}

bool CloseHandle(HANDLE handle) { return handle == &fallback_log || handle == &breakpoint; }
HANDLE GetCurrentProcess() { return nullptr; }
void TerminateProcess(HANDLE, DWORD code) { std::_Exit(code == ERROR_PROCESS_ABORTED ? 73 : 1); }

struct TestClock {
 using time_point=std::chrono::steady_clock::time_point;
 static inline auto origin=std::chrono::steady_clock::now();
 static time_point now(){return time_point((std::chrono::steady_clock::now()-origin)*100);}
};
// BUDGETS
struct shared_handle_data_t {std::uint64_t handles[3];};
enum class PipeResult {Success,Timeout,BrokenPipe,Error};
struct Pipe {
 int phase=2;std::promise<void> entered;std::shared_future<void> resume;bool first=true;int receives=0;
 void delay(int here,int timeout){if(phase!=here)return;if(first){first=false;entered.set_value();resume.wait();}if(here!=2)std::this_thread::sleep_for(std::chrono::microseconds(timeout*10));}
 void wait_for_client_connection(int timeout){delay(0,timeout);}
 bool is_connected(){return true;}
 bool send(std::span<const uint8_t>,int timeout){delay(1,timeout);return true;}
 PipeResult receive(std::span<uint8_t>,size_t& bytes,int timeout){
  ++receives;if(phase==3){bytes=sizeof(shared_handle_data_t);return PipeResult::Success;}
  delay(2,timeout);std::this_thread::sleep_for(std::chrono::microseconds(timeout*10));bytes=0;return PipeResult::Timeout;
 }
};
struct IPC {
 std::unique_ptr<Helper> _process_helper=std::make_unique<Helper>();
 std::shared_ptr<Pipe> control_pipe=std::make_shared<Pipe>();
 std::atomic_bool _stop_requested{false},_initializing{false},_initialized{false};int setups=0;
// METHODS
 bool setup_shared_resources_from_shared_handles(const shared_handle_data_t&){++setups;return true;}
 bool should_swap_to_dxgi(){return false;}bool should_reinit(){return false;}bool is_initialized(){return _initialized;}
 bool set_cursor_visible(bool){return !stop_requested();}
 void handle_desktop_switch_message(std::span<const uint8_t>){}
 void initialize_if_needed(){
// PRE
// CONNECT
 std::array<uint8_t,1> config_span{};
// SEND
// WAIT
 _initialized=true;
 }
};
namespace platf {enum class capture_e{ok,error,reinit,interrupted};struct display_t{virtual ~display_t()=default;};namespace dxgi {
struct display_base_t:display_t{virtual void request_capture_stop() noexcept {}};
struct display_wgc_ipc_vram_t:display_base_t{std::shared_ptr<IPC> _ipc_session;void request_capture_stop() noexcept override;capture_e before_frame(bool cursor_visible=true);};
struct display_wgc_ipc_ram_t:display_base_t{std::shared_ptr<IPC> _ipc_session;void request_capture_stop() noexcept override;capture_e before_frame(bool cursor_visible=true);};
// FORWARD
// SNAPSHOTS
}}
struct capture_thread_async_ctx_t {
 std::shared_ptr<safe::queue_t<int>> capture_ctx_queue=std::make_shared<safe::queue_t<int>>();
 sync_util::sync_t<std::weak_ptr<platf::display_t>> display_wp;std::thread capture_thread;
};
#define _WIN32
#define _beginthreadex start_diagnostic_thread
// WATCH
#undef _beginthreadex
// END
#undef _WIN32
struct session_t{std::thread videoThread,audioThread;safe::signal_t controlEnd;std::shared_ptr<void> audio_context_guard=std::make_shared<int>(1);};
// AUDIO_JOIN
void join_session(session_t& session){
// JOIN
}
int failures=0;void check(bool ok,const char* s){if(!ok){++failures;std::cerr<<"FAIL: "<<s<<"\n";}}
template<class Display> void launch(capture_thread_async_ctx_t& c,std::shared_ptr<IPC> ipc){
 auto d=std::make_shared<Display>();d->_ipc_session=ipc;c.display_wp=d;
 c.capture_thread=std::thread([d=std::move(d)]{d->_ipc_session->initialize_if_needed();while(d.use_count()!=1)std::this_thread::yield();});
}
template<class Display> void cancel(int phase){
 traps=0;auto ipc=std::make_shared<IPC>();ipc->control_pipe->phase=phase;
 std::promise<void> resume;ipc->control_pipe->resume=resume.get_future().share();auto entered=ipc->control_pipe->entered.get_future();
 capture_thread_async_ctx_t c;launch<Display>(c,ipc);check(entered.wait_for(1s)==std::future_status::ready,"entered pending helper phase");
 safe::signal_t shutdown;session_t s;s.videoThread=std::thread([&]{shutdown.view();end_capture_async(c);});s.audioThread=std::thread([]{});s.controlEnd.raise(true);shutdown.raise(true);
 auto limit=std::chrono::steady_clock::now()+1s;while(c.capture_ctx_queue->running()&&std::chrono::steady_clock::now()<limit)std::this_thread::yield();
 check(!c.capture_ctx_queue->running(),"capture queue stopped");
 std::thread reaper([&]{join_session(s);});resume.set_value();reaper.join();
 check(traps==0,"WGC cancellation completes before video watchdog");check(ipc->stop_requested(),"stop targets this WGC generation");check(ipc->setups==0,"cancelled helper imports no handles");check(!s.videoThread.joinable()&&!s.audioThread.joinable(),"video and audio threads are joined");check(!s.audio_context_guard,"capture hold is released after joins");
}
int main(int argc, char **argv) {
 if (argc == 2) {
   const std::string_view mode = argv[1];
   reject_timeout_log = mode == "rejected-log" || mode == "rejected-log-no-worker";
   reject_fallback_worker = mode == "rejected-log-no-worker";
   reject_breakpoint_worker = mode == "rejected-breakpoint-worker";
   block_flush = mode == "blocked-log" || mode == "rejected-log";
   std::promise<void> blocked;
   session_t session;
   session.videoThread = std::thread([&] { blocked.get_future().wait(); });
   join_session(session);
   return 1;
 }
 for(int p=0;p<3;++p){cancel<platf::dxgi::display_wgc_ipc_vram_t>(p);cancel<platf::dxgi::display_wgc_ipc_ram_t>(p);}
 auto old=std::make_shared<IPC>();old->control_pipe->phase=3;old->request_stop();old->initialize_if_needed();check(old->control_pipe->receives==0&&!old->_initialized,"retired generation cannot reinitialize");
 auto resumed=std::make_shared<IPC>();resumed->control_pipe->phase=3;resumed->initialize_if_needed();check(resumed->_initialized&&resumed->setups==1&&!resumed->stop_requested(),"fresh resume generation initializes");
 auto peer=std::make_shared<IPC>();peer->control_pipe->phase=3;capture_thread_async_ctx_t other;launch<platf::dxgi::display_wgc_ipc_vram_t>(other,peer);other.capture_thread.join();check(peer->_initialized&&!peer->stop_requested(),"other session remains independent");
 auto exited=std::make_shared<IPC>();exited->_process_helper->live=false;exited->initialize_if_needed();check(exited->setups==0&&!exited->_initialized,"exited helper still fails initialization");
 platf::dxgi::display_wgc_ipc_vram_t vram;vram._ipc_session=old;check(vram.before_frame()==platf::capture_e::interrupted,"VRAM cancellation is interrupted, avoiding reinit teardown");
 platf::dxgi::display_wgc_ipc_ram_t ram;ram._ipc_session=old;check(ram.before_frame()==platf::capture_e::interrupted,"RAM cancellation is interrupted, avoiding reinit teardown");
 auto initializing=std::make_shared<IPC>();initializing->_initializing=true;
 std::promise<void> completed;auto done=completed.get_future();std::thread waiter([&]{initializing->initialize_if_needed();completed.set_value();});
 initializing->request_stop();check(done.wait_for(50ms)==std::future_status::ready,"initialization contender responds to stop");initializing->_initializing=false;waiter.join();
 std::cout<<"13 production WGC stop/handshake/ownership/isolation scenarios, failures="<<failures<<"\n";return failures?1:0;
}
'''
budgets='\n'.join(re.findall(r'^    constexpr auto kHelperHandle(?:WaitTimeout|ProgressInterval) = [^\n]+',ipc,re.M))
if len(budgets.splitlines())!=2:raise RuntimeError('Missing production WGC helper wait budgets')
for name,value in [('METHODS','\n'.join(methods)),('PRE',pre),('CONNECT',connect),('SEND',send),('WAIT',wait),('FORWARD','\n'.join(forward)),('SNAPSHOTS','\n'.join(snapshots)),('WATCH',watch),('END',end),('JOIN',join),('BUDGETS',budgets),('AUDIO_JOIN',audio_join)]:code=code.replace('// '+name+'\n',value+'\n')
with tempfile.TemporaryDirectory(prefix='wgc-stop-replay-') as temp:
    cpp=Path(temp)/'test.cpp';exe=Path(temp)/'test';cpp.write_text(code)
    subprocess.run([compiler,'-std=c++23','-O2','-pthread','-Wall','-Wextra',*compile_includes,str(cpp),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True,timeout=8)
    diagnostic = 'Hang detected! Session failed to terminate in 10 seconds. Stuck waiting for: video thread'
    for mode in ('blocked-collector', 'blocked-log', 'rejected-log', 'rejected-log-no-worker', 'rejected-breakpoint-worker'):
        result = subprocess.run([str(exe), mode], timeout=5, capture_output=True, text=True)
        if result.returncode != 73:
            raise AssertionError(f'{mode}: expected forced process exit, got {result.returncode}')
        if mode != 'rejected-log-no-worker' and diagnostic not in result.stderr:
            raise AssertionError(f'{mode}: missing watchdog diagnostic: {result.stderr!r}')
        breakpoint_entered = 'Watchdog breakpoint entered' in result.stderr
        if breakpoint_entered != (mode != 'rejected-breakpoint-worker'):
            raise AssertionError(f'{mode}: unexpected breakpoint result: {result.stderr!r}')
