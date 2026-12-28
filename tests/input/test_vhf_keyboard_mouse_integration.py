#!/usr/bin/env python3
"""Execute the actual Windows input/VHF routing at a fake driver boundary.

The event handlers and connection/submit methods are copied from production,
not reimplemented. No Windows driver or input is installed or injected.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
input_source = (ROOT / 'src/platform/windows/input.cpp').read_text(encoding='utf-8')
vhf_source = (ROOT / 'src/platform/windows/vhf_gamepad.cpp').read_text(encoding='utf-8')


def block(text, marker):
    start = text.index(marker)
    brace = text.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end]


PREFIX = r'''
#include "src/platform/windows/vhf_keyboard_mouse_policy.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "src/platform/windows/keylayout.h"
using namespace std::literals;
using DWORD = unsigned long;
using LONG = long; using USHORT = unsigned short; using SHORT = short;
constexpr DWORD ERROR_NOT_READY=21;
constexpr DWORD ERROR_SUCCESS=0, ERROR_BUSY=170, ERROR_NOT_SUPPORTED=50, ERROR_DEVICE_REMOVED=1617, ERROR_ACCESS_DENIED=5;
constexpr int WHEEL_DELTA=120;
struct Log { template<class T> Log &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) Log{}
namespace util { struct hex_value { std::string to_string_view() const { return "error"; } }; template<class T> hex_value hex(T) { return {}; } }
namespace config { struct { std::string keyboard_mouse_backend="auto", gamepad="auto"; bool always_send_scancodes=false, keyboard_assume_us_layout=false; } input; }
namespace dualsense_usbip_gamepad { bool enabled(){return false;} }
namespace platf { bool vhf_gamepad_selected(){return false;} }
namespace lvg { namespace km {
  constexpr std::uint32_t keyboard=1, relative_mouse=2, wheel_detents=4, bound_absolute_mouse=8, primary_absolute_mouse=16, consumer=32, ordered_mouse=64, virtual_desktop_absolute=128;
  constexpr std::uint32_t k_relative_capabilities=keyboard|relative_mouse|wheel_detents;
  constexpr auto k_required_capabilities=k_relative_capabilities|bound_absolute_mouse;
  struct query_response { std::uint32_t capabilities=0, absolute_target_generation=0; };
  struct keyboard_request { std::uint16_t usage=0; std::uint8_t pressed=0; };
  struct consumer_request { std::uint16_t usage=0; std::uint8_t pressed=0; };
  struct button_request { std::uint8_t button=0, pressed=0; };
  struct relative_request { std::int16_t x=0,y=0; std::int8_t wheel=0,pan=0; };
  struct absolute_request { std::uint16_t x=0,y=0; std::uint32_t target_generation=0; };
  template<class T> T request() { return {}; }
}
struct event { int type=0, value=0, pressed=0, x=0, y=0; };
struct fixture {
  DWORD connect_status=0, query_status=0, open_status=0, abort_status=0;
  std::uint32_t capabilities=km::k_required_capabilities|km::primary_absolute_mouse|km::consumer, generation=1;
  int connects=0, closes=0, opens=0, aborts=0;
  std::deque<DWORD> statuses;
  std::vector<event> events, accepted, delivered;
  bool accept_uncertain=false, observer_start=true, observer_bind=true, receipt=true;
  int waits=0, arms=0;
};
fixture boundary;
struct client {
  bool is_connected=false;
  DWORD connect(){++boundary.connects; is_connected=boundary.connect_status==0; return boundary.connect_status;}
  bool connected() const {return is_connected;}
  void close(){++boundary.closes;is_connected=false;}
  DWORD query_keyboard_mouse(km::query_response *r){r->capabilities=boundary.capabilities;r->absolute_target_generation=boundary.generation;return boundary.query_status;}
  DWORD open_keyboard_mouse(){++boundary.opens;return boundary.open_status;}
  DWORD abort_keyboard_mouse(){++boundary.aborts;return boundary.abort_status;}
  DWORD next(event e){
    boundary.events.push_back(e);
    DWORD status=ERROR_SUCCESS;
    if(!boundary.statuses.empty()){status=boundary.statuses.front();boundary.statuses.pop_front();}
    if(status==ERROR_SUCCESS || (boundary.accept_uncertain && status!=ERROR_BUSY))boundary.accepted.push_back(e);
    return status;
  }
  DWORD submit_keyboard_mouse(const km::keyboard_request &r){return next({1,r.usage,r.pressed});}
  DWORD submit_keyboard_mouse(const km::consumer_request &r){return next({2,r.usage,r.pressed});}
  DWORD submit_keyboard_mouse(const km::button_request &r){return next({3,r.button,r.pressed});}
  DWORD submit_keyboard_mouse(const km::relative_request &r){return next({4,r.wheel,r.pan,r.x,r.y});}
  DWORD submit_keyboard_mouse(const km::absolute_request &r){return next({5,static_cast<int>(r.target_generation),0,r.x,r.y});}
}; }
constexpr int INPUT_MOUSE=1,INPUT_KEYBOARD=2;
constexpr int MOUSEEVENTF_MOVE=1,MOUSEEVENTF_ABSOLUTE=2,MOUSEEVENTF_VIRTUALDESK=4;
constexpr int MOUSEEVENTF_LEFTUP=8,MOUSEEVENTF_LEFTDOWN=16,MOUSEEVENTF_MIDDLEUP=32,MOUSEEVENTF_MIDDLEDOWN=64;
constexpr int MOUSEEVENTF_RIGHTUP=128,MOUSEEVENTF_RIGHTDOWN=256,MOUSEEVENTF_XUP=512,MOUSEEVENTF_XDOWN=1024;
constexpr int MOUSEEVENTF_WHEEL=2048,MOUSEEVENTF_HWHEEL=4096,XBUTTON1=1,XBUTTON2=2;
constexpr int KEYEVENTF_SCANCODE=1,KEYEVENTF_EXTENDEDKEY=2,KEYEVENTF_KEYUP=4;
constexpr int KEYEVENTF_UNICODE=8, CP_UTF8=65001, MB_ERR_INVALID_CHARS=8;
using WCHAR = wchar_t;
int MultiByteToWideChar(int, int, const char *src, int len, WCHAR *dest, int capacity) {
  if (len > capacity) return 0;
  for (int i = 0; i < len; ++i) dest[i] = static_cast<unsigned char>(src[i]);
  return len;
}
constexpr int VK_LWIN=0x5b,VK_RWIN=0x5c,VK_RMENU=0xa5,VK_RCONTROL=0xa3,VK_INSERT=0x2d,VK_DELETE=0x2e;
constexpr int VK_HOME=0x24,VK_END=0x23,VK_PRIOR=0x21,VK_NEXT=0x22,VK_UP=0x26,VK_DOWN=0x28;
constexpr int VK_LEFT=0x25,VK_RIGHT=0x27,VK_DIVIDE=0x6f,VK_APPS=0x5d,VK_PAUSE=0x13;
constexpr int SS_KBE_FLAG_NON_NORMALIZED=1, MAPVK_VK_TO_VSC=0,MAPVK_VK_TO_VSC_EX=1;
// Deliberately provide no cursor-position, async-button or display-metric
// observers. Production routing must compile without reading desktop state.
unsigned MapVirtualKeyW(unsigned key, unsigned mode) {
  // Spanish-layout results from the #805 report for the five OEM VKs.
  switch (key) {
    case 0x41: return 0x1e;
    case 0xbd: return 0x35;
    case 0xbf: return 0x2b;
    case 0xba: return 0x1a;
    case 0xdb: return 0x0c;
    case 0xdc: return 0x29;
    case 0xad: return mode == MAPVK_VK_TO_VSC_EX ? 0xe020 : 0x20;
    case 0xb3: return mode == MAPVK_VK_TO_VSC_EX ? 0xe022 : 0x22;
    case 0xa6: return mode == MAPVK_VK_TO_VSC_EX ? 0xe06a : 0x6a;
    case 0xb4: return mode == MAPVK_VK_TO_VSC_EX ? 0xe06c : 0x6c;
    case 0x03: return mode == MAPVK_VK_TO_VSC_EX ? 0xe046 : 0x46;
    default: return 0;
  }
}
unsigned MapVirtualKey(unsigned key,unsigned) {return MapVirtualKeyW(key,0);}
struct KEYBDINPUT { int wScan=0,wVk=0,dwFlags=0; };
struct INPUT { int type=0; struct {int dwFlags=0,dx=0,dy=0,mouseData=0;} mi; KEYBDINPUT ki; };
std::vector<INPUT> injected;
std::function<void()> before_inject;
void send_input(INPUT &i) {if (before_inject) before_inject(); injected.push_back(i);}
constexpr int SM_XVIRTUALSCREEN=1,SM_YVIRTUALSCREEN=2,SM_CXVIRTUALSCREEN=3,SM_CYVIRTUALSCREEN=4,SM_CXSCREEN=5,SM_CYSCREEN=6;
std::array<int,7> metrics{0,0,0,65536,65536,65536,65536};
int GetSystemMetrics(int metric) {return metrics[metric];}
namespace platf::vhf_keyboard_mouse {
  struct mouse_receipt {
    struct expectation {bool absolute=false,motion=false; LONG x=0,y=0; USHORT buttons=0; SHORT wheel=0,pan=0;};
    bool start(){return lvg::boundary.observer_start;} bool bind(){return lvg::boundary.observer_bind;}
    bool queued=false; bool absolute=false, injected=false;
    struct statistics {std::uint64_t operations=0,barriers=0,blocked_microseconds=0,max_blocked_microseconds=0,coalesced=0;std::size_t peak_pending=0;};
    statistics stats(){return {};}
    bool arm(expectation value){
      ++lvg::boundary.arms;
      if(queued && (absolute!=value.absolute || injected) && !wait())return false;
      if(lvg::boundary.receipt)lvg::boundary.delivered=lvg::boundary.accepted;
      queued=true;absolute=value.absolute;injected=false;return true;
    }
    bool wait(){++lvg::boundary.waits; if(lvg::boundary.receipt)lvg::boundary.delivered=lvg::boundary.accepted;return lvg::boundary.receipt;}
    bool inject_absolute(std::uint16_t x,std::uint16_t y){INPUT i{};i.type=INPUT_MOUSE;i.mi.dwFlags=MOUSEEVENTF_MOVE|MOUSEEVENTF_ABSOLUTE|MOUSEEVENTF_VIRTUALDESK;i.mi.dx=x;i.mi.dy=y;if(queued && (!injected) && !wait())return false;send_input(i);queued=true;absolute=false;injected=true;return true;}
  };
}
namespace platf {
  struct recovery_t { bool waiting=false; bool pending() const {return waiting;} void request(){waiting=true;} void reset(){waiting=false;} };
  class vhf_gamepad_t {
  public:
    struct impl_t;
    std::unique_ptr<impl_t> impl;
    vhf_gamepad_t(); ~vhf_gamepad_t();
    bool probe(){return true;} bool open_keyboard_mouse(); bool keyboard_mouse_fallback_safe();
    bool keyboard_mouse_fallback(const std::function<void()> &);
    void keyboard_mouse_key(std::uint16_t,bool); bool keyboard_mouse_consumer_supported() const;
    void keyboard_mouse_consumer(std::uint16_t,bool); void keyboard_mouse_button(std::uint8_t,bool);
    void keyboard_mouse_relative(int,int,int,int); void keyboard_mouse_absolute(std::uint16_t,std::uint16_t);
  };
  struct vhf_gamepad_t::impl_t {
    std::shared_mutex lifetime; lvg::client client; recovery_t recovery; std::atomic<unsigned> active_count{0};
    bool keyboard_mouse_owned=false,keyboard_mouse_faulted=false,keyboard_mouse_teardown_confirmed=false;
    bool keyboard_mouse_recovery_needs_probe=false;
    std::chrono::steady_clock::time_point keyboard_mouse_retry_at{};
    bool keyboard_mouse_consumer=false; std::uint32_t absolute_generation=0;
    std::uint8_t mouse_buttons{}; vhf_keyboard_mouse::mouse_receipt mouse_receipt;
    std::array<std::uint64_t,3> mouse_report_counts{};std::uint64_t max_mouse_submit_us{};
    MOUSE_METHODS
    void observe_status(DWORD s){if(s==ERROR_DEVICE_REMOVED)recovery.request();}
    SUBMIT_METHOD
  };
  vhf_gamepad_t::vhf_gamepad_t():impl(std::make_unique<impl_t>()){} vhf_gamepad_t::~vhf_gamepad_t()=default;
  struct vigem_t {bool vhf_gamepad_available=false;bool init(){return false;}};
  struct usbip_gamepad_t {bool probe(){return false;}};
  void CreateSyntheticPointerDevice(){} void InjectSyntheticPointerInput(){} void DestroySyntheticPointerDevice(){}
  void *GetModuleHandleA(const char*){return nullptr;} void *GetProcAddress(void*,const char*){return nullptr;}
  struct input_raw_t {
    ~input_raw_t(){delete vigem;delete vhf;delete usbip;}
    vigem_t *vigem=nullptr; vhf_gamepad_t *vhf=nullptr; usbip_gamepad_t *usbip=nullptr;
    bool vhf_keyboard_mouse=false, keyboard_assume_us_layout=false; std::uint8_t vhf_held_buttons=0;
    vhf_keyboard_mouse::keyboard_routes vhf_key_routes{};
    std::unordered_map<std::uint16_t, KEYBDINPUT> win32_held_keys;
    decltype(CreateSyntheticPointerDevice) *fnCreateSyntheticPointerDevice=nullptr;
    decltype(InjectSyntheticPointerInput) *fnInjectSyntheticPointerInput=nullptr;
    decltype(DestroySyntheticPointerDevice) *fnDestroySyntheticPointerDevice=nullptr;
  };
  using input_t=std::shared_ptr<input_raw_t>;
  struct touch_port_t {int offset_x,offset_y,width,height;};
  constexpr touch_port_t target_touch_port{0,0,65535,65535};
'''

PREFIX = PREFIX.replace('MOUSE_METHODS', '\n'.join(block(vhf_source, marker) for marker in (
    'void record_mouse_timing_locked(', 'bool finish_mouse_receipt_locked(', 'template<class Request>\n    bool submit_mouse_locked(')))

TEST = r'''
}
int main() {
  using namespace platf;
  using lvg::boundary;
  // Auto prefers a compatible driver and routes through it from the first
  // event. Missing, old, incomplete, and inaccessible drivers stay on Win32.
  boundary={};injected.clear();
  auto automatic=input();
  assert(automatic->vhf_keyboard_mouse && boundary.opens==1);
  keyboard_update(automatic,0x41,false,0);keyboard_update(automatic,0x41,true,0);
  assert(injected.empty() && boundary.events.size()==2);
  for(int failure=0;failure<11;++failure){
    boundary={};injected.clear();
    if(failure==0)boundary.connect_status=ERROR_NOT_SUPPORTED;
    if(failure==1)boundary.query_status=ERROR_NOT_SUPPORTED;
    if(failure==2)boundary.capabilities=lvg::km::keyboard;
    if(failure==3)boundary.open_status=ERROR_ACCESS_DENIED;
    if(failure==4)boundary.capabilities &= ~lvg::km::relative_mouse;
    if(failure==5)boundary.capabilities &= ~lvg::km::bound_absolute_mouse;
    if(failure==6)boundary.capabilities &= ~lvg::km::primary_absolute_mouse;
    if(failure==7)boundary.generation=0;
    if(failure==8)boundary.observer_start=false;
    if(failure==9)boundary.capabilities &= ~lvg::km::keyboard;
    if(failure==10)boundary.observer_bind=false;
    auto fallback=input();
    assert(!fallback->vhf_keyboard_mouse);
    keyboard_update(fallback,0x41,false,0);keyboard_update(fallback,0x41,true,0);
    button_mouse(fallback,1,false);abs_mouse(fallback,target_touch_port,0,65535);button_mouse(fallback,1,true);
    assert(boundary.events.empty() && injected.size()==5);
    assert(injected[2].mi.dwFlags==MOUSEEVENTF_LEFTDOWN && injected[3].mi.dx==0 && injected[3].mi.dy==65535);
    assert(injected[4].mi.dwFlags==MOUSEEVENTF_LEFTUP);
    assert(boundary.opens==((failure==3 || failure==8 || failure==10)?1:0));
  }

  // Explicit SendInput bypasses the VHF keyboard/mouse endpoint.
  boundary={};injected.clear();config::input.keyboard_mouse_backend="sendinput";
  auto ordinary=input(); assert(boundary.connects==0); keyboard_update(ordinary,0x41,false,0);
  assert(boundary.events.empty() && injected.size()==1 && injected[0].type==INPUT_KEYBOARD);

  // Check each reported OEM key on press and release, including VHF's
  // SendInput fallback when the driver is unavailable.
  struct oem_key { int vk, us_scan, us_usage, es_scan, es_usage; };
  constexpr oem_key oem_keys[] {
    {0xbd, 0x0c, 0x2d, 0x35, 0x38},
    {0xbf, 0x35, 0x38, 0x2b, 0x31},
    {0xba, 0x27, 0x33, 0x1a, 0x2f},
    {0xdb, 0x1a, 0x2f, 0x0c, 0x2d},
    {0xdc, 0x2b, 0x31, 0x29, 0x35},
  };
  for (auto backend : {"vhf", "sendinput", "auto"}) {
    config::input.keyboard_mouse_backend = backend;
    const bool use_hid = config::input.keyboard_mouse_backend == "vhf";
    for (bool assume_us : {false, true}) {
      for (bool always_scan : {false, true}) {
        config::input.keyboard_assume_us_layout = assume_us;
        config::input.always_send_scancodes = always_scan;
        boundary = {};
        if (config::input.keyboard_mouse_backend == "auto") boundary.query_status = ERROR_NOT_SUPPORTED;
        auto layout_input = input();
        assert(layout_input->vhf_keyboard_mouse == use_hid);
        // A config reload takes effect for this option when input restarts.
        config::input.keyboard_assume_us_layout = !assume_us;
        for (int flags : {0, SS_KBE_FLAG_NON_NORMALIZED}) {
          const bool us_positions = assume_us || flags == 0;
          for (const auto &key : oem_keys) {
            boundary.events.clear();
            injected.clear();
            keyboard_update(layout_input, key.vk, false, flags);
            keyboard_update(layout_input, key.vk, true, flags);
            if (use_hid) {
              assert(injected.empty() && boundary.events.size() == 2);
              for (int i = 0; i < 2; ++i) {
                const auto &ev = boundary.events[i];
                assert(ev.type == 1 && ev.value == (us_positions ? key.us_usage : key.es_usage) && ev.pressed == 1-i);
              }
            } else {
              assert(boundary.events.empty() && injected.size() == 2);
              const int scan = us_positions ? key.us_scan : (always_scan ? key.es_scan : 0);
              for (int i = 0; i < 2; ++i) {
                const auto &ev = injected[i];
                assert(ev.type == INPUT_KEYBOARD && ev.ki.wVk == (scan ? 0 : key.vk) && ev.ki.wScan == scan);
                assert(ev.ki.dwFlags == ((scan ? KEYEVENTF_SCANCODE : 0) | (i ? KEYEVENTF_KEYUP : 0)));
              }
            }
          }
        }
      }
    }
  }
  config::input.keyboard_assume_us_layout = false;
  config::input.always_send_scancodes = false;

  // A missing/old driver falls back before accepting an event and closes only
  // a newly opened handle, preserving the existing SendInput path.
  boundary={};injected.clear();boundary.query_status=ERROR_NOT_SUPPORTED;config::input.keyboard_mouse_backend="vhf";
  auto missing=input();assert(boundary.connects==1 && boundary.opens==0 && boundary.aborts==0 && boundary.closes==1);
  button_mouse(missing,1,false);assert(boundary.events.empty() && injected.size()==1 && injected[0].mi.dwFlags==MOUSEEVENTF_LEFTDOWN);
  boundary={};injected.clear();boundary.connect_status=ERROR_ACCESS_DENIED;
  auto denied=input();keyboard_update(denied,0x41,false,0);
  assert(!denied->vhf_keyboard_mouse && boundary.opens==0 && boundary.aborts==0 && injected.size()==1);
  boundary={};injected.clear();boundary.open_status=ERROR_ACCESS_DENIED;
  auto denied_open=input();move_mouse(denied_open,1,-1);
  assert(!denied_open->vhf_keyboard_mouse && boundary.opens==1 && boundary.aborts==1 && boundary.closes==1 && injected.size()==1);

  // An already-open shared gamepad connection remains open after a failed KM
  // query, and likewise if a connected driver advertises incomplete capability.
  boundary={}; vhf_gamepad_t shared; shared.impl->client.is_connected=true;shared.impl->active_count=1;
  boundary.query_status=ERROR_NOT_SUPPORTED;assert(!shared.open_keyboard_mouse());assert(boundary.closes==0);
  boundary.query_status=0;boundary.capabilities=lvg::km::keyboard;assert(!shared.open_keyboard_mouse());assert(boundary.opens==0 && boundary.closes==0);

  // An open error can be a lost response after creation. The child is still
  // neutral: attempt same-owner removal and close the newly opened handle
  // even if abort fails, then use Win32 for the first input event.
  boundary={};injected.clear();boundary.open_status=ERROR_ACCESS_DENIED;boundary.abort_status=ERROR_ACCESS_DENIED;
  auto uncertain_open=input();assert(!uncertain_open->vhf_keyboard_mouse && boundary.aborts==1 && boundary.closes==1);
  button_mouse(uncertain_open,1,false);
  assert(boundary.events.empty() && injected.size()==1 && injected[0].mi.dwFlags==MOUSEEVENTF_LEFTDOWN);

  // A shared pad handle is preserved while attempting best-effort cleanup.
  boundary={}; vhf_gamepad_t shared_open;shared_open.impl->client.is_connected=true;shared_open.impl->active_count=1;
  boundary.open_status=ERROR_ACCESS_DENIED;boundary.abort_status=ERROR_ACCESS_DENIED;
  assert(!shared_open.open_keyboard_mouse() && boundary.aborts==1 && boundary.closes==0);

  // Real extracted input handlers route keyboard, consumer, mouse and scroll
  // to the shared client; duplicate keys do not gain extra ownership.
  boundary={};injected.clear();auto active=input();assert(active->vhf_keyboard_mouse && boundary.opens==1);
  keyboard_update(active,0x41,false,0);keyboard_update(active,0x41,false,0);keyboard_update(active,0x41,true,0);
  keyboard_update(active,0xad,false,0);keyboard_update(active,0xad,true,0);
  button_mouse(active,2,false);button_mouse(active,2,true);move_mouse(active,5,-4);scroll(active,120);hscroll(active,-120);
  assert(injected.empty() && boundary.events.size()==9);
  assert(boundary.events[0].type==1 && boundary.events[0].value==4 && boundary.events[0].pressed==1);
  assert(boundary.events[1].type==1 && boundary.events[1].pressed==0);
  assert(boundary.events[2].type==2 && boundary.events[2].value==0xe2 && boundary.events[2].pressed==1);
  assert(boundary.events[4].type==3 && boundary.events[4].value==3 && boundary.events[4].pressed==1);
  assert(boundary.events[6].type==4 && boundary.events[6].x==5 && boundary.events[6].y==-4);
  assert(boundary.events[7].value==1 && boundary.events[8].pressed==-1);
  touch_port_t virtual_desktop{0,0,3840,1080};
  abs_mouse(active,virtual_desktop,3839,1079);assert(boundary.events.back().type==5);
  auto before=boundary.events.size();abs_mouse(active,virtual_desktop,0,500);
  assert(boundary.events.size()==before+1 && boundary.events.back().type==5 && boundary.events.back().x==0 && injected.empty());

  // A failed submission is not replayed. Once abort confirms child removal,
  // releases of keys/buttons owned by that child are suppressed, while fresh
  // input uses SendInput. Another already-fallback Win32 key still gets its up.
  boundary={};injected.clear();auto failure=input();
  keyboard_update(failure,0x43,false,0);button_mouse(failure,1,false);
  keyboard_update(failure,0xba,false,0); // a second VHF key
  boundary.statuses.push_back(ERROR_DEVICE_REMOVED);
  keyboard_update(failure,0x41,false,0);
  assert(boundary.aborts==1 && boundary.events.size()==4 && injected.empty());
  // A held key from the removed device must not trigger host software-repeat
  // modifier pulses while its release is still pending.
  assert(keyboard_uses_native_repeat(failure,0x43));
  keyboard_update(failure,0x41,true,0);keyboard_update(failure,0x43,true,0);button_mouse(failure,1,true);
  assert(injected.empty()); keyboard_update(failure,0x42,false,0); keyboard_update(failure,0x42,true,0);
  assert(injected.size()==2 && injected[0].type==INPUT_KEYBOARD && (injected[1].ki.dwFlags&KEYEVENTF_KEYUP));

  // A key that was already using SendInput before child removal still needs
  // its matching release; an unrelated key may be newly pressed afterward.
  boundary={};injected.clear();boundary.capabilities &= ~lvg::km::consumer;
  auto mixed=input(); keyboard_update(mixed,0xad,false,0);assert(injected.size()==1);
  boundary.statuses.push_back(ERROR_DEVICE_REMOVED); keyboard_update(mixed,0x41,false,0);
  keyboard_update(mixed,0xad,true,0);
  assert(injected.size()==2 && (injected[1].ki.dwFlags&KEYEVENTF_KEYUP));
  assert(injected[1].ki.wScan==injected[0].ki.wScan && injected[1].ki.wVk==injected[0].ki.wVk);

  // Validated BUSY is the only retryable outcome. An immediate second submit
  // remains on the same HID connection, and no Win32 replay is generated.
  boundary={};injected.clear();auto busy=input();boundary.statuses.push_back(ERROR_BUSY);
  keyboard_update(busy,0x41,false,0);
  assert(boundary.events.size()==2 && boundary.aborts==0 && injected.empty());

  // A failed abort does not authorize fallback or replay into a second path.
  boundary={};injected.clear();auto uncertain=input();boundary.abort_status=ERROR_ACCESS_DENIED;
  boundary.statuses.push_back(ERROR_DEVICE_REMOVED);button_mouse(uncertain,1,false);
  button_mouse(uncertain,1,true);keyboard_update(uncertain,0x41,false,0);
  // A failed abort leaves held state unknown. Full-desktop absolute motion
  // remains suppressed until teardown is confirmed, just like relative input.
  abs_mouse(uncertain,virtual_desktop,0,500);
  assert(boundary.aborts==1 && boundary.events.size()==1 && injected.empty());

  // A later same-owner abort can establish removal without recreating input.
  // Only a new event uses Win32; the failed press is never replayed.
  boundary.abort_status=0;
  uncertain->vhf->impl->keyboard_mouse_retry_at={};
  move_mouse(uncertain,3,0);
  assert(boundary.aborts==2 && !uncertain->vhf_keyboard_mouse && injected.size()==1 && injected[0].mi.dx==3);
  keyboard_update(uncertain,0x42,false,0);
  assert(injected.size()==2 && boundary.events.size()==1);

  // Win32-only key presses must also wait while the old HID child's state is
  // uncertain. An already injected fallback key still needs its key-up.
  boundary={};injected.clear();boundary.capabilities &= ~lvg::km::consumer;
  auto uncertain_mixed=input();keyboard_update(uncertain_mixed,0xad,false,0);
  assert(injected.size()==1);
  boundary.abort_status=ERROR_ACCESS_DENIED;boundary.statuses.push_back(ERROR_DEVICE_REMOVED);
  button_mouse(uncertain_mixed,1,false);
  keyboard_update(uncertain_mixed,0xf0,false,0);keyboard_update(uncertain_mixed,0xf0,true,0);
  char text[] = "X"; unicode(uncertain_mixed,text,1);
  assert(injected.size()==1);
  keyboard_update(uncertain_mixed,0xad,true,0);
  assert(injected.size()==2 && (injected.back().ki.dwFlags&KEYEVENTF_KEYUP));
  keyboard_update(uncertain_mixed,0xf1,false,0);
  assert(keyboard_uses_native_repeat(uncertain_mixed,0xf1));
  boundary.abort_status=0;uncertain_mixed->vhf->impl->keyboard_mouse_retry_at={};
  move_mouse(uncertain_mixed,3,0);
  assert(!uncertain_mixed->vhf_keyboard_mouse && injected.size()==3);
  assert(keyboard_uses_native_repeat(uncertain_mixed,0xf1));
  keyboard_update(uncertain_mixed,0xf1,true,0);assert(injected.size()==3);
  unicode(uncertain_mixed,text,1);assert(injected.size()==5);

  // If the old control handle no longer accepts abort, close it and reconnect.
  // A busy PnP open must not authorize fallback, even if the new driver slot
  // would answer an abort as empty. Once open proves the prior child is gone,
  // synchronous abort of the new child makes future fallback safe.
  boundary={};injected.clear();boundary.abort_status=ERROR_DEVICE_REMOVED;
  auto stale=input();boundary.statuses.push_back(ERROR_DEVICE_REMOVED);
  button_mouse(stale,1,false);
  stale->vhf->impl->keyboard_mouse_retry_at={}; boundary.open_status=ERROR_BUSY;
  move_mouse(stale,1,0);
  assert(stale->vhf_keyboard_mouse && injected.empty() && boundary.opens==2 && boundary.closes==2);
  stale->vhf->impl->keyboard_mouse_retry_at={}; boundary.open_status=0;boundary.abort_status=0;
  move_mouse(stale,2,0);
  assert(!stale->vhf_keyboard_mouse && boundary.opens==3 && injected.size()==1 && injected[0].mi.dx==2);
  button_mouse(stale,1,true);assert(injected.size()==1);

  // A reconnected gamepad handle must also pass the PnP open check; do not
  // close it or accept an empty-slot abort as proof of prior child removal.
  boundary={};injected.clear();auto shared_recovery=input();
  shared_recovery->vhf->impl->active_count=1;
  shared_recovery->vhf->impl->keyboard_mouse_faulted=true;
  shared_recovery->vhf->impl->keyboard_mouse_owned=false;
  shared_recovery->vhf->impl->keyboard_mouse_recovery_needs_probe=true;
  boundary.open_status=ERROR_BUSY;
  move_mouse(shared_recovery,1,0);
  assert(shared_recovery->vhf_keyboard_mouse && injected.empty() && boundary.closes==0);
  shared_recovery->vhf->impl->keyboard_mouse_retry_at={}; boundary.open_status=0;
  move_mouse(shared_recovery,2,0);
  assert(!shared_recovery->vhf_keyboard_mouse && injected.size()==1 && boundary.closes==0);

  // Once the PnP probe succeeded, a failed abort leaves the replacement owned
  // by the shared connection. Retry that abort on the same handle, rather than
  // closing it, reopening another child, or switching to Win32 prematurely.
  boundary={};injected.clear();auto probe_abort=input();
  probe_abort->vhf->impl->active_count=1;
  probe_abort->vhf->impl->keyboard_mouse_faulted=true;
  probe_abort->vhf->impl->keyboard_mouse_owned=false;
  probe_abort->vhf->impl->keyboard_mouse_recovery_needs_probe=true;
  boundary.abort_status=ERROR_ACCESS_DENIED;
  move_mouse(probe_abort,1,0);
  assert(probe_abort->vhf_keyboard_mouse && probe_abort->vhf->impl->keyboard_mouse_owned &&
         !probe_abort->vhf->impl->keyboard_mouse_recovery_needs_probe && boundary.closes==0 && injected.empty());
  probe_abort->vhf->impl->keyboard_mouse_retry_at={};boundary.abort_status=0;
  move_mouse(probe_abort,2,0);
  assert(!probe_abort->vhf_keyboard_mouse && injected.size()==1 && boundary.closes==0 && boundary.opens==2);

  // Each mixed-backend injection holds the production lifetime lock. A feedback
  // worker cannot mark recovery pending between its safety check and SendInput.
  boundary={}; injected.clear(); auto locked=input();
  int guarded=0;
  before_inject=[&] {
    bool acquired=false;
    std::thread feedback([&] {
      acquired=locked->vhf->impl->lifetime.try_lock_shared();
      if (acquired) locked->vhf->impl->lifetime.unlock_shared();
    });
    feedback.join(); assert(!acquired); ++guarded;
  };
  keyboard_update(locked,0x15,false,0); // unmapped VK
  abs_mouse(locked,target_touch_port,0,0); // same ordered VHF mouse queue
  char locked_text[]="X"; unicode(locked,locked_text,1);
  assert(guarded==3);
  before_inject={};
  // Existing fallback keys still receive releases during recovery. New
  // fallback presses, absolute motion, and Unicode remain suppressed.
  locked->vhf->impl->recovery.request();
  const auto sent=injected.size();
  keyboard_update(locked,0x16,false,0);
  abs_mouse(locked,target_touch_port,0,0);
  unicode(locked,locked_text,1);
  assert(injected.size()==sent);
  keyboard_update(locked,0x15,true,0);
  assert(injected.size()==sent+1 && (injected.back().ki.dwFlags & KEYEVENTF_KEYUP));
  locked->vhf->impl->recovery.reset();
  keyboard_update(locked,0x16,true,0);
  assert(injected.size()==sent+1); // suppressed press has no unmatched release

  // Every mouse submission waits for its owned-device receipt. Desktop cursor
  // position and global button state are not used to decide delivery.
  boundary={};injected.clear();
  auto ordered=input();
  button_mouse(ordered,1,false);
  abs_mouse(ordered,target_touch_port,0,65535);
  move_mouse(ordered,3,-4);
  abs_mouse(ordered,target_touch_port,65535,0);
  button_mouse(ordered,1,true);
  assert(!ordered->vhf->impl->keyboard_mouse_faulted && !ordered->vhf->impl->recovery.pending());
  assert(boundary.accepted.size()==5 && boundary.delivered.size()==4 && boundary.arms==5 && injected.empty());
  assert(boundary.accepted[0].type==3 && boundary.accepted[0].pressed==1);
  assert(boundary.accepted[1].type==5 && boundary.accepted[1].value==1 && boundary.accepted[1].x==0 && boundary.accepted[1].y==65535);
  assert(boundary.accepted[2].type==4 && boundary.accepted[2].x==3 && boundary.accepted[2].y==-4);
  assert(boundary.accepted[3].type==5 && boundary.accepted[3].x==65535 && boundary.accepted[3].y==0);
  assert(boundary.accepted[4].type==3 && boundary.accepted[4].pressed==0);

  // A transport error may follow producer acceptance. Suppress following input
  // until deletion is confirmed, with no replay of the absolute event.
  boundary={};injected.clear();
  auto uncertain_absolute=input();
  button_mouse(uncertain_absolute,1,false);
  boundary.accept_uncertain=true;boundary.abort_status=ERROR_ACCESS_DENIED;
  boundary.statuses.push_back(ERROR_DEVICE_REMOVED);
  abs_mouse(uncertain_absolute,target_touch_port,0,65535);
  assert(boundary.accepted.size()==2 && boundary.delivered.size()==1);
  assert(uncertain_absolute->vhf->impl->keyboard_mouse_faulted && uncertain_absolute->vhf->impl->recovery.pending());
  button_mouse(uncertain_absolute,1,true);
  abs_mouse(uncertain_absolute,target_touch_port,65535,0);
  move_mouse(uncertain_absolute,4,0);
  assert(boundary.events.size()==2 && injected.empty());
  boundary.abort_status=ERROR_SUCCESS;
  uncertain_absolute->vhf->impl->keyboard_mouse_retry_at={};
  abs_mouse(uncertain_absolute,target_touch_port,65535,0);
  assert(!uncertain_absolute->vhf_keyboard_mouse && boundary.events.size()==2 && injected.size()==1);
  assert(injected[0].mi.dx==65535 && injected[0].mi.dy==0);

  // A missing receipt at a collection crossing leaves the preceding admitted
  // event uncertain. Never replay it or admit the crossing before removal.
  boundary={};injected.clear();auto lost_receipt=input();
  boundary.receipt=false;boundary.abort_status=ERROR_ACCESS_DENIED;
  button_mouse(lost_receipt,1,false);
  abs_mouse(lost_receipt,target_touch_port,100,100);
  assert(boundary.events.size()==1 && boundary.aborts==1 && lost_receipt->vhf->impl->keyboard_mouse_faulted);
  move_mouse(lost_receipt,10,0);abs_mouse(lost_receipt,target_touch_port,100,100);
  assert(boundary.events.size()==1 && injected.empty());
  boundary.abort_status=ERROR_SUCCESS;lost_receipt->vhf->impl->keyboard_mouse_retry_at={};
  move_mouse(lost_receipt,1,0);
  assert(injected.size()==1 && boundary.events.size()==1);

  // Off-primary absolute moves use the existing Windows path while still
  // holding the same mouse receipt/lifetime fence as adjacent HID buttons.
  boundary={};injected.clear();metrics[SM_XVIRTUALSCREEN]=-65536;metrics[SM_CXVIRTUALSCREEN]=131072;
  auto secondary=input();button_mouse(secondary,1,false);
  abs_mouse(secondary,target_touch_port,0,100);button_mouse(secondary,1,true);
  assert(boundary.events.size()==2 && boundary.arms==2 && boundary.waits==2 && injected.size()==1 && injected[0].mi.dx==0);
  metrics={0,0,0,65536,65536,65536,65536};

}
'''


SEMANTIC_FALLBACK = r'''
for (int route : {0, 1, 2}) {
  boundary = {};
  injected.clear();
  config::input.keyboard_mouse_backend = route == 0 ? "sendinput" : "auto";
  if (route == 1) boundary.query_status = ERROR_NOT_SUPPORTED;
  if (route == 2) boundary.capabilities &= ~lvg::km::consumer;
  auto state = input();
  assert(state->vhf_keyboard_mouse == (route == 2));
  for (const auto vk : {0xad, 0xb3, 0xa6, 0xb4, 0x03}) {
    injected.clear();
    keyboard_update(state, vk, false, SS_KBE_FLAG_NON_NORMALIZED);
    keyboard_update(state, vk, true, SS_KBE_FLAG_NON_NORMALIZED);
    assert(injected.size() == 2 && boundary.events.empty());
    for (int i = 0; i < 2; ++i) {
      const auto &key = injected[i].ki;
      assert(injected[i].type == INPUT_KEYBOARD && key.wVk == vk && key.wScan == 0);
      assert(key.dwFlags == (i ? KEYEVENTF_KEYUP : 0));
    }
  }
}
'''

LAYOUT_CONTROL = r'''
auto state = input();
assert(initialized_keyboard_assume_us_layout(state));
config::input.keyboard_assume_us_layout = false;
assert(initialized_keyboard_assume_us_layout(state));
keyboard_update(state, 0xad, false, SS_KBE_FLAG_NON_NORMALIZED);
keyboard_update(state, 0xad, true, SS_KBE_FLAG_NON_NORMALIZED);
keyboard_update(state, 0xbd, false, SS_KBE_FLAG_NON_NORMALIZED);
keyboard_update(state, 0xbd, true, SS_KBE_FLAG_NON_NORMALIZED);
assert(injected.empty() && boundary.events.size() == 4);
for (int i = 0; i < 2; ++i) {
  const auto &mute = boundary.events[i];
  const auto &minus = boundary.events[i + 2];
  assert(mute.type == 2 && mute.value == 0xe2 && mute.pressed == 1 - i);
  assert(minus.type == 1 && minus.value == 0x2d && minus.pressed == 1 - i);
}
config::input.keyboard_mouse_backend = "sendinput";
config::input.keyboard_assume_us_layout = true;
state = input();
for (auto [vk, scan] : {std::pair{0xbd, 0x0c}, std::pair{0x59, 0x15}, std::pair{0x5a, 0x2c}}) {
  injected.clear();
  keyboard_update(state, vk, false, SS_KBE_FLAG_NON_NORMALIZED);
  keyboard_update(state, vk, true, SS_KBE_FLAG_NON_NORMALIZED);
  assert(injected.size() == 2);
  for (int i = 0; i < 2; ++i) {
    const auto &key = injected[i].ki;
    assert(key.wVk == 0 && key.wScan == scan);
    assert(key.dwFlags == (KEYEVENTF_SCANCODE | (i ? KEYEVENTF_KEYUP : 0)));
  }
}
'''

REMOVAL_BOUNDARY = r'''
boundary.capabilities &= ~lvg::km::consumer;
auto state = input();
keyboard_update(state, 0xad, false, SS_KBE_FLAG_NON_NORMALIZED);
boundary.statuses.push_back(ERROR_DEVICE_REMOVED);
keyboard_update(state, 0x41, false, 0);
assert(boundary.aborts == 1 && boundary.events.size() == 1 && injected.size() == 1);
keyboard_update(state, 0x41, true, 0);
keyboard_update(state, 0xad, true, SS_KBE_FLAG_NON_NORMALIZED);
assert(injected.size() == 2);
for (int i = 0; i < 2; ++i) {
  const auto &key = injected[i].ki;
  assert(key.wVk == 0xad && key.wScan == 0);
  assert(key.dwFlags == (i ? KEYEVENTF_KEYUP : 0));
}

// Also cover the inverse transition, from scans to raw VKs, and confirm
// that the next press uses the new setting after the release.
config::input.keyboard_assume_us_layout = false;
config::input.keyboard_mouse_backend = "sendinput";
config::input.always_send_scancodes = true;
state = input();
keyboard_update(state, 0x41, false, SS_KBE_FLAG_NON_NORMALIZED);
config::input.always_send_scancodes = false;
keyboard_update(state, 0x41, true, SS_KBE_FLAG_NON_NORMALIZED);
keyboard_update(state, 0x41, false, SS_KBE_FLAG_NON_NORMALIZED);
keyboard_update(state, 0x41, true, SS_KBE_FLAG_NON_NORMALIZED);
assert(injected.size() == 6);
for (int i = 0; i < 2; ++i) {
  const auto &scan = injected[i + 2].ki;
  const auto &vk = injected[i + 4].ki;
  assert(scan.wVk == 0 && scan.wScan == 0x1e && scan.dwFlags == (KEYEVENTF_SCANCODE | (i ? KEYEVENTF_KEYUP : 0)));
  assert(vk.wVk == 0x41 && vk.wScan == 0 && vk.dwFlags == (i ? KEYEVENTF_KEYUP : 0));
}
'''


def run_routing_test(test, config_handlers=''):
    submit = block(vhf_source, 'template<class Request>\n    bool submit_keyboard_mouse_locked(')
    prefix = PREFIX.replace('SUBMIT_METHOD', submit)
    vhf_methods = '\n'.join(block(vhf_source, marker) for marker in (
        'bool vhf_gamepad_t::open_keyboard_mouse()',
        'bool vhf_gamepad_t::keyboard_mouse_fallback_safe()',
        'bool vhf_gamepad_t::keyboard_mouse_fallback(',
        'void vhf_gamepad_t::keyboard_mouse_key(',
        'bool vhf_gamepad_t::keyboard_mouse_consumer_supported() const',
        'void vhf_gamepad_t::keyboard_mouse_consumer(',
        'void vhf_gamepad_t::keyboard_mouse_button(',
        'void vhf_gamepad_t::keyboard_mouse_relative(',
        'void vhf_gamepad_t::keyboard_mouse_absolute(',
    ))
    input_methods = '\n'.join(block(input_source, marker) for marker in (
        'input_t input()',
        'static bool use_vhf_keyboard_mouse(',
        'void abs_mouse(',
        'void move_mouse(',
        'void button_mouse(',
        'void scroll(',
        'void hscroll(',
        'bool keyboard_uses_native_repeat(',
        'static KEYBDINPUT win32_keyboard_encoding(',
        'void keyboard_update(',
        'void unicode(',
    ))
    if 'initialized_keyboard_assume_us_layout(state)' in test:
        input_methods += '\n' + block(input_source, 'bool initialized_keyboard_assume_us_layout(')
    with tempfile.TemporaryDirectory(prefix='vhf-host-routing-') as directory:
        source = Path(directory) / 'test.cpp'
        program = Path(directory) / 'test'
        source.write_text(prefix + vhf_methods + input_methods + test, encoding='utf-8')
        sources = [str(source)]
        if config_handlers:
            config_source = Path(directory) / 'config_handlers.cpp'
            config_source.write_text(config_handlers, encoding='utf-8')
            sources.append(str(config_source))
        subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-pthread', '-I', str(ROOT), *sources, '-o', str(program)], check=True)
        return subprocess.run([str(program)], text=True, capture_output=True)


class WindowsKeyboardRoutingTest(unittest.TestCase):
    def assert_routing(self, test):
        run = run_routing_test(test)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_existing_keyboard_mouse_routing(self):
        self.assert_routing(TEST)

    def assert_us_override(self, body):
        self.assert_routing('}\nint main() {\nusing namespace platf;\nusing lvg::boundary;\n'
                            'config::input.keyboard_assume_us_layout = true;\n'
                            + body + '\n}\n')

    def test_semantic_keys_keep_their_virtual_key_in_fallback(self):
        self.assert_us_override(SEMANTIC_FALLBACK)

    def test_consumer_vhf_and_us_positions(self):
        self.assert_us_override(LAYOUT_CONTROL)

    def test_fallback_mute_release_after_vhf_removal(self):
        self.assert_us_override(REMOVAL_BOUNDARY)


if __name__ == '__main__':
    unittest.main()
