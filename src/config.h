/**
 * @file src/config.h
 * @brief Declarations for the configuration of Sunshine.
 */
#pragma once

// standard includes
#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// local includes
#include "config_display_transition.h"
#include "hardware_metrics_config.h"
#include "input_session_config.h"
#include "nvenc/nvenc_config.h"

namespace config {
  constexpr int SUNSHINE_VIRTUAL_DISPLAY_MAX_PERMANENT_COUNT = 4;

  // Valid range for the packetsize limit (stream_t::packetsize)
  constexpr int PACKETSIZE_MIN = 200;
  constexpr int PACKETSIZE_MAX = 65535;
  constexpr int PACKETSIZE_SMALL = 500;
  constexpr int PACKETSIZE_LARGE = 1456;

  // track modified config options
  inline std::unordered_map<std::string, std::string> modified_config_settings;
  // when a stream is active, we defer some settings until all sessions end
  inline std::unordered_map<std::string, std::string> pending_config_settings;

  inline constexpr std::array redacted_config = {
    "csrf_allowed_origins"
  };

  void log_config_settings(const std::unordered_map<std::string, std::string> &vars, bool save);

  struct video_t {
    enum class virtual_display_mode_e {
      disabled,  ///< Use physical display (output_name)
      per_client,  ///< Create unique virtual display per client
      shared  ///< Use single shared virtual display for all clients
    };

    enum class virtual_display_layout_e {
      exclusive,  ///< Deactivate all other displays (only the virtual display stays visible)
      extended,  ///< Keep other displays active and extend the desktop with the virtual display
      extended_primary,  ///< Extend the desktop and force the virtual display to be primary
      extended_isolated,  ///< Extend the desktop and move the virtual display far away from other monitors
      extended_primary_isolated  ///< Extend the desktop, force the virtual display to be primary, and isolate it
    };

    bool limit_framerate;
    // Config key: dd_wa_virtual_double_refresh (legacy alias: double_refreshrate)
    bool double_refreshrate;

    // ffmpeg params
    int qp;  // higher == more compression and less quality

    int hevc_mode;
    int av1_mode;
    bool pyrowave;  ///< Advertise PyroWave (bitStreamFormat 3) when the capture GPU can encode it.

    int min_threads;  // Minimum number of threads/slices for CPU encoding

    // Vendor-neutral PERIODIC GOP for the avcodec encoders -- AMF (AMD), QSV (Intel),
    // VAAPI and software. 0 keeps the stock infinite GOP. `nvenc_gop_length` is the
    // equivalent for the NATIVE nvenc encoder, which bypasses avcodec entirely and so
    // could never be reached by this one.
    int gop_length;

    // CO-OP SEAM GUARD, TOP EDGE. Rows of BLACK padding placed ABOVE the captured content
    // instead of splitting the aspect-ratio bars evenly.
    //
    // WHY: in co-op the two panes are spliced into ONE picture on the client, so each host's
    // pane boundary stops being a picture boundary. The encoder still predicts across it with
    // EDGE EXTENSION (a motion vector past the edge, and the 6-tap sub-pel filter that reaches
    // 3 samples further, both clamp to the last real row), while the composite puts the OTHER
    // host's pixels there. Measured on the TV client 2026-09-04: the composite reproduces the
    // peer's pane to ~0.9 luma everywhere except its seam edge, where it is 28.3 across all 60
    // sampled columns, exact at an IRAP and never recovering afterwards.
    //
    // The existing guard adds rows BELOW the content (the capture simply starts at y=0 and asks
    // for more), which protects the pane that sits ON TOP of the composite -- its downward
    // vectors land in its own extra rows. The pane on the BOTTOM has its seam at its TOP edge
    // and nothing above it. This puts black rows there, which the encoder codes ITSELF, so what
    // the composite contains is what the encoder predicted from. Static black codes as zero-MV
    // SKIP, so it costs almost no bitrate.
    //
    // 0 = stock behaviour, bars split evenly, byte-identical to every build before this.
    int coop_top_pad;

