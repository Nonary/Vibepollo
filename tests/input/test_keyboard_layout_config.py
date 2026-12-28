#!/usr/bin/env python3
"""Exercise the production config save handlers with an initialized Windows input policy."""

from pathlib import Path
import subprocess
import tempfile
import unittest

if __package__:
    from .test_vhf_keyboard_mouse_integration import ROOT, block
else:
    from test_vhf_keyboard_mouse_integration import ROOT, block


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
  void apply_config_now() {
    auto vars = parse_config(file_handler::saved);
    merge_config_overrides(vars, command_line_overrides);
    always_send_scancodes = true;
    bool_f(vars, "always_send_scancodes", always_send_scancodes);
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


class KeyboardLayoutConfigTest(unittest.TestCase):
    def run_case(self, body):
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
        endpoints = '\n'.join(block(http, signature) for signature in (
            'bool is_rtx_hdr_live_key(',
            'void normalize_adapter_config_pair(',
            'void normalize_adapter_config_patch(',
            'bool can_hot_apply_during_session(',
            'void persist_config(',
            'void saveConfig(',
            'void patchConfig(',
        ))
        with tempfile.TemporaryDirectory(prefix='keyboard-layout-config-') as directory:
            source = Path(directory) / 'test.cpp'
            binary = Path(directory) / 'test'
            source.write_text(PRELUDE + '\n#ifndef _WIN32\n#define _WIN32\n#endif\nnamespace config {\n'
                              + parsers + '\n}\n' + FIXTURE + endpoints + '\nint main() {\n' + body + '\n}\n')
            subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-I', str(ROOT), str(source), '-o', str(binary)], check=True)
            run = subprocess.run([str(binary)], text=True, capture_output=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_layout_changes_require_restart(self):
        self.run_case(CHANGES)

    def test_equivalent_layout_and_cli_override_allow_reload(self):
        self.run_case(CONTROL)

    def test_write_failure_and_retry_keep_startup_comparison(self):
        self.run_case(BOUNDARY)


if __name__ == '__main__':
    unittest.main()
