#include "third-party/moonlight-common-c/src/ControllerHaptics.h"
/**
 * @file src/stream.cpp
 * @brief Definitions for the streaming protocols.
 */

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <boost/endian/arithmetic.hpp>
#include <openssl/err.h>
#include <enet/time.h>

extern "C" {
  // clang-format off
#include <moonlight-common-c/src/Limelight-internal.h>
#include "rswrapper.h"
  // clang-format on
}

// local includes
#include "config.h"
#include "control_peer_timeout.h"
#include "crypto.h"
#include "deferred_stream_start_policy.h"
#include "display_device.h"
#include "display_helper_integration.h"
#include "globals.h"
#include "hardware_metrics_session.h"
#include "host_stats.h"
#include "haptics_gain.h"
#include "input.h"
#include "jthread.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "host_stream_control.h"
#include "platform/common.h"
#include "process.h"
#include "pyrowave_policy.h"
#include "pyrowave_bandwidth.h"
#include "pyrowave_progress.h"
#include "pyrowave_protocol.h"
#include "remote_display_topology.h"
#include "rtsp.h"
#include "rtsp_pending_policy.h"
#include "send_result_observation.h"
#include "session_history.h"
#include "steam_controller_protocol.h"
#include "stream.h"
#include "audio_transport_policy.h"
#include "stream_broadcast_runtime.h"
#include "sync.h"
#include "system_tray.h"
#include "thread_safe.h"
#include "update.h"
#include "utility.h"
#include "uuid.h"
#include "video_send.h"
#include "video_adaptive_pacing.h"
#include "video_fec_status.h"
#include "video_pacing_policy.h"
#include "webrtc_stream.h"
#ifdef _WIN32
  #include "platform/windows/frame_limiter.h"
  #include "platform/windows/display.h"
  #include "platform/windows/ipc/misc_utils.h"
  #include "platform/windows/misc.h"
  #include "platform/windows/present_timing.h"
  #include "platform/windows/virtual_display.h"
  #include "platform/windows/virtual_display_cleanup.h"
#elif defined(__linux__)
  #include "platform/linux/frame_limiter.h"
  #include "platform/linux/misc.h"
  #include "platform/linux/routed_link.h"
  #include "drm_timing_trace.h"
  #include "platform/linux/private_display.h"
  #include "platform/linux/wayland_hdr_compatibility.h"
  #include "src/platform/linux/display_backend.h"
#endif
#ifdef __APPLE__
  #include "platform/macos/virtual_display.h"
#endif

#define IDX_START_A 0
#define IDX_START_B 1
#define IDX_INVALIDATE_REF_FRAMES 2
#define IDX_LOSS_STATS 3
#define IDX_INPUT_DATA 5
#define IDX_RUMBLE_DATA 6
#define IDX_TERMINATION 7
#define IDX_PERIODIC_PING 8
#define IDX_REQUEST_IDR_FRAME 9
#define IDX_ENCRYPTED 10
#define IDX_HDR_MODE 11
#define IDX_RUMBLE_TRIGGER_DATA 12
#define IDX_SET_MOTION_EVENT 13
#define IDX_SET_RGB_LED 14
#define IDX_EXEC_SERVER_CMD 15
#define IDX_SET_CLIPBOARD 16
#define IDX_FILE_TRANSFER_NONCE_REQUEST 17
#define IDX_SET_ADAPTIVE_TRIGGERS 18
#define IDX_STEAM_HAPTIC 19
#define IDX_STEAM_SETTINGS 20

static const short packetTypes[] = {
  0x0305,  // Start A
  0x0307,  // Start B
  0x0301,  // Invalidate reference frames
  0x0201,  // Loss Stats
  0x0204,  // Frame Stats (unused)
  0x0206,  // Input data
  0x010b,  // Rumble data
  0x0109,  // Termination
  0x0200,  // Periodic Ping
  0x0302,  // IDR frame
  0x0001,  // fully encrypted
  0x010e,  // HDR mode
  0x5500,  // Rumble triggers (Sunshine protocol extension)
  0x5501,  // Set motion event (Sunshine protocol extension)
  0x5502,  // Set RGB LED (Sunshine protocol extension)
  0x3000,  // Execute Server Command (Apollo protocol extension)
  0x3001,  // Set Clipboard (Apollo protocol extension)
  0x3002,  // File transfer nonce request (Apollo protocol extension)
  0x5503,  // Set Adaptive triggers (Sunshine protocol extension)
  STEAM_HAPTIC_PACKET_TYPE,  // 0x5504: Steam Controller haptic report (Vibepollo protocol extension)
  STEAM_SETTINGS_PACKET_TYPE,  // 0x5505: Steam Controller settings write (Vibepollo protocol extension)
};

namespace asio = boost::asio;
namespace sys = boost::system;

using asio::ip::tcp;
using asio::ip::udp;

using namespace std::literals;

namespace stream {
  namespace {
    constexpr uint16_t capture_clock_request = 0x5510;
    constexpr uint16_t capture_clock_reply = 0x5511;

    uint64_t capture_clock_microseconds(std::chrono::steady_clock::time_point time = std::chrono::steady_clock::now()) {
      const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
      return micros > 0 ? static_cast<uint64_t>(micros) : 0;
    }

    std::string current_server_version() {
      std::string version = PROJECT_VERSION;
#ifdef PROJECT_VERSION_PRERELEASE
      if (std::string_view(PROJECT_VERSION_PRERELEASE).size() > 0) {
        version += ' ';
        version += PROJECT_VERSION_PRERELEASE;
      }
#endif
      return version;
    }

    template<typename T>
    void saturating_add_relaxed(std::atomic<T> &target, T delta) {
      static_assert(std::is_integral_v<T>, "saturating_add_relaxed requires integral atomics");

      auto current = target.load(std::memory_order_relaxed);
      while (true) {
        T next {};
        if constexpr (std::is_unsigned_v<T>) {
          next = current > std::numeric_limits<T>::max() - delta ? std::numeric_limits<T>::max() : static_cast<T>(current + delta);
        } else {
          if (delta > 0 && current > std::numeric_limits<T>::max() - delta) {
            next = std::numeric_limits<T>::max();
          } else if (delta < 0 && current < std::numeric_limits<T>::lowest() - delta) {
            next = std::numeric_limits<T>::lowest();
          } else {
            next = static_cast<T>(current + delta);
          }
        }

        if (target.compare_exchange_weak(current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
          return;
        }
      }
    }

    class join_deadline_t {
    public:
      join_deadline_t() {
#ifdef _WIN32
        // Start before capture. A wedged driver can prevent a newly created
        // thread from entering its function during teardown.
        try {
          backstop_ = util::jthread([timer = timer_](util::stop_token) {
            std::unique_lock lock {timer->mutex};
            timer->cv.wait(lock, [&] { return timer->state != state_e::idle; });
            if (timer->cv.wait_until(lock, timer->expires + std::chrono::seconds(2), [&] {
                  return timer->state == state_e::completed;
                })) {
              return;
            }
            timer->state = state_e::firing;
            lock.unlock();
            // The diagnostic worker may itself block logging or in DebugBreak.
            // Avoid logger, CRT and DLL shutdown locks on this last resort.
            TerminateProcess(GetCurrentProcess(), ERROR_PROCESS_ABORTED);
            std::_Exit(EXIT_FAILURE);
          });
        } catch (const std::system_error &e) {
          BOOST_LOG(error) << "Unable to create the Windows session join backstop: " << e.what();
        }
#endif
      }

      void arm(std::shared_ptr<std::atomic<const char *>> hung_stage) {
        {
          std::lock_guard lock {timer_->mutex};
          hung_stage_ = std::move(hung_stage);
          timer_->expires = std::chrono::steady_clock::now() + std::chrono::seconds(10);
          timer_->state = state_e::armed;
          timer_->cv.notify_all();
        }
        try {
          worker_ = util::jthread([this](util::stop_token) {
            run();
          });
        } catch (const std::system_error &e) {
          // Teardown must continue even when the system cannot allocate a
          // diagnostic worker; otherwise the original session threads would
          // remain joinable while this exception unwinds.
          BOOST_LOG(error) << "Unable to create the session join deadline watchdog: " << e.what();
        }
      }

      join_deadline_t(const join_deadline_t &) = delete;
      join_deadline_t &operator=(const join_deadline_t &) = delete;

      ~join_deadline_t() {
        complete();
      }

      void complete() {
        {
          std::lock_guard lock {timer_->mutex};
          if (timer_->state == state_e::armed) {
            // Cancel the diagnostic, but keep the Windows deadline active
            // through worker_.join(). DLL initialization or detach can block
            // this worker even when all the media threads have returned.
            timer_->state = state_e::joining_worker;
            timer_->cv.notify_all();
          }
        }

        // join() is always called by session cleanup, never by this worker.
        // This keeps the watchdog from outliving the stage storage or runtime.
        if (worker_.joinable()) {
          worker_.join();
        }
#ifdef _WIN32
        {
          std::lock_guard lock {timer_->mutex};
          if (timer_->state != state_e::firing) {
            timer_->state = state_e::completed;
            timer_->cv.notify_all();
          }
        }
        if (backstop_.joinable()) {
          // Joining here would introduce one last unguarded wait for Windows
          // DLL thread detach. Only the timer survives, never a session,
          // diagnostic stage, or reference to this object.
          backstop_.detach();
        }
#endif
      }

    private:
      enum class state_e {
        idle,
        armed,
        joining_worker,
        completed,
        firing,
      };

      struct timer_t {
        std::mutex mutex;
        std::condition_variable cv;
        state_e state {state_e::idle};
        std::chrono::steady_clock::time_point expires {};
      };

      void run() {
        std::unique_lock lock {timer_->mutex};
        if (timer_->cv.wait_until(lock, timer_->expires, [this] {
              return timer_->state != state_e::armed;
            })) {
          return;
        }

        // Completion and timeout are mutually exclusive under the timer lock, so a
        // successful join cannot leave a stale watchdog that traps later.
        timer_->state = state_e::firing;
        lock.unlock();
        BOOST_LOG(fatal) << "Hang detected! Session failed to terminate in 10 seconds. Stuck waiting for: "sv
                         << hung_stage_->load();
#ifdef _WIN32
        // Preserve the diagnostic before the trap when flushing is itself bounded.
        if (backstop_.joinable()) {
          logging::log_flush();
        }
#endif
        lifetime::debug_trap();
      }

      std::shared_ptr<std::atomic<const char *>> hung_stage_;
      std::shared_ptr<timer_t> timer_ = std::make_shared<timer_t>();
      util::jthread worker_;
#ifdef _WIN32
      util::jthread backstop_;
#endif
    };
  }  // namespace

  enum class socket_e : int {
    video,  ///< Video
    audio  ///< Audio
  };

  namespace session {
  }

#ifdef _WIN32
  namespace {
    std::atomic_uint64_t g_paused_display_cleanup_generation {0};

    void schedule_paused_display_cleanup(
      std::chrono::seconds timeout,
      std::string reason,
      bool enforce_display_restore,
      std::optional<std::array<std::uint8_t, 16>> virtual_display_guid_bytes = std::nullopt
    ) {
      const auto generation = g_paused_display_cleanup_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
      const auto ticket = host_stream_control::request_ticket();
      std::thread([timeout, generation, ticket, reason = std::move(reason), enforce_display_restore, virtual_display_guid_bytes]() {
        std::this_thread::sleep_for(timeout);
        host_stream_control::start_guard_t activity {ticket};
        if (!activity) return;
        session::cleanup_reservation_t cleanup_reservation;
        std::unique_lock<std::mutex> lifecycle_lock(nvhttp::stream_lifecycle_mutex());

        if (g_paused_display_cleanup_generation.load(std::memory_order_acquire) != generation) {
          return;
        }

        if (session::has_shared_runtime_owner()) {
          return;
        }

        if (proc::proc.current_app_id() <= 0) {
          return;
        }

        BOOST_LOG(info) << "Display cleanup: paused stream timeout reached; removing virtual display(s) (reason="
                        << reason << ").";
        const auto cleanup = platf::virtual_display_cleanup::run(
          "paused_session_timeout",
          enforce_display_restore,
          platf::virtual_display_cleanup::revert_order_t::remove_before_restore,
          true,
          virtual_display_guid_bytes,
          platf::virtual_display_cleanup::idle_stream_cleanup_recovery_policy()
        );
        if (cleanup.helper_revert_dispatched) {
          display_helper_integration::stop_watchdog();
        }
      }).detach();
    }
  }  // namespace
#endif

  void cancel_paused_display_cleanup() {
#ifdef _WIN32
    g_paused_display_cleanup_generation.fetch_add(1, std::memory_order_acq_rel);
    display_helper_integration::cancel_final_restore_display_removal();
#elif defined(__linux__)
    platf::linux_display::backend().cancel_scheduled_revert();
#endif
  }

#pragma pack(push, 1)

  struct video_short_frame_header_t {
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    std::uint8_t headerType;  // Always 0x01 for short headers

    // Sunshine extension
    // Frame processing latency, in 1/10 ms units
    //     zero when the frame is repeated or there is no backend implementation
    boost::endian::little_uint16_at frame_processing_latency;

    // Currently known values:
    // 1 = Normal P-frame
    // 2 = IDR-frame
    // 4 = P-frame with intra-refresh blocks
    // 5 = P-frame after reference frame invalidation
    std::uint8_t frameType;

    // Length of the final packet payload for codecs that cannot handle
    // zero padding, such as AV1 (Sunshine extension).
    boost::endian::little_uint16_at lastPayloadLen;

    // PyroWave (docs/pyrowave-protocol.md): the number of leading packets that hold
    // the sequence header and the coarsest wavelet level, which a client cannot
    // decode without. 0 when unknown and for other codecs (vibeshine extension).
    boost::endian::little_uint16_at pyrowave_critical_packets;
  };

  static_assert(
    sizeof(video_short_frame_header_t) == 8,
    "Short frame header must be 8 bytes"
  );
  static_assert(
    sizeof(video_short_frame_header_t) == pyrowave::protocol::FRAME_HEADER_BYTES,
    "PyroWave record alignment assumes the 8-byte short frame header"
  );

  struct video_packet_raw_t {
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    RTP_PACKET rtp;
    char reserved[4];

    NV_VIDEO_PACKET packet;
  };

  // Each shard carries packetSize + MAX_RTP_HEADER_SIZE - sizeof(video_packet_raw_t)
  // video payload bytes; PyroWave aligns its records to exactly that size.
  static_assert(
    sizeof(video_packet_raw_t) - MAX_RTP_HEADER_SIZE == pyrowave::protocol::SHARD_OVERHEAD_BYTES,
    "PyroWave record alignment assumes 16 bytes of per-shard overhead"
  );

  struct video_packet_enc_prefix_t {
    std::uint8_t iv[12];  // 12-byte IV is ideal for AES-GCM
    std::uint32_t frameNumber;
    std::uint8_t tag[16];
  };

  static_assert(
    MAX_RTP_HEADER_SIZE + 38 + 40 + 8 + sizeof(video_packet_enc_prefix_t) == pyrowave::policy::MAX_PACKET_WIRE_OVERHEAD_BYTES,
    "PyroWave wire budget must reserve the sender's maximum packet overhead"
  );

  struct audio_packet_t {
    RTP_PACKET rtp;
  };

  struct control_header_v2 {
    std::uint16_t type;
    std::uint16_t payloadLength;

    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }
  };

  struct control_terminate_t {
    control_header_v2 header;

    std::uint32_t ec;
  };

  struct control_rumble_t {
    control_header_v2 header;

    std::uint32_t useless;

    std::uint16_t id;
    std::uint16_t lowfreq;
    std::uint16_t highfreq;
  };

  struct control_rumble_triggers_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint16_t left;
    std::uint16_t right;
  };

  struct control_set_motion_event_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint16_t reportrate;
    std::uint8_t type;
  };

  struct control_set_rgb_led_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
  };

  struct control_adaptive_triggers_t {
    control_header_v2 header;

    std::uint16_t id;
    /**
     * 0x04 - Right trigger
     * 0x08 - Left trigger
     */
    std::uint8_t event_flags;
    std::uint8_t type_left;
    std::uint8_t type_right;
    std::uint8_t left[DS_EFFECT_PAYLOAD_SIZE];
    std::uint8_t right[DS_EFFECT_PAYLOAD_SIZE];
  };

  /**
   * A Steam Controller (2026) haptic output report for a client with the real pads
   * (LI_CCAP_STEAM_HAPTIC): `report` holds it as the host wrote it, id first, `length` bytes.
   */
  struct control_steam_haptic_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint8_t length;
    std::uint8_t report[STEAM_HAPTIC_REPORT_MAX];
  };

  /**
   * A Steam Controller (2026) settings write for a client that drives the real controller
   * (LI_CCAP_STEAM_SETTINGS): `command` 0x87 with `count` (id, lo, hi) triples, or 0x8E with none.
   * Fixed size; the client reads the whole triple array and trusts `count`.
   */
  struct control_steam_settings_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint8_t command;
    std::uint8_t count;
    std::uint8_t triples[STEAM_SETTINGS_PAYLOAD_SIZE];
  };

  struct control_hdr_mode_t {
    control_header_v2 header;

    std::uint8_t enabled;

    // Sunshine protocol extension
    SS_HDR_METADATA metadata;
  };

  typedef struct control_encrypted_t {
    std::uint16_t encryptedHeaderType;  // Always LE 0x0001
    std::uint16_t length;  // sizeof(seq) + 16 byte tag + secondary header and data

    // seq is accepted as an arbitrary value in Moonlight
    std::uint32_t seq;  // Monotonically increasing sequence number (used as IV for AES-GCM)

    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    // encrypted control_header_v2 and payload data follow
  } *control_encrypted_p;

  struct audio_fec_packet_t {
    RTP_PACKET rtp;
    AUDIO_FEC_HEADER fecHeader;
  };