    // CO-OP SEAM PADDING, expressed where it actually works: shrink the VIRTUAL DISPLAY by
    // 2 * coop_pad_rows and leave the ENCODE at the client's requested size, so Apollo's own
    // centring produces `coop_pad_rows` BLACK ROWS at the top and bottom of every encoded frame.
    //
    // WHY BLACK ROWS AT THE PANE EDGE FIX THE CO-OP SEAM (measured 2026-09-05 on the rig).
    // H.264 edge extension assumes the row above a picture's first row is a REPEAT of that first
    // row. In a spliced composite that row is really the OTHER host's pixels, so the assumption
    // is violated and the mismatch is injected into the reference chain every frame. If both
    // panes carry black padding at the seam the assumption comes true: the encoder predicts from
    // black and the composite really does have black there. Measured with a 16-row pad per edge,
    // peer rows 0-8 and 8-16 reproduce inside the composite at 0.088 and 0.011 luma levels --
    // essentially bit-exact -- and the peak seam ratio in the first content rows falls from
    // 1.025 to 0.632.
    //
    // WHY NOT JUST ASK FOR A TALLER STREAM, which is what the client's guard band does. That
    // makes the COMPOSITE taller than the panel (2 * 1120 = 2240 against 2160), and the display
    // pillarboxes it: measured 64 px and 74 px of black down the sides, 3702 px of 3840 active.
    // Padding INSIDE the requested height keeps the composite at 2176 and the bars at 0-8 px.
    // The cost is 2 * coop_pad_rows rows of desktop height per host, which is the cheaper trade.
    //
    // Keep it a multiple of 16 so the content stays macroblock-aligned and no resampling happens:
    // the capture then fits the encode frame exactly in width and is merely offset vertically.
    //
    // 0 = stock behaviour, no inset, byte-identical to every build before this.
    int coop_pad_rows;

    struct {
      std::string sw_preset;
      std::string sw_tune;
      std::optional<int> svtav1_preset;
    } sw;

    nvenc::nvenc_config nv;
    bool nv_realtime_hags;
    bool nv_opengl_vulkan_on_dxgi;
    bool nv_sunshine_high_power_mode;

    struct {
      int preset;
      int multipass;
      int h264_coder;
      int aq;
      int vbv_percentage_increase;
      int split_encode_mode;
    } nv_legacy;

    struct {
      std::optional<int> qsv_preset;
      std::optional<int> qsv_cavlc;
      bool qsv_slow_hevc;
    } qsv;

    struct {
      std::optional<int> amd_usage_h264;
      std::optional<int> amd_usage_hevc;
      std::optional<int> amd_usage_av1;
      std::optional<int> amd_rc_h264;
      std::optional<int> amd_rc_hevc;
      std::optional<int> amd_rc_av1;
      std::optional<int> amd_qvbr_quality_level;
      std::optional<int> amd_enforce_hrd;
      std::optional<int> amd_quality_h264;  // nullopt = follow usage-preset default
      std::optional<int> amd_quality_hevc;  // nullopt = follow usage-preset default
      std::optional<int> amd_quality_av1;  // nullopt = follow usage-preset default
      std::optional<int> amd_preanalysis;
      std::optional<int> amd_vbaq;  // nullopt = follow usage-preset default
      int amd_coder;
      // Native AMF encoder (amdvce_experimental) tuning knobs.
      int amd_ltr_frames;  // Long-term reference frames for RFI (0 = off)
      int amd_input_queue_size;  // AMF input queue depth (0 = driver default)
      // Curated tri-state native-AMF feature knobs. nullopt (auto) leaves the
      // AMF driver default untouched; 1 forces the property on and 0 forces it
      // off — both explicit values are applied and read back like any other.
      std::optional<int> amd_smart_access_video;  // Multi-VCN encode (Smart Access Video): 1=on, 0=off
      std::optional<int> amd_lowlatency_mode;  // AMF LOWLATENCY_MODE (H.264/HEVC): 1=on, 0=off
      std::optional<int> amd_high_motion_quality_boost;  // High-motion quality boost: 1=on, 0=off
      std::optional<int> amd_av1_screen_content;  // AV1 screen-content tools: 1=on, 0=off
      std::optional<int> amd_av1_latency_mode;  // AV1 encoding-latency mode (0-3)
      int amd_av1_tiles;  // Native AV1 tile override (0=auto; experimental 1/2/4)
      // Eclipse: ROLLING INTRA REFRESH for the AMF encoder. Unset = never passed to ffmpeg, so an absent config key
      // leaves encoding byte-identical to stock. LAST on purpose: config.cpp initialises this struct by position.
      std::optional<int> amd_intra_refresh_mb;
    } amd;

