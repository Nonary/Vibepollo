"""Exercise the production KWin output binding against an inert screencast server."""
import pathlib
import subprocess
import sys
import tempfile

source = (pathlib.Path(sys.argv[1]) / "src/platform/linux/kwingrab.cpp").read_text()


def definition(signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


program = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <ranges>
#include <string>
#include <tuple>
#include <vector>
using namespace std::literals;
struct Log { template<class T> Log& operator<<(const T&) { return *this; } };
#define BOOST_LOG(level) Log{}
struct wl_output {};
struct wl_registry {};
struct zkde_screencast_stream_unstable_v1 {};
static wl_output *requested;
static zkde_screencast_stream_unstable_v1 stream;
auto *zkde_screencast_unstable_v1_stream_output(int, wl_output *output, int) {
    requested = output;
    return &stream;
}
void zkde_screencast_stream_unstable_v1_add_listener(auto...) {}
void wl_output_destroy(wl_output*) {}
struct screencast_permission_helper_t { static bool is_newly_initialized() { return false; } };
constexpr int ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_EMBEDDED = 1;
constexpr uint32_t PW_ID_ANY = UINT32_MAX, SPA_ID_INVALID = UINT32_MAX;
''' + definition("struct output_parameter_t {") + r''';
struct screencast_t {
    std::map<wl_output *, std::shared_ptr<output_parameter_t>> outputs;
    std::vector<std::string> output_order;
    std::shared_ptr<output_parameter_t> out_params;
    std::string stream_error_msg;
    uint32_t out_node_id = PW_ID_ANY;
    uint64_t out_objectserial = SPA_ID_INVALID;
    bool stream_failed = false, stream_ready = false;
    int kde_screencast_v1_ = 1, stream_listener = 0;
    zkde_screencast_stream_unstable_v1 *kde_screencast_stream_v1_ = nullptr;
    std::function<void()> during_open;
    int wait_for_stream() {
        if (during_open) during_open();
        on_stream_created(this, &stream, 42);
        return 0;
    }
''' + "\n".join(definition(sig) for sig in [
    "int start(const std::string_view", "size_t get_order_for_output_name(",
    "std::vector<std::string> get_output_names()", "static void on_registry_global_remove(",
    "static void on_stream_created(", "static void on_stream_closed(",
]) + r'''
};
int main() {
    screencast_t session;
    wl_output outputs[2];
    session.outputs[&outputs[0]] = std::make_shared<output_parameter_t>();
    session.outputs[&outputs[1]] = std::make_shared<output_parameter_t>();
    auto &physical = *session.outputs.at(&outputs[0]);
    auto &managed = *session.outputs.at(&outputs[1]);
    physical.registry_name = 11;
    managed.registry_name = 22;
    physical.width = managed.width = 3840;
    physical.height = managed.height = 2160;
    physical.name = "DP-3";
    managed.name = "Virtual-2";
    session.output_order = {physical.name, managed.name};
    physical.pos_x = 3840;
    assert(session.get_output_names() == session.output_order);
    assert(session.start("Virtual-3") < 0 && !requested);
    assert(session.start("") == 0 && requested == &outputs[0]);
    assert(session.start("Virtual-2") == 0 && requested == &outputs[1]);
    requested = nullptr;
    physical.name = managed.name;
    assert(session.start("Virtual-2") < 0 && !requested);
    physical.name = "DP-3";
    session.during_open = [&] { session.on_registry_global_remove(&session, nullptr, 22); };
    assert(session.start("Virtual-2") < 0);
    requested = nullptr;
    assert(session.start("Virtual-2") < 0 && !requested);
}
'''

with tempfile.TemporaryDirectory() as work:
    binary = pathlib.Path(work) / "kwin-output"
    subprocess.run([sys.argv[2], "-std=c++20", "-x", "c++", "-", "-o", binary],
                   input=program, text=True, check=True)
    subprocess.run([binary], check=True)
