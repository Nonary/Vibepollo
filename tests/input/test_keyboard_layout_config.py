#!/usr/bin/env python3
"""Exercise the production config save handlers with an initialized Windows input policy."""

from pathlib import Path
import subprocess
import tempfile
import unittest

if __package__:
    from .test_vhf_keyboard_mouse_integration import ROOT, block, run_routing_test
else:
    from test_vhf_keyboard_mouse_integration import ROOT, block, run_routing_test


PRELUDE = r'''
#include "src/config_key.h"
#include "src/utility.h"
#include <cassert>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
using namespace std::literals;
struct log_t { template<class T> log_t &operator<<(const T &) { return *this; } };
#define BOOST_LOG(level) log_t{}
namespace amf::lifecycle { auto canonical_encoder_name(std::string_view name) { return name; } }
namespace nvenc { auto canonical_encoder_name(std::string_view name) { return name; } }
namespace config {
  struct { bool keyboard_assume_us_layout = false; } default_input;
  struct { struct { bool vulkan_hdr_layer = true; } dd; } default_video;
  struct { std::string config_file = "in-memory"; } sunshine;
  std::unordered_map<std::string, std::string> command_line_overrides;
  bool vulkan_hdr_layer_preference(std::string_view);
  bool keyboard_assume_us_layout_preference(std::string_view);
}
namespace input {
  bool initialized_layout = false;
  bool initialized_keyboard_assume_us_layout() { return initialized_layout; }
}
namespace file_handler {
  std::string saved;
  bool fail_write = false;
  std::string read_file(const char *) { return saved; }
  int write_file(const char *, const std::string &contents) {
    if (fail_write) return -1;
    saved = contents;
    return 0;
  }
}
namespace platf { bool set_vulkan_hdr_layer_enabled(bool) { return true; } }
struct response_t { nlohmann::json value; bool bad_request = false; };
struct request_t { std::stringstream content; };
using resp_https_t = std::shared_ptr<response_t>;
using req_https_t = std::shared_ptr<request_t>;
void saveConfig(resp_https_t, req_https_t);
void patchConfig(resp_https_t, req_https_t);
bool validateContentType(resp_https_t, req_https_t, const char *) { return true; }
bool authenticate(resp_https_t, req_https_t) { return true; }
void print_req(req_https_t) {}
void bad_request(resp_https_t response, req_https_t, const char *) { response->bad_request = true; }
void send_response(resp_https_t response, nlohmann::json value) { response->value = std::move(value); }
bool active_stream = false;
bool has_active_stream_sessions() { return active_stream; }
std::mutex config_write_mutex;
bool read_vulkan_hdr_layer_preference() { return config::vulkan_hdr_layer_preference(file_handler::saved); }
'''

FIXTURE = r'''
namespace config {
  int applies = 0, deferrals = 0;
  bool always_send_scancodes = true;
  bool realtime_stats_enabled = true;
  void apply_config_now() {
    auto vars = parse_config(file_handler::saved);
    merge_config_overrides(vars, command_line_overrides);
    always_send_scancodes = true;
    bool_f(vars, "always_send_scancodes", always_send_scancodes);
    realtime_stats_enabled = true;
    bool_f(vars, "realtime_stats_enabled", realtime_stats_enabled);
    ++applies;
  }
  void mark_deferred_reload() { ++deferrals; }
}

void start(std::string contents, std::unordered_map<std::string, std::string> cli = {}) {
  file_handler::saved = std::move(contents);
  config::command_line_overrides = std::move(cli);
  auto vars = config::parse_config(file_handler::saved);
  config::merge_config_overrides(vars, config::command_line_overrides);
  input::initialized_layout = config::default_input.keyboard_assume_us_layout;
  config::bool_f(vars, "keyboard_assume_us_layout", input::initialized_layout);
  config::applies = config::deferrals = 0;
  config::always_send_scancodes = true;
  config::realtime_stats_enabled = true;
  config::bool_f(vars, "always_send_scancodes", config::always_send_scancodes);
}

auto save(bool patch, std::string_view json) {
  auto response = std::make_shared<response_t>();
  auto request = std::make_shared<request_t>();
  request->content << json;
  (patch ? patchConfig : saveConfig)(response, request);
  return *response;
}

void expect_save(bool patch, std::string_view json, bool restart, bool applied, bool deferred) {
  const int applies_before = config::applies, deferrals_before = config::deferrals;
  const auto response = save(patch, json);
  if (response.value.value("restartRequired", false) != restart) {
    std::cerr << (patch ? "PATCH " : "POST ") << json << " returned " << response.value << '\n';
  }
  assert(!response.bad_request && response.value.at("status") == true);
  assert(response.value.at("restartRequired") == restart);
  assert(response.value.at("appliedNow") == applied && response.value.at("deferred") == deferred);
  assert(config::applies - applies_before == applied && config::deferrals - deferrals_before == deferred);
}
'''