    struct {
      int vt_allow_sw;
      int vt_require_sw;
      int vt_realtime;
      int vt_coder;
    } vt;

    struct {
      bool strict_rc_buffer;
    } vaapi;

    struct {
      int tune;  // 0=default, 1=hq, 2=ll, 3=ull, 4=lossless
      int rc_mode;  // 0=driver, 1=cqp, 2=cbr, 4=vbr
    } vk;

    // NVIDIA TrueHDR (RTX HDR) SDR->HDR synthesis. Conversion is opt-in per app via
    // runtime overrides.
    // Tuning dials mirror the NVIDIA App RTX HDR overlay. Per-app overrides live in apps.json
    // (see proc::ctx_t).
    struct rtx_hdr_t {
      bool enabled;  ///< Enables conversion when an app/client runtime override opts the stream in.
      bool force_sdr;  ///< Legacy compatibility setting; app-enabled RTX HDR always forces SDR source.
      int sdr_brightness;  ///< 0..100 brightness boost for desktop/non-matching RTX HDR fallback frames
      int contrast;  ///< -100..100 (overlay "Contrast", default 0 = neutral)
      int saturation;  ///< -100..100 (overlay "Saturation", default 0 = neutral)
      int middle_gray;  ///< 10..100 (overlay "Middle Gray", default 50)
      int peak_brightness;  ///< 400..2000 nits (overlay "Peak Brightness", default 1000)
    } rtx_hdr;

    std::string capture;
    std::string encoder;
    std::string adapter_name;
    std::string adapter_pnp_id;
    std::string output_name;

    virtual_display_mode_e virtual_display_mode;
    virtual_display_layout_e virtual_display_layout;
    bool virtual_display_keep_while_paused;  ///< macOS: keep the virtual display, so the other displays stay off, while a game is paused.

    int virtual_display_max_clients;  ///< Shared normal-game/Remote Monitor client identity limit (1..8).

    bool remote_monitor_mute_audio;  ///< Do not capture or transmit audio for Remote Monitor sessions.
    bool remote_monitor_disconnect_on_stream_end;  ///< Release a Remote Monitor when its RTSP stream ends.
    bool remote_monitor_disconnect_on_client_disconnect;  ///< Release a Remote Monitor when its paired client transport disconnects.
    bool remote_monitor_terminate_on_first_request;  ///< Let extra clients terminate the active game with one Terminate request.
    bool remote_monitor_confirm_app_replacement;  ///< Require confirmation before an ungated launch replaces the active game.

    struct dd_t {
      struct workarounds_t {
        bool dummy_plug_hdr10;  ///< Force 30 Hz and HDR for physical dummy plugs (requires VSYNC override).
      };

      enum class config_option_e {
        disabled,  ///< Disable the configuration for the device.
        verify_only,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_active,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_primary,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_only_display  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
      };

      enum class resolution_option_e {
        disabled,  ///< Do not change resolution.
        automatic,  ///< Change resolution and use the one received from Moonlight.
        manual  ///< Change resolution and use the manually provided one.
      };

      enum class refresh_rate_option_e {
        disabled,  ///< Do not change refresh rate.
        automatic,  ///< Change refresh rate and use the one received from Moonlight.
        manual,  ///< Change refresh rate and use the manually provided one.
        prefer_highest  ///< Prefer the highest available refresh rate for the selected resolution.
      };

