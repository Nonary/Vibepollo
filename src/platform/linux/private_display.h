/**
 * @file src/platform/linux/private_display.h
 * @brief Linux private-streaming-display lifecycle managed through KScreen.
 */
#pragma once

#include "src/remote_display_topology.h"
#include "src/display_target_lease.h"
#include "kmsgrab_managed_connector.h"
#include "src/video_capture_qualification.h"
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
  #include "session_kwin_capture.h"
#endif

#include <chrono>
#include <display_device/types.h>
#include <optional>
#include <string>
#include <vector>

namespace rtsp_stream {
  struct launch_session_t;
}

namespace platf::linux_private_display {
  struct prepare_result_t {
    bool requested {false};
    bool active {false};
    std::string output_name;
    std::string error;
    bool reused_private_capture {false};
  };

  /**
   * Fence process shutdown from compositor and connector mutation. The
   * request operation is a single lock-free atomic store and is safe from the
   * synchronous Linux signal-wait path before teardown begins.
   */
  void request_process_shutdown_preserve() noexcept;
  bool process_shutdown_preserve_requested() noexcept;

  /** Disable unowned private outputs left enabled after a compositor/service crash. */
  bool initialize();

  /** Resolve virtual-display policy and reserve an exact private output for the session. */
  prepare_result_t prepare_session(
    rtsp_stream::launch_session_t &session,
    bool no_active_sessions,
    bool allow_display_changes
  );

  /** Rearm the configured cleanup for a paused game whose display preparation failed. */
  void restore_after_failed_preparation();

  /** Report a private connector lost between display setup and stream admission. */
  std::optional<std::string> capture_start_error(const rtsp_stream::launch_session_t &session);

  /** Carry lit physical outputs into composed layouts while their normal owner is unqualified. */
  bool preserve_physical_for_encoded_owner(const std::string &name);

  /** Ticket for a real frame from the prepared exclusive output and capture backend. */
  std::shared_ptr<capture_qualification_t> encoded_frame_gate(const kms::managed_connector_t &source, bool session_sdr = false);

  /** Apply resolution, refresh, HDR, scale, primary-output, and layout policy. */
  bool apply_session(rtsp_stream::launch_session_t &session);
  /** Publish verified current HDR/readiness state after a composed apply. */
  bool publish_current_session_state(rtsp_stream::launch_session_t &session);

  /** Reserve or reclaim the stable private connector owned by a paired client. */
  bool remote_create_or_reclaim(
    const std::string &client_uuid,
    const remote_display_topology::mode_t &mode
  );

  /** Downgrade requested mode features not supported by the reserved output. */
  void remote_resolve_mode(
    const std::string &client_uuid,
    remote_display_topology::mode_t &mode
  );

  /** Atomically apply the coordinator's complete physical/client desktop graph. */
  bool remote_apply_composed_topology(
    const std::vector<remote_display_topology::node_t> &nodes
  );

  /** Verify that a client's exact connector has the requested mode and is capture-enumerated. */
  std::optional<std::string> remote_exact_capture_output(
    const std::string &client_uuid,
    const remote_display_topology::mode_t &mode
  );

  /** Release only this client's connector reservation after a guarded handoff. */
  bool remote_remove_owned_display(const std::string &client_uuid);
  bool release_rejected_preparation(const std::string &client_uuid, std::uint32_t session_id);

  std::optional<display_target::observation_t> observe_exact_target(const display_target::descriptor_t &target);

  /** Inspect stable ownership while constructing the Remote Monitor baseline. */
  bool is_private_output(const std::string &output_name);
  /** A reservation remains authoritative while the connector is absent during a modeset. */
  bool is_reserved_output(const std::string &output_name);
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
  bool session_sdr_reservation_current(const std::string &name);
  /** Resolve a current, enabled SDR mode on a reserved session connector. */
  std::optional<session_kwin_capture::output_t> session_sdr_output(const std::string &name);
  bool session_sdr_frame_published(const std::string &name, int fps);
#endif
  /** Identify an output backed by the managed kernel driver. */
  bool is_kernel_output(const std::string &output_name);
  std::optional<std::string> output_for_client(const std::string &client_uuid);

  /** Queue topology restoration through the session helper; true means accepted. */
  bool revert();

  /** Queue restoration and forget cached state only after successful completion. */
  bool reset_persistence();

  struct termination_result_t {
    bool topology_restored {false};
    bool virtual_displays_removed {false};
    bool physical_display_recovered {false};
  };

  /** Synchronously restore when possible and disconnect every managed kernel output, overriding owners. */
  termination_result_t terminate_all();

  /** Generation-fenced delayed restore with a lifecycle-specific diagnostic reason. */
  void schedule_revert(std::chrono::milliseconds delay, std::string reason);
  void cancel_scheduled_revert();

  /** Settle screen inhibition after fenced teardown. The caller holds the stream lifecycle gate. */
  void release_fenced_idle_screen_hold(bool capture_runtime_owned);

  /** Drain standalone restoration or cancel pending machine-host work before teardown. */
  void shutdown_restore_worker(bool drain);

  /** Runtime capability/readiness and Web UI display enumeration. */
  bool capable();
  bool ready();
  bool hdr_capable();
  /** Detect an HDR-capable private kernel connector without requiring KScreen state. */
  bool kernel_hdr_pool_available();
  bool kernel_pool_available();
  std::vector<std::string> private_output_names();
  /** Count configured outputs actually provisioned by the managed kernel pool. */
  std::size_t client_output_capacity();
  std::optional<display_device::EnumeratedDeviceList> enumerate_devices(
    display_device::DeviceEnumerationDetail detail
  );
  std::string enumerate_devices_json(display_device::DeviceEnumerationDetail detail);
}  // namespace platf::linux_private_display