#pragma pack(pop)

  using av_session_id_t = std::variant<asio::ip::address, std::string>;  // IP address or SS-Ping-Payload from RTSP handshake
  using message_queue_t = std::shared_ptr<safe::queue_t<std::pair<udp::endpoint, std::string>>>;
  using message_queue_queue_t = std::shared_ptr<safe::queue_t<std::tuple<socket_e, av_session_id_t, message_queue_t>>>;

  static inline void while_starting_do_nothing(std::atomic<session::state_e> &state) {
    while (state.load(std::memory_order_acquire) == session::state_e::STARTING) {
      std::this_thread::sleep_for(1ms);
    }
  }

  class control_server_t {
  public:
    int bind(net::af_e address_family, std::uint16_t port) {
      _host = net::host_create(address_family, _addr, port);

      return !(bool) _host;
    }

    // Get session associated with address.
    // If none are found, try to find a session not yet claimed. (It will be marked by a port of value 0
    // If none of those are found, return nullptr
    session_t *get_session(const net::peer_t peer, uint32_t connect_data);

    // Circular dependency:
    //   iterate refers to session
    //   session refers to broadcast_ctx_t
    //   broadcast_ctx_t refers to control_server_t
    // Therefore, iterate is implemented further down the source file
    void iterate(std::chrono::milliseconds timeout);

    /**
     * @brief Call the handler for a given control stream message.
     * @param type The message type.
     * @param session The session the message was received on.
     * @param payload The payload of the message.
     * @param reinjected `true` if this message is being reprocessed after decryption.
     */
    void call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected);

    void map(uint16_t type, std::function<void(session_t *, const std::string_view &)> cb) {
      _map_type_cb.emplace(type, std::move(cb));
    }

    int send(const std::string_view &payload, net::peer_t peer, bool haptics = false, bool unreliable = false) {
      const auto flags = haptics ? 0 : (unreliable ? ENET_PACKET_FLAG_UNSEQUENCED : ENET_PACKET_FLAG_RELIABLE);
      auto packet = enet_packet_create(payload.data(), payload.size(), flags);
      if (!packet) return -1;
      if (enet_peer_send(peer, haptics ? ML_HAPTICS_CHANNEL : 0, packet)) {
        enet_packet_destroy(packet);

        return -1;
      }

      return 0;
    }

    void flush() {
      enet_host_flush(_host.get());
    }

    // Callbacks
    std::unordered_map<std::uint16_t, std::function<void(session_t *, const std::string_view &)>> _map_type_cb;

    // All active sessions (including those still waiting for a peer to connect)
    sync_util::sync_t<std::vector<session_t *>> _sessions;

    // ENet peer to session mapping for sessions with a peer connected
    sync_util::sync_t<std::map<net::peer_t, session_t *>> _peer_to_session;

    ENetAddress _addr;
    net::host_t _host;
  };

  struct broadcast_ctx_t {
    message_queue_queue_t message_queue_queue;

    // Raw datagram counters for the video/audio sockets. Used to distinguish
    // "no UDP reached us at all" (blocked by firewall/VPN filter driver) from
    // "UDP arrived but didn't match a session" when waiting for pings.
    std::atomic<std::uint64_t> video_recv_count {0};
    std::atomic<std::uint64_t> audio_recv_count {0};

    std::thread recv_thread;
    std::thread video_thread;
    std::thread audio_thread;
    std::thread control_thread;

    asio::io_context io_context;

    udp::socket video_sock {io_context};
    udp::socket audio_sock {io_context};

    control_server_t control_server;
  };

  // Each queued audio packet keeps its channel alive, never the session.
  // A separate lock lets audio continue while the video sender is stalled.
  struct audio_channel_t {
    std::mutex mutex;
    session_t *session = nullptr;
  };

  enum class stop_reason_e {
    none,
    abrupt,
    graceful,
    app_exited,
  };

  struct session_t {
    std::shared_ptr<void> display_power_guard;
    std::shared_ptr<void> audio_context_guard;
    std::shared_ptr<void> normal_display_capture;
    std::optional<display_target::descriptor_t> exact_monitor_target;
    std::shared_ptr<void> exact_target_hold;
    config_t config;
    int stream_fps = 0;
    int stream_fps_scaled = 0;
    std::uint32_t client_display_refresh_millihz = 0;
    std::atomic_bool tracked_game_exited {false};
    bool secondary_game_client = false;
    remote_session::role_e remote_role {remote_session::role_e::game};
    std::uint64_t remote_role_generation {};
    std::string monitor_profile_uuid;
    bool input_only {};
    bool audio_disabled {};
    std::atomic_bool client_disconnected {false};

    safe::mail_t mail;

    std::shared_ptr<input::input_t> input;

#ifdef __APPLE__
    std::shared_ptr<void> macos_virtual_display;  ///< Keeps this stream's virtual display alive.
#endif

    std::thread audioThread;
    std::thread videoThread;
    std::shared_ptr<join_deadline_t> join_deadline = std::make_shared<join_deadline_t>();

    std::chrono::steady_clock::time_point pingTimeout;

    safe::shared_t<broadcast_ctx_t>::ptr_t broadcast_ref;

    boost::asio::ip::address localAddress;

    struct {
      std::string ping_payload;

      std::uint32_t lowseq;
#if defined(_WIN32) || defined(__linux__)
      // The UDP sender owns this unwrapped clock for the lifetime of the session.
      std::optional<std::int64_t> last_sent_rtp_tick;
#endif
      udp::endpoint peer;
      // Send failure reporting is owned by the video broadcast thread.
      std::chrono::steady_clock::time_point next_send_failure_log {std::chrono::steady_clock::time_point::min()};
      std::uint64_t failed_video_frames_since_log {0};
      std::shared_ptr<pyrowave::progress_t> progress;
#ifdef _WIN32
      // Owned by the video broadcast thread.
      video_send_fallback_t send_fallback;
#endif

      std::optional<crypto::cipher::gcm_t> cipher;
      std::uint64_t gcm_iv_counter;

      safe::mail_raw_t::event_t<bool> idr_events;
      safe::mail_raw_t::event_t<std::pair<int64_t, int64_t>> invalidate_ref_frames_events;
      safe::mail_raw_t::event_t<int> bitrate_events;
      int bitrate_limit_kbps = video::policy::MAX_ENCODER_BITRATE_KBPS;
      // HTTP bitrate control is concurrent with the UDP sender.
      std::atomic<int> pacing_bitrate_kbps {0};

      // Experimental loss-responsive spacing (host_adaptive_pacing, ordinary video
      // only). The control thread feeds pings, FEC reports and ticks; the sender
      // asks for the rate once per frame. The mutex is held only for those short
      // calls, never across a send or a pacing sleep.
      bool adaptive_pacing_enabled {false};
      std::mutex adaptive_pacing_mutex;
      pacing::adaptive_pacing_t adaptive_pacing;
      // Control thread only: validates and de-duplicates client FEC block reports.
      pacing::fec_report_tracker_t fec_reports;

      std::unique_ptr<platf::deinit_t> qos;
    } video;

    struct {
      crypto::cipher::cbc_t cipher;
      std::string ping_payload;

      std::uint16_t sequenceNumber;
      // avRiKeyId == util::endian::big(First (sizeof(avRiKeyId)) bytes of launch_session->iv)
      std::uint32_t avRiKeyId;
      std::uint32_t timestamp;
      udp::endpoint peer;

      util::buffer_t<char> shards;
      util::buffer_t<uint8_t *> shards_p;

      audio_fec_packet_t fec_packet;
      std::shared_ptr<audio_channel_t> channel;
      std::unique_ptr<platf::deinit_t> qos;
    } audio;

    struct {
      crypto::cipher::gcm_t cipher;
      crypto::aes_t legacy_input_enc_iv;  // Only used when the client doesn't support full control stream encryption
      crypto::aes_t incoming_iv;
      crypto::aes_t outgoing_iv;

      std::uint32_t connect_data;  // Used for new clients with ML_FF_SESSION_ID_V1
      std::string expected_peer_address;  // Only used for legacy clients without ML_FF_SESSION_ID_V1

      // Control socket datagram count at session start, used to tell whether any
      // UDP reached the control port when the peer never connects.
      std::uint32_t enet_recv_baseline;

      net::peer_t peer;
      std::uint32_t seq;
      std::optional<std::chrono::steady_clock::time_point> app_exit_deadline;

      platf::feedback_queue_t feedback_queue;
      std::array<haptics_gain_t, platf::MAX_GAMEPADS> haptics_gains;
      std::atomic_bool pcm_negotiation_warning_logged {false};
      std::array<std::atomic_bool, platf::MAX_GAMEPADS> pcm_send_success_logged {};
      std::array<std::atomic_bool, platf::MAX_GAMEPADS> pcm_send_failure_logged {};
      std::array<std::atomic_bool, platf::MAX_GAMEPADS> vigem_rumble_send_success_logged {};
      std::array<std::atomic_bool, platf::MAX_GAMEPADS> vigem_rumble_send_failure_logged {};
      safe::mail_raw_t::event_t<video::hdr_info_t> hdr_queue;
    } control;

    std::uint32_t launch_session_id;
    std::mutex metadata_mutex;
    std::string device_name;
    std::string history_device_name;
    std::string device_uuid;
    // Per-stream identifier used by the session_history subsystem. Distinct
    // from device_uuid so that consecutive streams from the same Moonlight
    // client produce separate history rows.
    std::string history_uuid;
    std::string stream_gpu_model;
    crypto::PERM permission;

    std::list<crypto::command_entry_t> do_cmds;
    std::list<crypto::command_entry_t> undo_cmds;

    safe::mail_raw_t::event_t<bool> shutdown_event;
    safe::signal_t controlEnd;

    std::atomic<session::state_e> state;
    std::atomic<stop_reason_e> stop_reason {stop_reason_e::none};

    // Real-time performance counters (updated by broadcast/control threads)
    struct {
      std::atomic<std::uint64_t> frames_sent {0};
      std::atomic<std::uint64_t> packets_sent {0};
      std::atomic<std::uint64_t> bytes_sent {0};
      std::atomic<std::uint32_t> idr_requests {0};
      std::atomic<std::uint32_t> invalidate_ref_count {0};
      std::atomic<std::int64_t> client_reported_losses {0};
      std::atomic<std::uint16_t> last_encode_latency_us10 {0};  // in 1/10 ms units
      std::atomic<std::int64_t> last_frame_index {0};
      /// Index of the newest frame whose send began, or -1 before the first one.
      /// Written only with host_adaptive_pacing, which fences client reports on it.
      std::atomic<std::int64_t> wire_frame_index {-1};
      /// Frames abandoned by a socket send failure; adaptive pacing treats a rise as loss.
      std::atomic<std::uint64_t> video_send_failures {0};
      std::chrono::steady_clock::time_point start_time {std::chrono::steady_clock::now()};
    } stats;

#if defined(_WIN32) || defined(__linux__)
    struct {
      bool active = false;
      std::array<std::uint8_t, 16> guid_bytes {};
    } virtual_display;
#endif
  };

  /**
   * First part of cipher must be struct of type control_encrypted_t
   *
   * returns empty string_view on failure
   * returns string_view pointing to payload data
   */
  template<std::size_t max_payload_size>
  static inline std::string_view encode_control(session_t *session, const std::string_view &plaintext, std::array<std::uint8_t, max_payload_size> &tagged_cipher) {
    static_assert(
      max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size),
      "max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size)"
    );

    if (session->config.controlProtocolType != 13) {
      return plaintext;
    }

    auto seq = session->control.seq++;

    auto &iv = session->control.outgoing_iv;
    if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'CH' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 control stream messages
      // to be sent to each client before the IV repeats.
      iv.resize(12);
      std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
      iv[10] = 'H';  // Host originated
      iv[11] = 'C';  // Control stream
    } else {
      // Nvidia's old style encryption uses a 16-byte IV
      iv.resize(16);

      iv[0] = (std::uint8_t) seq;
    }

    auto packet = (control_encrypted_p) tagged_cipher.data();

    auto bytes = session->control.cipher.encrypt(plaintext, packet->payload(), &iv);
    if (bytes <= 0) {
      BOOST_LOG(error) << "Couldn't encrypt control data"sv;
      return {};
    }

    std::uint16_t packet_length = bytes + crypto::cipher::tag_size + sizeof(control_encrypted_t::seq);

    packet->encryptedHeaderType = util::endian::little(0x0001);
    packet->length = util::endian::little(packet_length);
    packet->seq = util::endian::little(seq);

    return std::string_view {(char *) tagged_cipher.data(), packet_length + sizeof(control_encrypted_t) - sizeof(control_encrypted_t::seq)};
  }

  int start_broadcast(broadcast_ctx_t &ctx);
  void end_broadcast(broadcast_ctx_t &ctx);

  static auto broadcast = safe::make_shared<broadcast_ctx_t>(start_broadcast, end_broadcast);

  static video_pacing_reservation_t pacing_reservation_for_config(const config_t &config, int bitrate_override = 0) {
    if (config::stream.pacing_max_bitrate_kbps == 0 || config.monitor.input_only) {
      return {true, 0, 0};
    }
    if (config.packetsize <= int(sizeof(video_packet_raw_t) - MAX_RTP_HEADER_SIZE)) {
      return {};
    }
    const bool pyro = config.monitor.videoFormat == pyrowave::protocol::BITSTREAM_FORMAT;
    const auto block = std::size_t(config.packetsize) + MAX_RTP_HEADER_SIZE;
    const auto prefix = (config.encryptionFlagsEnabled & SS_ENC_VIDEO) ? sizeof(video_packet_enc_prefix_t) : 0;
    const auto fps = std::max({std::int64_t(config.monitor.framerate),
                              (std::int64_t(config.monitor.encodingFramerate) + 999) / 1000,
                              (std::int64_t(config.monitor.framerateX100) + 99) / 100});
    return video_pacing_reservation(config::stream.pacing_max_bitrate_kbps, {
      bitrate_override > 0 ? bitrate_override : config.monitor.bitrate,
      fps <= 4000 ? int(fps) : 4001,
      block - sizeof(video_packet_raw_t), block + prefix,
      pyrowave::protocol::frame_header_bytes(config.capture_timing),
      pyro ? std::max(config::stream.pyrowave_critical_fec_percentage, pyrowave::policy::MAX_DETAIL_FEC_PERCENTAGE) : config::stream.fec_percentage,
      std::max(config.minRequiredFecPackets, pyro ? 2 : 0), pyro,
    });
  }

  // Caller holds _sessions. Reserve all published sessions, including a start
  // whose state has not reached RUNNING yet, before publishing another owner or
  // changing any bitrate. The video pacer/debt is shared by these sessions.
  static bool pacing_admits_locked(control_server_t &server, const config_t *starting = nullptr,
                                   const std::string *client_uuid = nullptr, int bitrate_override = 0) {
    if (config::stream.pacing_max_bitrate_kbps == 0) {
      return true;
    }
    std::uint64_t used = 0;
    auto reserve = [&](const config_t &config, int bitrate) {
      const auto reservation = pacing_reservation_for_config(config, bitrate);
      if (!reserve_video_pacing_capacity(used, reservation)) {
        BOOST_LOG(warning) << "Rejecting video demand that cannot fit pacing_max_bitrate_kbps="sv
                           << config::stream.pacing_max_bitrate_kbps << "; packets/s="sv << reservation.packets_per_second
                           << ", reserved send ns/s="sv << used << ", requested send ns/s="sv << reservation.send_ns_per_second;
        return false;
      }
      return true;
    };
    for (const auto *session : *server._sessions) {
      if (!session) {
        continue;
      }
      const bool replacing = client_uuid && session->video.bitrate_events &&
                             (client_uuid->empty() || session->device_uuid == *client_uuid);
      if (!reserve(session->config, replacing ? bitrate_override : 0)) {
        return false;
      }
    }
    return !starting || reserve(*starting, 0);
  }

  static broadcast_runtime::controls_t<broadcast_ctx_t> broadcast_controls {
    broadcast,
    [](broadcast_ctx_t &ctx, const broadcast_runtime::session_action_t &action) {
      auto lg = ctx.control_server._sessions.lock();
      std::vector<broadcast_runtime::session_control_t> sessions;
      sessions.reserve(ctx.control_server._sessions->size());
      for (auto *session : *ctx.control_server._sessions) {
        if (session) {
          sessions.push_back({session->device_uuid, session->config.monitor.bitrate, session->config.monitor.client_requested_bitrate,
                              session->video.pacing_bitrate_kbps, session->video.idr_events, session->video.bitrate_events,
                              session->video.bitrate_limit_kbps});
        }
      }
      return action(sessions);
    },
    [](broadcast_ctx_t &ctx, const std::string &client_uuid, int bitrate_kbps) {
      return pacing_admits_locked(ctx.control_server, nullptr, &client_uuid, bitrate_kbps);
    }
  };

  void request_idr_for_all_sessions() {
    broadcast_controls.request_idr_for_all_sessions();
  }

  bitrate_update_t set_bitrate_for_sessions(const std::string &client_uuid, int bitrate_kbps) {
    return broadcast_controls.set_bitrate_for_sessions(client_uuid, bitrate_kbps);
  }

  static const char *state_name(session::state_e st) {
    switch (st) {
      case session::state_e::STOPPED: return "stopped";
      case session::state_e::STOPPING: return "stopping";
      case session::state_e::STARTING: return "starting";
      case session::state_e::RUNNING: return "running";
      default: return "unknown";
    }
  }

  std::vector<session_info_t> get_all_session_info() {
    std::vector<session_info_t> result;
    auto now = std::chrono::steady_clock::now();
    auto sessions = rtsp_stream::get_sessions_snapshot();
    result.reserve(sessions.size());
    for (auto &session : sessions) {
      if (!session) continue;

      session_info_t info;
      {
        std::lock_guard lg {session->metadata_mutex};
        info.uuid = session->history_uuid;
        info.device_name = !session->history_device_name.empty() ? session->history_device_name : session->device_name;
        info.stream_gpu_model = session->stream_gpu_model;
      }
      info.width = session->config.monitor.width;
      info.height = session->config.monitor.height;
      info.fps = session->stream_fps;
      info.encoder_bitrate_kbps = session->config.monitor.bitrate;
      info.requested_bitrate_kbps = session->config.monitor.client_requested_bitrate
                                      ? session->config.monitor.client_requested_bitrate
                                      : session->config.monitor.bitrate;
      info.video_format = session->config.monitor.videoFormat;
      info.dynamic_range = session->config.monitor.dynamicRange;
      info.hdr = session->config.monitor.dynamicRange != 0 &&
                 !session->config.monitor.prefer_sdr_10bit &&
                 !session->config.monitor.force_sdr;
      info.yuv444 = session->config.monitor.chromaSamplingType != 0;
      info.audio_channels = session->audio_disabled ? 0 : session->config.audio.channels;
      info.state = state_name(session->state.load(std::memory_order_relaxed));

      // Real-time performance counters
      info.frames_sent = session->stats.frames_sent.load(std::memory_order_relaxed);
      info.packets_sent = session->stats.packets_sent.load(std::memory_order_relaxed);
      info.bytes_sent = session->stats.bytes_sent.load(std::memory_order_relaxed);
      info.idr_requests = session->stats.idr_requests.load(std::memory_order_relaxed);
      info.invalidate_ref_count = session->stats.invalidate_ref_count.load(std::memory_order_relaxed);
      info.client_reported_losses = session->stats.client_reported_losses.load(std::memory_order_relaxed);
      info.encode_latency_ms = session->stats.last_encode_latency_us10.load(std::memory_order_relaxed) / 10.0;
      info.last_frame_index = session->stats.last_frame_index.load(std::memory_order_relaxed);
      info.uptime_seconds = std::chrono::duration<double>(now - session->stats.start_time).count();

      result.push_back(std::move(info));
    }
    return result;
  }

#ifdef _WIN32
  struct deferred_stream_start_t {
    std::optional<framegen::stream_start_policy_t> policy;
  };

  std::mutex &deferred_stream_start_mutex() {
    static std::mutex m;
    return m;
  }

  std::optional<deferred_stream_start_t> &deferred_stream_start_state() {
    static std::optional<deferred_stream_start_t> state;
    return state;
  }

  bool user_session_ready() {
    HANDLE user_token = platf::dxgi::retrieve_users_token(false);
    if (!user_token) {
      return false;
    }
    CloseHandle(user_token);
    return true;
  }

  bool rtsp_stream_start_actions_still_needed() {
    return session::running_sessions.load(std::memory_order_acquire) != 0;
  }

  void defer_stream_start_actions(deferred_stream_start_t deferred) {
    std::lock_guard<std::mutex> lock(deferred_stream_start_mutex());
    deferred_stream_start_state() = std::move(deferred);
  }

  void clear_deferred_stream_start_actions() {
    std::lock_guard<std::mutex> lock(deferred_stream_start_mutex());
    deferred_stream_start_state().reset();
  }

  bool apply_deferred_stream_start_actions_if_ready() {
    {
      // The control-broadcast thread polls this every iteration at critical priority.
      // Check the cheap flag before any syscall or the process-wide lifecycle gate so a
      // long-running launch/teardown holding that gate cannot stall client input feedback.
      // The authoritative re-check below still runs under the gate.
      std::lock_guard<std::mutex> lock(deferred_stream_start_mutex());
      if (!deferred_stream_start_state()) {
        return false;
      }
    }

    if (!user_session_ready()) {
      return false;
    }

    return deferred_start::try_apply_with_lifecycle_gate(
      nvhttp::stream_lifecycle_mutex(),
      [&]() {
        std::optional<deferred_stream_start_t> deferred;
        {
          std::lock_guard<std::mutex> lock(deferred_stream_start_mutex());
          if (!deferred_stream_start_state()) {
            return false;
          }
          deferred = std::move(deferred_stream_start_state());
          deferred_stream_start_state().reset();
        }

        if (!rtsp_stream_start_actions_still_needed()) {
          BOOST_LOG(debug) << "Stream-start actions skipped because no active RTSP stream remains.";
          return false;
        }

        BOOST_LOG(info) << "Stream-start actions applied after user session became available.";
        if (deferred->policy) {
          platf::frame_limiter_streaming_start(
            platf::frame_limiter_owner::rtsp,
            *deferred->policy
          );
        }
        session::start_shared_platform_if_needed();
        return true;
      }
    );
  }