      enum class hdr_option_e {
        disabled,  ///< Do not change HDR settings.
        automatic  ///< Change HDR settings and use the state requested by Moonlight.
      };

      enum class hdr_request_override_e {
        automatic,  ///< Use HDR state requested by the client.
        force_on,  ///< Force HDR enabled for the session.
        force_off  ///< Force HDR disabled for the session.
      };

      struct mode_remapping_entry_t {
        std::string requested_resolution;
        std::string requested_fps;
        std::string final_resolution;
        std::string final_refresh_rate;
      };

      struct mode_remapping_t {
        std::vector<mode_remapping_entry_t> mixed;  ///< To be used when `resolution_option` and `refresh_rate_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> resolution_only;  ///< To be use when only `resolution_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> refresh_rate_only;  ///< To be use when only `refresh_rate_option` is set to `automatic`.
      };

      config_option_e configuration_option;
      resolution_option_e resolution_option;
      std::string manual_resolution;  ///< Manual resolution in case `resolution_option == resolution_option_e::manual`.
      refresh_rate_option_e refresh_rate_option;
      std::string manual_refresh_rate;  ///< Manual refresh rate in case `refresh_rate_option == refresh_rate_option_e::manual`.
      hdr_option_e hdr_option;
      hdr_request_override_e hdr_request_override;
      std::chrono::milliseconds config_revert_delay;  ///< Time to wait until settings are reverted (after stream ends/app exists).
      bool remove_virtual_display_after_restore;  ///< Remove captured virtual displays after confirmed final restore (Windows only).
      bool config_revert_on_disconnect;  ///< Specify whether to revert display configuration on client disconnect.
      int paused_virtual_display_timeout_secs;  ///< Optional delay before virtual display cleanup while stream is paused (0 keeps alive).
      enum class helper_engine_e : int {
        automatic,  ///< Use the default v2 state-machine engine.
        v2,  ///< Always use the v2 state-machine engine.
        legacy  ///< Always use the legacy engine.
      };

      bool always_restore_from_golden;  ///< When true, prefer golden snapshot over session snapshots during restore (reduces stuck virtual screens).
      helper_engine_e display_helper_engine;  ///< Which display helper engine to run.
      int snapshot_restore_hotkey;  ///< Virtual-key code for restore hotkey (0 disables).
      std::uint32_t snapshot_restore_hotkey_modifiers;  ///< Modifier flags for the restore hotkey.
      int end_stream_hotkey;  ///< Optional host end-all-streams virtual key (0 disables).
      std::uint32_t end_stream_hotkey_modifiers;  ///< Modifier flags; at least one required.
      bool use_sunshine_virtual_display_driver;  ///< Use the Vibepollo Display Driver instead of rollback drivers such as SudoVDA.
      bool activate_virtual_display;  ///< Auto-activate Sunshine virtual display when selected as the target output.
      int virtual_display_scale_percent;  ///< Virtual-display scale percent (-1 is automatic; 0 preserves the compositor's choice).
      int virtual_display_permanent_count;  ///< Number of always-present Sunshine virtual displays to request when explicitly configured.
      bool virtual_display_permanent_count_configured;  ///< False preserves installs that predate this setting.
      std::vector<std::string> virtual_display_outputs;  ///< Linux connector names reserved for private streaming displays; empty enables managed-VKMS discovery.
      std::vector<std::string> snapshot_exclude_devices;  ///< Device IDs to skip when saving display snapshots.
      mode_remapping_t mode_remapping;
      workarounds_t wa;
      bool vulkan_hdr_layer;  ///< Register the Vulkan HDR implicit layer that exposes HDR surface formats on virtual displays. Disable to recover from Vulkan access violations in third-party apps.
      bool wayland_hdr_compatibility;  ///< Opt in to native KDE/Wayland HDR launch environment compatibility for resolved HDR streams.
    } dd;