CHANGES = r'''
for (bool active : {false, true}) {
  active_stream = active;
  for (bool patch : {false, true}) {
    start("");
    expect_save(patch, R"({"keyboard_assume_us_layout":"enabled"})", true, false, false);
    assert(!input::initialized_layout && config::parse_config(file_handler::saved).at("keyboard_assume_us_layout") == "enabled");
    start("keyboard_assume_us_layout = enabled\n");
    expect_save(patch, R"({"keyboard_assume_us_layout":false})", true, false, false);
    assert(input::initialized_layout && config::parse_config(file_handler::saved).at("keyboard_assume_us_layout") == "false");
    start("keyboard_assume_us_layout = enabled\n");
    expect_save(patch, patch ? R"({"keyboard_assume_us_layout":null})" : "{}", true, false, false);
    assert(input::initialized_layout && !config::parse_config(file_handler::saved).contains("keyboard_assume_us_layout"));
  }
}
'''

CONTROL = r'''
for (bool patch : {false, true}) {
  active_stream = false;
  start("keyboard_assume_us_layout = enabled\n");
  expect_save(patch, R"({"keyboard_assume_us_layout":"yes","always_send_scancodes":false})", false, true, false);
  assert(!config::always_send_scancodes);
  start("", {{"keyboard_assume_us_layout", "enabled"}});
  expect_save(patch, R"({"keyboard_assume_us_layout":false,"always_send_scancodes":false})", false, true, false);
  assert(input::initialized_layout && !config::always_send_scancodes);
  start("");
  active_stream = true;
  expect_save(patch, R"({"always_send_scancodes":false})", false, false, true);
  assert(config::always_send_scancodes);
  expect_save(patch, R"({"realtime_stats_enabled":true,"keyboard_assume_us_layout":false})", false, true, false);
}
'''

BOUNDARY = r'''
for (bool patch : {false, true}) {
  start("keyboard_assume_us_layout = enabled\n");
  active_stream = true;
  const auto before = file_handler::saved;
  file_handler::fail_write = true;
  const auto response = save(patch, R"({"keyboard_assume_us_layout":false})");
  assert(response.bad_request && file_handler::saved == before);
  assert(config::applies == 0 && config::deferrals == 0);
  file_handler::fail_write = false;
  expect_save(patch, R"({"keyboard_assume_us_layout":false})", true, false, false);
  expect_save(patch, R"({"keyboard_assume_us_layout":false})", true, false, false);
  expect_save(patch, R"({"keyboard_assume_us_layout":true,"port":47995})", true, false, false);
  expect_save(patch, R"({"keyboard_assume_us_layout":true,"realtime_stats_enabled":false})", false, true, false);
}
'''


PENDING_LAYOUT = r'''
for (bool patch : {false, true}) {
  for (bool active : {false, true}) {
    active_stream = active;
    start("");
    expect_save(patch, R"({"keyboard_assume_us_layout":true})", true, false, false);
    expect_save(true, R"({"realtime_stats_enabled":false})", true, true, false);
    assert(!config::realtime_stats_enabled && !input::initialized_layout);
    expect_save(true, R"({"always_send_scancodes":false})", true, !active, active);
    assert(config::always_send_scancodes == active);
    expect_save(patch, R"({"keyboard_assume_us_layout":true,"realtime_stats_enabled":true})", true, true, false);
    assert(config::realtime_stats_enabled && !input::initialized_layout);

    start("keyboard_assume_us_layout = enabled\n");
    expect_save(patch, patch ? R"({"keyboard_assume_us_layout":null})" : "{}", true, false, false);
    expect_save(patch, R"({"realtime_stats_enabled":false})", true, true, false);
    assert(!config::realtime_stats_enabled && input::initialized_layout);

    start("keyboard_assume_us_layout = enabled\n");
    expect_save(patch, patch ? R"({"keyboard_assume_us_layout":null,"realtime_stats_enabled":false})"
                           : R"({"realtime_stats_enabled":false})", true, false, false);
    assert(config::realtime_stats_enabled && input::initialized_layout);
  }
}
'''

