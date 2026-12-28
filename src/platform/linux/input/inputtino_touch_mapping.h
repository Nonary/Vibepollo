#pragma once

#include <chrono>
#include <mutex>
#include <set>
#include <string>

namespace platf::touch {
  // One host input instance serves one broker session/seat. KWin can restore
  // the saved assignment on the next touchscreen with the same device name.
  class retired_assignments_t {
  public:
    std::set<std::string> attach() {
      std::lock_guard lock(mutex);
      std::set<std::string> inherited;
      inherited.swap(retired_outputs);
      return inherited;
    }

    void detach(std::set<std::string> &outputs) {
      std::lock_guard lock(mutex);
      // Existing devices never see these names. The next device can only
      // replace a saved assignment if KWin reports a matching name.
      retired_outputs.merge(outputs);
    }

  private:
    std::mutex mutex;
    std::set<std::string> retired_outputs;
  };

  struct device_assignments_t {
    explicit device_assignments_t(retired_assignments_t &retired):
        retired(retired), managed_outputs(retired.attach()) {}
    ~device_assignments_t() { retired.detach(managed_outputs); }

    device_assignments_t(const device_assignments_t &) = delete;
    device_assignments_t &operator=(const device_assignments_t &) = delete;

  private:
    retired_assignments_t &retired;

  public:
    std::set<std::string> managed_outputs;
    std::string physical_output; // Last physical assignment written by this device's mapper.
  };

  // Recheck even successful assignments: KWin or an output can be recreated
  // while the client retains its uinput device. A missing compositor/output
  // must not disable future attempts or hold up ordinary touch injection.
  struct mapping_retry_t {
    std::string output;
    std::chrono::steady_clock::time_point retry_after {};

    bool begin(const std::string &requested, bool wayland, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
      if (requested.empty() || !wayland) {
        output.clear();
        retry_after = {};
        return false;
      }
      if (requested == output && now < retry_after) {
        return false;
      }
      output = requested;
      retry_after = now + std::chrono::seconds(5);
      return true;
    }
  };
}  // namespace platf::touch
