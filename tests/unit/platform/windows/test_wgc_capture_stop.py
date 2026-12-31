#!/usr/bin/env python3
"""Compile production WGC waits/stop forwarding and the video join watchdog.

Clock and Windows IPC/process operations are simulated with shortened deadlines.
Production budgets are 15s (handle wait), 10s (watchdog) and 12s (forced exit). All cancellation,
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
watch=watch.replace('std::chrono::seconds(2)', 'std::chrono::milliseconds(100)')
# Model a diagnostic thread that hasn't reached run() when the media joins
# finish, as can happen during Windows DLL thread initialization.
entry='            run();'
if watch.count(entry)!=1:raise RuntimeError('Missing diagnostic worker entry')
watch=watch.replace(entry, '            if(blocked=="worker"){diagnostic_entered=true;hang();}\n'+entry)
# Model DLL thread detach after the backstop has acknowledged cancellation.
entry=watch.index('std::unique_lock',watch.index('join_deadline_t() {'))
watch=watch[:entry]+'thread_local exit_guard_t guard;\n            '+watch[entry:]
join_anchor=stream.index('void join(session_t &session')
start=stream.index('auto hung_stage = std::make_shared<std::atomic<const char *>>("video thread");',join_anchor)
join=stream[start:stream.index('      // Watchdog coverage ends',start)]
send_start=stream.index('      std::unique_lock<std::mutex> send_guard;',stream.index('  void videoBroadcastThread('))
send_guard=stream[send_start:stream.index('      frame_network_latency_logger.first_point_now();',send_start)]
assert 'packet->channel_data' not in stream[stream.index('  void videoBroadcastThread('):send_start]
assert 'packet->pyrowave_progress = config.pyrowave_progress;' in video
audio_start=stream.index('      TUPLE_2D_REF(channel_data, packet_data, *packet);',stream.index('  void audioBroadcastThread('))
audio_guard=stream[audio_start:stream.index('      auto sequenceNumber =',audio_start)]
def extract_cpp_function(source,signature):
    start=source.index(signature);brace=source.index('{',start);depth=1;end=brace+1
    while depth:
        depth+=(source[end]=='{')-(source[end]=='}');end+=1
    return source[start:end]
audio_channel=extract_cpp_function(stream,'struct audio_channel_t {')+';'
audio_init=stream[stream.index('    session->audio.channel ='):stream.index('    BOOST_LOG(debug) << "Start capturing Audio"')]
audio_source=read('src/audio_context.cpp')
rtsp_join=extract_cpp_function(audio_source,'void join_rtsp_capture(')
audio_join='namespace audio {\n  '+rtsp_join+'\n}\n'
code=r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <future>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <thread>
#include "src/jthread.h"
#include "src/pyrowave_progress.h"
#include <utility>
#include "src/audio.h"
#include "src/single_flight.h"
#include "src/sync.h"
using namespace std::literals;
std::string_view blocked;
std::atomic_bool diagnostic_entered{false};
void hang(){for(;;)std::this_thread::sleep_for(1s);}
struct exit_guard_t {
 ~exit_guard_t(){if(blocked=="detach"){diagnostic_entered=true;hang();}}
};
std::ostringstream log_line(std::string_view level){
 if(level=="fatal" && blocked=="logger"){diagnostic_entered=true;hang();}
 return {};
}
#define BOOST_LOG(level) log_line(#level)
namespace logging {void log_flush(){if(blocked=="flush"){diagnostic_entered=true;hang();}}}
std::atomic_int traps{0};namespace lifetime {void debug_trap(){++traps;if(blocked=="trap"){diagnostic_entered=true;hang();}}}
constexpr int ERROR_PROCESS_ABORTED=1067;
int GetCurrentProcess(){return 1;}
void TerminateProcess(int process,int code){
 std::_Exit(process==1 && code==ERROR_PROCESS_ABORTED && diagnostic_entered ? 73 : 74);
}
using HANDLE=void*;using DWORD=unsigned;constexpr DWORD WAIT_OBJECT_0=0,WAIT_TIMEOUT=258;
struct Helper {bool live=true;HANDLE get_process_handle(){return this;}void terminate(){}};
DWORD WaitForSingleObject(HANDLE h,int){return static_cast<Helper*>(h)->live?WAIT_TIMEOUT:WAIT_OBJECT_0;}
bool GetExitCodeProcess(HANDLE,DWORD* code){*code=0;return true;}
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
namespace platf {struct display_t{virtual ~display_t()=default;};namespace dxgi {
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
// WATCH
// END
struct broadcast_t {};
safe::shared_t<broadcast_t> broadcast(
  [](broadcast_t&){return 0;},
  [](broadcast_t&){if(blocked=="broadcast"){diagnostic_entered=true;hang();}}
);
struct session_t;
// AUDIO_CHANNEL
struct session_t{std::thread videoThread,audioThread;safe::signal_t controlEnd;std::shared_ptr<void> audio_context_guard=std::make_shared<int>(1);
  decltype(broadcast)::ptr_t broadcast_ref = broadcast.ref();
  struct {
    std::shared_ptr<pyrowave::progress_t> progress = std::make_shared<pyrowave::progress_t>(20);
    std::unique_ptr<int> qos;
  } video;
  struct { std::unique_ptr<int> qos; std::shared_ptr<audio_channel_t> channel; } audio;
// DEADLINE
};
// AUDIO_JOIN
void join_session(session_t& session){
// JOIN
}
#undef _WIN32
bool send_packet(std::shared_ptr<pyrowave::progress_t> progress){
  struct packet_t {std::shared_ptr<pyrowave::progress_t> pyrowave_progress;};
  packet_t frame{std::move(progress)};
  for(auto packet=&frame;packet;packet=nullptr){
// SEND_GUARD
    if(blocked=="sender"){diagnostic_entered=true;hang();}
    return true;
  }
  return false;
}
void start_audio(session_t *session){
// AUDIO_INIT
}
bool send_audio(audio::packet_t frame){
  for(auto packet=&frame;packet;packet=nullptr){
// AUDIO_GUARD
    (void)packet_data;
    if(blocked=="audio_sender"){diagnostic_entered=true;hang();}
    return true;
  }
  return false;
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
void check_join_completion(){
  // Admission remains occupied during final audio release, but that release
  // can legitimately outlast both join deadlines.
  single_flight::admission_t admission;
  auto run=[](auto task){task();};
  session_t session;
  session_t peer;
  auto pending=session.video.progress;
  start_audio(&session);
  start_audio(&peer);
  safe::queue_t<audio::packet_t> packets;
  for(int i=0;i<2;++i)packets.raise(session.audio.channel,audio::buffer_t{1});
  packets.raise(peer.audio.channel,audio::buffer_t{1});
  {
    auto video_send=pending->begin_send();
    check(send_audio(std::move(*packets.pop())),"live audio packet was dropped");
  }
  check(!send_audio({nullptr,{}}),"non-RTSP audio packet entered sender");
  check(send_packet(pending),"live packet was dropped");
  session.videoThread=std::thread([]{});
  session.controlEnd.raise(true);
  session.audio_context_guard=std::shared_ptr<void>(nullptr,[&](void*){
    check(!admission.try_submit(run,[]{}),"cleanup released admission prematurely");
    std::this_thread::sleep_for(300ms);
  });
  check(admission.try_submit(run,[&]{join_session(session);}),"cleanup admission");
  check(traps==0,"join watchdog must not cover final audio release");
  check(!session.broadcast_ref && peer.broadcast_ref,"join must release only the departing broadcast reference");
  session.audio.channel.reset();
  check(!send_audio(std::move(*packets.pop())),"pending audio packet accessed a retired session");
  check(send_audio(std::move(*packets.pop())),"cleanup blocked another audio sender");
  check(!send_packet(pending),"pending packet accessed a retired session");
  check(send_packet(peer.video.progress) && send_packet(nullptr),"cleanup blocked another sender");
  check(admission.try_submit(run,[]{}),"resume still busy after cleanup");
  check(admission.try_submit(run,[]{}),"quit still busy after cleanup");
}
int main(int argc,char**argv){
 if(argc==2){
  blocked=argv[1];
  session_t s;
  std::this_thread::sleep_for(300ms); // No deadline during live streaming.
  if(traps!=0)return 2;
  if(blocked=="sender" || blocked=="audio_sender"){
   // An unrelated session holds the broadcast open past this join.
   auto peer=broadcast.ref();
   start_audio(&s);
   std::thread sender([&]{
    if(blocked=="audio_sender")send_audio({s.audio.channel,{}});
    else send_packet(s.video.progress);
   });
   while(!diagnostic_entered)std::this_thread::yield();
   s.videoThread=std::thread([]{});
   s.controlEnd.raise(true);
   join_session(s);
   std::_Exit(3);
  }
  if(blocked=="worker" || blocked=="detach" || blocked=="broadcast"){
   s.videoThread=std::thread([]{});
   s.controlEnd.raise(true);
  }else{
   s.videoThread=std::thread(hang);
  }
  join_session(s);
  if(blocked=="detach"){
   for(int i=0;i<500 && !diagnostic_entered;++i)std::this_thread::sleep_for(1ms);
   std::_Exit(diagnostic_entered && traps==0 ? 0 : 4);
  }
  return 3;
 }
 for(int p=0;p<3;++p){cancel<platf::dxgi::display_wgc_ipc_vram_t>(p);cancel<platf::dxgi::display_wgc_ipc_ram_t>(p);}
 check_join_completion();
 auto old=std::make_shared<IPC>();old->control_pipe->phase=3;old->request_stop();old->initialize_if_needed();check(old->control_pipe->receives==0&&!old->_initialized,"retired generation cannot reinitialize");
 auto resumed=std::make_shared<IPC>();resumed->control_pipe->phase=3;resumed->initialize_if_needed();check(resumed->_initialized&&resumed->setups==1&&!resumed->stop_requested(),"fresh resume generation initializes");
 auto peer=std::make_shared<IPC>();peer->control_pipe->phase=3;capture_thread_async_ctx_t other;launch<platf::dxgi::display_wgc_ipc_vram_t>(other,peer);other.capture_thread.join();check(peer->_initialized&&!peer->stop_requested(),"other session remains independent");
 auto exited=std::make_shared<IPC>();exited->_process_helper->live=false;exited->initialize_if_needed();check(exited->setups==0&&!exited->_initialized,"exited helper still fails initialization");
 platf::dxgi::display_wgc_ipc_vram_t vram;vram._ipc_session=old;check(vram.before_frame()==platf::capture_e::interrupted,"VRAM cancellation is interrupted, avoiding reinit teardown");
 platf::dxgi::display_wgc_ipc_ram_t ram;ram._ipc_session=old;check(ram.before_frame()==platf::capture_e::interrupted,"RAM cancellation is interrupted, avoiding reinit teardown");
 auto initializing=std::make_shared<IPC>();initializing->_initializing=true;
 std::promise<void> completed;auto done=completed.get_future();std::thread waiter([&]{initializing->initialize_if_needed();completed.set_value();});
 initializing->request_stop();check(done.wait_for(50ms)==std::future_status::ready,"initialization contender responds to stop");initializing->_initializing=false;waiter.join();
 std::cout<<"14 production WGC stop/handshake/ownership/admission scenarios, failures="<<failures<<"\n";return failures?1:0;
}
'''
code=code.replace('// AUDIO_CHANNEL', audio_channel).replace('// AUDIO_INIT', audio_init)
code=code.replace('// DEADLINE', '\n'.join(re.findall(r'^    std::shared_ptr<join_deadline_t> join_deadline[^\n]+',stream,re.M)))
code=code.replace('// SEND_GUARD', send_guard).replace('// AUDIO_GUARD', audio_guard)
budgets='\n'.join(re.findall(r'^    constexpr auto kHelperHandle(?:WaitTimeout|ProgressInterval) = [^\n]+',ipc,re.M))
if len(budgets.splitlines())!=2:raise RuntimeError('Missing production WGC helper wait budgets')
for name,value in [('METHODS','\n'.join(methods)),('PRE',pre),('CONNECT',connect),('SEND',send),('WAIT',wait),('FORWARD','\n'.join(forward)),('SNAPSHOTS','\n'.join(snapshots)),('WATCH',watch),('END',end),('JOIN',join),('BUDGETS',budgets),('AUDIO_JOIN',audio_join)]:code=code.replace('// '+name+'\n',value+'\n')
with tempfile.TemporaryDirectory(prefix='wgc-stop-replay-') as temp:
    cpp=Path(temp)/'test.cpp';exe=Path(temp)/'test';cpp.write_text(code)
    subprocess.run([compiler,'-std=c++23','-O2','-pthread','-Wall','-Wextra',*compile_includes,str(cpp),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True,timeout=8)
    subprocess.run([str(exe),'detach'],check=True,timeout=3)
    print('PASS successful join with blocked Windows backstop detach')
    for blocked in ('logger','flush','trap','worker','sender','audio_sender','broadcast'):
        result=subprocess.run([str(exe),blocked],timeout=3)
        if result.returncode!=73:raise AssertionError(f'Failed to bound video join with blocked {blocked}: {result.returncode}')
        print(f'PASS video join with blocked {blocked}')