HELD_MUTE = r'''
}
extern bool active_stream;
namespace config { extern bool always_send_scancodes; }
void start(std::string, std::unordered_map<std::string, std::string>);
void expect_save(bool, std::string_view, bool, bool, bool);

int main() {
  using namespace platf;
  using lvg::boundary;
  active_stream = true;
  for (bool override_enabled : {false, true}) {
    const auto layout = override_enabled ? "enabled" : "disabled";
    for (bool patch : {false, true}) {
      for (int route = 0; route < 4; ++route) {
        boundary = {};
        injected.clear();
        config::input.keyboard_mouse_backend = route == 0 ? "sendinput" : "auto";
        if (route == 1) boundary.query_status = ERROR_NOT_SUPPORTED;
        if (route >= 2) boundary.capabilities &= ~lvg::km::consumer;
        start(std::string("always_send_scancodes = disabled\nkeyboard_assume_us_layout = ") + layout + "\n", {});
        config::input.keyboard_assume_us_layout = override_enabled;
        config::input.always_send_scancodes = config::always_send_scancodes;
        auto state = input();
        assert(state->vhf_keyboard_mouse == (route >= 2));
        keyboard_update(state, 0xad, false, SS_KBE_FLAG_NON_NORMALIZED);
        assert(injected.size() == 1 && injected[0].ki.wVk == 0xad && injected[0].ki.wScan == 0);
        if (patch) {
          expect_save(true, R"({"always_send_scancodes":true})", false, false, true);
          assert(!config::always_send_scancodes);
        }
        const auto save = std::string(R"({"realtime_stats_enabled":false,"keyboard_assume_us_layout":")") + layout + "\"}";
        expect_save(patch, save, false, true, false);
        config::input.always_send_scancodes = config::always_send_scancodes;
        assert(config::input.always_send_scancodes);
        if (route == 3) {
          boundary.statuses.push_back(ERROR_DEVICE_REMOVED);
          keyboard_update(state, 0x41, false, 0);
          keyboard_update(state, 0x41, true, 0);
          assert(!state->vhf_keyboard_mouse && boundary.aborts == 1 && boundary.events.size() == 1);
        }
        keyboard_update(state, 0xad, false, SS_KBE_FLAG_NON_NORMALIZED); // Repeat.
        keyboard_update(state, 0xad, true, SS_KBE_FLAG_NON_NORMALIZED);
        assert(injected.size() == 3);
        for (int i = 0; i < 3; ++i) {
          const auto &key = injected[i].ki;
          assert(key.wVk == 0xad && key.wScan == 0 && key.dwFlags == (i == 2 ? KEYEVENTF_KEYUP : 0));
        }
      }
    }
  }
}
'''


def config_handlers():
    config = (ROOT / 'src/config.cpp').read_text()
    parsers = config[config.index('  bool endline(char ch)'):config.index('  void string_f(')]
    for signature in (
        'void string_f(',
        'bool to_bool(',
        'void bool_f(',
        'void merge_config_overrides(',
        'bool vulkan_hdr_layer_preference(',
        'bool keyboard_assume_us_layout_preference(',
    ):
        if signature in config:
            parsers += '\n' + block(config, signature)
    http = (ROOT / 'src/confighttp.cpp').read_text()
    layout_save_type = block(http, 'struct keyboard_layout_save_t') + ';\n'
    endpoints = '\n'.join(block(http, signature) for signature in (
        'bool is_rtx_hdr_live_key(',
        'void normalize_adapter_config_pair(',
        'void normalize_adapter_config_patch(',
        'bool can_hot_apply_during_session(',
        'static keyboard_layout_save_t classify_keyboard_layout_save(',
        'void persist_config(',
        'void saveConfig(',
        'void patchConfig(',
    ))
    return (PRELUDE + '\n#ifndef _WIN32\n#define _WIN32\n#endif\nnamespace config {\n'
            + parsers + '\n}\n' + FIXTURE + layout_save_type + endpoints)


class KeyboardLayoutConfigTest(unittest.TestCase):
    def run_case(self, body):
        with tempfile.TemporaryDirectory(prefix='keyboard-layout-config-') as directory:
            source = Path(directory) / 'test.cpp'
            binary = Path(directory) / 'test'
            source.write_text(config_handlers() + '\nint main() {\n' + body + '\n}\n')
            subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-I', str(ROOT), str(source), '-o', str(binary)], check=True)
            run = subprocess.run([str(binary)], text=True, capture_output=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_layout_changes_require_restart(self):
        self.run_case(CHANGES)

    def test_equivalent_layout_and_cli_override_allow_reload(self):
        self.run_case(CONTROL)

    def test_write_failure_and_retry_keep_startup_comparison(self):
        self.run_case(BOUNDARY)

    def test_unrelated_saves_while_layout_restart_is_pending(self):
        self.run_case(PENDING_LAYOUT)

    def test_held_mute_across_active_config_saves(self):
        run = run_routing_test(HELD_MUTE, config_handlers())
        self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == '__main__':
    unittest.main()