#endif

  session_t *control_server_t::get_session(const net::peer_t peer, uint32_t connect_data) {
    {
      // Fast path - look up existing session by peer
      auto lg = _peer_to_session.lock();
      auto it = _peer_to_session->find(peer);
      if (it != _peer_to_session->end()) {
        return it->second;
      }
    }

    // Slow path - process new session
    TUPLE_2D(peer_port, peer_addr, platf::from_sockaddr_ex((sockaddr *) &peer->address.address));
    session_t *matched_session = nullptr;
    uint32_t matched_launch_session_id = 0;
    {
      auto lg = _sessions.lock();
      for (auto pos = std::begin(*_sessions); pos != std::end(*_sessions); ++pos) {
        auto session_p = *pos;

        // Skip sessions that are already established
        if (session_p->control.peer) {
          continue;
        }

        // Identify the connection by the unique connect data if the client supports it.
        // Only fall back to IP address matching for clients without session ID support.
        if (session_p->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) {
          if (session_p->control.connect_data != connect_data) {
            continue;
          } else {
            BOOST_LOG(debug) << "Initialized new control stream session by connect data match [v2]"sv;
          }
        } else {
          if (session_p->control.expected_peer_address != peer_addr) {
            continue;
          } else {
            BOOST_LOG(debug) << "Initialized new control stream session by IP address match [v1]"sv;
          }
        }

        session_p->control.peer = peer;

        // Use the local address from the control connection as the source address
        // for other communications to the client. This is necessary to ensure
        // proper routing on multi-homed hosts.
        auto local_address = platf::from_sockaddr((sockaddr *) &peer->localAddress.address);
        try {
          session_p->localAddress = boost::asio::ip::make_address(local_address);
        } catch (const boost::system::system_error &e) {
          BOOST_LOG(error) << "boost::system::system_error in address parsing: " << e.what() << " (code: " << e.code() << ")"sv;
          throw;
        }

        BOOST_LOG(debug) << "Control local address ["sv << local_address << ']';
        BOOST_LOG(debug) << "Control peer address ["sv << peer_addr << ':' << peer_port << ']';

        // Bind the peer and publish the lookup while _sessions keeps this raw
        // session pointer alive. RTSP launch-state cleanup takes the lifecycle
        // gate, so defer it until after releasing _sessions to preserve the
        // lifecycle -> control-session lock order used by session startup.
        auto ptslg = _peer_to_session.lock();
        _peer_to_session->emplace(peer, session_p);
        matched_session = session_p;
        matched_launch_session_id = session_p->launch_session_id;
        break;
      }
    }

    if (!matched_session) {
      return nullptr;
    }

    // Remove the attached launch from pending decisions before servicing
    // more events. Only resource cleanup waits for the lifecycle gate.
    rtsp_stream::launch_session_clear(matched_launch_session_id);
    return matched_session;
  }

  /**
   * @brief Call the handler for a given control stream message.
   * @param type The message type.
   * @param session The session the message was received on.
   * @param payload The payload of the message.
   * @param reinjected `true` if this message is being reprocessed after decryption.
   */
  void control_server_t::call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected) {
    // If we are using the encrypted control stream protocol, drop any messages that come off the wire unencrypted
    if (session->config.controlProtocolType == 13 && !reinjected && type != packetTypes[IDX_ENCRYPTED]) {
      BOOST_LOG(error) << "Dropping unencrypted message on encrypted control stream: "sv << util::hex(type).to_string_view();
      return;
    }

    auto cb = _map_type_cb.find(type);
    if (cb == std::end(_map_type_cb)) {
      BOOST_LOG(debug)
        << "type [Unknown] { "sv << util::hex(type).to_string_view() << " }"sv << std::endl
        << "---data---"sv << std::endl
        << util::hex_vec(payload) << std::endl
        << "---end data---"sv;
    } else {
      cb->second(session, payload);
    }
  }

  void control_server_t::iterate(std::chrono::milliseconds timeout) {
    ENetEvent event;
    auto res = enet_host_service(_host.get(), &event, (enet_uint32) timeout.count());

    if (res > 0) {
      auto session = get_session(event.peer, event.data);
      if (!session) {
        BOOST_LOG(warning) << "Rejected connection from ["sv << platf::from_sockaddr((sockaddr *) &event.peer->address.address) << "]: it's not properly set up"sv;
        enet_peer_disconnect_now(event.peer, 0);

        return;
      }

      session->pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      switch (event.type) {
        case ENET_EVENT_TYPE_RECEIVE:
          {
            net::packet_t packet {event.packet};
            if (session->state.load(std::memory_order_acquire) == session::state_e::STOPPING) {
              break;
            }

            std::string_view packet_bytes {
              reinterpret_cast<const char *>(packet->data),
              packet->dataLength
            };
            const auto decoded = decode_control_packet(packet_bytes);
            if (!decoded) {
              BOOST_LOG(warning) << "Ignoring runt control packet (" << packet->dataLength << " bytes)";
              break;
            }

            call(decoded->type, session, decoded->payload, false);
          }
          break;
        case ENET_EVENT_TYPE_CONNECT:
          BOOST_LOG(info) << "CLIENT CONNECTED"sv;
          // Match the contributor's opt-in retry window for each accepted peer.
          // The separate ping deadline and explicit stop path retain ownership.
          static_assert(config::max_control_peer_timeout.count() < ENET_TIME_OVERFLOW);
          if (const auto timeout = config::get_control_peer_timeout(); timeout.count() > 0) {
            const auto timeout_ms = static_cast<enet_uint32>(timeout.count());
            enet_peer_timeout(event.peer, ENET_PEER_TIMEOUT_LIMIT, timeout_ms, timeout_ms);
            BOOST_LOG(info) << "Control peer timeout set to "sv << timeout_ms << " ms"sv;
          }
          break;
        case ENET_EVENT_TYPE_DISCONNECT:
          BOOST_LOG(info) << "CLIENT DISCONNECTED"sv;
          session->client_disconnected.store(true, std::memory_order_release);
          // No more clients to send video data to ^_^
          if (session->state == session::state_e::RUNNING) {
            session::stop(*session);
          }
          break;
        case ENET_EVENT_TYPE_NONE:
          break;
      }
    }
  }

  namespace fec {
    using rs_t = util::safe_ptr<reed_solomon, [](reed_solomon *rs) {
      reed_solomon_release(rs);
    }>;

    struct fec_t {
      size_t data_shards;
      size_t nr_shards;
      size_t percentage;

      size_t blocksize;
      size_t prefixsize;
      util::buffer_t<char> shards;
      util::buffer_t<char> headers;
      util::buffer_t<uint8_t *> shards_p;

      std::vector<platf::buffer_descriptor_t> payload_buffers;

      char *data(size_t el) {
        return (char *) shards_p[el];
      }

      char *prefix(size_t el) {
        return prefixsize ? &headers[el * prefixsize] : nullptr;
      }

      size_t size() const {
        return nr_shards;
      }
    };

    static fec_t encode(const std::string_view &payload, size_t blocksize, size_t fecpercentage, size_t minparityshards, size_t prefixsize) {
      auto payload_size = payload.size();

      auto pad = payload_size % blocksize != 0;

      auto aligned_data_shards = payload_size / blocksize;
      auto data_shards = aligned_data_shards + (pad ? 1 : 0);
      auto parity_shards = (data_shards * fecpercentage + 99) / 100;

      // increase the FEC percentage for this frame if the parity shard minimum is not met
      if (parity_shards < minparityshards && fecpercentage != 0) {
        parity_shards = minparityshards;
        fecpercentage = (100 * parity_shards) / data_shards;

        BOOST_LOG(verbose) << "Increasing FEC percentage to "sv << fecpercentage << " to meet parity shard minimum"sv << std::endl;
      }

      auto nr_shards = data_shards + parity_shards;

      // If we need to store a zero-padded data shard, allocate that first to
      // to keep the shards in order and reduce buffer fragmentation
      auto parity_shard_offset = pad ? 1 : 0;
      util::buffer_t<char> shards {(parity_shard_offset + parity_shards) * blocksize};
      util::buffer_t<uint8_t *> shards_p {nr_shards};
      std::vector<platf::buffer_descriptor_t> payload_buffers;
      payload_buffers.reserve(2);

      // Point into the payload buffer for all except the final padded data shard
      auto next = std::begin(payload);
      for (auto x = 0; x < aligned_data_shards; ++x) {
        shards_p[x] = (uint8_t *) next;
        next += blocksize;
      }
      payload_buffers.emplace_back(std::begin(payload), aligned_data_shards * blocksize);

      // If the last data shard needs to be zero-padded, we must use the shards buffer
      if (pad) {
        shards_p[aligned_data_shards] = (uint8_t *) &shards[0];

        // GCC doesn't figure out that std::copy_n() can be replaced with memcpy() here
        // and ends up compiling a horribly slow element-by-element copy loop, so we
        // help it by using memcpy()/memset() directly.
        auto copy_len = std::min<size_t>(blocksize, std::end(payload) - next);
        std::memcpy(shards_p[aligned_data_shards], next, copy_len);
        if (copy_len < blocksize) {
          // Zero any additional space after the end of the payload
          std::memset(shards_p[aligned_data_shards] + copy_len, 0, blocksize - copy_len);
        }
      }

      // Add a payload buffer describing the shard buffer
      payload_buffers.emplace_back(std::begin(shards), shards.size());

      if (fecpercentage != 0) {
        // Point into our allocated buffer for the parity shards
        for (auto x = 0; x < parity_shards; ++x) {
          shards_p[data_shards + x] = (uint8_t *) &shards[(parity_shard_offset + x) * blocksize];
        }

        // packets = parity_shards + data_shards
        rs_t rs {reed_solomon_new((int) data_shards, (int) parity_shards)};

        reed_solomon_encode(rs.get(), shards_p.begin(), (int) nr_shards, (int) blocksize);
      }

      return {
        data_shards,
        nr_shards,
        fecpercentage,
        blocksize,
        prefixsize,
        std::move(shards),
        util::buffer_t<char> {nr_shards * prefixsize},
        std::move(shards_p),
        std::move(payload_buffers),
      };
    }
  }  // namespace fec

  /**
   * @brief Combines two buffers and inserts new buffers at each slice boundary of the result.
   * @param insert_size The number of bytes to insert.
   * @param slice_size The number of bytes between insertions.
   * @param data1 The first data buffer.
   * @param data2 The second data buffer.
   */
  std::vector<uint8_t> replace(const std::string_view &original, const std::string_view &old, const std::string_view &_new) {
    std::vector<uint8_t> replaced;
    replaced.reserve(original.size() + _new.size() - old.size());

    auto begin = std::begin(original);
    auto end = std::end(original);
    auto next = std::search(begin, end, std::begin(old), std::end(old));

    std::copy(begin, next, std::back_inserter(replaced));
    if (next != end) {
      std::copy(std::begin(_new), std::end(_new), std::back_inserter(replaced));
      std::copy(next + old.size(), end, std::back_inserter(replaced));
    }

    return replaced;
  }

  /**
   * @brief Pass gamepad feedback data back to the client.
   * @param session The session object.
   * @param msg The message to pass.
   * @return 0 on success.
   */
  int send_feedback_msg(session_t *session, platf::gamepad_feedback_msg_t &msg) {
    if (!session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send gamepad feedback data, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    std::string payload;
    if (msg.type == platf::gamepad_feedback_e::speaker_pcm) {
      const auto plaintext = controller_speaker_pcm::encode(session->config.mlFeatureFlags, session->config.controlProtocolType, msg.id, msg.data.speaker, msg.speaker_epoch);
      if (!plaintext) {
        return 0;
      }
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(controller_speaker_pcm::payload_size + 4) + crypto::cipher::tag_size> encrypted_payload;
      payload = encode_control(session, std::string_view(reinterpret_cast<const char *>(plaintext->data()), plaintext->size()), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::haptics_pcm) {
      if (!(session->config.mlFeatureFlags & ML_FF_HAPTICS_PCM)) {
        // PCM arrives in frequent chunks; report missing negotiation once per session.
        if (!session->control.pcm_negotiation_warning_logged.exchange(true, std::memory_order_relaxed)) {
          BOOST_LOG(warning) << "Dropping waveform haptics because the client session did not negotiate PCM feedback support; mlFeatureFlags="
                             << session->config.mlFeatureFlags;
        }
        return 0;
      }
      std::array<std::uint8_t, sizeof(control_header_v2) + ML_HAPTICS_MAX_PAYLOAD> plaintext {};
      auto *bytes = plaintext.data();
      MlHapticsWrite16(bytes, ML_HAPTICS_PACKET_TYPE);
      MlHapticsWrite16(bytes + 2, ML_HAPTICS_MAX_PAYLOAD);
      bytes += sizeof(control_header_v2);
      bytes[0] = bytes[1] = 1;
      MlHapticsWrite16(bytes + 2, msg.id);
      MlHapticsWrite32(bytes + 4, msg.data.haptics.sequence);
      MlHapticsWrite16(bytes + 8, ML_HAPTICS_MAX_FRAMES);
      std::memcpy(bytes + ML_HAPTICS_HEADER_SIZE, msg.data.haptics.samples.data(), msg.data.haptics.samples.size());
      if (msg.id < session->control.haptics_gains.size()) {
        session->control.haptics_gains[msg.id].apply(
          std::span(bytes + ML_HAPTICS_HEADER_SIZE, msg.data.haptics.samples.size()),
          config::input.dualsense_haptics_gain,
          msg.data.haptics.sequence,
          std::chrono::steady_clock::now()
        );
      }
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size> encrypted_payload;
      payload = encode_control(session, std::string_view(reinterpret_cast<const char *>(plaintext.data()), plaintext.size()), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::rumble) {
      control_rumble_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble;

      plaintext.useless = 0xC0FFEE;
      plaintext.id = util::endian::little(msg.id);
      plaintext.lowfreq = util::endian::little(data.lowfreq);
      plaintext.highfreq = util::endian::little(data.highfreq);

      BOOST_LOG(verbose) << "Rumble: "sv << msg.id << " :: "sv << util::hex(data.lowfreq).to_string_view() << " :: "sv << util::hex(data.highfreq).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::rumble_triggers) {
      control_rumble_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_TRIGGER_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble_triggers;

      plaintext.id = util::endian::little(msg.id);
      plaintext.left = util::endian::little(data.left_trigger);
      plaintext.right = util::endian::little(data.right_trigger);

      BOOST_LOG(verbose) << "Rumble triggers: "sv << msg.id << " :: "sv << util::hex(data.left_trigger).to_string_view() << " :: "sv << util::hex(data.right_trigger).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_motion_event_state) {
      control_set_motion_event_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_MOTION_EVENT];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.motion_event_state;

      plaintext.id = util::endian::little(msg.id);
      plaintext.reportrate = util::endian::little(data.report_rate);
      plaintext.type = data.motion_type;

      BOOST_LOG(verbose) << "Motion event state: "sv << msg.id << " :: "sv << util::hex(data.report_rate).to_string_view() << " :: "sv << util::hex(data.motion_type).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_rgb_led) {
      control_set_rgb_led_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_RGB_LED];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rgb_led;

      plaintext.id = util::endian::little(msg.id);
      plaintext.r = data.r;
      plaintext.g = data.g;
      plaintext.b = data.b;

      BOOST_LOG(verbose) << "RGB: "sv << msg.id << " :: "sv << util::hex(data.r).to_string_view() << util::hex(data.g).to_string_view() << util::hex(data.b).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_adaptive_triggers) {
      control_adaptive_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_ADAPTIVE_TRIGGERS];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      plaintext.id = util::endian::little(msg.id);
      plaintext.event_flags = msg.data.adaptive_triggers.event_flags;
      plaintext.type_left = msg.data.adaptive_triggers.type_left;
      std::ranges::copy(msg.data.adaptive_triggers.left, plaintext.left);
      plaintext.type_right = msg.data.adaptive_triggers.type_right;
      std::ranges::copy(msg.data.adaptive_triggers.right, plaintext.right);

      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::steam_haptic) {
      control_steam_haptic_t plaintext {};
      plaintext.header.type = packetTypes[IDX_STEAM_HAPTIC];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      plaintext.id = util::endian::little(msg.id);
      plaintext.length = msg.data.steam_haptic.length;
      std::ranges::copy(msg.data.steam_haptic.report, plaintext.report);

      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::steam_settings) {
      control_steam_settings_t plaintext {};
      plaintext.header.type = packetTypes[IDX_STEAM_SETTINGS];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      plaintext.id = util::endian::little(msg.id);
      plaintext.command = msg.data.steam_settings.command;
      plaintext.count = msg.data.steam_settings.count;
      std::ranges::copy(msg.data.steam_settings.triples, plaintext.triples);

      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else {
      BOOST_LOG(error) << "Unknown gamepad feedback message type"sv;
      return -1;
    }

    const auto send_result = detail::send_and_observe_result(
      [&] {
        if (msg.type == platf::gamepad_feedback_e::speaker_pcm) {
          // Encryption is complete. Serialize only ENet queue admission with
          // epoch reset, not network flushing or the producer slot mutex.
          return controller_speaker_pcm::enqueue_if_current(msg.speaker_epoch, msg.data.speaker.generation, [&] {
            return session->broadcast_ref->control_server.send(payload, session->control.peer, true);
          });
        }
        return session->broadcast_ref->control_server.send(payload, session->control.peer, msg.type == platf::gamepad_feedback_e::haptics_pcm);
      },
      [&](const int result) {
        if (msg.type == platf::gamepad_feedback_e::haptics_pcm &&
            msg.id < session->control.pcm_send_success_logged.size() &&
            detail::claim_first_send_result_log(result,
              session->control.pcm_send_success_logged[msg.id],
              session->control.pcm_send_failure_logged[msg.id])) {
          BOOST_LOG(debug) << "Waveform haptics ENet queue " << (result == 0 ? "accepted" : "rejected")
                           << " frame; client-relative controller index=" << msg.id
                           << "; mlFeatureFlags=" << session->config.mlFeatureFlags
                           << "; peer channels=" << session->control.peer->channelCount
                           << "; result=" << result;
        }
        if (!msg.from_vigem ||
            msg.type != platf::gamepad_feedback_e::rumble ||
            msg.id >= session->control.vigem_rumble_send_success_logged.size()) {
          return;
        }

        if (!detail::claim_first_send_result_log(
              result,
              session->control.vigem_rumble_send_success_logged[msg.id],
              session->control.vigem_rumble_send_failure_logged[msg.id]
            )) {
          return;
        }

        if (result == 0) {
          BOOST_LOG(info) << "control_server.send() returned success after ENet accepted the packet into its outgoing queue for sending; ViGEm "sv
                          << detail::format_client_relative_controller_index_field(msg.id);
        } else {
          BOOST_LOG(warning) << "control_server.send() returned failure for ViGEm rumble feedback; ENet queue acceptance was not reported; result="sv
                             << result << "; "sv << detail::format_client_relative_controller_index_field(msg.id);
        }
      }
    );
    if (send_result) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send gamepad feedback to ["sv << addr << ':' << port << ']';

      return -1;
    }

    return 0;
  }

  int send_hdr_mode(session_t *session, video::hdr_info_t hdr_info) {
    if (!session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send HDR mode, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    control_hdr_mode_t plaintext {};
    plaintext.header.type = packetTypes[IDX_HDR_MODE];
    plaintext.header.payloadLength = sizeof(control_hdr_mode_t) - sizeof(control_header_v2);

    plaintext.enabled = hdr_info->enabled;
    plaintext.metadata = hdr_info->metadata;

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send HDR mode to ["sv << addr << ':' << port << ']';

      return -1;
    }

    BOOST_LOG(debug) << "Sent HDR mode: " << hdr_info->enabled;
    return 0;
  }

  /**
   * @brief Log adaptive pacing decisions. Called only when something changed, never per frame.
   * @param events What the controller reports since its last call.
   * @param snapshot The controller state after the change.
   * @param old_bps The rate before the change, or zero if unknown.
   */
  static void log_adaptive_pacing(const pacing::adaptive_pacing_events_t &events, const pacing::adaptive_pacing_snapshot_t &snapshot, std::uint64_t old_bps) {
    const auto mbps = [](std::uint64_t kbps) {
      return kbps / 1000.0;
    };
    const auto summary = [&]() {
      std::ostringstream out;
      out << mbps(snapshot.current_kbps) << " Mbps (wire floor "sv << mbps(snapshot.wire_floor_kbps)
          << ", ceiling "sv << mbps(snapshot.ceiling_kbps) << ')';
      return out.str();
    };
    if (events.started) {
      BOOST_LOG(info) << "Adaptive video pacing: start rate "sv << summary();
    }
    if (events.cut) {
      BOOST_LOG(info) << "Adaptive video pacing: cut from "sv << old_bps / 1'000'000.0 << " to "sv << summary()
                      << (events.cut_by_failed_frames ? " after repeated failed frames"sv :
                                                        " after recovered frames missing at least 2% of packets"sv)
                      << "; encoder bitrate unchanged"sv;
    }
    if (events.probe_rejected) {
      BOOST_LOG(info) << "Adaptive video pacing: probe rejected after reported loss, restored "sv << summary()
                      << ", next probe after "sv << snapshot.recovery_hold_seconds << " s"sv;
    }
    if (events.probe_retracted) {
      BOOST_LOG(info) << "Adaptive video pacing: probe withdrawn after the wire budget changed, holding "sv << summary();
    }
    if (events.probe_accepted) {
      BOOST_LOG(info) << "Adaptive video pacing: probe accepted at "sv << summary();
    }
    if (events.ceiling_confirmed) {
      BOOST_LOG(info) << "Adaptive video pacing: ceiling confirmed, no further limit below "sv << mbps(snapshot.ceiling_kbps) << " Mbps"sv;
    }
    if (events.probe_started) {
      BOOST_LOG(debug) << "Adaptive video pacing: probing "sv << summary();
    }
  }

  /// Index of the newest frame whose send began, or nothing before the first one.
  static std::optional<std::uint32_t> last_sent_frame(const session_t *session) {
    const auto index = session->stats.wire_frame_index.load(std::memory_order_relaxed);
    if (index < 0) {
      return std::nullopt;
    }
    return static_cast<std::uint32_t>(index);
  }

  /**
   * @brief Sample the adaptive pacing controller from the control loop.
   * @note Runs on the control thread, which also receives the pings and FEC reports.
   */
  static void tick_adaptive_pacing(session_t *session, std::chrono::steady_clock::time_point now) {
    if (!session->video.adaptive_pacing_enabled || !session->control.peer) {
      return;
    }
    const auto last_sent = last_sent_frame(session);
    const pacing::traffic_t traffic {
      session->stats.frames_sent.load(std::memory_order_relaxed),
      session->stats.bytes_sent.load(std::memory_order_relaxed),
      session->stats.packets_sent.load(std::memory_order_relaxed),
      session->stats.video_send_failures.load(std::memory_order_relaxed),
    };
    const auto framerate = std::max(session->config.monitor.framerate, 1);
    const auto period = std::chrono::nanoseconds {1'000'000'000 / framerate};
    const auto encoder_kbps = static_cast<std::uint32_t>(std::max(session->video.pacing_bitrate_kbps.load(std::memory_order_relaxed), 0));
    const auto rtt = std::chrono::milliseconds {session->control.peer->roundTripTime};

    std::optional<std::pair<std::uint64_t, std::uint64_t>> change;
    pacing::adaptive_pacing_events_t events;
    pacing::adaptive_pacing_snapshot_t snapshot;
    {
      std::lock_guard lg {session->video.adaptive_pacing_mutex};
      change = session->video.adaptive_pacing.tick(now, traffic, last_sent, period, encoder_kbps, rtt);
      events = session->video.adaptive_pacing.take_events();
      snapshot = session->video.adaptive_pacing.snapshot();
    }
    // A cut that left the rate unchanged (already at the floor) is not news.
    auto shown = events;
    shown.cut = events.cut && change.has_value();
    if (shown.any()) {
      log_adaptive_pacing(shown, snapshot, change ? change->first : 0);
    }
  }

  namespace session {
    static void stop_for_app_exit(session_t &session);
  }

  void controlBroadcastThread(control_server_t *server) {
    server->map(capture_clock_request, [server](session_t *session, const std::string_view &request) {
      const auto received = capture_clock_microseconds();
      if (!session->config.capture_timing || !session->control.peer || request.size() != sizeof(uint64_t)) {
        return;
      }

      constexpr size_t timing_bytes = 3 * sizeof(uint64_t);
      const bool encrypted = session->config.controlProtocolType == 13;
      const control_header_v2 header {util::endian::little(capture_clock_reply), util::endian::little(static_cast<uint16_t>(timing_bytes))};
      const auto header_bytes = encrypted ? sizeof(header) : sizeof(header.type);
      std::array<char, sizeof(header) + timing_bytes> reply;
      std::memcpy(reply.data(), &header, header_bytes);
      std::memcpy(reply.data() + header_bytes, request.data(), request.size());
      const auto host_received = util::endian::little(received);
      const auto host_sent = util::endian::little(capture_clock_microseconds());
      std::memcpy(reply.data() + header_bytes + sizeof(uint64_t), &host_received, sizeof(host_received));
      std::memcpy(reply.data() + header_bytes + 2 * sizeof(uint64_t), &host_sent, sizeof(host_sent));
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(reply.size()) + crypto::cipher::tag_size>
        encrypted_reply;
      const auto payload = encode_control(session, {reply.data(), header_bytes + timing_bytes}, encrypted_reply);
      if (!payload.empty()) {
        server->send(payload, session->control.peer, false, true);
      }
    });

    server->map(packetTypes[IDX_PERIODIC_PING], [](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_PERIODIC_PING]"sv;
      if (session->video.adaptive_pacing_enabled) {
        // Standard pings show the client is alive and sending control traffic.
        std::lock_guard lg {session->video.adaptive_pacing_mutex};
        session->video.adaptive_pacing.on_ping(std::chrono::steady_clock::now(), payload);
      }
    });

    // Client to host SS_FRAME_FEC_STATUS: one report per FEC block that needed
    // recovery or was dropped. (Host to client, the same number is Set RGB LED.)
    server->map(pacing::fec_status_packet_type, [](session_t *session, const std::string_view &payload) {
      if (!session->video.adaptive_pacing_enabled) {
        // Off: behave as before this type had a handler.
        BOOST_LOG(debug)
          << "type [Unknown] { "sv << util::hex(pacing::fec_status_packet_type).to_string_view() << " }"sv << std::endl
          << "---data---"sv << std::endl
          << util::hex_vec(payload) << std::endl
          << "---end data---"sv;
        return;
      }
      const auto last_sent = last_sent_frame(session);
      const auto report = session->video.fec_reports.record(payload, last_sent);
      if (!report) {
        return;
      }
      // record() accepted it, so `last_sent` is set.
      const auto framerate = std::max(session->config.monitor.framerate, 1);
      const auto period = std::chrono::nanoseconds {1'000'000'000 / framerate};
      std::lock_guard lg {session->video.adaptive_pacing_mutex};
      session->video.adaptive_pacing.on_block(report->frame, *last_sent, period, report->block);
    });

    server->map(packetTypes[IDX_START_A], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_A]"sv;
    });

    server->map(packetTypes[IDX_START_B], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_B]"sv;
    });

    auto handle_client_termination = [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_TERMINATION]"sv;

      std::optional<std::uint32_t> termination_code;
      if (payload.size() >= sizeof(std::uint32_t)) {
        std::uint32_t raw {};
        std::memcpy(&raw, payload.data(), sizeof(raw));
        termination_code = util::endian::big(raw);
      } else if (payload.size() >= sizeof(std::uint16_t)) {
        std::uint16_t raw {};
        std::memcpy(&raw, payload.data(), sizeof(raw));
        termination_code = util::endian::little(raw);
      }

      if (termination_code) {
        BOOST_LOG(info) << "Client requested termination with reason 0x"sv << util::hex(*termination_code).to_string_view();
      } else {
        BOOST_LOG(info) << "Client requested termination with empty reason payload ("sv << payload.size() << " bytes)";
      }

      session::stop(*session);
    };

    server->map(packetTypes[IDX_TERMINATION], handle_client_termination);

    constexpr std::uint16_t LEGACY_TERMINATION_PACKET_TYPE = 0x0100;
    if (packetTypes[IDX_TERMINATION] != LEGACY_TERMINATION_PACKET_TYPE) {
      server->map(LEGACY_TERMINATION_PACKET_TYPE, handle_client_termination);
    }

    server->map(packetTypes[IDX_LOSS_STATS], [&](session_t *session, const std::string_view &payload) {
      const auto count_value = util::packet::read_i32_le(payload, 0);
      const auto elapsed_ms = util::packet::read_i32_le(payload, sizeof(std::int32_t));
      const auto last_good_frame = util::packet::read_i32_le(payload, sizeof(std::int32_t) * 3);
      if (!count_value || !elapsed_ms || !last_good_frame) {
        BOOST_LOG(warning) << "Ignoring short IDX_LOSS_STATS payload (" << payload.size() << " bytes)";
        return;
      }

      auto count = std::clamp(*count_value, 0, 1'000'000);
      std::chrono::milliseconds t {*elapsed_ms};
      auto lastGoodFrame = *last_good_frame;

      saturating_add_relaxed(session->stats.client_reported_losses, static_cast<std::int64_t>(count));

      BOOST_LOG(verbose)
        << "type [IDX_LOSS_STATS]"sv << std::endl
        << "---begin stats---" << std::endl
        << "loss count since last report [" << count << ']' << std::endl
        << "time in milli since last report [" << t.count() << ']' << std::endl
        << "last good frame [" << lastGoodFrame << ']' << std::endl
        << "---end stats---";
    });

    server->map(packetTypes[IDX_REQUEST_IDR_FRAME], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_REQUEST_IDR_FRAME]"sv;

      saturating_add_relaxed(session->stats.idr_requests, 1u);
      // Every PyroWave frame is intra-coded; the next frame already recovers.
      if (session->config.monitor.videoFormat == pyrowave::protocol::BITSTREAM_FORMAT) {
        return;
      }
      session->video.idr_events->raise(true);
    });

    server->map(packetTypes[IDX_INVALIDATE_REF_FRAMES], [&](session_t *session, const std::string_view &payload) {
      const auto first_frame = util::packet::read_i64_le(payload, 0);
      const auto last_frame = util::packet::read_i64_le(payload, sizeof(std::int64_t));
      if (!first_frame || !last_frame) {
        BOOST_LOG(warning) << "Ignoring short IDX_INVALIDATE_REF_FRAMES payload (" << payload.size() << " bytes)";
        return;
      }

      const auto firstFrame = *first_frame;
      const auto lastFrame = *last_frame;
      if (firstFrame < 0 || lastFrame < 0 || lastFrame < firstFrame) {
        BOOST_LOG(warning) << "Ignoring invalid IDX_INVALIDATE_REF_FRAMES payload first=" << firstFrame
                           << " last=" << lastFrame;
        return;
      }

      saturating_add_relaxed(session->stats.invalidate_ref_count, 1u);

      BOOST_LOG(debug)
        << "type [IDX_INVALIDATE_REF_FRAMES]"sv << std::endl
        << "firstFrame [" << firstFrame << ']' << std::endl
        << "lastFrame [" << lastFrame << ']';

      // PyroWave frames reference nothing (see the IDR handler).
      if (session->config.monitor.videoFormat == pyrowave::protocol::BITSTREAM_FORMAT) {
        return;
      }
      session->video.invalidate_ref_frames_events->raise(std::make_pair(firstFrame, lastFrame));
    });

    server->map(packetTypes[IDX_INPUT_DATA], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_INPUT_DATA]"sv;

      const auto tagged_cipher_length = util::packet::read_i32_be(payload, 0);
      if (!tagged_cipher_length || *tagged_cipher_length < 0) {
        BOOST_LOG(warning) << "Ignoring malformed IDX_INPUT_DATA payload (" << payload.size() << " bytes)";
        session::stop(*session);
        return;
      }

      const auto tagged_cipher = util::packet::slice(
        payload,
        sizeof(std::int32_t),
        static_cast<std::size_t>(*tagged_cipher_length));
      if (!tagged_cipher) {
        BOOST_LOG(warning) << "Ignoring truncated IDX_INPUT_DATA payload (" << payload.size() << " bytes, cipher="
                           << *tagged_cipher_length << ')';
        session::stop(*session);
        return;
      }

      std::vector<uint8_t> plaintext;

      auto &cipher = session->control.cipher;
      auto &iv = session->control.legacy_input_enc_iv;
      if (cipher.decrypt(*tagged_cipher, plaintext, &iv)) {
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        session::stop(*session);
        return;
      }

      if (tagged_cipher->size() >= 16 + iv.size()) {
        std::copy(payload.end() - 16, payload.end(), std::begin(iv));
      }

      input::passthrough(session->input, std::move(plaintext), session->permission);
    });

    server->map(packetTypes[IDX_EXEC_SERVER_CMD], [](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_EXEC_SERVER_CMD]"sv;

      if (!(session->permission & crypto::PERM::server_cmd)) {
        BOOST_LOG(debug) << "Permission Exec Server Cmd deined for [" << session->device_name << "]";
        return;
      }

      const auto cmdIndex = util::packet::read_u8(payload, 0);
      if (!cmdIndex) {
        BOOST_LOG(warning) << "Ignoring short IDX_EXEC_SERVER_CMD payload (" << payload.size() << " bytes)";
        return;
      }

      if (*cmdIndex < config::sunshine.server_cmds.size()) {
        const auto &cmd = config::sunshine.server_cmds[*cmdIndex];
        BOOST_LOG(info) << "Executing server command: " << cmd.cmd_name;

        auto exec_thread = std::thread([&cmd] {
          std::error_code ec;
          auto env = proc::proc.get_env();
          boost::filesystem::path working_dir = proc::find_working_directory(cmd.cmd_val, env);
          auto child = platf::run_command(cmd.elevated, true, cmd.cmd_val, working_dir, env, nullptr, ec, nullptr);

          if (ec) {
            BOOST_LOG(error) << "Failed to execute server command: " << ec.message();
          } else {
            child.detach();
          }
        });

        exec_thread.detach();
      } else {
        BOOST_LOG(error) << "Invalid server command index: " << static_cast<int>(*cmdIndex);
      }
    });

    server->map(packetTypes[IDX_SET_CLIPBOARD], [](session_t *session, const std::string_view &payload) {
      BOOST_LOG(info) << "type [IDX_SET_CLIPBOARD]: "sv << payload << " size: " << payload.size();

      if (!(session->permission & crypto::PERM::clipboard_set)) {
        BOOST_LOG(debug) << "Permission Clipboard Set deined for [" << session->device_name << "]";
        return;
      }
    });

    server->map(packetTypes[IDX_FILE_TRANSFER_NONCE_REQUEST], [](session_t *session, const std::string_view &payload) {
      BOOST_LOG(info) << "type [IDX_FILE_TRANSFER_NONCE_REQUEST]: "sv << payload << " size: " << payload.size();

      if (!(session->permission & crypto::PERM::file_upload)) {
        BOOST_LOG(debug) << "Permission File Upload deined for [" << session->device_name << "]";
        return;
      }
    });

    server->map(packetTypes[IDX_ENCRYPTED], [server](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_ENCRYPTED]"sv;

      if (payload.size() < sizeof(control_encrypted_t) - sizeof(std::uint16_t)) {
        BOOST_LOG(warning) << "Control: Runt encrypted packet payload";
        return;
      }

      const std::string_view packet_bytes {payload.data() - sizeof(std::uint16_t), payload.size() + sizeof(std::uint16_t)};
      const auto encrypted_header_type = util::packet::read_u16_le(packet_bytes, 0);
      const auto length = util::packet::read_u16_le(packet_bytes, sizeof(std::uint16_t));
      const auto seq = util::packet::read_u32_le(packet_bytes, sizeof(std::uint16_t) * 2);
      if (!encrypted_header_type || !length || !seq) {
        BOOST_LOG(warning) << "Control: malformed encrypted packet header";
        return;
      }
      if (*encrypted_header_type != packetTypes[IDX_ENCRYPTED]) {
        BOOST_LOG(warning) << "Control: unexpected encrypted packet header type 0x"
                           << util::hex(*encrypted_header_type).to_string_view();
        return;
      }
      if (packet_bytes.size() != static_cast<std::size_t>(*length) + sizeof(std::uint16_t) * 2) {
        BOOST_LOG(warning) << "Control: malformed encrypted packet length " << *length
                           << " for payload " << packet_bytes.size();
        return;
      }

      if (*length < (16 + 4 + 4)) {
        BOOST_LOG(warning) << "Control: Runt packet"sv;
        return;
      }

      const auto tagged_cipher_length = static_cast<std::size_t>(*length) - sizeof(std::uint32_t);
      const auto tagged_cipher = util::packet::slice(packet_bytes, sizeof(control_encrypted_t), tagged_cipher_length);
      if (!tagged_cipher) {
        BOOST_LOG(warning) << "Control: truncated encrypted payload";
        return;
      }

      auto &cipher = session->control.cipher;
      auto &iv = session->control.incoming_iv;
      if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
        // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
        // Section 8.2.1. The sequence number is our "invocation" field and the 'CC' in the
        // high bytes is the "fixed" field. Because each client provides their own unique
        // key, our values in the fixed field need only uniquely identify each independent
        // use of the client's key with AES-GCM in our code.
        //
        // The sequence number is 32 bits long which allows for 2^32 control stream messages
        // to be received from each client before the IV repeats.
        iv.resize(12);
        std::copy_n(reinterpret_cast<const uint8_t *>(&*seq), sizeof(*seq), std::begin(iv));
        iv[10] = 'C';  // Client originated
        iv[11] = 'C';  // Control stream
      } else {
        // Nvidia's old style encryption uses a 16-byte IV
        iv.resize(16);

        iv[0] = static_cast<std::uint8_t>(*seq);
      }

      std::vector<uint8_t> plaintext;
      if (cipher.decrypt(*tagged_cipher, plaintext, &iv)) {
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        session::stop(*session);
        return;
      }

      const auto plaintext_view = std::string_view {
        reinterpret_cast<const char *>(plaintext.data()),
        plaintext.size()
      };
      const auto type = util::packet::read_u16_le(plaintext_view, 0);
      if (!type || plaintext.size() < 4) {
        BOOST_LOG(warning) << "Control: malformed decrypted control packet";
        session::stop(*session);
        return;
      }
      std::string_view next_payload {reinterpret_cast<const char *>(plaintext.data()) + 4, plaintext.size() - 4};

      if (*type == packetTypes[IDX_ENCRYPTED]) {
        BOOST_LOG(error) << "Bad packet type [IDX_ENCRYPTED] found"sv;
        session::stop(*session);
        return;
      }

      // IDX_INPUT_DATA callback will attempt to decrypt unencrypted data, therefore we need pass it directly
      if (*type == packetTypes[IDX_INPUT_DATA]) {
        plaintext.erase(std::begin(plaintext), std::begin(plaintext) + 4);
        input::passthrough(session->input, std::move(plaintext), session->permission);
      } else {
        server->call(*type, session, next_payload, true);
      }
    });

    // This thread handles latency-sensitive control messages
    platf::set_thread_name("stream::controlBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    // Check for both the full shutdown event and the shutdown event for this
    // broadcast to ensure we can inform connected clients of our graceful
    // termination when we shut down.
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    constexpr auto pending_peer_termination_grace = std::chrono::seconds(1);
    constexpr auto app_exit_termination_grace = std::chrono::seconds(1);
    std::optional<std::chrono::steady_clock::time_point> process_terminated_since;

    // Reuse the normal graceful termination packet when an ended game must be
    // removed without taking down processless Remote Input/Monitor peers that
    // share this control server.
    std::uint32_t termination_reason = 0x80030023;
    control_terminate_t termination_plaintext;
    termination_plaintext.header.type = packetTypes[IDX_TERMINATION];
    termination_plaintext.header.payloadLength = sizeof(termination_plaintext.ec);
    termination_plaintext.ec = util::endian::big<uint32_t>(termination_reason);
    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(termination_plaintext)) + crypto::cipher::tag_size>
      termination_encrypted_payload;
    auto send_termination = [&](session_t *session) {
      if (!session->control.peer) {
        return false;
      }
      auto payload = encode_control(session, util::view(termination_plaintext), termination_encrypted_payload);
      if (payload.empty() || server->send(payload, session->control.peer)) {
        TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
        BOOST_LOG(warning) << "Couldn't send termination code to ["sv << addr << ':' << port << ']';
        return false;
      }
      return true;
    };

    while (!shutdown_event->peek() && !broadcast_shutdown_event->peek()) {
      const bool launch_or_startup_pending = rtsp_stream::has_pending_launch_or_startup();
      const bool game_runtime_active = proc::proc.current_app_id() > 0;
      bool has_processless_live_session = false;
      bool haptics_client = false;
      bool has_game_session_pending_or_draining = false;

      {
        auto lg = server->_sessions.lock();

        auto now = std::chrono::steady_clock::now();
        if (game_runtime_active) {
          process_terminated_since.reset();
        } else if (!process_terminated_since) {
          process_terminated_since = now;
        }

        KITTY_WHILE_LOOP(auto pos = std::begin(*server->_sessions), pos != std::end(*server->_sessions), {
          // Don't perform additional session processing if we're shutting down
          if (shutdown_event->peek() || broadcast_shutdown_event->peek()) {
            break;
          }

          auto session = *pos;
          // The gamepad feedback queues below are drained only by this loop, so a
          // session with a controller attached needs the short wait too: a Steam
          // haptic click or a rumble stop must not sit for up to 150 ms.
          haptics_client |= (session->config.mlFeatureFlags & (ML_FF_HAPTICS_PCM | controller_speaker_pcm::session_feature)) != 0 ||
                            input::has_gamepad(session->input);

          const bool game_session_requires_shutdown =
            rtsp_stream::pending_policy::game_session_requires_shutdown(
              game_runtime_active && !session->tracked_game_exited.load(std::memory_order_acquire),
              session->remote_role
            );
          const auto state = session->state.load(std::memory_order_acquire);
          if (game_session_requires_shutdown && session->control.peer && state == session::state_e::RUNNING) {
            BOOST_LOG(info) << "Stopping game control session because the app terminated."sv;
            session::stop_for_app_exit(*session);
          }

          if (session->control.peer && !session->client_disconnected.load(std::memory_order_acquire) &&
              session->state.load(std::memory_order_acquire) == session::state_e::STOPPING &&
              session->stop_reason.load(std::memory_order_relaxed) == stop_reason_e::app_exited) {
            auto &deadline = session->control.app_exit_deadline;
            if (!deadline && send_termination(session)) {
              server->flush();
              deadline = now + app_exit_termination_grace;
            }
            // Moonlight normally disconnects after reading the termination. Keep
            // servicing ENet so a transport disconnect cannot overtake the packet.
            if (deadline && now < *deadline) {
              has_game_session_pending_or_draining = true;
              ++pos;
              continue;
            }
          }

          if (now > session->pingTimeout &&
              session->state.load(std::memory_order_acquire) != session::state_e::STOPPING) {
            auto address = session->control.peer ? platf::from_sockaddr((sockaddr *) &session->control.peer->address.address) : session->control.expected_peer_address;
            BOOST_LOG(info) << address << ": Ping Timeout"sv;
            if (!session->control.peer) {
              const auto control_received = server->_host->totalReceivedPackets - session->control.enet_recv_baseline;
              if (control_received == 0) {
                BOOST_LOG(error) << "The control stream peer never connected and no UDP datagrams reached the control socket (port "sv
                                 << net::map_port(CONTROL_PORT) << ") during this session. "sv
                                 << "Inbound UDP is most likely being blocked before it reaches Sunshine. "sv
                                 << "Check Windows Firewall, VPN clients with kill switches or LAN blocking "sv
                                 << "(e.g. NordVPN, Private Internet Access - these filter traffic even while disconnected), "sv
                                 << "and router/NAT port forwarding."sv;
              } else {
                BOOST_LOG(error) << "The control stream peer never connected, but "sv << control_received
                                 << " UDP datagram(s) reached the control socket (port "sv << net::map_port(CONTROL_PORT)
                                 << "). The ENet handshake did not complete; outbound replies to the client may be getting dropped."sv;
              }
            }
            session->client_disconnected.store(true, std::memory_order_release);
            session::stop(*session);
          }

          if (session->video.progress && session->state.load(std::memory_order_acquire) == session::state_e::RUNNING) {
            auto &progress = *session->video.progress;
            const auto result = progress.observe(now, session->stats.frames_sent.load(std::memory_order_relaxed));
            if (result != pyrowave::progress_t::result_e::ok) {
              const bool expired = result == pyrowave::progress_t::result_e::stop;
              BOOST_LOG(warning) << (progress.capture_stalled ? "PyroWave: no capture callback for "sv :
                                                               "PyroWave: no complete video frame sent for "sv)
                                 << std::chrono::duration_cast<std::chrono::seconds>(now - progress.last_progress).count()
                                 << "s, session="sv << session->launch_session_id
                                 << ", video thread="sv << progress.stage.load(std::memory_order_relaxed)
                                 << ", last frame="sv << session->stats.last_frame_index.load(std::memory_order_relaxed)
                                 << ", send failures="sv << session->stats.video_send_failures.load(std::memory_order_relaxed)
                                 << (expired ? "; stopping session"sv : "; waiting for recovery"sv);
              if (expired) {
                session::stop(*session);
              }
            }
          }

          if (session->state.load(std::memory_order_acquire) == session::state_e::STOPPING) {
            pos = server->_sessions->erase(pos);

            if (session->control.peer) {
              // The control owner alone touches the peer and encryption state.
              // disconnect_now discards queued application packets before its
              // own flush, so attempt the termination send first.
              if (session->stop_reason.load(std::memory_order_relaxed) == stop_reason_e::graceful) {
                send_termination(session);
                server->flush();
              }
              {
                auto ptslg = server->_peer_to_session.lock();
                server->_peer_to_session->erase(session->control.peer);
              }

              enet_peer_disconnect_now(session->control.peer, 0);
              session->control.peer = nullptr;
            }

            session->controlEnd.raise(true);
            continue;
          }

          // Remember if we have a session that's waiting for a peer to connect to the
          // control stream. This ensures the clients are properly notified even when
          // the app terminates before they finish connecting.
          if (!session->control.peer) {
            if (game_session_requires_shutdown && process_terminated_since &&
                now - *process_terminated_since >= pending_peer_termination_grace) {
              BOOST_LOG(info) << "Stopping pending control session from ["sv << session->control.expected_peer_address
                              << "] because the app terminated before the peer connected."sv;
              session::stop(*session);
              has_game_session_pending_or_draining = true;
              ++pos;
              continue;
            }
            if (session->remote_role == remote_session::role_e::game) {
              has_game_session_pending_or_draining = true;
            } else {
              has_processless_live_session = true;
            }
          } else {
            if (session->remote_role != remote_session::role_e::game) {
              has_processless_live_session = true;
            }
            auto &feedback_queue = session->control.feedback_queue;
            // A retiring controller discards its queued output from another
            // thread without waking consumers, so a peek() followed by a
            // blocking pop() could wait forever on an item that is gone.
            // Dequeue atomically instead; the loop ends when the mailbox is
            // empty or stopped.
            while (auto feedback_msg = feedback_queue->try_pop()) {
              send_feedback_msg(session, *feedback_msg);
            }

            auto &hdr_queue = session->control.hdr_queue;
            while (session->control.peer && hdr_queue->peek()) {
              auto hdr_info = hdr_queue->pop();

              send_hdr_mode(session, std::move(hdr_info));
            }

            // The sample period (500 ms) is longer than this loop's ENet wait.
            tick_adaptive_pacing(session, now);
          }

          ++pos;
        })
      }

#ifdef _WIN32
      if (session::running_sessions.load(std::memory_order_relaxed) > 0) {
        (void) display_helper_integration::apply_pending_if_ready();
        (void) apply_deferred_stream_start_actions_if_ready();
      }
#endif

      // Remote Input and Remote Monitor deliberately have no configured app
      // process. Keep the shared control server alive across both the gap
      // before RTSP publishes the session and the complete live transport.
      if (!rtsp_stream::pending_policy::control_server_should_remain_alive(
            game_runtime_active || launch_or_startup_pending,
            has_processless_live_session,
            has_game_session_pending_or_draining
          )) {
        BOOST_LOG(info) << "Process terminated"sv;
        break;
      }

      // Haptic samples and gamepad feedback must keep flowing even when the player
      // is not moving.
      server->iterate(haptics_client ? 5ms : 150ms);
    }

    // Let all remaining connections know the server is shutting down
    // reason: graceful termination
    auto lg = server->_sessions.lock();
    for (auto pos = std::begin(*server->_sessions); pos != std::end(*server->_sessions); ++pos) {
      auto session = *pos;

      // A game exit already in flight has its reliable termination queued.
      if (!session->control.app_exit_deadline) {
        send_termination(session);
      }

      input::reset(session->input);
      session->shutdown_event->raise(true);
      session->controlEnd.raise(true);
    }

    server->flush();
  }

  void recvThread(broadcast_ctx_t &ctx) {
    std::map<av_session_id_t, message_queue_t> peer_to_video_session;
    std::map<av_session_id_t, message_queue_t> peer_to_audio_session;

    auto &video_sock = ctx.video_sock;
    auto &audio_sock = ctx.audio_sock;

    auto &message_queue_queue = ctx.message_queue_queue;
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

    auto &io = ctx.io_context;

    // Each outstanding receive writes its sender endpoint. Give the video and
    // audio sockets separate storage so one cannot replace the other's peer.
    std::array<udp::endpoint, 2> peers;

    std::array<char, 2048> buf[2];
    std::function<void(const boost::system::error_code, size_t)> recv_func[2];

    platf::set_thread_name("stream::recv");

    auto populate_peer_to_session = [&]() {
      while (message_queue_queue->peek()) {
        auto message_queue_opt = message_queue_queue->pop();
        TUPLE_3D_REF(socket_type, session_id, message_queue, *message_queue_opt);

        switch (socket_type) {
          case socket_e::video:
            if (message_queue) {
              peer_to_video_session.insert_or_assign(session_id, message_queue);
            } else {
              peer_to_video_session.erase(session_id);
            }
            break;
          case socket_e::audio:
            if (message_queue) {
              peer_to_audio_session.insert_or_assign(session_id, message_queue);
            } else {
              peer_to_audio_session.erase(session_id);
            }
            break;
        }
      }
    };

    auto recv_func_init = [&](udp::socket &sock, int buf_elem, std::map<av_session_id_t, message_queue_t> &peer_to_session) {
      recv_func[buf_elem] = [&, buf_elem](const boost::system::error_code &ec, size_t bytes) {
        // Snapshot this sender before rearming the socket's receive.
        const auto peer = peers[buf_elem];
        auto fg = util::fail_guard([&]() {
          sock.async_receive_from(asio::buffer(buf[buf_elem]), peers[buf_elem], 0, recv_func[buf_elem]);
        });

        auto type_str = buf_elem ? "AUDIO"sv : "VIDEO"sv;
        BOOST_LOG(verbose) << "Recv: "sv << peer.address().to_string() << ':' << peer.port() << " :: " << type_str;

        populate_peer_to_session();

        // No data, yet no error
        if (ec == boost::system::errc::connection_refused || ec == boost::system::errc::connection_reset) {
          return;
        }

        if (ec || !bytes) {
          BOOST_LOG(error) << "Couldn't receive data from udp socket: "sv << ec.message();
          return;
        }

        (buf_elem ? ctx.audio_recv_count : ctx.video_recv_count).fetch_add(1, std::memory_order_relaxed);

        if (bytes == 4) {
          // For legacy PING packets, find the matching session by address.
          auto it = peer_to_session.find(peer.address());
          if (it != std::end(peer_to_session)) {
            it->second->raise(peer, std::string {buf[buf_elem].data(), bytes});
          }
        } else if (bytes >= sizeof(SS_PING)) {
          auto ping = (PSS_PING) buf[buf_elem].data();

          // For new PING packets that include a client identifier, search by payload.
          auto it = peer_to_session.find(std::string {ping->payload, sizeof(ping->payload)});
          if (it != std::end(peer_to_session)) {
            it->second->raise(peer, std::string {buf[buf_elem].data(), bytes});
          }
        }
      };
    };

    recv_func_init(video_sock, 0, peer_to_video_session);
    recv_func_init(audio_sock, 1, peer_to_audio_session);

    video_sock.async_receive_from(asio::buffer(buf[0]), peers[0], 0, recv_func[0]);
    audio_sock.async_receive_from(asio::buffer(buf[1]), peers[1], 0, recv_func[1]);

    while (!broadcast_shutdown_event->peek()) {
      io.run();
    }
  }

  void videoBroadcastThread(udp::socket &sock) {
    auto shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    auto video_epoch = std::chrono::steady_clock::now();

    // Video traffic is sent on this thread. The send pacer (pacing_max_bitrate_kbps)
    // relies on this thread waking on its millisecond sleep deadlines; losing the
    // scheduler slot to lower-priority work reintroduces the per-frame burst pattern
    // the pacer exists to prevent. Note critical maps to THREAD_PRIORITY_HIGHEST on
    // Windows (nice -15 on Linux) — the top of the normal dynamic range, not a
    // realtime class — the same level video::capture and controlBroadcast already use.
    platf::set_thread_name("stream::videoBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    logging::min_max_avg_periodic_logger<double> frame_processing_latency_logger(debug, "Frame processing latency", "ms");
    logging::min_max_avg_periodic_logger<double> frame_capture_interval_logger(debug, "Frame capture interval", "ms");
    logging::min_max_avg_periodic_logger<double> packet_queue_latency_logger(debug, "Video packet queue latency", "ms");
    logging::min_max_avg_periodic_logger<double> ratecontrol_sleep_logger(debug, "Network: rate control sleep", "ms");
    logging::min_max_avg_periodic_logger<double> ratecontrol_late_logger(debug, "Network: rate control late", "ms");
    logging::min_max_avg_periodic_logger<double> ratecontrol_frame_packets_logger(debug, "Network: frame packets sent", "packets");
    logging::min_max_avg_periodic_logger<double> ratecontrol_batch_packets_logger(debug, "Network: send_batch packet count", "packets");

    logging::time_delta_periodic_logger frame_send_batch_latency_logger(debug, "Network: each send_batch() latency");
    logging::time_delta_periodic_logger frame_fec_latency_logger(debug, "Network: each FEC block latency");
    logging::time_delta_periodic_logger frame_network_latency_logger(debug, "Network: frame's overall network latency");
    // A frame's first send_batch() to the return of its last one: the rate at which
    // the frame leaves this process, independent of the average stream bitrate.
    logging::min_max_avg_periodic_logger<double> frame_burst_logger(debug, "Network: frame send burst", "ms");
    logging::min_max_avg_periodic_logger<double> frame_burst_rate_logger(debug, "Network: frame send burst rate (100+ packets)", "Mbps");
    logging::min_max_avg_periodic_logger<double> detail_fec_coverage_logger(debug, "PyroWave: detail packets protected", "%");
    auto next_burst_detail_log = std::chrono::steady_clock::now();
    struct video_send_failed_t {
      bool cancelled;
      unsigned block;
      std::size_t packets_accepted;
      std::size_t batch_packets {0};
      bool used_fallback {false};
      int batch_error {0};
      int datagram_error {0};
    };

    crypto::aes_t iv(12);

    auto timer = platf::create_high_precision_timer();
    if (!timer || !*timer) {
      BOOST_LOG(error) << "Failed to create timer, aborting video broadcast thread";
      return;
    }

    auto ratecontrol_next_frame_start = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> last_frame_timestamp;

    struct wire_timeline_frame_t {
      int64_t frame_index;
      uint32_t rtp_timestamp;
      std::chrono::steady_clock::time_point source_timestamp;
      std::optional<std::chrono::steady_clock::time_point> host_processing_timestamp;
      std::chrono::steady_clock::time_point packet_enqueue_timestamp;
      std::chrono::steady_clock::time_point packet_pop_timestamp;
      std::chrono::steady_clock::time_point send_complete_timestamp;
    };
    struct wire_timeline_state_t {
      std::optional<wire_timeline_frame_t> previous_frame;
      std::chrono::steady_clock::time_point window_started;
      unsigned lines = 0;
      unsigned suppressed = 0;
      // Last logged PyroWave pacing source: link bps and platform interface ID.
      std::optional<std::pair<std::uint64_t, std::uint64_t>> logged_pacing;
      std::chrono::steady_clock::time_point last_pacing_log {};
      std::chrono::steady_clock::time_point last_route_check {};
      std::uint64_t cached_link_bps = 0;
      std::uint64_t cached_interface_id = 0;
      std::string cached_link_alias = "unavailable";
    };
    std::unordered_map<session_t *, wire_timeline_state_t> wire_timeline_by_session;

    while (auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }

      // Acquire before touching channel_data. A late packet from a retired
      // session must be dropped even if a peer keeps this worker running.
      std::unique_lock<std::mutex> send_guard;
      if (packet->pyrowave_progress) {
        send_guard = packet->pyrowave_progress->begin_send();
        if (!send_guard) {
          continue;
        }
      }
      frame_network_latency_logger.first_point_now();

      auto session = (session_t *) packet->channel_data;
      if (!session) {
        continue;
      }
      const auto packet_pop_timestamp = std::chrono::steady_clock::now();
      auto wire_state_it = wire_timeline_by_session.find(session);
      if (wire_state_it == wire_timeline_by_session.end()) {
        // Bound diagnostic state even if many sessions are created during one
        // long-lived broadcast-thread generation.
        if (wire_timeline_by_session.size() >= 16) {
          wire_timeline_by_session.erase(wire_timeline_by_session.begin());
        }
        wire_state_it = wire_timeline_by_session.emplace(
          session,
          wire_timeline_state_t {.window_started = packet_pop_timestamp}
        ).first;
      }
      auto &wire_timeline_state = wire_state_it->second;
      packet_queue_latency_logger.collect_and_log(std::chrono::duration<double, std::milli>(packet_pop_timestamp - packet->packet_enqueue_timestamp).count());
      if (packet->frame_timestamp) {
        if (last_frame_timestamp) {
          frame_capture_interval_logger.collect_and_log(std::chrono::duration<double, std::milli>(*packet->frame_timestamp - *last_frame_timestamp).count());
        }
        last_frame_timestamp = *packet->frame_timestamp;
      }

      auto lowseq = session->video.lowseq;
#ifdef _WIN32
      auto &send_fallback = session->video.send_fallback;
      const bool send_individually = send_fallback.send_individually(packet_pop_timestamp);
      bool segmented_would_block = false;
#else
      constexpr bool send_individually = false;
#endif
      const auto send_cancelled = [&] {
        return shutdown_event->peek() || session->shutdown_event->peek() ||
               session->state.load(std::memory_order_acquire) == session::state_e::STOPPING;
      };

      std::string_view payload {(char *) packet->data(), packet->data_size()};
      std::vector<uint8_t> payload_with_replacements;

      // Apply replacements on the packet payload before performing any other operations.
      // We need to know the final frame size to calculate the last packet size, and we
      // must avoid matching replacements against the frame header or any other non-video
      // part of the payload.
      if (packet->is_idr() && packet->replacements) {
        for (auto &replacement : *packet->replacements) {
          auto frame_old = replacement.old;
          auto frame_new = replacement._new;

          payload_with_replacements = replace(payload, frame_old, frame_new);
          payload = {(char *) payload_with_replacements.data(), payload_with_replacements.size()};
        }
      }

      video_short_frame_header_t frame_header = {};
      boost::endian::little_uint64_at capture_timestamp {};
      static_assert(sizeof(capture_timestamp) == pyrowave::protocol::CAPTURE_TIMING_BYTES);
      const auto frame_header_size = pyrowave::protocol::frame_header_bytes(session->config.capture_timing);
      frame_header.headerType = 0x01;  // Short header type
      frame_header.frameType = packet->is_idr()                     ? 2 :
                               packet->after_ref_frame_invalidation ? 5 :
                                                                      1;
      frame_header.lastPayloadLen = (payload.size() + frame_header_size) % (session->config.packetsize - sizeof(NV_VIDEO_PACKET));
      if (frame_header.lastPayloadLen == 0) {
        frame_header.lastPayloadLen = session->config.packetsize - sizeof(NV_VIDEO_PACKET);
      }

      const auto capture_now = std::chrono::steady_clock::now();
      if (session->config.capture_timing && packet->host_processing_timestamp &&
          *packet->host_processing_timestamp <= capture_now) {
        capture_timestamp = capture_clock_microseconds(*packet->host_processing_timestamp);
      }

      auto host_processing_timestamp = packet->host_processing_timestamp ? packet->host_processing_timestamp : packet->frame_timestamp;
      if (host_processing_timestamp) {
        auto duration_to_latency = [](const std::chrono::steady_clock::duration &duration) {
          const auto duration_us = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
          return (uint16_t) std::clamp<decltype(duration_us)>((duration_us + 50) / 100, 0, std::numeric_limits<uint16_t>::max());
        };

        uint16_t latency = duration_to_latency(std::chrono::steady_clock::now() - *host_processing_timestamp);
        frame_header.frame_processing_latency = latency;
        frame_processing_latency_logger.collect_and_log(latency / 10.);
        session->stats.last_encode_latency_us10.store(latency, std::memory_order_relaxed);
      } else {
        frame_header.frame_processing_latency = 0;
        session->stats.last_encode_latency_us10.store(0, std::memory_order_relaxed);
      }

      // PyroWave frames are all intra-coded, so a lost frame costs one frame and never a
      // recovery keyframe, and the client decodes a frame that lost only finer detail.
      // Critical shards receive baseline parity. Stable pictures at low cadence
      // may also protect detail, bounded by unused bitrate and FEC block capacity.
      const bool pyrowave_session = session->config.monitor.videoFormat == pyrowave::protocol::BITSTREAM_FORMAT;
      auto fecPercentage = pyrowave_session ? 0 : config::stream.fec_percentage;
      if (session->video.adaptive_pacing_enabled) {
        session->stats.wire_frame_index.store(packet->frame_index(), std::memory_order_relaxed);
      }

      // Insert space for packet headers
      auto blocksize = session->config.packetsize + MAX_RTP_HEADER_SIZE;
      auto payload_blocksize = blocksize - sizeof(video_packet_raw_t);

      // The frame header precedes the frame in the first packet
      const std::size_t total_shards = (frame_header_size + payload.size() + payload_blocksize - 1) / payload_blocksize;
      const std::size_t critical_shards = pyrowave_session && packet->pyrowave_critical_bytes ?
                                            std::min(total_shards, (frame_header_size + packet->pyrowave_critical_bytes + payload_blocksize - 1) / payload_blocksize) :
                                            0;
      frame_header.pyrowave_critical_packets = std::uint16_t(std::min<std::size_t>(critical_shards, std::numeric_limits<std::uint16_t>::max()));

      std::array<char, sizeof(frame_header) + sizeof(capture_timestamp)> frame_header_bytes;
      std::memcpy(frame_header_bytes.data(), &frame_header, sizeof(frame_header));
      if (session->config.capture_timing) {
        std::memcpy(frame_header_bytes.data() + sizeof(frame_header), &capture_timestamp, sizeof(capture_timestamp));
      }
      auto payload_new = concat_and_insert(sizeof(video_packet_raw_t), payload_blocksize,
        std::string_view {frame_header_bytes.data(), frame_header_size}, payload);

      payload = std::string_view {(char *) payload_new.data(), payload_new.size()};

      // There are 2 bits for FEC block count for a maximum of 4 FEC blocks
      constexpr auto MAX_FEC_BLOCKS = pyrowave::protocol::MAX_FEC_BLOCKS;

      std::array<std::string_view, MAX_FEC_BLOCKS> fec_blocks;
      std::array<int, MAX_FEC_BLOCKS> fec_block_percentages {};
      std::size_t fec_blocks_needed = 0;
      // The client asks for at least 2 parity shards; PyroWave's critical block always has them.
      const std::size_t min_parity_shards = pyrowave_session ?
                                              std::max<std::size_t>(2, std::size_t(std::max(session->config.minRequiredFecPackets, 0))) :
                                              std::size_t(std::max(session->config.minRequiredFecPackets, 0));

      if (pyrowave_session) {
        auto plan = pyrowave::policy::plan_fec_blocks(total_shards, critical_shards, config::stream.pyrowave_critical_fec_percentage, min_parity_shards);
        if (packet->pyrowave_detail_fec_percentage > 0 && critical_shards) {
          std::size_t baseline_packets = total_shards;
          for (const auto &block : plan) {
            baseline_packets += pyrowave::policy::parity_shards(block.data_shards, block.fec_percentage, min_parity_shards);
          }
          const auto wire_bytes = blocksize + 38 + (session->video.peer.address().is_v6() ? 40 : 20) + 8 +
                                  (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          const auto packet_budget = packet->pyrowave_frame_wire_budget / wire_bytes;
          if (packet_budget > baseline_packets) {
            plan = pyrowave::policy::plan_fec_blocks(total_shards, critical_shards, config::stream.pyrowave_critical_fec_percentage,
                                                   min_parity_shards, packet->pyrowave_detail_fec_percentage, packet_budget - baseline_packets);
          }
        }
        std::size_t protected_shards = 0;
        for (const auto &block : plan) {
          if (block.fec_percentage > 0) {
            protected_shards += block.data_shards;
          }
        }
        detail_fec_coverage_logger.collect_and_log(total_shards > critical_shards && protected_shards >= critical_shards ?
                                                   100.0 * (protected_shards - critical_shards) / (total_shards - critical_shards) : 0.0);

        std::size_t offset = 0;
        for (const auto &block : plan) {
          if (block.data_shards > pyrowave::policy::MAX_FEC_BLOCK_SHARDS) {
            BOOST_LOG(error) << "PyroWave frame too large to send ("sv << total_shards << " packets)"sv;
          }
          const bool last = fec_blocks_needed + 1 == plan.size();
          fec_blocks[fec_blocks_needed] = last ? payload.substr(offset) : payload.substr(offset, block.data_shards * blocksize);
          fec_block_percentages[fec_blocks_needed] = block.fec_percentage;
          offset += block.data_shards * blocksize;
          ++fec_blocks_needed;
        }
      } else {
        // The max number of data shards per block is found by solving this system of equations for D:
        // D = 255 - P
        // P = D * F
        // which results in the solution:
        // D = 255 / (1 + F)
        // multiplied by 100 since F is the percentage as an integer:
        // D = (255 * 100) / (100 + F)
        auto max_data_shards_per_fec_block = (DATA_SHARDS_MAX * 100) / (100 + fecPercentage);

        // Compute the number of FEC blocks needed for this frame using the block size and max shards
        auto max_data_per_fec_block = max_data_shards_per_fec_block * blocksize;
        fec_blocks_needed = (payload.size() + (max_data_per_fec_block - 1)) / max_data_per_fec_block;

        // If the number of FEC blocks needed exceeds the protocol limit, turn off FEC for this frame.
        // For normal FEC percentages, this should only happen for enormous frames (over 800 packets at 20%).
        if (fec_blocks_needed > MAX_FEC_BLOCKS) {
          BOOST_LOG(warning) << "Skipping FEC for abnormally large encoded frame (needed "sv << fec_blocks_needed << " FEC blocks)"sv;
          fecPercentage = 0;
          fec_blocks_needed = MAX_FEC_BLOCKS;
        }

        // Align individual FEC blocks to blocksize
        auto unaligned_size = payload.size() / fec_blocks_needed;
        auto aligned_size = ((unaligned_size + (blocksize - 1)) / blocksize) * blocksize;

        // If we exceed the 10-bit FEC packet index (which means our frame exceeded 4096 packets),
        // the frame will be unrecoverable. Log an error for this case.
        if (aligned_size / blocksize >= 1024) {
          BOOST_LOG(error) << "Encoder produced a frame too large to send! Is the encoder broken? (needed "sv << (aligned_size / blocksize) << " packets)"sv;
        }

        // Split the data into aligned FEC blocks
        for (std::size_t x = 0; x < fec_blocks_needed; ++x) {
          if (x == fec_blocks_needed - 1) {
            // The last block must extend to the end of the payload
            fec_blocks[x] = payload.substr(x * aligned_size);
          } else {
            // Earlier blocks just extend to the next block offset
            fec_blocks[x] = payload.substr(x * aligned_size, aligned_size);
          }
          fec_block_percentages[x] = fecPercentage;
        }
      }

      decltype(fec_blocks)::iterator
        fec_blocks_begin = std::begin(fec_blocks),
        fec_blocks_end = std::begin(fec_blocks) + fec_blocks_needed;

      // Both ordinary demand modes use this frame's actual FEC packet count.
      // The existing batch-only option preserves its deadline behavior; group
      // pacing is a separate opt-in so saved configurations remain compatible.
      std::size_t pacing_frame_packets = total_shards;
      if (!pyrowave_session && (config::stream.pacing_batch_demand_limit || config::stream.pacing_group_demand_limit)) {
        pacing_frame_packets = 0;
        for (std::size_t x = 0; x < fec_blocks_needed; ++x) {
          const auto data_shards = (fec_blocks[x].size() + blocksize - 1) / blocksize;
          pacing_frame_packets += pacing::fec_expanded_packets(data_shards, fec_block_percentages[x], min_parity_shards);
        }
      }

      BOOST_LOG(verbose) << "Generating "sv << fec_blocks_needed << " FEC blocks"sv;

      std::size_t frame_packets_accepted = 0;
#if defined(_WIN32) || defined(__linux__)
      std::int64_t frame_rtp_tick = 0;
#endif
      const auto bytes_per_packet = blocksize + (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
      auto account_accepted_packets = util::fail_guard([&] {
#if defined(_WIN32) || defined(__linux__)
        if (frame_packets_accepted != 0) {
          session->video.last_sent_rtp_tick = frame_rtp_tick;
        }
#endif
        // These counters feed session-history bitrate. Preserve actual socket
        // traffic even when only a prefix of the frame was accepted.
        session->stats.packets_sent.fetch_add(frame_packets_accepted, std::memory_order_relaxed);
        session->stats.bytes_sent.fetch_add(frame_packets_accepted * bytes_per_packet, std::memory_order_relaxed);
      });

      try {
        // Keep the legacy default pace for ordinary streams below it. Explicit ceilings count the
        // full video datagram and are never raised to cover encoder/FEC demand:
        // startup and bitrate admission reject demand that cannot fit instead.
        const auto pacing_ceiling = config::stream.pacing_max_bitrate_kbps;
        const auto capped_batch_packets = video_pacing_batch_packets(
          pacing_ceiling, blocksize + (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0));
        size_t ratecontrol_packets_in_1ms = std::giga::num * 80 / 100 / 1000 / blocksize / 8;
        ratecontrol_packets_in_1ms = std::max<size_t>(1, ratecontrol_packets_in_1ms);
        if (!pyrowave_session) {
          const auto &monitor = session->config.monitor;
          const auto datagram_bytes = blocksize + (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          const auto demand_bps = pacing::nominal_wire_demand_bps(
            session->video.pacing_bitrate_kbps.load(std::memory_order_relaxed),
            monitor.framerate, frame_header_size, payload_blocksize,
            datagram_bytes, config::stream.fec_percentage, session->config.minRequiredFecPackets
          );
          const auto bits_per_packet_ms = std::uint64_t(datagram_bytes) * 8 * 1000;
          const auto demand_packets = (demand_bps + bits_per_packet_ms - 1) / bits_per_packet_ms;
          ratecontrol_packets_in_1ms = std::max(ratecontrol_packets_in_1ms, static_cast<size_t>(demand_packets));
        }
        std::size_t ordinary_batch_quantum_packets = 1;
        if (pacing_ceiling > 0 && capped_batch_packets == 0) {
          BOOST_LOG(error) << "Configured pacing ceiling has an invalid video datagram"sv;
          session::stop(*session);
          continue;
        }
        std::optional<pacing::packet_pace_t> adaptive_pace;
        if (pyrowave_session) {
          // Refresh the actual route periodically. Socket/interface discovery and
          // sysfs reads must not block the send path on every frame.
          // This is local link capacity, not an estimate of downstream bottlenecks.
          const char *link_interface_kind = "interface";
          if (wire_timeline_state.last_route_check == std::chrono::steady_clock::time_point {} ||
              packet_pop_timestamp - wire_timeline_state.last_route_check >= 2s) {
            wire_timeline_state.last_route_check = packet_pop_timestamp;
            wire_timeline_state.cached_link_bps = 0;
            wire_timeline_state.cached_interface_id = 0;
            wire_timeline_state.cached_link_alias = "unavailable";
#ifdef _WIN32
            platf::routed_link_info_t link_info;
            wire_timeline_state.cached_link_bps = platf::routed_link_bps(session->localAddress, session->video.peer.address(), &link_info);
            wire_timeline_state.cached_interface_id = link_info.luid;
            if (!link_info.alias.empty()) {
              wire_timeline_state.cached_link_alias = link_info.alias + " (ifType " + std::to_string(link_info.if_type) +
                                                       ", transmit " + std::to_string(link_info.transmit_bps / 1'000'000) + " Mbps)";
            }
#elif defined(__linux__)
            platf::routed_link_info_t link_info;
            wire_timeline_state.cached_link_bps = platf::routed_link_bps(session->localAddress, session->video.peer.address(), &link_info);
            wire_timeline_state.cached_interface_id = link_info.if_index;
            if (!link_info.alias.empty()) {
              wire_timeline_state.cached_link_alias = link_info.alias + " (transmit " + std::to_string(link_info.transmit_bps / 1'000'000) + " Mbps)";
            }
#endif
          }
#ifdef _WIN32
          link_interface_kind = "LUID";
#elif defined(__linux__)
          link_interface_kind = "ifindex";
#endif
          const auto link_bps = pyrowave::bandwidth::pacing_link_bps(
            wire_timeline_state.cached_link_bps, session->config.monitor.pyrowave_peer_link_bps);
          const auto link_interface_id = wire_timeline_state.cached_interface_id;
          const auto &monitor = session->config.monitor;
          const auto stream_kbps = session->video.pacing_bitrate_kbps.load(std::memory_order_relaxed);
          // Ethernet header/FCS/preamble/interpacket gap, IP header, UDP header,
          // plus the optional encrypted-video prefix all occupy link time.
          const auto ip_header_bytes = session->video.peer.address().is_v6() ? 40u : 20u;
          const auto wire_bytes = blocksize + 38 + ip_header_bytes + 8 +
                                  (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          ratecontrol_packets_in_1ms = pyrowave::policy::pacing_packets_per_ms(
            link_bps, stream_kbps, payload_blocksize, wire_bytes,
            packet->data_size() + frame_header_size, monitor.framerate, monitor.pyrowave_peer_pace_bps
          );
          // Keep the adaptive rate intact. The cumulative deadline below takes
          // the slower of this rate and the exact operator bit-time ceiling.
          const auto reported_packets_per_ms = pacing_ceiling > 0 ?
            std::min(double(ratecontrol_packets_in_1ms), double(pacing_ceiling) / 8 / (blocksize + (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0))) :
            double(ratecontrol_packets_in_1ms);
          const std::pair pacing_source {link_bps, link_interface_id};
          // Route probes can alternate between a link speed and the fallback on
          // successive refreshes. Rate-limit changes without logging each probe.
          if (wire_timeline_state.logged_pacing != pacing_source &&
              (wire_timeline_state.last_pacing_log == std::chrono::steady_clock::time_point {} ||
               packet_pop_timestamp - wire_timeline_state.last_pacing_log >= 30s)) {
            wire_timeline_state.logged_pacing = pacing_source;
            wire_timeline_state.last_pacing_log = packet_pop_timestamp;
            BOOST_LOG(info) << "PyroWave pacing: "sv << session->localAddress << " -> "sv << session->video.peer.address()
                            << " via "sv << wire_timeline_state.cached_link_alias << ", " << link_interface_kind << ' ' << link_interface_id
                            << ", routed_link_bps "sv << link_bps << (link_bps ? "" : " (fallback: frame/bitrate demand)")
                            << ", "sv << reported_packets_per_ms << " packets/ms at "sv << wire_bytes << " wire bytes ("sv
                            << reported_packets_per_ms * wire_bytes * 8 / 1000 << " Mbps), payload "sv << payload_blocksize
                            << " bytes, stream "sv << stream_kbps << " kbps at "sv << monitor.framerate << " fps, pace "sv
                            << (monitor.pyrowave_peer_pace_bps ?
                                  "client-calibrated " + std::to_string(monitor.pyrowave_peer_pace_bps / 1'000'000) + " Mbps" :
                                  std::string("default 80% of link"))
                            << (pacing_ceiling > 0 ? ", operator UDP ceiling " + std::to_string(pacing_ceiling) + " kbps" : std::string {});
          }
        } else if (session->video.adaptive_pacing_enabled) {
          // The ceiling is today's fixed pace, so a stream that settles at it
          // behaves exactly as with the option off.
          const auto &monitor = session->config.monitor;
          const auto stream_kbps = session->video.pacing_bitrate_kbps.load(std::memory_order_relaxed);
          const auto ip_header_bytes = session->video.peer.address().is_v6() ? 40u : 20u;
          const auto wire_bytes = blocksize + 38 + ip_header_bytes + 8 +
                                  (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          auto ceiling_bps = std::uint64_t(ratecontrol_packets_in_1ms) * wire_bytes * 8000;
          // Pollo's operator limit counts UDP datagrams; the controller counts
          // full wire bytes. Preserve the hard limit in both rate selection and
          // cumulative deadlines, without raising it to cover stream demand.
          if (pacing_ceiling > 0) {
            const auto datagram_bytes = blocksize + (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
            const auto operator_wire_bps = std::uint64_t(pacing_ceiling) * 1000 * wire_bytes / datagram_bytes;
            ceiling_bps = std::min(ceiling_bps, operator_wire_bps);
          }
          const auto needed_bps = pacing::nominal_wire_demand_bps(
            stream_kbps,
            monitor.framerate,
            frame_header_size,
            payload_blocksize,
            wire_bytes,
            // The configured value: oversized frames zero fecPercentage for
            // themselves only and must not move the controller's wire floor.
            config::stream.fec_percentage,
            min_parity_shards
          );
          pacing::adaptive_pacing_events_t events;
          pacing::adaptive_pacing_snapshot_t snapshot;
          std::uint64_t rate_bps;
          {
            std::lock_guard lg {session->video.adaptive_pacing_mutex};
            rate_bps = session->video.adaptive_pacing.rate(ceiling_bps, needed_bps, std::uint32_t(std::max(stream_kbps, 0)));
            events = session->video.adaptive_pacing.take_events();
            if (events.any()) {
              snapshot = session->video.adaptive_pacing.snapshot();
            }
          }
          if (events.any()) {
            log_adaptive_pacing(events, snapshot, 0);
          }
          // Deadlines follow the exact rate; whole packets per millisecond
          // only bound the burst between waits.
          adaptive_pace = pacing::packet_pace_t::at_rate(rate_bps, wire_bytes);
          ratecontrol_packets_in_1ms = adaptive_pace->packets_per_ms;
        }

        if (!pyrowave_session && (config::stream.pacing_batch_demand_limit || config::stream.pacing_group_demand_limit)) {
          const auto &monitor = session->config.monitor;
          const auto stream_kbps = session->video.pacing_bitrate_kbps.load(std::memory_order_relaxed);
          const auto ip_header_bytes = session->video.peer.address().is_v6() ? 40u : 20u;
          const auto wire_bytes = blocksize + 38 + ip_header_bytes + 8 +
                                  (session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          ordinary_batch_quantum_packets = pacing::packets_per_ms(
            0,
            stream_kbps,
            payload_blocksize,
            wire_bytes,
            pacing_frame_packets,
            monitor.framerate,
            0
          );
        }

        std::optional<pacing::packet_pace_t> ordinary_group_pace;
        if (!pyrowave_session && config::stream.pacing_group_demand_limit) {
          ordinary_group_pace = pacing::packet_pace_t::fixed(ordinary_batch_quantum_packets);
          ratecontrol_packets_in_1ms = adaptive_pace ?
            std::min(ratecontrol_packets_in_1ms, ordinary_batch_quantum_packets) : ordinary_batch_quantum_packets;
        }
        const auto ratecontrol_pace = adaptive_pace.value_or(
          ordinary_group_pace.value_or(pacing::packet_pace_t::fixed(ratecontrol_packets_in_1ms)));

        // Send less than 64K in a single batch.
        // On Windows, batches above 64K seem to bypass SO_SNDBUF regardless of its size,
        // appear in "Other I/O" and begin waiting for interrupts.
        // This gives inconsistent performance so we'd rather avoid it.
        size_t max_batch_size_bytes = 64 * 1024;
        const auto prefix_size = session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0;
        const auto datagram_size = blocksize + prefix_size;
        max_batch_size_bytes = pyrowave_session ?
                                 std::min(max_batch_size_bytes, ratecontrol_packets_in_1ms * datagram_size) :
                                 std::min<size_t>(max_batch_size_bytes, (size_t) config::stream.video_max_batch_size_kb * 1024);
        if (!pyrowave_session && (config::stream.pacing_batch_demand_limit || config::stream.pacing_group_demand_limit)) {
          max_batch_size_bytes = pacing::max_batch_bytes(max_batch_size_bytes, ordinary_batch_quantum_packets, datagram_size);
        }
        if (session->video.adaptive_pacing_enabled) {
          max_batch_size_bytes = pacing::max_batch_bytes(max_batch_size_bytes, ratecontrol_packets_in_1ms, datagram_size);
        }
        if (pacing_ceiling > 0) {
          max_batch_size_bytes = std::min(max_batch_size_bytes, capped_batch_packets * datagram_size);
        }

        // Encryption adds a prefix to every datagram. Omitting it here lets a
        // nominally 64 KiB batch cross the Windows buffering threshold.
        const auto send_batch_size = video_send_batch_size(blocksize, prefix_size, max_batch_size_bytes);

        const auto frame_pacing_delay = [&](std::uint64_t packets_sent) {
          auto automatic_delay = ratecontrol_pace.offset(packets_sent);
          if (ordinary_group_pace) {
            automatic_delay = std::max(automatic_delay, ordinary_group_pace->offset(packets_sent));
          }
          if (pacing_ceiling == 0) {
            return automatic_delay;
          }
          const auto capped_delay = std::chrono::nanoseconds(video_pacing_delay_ns(packets_sent, datagram_size, pacing_ceiling));
          return (pyrowave_session || adaptive_pace || ordinary_group_pace) ? std::max(automatic_delay, capped_delay) : capped_delay;
        };

        // Don't ignore the last ratecontrol group of the previous frame
        auto ratecontrol_frame_start = std::max(ratecontrol_next_frame_start, std::chrono::steady_clock::now());

        size_t ratecontrol_frame_packets_sent = 0;
        size_t ratecontrol_group_packets_sent = 0;

        // RTP uses the paced presentation timestamp, while the remaining
        // timeline points below use actual host processing/send times. Keeping
        // both lets a client trace distinguish a source gap from a frame held
        // after capture.
        bool frame_is_dupe = false;
        if (!packet->frame_timestamp) {
          packet->frame_timestamp = ratecontrol_next_frame_start;
          frame_is_dupe = true;
        }
#ifdef _WIN32
        else {
          // WGC composition times sit on the virtual display's refresh grid.
          // Place the frame by the game's present cadence now that ETW has
          // had the encode time to deliver those presents.
          packet->frame_timestamp = platf::dxgi::present_timing::refine_send_timestamp(*packet->frame_timestamp);
        }
#endif
#if defined(_WIN32) || defined(__linux__)
        // A repeat sent during a capture stall can have a newer stamp than
        // the recovered image's source time. Advance only the RTP wire clock
        // in that case and keep the source stamp for timing diagnostics.
        using rtp_tick = std::chrono::duration<std::int64_t, std::ratio<1, 90000>>;
        frame_rtp_tick = std::chrono::round<rtp_tick>(*packet->frame_timestamp - video_epoch).count();
        if (session->video.last_sent_rtp_tick && frame_rtp_tick <= *session->video.last_sent_rtp_tick) {
          frame_rtp_tick = *session->video.last_sent_rtp_tick + 1;
        }
        const auto timestamp = static_cast<std::uint32_t>(frame_rtp_tick);
#else
        using rtp_tick = std::chrono::duration<uint32_t, std::ratio<1, 90000>>;
        const uint32_t timestamp = std::chrono::round<rtp_tick>(*packet->frame_timestamp - video_epoch).count();
#endif

        // PyroWave record framing: flag the shards that start with a record, where a
        // client that lost a record header resumes parsing.
        const auto record_starts = critical_shards ?
                                     pyrowave::policy::record_start_shards({packet->data(), packet->data_size()}, payload_blocksize, frame_header_size) :
                                     std::vector<bool> {};
        std::size_t block_first_shard = 0;

        // Send burst diagnostics for frame_burst_logger.
        std::optional<std::chrono::steady_clock::time_point> burst_first_send;
        std::chrono::steady_clock::time_point burst_last_return;
        double burst_sleep_ms = 0.0;
        double burst_send_ms = 0.0;
        double burst_max_send_ms = 0.0;
        std::size_t burst_fallback_batches = 0;

        auto blockIndex = 0;
        std::for_each(fec_blocks_begin, fec_blocks_end, [&](std::string_view &current_payload) {
          auto packets = (current_payload.size() + (blocksize - 1)) / blocksize;

          for (int x = 0; x < packets; ++x) {
            auto *inspect = (video_packet_raw_t *) &current_payload[x * blocksize];

            inspect->packet.frameIndex = (uint32_t) packet->frame_index();
            inspect->packet.streamPacketIndex = ((uint32_t) lowseq + x) << 8;

            // Match multiFecFlags with Moonlight
            inspect->packet.multiFecFlags = 0x10;
            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);

            inspect->packet.flags = FLAG_CONTAINS_PIC_DATA;
            if (x == 0) {
              inspect->packet.flags |= FLAG_SOF;
            }
            if (block_first_shard + x < record_starts.size() && record_starts[block_first_shard + x]) {
              inspect->packet.extraFlags |= pyrowave::protocol::EXTRA_FLAG_RECORD_START;
            }
            if (x == packets - 1) {
              inspect->packet.flags |= FLAG_EOF;
            }
          }

          frame_fec_latency_logger.first_point_now();
          // If video encryption is enabled, we allocate space for the encryption header before each shard
          auto shards = fec::encode(current_payload, blocksize, fec_block_percentages[blockIndex], min_parity_shards, session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          frame_fec_latency_logger.second_point_now_and_log();

          // Reserve the entire block before any packet can enter the socket.
          // An aborted frame must not reuse sequence numbers already sent.
          session->video.lowseq = lowseq + shards.size();

          auto peer_address = session->video.peer.address();
          auto batch_info = platf::batched_send_info_t {
            shards.headers.begin(),
            shards.prefixsize,
            shards.payload_buffers,
            shards.blocksize,
            0,
            0,
            (uintptr_t) sock.native_handle(),
            peer_address,
            session->video.peer.port(),
            session->localAddress,
          };
          batch_info.send_cancelled = send_cancelled;

          size_t next_shard_to_send = 0;

          // set FEC info now that we know for sure what our percentage will be for this frame
          for (auto x = 0; x < shards.size(); ++x) {
            auto *inspect = (video_packet_raw_t *) shards.data(x);

            inspect->packet.fecInfo =
              (uint32_t) (x << 12 |
                          shards.data_shards << 22 |
                          shards.percentage << 4);

            inspect->rtp.header = 0x80 | FLAG_EXTENSION;
            inspect->rtp.sequenceNumber = util::endian::big<uint16_t>(lowseq + x);
            inspect->rtp.timestamp = util::endian::big<uint32_t>(timestamp);

            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);
            inspect->packet.frameIndex = (uint32_t) packet->frame_index();

            // Encrypt this shard if video encryption is enabled
            if (session->video.cipher) {
              // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
              // Section 8.2.1. The sequence number is our "invocation" field and the 'V' in the
              // high bytes is the "fixed" field. Because each client provides their own unique
              // key, our values in the fixed field need only uniquely identify each independent
              // use of the client's key with AES-GCM in our code.
              //
              // The IV counter is 64 bits long which allows for 2^64 encrypted video packets
              // to be sent to each client before the IV repeats.
              std::copy_n((uint8_t *) &session->video.gcm_iv_counter, sizeof(session->video.gcm_iv_counter), std::begin(iv));
              iv[11] = 'V';  // Video stream
              session->video.gcm_iv_counter++;

              // Encrypt the target buffer in place
              auto *prefix = (video_packet_enc_prefix_t *) shards.prefix(x);
              prefix->frameNumber = (std::uint32_t) packet->frame_index();
              std::copy(std::begin(iv), std::end(iv), prefix->iv);
              session->video.cipher->encrypt(std::string_view {(char *) inspect, (size_t) blocksize}, prefix->tag, (uint8_t *) inspect, &iv);
            }

            if (x - next_shard_to_send + 1 >= send_batch_size ||
                x + 1 == shards.size()) {
              if (send_cancelled()) {
                throw video_send_failed_t {true, unsigned(blockIndex), 0};
              }
              // Do pacing within the frame.
              // Also trigger pacing before the first send_batch() of the frame
              // to account for the last send_batch() of the previous frame.
              if (pacing_ceiling > 0 || ratecontrol_group_packets_sent >= ratecontrol_packets_in_1ms ||
                  ratecontrol_frame_packets_sent == 0) {
                auto due = ratecontrol_frame_start + frame_pacing_delay(ratecontrol_frame_packets_sent);

                auto now = std::chrono::steady_clock::now();
                if (now < due) {
                  auto sleep_time = due - now;
                  ratecontrol_sleep_logger.collect_and_log(std::chrono::duration<double, std::milli>(sleep_time).count());
                  const auto sleep_start = std::chrono::steady_clock::now();
                  if (pacing_ceiling > 0) {
                    if (!wait_for_video_pacing(due, [] { return std::chrono::steady_clock::now(); },
                          [&](auto delay) { timer->sleep_for(delay); }, send_cancelled)) {
                      throw video_send_failed_t {true, unsigned(blockIndex), 0};
                    }
                  } else {
                    timer->sleep_for(sleep_time);
                  }
                  if (burst_first_send) {
                    burst_sleep_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sleep_start).count();
                  }
                } else {
                  ratecontrol_late_logger.collect_and_log(std::chrono::duration<double, std::milli>(now - due).count());
                }

                ratecontrol_group_packets_sent = 0;
              }

              size_t current_batch_size = x - next_shard_to_send + 1;
              ratecontrol_batch_packets_logger.collect_and_log((double) current_batch_size);
              batch_info.block_offset = next_shard_to_send;
              batch_info.block_count = current_batch_size;

              frame_send_batch_latency_logger.first_point_now();
              const auto send_start = std::chrono::steady_clock::now();
              if (!burst_first_send) {
                burst_first_send = send_start;
              }
              int datagram_error = 0;
              const auto send_result = send_video_batch(
                current_batch_size,
                batch_info.allow_fallback,
                [&] {
                  const bool sent = platf::send_batch(batch_info);
#ifdef _WIN32
                  segmented_would_block = batch_info.segmented_send_would_block;
#endif
                  return sent;
                },
                [&](std::size_t y) {
                  auto send_info = platf::send_info_t {
                    shards.prefix(next_shard_to_send + y),
                    shards.prefixsize,
                    shards.data(next_shard_to_send + y),
                    shards.blocksize,
                    (uintptr_t) sock.native_handle(),
                    peer_address,
                    session->video.peer.port(),
                    session->localAddress,
                  };
                  send_info.send_cancelled = send_cancelled;
                  send_info.retry_on_pressure = !send_individually;
                  const bool sent = platf::send(send_info);
                  datagram_error = send_info.socket_error;
                  return sent;
                },
                send_cancelled,
                send_individually
              );
              burst_fallback_batches += send_result.used_fallback;
              frame_packets_accepted += send_result.packets_accepted;
              ratecontrol_group_packets_sent += send_result.packets_accepted;
              ratecontrol_frame_packets_sent += send_result.packets_accepted;
              // Keep pacing debt from accepted batches even if this block or
              // frame aborts before its final shard.
              ratecontrol_next_frame_start = ratecontrol_frame_start +
                                             frame_pacing_delay(ratecontrol_frame_packets_sent);
              if (!send_result.sent) {
                throw video_send_failed_t {
                  send_result.cancelled,
                  unsigned(blockIndex),
                  send_result.packets_accepted,
                  current_batch_size,
                  send_result.used_fallback,
                  send_individually ? 0 : batch_info.socket_error,
                  datagram_error,
                };
              }
              frame_send_batch_latency_logger.second_point_now_and_log();
              burst_last_return = std::chrono::steady_clock::now();
              const double send_ms = std::chrono::duration<double, std::milli>(burst_last_return - send_start).count();
              burst_send_ms += send_ms;
              burst_max_send_ms = std::max(burst_max_send_ms, send_ms);

              next_shard_to_send = x + 1;
            }
          }

          // remember this in case the next frame comes immediately
          ratecontrol_next_frame_start = ratecontrol_frame_start +
                                         frame_pacing_delay(ratecontrol_frame_packets_sent);
          ratecontrol_frame_packets_logger.collect_and_log((double) ratecontrol_frame_packets_sent);

          frame_network_latency_logger.second_point_now_and_log();

          BOOST_LOG(verbose) << "Sent Frame seq ["sv << packet->frame_index() << "] pts ["sv << timestamp
                             << "] shards ["sv << shards.size() << "/"sv << shards.percentage << "%]"sv
                             << (frame_is_dupe ? " Dupe" : "")
                             << (packet->is_idr() ? " Key" : "")
                             << (packet->after_ref_frame_invalidation ? " RFI" : "");

          ++blockIndex;
          block_first_shard += shards.data_shards;
          lowseq += shards.size();
        });

        session->video.lowseq = lowseq;

        if (burst_first_send) {
          const double burst_ms = std::chrono::duration<double, std::milli>(burst_last_return - *burst_first_send).count();
          frame_burst_logger.collect_and_log(burst_ms);
          const std::size_t burst_bytes = ratecontrol_frame_packets_sent * datagram_size;
          const double burst_mbps = burst_ms > 0.0 ? burst_bytes * 8.0 / burst_ms / 1000.0 : 0.0;
          if (ratecontrol_frame_packets_sent >= 100) {
            frame_burst_rate_logger.collect_and_log(burst_mbps);
            const auto now = std::chrono::steady_clock::now();
            if (now >= next_burst_detail_log) {
              next_burst_detail_log = now + 1s;
              // Under adaptive pacing the packets/ms quantum only bounds bursts;
              // the deadlines follow the applied rate.
              const auto pacing_detail = adaptive_pace ?
                                           std::to_string(ratecontrol_pace.applied_bps() / 1'000) + " kbps, bursts up to " +
                                             std::to_string(ratecontrol_packets_in_1ms) + " packets" :
                                           std::to_string(pacing_ceiling > 0 ?
                                             (pyrowave_session ? std::min(double(ratecontrol_packets_in_1ms), double(pacing_ceiling) / 8 / datagram_size) : double(pacing_ceiling) / 8 / datagram_size) :
                                             double(ratecontrol_packets_in_1ms)) + " packets/ms";
              BOOST_LOG(debug) << "Network: frame "sv << packet->frame_index() << " send burst "sv << burst_ms << " ms for "sv
                               << ratecontrol_frame_packets_sent << " packets ("sv << burst_bytes << " UDP payload bytes, "sv
                               << burst_mbps << " Mbps); paced sleep "sv << burst_sleep_ms << " ms, in send_batch() "sv
                               << burst_send_ms << " ms (longest "sv << burst_max_send_ms << " ms), fallback batches "sv
                               << burst_fallback_batches << ", pacing "sv << pacing_detail
                               << (pacing_ceiling > 0 ? ", operator UDP ceiling " + std::to_string(pacing_ceiling) + " kbps" : std::string {});
            }
          }
        }

        const auto send_complete_timestamp = std::chrono::steady_clock::now();
#ifdef __linux__
        {
          const auto source_timestamp = packet->capture_timestamp.value_or(*packet->frame_timestamp);
          const auto source_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   source_timestamp.time_since_epoch()
          ).count();
          const auto send_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 send_complete_timestamp.time_since_epoch()
          ).count();
          const auto wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::system_clock::now().time_since_epoch()
          ).count();
          drm_timing_trace::write([&](auto &trace) {
            trace << "kind=rtp frame=" << packet->frame_index();
            if (frame_is_dupe) {
              trace << " timestamp_source=synthetic synthetic_ns=" << source_ns;
            } else if (packet->capture_timestamp) {
              trace << " timestamp_source=drm raw_ns=" << source_ns;
            } else {
              trace << " timestamp_source=frame_fallback frame_ns=" << source_ns;
            }
            trace << " rtp=" << timestamp;
            if (frame_is_dupe) {
              // Duplicate packets have a synthetic RTP timestamp.
            } else if (wire_timeline_state.previous_frame) {
              trace << " previous_rtp=" << wire_timeline_state.previous_frame->rtp_timestamp
                    << " delta=" << static_cast<std::uint32_t>(timestamp - wire_timeline_state.previous_frame->rtp_timestamp);
            } else {
              trace << " previous_rtp=none delta=none";
            }
            trace << " send_ns=" << send_ns << " wall_ns=" << wall_ns;
          });
        }
#endif
        if (!frame_is_dupe) {
          const wire_timeline_frame_t current_wire_frame {
            .frame_index = packet->frame_index(),
            .rtp_timestamp = timestamp,
            // Capture time is raw; frame_timestamp may have been moved by
            // transport pacing and can hide an actual capture gap.
            .source_timestamp = packet->capture_timestamp.value_or(*packet->frame_timestamp),
            .host_processing_timestamp = packet->host_processing_timestamp,
            .packet_enqueue_timestamp = packet->packet_enqueue_timestamp,
            .packet_pop_timestamp = packet_pop_timestamp,
            .send_complete_timestamp = send_complete_timestamp,
          };

          // A reused session address or a restarted frame sequence must not be
          // joined to stale state from an older stream.
          if (wire_timeline_state.previous_frame &&
              current_wire_frame.frame_index <= wire_timeline_state.previous_frame->frame_index) {
            wire_timeline_state = wire_timeline_state_t {.window_started = send_complete_timestamp};
          }

          if (wire_timeline_state.previous_frame) {
            const auto &previous_wire_frame = *wire_timeline_state.previous_frame;
            const auto source_gap = current_wire_frame.source_timestamp - previous_wire_frame.source_timestamp;
            if (source_gap >= 40ms) {
              if (send_complete_timestamp - wire_timeline_state.window_started >= 10s) {
                if (wire_timeline_state.suppressed != 0) {
                  BOOST_LOG(debug) << "Host video gap timeline: suppressed="sv << wire_timeline_state.suppressed
                                   << " events in the previous rate-limit window"sv;
                }
                wire_timeline_state.window_started = send_complete_timestamp;
                wire_timeline_state.lines = 0;
                wire_timeline_state.suppressed = 0;
              }

              if (wire_timeline_state.lines < 8) {
                const auto elapsed_ms = [](auto end, auto start) {
                  return std::chrono::duration<double, std::milli>(end - start).count();
                };
                const auto host_age_ms = [&](const wire_timeline_frame_t &frame) {
                  return frame.host_processing_timestamp ?
                           elapsed_ms(frame.packet_enqueue_timestamp, *frame.host_processing_timestamp) :
                           -1.0;
                };
                BOOST_LOG(debug)
                  << "Host video gap timeline: source_gap="sv << elapsed_ms(
                       current_wire_frame.source_timestamp,
                       previous_wire_frame.source_timestamp
                     )
                  << "ms prev={frame="sv << previous_wire_frame.frame_index
                  << ",rtp="sv << previous_wire_frame.rtp_timestamp
                  << ",source_to_enqueue="sv << elapsed_ms(
                       previous_wire_frame.packet_enqueue_timestamp,
                       previous_wire_frame.source_timestamp
                     )
                  << "ms,host_to_enqueue="sv << host_age_ms(previous_wire_frame)
                  << "ms,queue="sv << elapsed_ms(
                       previous_wire_frame.packet_pop_timestamp,
                       previous_wire_frame.packet_enqueue_timestamp
                     )
                  << "ms,pop_to_send="sv << elapsed_ms(
                       previous_wire_frame.send_complete_timestamp,
                       previous_wire_frame.packet_pop_timestamp
                     )
                  << "ms} curr={frame="sv << current_wire_frame.frame_index
                  << ",rtp="sv << current_wire_frame.rtp_timestamp
                  << ",source_to_enqueue="sv << elapsed_ms(
                       current_wire_frame.packet_enqueue_timestamp,
                       current_wire_frame.source_timestamp
                     )
                  << "ms,host_to_enqueue="sv << host_age_ms(current_wire_frame)
                  << "ms,queue="sv << elapsed_ms(
                       current_wire_frame.packet_pop_timestamp,
                       current_wire_frame.packet_enqueue_timestamp
                     )
                  << "ms,pop_to_send="sv << elapsed_ms(
                       current_wire_frame.send_complete_timestamp,
                       current_wire_frame.packet_pop_timestamp
                     )
                  << "ms}"sv;
                ++wire_timeline_state.lines;
              } else {
                ++wire_timeline_state.suppressed;
              }
            }
          }
          wire_timeline_state.previous_frame = current_wire_frame;
        }

#ifdef _WIN32
        if (send_fallback.frame_sent(send_individually, std::chrono::steady_clock::now())) {
          BOOST_LOG(info) << "Windows video UDP: individual sends recovered a frame after segmented sends would block"sv;
        }
#endif
        // Update per-session performance counters
        session->stats.frames_sent.fetch_add(1, std::memory_order_relaxed);
        session->stats.last_frame_index.store(packet->frame_index(), std::memory_order_relaxed);
      } catch (const video_send_failed_t &e) {
        // A failed frame is not a successful delivery. Keep the next frame's
        // sequence reservation, omit frame-success counters and avoid the generic
        // exception path's 100 ms sleep for temporary socket pressure.
        if (!e.cancelled) {
          session->stats.video_send_failures.fetch_add(1, std::memory_order_relaxed);
          auto &video = session->video;
          ++video.failed_video_frames_since_log;
          const auto now = std::chrono::steady_clock::now();
#ifdef _WIN32
          send_fallback.frame_failed(send_individually, segmented_would_block, now);
#endif
          if (now >= video.next_send_failure_log) {
            const auto send_path = send_individually ? "individual"sv :
                                   e.used_fallback   ? "batch fallback"sv :
                                                       "batch"sv;
            BOOST_LOG(warning) << "Video frame send aborted: frame="sv << packet->frame_index()
                               << "; block="sv << e.block
                               << "; packets accepted in failed batch="sv << e.packets_accepted
                               << "; failed frames since previous report="sv << video.failed_video_frames_since_log
                               << "; session="sv << session->launch_session_id
                               << "; send path="sv << send_path
                               << "; batch packets="sv << e.batch_packets
                               << "; batch socket error="sv << (e.batch_error ? std::to_string(e.batch_error) : "n/a")
                               << "; datagram socket error="sv << (e.datagram_error ? std::to_string(e.datagram_error) : "n/a");
            video.failed_video_frames_since_log = 0;
            video.next_send_failure_log = now + 5s;
          }
        }
      } catch (const std::exception &e) {
#ifdef _WIN32
        send_fallback.frame_failed(send_individually, false, std::chrono::steady_clock::now());
#endif
        BOOST_LOG(error) << "Broadcast video failed "sv << e.what();
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

  void audioBroadcastThread(udp::socket &sock) {
    auto shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);

    audio_packet_t audio_packet;
    fec::rs_t rs {reed_solomon_new(RTPA_DATA_SHARDS, RTPA_FEC_SHARDS)};
    crypto::aes_t iv(16);

    // For unknown reasons, the RS parity matrix computed by our RS implementation
    // doesn't match the one Nvidia uses for audio data. I'm not exactly sure why,
    // but we can simply replace it with the matrix generated by OpenFEC which
    // works correctly. This is possible because the data and FEC shard count is
    // constant and known in advance.
    const unsigned char parity[] = {0x77, 0x40, 0x38, 0x0e, 0xc7, 0xa7, 0x0d, 0x6c};
    memcpy(rs.get()->p, parity, sizeof(parity));

    audio_packet.rtp.header = 0x80;
    audio_packet.rtp.packetType = 97;
    audio_packet.rtp.ssrc = 0;

    // Audio traffic is sent on this thread
    platf::set_thread_name("stream::audioBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    while (auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }

      TUPLE_2D_REF(channel_data, packet_data, *packet);
      auto channel = static_cast<audio_channel_t *>(channel_data.get());
      if (!channel) {
        continue;
      }
      std::lock_guard send_guard {channel->mutex};
      auto session = channel->session;
      if (!session) {
        continue;
      }

      auto sequenceNumber = session->audio.sequenceNumber;
      auto timestamp = session->audio.timestamp;

      *(std::uint32_t *) iv.data() = util::endian::big<std::uint32_t>(session->audio.avRiKeyId + sequenceNumber);

      auto &shards_p = session->audio.shards_p;

      audio_packet.rtp.sequenceNumber = util::endian::big(sequenceNumber);
      audio_packet.rtp.timestamp = util::endian::big(timestamp);

      auto peer_address = session->audio.peer.address();
      try {
        auto bytes = encode_and_write_audio(
          session->config.encryptionFlagsEnabled & SS_ENC_AUDIO,
          packet_data,
          shards_p[sequenceNumber % RTPA_DATA_SHARDS],
          MAX_AUDIO_PACKET_BUFFER_SIZE,
          [&session, &iv](std::string_view plaintext, std::uint8_t *destination) {
            return session->audio.cipher.encrypt(plaintext, destination, &iv);
          },
          [&](const std::uint8_t *data, std::size_t size) {
            auto send_info = platf::send_info_t {
              (const char *) &audio_packet,
              sizeof(audio_packet),
              (const char *) data,
              size,
              (uintptr_t) sock.native_handle(),
              peer_address,
              session->audio.peer.port(),
              session->localAddress,
            };
            platf::send(send_info);
          }
        );
        if (bytes < 0) {
          BOOST_LOG(error) << "Couldn't encode audio packet"sv;
          break;
        }

        BOOST_LOG(verbose) << "Audio [seq "sv << sequenceNumber << ", pts "sv << timestamp << "] ::  send..."sv;

        session->audio.sequenceNumber++;
        session->audio.timestamp += session->config.audio.packetDuration;

        auto &fec_packet = session->audio.fec_packet;
        // initialize the FEC header at the beginning of the FEC block
        if (sequenceNumber % RTPA_DATA_SHARDS == 0) {
          fec_packet.fecHeader.baseSequenceNumber = util::endian::big(sequenceNumber);
          fec_packet.fecHeader.baseTimestamp = util::endian::big(timestamp);
        }

        // generate parity shards at the end of the FEC block
        if ((sequenceNumber + 1) % RTPA_DATA_SHARDS == 0) {
          reed_solomon_encode(rs.get(), shards_p.begin(), RTPA_TOTAL_SHARDS, bytes);

          for (auto x = 0; x < RTPA_FEC_SHARDS; ++x) {
            fec_packet.rtp.sequenceNumber = util::endian::big<std::uint16_t>(sequenceNumber + x + 1);
            fec_packet.fecHeader.fecShardIndex = x;

            auto send_info = platf::send_info_t {
              (const char *) &fec_packet,
              sizeof(fec_packet),
              (const char *) shards_p[RTPA_DATA_SHARDS + x],
              (size_t) bytes,
              (uintptr_t) sock.native_handle(),
              peer_address,
              session->audio.peer.port(),
              session->localAddress,
            };
            platf::send(send_info);
            BOOST_LOG(verbose) << "Audio FEC ["sv << (sequenceNumber & ~(RTPA_DATA_SHARDS - 1)) << ' ' << x << "] ::  send..."sv;
          }
        }
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Broadcast audio failed "sv << e.what();
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

  auto broadcast_packet_queues() {
    return broadcast_runtime::packet_queues<video::packet_t, audio::packet_t>(
      mail::man,
      mail::broadcast_shutdown,
      mail::video_packets,
      mail::audio_packets
    );
  }

  int start_broadcast(broadcast_ctx_t &ctx) {
    // Keep the reset queues and shutdown post alive through worker startup.
    auto packet_queues = broadcast_packet_queues().reset_for_start();

    auto address_family = net::af_from_enum_string(config::sunshine.address_family);
    auto control_port = net::map_port(CONTROL_PORT);
    auto video_port = net::map_port(VIDEO_STREAM_PORT);
    auto audio_port = net::map_port(AUDIO_STREAM_PORT);

    // Parse the bind address up front so the socket protocol can follow the
    // actual endpoint family. An IPv4 bind_address must open IPv4 sockets even
    // when address_family is set to "both".
    boost::system::error_code ec;
    auto bind_addr_str = net::get_bind_address(address_family);
    const auto bind_addr = boost::asio::ip::make_address(bind_addr_str, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Invalid bind address: "sv << bind_addr_str << " - " << ec.message();
      return -1;
    }
    auto protocol = net::udp_protocol_for_address(bind_addr);

    if (ctx.control_server.bind(address_family, control_port)) {
      BOOST_LOG(error) << "Couldn't bind Control server to port ["sv << control_port << "], likely another process already bound to the port"sv;

      return -1;
    }

    ctx.video_sock.open(protocol, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't open socket for Video server: "sv << ec.message();

      return -1;
    }

    // Set video socket send buffer size (SO_SENDBUF) to 1MB
    try {
      ctx.video_sock.set_option(boost::asio::socket_base::send_buffer_size(1024 * 1024));
    } catch (...) {
      BOOST_LOG(error) << "Failed to set video socket send buffer size (SO_SENDBUF)";
    }

    ctx.video_sock.bind(udp::endpoint(bind_addr, video_port), ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't bind Video server to port ["sv << video_port << "]: "sv << ec.message();

      return -1;
    }

#ifdef _WIN32
    // Windows IOCP receives don't make the socket nonblocking. Raw WSASendMsg()
    // must return on buffer pressure so the broadcast thread can apply its
    // retry deadline instead of waiting indefinitely inside the send call.
    ctx.video_sock.native_non_blocking(true, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't make Video server nonblocking: "sv << ec.message();
      return -1;
    }
#endif

    ctx.audio_sock.open(protocol, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't open socket for Audio server: "sv << ec.message();

      return -1;
    }

    ctx.audio_sock.bind(udp::endpoint(bind_addr, audio_port), ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't bind Audio server to port ["sv << audio_port << "]: "sv << ec.message();

      return -1;
    }

#ifdef _WIN32
    // Audio uses the same raw Winsock sender and bounded pressure retry.
    ctx.audio_sock.native_non_blocking(true, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't make Audio server nonblocking: "sv << ec.message();
      return -1;
    }
#endif

    ctx.message_queue_queue = std::make_shared<message_queue_queue_t::element_type>(30);

    // Restart the io_context in case it was stopped from a previous session.
    // After calling stop(), restart() must be called before run() will work again.
    ctx.io_context.restart();

    ctx.video_thread = std::thread {videoBroadcastThread, std::ref(ctx.video_sock)};
    ctx.audio_thread = std::thread {audioBroadcastThread, std::ref(ctx.audio_sock)};
    ctx.control_thread = std::thread {controlBroadcastThread, &ctx.control_server};

    ctx.recv_thread = std::thread {recvThread, std::ref(ctx)};

    return 0;
  }

  void end_broadcast(broadcast_ctx_t &ctx) {
    struct transport_t final: broadcast_runtime::transport_t {
      broadcast_ctx_t &ctx;

      explicit transport_t(broadcast_ctx_t &ctx):
          ctx {ctx} {
      }

      void stop_receiving() override {
        ctx.message_queue_queue->stop();
        ctx.io_context.stop();
      }

      void close_sockets() override {
        ctx.video_sock.close();
        ctx.audio_sock.close();
      }

      void join(broadcast_runtime::worker_e worker) override {
        switch (worker) {
          case broadcast_runtime::worker_e::receive:
            BOOST_LOG(debug) << "Waiting for main listening thread to end..."sv;
            ctx.recv_thread.join();
            break;
          case broadcast_runtime::worker_e::video:
            BOOST_LOG(debug) << "Waiting for main video thread to end..."sv;
            ctx.video_thread.join();
            break;
          case broadcast_runtime::worker_e::audio:
            BOOST_LOG(debug) << "Waiting for main audio thread to end..."sv;
            ctx.audio_thread.join();
            break;
          case broadcast_runtime::worker_e::control:
            BOOST_LOG(debug) << "Waiting for main control thread to end..."sv;
            ctx.control_thread.join();
            break;
        }
      }
    } transport {ctx};

    broadcast_packet_queues().stop_and_join(transport);
    BOOST_LOG(debug) << "All broadcasting threads ended"sv;
  }

  int recv_ping(session_t *session, decltype(broadcast)::ptr_t ref, socket_e type, std::string_view expected_payload, udp::endpoint &peer, std::chrono::milliseconds timeout) {
    auto messages = std::make_shared<message_queue_t::element_type>(30);
    av_session_id_t session_id = std::string {expected_payload};

    auto &recv_counter = type == socket_e::video ? ref->video_recv_count : ref->audio_recv_count;
    const auto recv_baseline = recv_counter.load(std::memory_order_relaxed);

    // Only allow matches on the peer address for legacy clients
    if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
      ref->message_queue_queue->raise(type, peer.address(), messages);
    }
    ref->message_queue_queue->raise(type, session_id, messages);

    auto fg = util::fail_guard([&]() {
      messages->stop();

      // remove message queue from session
      if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
        ref->message_queue_queue->raise(type, peer.address(), nullptr);
      }
      ref->message_queue_queue->raise(type, session_id, nullptr);
    });

    const auto type_str = type == socket_e::video ? "video"sv : "audio"sv;
    auto start_time = std::chrono::steady_clock::now();
    auto current_time = start_time;

    // Wake periodically so a session stopped before its client pings (e.g. the
    // app ended during startup) releases this thread now instead of after the
    // full ping timeout. join() waits on this thread, and when the RTSP loop is
    // the joiner, every RTSP reply, including this launch's ANNOUNCE, waits too.
    constexpr auto stop_poll_interval = 100ms;
    while (current_time - start_time < config::stream.ping_timeout) {
      if (session->shutdown_event->peek()) {
        BOOST_LOG(info) << "Session stopped before the client's "sv << type_str << " ping arrived"sv;
        return -1;
      }

      auto delta_time = current_time - start_time;

      auto msg_opt = messages->pop(std::min<std::chrono::steady_clock::duration>(config::stream.ping_timeout - delta_time, stop_poll_interval));
      if (!msg_opt) {
        if (!messages->running()) {
          break;
        }
        current_time = std::chrono::steady_clock::now();
        continue;
      }

      TUPLE_2D_REF(recv_peer, msg, *msg_opt);
      if (msg.find(expected_payload) != std::string::npos) {
        // Match the new PING payload format
        BOOST_LOG(debug) << "Received ping [v2] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) && msg == "PING"sv) {
        // Match the legacy fixed PING payload only if the new type is not supported
        BOOST_LOG(debug) << "Received ping [v1] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else {
        BOOST_LOG(debug) << "Received non-ping from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
        current_time = std::chrono::steady_clock::now();
        continue;
      }

      // Update connection details.
      peer = recv_peer;
      return 0;
    }

    BOOST_LOG(error) << "Initial Ping Timeout"sv;

    const auto received = recv_counter.load(std::memory_order_relaxed) - recv_baseline;
    if (received == 0) {
      BOOST_LOG(error) << "No UDP datagrams reached the "sv << type_str << " socket while waiting for the client's ping. "sv
                       << "Inbound UDP is most likely being blocked before it reaches Sunshine. "sv
                       << "Check Windows Firewall, VPN clients with kill switches or LAN blocking "sv
                       << "(e.g. NordVPN, Private Internet Access - these filter traffic even while disconnected), "sv
                       << "and router/NAT port forwarding."sv;
    } else {
      BOOST_LOG(error) << received << " UDP datagram(s) reached the "sv << type_str << " socket, but none matched this session's ping. "sv
                       << "The client may be pinging from an unexpected address or with an unexpected payload."sv;
    }
    return -1;
  }

  void videoThread(session_t *session, video::config_t capture_config) {
    platf::set_thread_name("session::video");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    auto ref = broadcast.ref();
    const auto ping_error = recv_ping(session, ref, socket_e::video, session->video.ping_payload, session->video.peer, config::stream.ping_timeout);
    if (ping_error < 0) {
      return;
    }

    // Enable local prioritization and QoS tagging on video traffic if requested by the client
    auto address = session->video.peer.address();
    session->video.qos = platf::enable_socket_qos(ref->video_sock.native_handle(), address, session->video.peer.port(), platf::qos_data_type_e::video, session->config.videoQosType != 0);

    BOOST_LOG(debug) << "Start capturing Video"sv;
    video::capture(session->mail, std::move(capture_config), session);
  }

  void audioThread(session_t *session) {
    platf::set_thread_name("session::audio");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    auto ref = broadcast.ref();
    auto error = recv_ping(session, ref, socket_e::audio, session->audio.ping_payload, session->audio.peer, config::stream.ping_timeout);
    if (error < 0) {
      return;
    }

    // Enable local prioritization and QoS tagging on audio traffic if requested by the client
    auto address = session->audio.peer.address();
    session->audio.qos = platf::enable_socket_qos(ref->audio_sock.native_handle(), address, session->audio.peer.port(), platf::qos_data_type_e::audio, session->config.audioQosType != 0);

    session->audio.channel = std::make_shared<audio_channel_t>();
    session->audio.channel->session = session;
    BOOST_LOG(debug) << "Start capturing Audio"sv;
#ifdef __linux__
    // The session broker defers bounded audio cleanup until after the join watchdog.
    audio::capture(session->mail, session->config.audio, session->audio.channel, !session->audio_disabled, &session->audio_context_guard);
#else
    audio::capture(session->mail, session->config.audio, session->audio.channel, !session->audio_disabled);
#endif
  }

  namespace session {
    std::atomic_uint running_sessions;
    std::atomic_uint frame_limiter_sessions;
    std::atomic_uint teardown_sessions;
    std::atomic_uint cleanup_reservations;
    bool shared_platform_started;
    bool shared_runtime_cleanup_armed;
    bool shared_runtime_app_restore_dispatched;
    bool shared_runtime_force_display_revert_when_idle;
    bool shared_runtime_paused_restore_dispatched;
    std::optional<std::array<std::uint8_t, 16>> shared_runtime_virtual_display_guid_bytes;

    cleanup_reservation_t::cleanup_reservation_t() {
      cleanup_reservations.fetch_add(1, std::memory_order_acq_rel);
    }

    cleanup_reservation_t::~cleanup_reservation_t() {
      cleanup_reservations.fetch_sub(1, std::memory_order_acq_rel);
    }

    bool has_capture_runtime_owner(const shared_runtime_finalize_context_t &context) {
      const auto rtsp_teardown_count = teardown_sessions.load(std::memory_order_acquire);
      const auto webrtc_teardown_count = webrtc_stream::teardown_session_count();
      const bool other_rtsp_teardown =
        rtsp_teardown_count > (context.ignore_current_rtsp_teardown ? 1U : 0U);
      const bool other_webrtc_teardown =
        webrtc_teardown_count > (context.ignore_current_webrtc_teardown ? 1U : 0U);

      return rtsp_stream::has_pending_launch_or_startup() ||
             rtsp_stream::session_count_no_cleanup() > 0 ||
             running_sessions.load(std::memory_order_acquire) != 0 ||
             other_rtsp_teardown ||
             webrtc_stream::has_active_or_pending_sessions() ||
             webrtc_stream::has_capture_active() ||
             other_webrtc_teardown;
    }

    bool has_shared_runtime_owner(const shared_runtime_finalize_context_t &context) {
      return display_target::leases().protected_output() || has_capture_runtime_owner(context) ||
#ifdef __linux__
             remote_display_topology::instance().has_live_managed_client_identity();
#else
             remote_display_topology::instance().managed_client_identity_count() != 0;
#endif
    }

    void arm_shared_runtime_cleanup(
      const std::optional<std::array<std::uint8_t, 16>> virtual_display_guid_bytes,
      const bool app_restore_dispatched
    ) {
      shared_runtime_cleanup_armed = true;
      shared_runtime_app_restore_dispatched = app_restore_dispatched;
      if (virtual_display_guid_bytes &&
          std::any_of(
            virtual_display_guid_bytes->begin(),
            virtual_display_guid_bytes->end(),
            [](const std::uint8_t byte) {
              return byte != 0;
            }
          )) {
        shared_runtime_virtual_display_guid_bytes =
          virtual_display_guid_bytes;
      }
    }

    void release_terminated_game_displays() {
      cleanup_reservation_t cleanup_reservation;
      auto &topology = remote_display_topology::instance();
      // Resume may reserve a normal identity that proc_t never received. End
      // every game role, including paused owners, while retaining monitor roles.
      topology.release_all_normal_game_identities();
#ifdef _WIN32
      // RTSP termination can leave WebRTC capture active on this exact GUID.
      // Keep it for final idle cleanup until every capture owner has drained.
      if (has_capture_runtime_owner()) {
        return;
      }

      // Shared-mode displays have no normal identity token. Their exact GUID
      // belongs to the stream runtime, not proc_t's unused display fields.
      // Remove only that target; generic cleanup would also remove peers.
      if (shared_runtime_virtual_display_guid_bytes) {
        GUID guid {};
        std::memcpy(&guid, shared_runtime_virtual_display_guid_bytes->data(), sizeof(guid));
        const auto monitors = topology.protected_remote_monitor_client_ids();
        const bool monitor_owned = std::any_of(monitors.begin(), monitors.end(), [&](const auto &uuid) {
          const auto monitor_uuid = VDISPLAY::virtualDisplayUuidFromStableId(uuid);
          return std::memcmp(&guid, monitor_uuid.b8, sizeof(guid)) == 0;
        });
        if (!monitor_owned) {
          if (VDISPLAY::removeVirtualDisplay(guid)) {
            shared_runtime_virtual_display_guid_bytes.reset();
          } else {
            BOOST_LOG(warning) << "Failed to remove the terminated game's virtual display.";
          }
        }
      }
#endif
    }

    void start_shared_platform_if_needed() {
#ifdef _WIN32
      display_helper_integration::cancel_final_restore_display_removal();
#endif
      arm_shared_runtime_cleanup();
      shared_runtime_paused_restore_dispatched = false;
      if (shared_platform_started) {
#ifdef _WIN32
        // The helper watchdog can stop independently of platform scheduling.
        // Reuse a running worker or restart it for the incoming stream.
        display_helper_integration::start_watchdog();
#endif
        return;
      }

      platf::streaming_will_start();
      shared_platform_started = true;
    }

    bool finalize_shared_runtime_if_idle(
      const std::string_view reason,
      const shared_runtime_finalize_context_t &context
    ) {
      auto &topology = remote_display_topology::instance();
#ifdef __linux__
      topology.release_idle_normal_game_identities(
        proc::proc.current_app_id() > 0,
        has_capture_runtime_owner(context)
      );
#else
      topology.release_drained_normal_game_identities();
#endif
      nvhttp::reconcile_remote_monitor_owners();
      if (!shared_runtime_cleanup_armed) {
        return false;
      }

      // Preserve a direct app-end restore across idle retries. A new launch
      // or platform start arms its own cleanup with the default value.
      arm_shared_runtime_cleanup(context.virtual_display_guid_bytes, shared_runtime_app_restore_dispatched);
      shared_runtime_force_display_revert_when_idle =
        shared_runtime_force_display_revert_when_idle ||
        context.force_display_revert_when_idle;

      // A replacement request can hold lifecycle after its last transport
      // leaves. Keep the cleanup armed until that request hands off the app
      // or its deferred pause decides whether the app will terminate.
      if (proc::proc.rtsp_pause == proc::rtsp_pause_e::deferred) {
        return false;
      }

#ifdef _WIN32
      // Resume can reserve a game display without giving proc_t a token.
      // The app may exit before the last capture drains, so retire those
      // roles here, preserving Remote Monitors and any replacement app.
      if (proc::proc.current_app_id() <= 0 && topology.managed_client_identity_count() != 0 &&
          !has_capture_runtime_owner(context)) {
        topology.release_all_normal_game_identities();
      }
#endif

      const bool capture_runtime_owned = has_capture_runtime_owner(context);
#ifdef _WIN32
      // A paused app intentionally keeps its normal identity for Resume, but
      // crash recovery has authority only while capture is live. Retire each
      // drained normal-only worker at the final capture boundary. A Remote
      // Monitor sharing that stable identity retains its worker, and any live
      // or starting peer defers this boundary for every display.
      const auto retiring_recovery_clients =
        topology.idle_normal_game_recovery_client_ids(capture_runtime_owned);
      for (const auto &client_uuid : retiring_recovery_clients) {
        const auto recovery_uuid = VDISPLAY::virtualDisplayUuidFromStableId(client_uuid);
        GUID recovery_guid {};
        static_assert(sizeof(recovery_guid) == sizeof(recovery_uuid.b8));
        std::memcpy(&recovery_guid, recovery_uuid.b8, sizeof(recovery_guid));
        VDISPLAY::cancel_virtual_display_recovery_monitor(recovery_guid);
      }
      if (!retiring_recovery_clients.empty()) {
        BOOST_LOG(info) << "Virtual display recovery: disengaged "
                        << retiring_recovery_clients.size()
                        << " paused normal-game monitor(s) at the final capture boundary.";
      }
#endif

#ifdef __linux__
      if (display_target::leases().protected_output() || capture_runtime_owned || topology.has_live_managed_client_identity()) {
#else
      if (display_target::leases().protected_output() || capture_runtime_owned || topology.managed_client_identity_count() != 0) {
#endif
#ifdef _WIN32
        // A normal game's reservation survives pause for Resume. Restoring the
        // physical desktop must not release that reservation or finalize its
        // platform lifetime. Remote Monitors (even on the same identity) and
        // every live/startup/teardown capture owner remain protected.
        if (!capture_runtime_owned && !shared_runtime_paused_restore_dispatched &&
            proc::proc.current_app_id() > 0 && config::video.dd.config_revert_on_disconnect &&
            topology.physical_display_restore_allowed()) {
          shared_runtime_paused_restore_dispatched = display_helper_integration::revert(
            true, false, false, nullptr,
            display_helper_integration::RevertOwnershipPolicy::RetainPausedNormalGame
          );
        }
#endif
        return false;
      }

      config::set_runtime_output_name_override(std::nullopt);
#ifdef _WIN32
      display_helper_integration::clear_pending_apply();
      clear_deferred_stream_start_actions();
#endif

      const bool is_paused = proc::proc.current_app_id() > 0;
#ifdef _WIN32
      const bool deferred_app_revert =
        !is_paused && proc::consume_deferred_display_revert();
#else
      constexpr bool deferred_app_revert = false;
#endif
      // A restore is an asynchronous helper operation. It must keep the
      // virtual display alive while the helper restores the physical topology;
      // the teardown-only cleanup path removes it before any optional database
      // fallback and is not used for this final restore request.
      const bool display_restore_requested =
        config::video.dd.config_revert_on_disconnect ||
        deferred_app_revert ||
        (!is_paused && shared_runtime_force_display_revert_when_idle);
      const int paused_timeout_secs = std::max(0, config::video.dd.paused_virtual_display_timeout_secs);
      [[maybe_unused]] const bool delay_virtual_display_cleanup_due_to_pause =
        is_paused && !display_restore_requested && paused_timeout_secs > 0;
      [[maybe_unused]] const bool keep_virtual_display_due_to_pause =
        is_paused && !display_restore_requested && paused_timeout_secs == 0;

#ifdef _WIN32
      // This path only runs once no shared runtime owner remains, so the
      // stream has ended or entered pause/suspend. Crash recovery must not
      // recreate a virtual display for that idle session, even when the
      // display itself is kept for restore or later resume. Cancellation
      // does not remove the VDD or latch shutdown; a later launch or resume
      // arms a fresh worker.
      static_assert(platf::virtual_display_cleanup::idle_stream_disengages_recovery_monitor(true));
      VDISPLAY::cancel_all_virtual_display_recovery_monitors();
      BOOST_LOG(info) << "Virtual display recovery: disengaged after final "
                      << (is_paused ? "paused" : "ended")
                      << " stream (reason=" << reason << ").";

      if (shared_runtime_app_restore_dispatched && !is_paused && !deferred_app_revert &&
          !shared_runtime_force_display_revert_when_idle) {
        // REVERT is asynchronous. Leave the virtual display with the helper.
        BOOST_LOG(debug) << "Display restore: app-end restore already dispatched.";
      } else if (delay_virtual_display_cleanup_due_to_pause) {
        BOOST_LOG(info) << "Display cleanup: shared stream runtime paused with revert-on-disconnect disabled; "
                        << "scheduling virtual display removal without display restore in " << paused_timeout_secs << "s.";
        schedule_paused_display_cleanup(
          std::chrono::seconds(paused_timeout_secs),
          "shared_runtime_paused",
          false,
          shared_runtime_virtual_display_guid_bytes
        );
      } else if (keep_virtual_display_due_to_pause) {
        BOOST_LOG(debug) << "Display cleanup: shared stream runtime is paused; keeping virtual display alive "
                            "(config_revert_on_disconnect=false, paused timeout disabled).";
      } else if (display_restore_requested) {
        BOOST_LOG(info) << "Display restore: final stream ended; dispatching restore while keeping virtual display alive.";
        const auto retention_policy = !is_paused && config::video.dd.remove_virtual_display_after_restore ?
          display_helper_integration::FinalRestoreDisplayPolicy::RemoveAfterRestore :
          display_helper_integration::FinalRestoreDisplayPolicy::Retain;
        if (!display_helper_integration::revert(
              true, false, false, nullptr,
              display_helper_integration::RevertOwnershipPolicy::AllOwnersMustRelease,
              retention_policy)) {
          // An RTSP worker queued during REVERT can keep the Resume
          // generation alive. Retry the failed app restore when it drains.
          if (deferred_app_revert && has_capture_runtime_owner(context)) {
            proc::defer_display_revert();
            return false;
          }
          BOOST_LOG(debug) << "Display helper: restore dispatch failed after final stream; virtual display remains active.";
        }
      } else {
        g_paused_display_cleanup_generation.fetch_add(1, std::memory_order_acq_rel);
        const auto cleanup_reason =
          is_paused ? "shared_runtime_paused" : reason;
        (void) platf::virtual_display_cleanup::run(
          cleanup_reason,
          false,
          platf::virtual_display_cleanup::revert_order_t::remove_before_restore,
          true,
          shared_runtime_virtual_display_guid_bytes,
          platf::virtual_display_cleanup::idle_stream_cleanup_recovery_policy()
        );
        if (is_paused) {
          BOOST_LOG(info) << "Display cleanup: shared stream runtime paused with revert-on-disconnect disabled; "
                          << "removed virtual display(s) without restoring physical display configuration.";
        }
      }

      VDISPLAY::restorePhysicalHdrProfiles();
      if (!is_paused) {
        platf::rtss_set_sync_limiter_override(std::nullopt);
      }
#elif defined(__linux__)
      if (delay_virtual_display_cleanup_due_to_pause) {
        BOOST_LOG(info) << "Linux private display: stream paused; scheduling output restore in "
                        << paused_timeout_secs << "s.";
        platf::linux_display::backend().schedule_revert(
          std::chrono::seconds(paused_timeout_secs),
          "paused-session timeout"
        );
      } else if (keep_virtual_display_due_to_pause) {
        BOOST_LOG(debug) << "Linux private display: keeping the private output active for resume.";
      } else {
        if (config::video.dd.config_revert_delay.count() > 0) {
          platf::linux_display::backend().schedule_revert(
            config::video.dd.config_revert_delay,
            "stream-end delay"
          );
        } else {
          (void) platf::linux_display::backend().revert();
        }
      }
#else
      if (display_restore_requested) {
        (void) display_helper_integration::revert();
      }
#ifdef __APPLE__
      if (!is_paused || display_restore_requested) {
        platf::macos_virtual_display::end_pause_hold();
      }
#endif
#endif

      if (shared_platform_started) {
        platf::streaming_will_stop();
        shared_platform_started = false;
      }
#ifdef _WIN32
      else if (!is_paused) {
        // A pause can release scheduling but retain the watchdog. A resume
        // that never starts capture can still have rearmed idle cleanup.
        display_helper_integration::stop_watchdog();
      }
#endif

      // A Remote Input/Monitor record can own the runtime configuration without
      // ever launching a process. Restore the global settings once the last
      // shared owner has gone away, while preserving overrides for a paused app.
      if (proc::proc.current_app_id() <= 0) {
        config::clear_runtime_config_overrides();
        config::apply_config_now();
      }

      if (context.apply_deferred_config) {
        config::maybe_apply_deferred();
      }
      shared_runtime_cleanup_armed = false;
      shared_runtime_app_restore_dispatched = false;
      shared_runtime_paused_restore_dispatched = false;
      shared_runtime_force_display_revert_when_idle = false;
      shared_runtime_virtual_display_guid_bytes.reset();
      return true;
    }

    state_e state(session_t &session) {
      return session.state.load(std::memory_order_relaxed);
    }

    bool has_running_video(const session_t &session) {
      return hardware_metrics::running_video(session.state.load(std::memory_order_relaxed) == state_e::RUNNING, session.input_only);
    }

    inline bool send(session_t &session, const std::string_view &payload) {
      return session.broadcast_ref->control_server.send(payload, session.control.peer);
    }

    std::string uuid(const session_t &session) {
      return session.device_uuid;
    }

    bool uuid_match(const session_t &session, const std::string_view &uuid) {
      return session.device_uuid == uuid || session.history_uuid == uuid;
    }

    bool update_device_info(session_t &session, const std::string &name, const crypto::PERM &newPerm) {
      input::update_guide_button_permissions(session.input, newPerm);
      session.permission = newPerm;
      std::string device_name;
      {
        std::lock_guard lg {session.metadata_mutex};
        device_name = session.device_name;
      }
      if (!(newPerm & crypto::PERM::_allow_view)) {
        BOOST_LOG(debug) << "Session: View permission revoked for [" << device_name << "], disconnecting...";
        graceful_stop(session);
        return true;
      }

      BOOST_LOG(debug) << "Session: Permission updated for [" << device_name << "]";

      if (device_name != name) {
        BOOST_LOG(debug) << "Session: Device name changed from [" << device_name << "] to [" << name << "]";
        std::lock_guard lg {session.metadata_mutex};
        session.device_name = name;
      }

      return false;
    }

    bool remote_role_match(const session_t &session, const remote_session::role_e role, const std::optional<std::uint64_t> generation) {
      return session.remote_role == role && (!generation || session.remote_role_generation == *generation);
    }

#ifdef __APPLE__
    // Remote Input and Remote Monitor streams drive the host's own displays, so a paused game's
    // virtual display must not keep those turned off underneath them.
    bool remote_stream_active(const session_t &except) {
      for (const auto &other : rtsp_stream::get_sessions_snapshot()) {
        if (other && other.get() != &except && other->config.monitor.capture_source != video::capture_source_e::active_output &&
            other->state.load(std::memory_order_acquire) != state_e::STOPPED) {
          return true;
        }
      }
      return false;
    }
#endif

    bool retry_deferred_last_session_pause() {
      if (proc::proc.rtsp_pause != proc::rtsp_pause_e::deferred ||
          rtsp_stream::has_pending_launch_or_startup() || rtsp_stream::session_count_no_cleanup() != 0 ||
          running_sessions.load(std::memory_order_acquire) != 0 || teardown_sessions.load(std::memory_order_acquire) != 0 ||
          webrtc_stream::has_active_or_pending_sessions() || webrtc_stream::has_teardown_in_progress()) {
        return false;
      }
      // Like the last session's join, retain teardown ownership during pause.
      // Terminate-on-pause must leave display removal to the caller's finalizer.
      teardown_sessions.fetch_add(1, std::memory_order_acq_rel);
      auto release_teardown = util::fail_guard([] {
        teardown_sessions.fetch_sub(1, std::memory_order_acq_rel);
      });
      proc::proc.rtsp_pause = proc::rtsp_pause_e::ready;
      BOOST_LOG(info) << "The last pending stream or teardown ended; pausing the app."sv;
      proc::proc.pause(true);
      return true;
    }

    std::uint32_t launch_session_id(const session_t &session) {
      return session.launch_session_id;
    }

    void mark_client_disconnected(session_t &session) {
      session.client_disconnected.store(true, std::memory_order_release);
    }

    static void request_stop(session_t &session, const stop_reason_e reason) {
      while_starting_do_nothing(session.state);
      if (session.state.load(std::memory_order_acquire) != state_e::RUNNING) {
        return;
      }
      auto expected = stop_reason_e::none;
      if (!session.stop_reason.compare_exchange_strong(expected, reason)) {
        return;
      }
      if (session.remote_role == remote_session::role_e::monitor) {
        nvhttp::notify_remote_monitor_stopping(session.device_uuid, session.remote_role_generation);
      }

      // The first cancellation owns the reason. Publish it and media shutdown
      // before STOPPING lets the control owner detach this session. In
      // particular, a later user request must not relabel a transport failure.
      input::reset(session.input);
      session.shutdown_event->raise(true);
      session.state.store(state_e::STOPPING, std::memory_order_release);
    }

    void stop(session_t &session) {
      request_stop(session, stop_reason_e::abrupt);
    }

    void graceful_stop(session_t &session) {
      request_stop(session, stop_reason_e::graceful);
    }

    static void stop_for_app_exit(session_t &session) {
      request_stop(session, stop_reason_e::app_exited);
    }

    void notify_tracked_game_exit() {
      for (const auto &session : rtsp_stream::get_sessions_snapshot()) {
        if (session->remote_role == remote_session::role_e::game) {
          session->tracked_game_exited.store(true, std::memory_order_release);
        }
      }
    }

    void join(session_t &session, const bool lifecycle_lock_held, const bool defer_pause_until_unlock) {
      bool teardown_reserved = true;
      teardown_sessions.fetch_add(1, std::memory_order_acq_rel);
      auto teardown_reservation = util::fail_guard([&]() {
        if (teardown_reserved) {
          teardown_sessions.fetch_sub(1, std::memory_order_acq_rel);
          teardown_reserved = false;
        }
      });

      // Release input before any potentially hung capture joins.
      input::reset(session.input);

      // Current Nvidia drivers have a bug where NVENC can deadlock the encoder thread with hardware-accelerated
      // GPU scheduling enabled. If this happens, we will terminate ourselves and the service can restart.
      // The alternative is that Sunshine can never start another session until it's manually restarted.
      // Name the join stage for the watchdog so a crash bundle says outright what hung
      // (e.g. vibeshine#187 took dump archaeology to learn it was the video thread).
      auto hung_stage = std::make_shared<std::atomic<const char *>>("video thread");
      audio::join_rtsp_capture(
        session.audio_context_guard, session.videoThread, session.audioThread,
        [&] {
          session.controlEnd.view();
          // The audio producer has joined, but another client can keep the
          // broadcast worker alive with packets from this session still queued.
          if (session.audio.channel) {
            hung_stage->store("audio sender");
            std::lock_guard lock {session.audio.channel->mutex};
            session.audio.channel->session = nullptr;
          }
          if (session.video.progress) {
            hung_stage->store("PyroWave video sender");
            session.video.progress->close_sender();
#ifdef _WIN32
            // The last reference joins the shared workers. Keep that wait
            // inside the deadline, with QoS released before socket closure.
            hung_stage->store("broadcast threads");
            session.audio.qos.reset();
            session.video.qos.reset();
            session.broadcast_ref.release();
#endif
          }
        },
        [&session, hung_stage]() -> std::shared_ptr<void> {
          // The join scope becomes the sole owner. Disarm before audio release
          // and lifecycle cleanup, even if the session itself remains referenced.
          auto deadline = std::move(session.join_deadline);
          deadline->arm(hung_stage);
          return deadline;
        },
        [hung_stage](audio::join_stage_e stage) {
          const char *name = stage == audio::join_stage_e::video ? "video thread" :
                             stage == audio::join_stage_e::audio ? "audio thread" : "control end";
          hung_stage->store(name);
          BOOST_LOG(debug) << "Waiting for " << name << " to end...";
        }
      );
      // Watchdog coverage ends with the thread joins, which are the unbounded and
      // unrecoverable part. Everything below waits on the process-wide lifecycle
      // gate, which other threads legitimately hold for much longer than
      // kJoinDeadline: proc_t::terminate() blocks per undo command, nvhttp
      // launch/resume runs execute() plus two encoder probes under it, and the
      // WebRTC start holds it across a 15s apply-verification budget. This path
      // also calls proc::proc.pause(true) under that gate, which with
      // terminate_on_pause runs the same multi-second terminate() inline.
      // Trapping on any of that is a false positive that would kill every other
      // live stream.

#ifdef __APPLE__
      // Capture and input have stopped, so the virtual display (and turned-off displays) can go back,
      // unless the game is only paused: then they stay off, as on Windows, until it resumes. Not while
      // a Remote Input or Remote Monitor stream is still using the host's own displays.
      if (session.macos_virtual_display && config::video.virtual_display_keep_while_paused && proc::proc.current_app_id() > 0 &&
          !config::video.dd.config_revert_on_disconnect && !remote_stream_active(session)) {
        platf::macos_virtual_display::hold_for_pause(std::chrono::seconds {std::max(0, config::video.dd.paused_virtual_display_timeout_secs)});
      }
      session.macos_virtual_display.reset();
#endif

      // Serialize client cleanup and shared runtime finalization with lifecycle transitions.
      std::unique_lock<std::mutex> lifecycle_lock(nvhttp::stream_lifecycle_mutex(), std::defer_lock);
      if (!lifecycle_lock_held) {
        lifecycle_lock.lock();
      }
      // Snapshot the app environment before pause or finalization can change it.

      if (!session.undo_cmds.empty()) {
        auto exec_thread = std::thread([cmd_list = session.undo_cmds, env = proc::proc.get_env()]() mutable {
          for (auto &cmd : cmd_list) {
            std::error_code ec;
            boost::filesystem::path working_dir = proc::find_working_directory(cmd.cmd, env);
            auto child = platf::run_command(cmd.elevated, true, cmd.cmd, working_dir, env, nullptr, ec, nullptr);
            BOOST_LOG(info) << "Spawning client undo command ["sv << cmd.cmd << "] in ["sv << working_dir << ']';
            if (ec) {
              BOOST_LOG(warning) << "Couldn't spawn ["sv << cmd.cmd << "]: System: "sv << ec.message();
            } else {
              child.detach();
            }
          }
        });

        exec_thread.detach();
      }

      // The app may already have exited, but its output must survive until
      // this capture has joined and released every encoder/conversion import.
      session.normal_display_capture.reset();
      session.config.monitor.capture_target_valid = {};
      session.exact_target_hold.reset();
      remote_display_topology::instance().release_drained_normal_game_identities();
      nvhttp::reconcile_remote_monitor_owners();

      if (session.remote_role == remote_session::role_e::monitor && !session.device_uuid.empty()) {
        const bool client_disconnected = session.client_disconnected.load(std::memory_order_acquire);
        if (remote_session::disconnect_monitor_after_stream(
              config::video.remote_monitor_disconnect_on_stream_end,
              config::video.remote_monitor_disconnect_on_client_disconnect,
              client_disconnected)) {
          const auto reason = client_disconnected ? "Remote Monitor client disconnected" : "Remote Monitor stream ended";
          nvhttp::end_remote_monitor_transport(session.device_uuid, session.remote_role_generation, reason);
        } else {
          // Retain the exact display and desired mode so this paired client can
          // resume the Remote Monitor without changing any peer's topology.
          nvhttp::end_remote_monitor_transport(session.device_uuid, session.remote_role_generation);
        }
      } else if (session.remote_role == remote_session::role_e::input && !session.device_uuid.empty()) {
        nvhttp::notify_remote_input_transport_lost(session.device_uuid, session.remote_role_generation);
      }

      auto lifecycle_teardown_reservation = util::fail_guard([&]() {
        if (teardown_reserved) {
          teardown_sessions.fetch_sub(1, std::memory_order_acq_rel);
          teardown_reserved = false;
        }
      });
      teardown_reservation.disable();

      [[maybe_unused]] const bool last_frame_limiter_session =
        !session.secondary_game_client && !session.config.monitor.input_only && --frame_limiter_sessions == 0;
      const bool last_rtsp_session = --running_sessions == 0;
      host_stats::rtsp_session_ended();
      bool finalized_shared_runtime = false;
#ifdef _WIN32
      if (last_frame_limiter_session && !last_rtsp_session) {
        // A deferred start must not apply a departed settings owner's policy
        // while only secondary transports remain.
        {
          std::lock_guard lock(deferred_stream_start_mutex());
          if (deferred_stream_start_state()) {
            deferred_stream_start_state()->policy.reset();
          }
        }
      }
#endif
      if (last_rtsp_session) {
        webrtc_stream::set_rtsp_sessions_active(false);
        // A session that stopped before its control stream attached still holds
        // its renewed launch until expiry processes the departed entry.
        const bool rtsp_pending = rtsp_stream::has_other_pending_launch_or_startup(session.launch_session_id);
        const bool webrtc_active =
          webrtc_stream::has_active_or_pending_sessions() ||
          webrtc_stream::has_teardown_in_progress();
        if (proc::proc.rtsp_pause == proc::rtsp_pause_e::ready || proc::proc.rtsp_pause == proc::rtsp_pause_e::deferred) {
          if (rtsp_pending || webrtc_active || defer_pause_until_unlock) {
            proc::proc.rtsp_pause = proc::rtsp_pause_e::deferred;
          } else {
            proc::proc.rtsp_pause = proc::rtsp_pause_e::ready;
            proc::proc.pause(true);
          }
        }

#ifdef _WIN32
        clear_deferred_stream_start_actions();
        const session::shared_runtime_finalize_context_t finalize_context {
          .ignore_current_rtsp_teardown = true,
          .apply_deferred_config = false,
          .virtual_display_guid_bytes = session.virtual_display.guid_bytes,
        };
        const bool shared_runtime_still_owned =
          session::has_shared_runtime_owner(finalize_context);
        if (proc::proc.current_app_id() > 0) {
          platf::frame_limiter_streaming_suspend(platf::frame_limiter_owner::rtsp);
        } else {
          platf::frame_limiter_streaming_stop(
            platf::frame_limiter_owner::rtsp,
            shared_runtime_still_owned
          );
        }
#else
#ifdef __linux__
        platf::frame_limiter_streaming_stop(platf::frame_limiter_owner::rtsp);
#endif
        const session::shared_runtime_finalize_context_t finalize_context {
          .ignore_current_rtsp_teardown = true,
          .apply_deferred_config = false,
        };
#endif
        finalized_shared_runtime =
          session::finalize_shared_runtime_if_idle("rtsp_session_end", finalize_context);
      }

      session.display_power_guard.reset();
      BOOST_LOG(info) << "Session ended"sv;

      // Record session end in persistent history (fires exactly once, after join)
      session_history::end_session(session.history_uuid);

      if (last_rtsp_session && finalized_shared_runtime) {
        // Keep the cleanup tail externally observable while dropping the
        // protocol-specific owner so config's full activity predicate can
        // apply the deferred reload that this teardown just unblocked.
        session::cleanup_reservation_t cleanup_reservation;
        // The shared cleanup and history tail are complete. Drop this teardown
        // owner before the comprehensive config activity predicate runs so a
        // deferred reload is not blocked by the very teardown that proved idle.
        if (teardown_reserved) {
          teardown_sessions.fetch_sub(1, std::memory_order_acq_rel);
          teardown_reserved = false;
        }
        // Apply deferred config updates only after the session end is queued.
        // This prevents a deferred session_history_enabled=false reload from
        // disabling the writer before it records stream_ended/end_time_unix.
        config::maybe_apply_deferred();
      }
    }

    int start(session_t &session, const std::string &addr_string) {
#ifdef __APPLE__
      // Vibepollo's per-client virtual display, at the client's resolution and refresh rate. It
      // must exist before input and capture pick their display. Released in join(). Remote Monitor
      // and Remote Input streams have capture targets of their own.
      if (session.config.monitor.capture_source == video::capture_source_e::active_output) {
        session.macos_virtual_display = platf::macos_virtual_display::acquire(session.config.monitor);
        // The display launch brought up is the session's now.
        platf::macos_virtual_display::end_launch_hold();
        platf::macos_virtual_display::end_pause_hold();
      } else {
        // A paused game's display would hide the host's own displays from this stream.
        platf::macos_virtual_display::end_pause_hold();
      }
#endif
      session.input = input::alloc(session.mail, session.config.guide_button, session.config.gcpersist);
      input::update_guide_button_permissions(session.input, session.permission);

      // The capture thread starts from the negotiated settings. Runtime changes
      // can arrive as soon as the session is published and use bitrate_events.
      auto monitor = session.config.monitor;
      const bool pyrowave_session = monitor.videoFormat == pyrowave::protocol::BITSTREAM_FORMAT;
      const auto pacing_bitrate_kbps = pyrowave_session ?
                                         (monitor.client_requested_bitrate > 0 ? monitor.client_requested_bitrate : monitor.bitrate) :
                                         (monitor.bitrate > 0 ? monitor.bitrate : monitor.client_requested_bitrate);
      session.video.pacing_bitrate_kbps.store(pacing_bitrate_kbps, std::memory_order_relaxed);
      if (pyrowave_session) {
        session.video.bitrate_limit_kbps = monitor.pyrowave_link_bitrate_limit_kbps > 0 ?
                                             monitor.pyrowave_link_bitrate_limit_kbps : std::numeric_limits<int>::max();
      }
      // PyroWave keeps its own pacing; the controller only serves ordinary video.
      session.video.adaptive_pacing_enabled = config::stream.host_adaptive_pacing && !pyrowave_session;
      session.video.adaptive_pacing = pacing::adaptive_pacing_t {session.video.adaptive_pacing_enabled};

      session.broadcast_ref = broadcast.ref();
      if (!session.broadcast_ref) {
        return -1;
      }

      // Publish before registration. Only this video worker's config copy
      // carries the stage reporter, never the config inherited by a peer.
      session.video.progress = pyrowave::progress_t::create(monitor.videoFormat, monitor.input_only, config::video.minimum_fps_target);
      monitor.pyrowave_progress = session.video.progress;

      session.control.expected_peer_address = addr_string;
      session.control.enet_recv_baseline = session.broadcast_ref->control_server._host->totalReceivedPackets;
      BOOST_LOG(debug) << "Expecting incoming session connections from "sv << addr_string;

#ifdef _WIN32
      const auto stream_gpu_model = platf::dxgi::current_display_adapter_name();
      {
        std::lock_guard lg {session.metadata_mutex};
        session.stream_gpu_model = stream_gpu_model;
      }
#endif

      // Insert this session into the session list
      {
        auto lg = session.broadcast_ref->control_server._sessions.lock();
        if (!pacing_admits_locked(session.broadcast_ref->control_server, &session.config)) {
          return START_PACING_REJECTED;
        }
        session.broadcast_ref->control_server._sessions->push_back(&session);
      }

      auto addr = boost::asio::ip::make_address(addr_string);
      session.video.peer.address(addr);
      session.video.peer.port(0);

      if (!session.audio_disabled) {
        session.audio.peer.address(addr);
        session.audio.peer.port(0);
      }

      session.pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      if (!session.audio_disabled) {
        session.audioThread = std::thread {audioThread, &session};
      }
      session.videoThread = std::thread {videoThread, &session, std::move(monitor)};

      session.state.store(state_e::RUNNING, std::memory_order_relaxed);

      // Record session in persistent history
      {
        session_history::session_metadata_t meta;
        meta.protocol = "rtsp";
        {
          std::lock_guard lg {session.metadata_mutex};
          meta.uuid = session.history_uuid;
          session.history_device_name = session.device_name;
          meta.client_name = session.history_device_name;
          meta.device_name = session.history_device_name;
          meta.stream_gpu_model = session.stream_gpu_model;
        }
        meta.app_name = proc::proc.get_last_run_app_name();
        meta.width = session.config.monitor.width;
        meta.height = session.config.monitor.height;
        meta.target_fps = session.stream_fps;
        meta.encoder_bitrate_kbps = session.config.monitor.bitrate;
        meta.requested_bitrate_kbps = session.config.monitor.client_requested_bitrate
                                        ? session.config.monitor.client_requested_bitrate
                                        : session.config.monitor.bitrate;
        meta.codec = std::string(video_format_name(session.config.monitor.videoFormat));
        meta.hdr = session.config.monitor.dynamicRange != 0 &&
                   !session.config.monitor.prefer_sdr_10bit &&
                   !session.config.monitor.force_sdr;
        meta.yuv444 = session.config.monitor.chromaSamplingType != 0;
        meta.audio_channels = session.audio_disabled ? 0 : session.config.audio.channels;
        meta.server_version = current_server_version();
        session_history::begin_session(meta);
      }

      // If this is the first session, invoke the platform callbacks
      const bool first_rtsp_session = ++running_sessions == 1;
      const bool first_frame_limiter_session =
        !session.secondary_game_client && !session.config.monitor.input_only &&
        ++frame_limiter_sessions == 1;
      host_stats::rtsp_session_started();
      if (first_rtsp_session || first_frame_limiter_session) {
        if (first_rtsp_session) {
          if (!webrtc_stream::has_active_or_pending_sessions()) {
            webrtc_stream::set_rtsp_capture_config(session.config.monitor, session.config.audio);
          }
          webrtc_stream::set_rtsp_sessions_active(true);
        }
#if defined(_WIN32) || defined(__linux__)
        if (first_frame_limiter_session) {
          // Apply the stream-owned limiter independently of application launch.
          std::optional<int> lossless_rtss_limit;
          const bool using_lossless_provider = session.config.lossless_scaling_framegen &&
                                               boost::iequals(session.config.frame_generation_provider, "lossless-scaling");
          if (using_lossless_provider) {
            if (session.config.lossless_scaling_rtss_limit && *session.config.lossless_scaling_rtss_limit > 0) {
              lossless_rtss_limit = session.config.lossless_scaling_rtss_limit;
            } else if (session.config.lossless_scaling_target_fps && *session.config.lossless_scaling_target_fps > 0) {
              int computed = (int) std::lround(*session.config.lossless_scaling_target_fps * 0.5);
              if (computed > 0) {
                lossless_rtss_limit = computed;
              }
            }
          }
          // Keep the client stream cadence separate from its exact display-mode
          // override so limiter providers preserve each without conflating them.
          const auto policy = framegen::make_stream_start_policy({
            .fps = session.stream_fps,
            .fps_scaled = session.stream_fps_scaled,
            .display_refresh_millihz = session.client_display_refresh_millihz,
            .frame_generation_enabled = session.config.frame_generation_enabled,
            .gen1_framegen_fix = session.config.gen1_framegen_fix,
            .gen2_framegen_fix = session.config.gen2_framegen_fix,
            .lossless_scaling_framegen = session.config.lossless_scaling_framegen,
            .lossless_rtss_limit = lossless_rtss_limit,
            .frame_generation_provider = session.config.frame_generation_provider,
            .uses_virtual_display = session.virtual_display.active,
            .capture_mode = config::video.capture,
#ifdef _WIN32
            .auto_capture_uses_wgc = platf::dxgi::should_use_wgc_default(),
#else
            .auto_capture_uses_wgc = false,
#endif
            .auto_virtual_framegen_limiter = config::frame_limiter.virtual_display_limiter_enabled(),
            .virtual_display_refresh_multiplier = config::frame_limiter.fixed_virtual_display_refresh_multiplier(),
            .virtual_display_fixed_refresh_millihz = config::frame_limiter.fixed_virtual_display_refresh_millihz(session.config.monitor.vrr_low_latency),
          });
#ifdef _WIN32
          const bool defer_stream_start = platf::is_running_as_system() && !user_session_ready();
          if (defer_stream_start) {
            deferred_stream_start_t deferred {.policy = policy};
            defer_stream_start_actions(std::move(deferred));
            BOOST_LOG(info) << "Stream-start actions deferred until user session is ready.";
          } else {
            clear_deferred_stream_start_actions();
            platf::frame_limiter_streaming_start(
              platf::frame_limiter_owner::rtsp,
              policy
            );
            session::start_shared_platform_if_needed();
          }
#else
          const auto color_mode = session.config.monitor.dynamicRange != 0 &&
                                    !session.config.monitor.prefer_sdr_10bit &&
                                    !session.config.monitor.force_sdr ?
                                    platf::proton_color_mode::hdr :
                                  session.config.monitor.dynamicRange != 0 &&
                                    session.config.monitor.prefer_sdr_10bit &&
                                    !session.config.monitor.force_sdr ?
                                    platf::proton_color_mode::sdr10 :
                                    platf::proton_color_mode::sdr;
          const auto wayland_hdr_compatibility = platf::wayland_hdr_compatibility::resolve(
            config::video.dd.wayland_hdr_compatibility,
            platf::wayland_hdr_compatibility::selected_session_is_wayland(
              window_system == window_system_e::WAYLAND
            ),
            color_mode == platf::proton_color_mode::hdr
          );
          if (config::video.dd.wayland_hdr_compatibility && !wayland_hdr_compatibility.enabled) {
            if (color_mode == platf::proton_color_mode::sdr10) {
              BOOST_LOG(debug) << "Wayland HDR compatibility skipped: 10-bit SDR preferred.";
            } else if (session.config.monitor.force_sdr) {
              BOOST_LOG(debug) << "Wayland HDR compatibility skipped: HDR disabled by the final session/display policy.";
            } else if (wayland_hdr_compatibility.suppression_reason ==
                       platf::wayland_hdr_compatibility::suppression_reason_e::not_wayland) {
              BOOST_LOG(debug) << "Wayland HDR compatibility skipped: the active session is not Wayland.";
            } else {
              BOOST_LOG(debug) << "Wayland HDR compatibility skipped: session resolved to SDR.";
            }
          }
          platf::frame_limiter_streaming_start(
            platf::frame_limiter_owner::rtsp,
            policy,
            {.color_mode = color_mode,
             .wayland_hdr_compatibility = wayland_hdr_compatibility.enabled}
          );
          session::start_shared_platform_if_needed();
#endif
        }
        if (first_rtsp_session && !first_frame_limiter_session) {
#ifdef _WIN32
          // A secondary client can be the first transport after suspension.
          // Lease the retained policy without applying that client's settings,
          // so app termination cannot restore it while this capture is active.
          platf::frame_limiter_streaming_join(platf::frame_limiter_owner::rtsp);
          if (platf::is_running_as_system() && !user_session_ready()) {
            defer_stream_start_actions({});
          } else {
            session::start_shared_platform_if_needed();
          }
          #else
          session::start_shared_platform_if_needed();
          #endif
        }
#else
        if (first_rtsp_session) {
          session::start_shared_platform_if_needed();
        }
#endif
        if (first_rtsp_session) {
          proc::proc.resume();
        }
      }

      if (!session.do_cmds.empty()) {
        auto exec_thread = std::thread([cmd_list = session.do_cmds, env = proc::proc.get_env()]() mutable {
          for (auto &cmd : cmd_list) {
            std::error_code ec;
            boost::filesystem::path working_dir = proc::find_working_directory(cmd.cmd, env);
            auto child = platf::run_command(cmd.elevated, true, cmd.cmd, working_dir, env, nullptr, ec, nullptr);
            BOOST_LOG(info) << "Spawning client do command ["sv << cmd.cmd << "] in ["sv << working_dir << ']';
            if (ec) {
              BOOST_LOG(warning) << "Couldn't spawn ["sv << cmd.cmd << "]: System: "sv << ec.message();
            } else {
              child.detach();
            }
          }
        });

        exec_thread.detach();
      }

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      if (first_rtsp_session) {
        system_tray::update_tray_playing(proc::proc.get_last_run_app_name());
        update::on_stream_started();
  #if defined(_WIN32)
      // Notify only when neither virtual-gamepad backend is installed and usable.
      try {
        if (!platf::is_vigem_installed(nullptr) && !platf::is_virtual_gamepad_driver_available()) {
          system_tray::update_tray_vigem_missing();
        }
      } catch (...) {
        // best-effort: ignore any unexpected errors while checking
      }
  #endif
      }
#endif

      return 0;
    }

    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session) {
      auto session = std::make_shared<session_t>();

      auto mail = std::make_shared<safe::mail_raw_t>();

      session->shutdown_event = mail->event<bool>(mail::shutdown);
      session->launch_session_id = launch_session.id;
      session->display_power_guard = launch_session.display_power_guard;
      session->audio_context_guard = std::move(launch_session.audio_context_guard);
      session->device_name = launch_session.device_name;
      session->device_uuid = !launch_session.client_uuid.empty() ? launch_session.client_uuid : launch_session.unique_id;
      // Fresh history identifier per stream so each start/stop cycle produces
      // a distinct row in the session_history database.
      session->history_uuid = uuid_util::uuid_t::generate().string();
      session->permission = launch_session.perm;

      session->do_cmds = std::move(launch_session.client_do_cmds);
      session->undo_cmds = std::move(launch_session.client_undo_cmds);

      session->config = config;
      session->config.gcpersist = launch_session.gcpersist;
      session->config.guide_button = launch_session.guide_button;
      session->stream_fps = session->config.monitor.framerate;
      session->stream_fps_scaled = session->config.monitor.encodingFramerate;
      if (launch_session.fps > 0) {
        int fps_millihz = launch_session.fps;
        if (fps_millihz > 0 && fps_millihz < 1000) {
          fps_millihz *= 1000;
        }
        session->stream_fps = (int) std::lround((double) fps_millihz / 1000.0);
        session->stream_fps_scaled = fps_millihz;
      }
      session->client_display_refresh_millihz = launch_session.client_display_refresh_millihz;
      session->secondary_game_client = launch_session.secondary_game_client;
      session->remote_role = launch_session.role;
      session->remote_role_generation = launch_session.role_generation;
      session->monitor_profile_uuid = launch_session.monitor_profile_uuid;
      session->exact_monitor_target = launch_session.exact_monitor_target;
      session->exact_target_hold = launch_session.exact_target_hold;
      if (session->exact_target_hold) {
        if (!remote_session::exact_target_still_valid(session->exact_target_hold)) throw std::runtime_error("The retained exact target is missing or its mode changed");
        session->config.monitor.capture_target_valid = [hold = session->exact_target_hold] { return remote_session::exact_target_still_valid(hold); };
      }
      if (session->exact_monitor_target && !session->exact_target_hold) return nullptr;
#if defined(_WIN32) || defined(__linux__)
      if (launch_session.role == remote_session::role_e::game) {
        const auto app = proc::proc.active_session_guard();
        const auto token = launch_session.normal_vdd_identity_token != 0 ?
                             launch_session.normal_vdd_identity_token :
                             app.normal_vdd_identity_token;
        const auto owner = launch_session.normal_vdd_identity_token != 0 ?
                             (launch_session.normal_vdd_owner_uuid.empty() ? session->device_uuid : launch_session.normal_vdd_owner_uuid) :
                             app.client_uuid;
        if (token != 0) {
          session->normal_display_capture = remote_display_topology::instance().retain_normal_game_capture(owner, token);
          if (!session->normal_display_capture) {
            throw std::runtime_error("The app's display ownership ended before capture could start");
          }
        } else if (remote_display_topology::instance().normal_game_release_pending()) {
          throw std::runtime_error("The previous app's display is still being released");
        }
      }
#endif
      session->input_only =
        launch_session.input_only || launch_session.role == remote_session::role_e::input;
      session->audio_disabled =
        !launch_session.stream_audio || session->input_only ||
        !remote_session::uses_audio(
          launch_session.role,
          config::video.remote_monitor_mute_audio
        );
      session->config.monitor.input_only = session->input_only;
      const auto capture_plan = remote_session::capture_plan(
        session->input_only ? remote_session::role_e::input : launch_session.role,
        launch_session.remote_capture_output
      );
      switch (capture_plan.source) {
        case remote_session::capture_source_e::synthetic_black:
          session->config.monitor.capture_source = video::capture_source_e::synthetic_black;
          session->config.monitor.capture_output.reset();
          break;
        case remote_session::capture_source_e::exact_output:
          session->config.monitor.capture_source = video::capture_source_e::exact_output;
          session->config.monitor.capture_output = capture_plan.output;
          break;
        case remote_session::capture_source_e::invalid:
          throw std::runtime_error("Remote Monitor launch is missing its exact capture output");
        case remote_session::capture_source_e::active_output:
          session->config.monitor.capture_source = video::capture_source_e::active_output;
          session->config.monitor.capture_output.reset();
          break;
      }
      BOOST_LOG(info) << "Session capture source: role=" << static_cast<int>(launch_session.role)
                      << " source=" << static_cast<int>(session->config.monitor.capture_source)
                      << " output='" << session->config.monitor.capture_output.value_or(std::string {}) << "'.";

#if defined(_WIN32) || defined(__linux__)
      session->virtual_display.active = launch_session.virtual_display;
#endif
#ifdef _WIN32
      session->virtual_display.guid_bytes = launch_session.virtual_display_guid_bytes;
      if (session->virtual_display.active) {
        VDISPLAY::setWatchdogFeedingEnabled(true);
      }
#endif

      session->control.connect_data = launch_session.control_connect_data;
      session->control.feedback_queue = mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback, platf::GAMEPAD_FEEDBACK_QUEUE_CAPACITY, false);
      session->control.hdr_queue = mail->event<video::hdr_info_t>(mail::hdr);
      session->control.legacy_input_enc_iv = launch_session.iv;
      session->control.cipher = crypto::cipher::gcm_t {
        launch_session.gcm_key,
        false
      };

      session->video.idr_events = mail->event<bool>(mail::idr);
      session->video.invalidate_ref_frames_events = mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);
      session->video.bitrate_events = mail->event<int>(mail::dynamic_bitrate);
      session->video.lowseq = 0;
      session->video.ping_payload = launch_session.av_ping_payload;
      if (config.encryptionFlagsEnabled & SS_ENC_VIDEO) {
        BOOST_LOG(info) << "Video encryption enabled"sv;
        session->video.cipher = crypto::cipher::gcm_t {
          launch_session.gcm_key,
          false
        };
        session->video.gcm_iv_counter = 0;
      }

      if (!session->audio_disabled) {
        constexpr auto max_block_size = MAX_AUDIO_PACKET_BUFFER_SIZE;
        util::buffer_t<char> shards {RTPA_TOTAL_SHARDS * max_block_size};
        util::buffer_t<uint8_t *> shards_p {RTPA_TOTAL_SHARDS};
        for (auto x = 0; x < RTPA_TOTAL_SHARDS; ++x) shards_p[x] = (uint8_t *) &shards[x * max_block_size];
        session->audio.shards = std::move(shards);
        session->audio.shards_p = std::move(shards_p);
        session->audio.fec_packet.rtp.header = 0x80;
        session->audio.fec_packet.rtp.packetType = 127;
        session->audio.fec_packet.rtp.timestamp = 0;
        session->audio.fec_packet.rtp.ssrc = 0;
        session->audio.fec_packet.fecHeader.payloadType = 97;
        session->audio.fec_packet.fecHeader.ssrc = 0;
        session->audio.cipher = crypto::cipher::cbc_t {launch_session.gcm_key, true};
        session->audio.ping_payload = launch_session.av_ping_payload;
        session->audio.avRiKeyId = util::endian::big(*(std::uint32_t *) launch_session.iv.data());
        session->audio.sequenceNumber = 0;
        session->audio.timestamp = 0;
      }

      session->control.peer = nullptr;
      session->state.store(state_e::STOPPED, std::memory_order_relaxed);

      session->mail = std::move(mail);

      return session;
    }
  }  // namespace session
}  // namespace stream