    int max_bitrate;  // Maximum bitrate, sets ceiling in kbps for bitrate requested from client
    double minimum_fps_target;  ///< Idle-frame timing target in FPS. Default 20, range 0-1000; 0 uses the capture/encoder path fallback (see configuration docs).
    bool wgc_pacing_smoothing;  ///< Smooth WGC delivered frame cadence under low-latency (Reflex) source caps by snapping the pacing-group re-anchor back onto the prior grid instead of the jittery arrival phase. Disable for byte-for-byte legacy pacing.
    std::string fallback_mode;
    bool ignore_encoder_probe_failure;
    bool wgc_direct_encoder_input;  ///< GPU encoders read the WGC helper's shared frame directly instead of a host-side snapshot copy made on the capture device.
  };

  struct audio_t {
    std::string sink;
    std::string virtual_sink;
    bool stream;
    bool install_steam_drivers;
    bool keep_default;
    bool auto_capture;
    bool sink_capture_only;  ///< Capture the selected Windows audio sink without changing default outputs.
    std::string format {"opus"};  ///< Encoded stream format: Opus, AC-3, or E-AC-3.
  };

  constexpr int ENCRYPTION_MODE_NEVER = 0;  // Never use video encryption, even if the client supports it
  constexpr int ENCRYPTION_MODE_OPPORTUNISTIC = 1;  // Use video encryption if available, but stream without it if not supported
  constexpr int ENCRYPTION_MODE_MANDATORY = 2;  // Always use video encryption and refuse clients that can't encrypt

  struct stream_t {
    std::chrono::milliseconds ping_timeout;

    std::string file_apps;

    int fec_percentage;  ///< Standard FEC percentage (0-255); 0 disables FEC.
    int video_max_batch_size_kb;
    bool pacing_batch_demand_limit;  ///< Experimental per-call demand-based video batch sizing (default off).
    bool pacing_group_demand_limit;  ///< Experimental per-frame demand pacing and batch bound (default off).
    bool host_adaptive_pacing;  ///< Experimental loss-responsive packet spacing for ordinary video, never changing encoder bitrate or FPS (default off).
    int pyrowave_critical_fec_percentage;  ///< Parity on the PyroWave shards holding the coarsest wavelet level (at least 2 shards); 0 = none.

    // Video encryption settings for LAN and WAN streams
    int lan_encryption_mode;
    int wan_encryption_mode;

    // Ceiling on video UDP payload pacing (kbps), including FEC, packet headers
    // and encryption prefixes. Reject nominal demand that cannot fit; never
    // raise the ceiling. 0 retains legacy/adaptive pacing without admission.
    int pacing_max_bitrate_kbps;

    // Limit the packetsize to avoid fragmentation on a low MTU link. 0 = off.
    int packetsize;
  };

  struct nvhttp_t {
    // Could be any of the following values:
    // pc|lan|wan
    std::string origin_web_ui_allowed;

    std::string pkey;
    std::string cert;

    std::string sunshine_name;

    std::string file_state;
    std::string vibeshine_file_state;

    std::string external_ip;
  };

  struct input_t {
    std::unordered_map<int, int> keybindings;

    // Raw client virtual key (0 disables) and client-relative controller slot.
    int guide_button_key;
    int guide_button_controller;
    std::chrono::milliseconds back_button_timeout;
    std::chrono::milliseconds key_repeat_delay;
    std::chrono::duration<double> key_repeat_period;

    std::string gamepad;
    bool ds4_back_as_touchpad_click;
    bool motion_as_ds4;
    bool touchpad_as_ds4;
    // When forcing DS5 emulation via Inputtino, randomize the virtual controller MAC
    // to avoid client-side config mixing when controllers are swapped.
    bool ds5_inputtino_randomize_mac;
    // Apply native Sony audio endpoint compatibility to streamed Proton launches.
    bool proton_dualsense_compatibility;
    // Strength lift for streamed native actuator waveforms; 1.0 is unchanged.
    double dualsense_haptics_gain;

    bool keyboard;
    bool mouse;
    std::string keyboard_mouse_backend;
    bool controller;

    bool always_send_scancodes;

