#include "remote_session.h"
#include "legacy_generated_app_identities.h"
#include "utility.h"
#include "uuid.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <mutex>
#include <unordered_set>

namespace remote_session {
  namespace {
    std::mutex monitor_runtime_hooks_mutex;
    monitor_runtime_hooks_t monitor_runtime_hooks;
    display_target::probe_t exact_target_probe;
    // Moonlight refreshes the app catalogue after the first synthetic launch
    // failure before the user can launch Terminate again. That round trip can
    // exceed ten seconds on mobile clients even when the second launch is
    // immediate from the user's perspective.
    constexpr auto terminate_confirmation_window = std::chrono::seconds {60};
    struct terminate_confirmation_t {
      std::uint64_t generation {};
      std::int32_t app_id {};
      std::chrono::steady_clock::time_point expires_at {};
    };
    std::mutex terminate_confirmation_mutex;
    std::unordered_map<std::string, terminate_confirmation_t> terminate_confirmations;
    struct app_replacement_confirmation_t {
      std::uint64_t generation {};
      std::int32_t requested_app_id {};
      std::chrono::steady_clock::time_point expires_at {};
    };
    std::mutex app_replacement_confirmation_mutex;
    std::unordered_map<std::string, app_replacement_confirmation_t> app_replacement_confirmations;
    bool equal_folded(std::string_view left, std::string_view right) {
      if (left.size() != right.size()) return false;
      for (std::size_t i = 0; i < left.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(left[i])) != std::tolower(static_cast<unsigned char>(right[i]))) return false;
      }
      return true;
    }
    bool contains(const std::vector<std::string> &values, std::string_view value) {
      return std::find(values.begin(), values.end(), value) != values.end();
    }

    struct control_identity_t {
      control_e control;
      std::int32_t primary;
      std::int32_t secondary;
      std::int32_t legacy;
      std::string_view uuid;
    };
    // One authority for every fixed wire identity, including cached old tiles.
    constexpr std::array control_identities {
      control_identity_t {control_e::resume, resume_id, secondary_resume_id, 2147483601, "9a1c5a25-58fe-40e0-b9aa-7d3f00000001"},
      control_identity_t {control_e::disconnect_monitor, disconnect_monitor_id, 0, 2147483602, "9a1c5a25-58fe-40e0-b9aa-7d3f00000002"},
      control_identity_t {control_e::disconnect_input, disconnect_input_id, 0, 2147483603, "9a1c5a25-58fe-40e0-b9aa-7d3f00000003"},
      control_identity_t {control_e::terminate, terminate_id, secondary_terminate_id, 2147483604, "9a1c5a25-58fe-40e0-b9aa-7d3f00000004"},
      control_identity_t {control_e::monitor, monitor_id, secondary_monitor_id, 2147483605, "9a1c5a25-58fe-40e0-b9aa-7d3f00000005"},
      control_identity_t {control_e::input, input_id, secondary_input_id, 2147483606, "9a1c5a25-58fe-40e0-b9aa-7d3f00000006"},
      control_identity_t {control_e::running_game, running_game_id, 0, 0, "9a1c5a25-58fe-40e0-b9aa-7d3f00000007"},
    };

    bool configured_identity(const std::int32_t id, const std::vector<app_t> &configured) {
      const auto numeric = std::to_string(id);
      return std::any_of(configured.begin(), configured.end(), [&](const app_t &app) {
        return app.id == id || contains(app.id_aliases, numeric);
      });
    }

    std::string ranked_title(const std::string_view rank, const std::string_view title) {
      return std::string {rank} + std::string {title};
    }
    app_t prioritized_secondary_control(const control_e control) {
      auto app = synthetic(control);
      switch (control) {
        case control_e::monitor: app.id = secondary_monitor_id; app.title = ranked_title("    ", app.title); break;
        case control_e::input: app.id = secondary_input_id; app.title = ranked_title("   ", app.title); break;
        case control_e::resume: app.id = secondary_resume_id; app.title = ranked_title("  ", app.title); break;
        case control_e::terminate: app.id = secondary_terminate_id; app.title = ranked_title(" ", app.title); break;
        default: break;
      }
      return app;
    }
    bool owns_game(const caller_t &caller, const game_t &game) { return game.running && caller.paired && caller.uuid == game.owner_uuid; }
  }

  bool reserved_name(const std::string_view name) {
    const auto first_visible = name.find_first_not_of(" \t\r\n");
    const auto visible_name = first_visible == std::string_view::npos ? std::string_view {} : name.substr(first_visible);
    return equal_folded(visible_name, "Remote Input") || equal_folded(visible_name, "Remote Monitor") || equal_folded(visible_name, "Virtual Display") || equal_folded(visible_name, "Terminate");
  }

  control_e identify(const std::int32_t id, const std::string_view uuid) {
    // A numeric fixed control has one meaning even if a stale request also
    // supplies an unrelated UUID. Zero is never a numeric control identity.
    for (const auto &identity : control_identities) {
      if (id > 0 && (id == identity.primary || id == identity.secondary || id == identity.legacy)) return identity.control;
    }
    for (const auto &identity : control_identities) {
      if (uuid == identity.uuid) return identity.control;
    }
    return control_e::none;
  }

  std::string_view monitor_profile_uuid_error(const std::string_view uuid, const std::vector<std::string_view> &configured_uuids) {
    try {
      const auto parsed = uuid_util::uuid_t::parse_raw(std::string {uuid});
      if (std::all_of(std::begin(parsed.b8), std::end(parsed.b8), [](const auto byte) { return byte == 0; })) {
        return "Remote Monitor profile requires a non-nil UUID.";
      }
    } catch (const std::invalid_argument &) {
      return "Remote Monitor profile requires a valid literal UUID.";
    }
    for (const auto &identity : control_identities) {
      if (equal_folded(uuid, identity.uuid)) return "Remote Monitor profile UUID is reserved for a builtin control.";
    }
    // Native legacy entries may be appended after configured JSON rows. Their
    // identities remain unavailable to marked profiles even while disabled.
    for (const auto identity : proc::legacy_generated_app_uuids) {
      if (equal_folded(uuid, identity)) return "Remote Monitor profile UUID is reserved for a builtin control.";
    }
    if (std::count_if(configured_uuids.begin(), configured_uuids.end(), [&](const auto other) { return equal_folded(uuid, other); }) > 1) {
      return "Remote Monitor profile UUID conflicts with another configured application.";
    }
    return {};
  }

  bool configured_app_id(const std::int32_t id) {
    return id > 0 && identify(id) == control_e::none;
  }

  control_e identify(const std::int32_t id, const std::string_view uuid, const std::int32_t running_app_id, const std::vector<app_t> &configured) {
    const auto control = identify(id, uuid);
    if (control != control_e::none) return control;
    // Configured UUIDs and their current/retained numeric IDs keep their normal
    // meaning. Only an unoccupied numeric-only tile is a contextual control.
    if (!uuid.empty() || configured_identity(id, configured)) return control_e::none;
    return running_app_id > 0 && id == synthetic_running_game_id(running_app_id, configured) ?
             control_e::running_game : control_e::none;
  }

  std::string synthetic_uuid(const control_e control) {
    const auto suffix = static_cast<unsigned>(control);
    return suffix >= 1 && suffix <= 7 ? "9a1c5a25-58fe-40e0-b9aa-7d3f0000000" + std::to_string(suffix) : std::string {};
  }

  app_t synthetic(const control_e control) {
    switch (control) {
      case control_e::resume: return {resume_id, synthetic_uuid(control), "Resume", true};
      case control_e::disconnect_monitor: return {disconnect_monitor_id, synthetic_uuid(control), "Disconnect Monitor", true};
      case control_e::disconnect_input: return {disconnect_input_id, synthetic_uuid(control), "Disconnect Input", true};
      case control_e::terminate: return {terminate_id, synthetic_uuid(control), "Terminate", true};
      case control_e::monitor: return {monitor_id, synthetic_uuid(control), "Remote Monitor", true};
      case control_e::input: return {input_id, synthetic_uuid(control), "Remote Input", true};
      default: return {};
    }
  }

  std::int32_t synthetic_running_game_id(const std::int32_t app_id, const std::vector<app_t> &configured) {
    // Preserve the previous app/art-derived ID whenever unambiguous. Probe
    // deterministically past fixed controls, configured current IDs and safe
    // aliases. The same complete snapshot is used by projection and routing.
    constexpr std::uint32_t positive_id_mask = 0x7fffffffU;
    constexpr std::uint32_t identity_salt = 0x40000000U;
    const auto source = static_cast<std::uint32_t>(app_id) & positive_id_mask;
    auto candidate = (source ^ identity_salt) & positive_id_mask;
    while (candidate == source || !configured_app_id(static_cast<std::int32_t>(candidate)) || configured_identity(static_cast<std::int32_t>(candidate), configured)) {
      candidate = candidate == positive_id_mask ? 1 : candidate + 1;
    }
    return static_cast<std::int32_t>(candidate);
  }

  app_t synthetic_running_game(const app_t &game, const std::vector<app_t> &configured) {
    // Moonlight clients commonly alphabetize the received catalogue. Ranked
    // leading spaces keep this resume-only duplicate first, followed by
    // Remote Monitor, Remote Input, Resume, and Terminate, without changing
    // visible labels.
    return {
      synthetic_running_game_id(game.id, configured),
      synthetic_uuid(control_e::running_game),
      ranked_title("     ", game.title),
      true,
    };
  }

  void cached_game_tiles_t::remember(const std::string_view client_uuid, const std::int32_t tile_id, const app_t &game) {
    if (client_uuid.empty() || tile_id <= 0 || identify(tile_id) != control_e::none || game.id <= 0) return;

    std::lock_guard lock {mutex_};
    auto &entries = clients_[std::string {client_uuid}];
    const auto same_target = [&](const entry_t &entry) {
      if (entry.tile_id != tile_id) return false;
      return !game.uuid.empty() ? entry.game.uuid == game.uuid :
                                  entry.game.uuid.empty() && entry.game.id == game.id && entry.game.title == game.title;
    };
    if (const auto it = std::find_if(entries.begin(), entries.end(), same_target); it != entries.end()) {
      it->game = game;
      return;
    }

    // A paired client cannot grow this cache without bound by cycling covers.
    constexpr std::size_t max_tiles_per_client = 1024;
    if (entries.size() == max_tiles_per_client) entries.erase(entries.begin());
    entries.push_back({tile_id, game});
  }

  cached_game_resolution_t cached_game_tiles_t::resolve(
    const std::string_view client_uuid,
    const std::int32_t tile_id,
    const std::string_view tile_uuid,
    const std::vector<app_t> &configured
  ) const {
    const auto running_uuid = synthetic_uuid(control_e::running_game);
    if (client_uuid.empty() || (!tile_uuid.empty() && tile_uuid != running_uuid) ||
        (tile_id <= 0 && tile_uuid.empty()) || (tile_id > 0 && identify(tile_id) != control_e::none)) {
      return {};
    }

    // Numeric-only requests for a configured ID or retained alias always use
    // that configured app, even if a stale tile once occupied the same ID.
    if (tile_id > 0 && tile_uuid.empty() && configured_identity(tile_id, configured)) return {};

    std::lock_guard lock {mutex_};
    const auto client = clients_.find(std::string {client_uuid});
    if (client == clients_.end()) return {};

    const entry_t *match = nullptr;
    for (const auto &entry : client->second) {
      if (tile_id > 0 && entry.tile_id != tile_id) continue;
      if (match) {
        const bool same_target = !entry.game.uuid.empty() ? entry.game.uuid == match->game.uuid :
                                  match->game.uuid.empty() && entry.game.id == match->game.id && entry.game.title == match->game.title;
        if (!same_target) return {cached_game_status_e::unavailable, std::nullopt};
      }
      match = &entry;
    }
    if (!match) return {};

    // An explicit synthetic UUID identifies a conflicting stale tile.
    if (tile_id > 0 && configured_identity(tile_id, configured)) {
      return {cached_game_status_e::unavailable, std::nullopt};
    }

    const app_t *target = nullptr;
    for (const auto &app : configured) {
      const bool same_target = !match->game.uuid.empty() ? app.uuid == match->game.uuid :
                               app.uuid.empty() && app.id == match->game.id && app.title == match->game.title;
      if (!same_target) continue;
      if (target || app.monitor_profile) return {cached_game_status_e::unavailable, std::nullopt};
      target = &app;
    }
    return target ? cached_game_resolution_t {cached_game_status_e::resolved, *target} :
                    cached_game_resolution_t {cached_game_status_e::unavailable, std::nullopt};
  }

  std::optional<std::string_view> synthetic_artwork_filename(const control_e control) {
    switch (control) {
      case control_e::resume: return "resume.png";
      case control_e::disconnect_monitor: return "disconnect-remote-monitor.png";
      case control_e::disconnect_input: return "disconnect-remote-input.png";
      case control_e::terminate: return "terminate.png";
      case control_e::monitor: return "remote-monitor.png";
      case control_e::input: return "remote-input.png";
      default: return std::nullopt;
    }
  }

  bool exposes_active_game(
    const caller_t &caller,
    const game_t &game,
    const owner_t &owner,
    const bool remote_sessions_active,
    const bool replacement_confirmation_active
  ) {
    if (!game.running) return false;
    if (replacement_confirmation_active) return true;
    return owner.role == role_e::none && owns_game(caller, game);
  }

  bool allows_normal_game_cancel(const caller_t &caller, const game_t &game, const bool remote_sessions_active) {
    return game.running && caller.paired && caller.may_terminate && (!remote_sessions_active || owns_game(caller, game));
  }

  projection_t project(const caller_t &caller, const game_t &game, const owner_t &owner, const std::vector<app_t> &configured, const bool remote_sessions_active) {
    projection_t result;
    std::vector<app_t> visible_configured;
    std::copy_if(configured.begin(), configured.end(), std::back_inserter(visible_configured), [&](const app_t &app) {
      if (app.monitor_profile) {
        std::vector<std::string_view> uuids;
        for (const auto &configured_app : configured) uuids.push_back(configured_app.uuid);
        if (!monitor_profile_uuid_error(app.uuid, uuids).empty()) return false;
      }
      const auto control = identify(0, app.uuid);
      return app.catalogue_visible && control != control_e::input && control != control_e::monitor &&
             (app.uuid == VIRTUAL_DISPLAY_UUID || app.monitor_profile || !reserved_name(app.title));
    });
    if (owner.role == role_e::monitor) {
      // Moonlight caches the list it fetches as the Monitor stream ends and
      // only reloads it on a timer. Keep the configured apps beside the Monitor
      // controls so that cached list never strands the client. Launch admission
      // still decides what may start while the Monitor is kept. Other Monitor
      // profiles conflict until Disconnect Monitor, so they stay hidden here.
      result.catalogue = {synthetic(control_e::resume), synthetic(control_e::disconnect_monitor)};
      if (owner.builtin_monitor && caller.may_launch) {
        result.catalogue.push_back(synthetic(control_e::monitor));
      }
      std::copy_if(visible_configured.begin(), visible_configured.end(), std::back_inserter(result.catalogue), [](const app_t &app) {
        return !app.monitor_profile;
      });
      return result;
    }
    // Moonlight refreshes the catalogue before asynchronous input teardown
    // completes, then caches it. Keep the owner's Remote Input tile visible
    // so leaving a stream does not remove its reconnect entry.
    if (!game.running && !remote_sessions_active && owner.role == role_e::none) {
      result.catalogue = std::move(visible_configured);
      result.catalogue.push_back(synthetic(control_e::input));
      result.catalogue.push_back(synthetic(control_e::monitor));
      return result;
    }
    if (owns_game(caller, game)) {
      result.free = false;
      result.current_game = game.app.id;
      result.catalogue = visible_configured;
      result.catalogue.push_back(synthetic(control_e::input));
      result.catalogue.push_back(synthetic(control_e::monitor));
      return result;
    }
    if (game.running) {
      // Secondary clients are told the host is free so they can choose any
      // configured app. Keep that complete catalogue, but add a distinct,
      // resume-only copy of the active game at the front. The configured copy
      // remains available under its normal identity.
      result.catalogue = {
        synthetic_running_game(game.app, configured),
        prioritized_secondary_control(control_e::resume),
        prioritized_secondary_control(control_e::terminate),
      };
      result.catalogue.insert(result.catalogue.end(), visible_configured.begin(), visible_configured.end());
      result.catalogue.push_back(prioritized_secondary_control(control_e::input));
      result.catalogue.push_back(prioritized_secondary_control(control_e::monitor));
      return result;
    }
    result.catalogue = visible_configured;
    result.catalogue.push_back(synthetic(control_e::input));
    result.catalogue.push_back(synthetic(control_e::monitor));
    return result;
  }

  dispatch_t dispatch(const caller_t &caller, const game_t &game, const owner_t &owner, const control_e control) {
    dispatch_t result {.control = control};
    switch (control) {
      case control_e::resume:
      case control_e::running_game:
        result.permission = permission_e::view;
        result.allowed = caller.may_view && (game.running || owner.role == role_e::monitor);
        result.resume = result.allowed;
        if (result.allowed) {
          result.resume_role = owner.role == role_e::monitor ? role_e::monitor : role_e::game;
        }
        break;
      case control_e::input:
        result.permission = permission_e::launch;
        // As with Monitor, only this caller's ownership is passed here. The
        // launch path retires its previous input generation before admission.
        result.allowed = caller.may_launch && (owner.role == role_e::none || owner.role == role_e::input);
        break;
      case control_e::monitor:
        result.permission = permission_e::launch;
        // A paired Monitor owner can launch the same tile to resume or add a
        // screen. The launch handler selects the display and deduplicates retries.
        result.allowed = caller.may_launch && (owner.role == role_e::none || owner.role == role_e::monitor);
        result.resume = result.allowed && owner.role == role_e::monitor;
        if (result.resume) result.resume_role = role_e::monitor;
        break;
      case control_e::terminate:
        result.permission = permission_e::terminate;
        result.allowed = caller.may_terminate && game.running;
        result.terminate = result.allowed;
        break;
      case control_e::disconnect_monitor:
        result.permission = permission_e::terminate;
        result.allowed = caller.may_terminate && (owner.role == role_e::monitor || owner.role == role_e::none);
        result.already_complete = result.allowed && owner.role == role_e::none;
        break;
      case control_e::disconnect_input:
        result.permission = permission_e::terminate;
        result.allowed = caller.may_terminate && (owner.role == role_e::input || owner.role == role_e::none);
        result.already_complete = result.allowed && owner.role == role_e::none;
        break;
      default: break;
    }
    return result;
  }

  bool joins_existing_game_output(
    const role_e role,
    const bool stream_active,
    const bool retained_output_ready,
    const bool exclusive_retained_owner
  ) {
    return role == role_e::game && (stream_active || (retained_output_ready && !exclusive_retained_owner));
  }

  bool is_secondary_game_client(const std::string_view app_owner_uuid, const std::string_view caller_uuid) {
    return !app_owner_uuid.empty() && app_owner_uuid != caller_uuid;
  }

  std::string_view stream_start_response_key(const bool launched_from_applist) {
    return launched_from_applist ? "gamesession" : "resume";
  }

  std::optional<control_completion_t> successful_control_completion(const control_e control) {
    // These entries are host controls presented through Moonlight's launch UI,
    // not streamable applications. Apollo established 410 as the deliberate
    // launch failure that completes the action and displays its message instead
    // of making Moonlight wait for a nonexistent RTSP session URL.
    switch (control) {
      case control_e::disconnect_monitor: return control_completion_t {410, "Remote Monitor disconnected successfully."};
      case control_e::disconnect_input: return control_completion_t {410, "Remote Input disconnected successfully."};
      case control_e::terminate: return control_completion_t {410, "Active stream terminated. Remote Monitor and Remote Input remain connected."};
      default: return std::nullopt;
    }
  }

  bool requires_termination_confirmation(const bool terminate_on_first_request, const bool caller_owns_active_game) {
    // The original game client is not affected by the extra-client safety
    // guard. The setting only opts secondary clients into the one-request path.
    return !terminate_on_first_request && !caller_owns_active_game;
  }

  terminate_confirmation_e arm_or_confirm_termination(
    const std::string_view client_uuid,
    const std::uint64_t generation,
    const std::int32_t app_id,
    const std::chrono::steady_clock::time_point now
  ) {
    std::lock_guard lock {terminate_confirmation_mutex};
    const auto it = terminate_confirmations.find(std::string {client_uuid});
    if (it != terminate_confirmations.end()) {
      const auto pending = it->second;
      terminate_confirmations.erase(it);
      if (pending.generation == generation && pending.app_id == app_id && pending.expires_at > now) {
        return terminate_confirmation_e::confirmed;
      }
    }
    terminate_confirmations.insert_or_assign(
      std::string {client_uuid},
      terminate_confirmation_t {generation, app_id, now + terminate_confirmation_window}
    );
    return terminate_confirmation_e::prompt;
  }

  std::string_view termination_confirmation_message() {
    return "This will close the active stream but leave Remote Monitor and Remote Input connected. Launch Terminate again within 60 seconds to confirm this was intentional.";
  }

  void clear_termination_confirmation(const std::string_view client_uuid) {
    std::lock_guard lock {terminate_confirmation_mutex};
    terminate_confirmations.erase(std::string {client_uuid});
  }

  app_replacement_confirmation_e arm_or_confirm_app_replacement(
    const std::string_view client_uuid,
    const std::uint64_t generation,
    const std::int32_t requested_app_id,
    const std::chrono::steady_clock::time_point now
  ) {
    std::lock_guard lock {app_replacement_confirmation_mutex};
    const auto it = app_replacement_confirmations.find(std::string {client_uuid});
    if (it != app_replacement_confirmations.end()) {
      const auto pending = it->second;
      app_replacement_confirmations.erase(it);
      if (pending.generation == generation &&
          pending.requested_app_id == requested_app_id &&
          pending.expires_at > now) {
        return app_replacement_confirmation_e::confirmed;
      }
    }
    app_replacement_confirmations.insert_or_assign(
      std::string {client_uuid},
      app_replacement_confirmation_t {generation, requested_app_id, now + terminate_confirmation_window}
    );
    return app_replacement_confirmation_e::prompt;
  }

  bool app_replacement_confirmation_active(
    const std::string_view client_uuid,
    const std::uint64_t generation,
    const std::chrono::steady_clock::time_point now
  ) {
    std::lock_guard lock {app_replacement_confirmation_mutex};
    const auto it = app_replacement_confirmations.find(std::string {client_uuid});
    if (it == app_replacement_confirmations.end()) return false;
    if (it->second.generation == generation && it->second.expires_at > now) return true;
    app_replacement_confirmations.erase(it);
    return false;
  }

  std::string_view app_replacement_confirmation_message() {
    return "An app is already running. Launch this app again within 60 seconds to confirm that you want to close it.";
  }

  void clear_app_replacement_confirmation(const std::string_view client_uuid) {
    std::lock_guard lock {app_replacement_confirmation_mutex};
    app_replacement_confirmations.erase(std::string {client_uuid});
  }

  bool input_uses_display_or_audio(const role_e role) { return role != role_e::input; }

  bool uses_audio(const role_e role, const bool mute_remote_monitor, const bool enable_remote_input_audio) {
    if (role == role_e::input) {
      return enable_remote_input_audio;
    }
    return !(role == role_e::monitor && mute_remote_monitor);
  }

  bool uses_host_audio(const role_e role) { return role == role_e::monitor; }

  bool disconnect_monitor_after_stream(
    const bool disconnect_on_stream_end,
    const bool disconnect_on_client_disconnect,
    const bool client_disconnected
  ) {
    return disconnect_on_stream_end || (disconnect_on_client_disconnect && client_disconnected);
  }

  capture_plan_t capture_plan(const role_e role, std::optional<std::string> output) {
    if (role == role_e::input) {
      return {.source = capture_source_e::synthetic_black};
    }
    if (role == role_e::monitor) {
      if (!output || output->empty()) {
        return {.source = capture_source_e::invalid};
      }
      return {.source = capture_source_e::exact_output, .output = std::move(output)};
    }
    return {.source = capture_source_e::active_output};
  }

  std::optional<monitor_profile_t> select_monitor_profile(
    monitor_profile_t requested,
    const std::optional<monitor_profile_t> &retained
  ) {
    if (requested.uuid.empty()) return std::nullopt;
    if (!retained) return requested;
    if (retained->uuid != requested.uuid) return std::nullopt;
    // The built-in Monitor retains its existing live-configuration semantics.
    // Explicit profiles use their accepted application snapshot until release.
    return identify(0, retained->uuid) == control_e::monitor ? requested : *retained;
  }

  std::optional<std::size_t> select_monitor_slot(const monitor_slots_t &slots, const bool allow_create) {
    using state = monitor_slot_state_e;
    const auto retained = std::find(slots.begin(), slots.end(), state::retained);
    if (retained != slots.end()) return retained - slots.begin();
    if (!allow_create || std::any_of(slots.begin(), slots.end(), [](const auto slot) {
          return slot == state::starting || slot == state::stopping;
        })) return std::nullopt;
    const auto free = std::find(slots.begin(), slots.end(), state::empty);
    if (free == slots.end()) return std::nullopt;
    return free - slots.begin();
  }

  void register_monitor_runtime_hooks(monitor_runtime_hooks_t hooks) {
    std::lock_guard lock {monitor_runtime_hooks_mutex};
    monitor_runtime_hooks = std::move(hooks);
  }

  monitor_runtime_state_t activate_or_resume_monitor(const std::string_view client_uuid, const std::string_view client_label, const std::string_view requested_mode, const bool hdr_requested, const std::uint64_t generation) {
    std::function<monitor_runtime_state_t(std::string_view, std::string_view, std::string_view, bool, std::uint64_t)> activate;
    {
      std::lock_guard lock {monitor_runtime_hooks_mutex};
      activate = monitor_runtime_hooks.activate_or_resume;
    }
    return activate ? activate(client_uuid, client_label, requested_mode, hdr_requested, generation) : monitor_runtime_state_t {.retryable = true, .error = "Remote Monitor topology is not ready."};
  }

  void register_exact_target_probe(display_target::probe_t probe) {
    std::lock_guard lock {monitor_runtime_hooks_mutex};
    exact_target_probe = std::move(probe);
  }

  bool exact_target_still_valid(const std::shared_ptr<void> &hold) {
    display_target::probe_t probe;
    { std::lock_guard lock {monitor_runtime_hooks_mutex}; probe = exact_target_probe; }
    return display_target::leases().revalidate(hold, probe);
  }

  monitor_runtime_state_t borrow_monitor_target(const std::string_view client, const std::uint64_t generation, const display_target::descriptor_t &target, const display_target::mode_t mode, const std::optional<std::string> requested_output) {
#ifndef SUNSHINE_EXPERIMENTAL_TARGET_LEASES
    return {.error = "Exact target borrowing is an experimental private prototype and is disabled in this build.", .conflict = true};
#else
    display_target::probe_t probe;
    { std::lock_guard lock {monitor_runtime_hooks_mutex}; probe = exact_target_probe; }
    bool output_conflict = false;
    const auto checked_probe = [&](const display_target::descriptor_t &descriptor) -> std::optional<display_target::observation_t> {
      const auto observation = probe ? probe(descriptor) : std::nullopt;
      if (observation && requested_output && !requested_output->empty() && observation->capture_output != *requested_output) {
        output_conflict = true;
        return std::nullopt;
      }
      return observation;
    };
    auto result = display_target::leases().acquire(std::string {client}, generation, target, mode, checked_probe);
    if (output_conflict) result.error = "The paired-client output override conflicts with the retained exact target.";
    const bool accepted = bool(result);
    return {.accepted = accepted, .ready = bool(result), .output = result.output,
      .error = result.error, .hdr_enabled = mode.hdr, .target_hold = std::move(result.hold),
      .exact_target = std::move(result.target), .conflict = !accepted};
#endif
  }

  monitor_runtime_state_t monitor_runtime_snapshot(const std::string_view client_uuid, const std::uint64_t generation) {
    if (const auto borrowed = display_target::leases().snapshot(std::string {client_uuid}, generation))
      return {.accepted = true, .ready = true, .output = borrowed->output,
        .target_hold = borrowed->hold, .exact_target = borrowed->target};
    std::function<monitor_runtime_state_t(std::string_view, std::uint64_t)> snapshot;
    {
      std::lock_guard lock {monitor_runtime_hooks_mutex};
      snapshot = monitor_runtime_hooks.snapshot;
    }
    return snapshot ? snapshot(client_uuid, generation) : monitor_runtime_state_t {.retryable = true, .error = "Remote Monitor topology is not ready."};
  }

  bool release_monitor(const std::string_view client_uuid, const std::uint64_t generation, const std::string_view reason) {
    if (const auto handled = display_target::leases().release(std::string {client_uuid}, generation)) return *handled;
    std::function<bool(std::string_view, std::uint64_t, std::string_view)> release;
    {
      std::lock_guard lock {monitor_runtime_hooks_mutex};
      release = monitor_runtime_hooks.explicit_release;
    }
    return release && release(client_uuid, generation, reason);
  }

  void notify_monitor_transport_lost(const std::string_view client_uuid, const std::uint64_t generation) {
    std::function<void(std::string_view, std::uint64_t)> transport_lost;
    {
      std::lock_guard lock {monitor_runtime_hooks_mutex};
      transport_lost = monitor_runtime_hooks.transport_lost;
    }
    if (transport_lost) transport_lost(client_uuid, generation);
  }

  void notify_monitor_unpair(const std::string_view client_uuid) {
    display_target::leases().revoke(std::string {client_uuid});
    std::function<void(std::string_view)> unpair;
    {
      std::lock_guard lock {monitor_runtime_hooks_mutex};
      unpair = monitor_runtime_hooks.unpair;
    }
    if (unpair) unpair(client_uuid);
  }

  void notify_monitor_shutdown() {
    display_target::leases().shutdown();
    std::function<void()> shutdown;
    {
      std::lock_guard lock {monitor_runtime_hooks_mutex};
      shutdown = monitor_runtime_hooks.shutdown;
    }
    if (shutdown) shutdown();
  }

  bool pending_registry_t::add(pending_t pending, std::string *warning) {
    expire(std::chrono::steady_clock::now());
    if (!pending.launch_id || pending_.contains(pending.launch_id)) return false;
    if (!pending.encrypted) {
      const auto count = std::count_if(pending_.begin(), pending_.end(), [&pending](const auto &entry) { return !entry.second.encrypted && entry.second.source_address == pending.source_address; });
      if (count != 0) {
        warning_ = "Plaintext RTSP has more than one pending launch for this source address; the new launch was rejected.";
        if (warning) *warning = warning_;
        return false;
      }
    }
    if (pending_.size() >= max_client_vdds * 2) return false;
    pending_.emplace(pending.launch_id, std::move(pending));
    return true;
  }

  std::optional<pending_t> pending_registry_t::match_encrypted(const std::string_view client_uuid, const std::string_view crypto_binding, const std::chrono::steady_clock::time_point now) {
    expire(now);
    std::optional<pending_t> match;
    for (const auto &[id, pending] : pending_) {
      if (pending.encrypted && pending.client_uuid == client_uuid && pending.crypto_binding == crypto_binding) {
        if (match) return std::nullopt;
        match = pending;
      }
    }
    return match;
  }

  std::optional<pending_t> pending_registry_t::match_plaintext(const std::string_view address, const std::chrono::steady_clock::time_point now) {
    expire(now);
    std::optional<pending_t> match;
    for (const auto &[id, pending] : pending_) {
      if (!pending.encrypted && pending.source_address == address) {
        if (match) { warning_ = "Plaintext RTSP source-address routing became ambiguous and was rejected."; return std::nullopt; }
        match = pending;
      }
    }
    return match;
  }
  void pending_registry_t::erase(const std::uint32_t id) { pending_.erase(id); }
  void pending_registry_t::expire(const std::chrono::steady_clock::time_point now) { for (auto it = pending_.begin(); it != pending_.end();) it = it->second.expires_at <= now ? pending_.erase(it) : std::next(it); }
  void pending_registry_t::clear() { pending_.clear(); }
  std::string pending_registry_t::warning() const { return warning_; }

  bool validate_layout(const std::vector<placement_t> &placements, const std::vector<std::string> &known_clients, const std::vector<std::string> &physical_ids, std::string *error) {
    std::unordered_map<std::string, std::string> parents;
    std::unordered_set<std::string> seen;
    bool primary = false;
    for (const auto &placement : placements) {
      if (!contains(known_clients, placement.client_uuid) || !seen.insert(placement.client_uuid).second || placement.client_uuid == placement.anchor_id || placement.gap_px < 0 || placement.gap_px > 100000) { if (error) *error = "Invalid client placement."; return false; }
      if (placement.anchor_kind == "client" ? !contains(known_clients, placement.anchor_id) : placement.anchor_kind != "physical" || !contains(physical_ids, placement.anchor_id)) { if (error) *error = "Unknown layout anchor."; return false; }
      if (placement.edge != "left" && placement.edge != "right" && placement.edge != "above" && placement.edge != "below") { if (error) *error = "Invalid layout edge."; return false; }
      if (placement.alignment != "start" && placement.alignment != "center" && placement.alignment != "end") { if (error) *error = "Invalid layout alignment."; return false; }
      if (placement.primary && primary) { if (error) *error = "Only one client display may be primary."; return false; }
      primary = primary || placement.primary;
      if (placement.anchor_kind == "client") parents.emplace(placement.client_uuid, placement.anchor_id);
    }
    for (const auto &[child, parent] : parents) { std::unordered_set<std::string> path; auto node = child; while (parents.contains(node)) { if (!path.insert(node).second) { if (error) *error = "Client display placement contains a cycle."; return false; } node = parents.at(node); } }
    return true;
  }
}
