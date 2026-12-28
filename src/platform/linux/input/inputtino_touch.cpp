/**
 * @file src/platform/linux/input/inputtino_touch.cpp
 * @brief Definitions for inputtino touch input handling.
 */
// lib includes
#include <boost/locale.hpp>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <gio/gio.h>
#include <inputtino/input.hpp>
#include <libevdev/libevdev.h>
#include <mutex>
#include <thread>
#include <unordered_set>

// local includes
#include "packaging/linux/vibepollo-touch-map-policy.h"
#include "inputtino_common.h"
#include "inputtino_touch.h"
#include "inputtino_touch_mapping.h"
#include "inputtino_touch_wait.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/linux/session_kwin_connector.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf::touch {
  namespace {
    void inject_touch(client_input_raw_t *raw, const touch_input_t &touch);
  }

  struct worker_t {
    client_input_raw_t *raw;
    std::string mapped_output;
    mapping_retry_t mapping_retry;
    std::optional<touch_port_t::physical_connector_t> previous_physical_connector;
    bool stopping {false};
    bool overflow {false};
    std::unordered_set<uint32_t> active_fingers;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::pair<touch_port_t, touch_input_t>> pending;
    GSubprocess *active_process {nullptr};
    std::thread thread;

    explicit worker_t(client_input_raw_t *raw):
        raw(raw),
        thread([this] {
          run();
        }) {}

    ~worker_t() {
      {
        std::lock_guard lock(mutex);
        stopping = true;
        if (active_process) {
          g_subprocess_force_exit(active_process);
        }
      }
      wake.notify_one();
      thread.join();
      release_contacts();
    }

    void release_contacts() {
      for (const auto id : active_fingers) {
        (*raw->touch).release_finger(id);
      }
      active_fingers.clear();
    }

    void submit(const touch_port_t &port, const touch_input_t &touch) {
      {
        std::lock_guard lock(mutex);
        if (pending.size() == 4096) {
          pending.clear();
          overflow = true;
        }
        pending.emplace_back(port, touch);
      }
      wake.notify_one();
    }

    void run() {
      for (;;) {
        std::unique_lock lock(mutex);
        wake.wait(lock, [this] {
          return stopping || !pending.empty();
        });
        if (stopping) {
          return;
        }
        if (overflow) {
          release_contacts();
          overflow = false;
        }
        auto [port, touch] = std::move(pending.front());
        pending.pop_front();
        lock.unlock();
        if (!process_touch(port, touch)) return;
      }
    }

    bool process_touch(const touch_port_t &port, const touch_input_t &touch) {
      const bool ready = associate_output(port);
      {
        std::lock_guard stopped_lock(mutex);
        if (stopping) return false;
      }
      if (!ready) {
        release_contacts();
        return true;
      }
      // A contact dropped during a pending switch must start again before
      // sending a move to the newly mapped touchscreen.
      if (port.physical_connector && touch.eventType != LI_TOUCH_EVENT_DOWN &&
          touch.eventType != LI_TOUCH_EVENT_HOVER && !active_fingers.contains(touch.pointerId)) return true;
      inject_touch(raw, touch);
      if (touch.eventType == LI_TOUCH_EVENT_DOWN || touch.eventType == LI_TOUCH_EVENT_MOVE || touch.eventType == LI_TOUCH_EVENT_HOVER) {
        active_fingers.insert(touch.pointerId);
      } else {
        active_fingers.erase(touch.pointerId);
      }
      return true;
    }

    bool associate_output(const touch_port_t &port) {
      // The machine host has no compositor credentials. Its broker enters the
      // authoritative Wayland session before running the mapping helper.
      const bool machine_host = std::getenv("VIBEPOLLO_MACHINE_HOST") != nullptr;
      const auto connector = machine_host ? port.physical_connector : std::nullopt;
      const auto &output = connector ? connector->name : port.output_name;
      const bool output_changed = mapping_retry.output != output || connector != previous_physical_connector;
      if (output_changed) mapping_retry = {};
      previous_physical_connector = connector;

      auto &checked_connector = raw->checked_touch_connector;
      if (checked_connector != connector) checked_connector.reset();
      auto &assignments = raw->touch_assignments;
      if (connector && assignments.managed_outputs.empty()) return true;
      if (!mapping_retry.begin(output, machine_host || std::getenv("WAYLAND_DISPLAY") != nullptr)) {
        return !connector || checked_connector.has_value();
      }
      if (connector && !session_kwin_capture::verified_physical_connector(connector->name, connector->card, connector->id)) {
        return checked_connector.has_value();
      }
      if (output_changed) {
        release_contacts();
      }
      const auto nodes = (*raw->touch).get_nodes();
      bool all_checked = !nodes.empty();
      for (const auto &device : nodes) {
        const auto node = std::filesystem::path(device).filename().string();
        std::vector<const char *> arguments;
        if (machine_host) {
          arguments = {"/usr/libexec/vibeshine/vibepollo-session-exec", "touch-map"};
        } else {
          arguments = {"/usr/libexec/vibeshine/vibepollo-touch-map"};
        }
        arguments.push_back(node.c_str());
        arguments.push_back(output.c_str());
        if (connector) {
          for (const auto &prior : assignments.managed_outputs) {
            arguments.push_back(prior.c_str());
          }
          if (!assignments.physical_output.empty()) {
            arguments.push_back(assignments.physical_output.c_str());
            // Restore an empty assignment only when revalidating our own output.
            if (assignments.physical_output == output) arguments.push_back("");
          }
        }
        arguments.push_back(nullptr);
        int result = 1;
        GSubprocess *process = g_subprocess_newv(
          arguments.data(), static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE), nullptr
        );
        if (process) {
          {
            std::lock_guard lock(mutex);
            active_process = process;
            if (stopping) {
              g_subprocess_force_exit(process);
            }
          }
          result = wait_for_mapping(process);
          {
            std::lock_guard lock(mutex);
            active_process = nullptr;
          }
          g_object_unref(process);
          if (machine_host && port.output_source == touch_port_t::output_source_e::managed_kms &&
              result != TOUCH_MAP_UNSUPPORTED) {
            // A launched helper can write before cancellation or a lost reply.
            assignments.managed_outputs.insert(output);
          }
        }
        const bool unchanged = connector && result == TOUCH_MAP_ASSIGNMENT_UNCHANGED;
        const bool wrote = connector && result == TOUCH_MAP_ASSIGNMENT_WRITTEN;
        const bool mapped = result == 0 || wrote;
        all_checked = all_checked && (mapped || unchanged);
        if (wrote) {
          assignments.physical_output = output;
        } else if (unchanged || (mapped && assignments.physical_output != output)) {
          assignments.physical_output.clear();
        }
        if (mapped) {
          if (mapped_output != output) {
            BOOST_LOG(info) << "Mapped native touch device " << node << " to " << output;
          }
          mapped_output = output;
        } else if (!unchanged && result != TOUCH_MAP_UNSUPPORTED) {
          BOOST_LOG(warning) << "Unable to associate native touch device " << node << " with " << output;
        }
      }
      if (!connector) return true;
      if (all_checked) checked_connector = connector;
      return checked_connector.has_value();
    }
  };

  namespace {
    void inject_touch(client_input_raw_t *raw, const touch_input_t &touch) {
      switch (touch.eventType) {
        case LI_TOUCH_EVENT_HOVER:
        case LI_TOUCH_EVENT_DOWN:
        case LI_TOUCH_EVENT_MOVE:
          {
            // Convert our 0..360 range to -90..90 relative to Y axis
            int adjusted_angle = touch.rotation;

            if (adjusted_angle > 90 && adjusted_angle < 270) {
              // Lower hemisphere
              adjusted_angle = 180 - adjusted_angle;
            }

            // Wrap the value if it's out of range
            if (adjusted_angle > 90) {
              adjusted_angle -= 360;
            } else if (adjusted_angle < -90) {
              adjusted_angle += 360;
            }
            (*raw->touch).place_finger(touch.pointerId, touch.x, touch.y, touch.pressureOrDistance, adjusted_angle);
            break;
          }
        case LI_TOUCH_EVENT_CANCEL:
        case LI_TOUCH_EVENT_UP:
        case LI_TOUCH_EVENT_HOVER_LEAVE:
          {
            (*raw->touch).release_finger(touch.pointerId);
            break;
          }
      }
    }
  }  // namespace

  void update(client_input_raw_t *raw, const touch_port_t &port, const touch_input_t &touch) {
    if (!raw->touch) {
      return;
    }
    if (touch.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      raw->touch_worker.reset();
      return;
    }
    // Mapping can wait for KWin to discover a new uinput node. Keep that wait
    // off the shared input task pool, and preserve a lone DOWN/UP in order.
    if (!raw->touch_worker) {
      raw->touch_worker = std::make_shared<worker_t>(raw);
    }
    raw->touch_worker->submit(port, touch);
  }
}  // namespace platf::touch