    bool high_resolution_scrolling;
    bool native_pen_touch;

    bool enable_input_only_mode;
    bool forward_rumble;
  };

  struct frame_limiter_t {
    enum class virtual_display_capture_mode_e {
      enabled,
      disabled,
      legacy,
      vrr,  ///< Fixed 1000 Hz virtual display.
    };

    bool enable {false};

    // Provider selector. Linux defaults to Proton with a MangoHUD overlay;
    // Windows defaults to RTSS or NVIDIA Control Panel.
    // Supported values: "auto", "mangohud", "proton", "mangohud-proton",
    // "nvidia-control-panel", "rtss", "none".
    std::string provider;

    // Optional FPS limit override in millihertz. 0 uses the stream's requested FPS.
    std::uint32_t fps_limit_millihz {0};

    // Linux MangoHUD overlay presentation. "custom" preserves the user's
    // configuration; 1-4 select MangoHUD's standard built-in presets.
    std::string mangohud_preset {"custom"};
    bool mangohud_always_show_graph {false};
    // MangoHUD's own limiter timing. Early favors smooth pacing; late favors latency.
    std::string mangohud_limiter_method {"late"};

    // When enabled, Sunshine forces the NVIDIA driver VSYNC setting to Off during streams when available.
    // When NVIDIA overrides are unavailable, the display helper falls back to the highest refresh rate instead.
    // Restores the previous VSYNC state when streaming stops.
    bool disable_vsync {false};

    // Virtual-display capture policy. Enabled keeps the virtual display at a fixed 4x
    // refresh and lets WGC admit 2x desktop / 4x game frames without changing the mode.
    // VRR holds the virtual display at a fixed 1000 Hz regardless of stream FPS, with the
    // same WGC admission: DWM composes and WGC timestamps frames on the display's refresh
    // grid, so 1000 Hz keeps every frame within 1 ms of when the game presented it for
    // clients that pace playback from RTP timestamps.
    // Legacy uses a fixed 2x refresh; disabled leaves the automatic policy off.
    virtual_display_capture_mode_e virtual_display_capture_mode {
      virtual_display_capture_mode_e::enabled
    };

    [[nodiscard]] bool virtual_display_limiter_enabled() const {
      return virtual_display_capture_mode != virtual_display_capture_mode_e::disabled;
    }

    [[nodiscard]] bool game_aware_virtual_display_refresh_enabled() const {
      return virtual_display_capture_mode == virtual_display_capture_mode_e::enabled ||
             virtual_display_capture_mode == virtual_display_capture_mode_e::vrr;
    }

    [[nodiscard]] int fixed_virtual_display_refresh_multiplier() const {
      if (virtual_display_capture_mode == virtual_display_capture_mode_e::legacy) {
        return 2;
      }
      return virtual_display_capture_mode == virtual_display_capture_mode_e::enabled ? 4 : 1;
    }

    // Exact virtual-display refresh that replaces the multiplier; 0 when unused. VRR mode
    // always uses it; Automatic uses it when the client requested VRR presentation
    // (clientVrrRequested), because such clients pace playback from the RTP timestamps.
    [[nodiscard]] std::uint32_t fixed_virtual_display_refresh_millihz(const bool client_vrr_requested = false) const {
      const bool vrr = virtual_display_capture_mode == virtual_display_capture_mode_e::vrr ||
                       (client_vrr_requested && virtual_display_capture_mode == virtual_display_capture_mode_e::enabled);
      return vrr ? 1'000'000u : 0u;
    }
  };

  // Windows-only: RTSS integration settings
  struct rtss_t {
    // RTSS install path. If empty, defaults to "%PROGRAMFILES%/RivaTuner Statistics Server"
    std::string install_path;

    // SyncLimiter mode. One of: "async", "front edge sync", "back edge sync", "nvidia reflex".
    // If empty or unrecognized, SyncLimiter is not modified.
    std::string frame_limit_type;

