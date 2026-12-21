"""Exercise the production event-capture loop with deterministic DRM/image fakes.

The real event loop, metadata policy, commit and refresh-request bodies run with
no changed presentation events. The DRM replies and codecs are faked;
this is an event-resumption control, not a native capture or encoder test.
"""
from pathlib import Path
import argparse
import importlib.util
import os
import shlex
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('hdr_worker', Path(__file__).with_name('test_kmsgrab_hdr_worker.py'))
worker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(worker)

PRELUDE = r'''
#include "src/platform/linux/kmsgrab_hdr.h"
#include "src/platform/linux/session_backend.h"
#include "src/platform/linux/kmsgrab_framebuffer.h"
#include "src/platform/linux/kmsgrab_pacing.h"
#include <vibeshine_drm_uapi.h>
#include <linux/capability.h>
#include <sys/ioctl.h>
#include <drm_fourcc.h>
#include <thread>
#include <cassert>
#include <vector>
#include <algorithm>
#include <chrono>
#include <functional>
#include <iostream>
#include <sstream>
using namespace std::literals;
struct NullLog { template<class T> NullLog &operator<<(const T&) { return *this; } };
#define BOOST_LOG(x) NullLog{}
namespace linux_security {
  struct scoped_effective_capability {
    explicit scoped_effective_capability(int) { std::abort(); }
    bool active() const { return false; }
    bool unavailable() const { return true; }
  };
}
#define DRM_IOCTL_VIBESHINE_WAIT_PRESENT DRM_IOWR(DRM_COMMAND_BASE + DRM_VIBESHINE_WAIT_PRESENT, struct vibeshine_drm_wait_present)
#define DRM_IOCTL_VIBESHINE_GET_FRAME DRM_IOWR(DRM_COMMAND_BASE + DRM_VIBESHINE_GET_FRAME, struct vibeshine_drm_frame)
namespace probe {
  unsigned waits=0, dequeues=0, empty_exports=0, holds=0;
  unsigned eotf=2, luminance=1000, cll=900, reads=0;
  bool fail=false, pending=false;
  std::shared_ptr<int> pending_gate;
  std::string scenario;
}
extern "C" drmModePropertyBlobPtr drmModeGetPropertyBlob(int,uint32_t) {
  ++probe::reads;
  const bool strict_bad=probe::scenario.starts_with("hyprland-second-") && probe::reads>=3;
  if(probe::fail || (strict_bad && probe::scenario=="hyprland-second-unknown")) return nullptr;
  hdr_output_metadata raw{}; raw.hdmi_metadata_type1.eotf=probe::eotf;
  if(strict_bad) raw.hdmi_metadata_type1.eotf=probe::scenario=="hyprland-second-pq"?2:probe::scenario=="hyprland-second-gamma"?1:3;
  raw.hdmi_metadata_type1.max_display_mastering_luminance=probe::luminance;
  raw.hdmi_metadata_type1.max_cll=probe::cll;
  auto b=new drmModePropertyBlobRes{}; b->length=sizeof(raw); b->data=new hdr_output_metadata(raw); return b;
}
extern "C" void drmModeFreePropertyBlob(drmModePropertyBlobPtr b) { delete static_cast<hdr_output_metadata*>(b->data); delete b; }
namespace platf {
 struct img_t {
  std::optional<std::chrono::steady_clock::time_point> frame_timestamp,host_processing_timestamp,capture_pacing_timestamp;
  std::uint64_t presentation_sequence=0;
 };
 using push_captured_image_cb_t=std::function<bool(std::shared_ptr<img_t>&&,bool)>;
 using pull_free_image_cb_t=std::function<bool(std::shared_ptr<img_t>&)>;
 namespace kms {
 namespace drm_timing_trace { template<class F> void write(F f) { std::ostringstream s; f(s); } }
 auto timing_trace_ns(auto) { return 0; }
 struct prop_blob_t {
   drmModePropertyBlobPtr p; prop_blob_t(drmModePropertyBlobPtr value):p(value){}
   ~prop_blob_t(){if(p)drmModeFreePropertyBlob(p);}
   explicit operator bool()const{return p!=nullptr;} auto operator->()const{return p;}
 };
 struct event_probe_t {
  hdr::generation_t hdr_metadata_generation;
  struct card_t {
   struct helper_t {
     int wait(vibeshine_drm_wait_present &request) {
       ++probe::waits;
       if (probe::holds && probe::scenario=="empty-then-device-lost") { errno=ENODEV; return -1; }
       request.flags=VIBESHINE_DRM_PRESENT_TIMEOUT | (probe::pending ? VIBESHINE_DRM_PRESENT_PENDING : 0);
       if (probe::holds && probe::scenario=="empty-then-invalid-wait") request.reserved[0]=1;
       return 0;
     }
     int frame(vibeshine_drm_frame &request) {
       ++probe::dequeues;
       if (probe::scenario == "new-owner-during-frame") probe::pending_gate = std::make_shared<int>(2);
       std::ranges::fill(request.dma_buf_fds,-1);
       std::ranges::fill(request.sync_file_fds,-1);
       if (probe::empty_exports) {
         --probe::empty_exports;
         request.flags=VIBESHINE_DRM_FRAME_EMPTY;
         return 0;
       }
       if (probe::scenario=="empty-then-export-lost") { errno=ENOENT; return -1; }
       request.flags=VIBESHINE_DRM_FRAME_READY;
       request.sequence=probe::scenario=="retained-presentation" ? 17 : probe::dequeues;
       request.timestamp_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
         std::chrono::steady_clock::now().time_since_epoch()).count();
       request.width=1920; request.height=1080; request.fourcc=DRM_FORMAT_XRGB8888;
       request.plane_count=1; request.dma_buf_fds[0]=3;
       if (probe::scenario=="empty-then-invalid-export") request.reserved_u32=1;
       return 0;
     }
   } helper;
   helper_t *capture_helper=&helper;
   struct { int el=7; } fd;
   struct connector_t { int connection=DRM_MODE_CONNECTED;unsigned encoder_id=4; };
   struct encoder_t { unsigned crtc_id=1; };
   auto connector(unsigned){return std::optional<connector_t>(connector_t{});}
   auto encoder(unsigned){return std::optional<encoder_t>(encoder_t{});}
   using properties_t=std::vector<std::pair<std::shared_ptr<int>,uint64_t>>;
   std::optional<properties_t> routed_connector_props(unsigned id,unsigned crtc){return properties_t{{std::make_shared<int>(1),10}};}
   auto connector_props(unsigned){return properties_t{{std::make_shared<int>(1),10}};}
   std::optional<uint64_t> prop_value_by_name(const properties_t&,std::string_view){return 10;}
  } card;
  std::optional<unsigned> connector_id=1;
  bool qualified_connector=false;
  std::optional<uint64_t> hdr_metadata_blob_id=10;
  framebuffer_gap_t framebuffer_gap;
@@STRICT@@
  capture_e metadata_status(){
@@REFRESH@@
   return capture_e::ok;
  }
  pacing::presentation_mode_t presentation_mode{true};
  pacing::presentation_latch_t presentation_latch;
  pacing::presentation_rate_limiter_t presentation_rate_limiter{};
  bool presentation_pending=true;
  // Synthetic descriptors have no backing file in this probe.
  struct file_t { int el=-1; };
  @@EXPORTED_FRAME@@
  std::shared_ptr<void> encoded_frame_ticket;
  std::atomic<std::shared_ptr<void>> input_geometry_owner;
  std::shared_ptr<void> current_encoded_frame_gate() const { return probe::pending_gate; }
  std::optional<exported_frame_t> pending_exported_frame;
  std::optional<std::chrono::steady_clock::time_point> last_presentation_timestamp;
  void drain_presentation_trace() {}
  uint64_t presentation_sequence=1;
  std::optional<uint64_t> last_selected_presentation_sequence;
  std::optional<std::chrono::steady_clock::time_point> presentation_timestamp=std::chrono::steady_clock::now(), last_source_presentation_timestamp,last_capture_delivery_timestamp;
  struct logger_t { void first_point(auto){} void second_point_now_and_log(){} void collect_and_log(auto){} } sleep_overshoot_logger,source_presentation_interval_logger,capture_delivery_interval_logger,presentation_to_capture_latency_logger;
  int crtc_id=1;
  static constexpr auto PRESENT_WAIT_IDLE_TIMEOUT=0ms;
  std::chrono::steady_clock::time_point next_gap_topology_check;
  bool gap_topology_changed() { return false; }
  enum class frame_export_e{ready,empty,source_lost,unsupported};
  event_probe_t() { presentation_mode.activate(); presentation_latch.request_capture(); assert(hdr_metadata_generation.selected(7,10)); }
  void wait_until_capture_deadline(auto) {}
  capture_e snapshot(const pull_free_image_cb_t& pull,std::shared_ptr<platf::img_t>& out,std::chrono::milliseconds,bool) {
   const auto status=metadata_status(); if(status!=capture_e::ok) return status;
   pending_exported_frame.reset(); assert(pull(out)); out->host_processing_timestamp=std::chrono::steady_clock::now(); return capture_e::ok;
  }
'''
POSTLUDE = r'''
 };
 }
}
int main(int argc,char**argv) {
 using namespace platf;
 const std::string scenario=argc>1?argv[1]:"nonpq-churn-0";
 probe::scenario=scenario;
 unsetenv("VIBEPOLLO_MACHINE_HOST");
 if(scenario.starts_with("hyprland-")) {
  setenv("VIBEPOLLO_MACHINE_HOST","1",1);setenv("VIBEPOLLO_SESSION_BACKEND","hyprland-kms",1);probe::eotf=0;
 }
 const bool churn=scenario.starts_with("nonpq-churn-");
 if(churn) probe::eotf=std::stoul(scenario.substr(12));
 if(scenario=="nonpq-hdr-transitions") probe::eotf=0;
 kms::event_probe_t p;
 if (scenario == "new-owner-during-frame") {
   const auto initial = std::make_shared<int>(1);
   probe::pending_gate = initial;
   assert(p.dequeue_presentation_frame() == kms::event_probe_t::frame_export_e::ready);
   assert(p.encoded_frame_ticket == initial);
   const auto next = probe::pending_gate;
   assert(next != initial);
   assert(p.dequeue_presentation_frame() == kms::event_probe_t::frame_export_e::ready);
   assert(p.encoded_frame_ticket == next && p.input_geometry_owner.load() == next);
   return 0;
 }
 bool cursor=false; unsigned delivered=0,restarts=0;
 auto pull=[](std::shared_ptr<img_t>& out){out=std::make_shared<img_t>();return true;};
 auto push=[&](std::shared_ptr<img_t>&& out,bool captured){
   if(!captured && scenario.starts_with("empty-")) {
     assert(!out);
     ++probe::holds;
     if (scenario=="empty-pending" && probe::holds==1) {
       // Expire the pending commit at the next wait after the first hold.
       probe::pending=true;
       p.presentation_latch.observe_response(kms::pacing::presentation_response_e::timeout, true,
         std::chrono::steady_clock::now()-kms::pacing::PRESENT_PENDING_HANG_TIMEOUT);
     }
     return true;
   }
   assert(captured && out);
   assert(out->presentation_sequence==p.presentation_sequence);
   const auto selected=p.hdr_metadata_generation.selected(7,10);
   if(!probe::fail) {
     assert(selected->is_hdr()==(probe::eotf==2));
     if(selected->is_hdr()) { assert(selected->max_display_luminance==probe::luminance); assert(selected->max_content_light_level==probe::cll); }
   }
   ++delivered; return false;
 };
 auto attempt=[&]{return p.capture_presentation_events(push,pull,&cursor);};
 auto commit=[&]{assert(p.commit_pending_capture_metadata()); assert(!p.pending_exported_frame); ++restarts;};
 if(scenario=="retained-presentation") {
   assert(attempt()==capture_e::ok);
   p.request_refresh();
   assert(attempt()==capture_e::ok);
   assert(delivered==2 && probe::dequeues==2 && p.presentation_sequence==17);
   std::cout<<"event "<<scenario<<": deliveries="<<delivered<<" sequence="<<p.presentation_sequence<<"\n";
   return 0;
 }
 if(scenario.starts_with("hyprland-second-")) {
  assert(attempt()==capture_e::reinit); assert(delivered==0);
  assert(!p.commit_pending_capture_metadata());
  assert(!p.hdr_metadata_generation.selected(7,10)->is_hdr());
  std::cout<<"event "<<scenario<<": deliveries=0 handoffs=0 selected_hdr=0\n";return 0;
 }
 if(scenario=="empty-then-recovered") {
  // The managed CRTC has no framebuffer for a few exports. The running
  // generation holds the last frame. The returned framebuffer ends the
  // generation, so init() rebuilds the output state before any delivery.
  probe::empty_exports=3;
  assert(attempt()==capture_e::reinit); assert(delivered==0); assert(probe::holds==3); assert(probe::dequeues==4);
  std::cout<<"event "<<scenario<<": deliveries=0 holds="<<probe::holds<<" dequeues="<<probe::dequeues<<"\n";return 0;
 }
 if(scenario=="empty-then-device-lost" || scenario=="empty-then-export-lost" ||
    scenario=="empty-then-invalid-wait" || scenario=="empty-then-invalid-export") {
   assert(p.source_lost(ENODEV) && p.source_lost(ENOENT) && p.source_lost(ECONNRESET));
   assert(!p.source_lost(EPROTO) && !p.source_lost(EACCES) && !p.source_lost(ENOTTY));
   probe::empty_exports=1;
   const auto expected=scenario.ends_with("lost") ? capture_e::reinit : capture_e::error;
   assert(attempt()==expected); assert(probe::holds==1 && delivered==0);
   std::cout<<"event "<<scenario<<": deliveries=0 holds=1\n";return 0;
 }
 if(scenario=="empty-lasting") {
  // The gap began a full limit ago, so the next empty export reinitializes.
  (void)p.framebuffer_gap.observe(kms::framebuffer_gap_t::frame_e::missing,std::chrono::steady_clock::now()-kms::framebuffer_gap_t::limit);
  probe::empty_exports=~0u;
  assert(attempt()==capture_e::reinit); assert(delivered==0); assert(probe::holds==0);
  std::cout<<"event "<<scenario<<": deliveries=0 holds=0\n";return 0;
 }
 if(scenario=="empty-pending") {
  probe::empty_exports=~0u;
  assert(attempt()==capture_e::reinit); assert(delivered==0); assert(probe::holds==1);
  std::cout<<"event "<<scenario<<": deliveries=0 holds=1\n";return 0;
 }
 if(scenario=="pending-without-gap") {
  // Outside a gap, a commit that stays pending still ends capture.
  probe::pending=true;
  p.presentation_latch.observe_response(kms::pacing::presentation_response_e::timeout,true,std::chrono::steady_clock::now()-kms::pacing::PRESENT_PENDING_HANG_TIMEOUT);
  assert(attempt()==capture_e::error); assert(delivered==0); assert(probe::dequeues==0);
  std::cout<<"event "<<scenario<<": deliveries=0 dequeues=0\n";return 0;
 }
 if(scenario=="teardown-recovery") {
   probe::luminance=1200; assert(attempt()==capture_e::reinit); assert(delivered==0);
   assert(p.hdr_metadata_generation.selected(7,10)->max_display_luminance==1000);
   probe::luminance=1300; commit();
   assert(p.hdr_metadata_generation.selected(7,10)->max_display_luminance==1200);
   assert(attempt()==capture_e::reinit); assert(delivered==0); commit();
   probe::fail=true; assert(attempt()==capture_e::ok); assert(delivered==1);
   assert(p.hdr_metadata_generation.selected(7,10)->max_display_luminance==1300);
   p.request_refresh(); probe::fail=false; probe::luminance=1400;
   assert(attempt()==capture_e::reinit); assert(delivered==1); commit();
 }
 while(delivered<24) {
   p.request_refresh();
   if(churn) { ++probe::cll; ++probe::luminance; }
   if(scenario=="nonpq-hdr-transitions") {
     if(delivered==8) { probe::eotf=2; probe::luminance=1200; }
     if(delivered==16) probe::eotf=3;
     if(delivered==20) { probe::eotf=2; probe::luminance=1300; }
     if(probe::eotf!=2) ++probe::cll;
   }
   auto status=attempt();
   if(status==capture_e::reinit) { commit(); assert(attempt()==capture_e::ok); }
   else assert(status==capture_e::ok);
 }
 const unsigned expected_restarts=(churn || scenario=="hyprland-sdr")?0:3;
 std::cout<<"event "<<scenario<<": deliveries="<<delivered<<" restarts="<<restarts<<" reads="<<probe::reads<<" waits="<<probe::waits<<" dequeues="<<probe::dequeues<<"\n";
 return restarts!=expected_restarts;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('compiler', nargs='?', default='c++')
    parser.add_argument('--uapi-dir', type=Path)
    parser.add_argument('--output-dir', type=Path)
    parser.add_argument('--sanitizers', action='store_true')
    args = parser.parse_args()
    root = args.source.resolve()
    kms = (root / 'src/platform/linux/kmsgrab.cpp').read_text()
    bodies = [worker.function(kms, marker).replace(' override', '') for marker in [
        '      bool commit_pending_capture_metadata() override {',
        '      void request_refresh() override {',
        '      capture_e capture_presentation_events(',
        '      static bool source_lost(',
        '      capture_e wait_for_presentation(',
        '      static frame_export_e read_presentation_frame(',
        '      frame_export_e dequeue_presentation_frame(',
        '      capture_e framebuffer_status(',
        '      capture_e pending_hang_status() {',
    ]]
    refresh=worker.function(kms,'      inline capture_e refresh(')
    refresh=refresh[refresh.index('        // Recheck current connector state'):refresh.index('        if (pending_exported_frame)')]
    prelude=PRELUDE.replace('@@STRICT@@',worker.function(kms,'      bool sdr_capture_allowed(')).replace('@@REFRESH@@',refresh)
    prelude=prelude.replace('@@EXPORTED_FRAME@@',worker.function(kms,'      struct exported_frame_t {')+';')
    with tempfile.TemporaryDirectory(prefix='kms-hdr-event-') as temporary:
        output = args.output_dir.resolve() if args.output_dir else Path(temporary)
        output.mkdir(parents=True, exist_ok=True)
        cpp, binary = output / 'event.cpp', output / 'event'
        cpp.write_text(prelude + '\n'.join(bodies) + POSTLUDE)
        flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', 'libdrm'], text=True))
        command = [args.compiler, '-std=c++23', '-pthread', '-I', str(root), '-I', str(args.uapi_dir or root / 'third-party/libvirtualdisplay/linux/vibeshine-drm'), str(cpp), *flags, '-o', str(binary)]
        if args.sanitizers:
            command[1:1] = ['-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        compiled = subprocess.run(command, capture_output=True, text=True)
        (output / 'compile.log').write_text(compiled.stdout + compiled.stderr)
        if compiled.returncode:
            print(compiled.stdout + compiled.stderr)
            return compiled.returncode
        results, failed = [], False
        for scenario in ['nonpq-churn-0', 'nonpq-churn-1', 'nonpq-churn-3', 'nonpq-hdr-transitions', 'teardown-recovery', 'hyprland-sdr', 'hyprland-second-pq', 'hyprland-second-gamma', 'hyprland-second-hlg', 'hyprland-second-unknown', 'empty-then-recovered', 'empty-then-device-lost', 'empty-then-export-lost', 'empty-then-invalid-wait', 'empty-then-invalid-export', 'empty-lasting', 'empty-pending', 'pending-without-gap', 'new-owner-during-frame', 'retained-presentation']:
            result = subprocess.run([str(binary), scenario], capture_output=True, text=True, timeout=10, env=os.environ.copy())
            results.append(result.stdout + result.stderr)
            failed |= result.returncode != 0
        (output / 'result.log').write_text(''.join(results))
        print(''.join(results), end='')
        return int(failed)


if __name__ == '__main__':
    raise SystemExit(main())
