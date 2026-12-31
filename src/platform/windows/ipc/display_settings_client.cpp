/**
 * @file src/platform/windows/ipc/display_settings_client.cpp
 */
#ifdef _WIN32

  // standard
  #include <algorithm>
  #include <array>
  #include <atomic>
  #include <chrono>
  #include <cstdint>
  #include <deque>
  #include <functional>
  #include <limits>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <span>
  #include <string>
  #include <utility>
  #include <vector>

  #include <nlohmann/json.hpp>
  #include <display_device/json.h>

  // local
  #include "display_settings_client.h"
  #include "src/platform/windows/display_helper_borrow_native.h"
  #include "src/globals.h"
  #include "src/logging.h"
  #include "src/platform/windows/display_helper_v2/timing.h"
  #include "src/platform/windows/ipc/pipes.h"

namespace platf::display_helper_client {

  namespace {
    constexpr int kConnectTimeoutMs = 2000;
    constexpr int kSendTimeoutMs = 5000;
    constexpr int kShutdownIpcTimeoutMs = 500;
    constexpr int kV2ApplyResultTimeoutMs = static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        display_helper::v2::timing::kApplyStartupBudget).count());
    constexpr int kLegacyApplyResultTimeoutMs = 5000;
    // A refresh-only mode set on a virtual display serializes against the OS display
    // stack. While an alt-tab is already changing modes, the helper has been measured
    // at ~6s for a single apply, so a 5s budget declared a healthy helper dead and
    // retired a connection it was about to answer.
    constexpr int kRefreshRateResultTimeoutMs = 12000;
    // Best-effort adaptive refresh has its own retry, so it must never pay the full
    // connect budget when the helper is down: even the private endpoint retry
    // would otherwise stall the poll loop for seconds per attempt.
    constexpr int kRefreshRateConnectTimeoutMs = 600;
    // Per-stage cap for SNAPSHOT_CURRENT. A bounded snapshot shares the caller's
    // stream-start budget, so without its own cap a slow snapshot can consume the
    // whole budget and leave nothing for APPLY.
    constexpr int kSnapshotResultTimeoutMs = 3000;
    // Retiring a stale connection is a lock acquisition, not helper work, so it
    // gets its own short budget: the deadlines that lead here are already spent.
    constexpr int kStaleConnectionRetireTimeoutMs = 250;

    std::atomic<std::uint32_t> &expected_helper_process_id() {
      static std::atomic<std::uint32_t> pid {0};
      return pid;
    }

    std::mutex &private_control_pipe_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    std::string &private_control_pipe_name() {
      static std::string name;
      return name;
    }

    std::atomic<std::uint64_t> &private_control_pipe_generation() {
      static std::atomic<std::uint64_t> generation {0};
      return generation;
    }

    std::shared_ptr<winrt::file_handle> &private_control_server() {
      static std::shared_ptr<winrt::file_handle> server;
      return server;
    }

    struct PrivateControlEndpoint {
      std::string pipe_name;
      std::shared_ptr<winrt::file_handle> server;
      std::uint64_t generation;
    };

    PrivateControlEndpoint current_private_control_endpoint() {
      std::lock_guard lock(private_control_pipe_mutex());
      return {
        private_control_pipe_name(),
        private_control_server(),
        private_control_pipe_generation().load(std::memory_order_relaxed),
      };
    }

    bool shutdown_requested() {
      if (!mail::man) {
        return false;
      }
      try {
        auto shutdown_event = mail::man->event<bool>(mail::shutdown);
        return shutdown_event && shutdown_event->peek();
      } catch (...) {
        return false;
      }
    }

    int effective_connect_timeout() {
      return shutdown_requested() ? kShutdownIpcTimeoutMs : kConnectTimeoutMs;
    }

    int effective_send_timeout() {
      return shutdown_requested() ? kShutdownIpcTimeoutMs : kSendTimeoutMs;
    }

  }  // namespace

  void set_expected_helper_process_id(const std::uint32_t process_id) {
    expected_helper_process_id().store(process_id, std::memory_order_release);
  }

  /**
   * @brief IPC message types used by the display settings helper protocol.
   */
  enum class MsgType : uint8_t {
    Apply = 1,  ///< Apply display settings from JSON payload.
    Revert = 2,  ///< Revert display settings to the previous state.
    Reset = 3,  ///< Reset helper persistence/state (if supported).
    ExportGolden = 4,  ///< Export current OS settings as golden snapshot
    LogLevel = 5,  ///< Update helper log level (payload: [u8 min_log_level]); v2 engine only.
    ApplyResult = 6,  ///< Helper acknowledgement for APPLY (payload: [u8 success][optional message...]).
    Disarm = 7,  ///< Cancel pending restore/watchdog actions. Optional [u8 force][u64 request id].
    DisarmResult = 21,  ///< v2 worker drained [u8 success][u64 request id].
    SnapshotCurrent = 8,  ///< Save current session snapshot (rotate current->previous) without applying config.
    VerificationResult = 9,  ///< Helper acknowledgement for verification completion (payload: [u8 success]); v2 engine only.
    RefreshRate = 10,  ///< Change only one display's refresh rate.
    RefreshRateResult = 11,  ///< Helper acknowledgement for RefreshRate (payload: [u8 success]).
    RecoveryStatus = 15,
    RecoveryStatusResult = 16,
    BorrowAcquire = display_helper::borrow::acquire_message,
    BorrowAcquireResult = display_helper::borrow::acquire_result_message,
    BorrowRelease = display_helper::borrow::release_message,
    BorrowReleaseResult = display_helper::borrow::release_result_message,
    SnapshotResult = 12,  ///< Helper acknowledgement for SnapshotCurrent (payload: [u8 success]).
    Ping = 0xFE,  ///< Health check message; expects a response.
    Stop = 0xFF  ///< Request helper process to terminate gracefully.
  };

  namespace {
    enum class ApplyResponseProtocol {
      Unknown,
      Legacy,
      V2,
    };

    struct ApplyResult {
      bool success = false;
      ApplyResponseProtocol protocol = ApplyResponseProtocol::Unknown;
    };

    using PipePtr = std::shared_ptr<platf::dxgi::INamedPipe>;

    // The transport, its detected capability, and its buffered replies are a
    // single ownership unit. A retired connection may still have a reader
    // finishing a short receive slice, but it can never clear or reclassify
    // the reply state of the connection that replaced it.
    struct ConnectionSession {
      ConnectionSession(PipePtr pipe_in, std::uint64_t generation_in, std::uint64_t endpoint_generation_in)
        : pipe(std::move(pipe_in)), generation(generation_in), endpoint_generation(endpoint_generation_in) {}

      PipePtr pipe;
      const std::uint64_t generation;
      const std::uint64_t endpoint_generation;
      std::atomic<std::uint64_t> configured_apply_id {0};
      std::atomic<ApplyResponseProtocol> protocol {ApplyResponseProtocol::Unknown};
      // An untagged response on an unknown or legacy helper cannot safely
      // cross a superseding command. The control path retires this session
      // before it sends the successor, then discovers v1/v2 on the fresh
      // connection.
      std::atomic<bool> untagged_response_pending {false};
      std::timed_mutex response_mutex;
      std::mutex response_inbox_mutex;
      std::deque<std::vector<uint8_t>> response_inbox;
    };

    using SessionPtr = std::shared_ptr<ConnectionSession>;

    constexpr std::size_t kMaxBufferedResponses = 32;
    constexpr std::size_t kMaxIssuedApplyRequestIds = 64;

    std::mutex &issued_apply_request_ids_mutex() {
      static std::mutex m;
      return m;
    }

    std::deque<std::uint64_t> &issued_apply_request_ids() {
      static std::deque<std::uint64_t> ids;
      return ids;
    }

    void remember_issued_apply_request_id(std::uint64_t request_id) {
      std::lock_guard<std::mutex> lock(issued_apply_request_ids_mutex());
      auto &ids = issued_apply_request_ids();
      if (ids.size() == kMaxIssuedApplyRequestIds) {
        ids.pop_front();
      }
      ids.push_back(request_id);
    }

    bool was_issued_apply_request_id(std::uint64_t request_id) {
      std::lock_guard<std::mutex> lock(issued_apply_request_ids_mutex());
      const auto &ids = issued_apply_request_ids();
      return std::find(ids.begin(), ids.end(), request_id) != ids.end();
    }

    bool is_bufferable_response(uint8_t type) {
      return type == static_cast<uint8_t>(MsgType::ApplyResult) ||
             type == static_cast<uint8_t>(MsgType::VerificationResult) ||
             type == static_cast<uint8_t>(MsgType::RefreshRateResult) ||
             type == static_cast<uint8_t>(MsgType::SnapshotResult) ||
             type == static_cast<uint8_t>(MsgType::DisarmResult) ||
             type == static_cast<uint8_t>(MsgType::RecoveryStatusResult) ||
             type == static_cast<uint8_t>(MsgType::BorrowAcquireResult) ||
             type == static_cast<uint8_t>(MsgType::BorrowReleaseResult);
    }

    void buffer_response(const SessionPtr &session, std::span<const uint8_t> bytes) {
      if (!session || bytes.empty() || !is_bufferable_response(bytes.front())) {
        return;
      }
      std::lock_guard<std::mutex> lock(session->response_inbox_mutex);
      auto &inbox = session->response_inbox;
      if (inbox.size() == kMaxBufferedResponses) {
        inbox.pop_front();
      }
      inbox.emplace_back(bytes.begin(), bytes.end());
    }

    ApplyResponseProtocol current_apply_response_protocol(const SessionPtr &session) {
      return session ? session->protocol.load(std::memory_order_acquire) : ApplyResponseProtocol::Unknown;
    }

    void remember_apply_response_protocol(const SessionPtr &session, ApplyResponseProtocol protocol) {
      if (!session || protocol == ApplyResponseProtocol::Unknown) {
        return;
      }
      auto expected = ApplyResponseProtocol::Unknown;
      (void) session->protocol.compare_exchange_strong(
        expected,
        protocol,
        std::memory_order_acq_rel,
        std::memory_order_acquire);
    }

    std::optional<std::vector<uint8_t>> take_buffered_response(
      const SessionPtr &session,
      MsgType type,
      const std::function<bool(std::span<const uint8_t>)> &matches) {
      if (!session) {
        return std::nullopt;
      }
      std::lock_guard<std::mutex> lock(session->response_inbox_mutex);
      auto &inbox = session->response_inbox;
      const auto it = std::find_if(inbox.begin(), inbox.end(), [&](const std::vector<uint8_t> &response) {
        return !response.empty() &&
               response.front() == static_cast<uint8_t>(type) &&
               matches(response);
      });
      if (it == inbox.end()) {
        return std::nullopt;
      }
      auto bytes = std::move(*it);
      inbox.erase(it);
      return bytes;
    }

    std::optional<std::uint64_t> response_request_id(std::span<const uint8_t> bytes) {
      if (bytes.size() < 10) {
        return std::nullopt;
      }
      std::uint64_t request_id = 0;
      for (unsigned int shift = 0; shift < 64; shift += 8) {
        request_id |= static_cast<std::uint64_t>(bytes[2 + (shift / 8)]) << shift;
      }
      return request_id;
    }

    std::optional<ApplyResult> decode_apply_response(
      std::span<const uint8_t> bytes,
      std::uint64_t expected_request_id,
      ApplyResponseProtocol protocol) {
      if (bytes.size() < 2) {
        return std::nullopt;
      }
      if (protocol == ApplyResponseProtocol::Legacy) {
        return ApplyResult {.success = bytes[1] != 0, .protocol = ApplyResponseProtocol::Legacy};
      }
      const auto request_id = response_request_id(bytes);
      if (protocol == ApplyResponseProtocol::V2) {
        if (!request_id || *request_id != expected_request_id) {
          return std::nullopt;
        }
        return ApplyResult {.success = bytes[1] != 0, .protocol = ApplyResponseProtocol::V2};
      }

      if (!request_id) {
        return ApplyResult {.success = bytes[1] != 0, .protocol = ApplyResponseProtocol::Legacy};
      }
      if (*request_id == expected_request_id) {
        return ApplyResult {.success = bytes[1] != 0, .protocol = ApplyResponseProtocol::V2};
      }
      // A tagged response for an earlier request proves that this is v2
      // traffic, even when that older request was cancelled. Do not mistake a
      // stale failed v2 reply for a legacy failure just because its token is
      // followed by an error string.
      if (was_issued_apply_request_id(*request_id)) {
        return std::nullopt;
      }
      // A legacy failure may carry a long human-readable error string, which
      // has no token but can be at least eight bytes long. There is no earlier
      // v2 request on an unknown transport, so treat that first failure as the
      // legacy reply rather than waiting for a token that will never arrive.
      if (bytes[1] == 0) {
        return ApplyResult {.success = false, .protocol = ApplyResponseProtocol::Legacy};
      }
      return std::nullopt;
    }

    bool matches_verification_response(std::span<const uint8_t> bytes, std::uint64_t expected_request_id) {
      const auto request_id = response_request_id(bytes);
      return request_id && *request_id == expected_request_id;
    }

    std::optional<ApplyResult> wait_for_apply_result_locked(
      const SessionPtr &session,
      std::uint64_t expected_request_id,
      ApplyResponseProtocol protocol,
      int timeout_ms,
      const std::function<bool()> &cancellation_predicate
    ) {
      using namespace std::chrono;

      if (!session || !session->pipe) {
        return std::nullopt;
      }

      const auto deadline = steady_clock::now() + milliseconds(timeout_ms);
      std::array<uint8_t, 65536> buffer {};

      while (steady_clock::now() < deadline) {
        if (cancellation_predicate && cancellation_predicate()) {
          BOOST_LOG(debug) << "Display helper IPC: APPLY result wait cancelled because the connection was retired";
          return std::nullopt;
        }

        if (auto buffered = take_buffered_response(
              session,
              MsgType::ApplyResult,
              [expected_request_id, protocol](std::span<const uint8_t> bytes) {
                return decode_apply_response(bytes, expected_request_id, protocol).has_value();
              })) {
          const auto result = decode_apply_response(
            std::span<const uint8_t>(buffered->data(), buffered->size()),
            expected_request_id,
            protocol);
          if (!result) {
            continue;
          }
          remember_apply_response_protocol(session, result->protocol);
          session->untagged_response_pending.store(false, std::memory_order_release);
          const std::size_t message_offset = result->protocol == ApplyResponseProtocol::V2 ? 10 : 2;
          if (!result->success && buffered->size() > message_offset) {
            std::string helper_msg(
              reinterpret_cast<const char *>(buffered->data() + message_offset),
              reinterpret_cast<const char *>(buffered->data() + buffered->size()));
            BOOST_LOG(error) << "Display helper reported APPLY failure: " << helper_msg;
          }
          return result;
        }

        const auto now = steady_clock::now();
        auto remaining = duration_cast<milliseconds>(deadline - now);
        if (remaining.count() < 0) {
          remaining = milliseconds(0);
        }
        const int timeout_ms = static_cast<int>(std::clamp<long long>(remaining.count(), 1LL, 100LL));
        size_t bytes_read = 0;
        auto result = session->pipe->receive(buffer, bytes_read, timeout_ms);

        if (result == platf::dxgi::PipeResult::Timeout) {
          continue;
        }
        if (cancellation_predicate && cancellation_predicate()) {
          return std::nullopt;
        }
        if (result != platf::dxgi::PipeResult::Success) {
          BOOST_LOG(error) << "Display helper IPC: failed waiting for APPLY result (pipe error)";
          return std::nullopt;
        }
        if (bytes_read == 0) {
          BOOST_LOG(error) << "Display helper IPC: connection closed while waiting for APPLY result";
          return std::nullopt;
        }

        const uint8_t msg_type = buffer[0];
        if (msg_type == static_cast<uint8_t>(MsgType::ApplyResult)) {
          const std::span<const uint8_t> frame(buffer.data(), bytes_read);
          const auto decoded = decode_apply_response(frame, expected_request_id, protocol);
          if (!decoded) {
            const auto response_id = response_request_id(frame);
            BOOST_LOG(debug) << "Display helper IPC: preserving APPLY result for request="
                             << (response_id ? std::to_string(*response_id) : std::string {"legacy"});
            buffer_response(session, frame);
            continue;
          }
          remember_apply_response_protocol(session, decoded->protocol);
          session->untagged_response_pending.store(false, std::memory_order_release);
          const std::size_t message_offset = decoded->protocol == ApplyResponseProtocol::V2 ? 10 : 2;
          if (!decoded->success && bytes_read > message_offset) {
            std::string helper_msg(
              reinterpret_cast<const char *>(buffer.data() + message_offset),
              reinterpret_cast<const char *>(buffer.data() + bytes_read));
            BOOST_LOG(error) << "Display helper reported APPLY failure: " << helper_msg;
          }
          return decoded;
        }

        if (msg_type == static_cast<uint8_t>(MsgType::Ping)) {
          continue;
        }
        if (is_bufferable_response(msg_type)) {
          buffer_response(session, std::span<const uint8_t>(buffer.data(), bytes_read));
          continue;
        }

        BOOST_LOG(debug) << "Display helper IPC: ignoring unexpected message type=" << static_cast<int>(msg_type)
                         << " while awaiting APPLY result";
      }

      BOOST_LOG(error) << "Display helper IPC: timed out waiting for APPLY result acknowledgement";
      return std::nullopt;
    }

    std::optional<bool> wait_for_verification_result_locked(
      const SessionPtr &session,
      int timeout_ms,
      std::uint64_t expected_request_id,
      const std::function<bool()> &cancellation_predicate
    ) {
      using namespace std::chrono;

      if (timeout_ms <= 0) {
        return std::nullopt;
      }
      if (!session || !session->pipe) {
        return std::nullopt;
      }

      const auto deadline = steady_clock::now() + milliseconds(timeout_ms);
      std::array<uint8_t, 65536> buffer {};

      while (steady_clock::now() < deadline) {
        if (cancellation_predicate && cancellation_predicate()) {
          BOOST_LOG(debug) << "Display helper IPC: verification wait cancelled by a newer APPLY";
          return std::nullopt;
        }

        if (auto buffered = take_buffered_response(
              session,
              MsgType::VerificationResult,
              [expected_request_id](std::span<const uint8_t> bytes) {
                return matches_verification_response(bytes, expected_request_id);
              })) {
          if (cancellation_predicate && cancellation_predicate()) {
            return std::nullopt;
          }
          return (*buffered)[1] != 0;
        }

        const auto now = steady_clock::now();
        auto remaining = duration_cast<milliseconds>(deadline - now);
        if (remaining.count() < 0) {
          remaining = milliseconds(0);
        }
        // Keep the receive bounded so an older stream-start gate can notice a
        // superseding APPLY and release the single response reader promptly.
        const int wait_ms = static_cast<int>(std::clamp<long long>(remaining.count(), 1LL, 100LL));
        size_t bytes_read = 0;
        auto result = session->pipe->receive(buffer, bytes_read, wait_ms);

        if (result == platf::dxgi::PipeResult::Timeout) {
          continue;
        }
        if (cancellation_predicate && cancellation_predicate()) {
          return std::nullopt;
        }
        if (result != platf::dxgi::PipeResult::Success) {
          BOOST_LOG(error) << "Display helper IPC: failed waiting for verification result (pipe error)";
          return std::nullopt;
        }
        if (bytes_read == 0) {
          BOOST_LOG(error) << "Display helper IPC: connection closed while waiting for verification result";
          return std::nullopt;
        }

        const uint8_t msg_type = buffer[0];
        if (msg_type == static_cast<uint8_t>(MsgType::VerificationResult)) {
          const std::span<const uint8_t> frame(buffer.data(), bytes_read);
          if (bytes_read < 10) {
            BOOST_LOG(warning) << "Display helper IPC: ignoring uncorrelated verification result from an older helper protocol.";
            continue;
          }
          if (!matches_verification_response(frame, expected_request_id)) {
            const auto response_id = response_request_id(frame);
            BOOST_LOG(debug) << "Display helper IPC: preserving verification result for request="
                             << (response_id ? std::to_string(*response_id) : std::string {"unknown"});
            buffer_response(session, frame);
            continue;
          }
          if (cancellation_predicate && cancellation_predicate()) {
            return std::nullopt;
          }
          return buffer[1] != 0;
        }

        if (msg_type == static_cast<uint8_t>(MsgType::Ping)) {
          continue;
        }
        if (is_bufferable_response(msg_type)) {
          buffer_response(session, std::span<const uint8_t>(buffer.data(), bytes_read));
          continue;
        }

        BOOST_LOG(debug) << "Display helper IPC: ignoring unexpected message type=" << static_cast<int>(msg_type)
                         << " while awaiting verification result";
      }

      BOOST_LOG(error) << "Display helper IPC: timed out waiting for verification result acknowledgement";
      return std::nullopt;
    }

    std::optional<bool> wait_for_refresh_rate_result_locked(
      const SessionPtr &session,
      std::optional<std::uint64_t> expected_request_id,
      const std::function<bool()> &cancellation_predicate
    ) {
      using namespace std::chrono;

      if (!session || !session->pipe) {
        return std::nullopt;
      }
      const auto deadline = steady_clock::now() + milliseconds(kRefreshRateResultTimeoutMs);
      std::array<uint8_t, 65536> buffer {};
      while (steady_clock::now() < deadline) {
        if (cancellation_predicate && cancellation_predicate()) {
          return std::nullopt;
        }
        if (auto buffered = take_buffered_response(
              session,
              MsgType::RefreshRateResult,
              [expected_request_id](std::span<const uint8_t> bytes) {
                if (bytes.size() < 2) {
                  return false;
                }
                const auto response_id = response_request_id(bytes);
                return expected_request_id ? response_id && *response_id == *expected_request_id : !response_id;
              })) {
          if (cancellation_predicate && cancellation_predicate()) {
            return std::nullopt;
          }
          return (*buffered)[1] != 0;
        }
        const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now());
        size_t bytes_read = 0;
        const auto result = session->pipe->receive(
          buffer,
          bytes_read,
          static_cast<int>(std::clamp<long long>(remaining.count(), 1LL, 100LL))
        );
        if (result == platf::dxgi::PipeResult::Timeout) {
          continue;
        }
        if (cancellation_predicate && cancellation_predicate()) {
          return std::nullopt;
        }
        if (result != platf::dxgi::PipeResult::Success || bytes_read == 0) {
          return std::nullopt;
        }

        const auto msg_type = buffer[0];
        if (msg_type == static_cast<uint8_t>(MsgType::RefreshRateResult)) {
          const std::span<const uint8_t> frame(buffer.data(), bytes_read);
          const auto response_id = response_request_id(frame);
          const bool matches = bytes_read >= 2 &&
                               (expected_request_id ? response_id && *response_id == *expected_request_id : !response_id);
          if (matches) {
            return buffer[1] != 0;
          }
          if (response_id) {
            buffer_response(session, frame);
          } else {
            BOOST_LOG(debug) << "Display helper IPC: ignoring uncorrelated legacy refresh-rate result.";
          }
          continue;
        }
        if (msg_type == static_cast<uint8_t>(MsgType::Ping)) {
          continue;
        }
        if (is_bufferable_response(msg_type)) {
          buffer_response(session, std::span<const uint8_t>(buffer.data(), bytes_read));
          continue;
        }
      }
      return std::nullopt;
    }

    std::optional<bool> wait_for_auxiliary_result_locked(
      MsgType result_type,
      const SessionPtr &session,
      int timeout_ms,
      std::uint64_t expected_request_id,
      const std::function<bool()> &cancellation_predicate
    ) {
      using namespace std::chrono;

      if (timeout_ms <= 0) {
        return std::nullopt;
      }
      if (!session || !session->pipe || expected_request_id == 0) {
        return std::nullopt;
      }

      const char *label = result_type == MsgType::DisarmResult ? "DISARM" : "SNAPSHOT_CURRENT";
      const auto matches = [result_type, expected_request_id](std::span<const uint8_t> bytes) {
        // Only a complete v2 acknowledgement may release the mutation guard.
        if (result_type == MsgType::DisarmResult && (bytes.size() != 10 || bytes[1] > 1)) {
          return false;
        }
        return response_request_id(bytes) == expected_request_id;
      };
      const auto deadline = steady_clock::now() + milliseconds(timeout_ms);
      std::array<uint8_t, 65536> buffer {};
      while (steady_clock::now() < deadline) {
        if (cancellation_predicate && cancellation_predicate()) {
          return std::nullopt;
        }
        if (auto buffered = take_buffered_response(session, result_type, matches)) {
          if (cancellation_predicate && cancellation_predicate()) {
            return std::nullopt;
          }
          return (*buffered)[1] != 0;
        }
        const auto now = steady_clock::now();
        auto remaining = duration_cast<milliseconds>(deadline - now);
        if (remaining.count() < 0) {
          remaining = milliseconds(0);
        }
        size_t bytes_read = 0;
        const auto result = session->pipe->receive(
          buffer,
          bytes_read,
          static_cast<int>(std::clamp<long long>(remaining.count(), 1LL, 100LL))
        );
        if (result == platf::dxgi::PipeResult::Timeout) {
          continue;
        }
        if (cancellation_predicate && cancellation_predicate()) {
          return std::nullopt;
        }
        if (result != platf::dxgi::PipeResult::Success || bytes_read == 0) {
          BOOST_LOG(error) << "Display helper IPC: failed waiting for " << label << " result";
          return std::nullopt;
        }

        const auto msg_type = buffer[0];
        if (msg_type == static_cast<uint8_t>(result_type)) {
          const std::span<const uint8_t> frame(buffer.data(), bytes_read);
          if (matches(frame)) {
            return buffer[1] != 0;
          }
          if (const auto id = response_request_id(frame); id && *id != expected_request_id) {
            buffer_response(session, frame);
          } else {
            BOOST_LOG(debug) << "Display helper IPC: ignoring invalid " << label << " result.";
          }
          continue;
        }
        if (msg_type == static_cast<uint8_t>(MsgType::Ping)) {
          continue;
        }
        if (is_bufferable_response(msg_type)) {
          buffer_response(session, std::span<const uint8_t>(buffer.data(), bytes_read));
          continue;
        }

        BOOST_LOG(debug) << "Display helper IPC: ignoring unexpected message type=" << static_cast<int>(msg_type)
                         << " while awaiting " << label << " result";
      }

      BOOST_LOG(error) << "Display helper IPC: timed out waiting for " << label << " result";
      return std::nullopt;
    }

    void append_u32_le(std::vector<uint8_t> &payload, std::uint32_t value) {
      payload.push_back(static_cast<uint8_t>(value & 0xffu));
      payload.push_back(static_cast<uint8_t>((value >> 8u) & 0xffu));
      payload.push_back(static_cast<uint8_t>((value >> 16u) & 0xffu));
      payload.push_back(static_cast<uint8_t>((value >> 24u) & 0xffu));
    }

    void append_u64_le(std::vector<uint8_t> &payload, std::uint64_t value) {
      for (unsigned int shift = 0; shift < 64; shift += 8) {
        payload.push_back(static_cast<uint8_t>((value >> shift) & 0xffu));
      }
    }

    constexpr std::uint32_t kV2RefreshRateMagic = 0x32524653u;  // "SFR2" in little-endian bytes.
  }  // namespace

  static bool send_message(
    platf::dxgi::INamedPipe &pipe,
    MsgType type,
    const std::vector<uint8_t> &payload,
    std::optional<int> send_timeout_override_ms = std::nullopt
  ) {
    display_helper::borrow::gate_t::scope_t borrow_mutation;
    const bool borrow_observer = type == MsgType::BorrowAcquire || type == MsgType::BorrowRelease ||
      type == MsgType::Ping || type == MsgType::LogLevel || type == MsgType::RecoveryStatus;
    if (!borrow_observer) {
      borrow_mutation = display_helper::borrow::process_gate().try_enter();
      if (!borrow_mutation) return false;
    }
    const bool is_ping = (type == MsgType::Ping || type == MsgType::LogLevel);
    if (!is_ping) {
      BOOST_LOG(info) << "Display helper IPC: sending frame type=" << static_cast<int>(type)
                      << ", payload_len=" << payload.size();
    }
    std::vector<uint8_t> out;
    out.reserve(1 + payload.size());
    out.push_back(static_cast<uint8_t>(type));
    out.insert(out.end(), payload.begin(), payload.end());
    const int timeout_ms = send_timeout_override_ms.value_or(effective_send_timeout());
    const bool ok = pipe.send(out, timeout_ms);
    if (!is_ping) {
      BOOST_LOG(info) << "Display helper IPC: send result=" << (ok ? "true" : "false");
    }
    return ok;
  }

  // Persistent connection across a stream session. Helper stays alive until
  // successful revert; we reuse the data pipe for APPLY/REVERT. The session
  // owns all response-routing state so an old reader cannot affect a newer
  // connection during reconnect/retirement.
  static SessionPtr &session_singleton() {
    static SessionPtr session;
    return session;
  }

  // The active session's unique generation is part of every v2 APPLY ticket.
  // Zero denotes no active session. A separate allocator prevents ABA when a
  // transport is retired and recreated rapidly.
  static std::atomic<std::uint64_t> &connection_generation() {
    static std::atomic<std::uint64_t> generation {0};
    return generation;
  }

  static std::atomic<std::uint64_t> &next_connection_generation() {
    static std::atomic<std::uint64_t> generation {1};
    return generation;
  }

  static std::uint64_t allocate_connection_generation() {
    return next_connection_generation().fetch_add(1, std::memory_order_acq_rel);
  }

  static bool session_is_current(const SessionPtr &session) {
    return session &&
           expected_helper_process_id().load(std::memory_order_acquire) != 0 &&
           private_control_pipe_generation().load(std::memory_order_acquire) == session->endpoint_generation &&
           connection_generation().load(std::memory_order_acquire) == session->generation;
  }

  static SessionPtr retire_session_locked() {
    auto retired = std::move(session_singleton());
    if (retired) {
      connection_generation().store(0, std::memory_order_release);
    }
    return retired;
  }

  // Called under write_mutex then connection_mutex. An unknown or legacy
  // helper can have exactly one untagged reply in flight. A superseding
  // control operation must use a new pipe; otherwise that reply can either be
  // mistaken for the successor's legacy acknowledgement or keep its response
  // lane blocked until the old operation times out.
  static SessionPtr retire_untagged_response_session_if_needed_locked() {
    const auto &session = session_singleton();
    if (!session ||
        session->protocol.load(std::memory_order_acquire) == ApplyResponseProtocol::V2 ||
        !session->untagged_response_pending.exchange(false, std::memory_order_acq_rel)) {
      return {};
    }
    BOOST_LOG(debug) << "Display helper IPC: retiring connection before superseding an untagged response.";
    return retire_session_locked();
  }

  static std::optional<int> &last_log_level_sent() {
    static std::optional<int> level;
    return level;
  }

  static std::mutex &log_level_mutex() {
    static std::mutex m;
    return m;
  }

  static void reset_log_level_cache() {
    std::lock_guard<std::mutex> lock(log_level_mutex());
    last_log_level_sent().reset();
  }

  static std::atomic<std::uint64_t> &next_apply_request_id() {
    static std::atomic<std::uint64_t> id {1};
    return id;
  }

  static std::atomic<std::uint64_t> &next_auxiliary_request_id() {
    static std::atomic<std::uint64_t> id {1};
    return id;
  }

  // Incrementing this token releases an older APPLY waiter before it can
  // consume a reply for the command that superseded or disarmed it.
  static std::atomic<std::uint64_t> &apply_wait_generation() {
    static std::atomic<std::uint64_t> generation {0};
    return generation;
  }

  // Connection ownership, byte-pipe writes, and response reads have different
  // lifetimes. In particular, an APPLY can wait up to the staged operation
  // envelope while heartbeat/control writes retain a short write lease.
  static std::timed_mutex &connection_mutex() {
    static std::timed_mutex m;
    return m;
  }

  static std::timed_mutex &write_mutex() {
    static std::timed_mutex m;
    return m;
  }

  void set_private_control_pipe_name(std::string pipe_name, void *server_handle) {
    HANDLE duplicate = nullptr;
    if (server_handle && !DuplicateHandle(GetCurrentProcess(), server_handle, GetCurrentProcess(), &duplicate,
                                         0, FALSE, DUPLICATE_SAME_ACCESS)) pipe_name.clear();
    auto server = duplicate ? std::make_shared<winrt::file_handle>(duplicate) : nullptr;
    // Endpoint rotation follows the command path's write -> connection lock
    // order, so a frame cannot be written after the old endpoint is retired.
    std::lock_guard<std::timed_mutex> write_lock(write_mutex());
    std::lock_guard<std::timed_mutex> connection_lock(connection_mutex());
    {
      std::lock_guard endpoint_lock(private_control_pipe_mutex());
      private_control_pipe_name() = std::move(pipe_name);
      private_control_server() = std::move(server);
      private_control_pipe_generation().fetch_add(1, std::memory_order_release);
    }
    expected_helper_process_id().store(0, std::memory_order_release);
    if (retire_session_locked()) {
      reset_log_level_cache();
    }
  }

  static int remaining_timeout_ms(const std::chrono::steady_clock::time_point &deadline);

  // A cancellation/control generation is ordered with the short command
  // write lease. If the active helper has not yet identified its protocol,
  // retire it in the same critical section so an untagged legacy reply cannot
  // cross this control boundary.
  static std::optional<std::uint64_t> cancel_or_begin_apply_wait_cancellable(const std::function<bool()> &cancelled) {
    SessionPtr retired;
    std::uint64_t generation = 0;
    {
      std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
      while (!write_lock.try_lock_for(std::chrono::milliseconds(100))) {
        if (cancelled && cancelled()) {
          return std::nullopt;
        }
      }
      if (cancelled && cancelled()) {
        return std::nullopt;
      }
      std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
      while (!connection_lock.try_lock_for(std::chrono::milliseconds(100))) {
        if (cancelled && cancelled()) {
          return std::nullopt;
        }
      }
      if (cancelled && cancelled()) {
        return std::nullopt;
      }
      retired = retire_untagged_response_session_if_needed_locked();
      generation = apply_wait_generation().fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    if (retired) {
      reset_log_level_cache();
    }
    return generation;
  }

  static std::uint64_t cancel_or_begin_apply_wait() {
    // The non-cancellable command paths preserve their existing blocking
    // serialization semantics. The helper always returns a generation when
    // no predicate is supplied.
    return *cancel_or_begin_apply_wait_cancellable({});
  }

  // Ensure connected while holding connection_mutex(). Returns true on success.
  static bool ensure_connected_locked(
    std::optional<int> connect_timeout_override_ms = std::nullopt,
    const std::function<bool()> &cancelled = {},
    const std::chrono::steady_clock::time_point operation_deadline =
      std::chrono::steady_clock::time_point::max()) {
    if (shutdown_requested() || (cancelled && cancelled())) {
      return false;
    }
    const auto expected_pid = expected_helper_process_id().load(std::memory_order_acquire);
    const auto endpoint = current_private_control_endpoint();
    const auto endpoint_generation = endpoint.generation;
    auto &session = session_singleton();
    if (expected_pid != 0 && session && session->pipe && session->pipe->is_connected() &&
        session->endpoint_generation == endpoint_generation) {
      return true;
    }
    if (session) {
      (void) retire_session_locked();
      reset_log_level_cache();
    }

    if (expected_pid == 0) {
      BOOST_LOG(error) << "Display helper IPC: refusing an unbound helper connection.";
      return false;
    }

    const std::string &pipe_name = endpoint.pipe_name;
    if (pipe_name.empty() || !endpoint.server) {
      BOOST_LOG(error) << "Display helper IPC: refusing a connection without a preclaimed private endpoint.";
      return false;
    }
    BOOST_LOG(debug) << "Display helper IPC: connecting to preclaimed private endpoint.";
    const int connect_timeout_ms = connect_timeout_override_ms.value_or(effective_connect_timeout());
    const auto connect_deadline = std::min(
      std::chrono::steady_clock::now() + std::chrono::milliseconds(connect_timeout_ms),
      operation_deadline
    );
    auto remaining_ms = [&]() -> int {
      return remaining_timeout_ms(connect_deadline);
    };

    auto create_session = [&](auto creator) -> bool {
      if ((cancelled && cancelled()) || remaining_ms() <= 0) {
        return false;
      }
      auto pipe = std::make_shared<platf::dxgi::SelfHealingPipe>(std::move(creator));
      if (!pipe) {
        return false;
      }
      pipe->wait_for_client_connection(remaining_ms());
      if ((cancelled && cancelled()) ||
          remaining_ms() <= 0 ||
          !pipe->is_connected()) {
        return false;
      }
      if (expected_helper_process_id().load(std::memory_order_acquire) != expected_pid ||
          private_control_pipe_generation().load(std::memory_order_acquire) != endpoint_generation) {
        return false;
      }
      const auto generation = allocate_connection_generation();
      session = std::make_shared<ConnectionSession>(std::move(pipe), generation, endpoint_generation);
      connection_generation().store(generation, std::memory_order_release);
      return true;
    };

    // The privileged host retains the preclaimed server. Authenticate the exact
    // launched child before constructing a framed pipe or exchanging any bytes.
    if (remaining_ms() > 0 && create_session([cancelled, connect_deadline, server = endpoint.server, expected_pid]() -> std::unique_ptr<platf::dxgi::INamedPipe> {
          auto current = [&] {
            return (cancelled && cancelled()) || expected_helper_process_id().load(std::memory_order_acquire) != expected_pid;
          };
          auto pipe = platf::dxgi::accept_server_pipe_client(server->get(), expected_pid, current, connect_deadline);
          return pipe ? std::make_unique<platf::dxgi::FramedPipe>(std::move(pipe)) : nullptr;
        })) return true;
    BOOST_LOG(warning) << "Display helper IPC: connection failed";
    return false;
  }

  static SessionPtr connected_session(
    std::optional<int> connect_timeout_override_ms = std::nullopt,
    const std::function<bool()> &cancelled = {}) {
    std::unique_lock<std::timed_mutex> lock(connection_mutex(), std::defer_lock);
    while (!lock.try_lock_for(std::chrono::milliseconds(100))) {
      if (cancelled && cancelled()) {
        return {};
      }
    }
    if (cancelled && cancelled()) {
      return {};
    }
    if (!ensure_connected_locked(connect_timeout_override_ms, cancelled)) {
      return {};
    }
    return session_singleton();
  }

  static SessionPtr connected_session_within(
    const std::chrono::steady_clock::time_point &deadline,
    const int connect_timeout_cap_ms,
    const std::function<bool()> &cancelled = {}
  ) {
    std::unique_lock<std::timed_mutex> lock(connection_mutex(), std::defer_lock);
    while (true) {
      if (cancelled && cancelled()) {
        return {};
      }
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return {};
      }
      if (lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        break;
      }
    }
    if (cancelled && cancelled()) {
      return {};
    }
    const int remaining = remaining_timeout_ms(deadline);
    if (remaining <= 0 ||
        !ensure_connected_locked(
          std::min(connect_timeout_cap_ms, remaining),
          cancelled,
          deadline)) {
      return {};
    }
    return session_singleton();
  }

  static SessionPtr current_session() {
    std::lock_guard<std::timed_mutex> lock(connection_mutex());
    return session_singleton();
  }

  // Fast recovery probes are deliberately cache-only. Anonymous-pipe creation
  // can take seconds for handshake/fallback, so it cannot participate in a
  // 100-150ms disarm/ping budget.
  static SessionPtr cached_connected_session_within(const std::chrono::steady_clock::time_point &deadline) {
    const int lock_timeout_ms = remaining_timeout_ms(deadline);
    if (lock_timeout_ms <= 0) {
      return {};
    }
    std::unique_lock<std::timed_mutex> lock(connection_mutex(), std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(lock_timeout_ms))) {
      return {};
    }
    const auto session = session_singleton();
    if (!session || !session->pipe || !session->pipe->is_connected()) {
      return {};
    }
    return session;
  }

  static int remaining_timeout_ms(const std::chrono::steady_clock::time_point &deadline) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    return static_cast<int>(std::clamp<long long>(remaining, 0LL, static_cast<long long>(std::numeric_limits<int>::max())));
  }

  static bool lock_response_reader_until(
    const SessionPtr &session,
    std::unique_lock<std::timed_mutex> &lock,
    const std::chrono::steady_clock::time_point &deadline,
    const std::function<bool()> &cancelled = {}) {
    if (!session) {
      return false;
    }
    lock = std::unique_lock<std::timed_mutex>(session->response_mutex, std::defer_lock);
    while (true) {
      if ((cancelled && cancelled()) || !session_is_current(session)) {
        return false;
      }
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return false;
      }
      if (lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        if ((cancelled && cancelled()) || !session_is_current(session)) {
          lock.unlock();
          return false;
        }
        return true;
      }
    }
  }

  static std::optional<std::uint64_t> cancel_or_begin_apply_wait_within(
    const std::chrono::steady_clock::time_point &deadline,
    const std::function<bool()> &cancelled = {}) {
    std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
    while (true) {
      if (cancelled && cancelled()) {
        return std::nullopt;
      }
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return std::nullopt;
      }
      if (write_lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        break;
      }
    }

    SessionPtr retired;
    // session_singleton() is owned by connection_mutex(). Acquire the normal
    // write -> connection order even when no retirement is needed; otherwise
    // a fast DISARM can race reconnect/reset while inspecting the shared_ptr.
    std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
    while (true) {
      if (cancelled && cancelled()) {
        return std::nullopt;
      }
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return std::nullopt;
      }
      if (connection_lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        break;
      }
    }
    if ((cancelled && cancelled()) || remaining_timeout_ms(deadline) <= 0) {
      return std::nullopt;
    }
    retired = retire_untagged_response_session_if_needed_locked();
    const auto generation = apply_wait_generation().fetch_add(1, std::memory_order_acq_rel) + 1;
    if (retired) {
      reset_log_level_cache();
    }
    return generation;
  }

  static bool send_serialized(
    const SessionPtr &session,
    MsgType type,
    const std::vector<uint8_t> &payload,
    std::optional<int> send_timeout_override_ms = std::nullopt,
    std::optional<std::uint64_t> expected_apply_generation = std::nullopt,
    std::uint64_t *connection_generation_out = nullptr,
    bool begins_untagged_response = false,
    const std::function<bool()> &cancelled = {}
  ) {
    if (!session || !session->pipe) {
      return false;
    }
    std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
    while (!write_lock.try_lock_for(std::chrono::milliseconds(100))) {
      if (cancelled && cancelled()) {
        return false;
      }
    }
    if (cancelled && cancelled()) {
      return false;
    }
    // Serialize command ownership with connection retirement. Hold the
    // connection lease through send_message too: an expected-generation check
    // must not be invalidated between the check and the frame write.
    std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
    while (!connection_lock.try_lock_for(std::chrono::milliseconds(100))) {
      if (cancelled && cancelled()) {
        return false;
      }
    }
    if (cancelled && cancelled()) {
      return false;
    }
    if (session_singleton() != session ||
        !session_is_current(session) ||
        (expected_apply_generation &&
         apply_wait_generation().load(std::memory_order_acquire) != *expected_apply_generation)) {
      return false;
    }

    const bool reserve_untagged = begins_untagged_response &&
                                   session->protocol.load(std::memory_order_acquire) == ApplyResponseProtocol::Unknown;
    if (reserve_untagged) {
      // Set this before the write while the control/send ordering lease is
      // held; a successor cannot slip between the frame and this marker.
      session->untagged_response_pending.store(true, std::memory_order_release);
    }
    const bool sent = send_message(*session->pipe, type, payload, send_timeout_override_ms);
    if (!sent && reserve_untagged) {
      session->untagged_response_pending.store(false, std::memory_order_release);
    }
    if (sent && connection_generation_out) {
      *connection_generation_out = session->generation;
    }
    return sent;
  }

  static bool send_serialized_within(
    const SessionPtr &session,
    MsgType type,
    const std::vector<uint8_t> &payload,
    const std::chrono::steady_clock::time_point &deadline,
    std::optional<std::uint64_t> expected_apply_generation = std::nullopt,
    std::optional<int> send_timeout_cap_ms = std::nullopt,
    std::uint64_t *connection_generation_out = nullptr,
    bool begins_untagged_response = false,
    const std::function<bool()> &cancelled = {},
    bool *write_attempted_out = nullptr
  ) {
    if (write_attempted_out) *write_attempted_out = false;
    if (!session || !session->pipe) {
      return false;
    }

    std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
    while (true) {
      if (cancelled && cancelled()) {
        return false;
      }
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return false;
      }
      if (write_lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        break;
      }
    }

    std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
    while (true) {
      if (cancelled && cancelled()) {
        return false;
      }
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return false;
      }
      if (connection_lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        break;
      }
    }
    if (cancelled && cancelled()) {
      return false;
    }
    if (session_singleton() != session ||
        !session_is_current(session) ||
        (expected_apply_generation &&
         apply_wait_generation().load(std::memory_order_acquire) != *expected_apply_generation)) {
      return false;
    }

    const bool reserve_untagged = begins_untagged_response &&
                                  session->protocol.load(std::memory_order_acquire) == ApplyResponseProtocol::Unknown;
    if (reserve_untagged) {
      session->untagged_response_pending.store(true, std::memory_order_release);
    }
    int send_timeout_ms = remaining_timeout_ms(deadline);
    if (send_timeout_cap_ms) {
      send_timeout_ms = std::min(send_timeout_ms, *send_timeout_cap_ms);
    }
    if (write_attempted_out && send_timeout_ms > 0) *write_attempted_out = true;
    const bool sent =
      send_timeout_ms > 0 &&
      send_message(*session->pipe, type, payload, send_timeout_ms);
    if (!sent && reserve_untagged) {
      session->untagged_response_pending.store(false, std::memory_order_release);
    }
    if (sent && connection_generation_out) {
      *connection_generation_out = session->generation;
    }
    return sent;
  }

  static void drop_connection_if_current(const SessionPtr &session, const char *reason) {
    SessionPtr retired;
    {
      std::lock_guard<std::timed_mutex> write_lock(write_mutex());
      std::lock_guard<std::timed_mutex> connection_lock(connection_mutex());
      if (session_singleton() == session) {
        BOOST_LOG(warning) << "Display helper IPC: dropping cached connection after " << reason;
        retired = retire_session_locked();
      }
    }
    if (retired) {
      // Do not call disconnect while another thread can be inside FramedPipe's
      // receive buffer. Old readers own their session and observe retirement
      // via the generation atomically before their next receive slice.
      reset_log_level_cache();
    }
  }

  static void drop_connection_if_current_within(
    const SessionPtr &session,
    const char *reason,
    const std::chrono::steady_clock::time_point &deadline
  ) {
    SessionPtr retired;
    {
      int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return;
      }
      std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
      if (!write_lock.try_lock_for(std::chrono::milliseconds(remaining))) {
        return;
      }
      remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return;
      }
      std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
      if (!connection_lock.try_lock_for(std::chrono::milliseconds(remaining))) {
        return;
      }
      if (session_singleton() == session) {
        BOOST_LOG(warning) << "Display helper IPC: dropping cached connection after " << reason;
        retired = retire_session_locked();
      }
    }
    if (retired) {
      reset_log_level_cache();
    }
  }

  bool reset_connection_cancellable(
    std::function<bool()> cancellation_predicate,
    const std::chrono::steady_clock::time_point operation_deadline) {
    SessionPtr retired;
    {
      // The wait-generation change and retirement are one ordered control
      // decision. A fresh APPLY therefore either wins before this reset starts
      // or sees a new/no session; it cannot write to a pipe about to retire.
      std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
      while (true) {
        if (cancellation_predicate && cancellation_predicate()) {
          return false;
        }
        const int remaining = remaining_timeout_ms(operation_deadline);
        if (remaining <= 0) {
          return false;
        }
        if (write_lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
          break;
        }
      }
      if ((cancellation_predicate && cancellation_predicate()) ||
          remaining_timeout_ms(operation_deadline) <= 0) {
        return false;
      }
      std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
      while (true) {
        if (cancellation_predicate && cancellation_predicate()) {
          return false;
        }
        const int remaining = remaining_timeout_ms(operation_deadline);
        if (remaining <= 0) {
          return false;
        }
        if (connection_lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
          break;
        }
      }
      if ((cancellation_predicate && cancellation_predicate()) ||
          remaining_timeout_ms(operation_deadline) <= 0) {
        return false;
      }
      (void) apply_wait_generation().fetch_add(1, std::memory_order_acq_rel);
      if (session_singleton()) {
        BOOST_LOG(debug) << "Display helper IPC: resetting cached connection";
        retired = retire_session_locked();
      }
    }
    if (retired) {
      reset_log_level_cache();
    }
    return true;
  }

  void reset_connection() {
    (void) reset_connection_cancellable({});
  }
  std::optional<bool> wait_for_verification_result(
    int timeout_ms,
    std::function<bool()> cancellation_predicate,
    std::uint64_t expected_request_id,
    std::uint64_t expected_wait_generation,
    std::uint64_t expected_connection_generation) {
    if (expected_request_id == 0 || expected_wait_generation == 0 || expected_connection_generation == 0) {
      return std::nullopt;
    }
    if (apply_wait_generation().load(std::memory_order_acquire) != expected_wait_generation ||
        connection_generation().load(std::memory_order_acquire) != expected_connection_generation) {
      return std::nullopt;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const auto cancelled = [
      expected_wait_generation,
      expected_connection_generation,
      cancellation_predicate = std::move(cancellation_predicate)
    ] {
      return (cancellation_predicate && cancellation_predicate()) ||
             apply_wait_generation().load(std::memory_order_acquire) != expected_wait_generation ||
             connection_generation().load(std::memory_order_acquire) != expected_connection_generation;
    };

    SessionPtr session;
    while (!cancelled()) {
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return std::nullopt;
      }
      std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
      if (!connection_lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        continue;
      }
      if (connection_generation().load(std::memory_order_acquire) == expected_connection_generation) {
        session = session_singleton();
      }
      break;
    }
    if (!session || !session_is_current(session) || cancelled()) {
      BOOST_LOG(debug) << "Display helper IPC: verification wait aborted - connection changed or request superseded.";
      return std::nullopt;
    }

    std::unique_lock<std::timed_mutex> response_lock;
    if (!lock_response_reader_until(session, response_lock, deadline, cancelled)) {
      return std::nullopt;
    }
    return wait_for_verification_result_locked(
      session,
      remaining_timeout_ms(deadline),
      expected_request_id,
      [session, cancelled] {
        return cancelled() || !session_is_current(session);
      });
  }

  bool send_log_level(int min_log_level) {
    const int clamped = std::clamp(min_log_level, 0, 6);
    {
      std::lock_guard<std::mutex> lock(log_level_mutex());
      const auto &last_level = last_log_level_sent();
      if (last_level && *last_level == clamped) {
        return true;
      }
    }

    std::vector<uint8_t> payload;
    payload.push_back(static_cast<uint8_t>(clamped));
    const auto session = connected_session();
    if (send_serialized(session, MsgType::LogLevel, payload)) {
      std::lock_guard<std::mutex> lock(log_level_mutex());
      last_log_level_sent() = clamped;
      return true;
    }
    return false;
  }

  bool uses_v2_response_protocol() {
    return current_apply_response_protocol(current_session()) == ApplyResponseProtocol::V2;
  }

  bool send_owned_reactivation(const std::string &device_id, std::function<bool()> cancelled, int timeout_ms) {
    if (device_id.empty() || !uses_v2_response_protocol()) {
      return false;
    }
    const auto owner = current_session();
    if (!owner) {
      return false;
    }
    const auto owner_id = owner->configured_apply_id.load(std::memory_order_acquire);
    const auto owner_connection = owner->generation;
    if (owner_id == 0 || owner_connection == 0) {
      return false;
    }

    // The helper retains its latest verified config, including adaptive
    // refresh. The payload carries only target identity and the owner token.
    display_device::SingleDisplayConfiguration config;
    config.m_device_id = device_id;
    bool serialized = false;
    auto payload = nlohmann::json::parse(display_device::toJson(config, 0u, &serialized), nullptr, false);
    if (!serialized || !payload.is_object()) {
      return false;
    }
    payload["sunshine_reactivate_of"] = owner_id;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 0));
    const auto remaining_timeout = [&] {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()
      );
      return remaining > std::chrono::milliseconds::zero() ? static_cast<int>(remaining.count()) : 0;
    };
    std::uint64_t request_id = 0;
    std::uint64_t wait_generation = 0;
    std::uint64_t connection_generation = 0;
    const auto apply_timeout = remaining_timeout();
    if (apply_timeout <= 0) {
      return false;
    }
    if (!send_apply_json(payload.dump(), &request_id, &wait_generation, &connection_generation, cancelled,
                         apply_timeout, true) || connection_generation != owner_connection) {
      return false;
    }
    const auto verification_timeout = remaining_timeout();
    return verification_timeout > 0 &&
           wait_for_verification_result(verification_timeout, std::move(cancelled), request_id, wait_generation,
                                        connection_generation).value_or(false);
  }

  bool send_apply_json(
    const std::string &json,
    std::uint64_t *request_id_out,
    std::uint64_t *wait_generation_out,
    std::uint64_t *connection_generation_out,
    std::function<bool()> cancellation_predicate,
    int operation_timeout_ms,
    bool shutdown_class_caller) {
    BOOST_LOG(debug) << "Display helper IPC: APPLY request queued (json_len=" << json.size() << ")";
    const bool operation_is_bounded = operation_timeout_ms > 0;
    const auto operation_deadline =
      operation_is_bounded ?
        std::chrono::steady_clock::now() + std::chrono::milliseconds(operation_timeout_ms) :
        std::chrono::steady_clock::time_point::max();
    const auto operation_cancelled = [&cancellation_predicate, operation_is_bounded, operation_deadline] {
      return (cancellation_predicate && cancellation_predicate()) ||
             (operation_is_bounded && std::chrono::steady_clock::now() >= operation_deadline);
    };
    if (request_id_out) {
      *request_id_out = 0;
    }
    if (wait_generation_out) {
      *wait_generation_out = 0;
    }
    if (connection_generation_out) {
      *connection_generation_out = 0;
    }
    if (operation_cancelled()) {
      return false;
    }
    const auto wait_generation =
      operation_is_bounded ?
        cancel_or_begin_apply_wait_within(
          operation_deadline,
          operation_cancelled
        ) :
        cancel_or_begin_apply_wait_cancellable(operation_cancelled);
    if (!wait_generation) {
      return false;
    }
    const auto request_id = next_apply_request_id().fetch_add(1, std::memory_order_relaxed);

    std::vector<uint8_t> payload;
    try {
      // The token is deliberately backward-compatible: v2 echoes it in the
      // ApplyResult and supplies a later verification acknowledgement, while
      // the legacy helper removes/ignores this metadata and returns its normal
      // untagged synchronous acknowledgement.  The response, not today's
      // configured helper preference, selects the live wire protocol.
      auto apply_json = nlohmann::json::parse(json, nullptr, false);
      if (!apply_json.is_object()) {
        BOOST_LOG(error) << "Display helper IPC: APPLY payload is not a JSON object.";
        return false;
      }
      apply_json["sunshine_apply_id"] = request_id;
      if (operation_is_bounded) apply_json["sunshine_apply_budget_ms"] = remaining_timeout_ms(operation_deadline);
      const auto serialized = apply_json.dump();
      payload.assign(serialized.begin(), serialized.end());
    } catch (...) {
      BOOST_LOG(error) << "Display helper IPC: failed to add APPLY request token to JSON payload.";
      return false;
    }

    if (operation_is_bounded && remaining_timeout_ms(operation_deadline) <= 0) {
      return false;
    }

    // Hold this session's response reader before sending APPLY. A superseded
    // v2 verification wait releases it in short slices; a known legacy helper
    // deliberately keeps its untagged lane serial until the old reply arrives.
    // Every APPLY now arrives with a synthesized deadline predicate, so the
    // predicate can no longer stand in for "this caller is shutting down": only
    // an explicit shutdown-class caller may collapse to the short IPC caps.
    const int connect_timeout_cap_ms =
      shutdown_class_caller ? kShutdownIpcTimeoutMs : kConnectTimeoutMs;
    const auto session =
      operation_is_bounded ?
        connected_session_within(
          operation_deadline,
          connect_timeout_cap_ms,
          operation_cancelled
        ) :
        connected_session(
          connect_timeout_cap_ms,
          operation_cancelled
        );
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: APPLY aborted - no connection";
      return false;
    }
    const auto protocol = current_apply_response_protocol(session);
    const auto parsed_request = nlohmann::json::parse(json, nullptr, false);
    const bool reactivation = parsed_request.is_object() && parsed_request.contains("sunshine_reactivate_of");
    if (reactivation) {
      const auto owner = parsed_request.find("sunshine_reactivate_of");
      if (protocol != ApplyResponseProtocol::V2 || owner == parsed_request.end() || !owner->is_number_unsigned() ||
          session->configured_apply_id.load(std::memory_order_acquire) != owner->get<std::uint64_t>()) {
        return false;
      }
    }
    const int protocol_timeout_ms = protocol == ApplyResponseProtocol::Legacy ?
                                      kLegacyApplyResultTimeoutMs :
                                      kV2ApplyResultTimeoutMs;
    const auto protocol_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(protocol_timeout_ms);
    const auto reader_deadline = std::min(operation_deadline, protocol_deadline);
    const auto response_cancelled = [&operation_cancelled, reader_deadline] {
      return operation_cancelled() || std::chrono::steady_clock::now() >= reader_deadline;
    };
    std::unique_lock<std::timed_mutex> response_lock;
    if (!lock_response_reader_until(
          session,
          response_lock,
          reader_deadline,
          [session, wait_generation = *wait_generation, response_cancelled] {
            return response_cancelled() ||
                   !session_is_current(session) ||
                   apply_wait_generation().load(std::memory_order_acquire) != wait_generation;
          })) {
      return false;
    }
    if (operation_is_bounded) {
      auto current_payload = nlohmann::json::parse(payload.begin(), payload.end());
      current_payload["sunshine_apply_budget_ms"] = remaining_timeout_ms(operation_deadline);
      const auto serialized = current_payload.dump();
      payload.assign(serialized.begin(), serialized.end());
    }
    const int send_cap = shutdown_class_caller ? kShutdownIpcTimeoutMs : kSendTimeoutMs;
    std::uint64_t sent_connection_generation = 0;
    if (!send_serialized_within(
          session,
          MsgType::Apply,
          payload,
          reader_deadline,
          *wait_generation,
          send_cap,
          &sent_connection_generation,
          true,
          response_cancelled)) {
      return false;
    }
    remember_issued_apply_request_id(request_id);
    if (wait_generation_out) {
      *wait_generation_out = *wait_generation;
    }
    if (connection_generation_out) {
      *connection_generation_out = sent_connection_generation;
    }

    const int remaining_response_timeout_ms = remaining_timeout_ms(reader_deadline);
    if (remaining_response_timeout_ms > 0) {
      if (auto result = wait_for_apply_result_locked(
            session,
            request_id,
            protocol,
            remaining_response_timeout_ms,
            [session, wait_generation = *wait_generation, protocol, response_cancelled] {
              return response_cancelled() ||
                     !session_is_current(session) ||
                     (protocol != ApplyResponseProtocol::Legacy &&
                      apply_wait_generation().load(std::memory_order_acquire) != wait_generation);
            }
          )) {
        if (result->success && request_id_out && result->protocol == ApplyResponseProtocol::V2) {
          *request_id_out = request_id;
        }
        if (result->success && result->protocol == ApplyResponseProtocol::V2 && !reactivation) {
          session->configured_apply_id.store(request_id, std::memory_order_release);
        }
        return result->success;
      }
    }

    if (protocol != ApplyResponseProtocol::Legacy &&
        apply_wait_generation().load(std::memory_order_acquire) != *wait_generation) {
      BOOST_LOG(debug) << "Display helper IPC: APPLY result wait superseded by a newer control command.";
      return false;
    }
    if (operation_is_bounded) {
      // The operation deadline is what expired to get here, so retiring the
      // pipe needs its own budget; otherwise the stale connection survives and
      // a late queued ApplyResult is read as the next request's answer.
      drop_connection_if_current_within(
        session,
        "missing APPLY result",
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kStaleConnectionRetireTimeoutMs)
      );
    } else {
      drop_connection_if_current(session, "missing APPLY result");
    }
    return false;
  }

  bool send_refresh_rate(const std::string &device_id, std::uint32_t numerator, std::uint32_t denominator) {
    if (device_id.empty() || numerator == 0 || denominator == 0) {
      return false;
    }

    const auto wait_generation = apply_wait_generation().load(std::memory_order_acquire);
    const auto session = connected_session(kRefreshRateConnectTimeoutMs);
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: refresh-rate request aborted - no connection";
      return false;
    }
    const auto protocol = current_apply_response_protocol(session);
    const bool v2 = protocol == ApplyResponseProtocol::V2;
    const std::optional<std::uint64_t> request_id = v2 ?
      std::optional<std::uint64_t> {next_auxiliary_request_id().fetch_add(1, std::memory_order_relaxed)} :
      std::nullopt;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRefreshRateResultTimeoutMs);
    const auto cancelled = [session, wait_generation, v2] {
      return !session_is_current(session) ||
             (v2 && apply_wait_generation().load(std::memory_order_acquire) != wait_generation);
    };
    std::unique_lock<std::timed_mutex> response_lock;
    if (!lock_response_reader_until(session, response_lock, deadline, cancelled)) {
      return false;
    }

    std::vector<uint8_t> payload;
    payload.reserve((v2 ? 20 : 8) + device_id.size());
    if (v2) {
      append_u32_le(payload, kV2RefreshRateMagic);
    }
    append_u32_le(payload, numerator);
    append_u32_le(payload, denominator);
    if (request_id) {
      append_u64_le(payload, *request_id);
    }
    payload.insert(payload.end(), device_id.begin(), device_id.end());

    if (!send_serialized(
          session,
          MsgType::RefreshRate,
          payload,
          std::nullopt,
          wait_generation,
          nullptr,
          !v2)) {
      return false;
    }
    if (auto result = wait_for_refresh_rate_result_locked(
          session,
          request_id,
          cancelled
        )) {
      session->untagged_response_pending.store(false, std::memory_order_release);
      return *result;
    }

    if (cancelled()) {
      BOOST_LOG(debug) << "Display helper IPC: refresh-rate wait superseded by a display control command.";
      return false;
    }

    drop_connection_if_current(session, "missing refresh-rate result");
    return false;
  }

  bool send_revert(const std::string &json_payload, std::uint64_t *connection_generation_out) {
    BOOST_LOG(debug) << "Display helper IPC: REVERT request queued";
    const auto wait_generation = cancel_or_begin_apply_wait();
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: REVERT aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload(json_payload.begin(), json_payload.end());
    return send_serialized(
      session,
      MsgType::Revert,
      payload,
      std::nullopt,
      wait_generation,
      connection_generation_out);
  }

  bool send_revert_within(
    const std::string &json_payload,
    const std::chrono::steady_clock::time_point operation_deadline,
    std::function<bool()> cancellation_predicate) {
    BOOST_LOG(debug) << "Display helper IPC: bounded REVERT request queued";
    const auto operation_cancelled = [&] {
      return (cancellation_predicate && cancellation_predicate()) ||
             std::chrono::steady_clock::now() >= operation_deadline;
    };
    if (operation_cancelled()) {
      return false;
    }

    const auto wait_generation = cancel_or_begin_apply_wait_within(
      operation_deadline,
      operation_cancelled
    );
    if (!wait_generation) {
      return false;
    }
    const auto session = connected_session_within(
      operation_deadline,
      kConnectTimeoutMs,
      operation_cancelled
    );
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: bounded REVERT aborted - no connection";
      return false;
    }

    std::vector<uint8_t> payload(json_payload.begin(), json_payload.end());
    return send_serialized_within(
      session,
      MsgType::Revert,
      payload,
      operation_deadline,
      *wait_generation,
      kSendTimeoutMs,
      nullptr,
      false,
      operation_cancelled
    );
  }

  std::optional<RecoveryStatusResult> query_recovery_status(
    const std::uint64_t ticket,
    const std::uint64_t expected_connection_generation,
    const bool park,
    const std::chrono::milliseconds timeout,
    const bool receive_only) {
    if (ticket == 0 || timeout <= std::chrono::milliseconds::zero() || (park && receive_only)) {
      return std::nullopt;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto session = cached_connected_session_within(deadline);
    if (!session || expected_connection_generation == 0 ||
        session->generation != expected_connection_generation) {
      return std::nullopt;
    }
    const auto cancelled = [session] { return !session_is_current(session); };
    std::unique_lock<std::timed_mutex> response_lock;
    if (!lock_response_reader_until(session, response_lock, deadline, cancelled)) {
      return std::nullopt;
    }

    if (!receive_only) {
      std::vector<std::uint8_t> payload;
      append_u64_le(payload, ticket);
      payload.push_back(park ? 1u : 0u);
      if (!send_serialized_within(
          session,
          MsgType::RecoveryStatus,
          payload,
          deadline,
          std::nullopt,
          remaining_timeout_ms(deadline),
          nullptr,
          false,
          cancelled)) {
        return std::nullopt;
      }
    }

    std::array<std::uint8_t, 65536> buffer {};
    while (std::chrono::steady_clock::now() < deadline && !cancelled()) {
      if (auto buffered = take_buffered_response(
            session,
            MsgType::RecoveryStatusResult,
            [ticket, park](const std::span<const std::uint8_t> bytes) {
              if (bytes.size() < 19) return false;
              std::uint64_t response_ticket = 0;
              for (unsigned int index = 0; index < 8; ++index) {
                response_ticket |= static_cast<std::uint64_t>(bytes[index + 1]) << (index * 8);
              }
              if (response_ticket != ticket) return false;
              const auto status = bytes[9];
              return !park || status != static_cast<std::uint8_t>(RecoveryStatus::Failed) || bytes[18] == 1u;
            })) {
        const auto raw_status = (*buffered)[9];
        if (raw_status <= static_cast<std::uint8_t>(RecoveryStatus::Restored) && (*buffered)[18] <= 1u) {
          std::uint64_t event_revision = 0;
          for (unsigned int index = 0; index < 8; ++index) {
            event_revision |= static_cast<std::uint64_t>((*buffered)[index + 10]) << (index * 8);
          }
          const bool parked = (*buffered)[18] != 0;
          if (!park || raw_status != static_cast<std::uint8_t>(RecoveryStatus::Failed) || parked) {
            return RecoveryStatusResult {ticket, session->generation, static_cast<RecoveryStatus>(raw_status), event_revision, parked};
          }
        }
        continue;
      }

      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) break;
      std::size_t bytes_read = 0;
      const auto received = session->pipe->receive(
        buffer,
        bytes_read,
        std::clamp(remaining, 1, 100));
      if (received == platf::dxgi::PipeResult::Timeout) continue;
      if (received != platf::dxgi::PipeResult::Success || bytes_read == 0 || cancelled()) {
        return std::nullopt;
      }
      if (buffer[0] == static_cast<std::uint8_t>(MsgType::RecoveryStatusResult)) {
        if (bytes_read < 19) continue;
        std::uint64_t response_ticket = 0;
        for (unsigned int index = 0; index < 8; ++index) {
          response_ticket |= static_cast<std::uint64_t>(buffer[index + 1]) << (index * 8);
        }
        const auto raw_status = buffer[9];
        const bool parked = buffer[18] == 1u;
        if (response_ticket == ticket && raw_status <= static_cast<std::uint8_t>(RecoveryStatus::Restored) &&
            buffer[18] <= 1u &&
            (!park || raw_status != static_cast<std::uint8_t>(RecoveryStatus::Failed) || parked)) {
          std::uint64_t event_revision = 0;
          for (unsigned int index = 0; index < 8; ++index) {
            event_revision |= static_cast<std::uint64_t>(buffer[index + 10]) << (index * 8);
          }
          return RecoveryStatusResult {ticket, session->generation, static_cast<RecoveryStatus>(raw_status), event_revision, parked};
        }
        if (response_ticket == ticket && raw_status == static_cast<std::uint8_t>(RecoveryStatus::Failed) && park && !parked) {
          // A delayed read-only response is not proof that the helper parked
          // this ticket. Keep waiting for the park request's acknowledgement.
          continue;
        }
        buffer_response(session, std::span<const std::uint8_t>(buffer.data(), bytes_read));
        continue;
      }
      if (buffer[0] == static_cast<std::uint8_t>(MsgType::Ping)) continue;
      if (is_bufferable_response(buffer[0])) {
        buffer_response(session, std::span<const std::uint8_t>(buffer.data(), bytes_read));
      }
    }
    return std::nullopt;
  }

  bool send_export_golden(const std::string &json_payload) {
    BOOST_LOG(debug) << "Display helper IPC: EXPORT_GOLDEN request queued";
    const auto wait_generation = apply_wait_generation().load(std::memory_order_acquire);
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: EXPORT_GOLDEN aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload(json_payload.begin(), json_payload.end());
    return send_serialized(session, MsgType::ExportGolden, payload, std::nullopt, wait_generation);
  }

  bool send_reset() {
    BOOST_LOG(debug) << "Display helper IPC: RESET request queued";
    const auto wait_generation = cancel_or_begin_apply_wait();
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: RESET aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload;
    return send_serialized(session, MsgType::Reset, payload, std::nullopt, wait_generation);
  }

  bool send_disarm_restore() {
    BOOST_LOG(info) << "Display helper IPC: DISARM request queued";
    const auto wait_generation = cancel_or_begin_apply_wait();
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: DISARM aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload;
    return send_serialized(session, MsgType::Disarm, payload, std::nullopt, wait_generation);
  }

  DisarmStatus send_disarm_restore_fast(
    int timeout_ms,
    const std::chrono::steady_clock::time_point operation_deadline,
    const bool wait_for_completion,
    const std::function<bool()> &cancellation_predicate) {
    const auto deadline = std::min(
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms),
      operation_deadline
    );
    const auto generation = cancel_or_begin_apply_wait_within(deadline, cancellation_predicate);
    if (!generation) {
      return DisarmStatus::SendFailed;
    }
    const auto session = cached_connected_session_within(deadline);
    if (!session) {
      return DisarmStatus::SendFailed;
    }
    const auto cancelled = [&] {
      return (cancellation_predicate && cancellation_predicate()) ||
             !session_is_current(session) ||
             apply_wait_generation().load(std::memory_order_acquire) != *generation;
    };
    std::vector<uint8_t> payload {1u};
    std::uint64_t request_id = 0;
    if (wait_for_completion) {
      request_id = next_auxiliary_request_id().fetch_add(1, std::memory_order_relaxed);
      append_u64_le(payload, request_id);
    }
    if (!send_serialized_within(session, MsgType::Disarm, payload, deadline, *generation,
                                timeout_ms, nullptr, false, cancelled)) {
      return DisarmStatus::SendFailed;
    }
    if (!wait_for_completion) {
      return DisarmStatus::Success;
    }

    // Other readers buffer tagged replies. Dispatch cancellation promptly
    // even when a status observer still owns the response reader.
    std::unique_lock<std::timed_mutex> reader;
    if (!lock_response_reader_until(session, reader, operation_deadline, cancelled)) {
      return DisarmStatus::Unconfirmed;
    }
    const auto result = wait_for_auxiliary_result_locked(
      MsgType::DisarmResult, session, remaining_timeout_ms(operation_deadline), request_id, cancelled);
    return result.value_or(false) && !cancelled() ? DisarmStatus::Success : DisarmStatus::Unconfirmed;
  }

  bool send_snapshot_current(const std::string &json_payload) {
    BOOST_LOG(debug) << "Display helper IPC: SNAPSHOT_CURRENT request queued";
    const auto wait_generation = apply_wait_generation().load(std::memory_order_acquire);
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: SNAPSHOT_CURRENT aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload(json_payload.begin(), json_payload.end());
    return send_serialized(session, MsgType::SnapshotCurrent, payload, std::nullopt, wait_generation);
  }

  bool send_snapshot_current_and_wait(const std::string &json_payload, int timeout_ms) {
    BOOST_LOG(debug) << "Display helper IPC: SNAPSHOT_CURRENT request queued with completion wait";
    if (timeout_ms <= 0) {
      return false;
    }
    const auto wait_generation = apply_wait_generation().load(std::memory_order_acquire);
    const auto session = connected_session();
    if (!session || current_apply_response_protocol(session) != ApplyResponseProtocol::V2) {
      BOOST_LOG(warning) << "Display helper IPC: SNAPSHOT_CURRENT completion wait requires a confirmed v2 helper.";
      return false;
    }
    const auto request_id = next_auxiliary_request_id().fetch_add(1, std::memory_order_relaxed);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const auto cancelled = [session, wait_generation] {
      return !session_is_current(session) ||
             apply_wait_generation().load(std::memory_order_acquire) != wait_generation;
    };
    std::unique_lock<std::timed_mutex> response_lock;
    if (!lock_response_reader_until(session, response_lock, deadline, cancelled)) {
      return false;
    }

    std::vector<uint8_t> payload;
    try {
      auto snapshot_json = nlohmann::json::parse(json_payload.empty() ? "{}" : json_payload, nullptr, false);
      if (snapshot_json.is_array()) {
        // The long-standing snapshot API accepts a bare exclusion array. Keep
        // that wire shape at the public boundary while adding the v2 token in
        // an object the helper can distinguish from metadata-only requests.
        snapshot_json = nlohmann::json {
          {"exclude_devices", std::move(snapshot_json)},
        };
      }
      if (!snapshot_json.is_object()) {
        BOOST_LOG(error) << "Display helper IPC: SNAPSHOT_CURRENT payload must be a JSON object or exclusion array.";
        return false;
      }
      snapshot_json["sunshine_snapshot_id"] = request_id;
      const auto serialized = snapshot_json.dump();
      payload.assign(serialized.begin(), serialized.end());
    } catch (...) {
      BOOST_LOG(error) << "Display helper IPC: failed to add SNAPSHOT_CURRENT request token.";
      return false;
    }
    if (!send_serialized(session, MsgType::SnapshotCurrent, payload, std::nullopt, wait_generation)) {
      return false;
    }
    if (auto result = wait_for_auxiliary_result_locked(
          MsgType::SnapshotResult,
          session,
          remaining_timeout_ms(deadline),
          request_id,
          cancelled
        )) {
      return *result;
    }

    if (cancelled()) {
      BOOST_LOG(debug) << "Display helper IPC: snapshot wait superseded by a display control command.";
      return false;
    }

    drop_connection_if_current(session, "missing SNAPSHOT_CURRENT result");
    return false;
  }

  bool send_snapshot_current_within(
    const std::string &json_payload,
    const std::chrono::steady_clock::time_point operation_deadline,
    std::function<bool()> cancellation_predicate) {
    BOOST_LOG(debug) << "Display helper IPC: bounded SNAPSHOT_CURRENT request queued";
    // The snapshot shares the caller's stream-start budget while holding the
    // single response reader, so it keeps the same per-stage cap the unbounded
    // path uses. Without it a slow snapshot starves the APPLY that follows.
    const auto stage_deadline = std::min(
      operation_deadline,
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kSnapshotResultTimeoutMs)
    );
    const auto operation_cancelled = [&] {
      return (cancellation_predicate && cancellation_predicate()) ||
             std::chrono::steady_clock::now() >= stage_deadline;
    };
    if (operation_cancelled()) {
      return false;
    }

    const auto wait_generation = apply_wait_generation().load(std::memory_order_acquire);
    const auto session = connected_session_within(
      stage_deadline,
      kConnectTimeoutMs,
      operation_cancelled
    );
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: bounded SNAPSHOT_CURRENT aborted - no connection";
      return false;
    }
    const auto protocol = current_apply_response_protocol(session);
    const auto cancelled = [session, wait_generation, operation_cancelled] {
      return operation_cancelled() ||
             !session_is_current(session) ||
             apply_wait_generation().load(std::memory_order_acquire) != wait_generation;
    };

    std::vector<uint8_t> payload;
    std::optional<std::uint64_t> request_id;
    if (protocol == ApplyResponseProtocol::V2) {
      request_id = next_auxiliary_request_id().fetch_add(1, std::memory_order_relaxed);
      try {
        auto snapshot_json = nlohmann::json::parse(
          json_payload.empty() ? "{}" : json_payload,
          nullptr,
          false
        );
        if (snapshot_json.is_array()) {
          snapshot_json = nlohmann::json {
            {"exclude_devices", std::move(snapshot_json)},
          };
        }
        if (!snapshot_json.is_object()) {
          BOOST_LOG(error) << "Display helper IPC: SNAPSHOT_CURRENT payload must be a JSON object or exclusion array.";
          return false;
        }
        snapshot_json["sunshine_snapshot_id"] = *request_id;
        const auto serialized = snapshot_json.dump();
        payload.assign(serialized.begin(), serialized.end());
      } catch (...) {
        BOOST_LOG(error) << "Display helper IPC: failed to add bounded SNAPSHOT_CURRENT request token.";
        return false;
      }
    } else {
      payload.assign(json_payload.begin(), json_payload.end());
    }

    std::unique_lock<std::timed_mutex> response_lock;
    if (request_id &&
        !lock_response_reader_until(
          session,
          response_lock,
          stage_deadline,
          cancelled)) {
      return false;
    }
    if (!send_serialized_within(
          session,
          MsgType::SnapshotCurrent,
          payload,
          stage_deadline,
          wait_generation,
          kSendTimeoutMs,
          nullptr,
          false,
          cancelled)) {
      return false;
    }
    if (!request_id) {
      return true;
    }

    const int remaining = remaining_timeout_ms(stage_deadline);
    if (remaining > 0) {
      if (auto result = wait_for_auxiliary_result_locked(
            MsgType::SnapshotResult,
            session,
            remaining,
            *request_id,
            cancelled
          )) {
        return *result;
      }
    }
    // Budget exhaustion is the normal way to reach this point, so it must not
    // suppress retiring the pipe; only a genuine supersession leaves it usable.
    const bool superseded = (cancellation_predicate && cancellation_predicate()) ||
                            !session_is_current(session) ||
                            apply_wait_generation().load(std::memory_order_acquire) != wait_generation;
    if (!superseded) {
      drop_connection_if_current_within(
        session,
        "missing bounded SNAPSHOT_CURRENT result",
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kStaleConnectionRetireTimeoutMs)
      );
    }
    return false;
  }

  bool send_stop() {
    BOOST_LOG(info) << "Display helper IPC: STOP request queued";
    (void) cancel_or_begin_apply_wait();
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: STOP aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload;
    return send_serialized(session, MsgType::Stop, payload);
  }

  bool send_ping(std::optional<bool> stream_owner_active) {
    // No logging for ping path to reduce log spam
    const auto session = connected_session();
    std::vector<uint8_t> payload;
    if (stream_owner_active.has_value()) {
      payload.push_back(*stream_owner_active ? 1u : 0u);
    }
    return send_serialized(session, MsgType::Ping, payload);
  }

  bool send_ping_cancellable(
    int timeout_ms,
    std::function<bool()> cancellation_predicate,
    const std::chrono::steady_clock::time_point operation_deadline) {
    if (timeout_ms <= 0 || (cancellation_predicate && cancellation_predicate())) {
      return false;
    }
    const auto deadline = std::min(
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms),
      operation_deadline
    );
    const auto session = connected_session_within(
      deadline,
      timeout_ms,
      cancellation_predicate
    );
    std::vector<uint8_t> payload;
    return send_serialized_within(
      session,
      MsgType::Ping,
      payload,
      deadline,
      std::nullopt,
      timeout_ms,
      nullptr,
      false,
      cancellation_predicate);
  }

  bool send_ping_fast(
    int timeout_ms,
    const std::chrono::steady_clock::time_point operation_deadline) {
    if (timeout_ms <= 0) {
      return false;
    }
    const auto deadline = std::min(
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms),
      operation_deadline
    );
    const auto session = cached_connected_session_within(deadline);
    std::vector<uint8_t> payload;
    return send_serialized_within(session, MsgType::Ping, payload, deadline);
  }
  namespace {
    std::optional<display_helper::borrow::result_t> exchange_borrow_control(
      MsgType command, MsgType result_type, const std::vector<std::uint8_t> &payload,
      const display_helper::borrow::request_t &request,
      std::chrono::steady_clock::time_point deadline,
      const std::function<bool()> &cancelled = {}, bool *write_attempted_out = nullptr) {
      if (write_attempted_out) *write_attempted_out = false;
      const auto session = connected_session_within(deadline, kConnectTimeoutMs, cancelled);
      if (!session) return std::nullopt;
      const auto stopped = [&] { return !session_is_current(session) || (cancelled && cancelled()); };
      std::unique_lock<std::timed_mutex> reader;
      if (!lock_response_reader_until(session, reader, deadline, stopped)) return std::nullopt;
      if (!send_serialized_within(session, command, payload, deadline, std::nullopt,
            remaining_timeout_ms(deadline), nullptr, false, stopped, write_attempted_out)) return std::nullopt;
      const auto decode = [&](std::span<const std::uint8_t> bytes)
          -> std::optional<display_helper::borrow::result_t> {
        if (bytes.empty() || bytes.front() != static_cast<std::uint8_t>(result_type)) return std::nullopt;
        auto result = display_helper::borrow::decode_result(bytes.subspan(1));
        const auto peer = session->pipe->peer_process_id();
        if (!result || result->token.request != request || !peer || *peer != result->token.helper.pid) return std::nullopt;
        return result;
      };
      std::array<std::uint8_t, 65536> buffer {};
      while (std::chrono::steady_clock::now() < deadline && !stopped()) {
        if (auto buffered = take_buffered_response(session, result_type,
              [&](auto bytes) { return decode(bytes).has_value(); })) return decode(*buffered);
        std::size_t received = 0;
        const auto status = session->pipe->receive(buffer, received,
          std::clamp(remaining_timeout_ms(deadline), 1, 100));
        if (status == platf::dxgi::PipeResult::Timeout) continue;
        if (status != platf::dxgi::PipeResult::Success || received == 0 || stopped()) return std::nullopt;
        const std::span<const std::uint8_t> bytes(buffer.data(), received);
        if (auto result = decode(bytes)) return result;
        buffer_response(session, bytes);
      }
      return std::nullopt;
    }
  }

  bool release_borrow_quiescence(const display_helper::borrow::token_t &token,
      std::chrono::steady_clock::time_point deadline) {
    const auto result = exchange_borrow_control(MsgType::BorrowRelease, MsgType::BorrowReleaseResult,
      display_helper::borrow::encode_release(token), token.request, deadline);
    if (!result || !result->success) return false;
    const bool cancellation = !token.helper.valid() && token.connection_epoch == 0;
    return cancellation || result->token == token;
  }

  std::optional<display_helper::borrow::result_t> acquire_borrow_quiescence(
      const display_helper::borrow::request_t &request,
      std::chrono::steady_clock::time_point deadline,
      const std::function<bool()> &cancelled, bool &completion_unknown) {
    completion_unknown = false;
    if (!request.valid() || (cancelled && cancelled()) || std::chrono::steady_clock::now() >= deadline)
      return std::nullopt;
    bool write_attempted = false;
    const auto result = exchange_borrow_control(MsgType::BorrowAcquire, MsgType::BorrowAcquireResult,
      display_helper::borrow::encode_acquire(request), request, deadline, cancelled, &write_attempted);
    if (result && result->success && !(cancelled && cancelled())) return result;
    if (!write_attempted || (result && !result->success)) return std::nullopt;
    // A cancelled/late acquire cannot linger and unexpectedly park a later
    // transaction. Only an exact cancellation ACK proves its queue retirement.
    const display_helper::borrow::token_t cancel = result ? result->token :
      display_helper::borrow::token_t {request, {}, 0};
    completion_unknown = !release_borrow_quiescence(cancel,
      std::chrono::steady_clock::now() + std::chrono::milliseconds(500));
    return std::nullopt;
  }

}  // namespace platf::display_helper_client

#endif