    // When enabled, the configured SyncLimiter mode may replace the automatic NVIDIA Reflex
    // policy for virtual-display streams. Game-provided frame generation still selects Reflex
    // unless the app/client supplies an explicit RTSS mode override.
    bool allow_virtual_display_override {false};
  };

  struct lossless_scaling_t {
    std::string exe_path;
    bool legacy_auto_detect {false};
  };

  namespace flag {
    enum flag_e : std::size_t {
      PIN_STDIN = 0,  ///< Read PIN from stdin instead of http
      FRESH_STATE,  ///< Do not load or save state
      FORCE_VIDEO_HEADER_REPLACE,  ///< force replacing headers inside video data
      UPNP,  ///< Try Universal Plug 'n Play
      CONST_PIN,  ///< Use "universal" pin
      FLAG_SIZE  ///< Number of flags
    };
  }  // namespace flag

  struct prep_cmd_t {
    prep_cmd_t(std::string &&do_cmd, std::string &&undo_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        undo_cmd(std::move(undo_cmd)),
        elevated(std::move(elevated)) {
    }

    explicit prep_cmd_t(std::string &&do_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        elevated(std::move(elevated)) {
    }

    std::string do_cmd;
    std::string undo_cmd;
    bool elevated;
  };

  struct server_cmd_t {
    server_cmd_t(std::string &&cmd_name, std::string &&cmd_val, bool &&elevated):
        cmd_name(std::move(cmd_name)),
        cmd_val(std::move(cmd_val)),
        elevated(std::move(elevated)) {
    }

    std::string cmd_name;
    std::string cmd_val;
    bool elevated;
  };

  struct sunshine_t {
    bool hide_tray_controls;
    bool enable_pairing;
    bool enable_discovery;
    bool envvar_compatibility_mode;
    std::string locale;
    int min_log_level;
    std::bitset<flag::FLAG_SIZE> flags;
    std::string credentials_file;

    std::string username;
    std::string password;
    std::string salt;

    std::string config_file;

    struct cmd_t {
      std::string name;
      int argc;
      char **argv;
    } cmd;

    std::uint16_t port;
    std::string address_family;
    std::string bind_address;

    std::string log_file;
    bool notify_pre_releases;
    bool legacy_ordering;
    bool system_tray;
    std::vector<prep_cmd_t> prep_cmds;
    std::vector<prep_cmd_t> state_cmds;
    std::vector<server_cmd_t> server_cmds;
    std::chrono::seconds session_token_ttl;  ///< Session token time-to-live (seconds)
    std::chrono::seconds remember_me_refresh_token_ttl;  ///< Trusted device (remember-me) refresh TTL
    // Interval in seconds between automatic update checks (0 disables periodic checks)
    int update_check_interval_seconds {86400};
    bool session_history_enabled {true};  ///< Persist stream/session history to SQLite
    int session_history_ttl_days {0};  ///< Delete ended sessions older than this many days (0 disables age pruning)
    int session_history_db_size_limit_mb {0};  ///< Approximate live DB quota in MiB (0 disables size pruning)
    std::vector<std::string> csrf_allowed_origins;
    bool hardware_metrics {false};  ///< Allow paired streaming clients to request hardware metrics
    int hardware_metrics_interval {1000};  ///< Minimum client sample interval, in milliseconds
    bool realtime_stats_enabled {true};  ///< Sample live host stats (CPU/GPU/RAM/VRAM) for the web UI
    int realtime_stats_poll_interval_ms {2000};  ///< Host stats sampler interval in milliseconds
    bool lid_close_ends_streams {true};  ///< macOS: end streams when a MacBook's lid closes, even if the Mac stays awake.
  };

  extern video_t video;
  extern audio_t audio;
  extern stream_t stream;
  // One snapshot of the last completed apply; 0 preserves ENet defaults.
  std::chrono::milliseconds get_control_peer_timeout();
  // Last completed apply, sampled when a PyroWave session creates its encoder.
  bool get_pyrowave_high_priority();
  extern nvhttp_t nvhttp;
  extern input_t input;
  extern frame_limiter_t frame_limiter;
  extern rtss_t rtss;
  extern lossless_scaling_t lossless_scaling;
  extern sunshine_t sunshine;

  // Only the last completed apply_config publishes this lock-free snapshot.
  hardware_metrics_settings_t get_hardware_metrics_settings();

  int parse(int argc, char *argv[]);
  std::unordered_map<std::string, std::string> parse_config(const std::string_view &file_content);
#ifdef _WIN32
  bool vulkan_hdr_layer_preference(std::string_view file_content);
#endif

  /**
   * Merge one raw configuration layer into another while treating the Windows
   * capture-adapter name and persistent PnP identity as a single value.
   *
   * A layer that supplies adapter_name without adapter_pnp_id intentionally
   * selects legacy name-only behavior and clears an inherited PnP identity.
   * adapter_pnp_id without adapter_name is ignored.
   */
  void merge_config_overrides(
    std::unordered_map<std::string, std::string> &base,
    const std::unordered_map<std::string, std::string> &overrides
  );
  bool adapter_config_overrides_compatible_with_active(
    const std::unordered_map<std::string, std::string> &requested_overrides
  );

  // Resolve Stream Audio over the file + CLI settings using this request's merged app/client overrides.
  bool stream_audio_for_session(const std::unordered_map<std::string, std::string> &overrides);

  // Resolve only this session's app/client layers over file + CLI settings.
  // Never inherit the shared capture owner's process-wide runtime overrides.
  ::input::guide_button_config_t guide_button_config_for_session(
    const std::unordered_map<std::string, std::string> &app_overrides = {},
    const std::unordered_map<std::string, std::string> &client_overrides = {}
  );

  // Hot-reload helpers
  // The optional caller-scoped hook runs after effective settings are installed
  // and before this apply dispatches REVERT. It cannot veto REVERT and must not
  // recursively enter the configuration gate.
  void apply_config_now(const display_transition::before_mutation_f &before_display_mutation = {});
  void mark_deferred_reload();
  void maybe_apply_deferred();

  // Gate helpers so session start/resume can hold a shared lock while apply holds a unique lock.
  std::shared_lock<std::shared_mutex> acquire_apply_read_gate();
  // Catalog refresh shares the same gate and uses nonblocking admission.
  std::shared_mutex &apply_gate_mutex();
  void record_active_adapter_config();

  // Runtime, non-persisted config overrides (e.g. per-application overrides).
  // Values use the same raw representation as the config file (strings for string keys,
  // JSON dumps for non-string keys).
  void set_runtime_config_overrides(std::unordered_map<std::string, std::string> overrides);
  void clear_runtime_config_overrides();
  std::unordered_map<std::string, std::string> runtime_config_overrides_snapshot();
  bool has_runtime_config_override(std::string_view key);
  bool runtime_config_override_enabled(std::string_view key);
  bool has_runtime_config_overrides();

  void set_runtime_output_name_override(std::optional<std::string> output_name);
  std::optional<std::string> runtime_output_name_override();
  /** Connector claimed by the exclusive Linux game that owns the current output override. */
  std::optional<std::string> exclusive_private_capture_output();
  std::string get_active_output_name();

  // A recovery worker can publish a temporary virtual-output override.  The
  // lease makes rollback conditional so an older recovery cannot erase an
  // override installed by a newer session.
  using runtime_output_override_lease_t = std::uint64_t;
  runtime_output_override_lease_t set_runtime_output_name_override_with_lease(std::string output_name, std::optional<std::string> exclusive_private_capture = std::nullopt);
  // Only a retained private selection can be replaced on physical resume.
  runtime_output_override_lease_t replace_retained_private_capture(std::optional<std::string> physical_output);
  bool clear_runtime_output_name_override_if_lease(runtime_output_override_lease_t lease);

#ifdef _WIN32
  // The lock-screen virtual-output retry worker is owned work.  Main stops
  // and joins it before configuration, display-helper, and mail teardown.
  void request_deferred_virtual_output_reapply_shutdown();
  void join_deferred_virtual_output_reapply_worker();
#endif
}  // namespace config
