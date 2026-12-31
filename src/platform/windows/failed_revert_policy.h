/**
 * @file src/platform/windows/failed_revert_policy.h
 * @brief Remember a REVERT the display helper never received and decide when to replay it.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

namespace display_helper::failed_revert_policy {
  // The arguments of a REVERT whose dispatch failed. The replay must restore
  // with the same golden preference, ownership and display-removal policy.
  struct request_t {
    bool prefer_golden_if_current_missing = true;
    bool override_managed_ownership = false;
    bool allow_disabled_recovery = false;
    bool retain_paused_app = false;
    bool remove_display_after_restore = false;
    // A paused app can retain its display reservation across /resume. A
    // replacement launch, even of the same game, has a different instance.
    std::uint64_t paused_app_instance = 0;
    // Launch/resume can revoke display removal while delivery is pending.
    std::uint64_t cleanup_generation = 0;
    // An applied session may be retired and its DD overrides cleared
    // before the helper can accept its restore.
    bool restores_session = false;

    bool can_finish_while_disabled() const {
      return allow_disabled_recovery || restores_session;
    }
  };

  struct host_state_t {
    bool stream_active_or_pending = false;
    bool launch_pending = false;
    std::uint64_t app_instance = 0;
  };

  // A replay must not race a stream or launch that will APPLY its own layout.
  // Only the original paused app can remain running during replay.
  inline bool may_replay(const request_t &request, const host_state_t &host) {
    if (host.stream_active_or_pending || host.launch_pending) {
      return false;
    }
    return host.app_instance == 0 || host.app_instance == request.paused_app_instance;
  }

  // The display execution lock serializes APPLY, REVERT and replay. The
  // slot mutex also lets watchdog start/stop inspect or cancel the request
  // without taking that lock. A later failure replaces the previous one.
  class slot_t {
  public:
    void remember(const request_t &request) {
      std::lock_guard lock(mutex_);
      request_ = request;
    }

    void clear() {
      std::lock_guard lock(mutex_);
      request_.reset();
    }

    void clear_settings_request() {
      std::lock_guard lock(mutex_);
      if (request_ && !request_->restores_session) request_.reset();
    }

    bool pending() const {
      std::lock_guard lock(mutex_);
      return request_.has_value();
    }

    // The execution lock serializes this snapshot with APPLY and REVERT.
    // Keep the request visible to stop callers until dispatch succeeds.
    std::optional<request_t> replayable(const host_state_t &host) const {
      std::lock_guard lock(mutex_);
      if (!request_ || !may_replay(*request_, host)) {
        return std::nullopt;
      }
      return request_;
    }

  private:
    mutable std::mutex mutex_;
    std::optional<request_t> request_;
  };

  // Starts the retry worker after the caller's locks are released. A REVERT
  // first missed while no watchdog runs, such as one from an idle settings
  // save, would otherwise wait for the next stream to start one. The worker
  // can be stopping and waiting on those same locks, so it must not be
  // started while they are held.
  class retry_arm_t {
  public:
    explicit retry_arm_t(std::function<void()> start_retry):
        start_retry_(std::move(start_retry)) {}

    retry_arm_t(const retry_arm_t &) = delete;
    retry_arm_t &operator=(const retry_arm_t &) = delete;

    ~retry_arm_t() {
      if (!armed_ || !start_retry_) {
        return;
      }
      try {
        start_retry_();
      } catch (...) {
      }
    }

    void arm() {
      armed_ = true;
    }

  private:
    std::function<void()> start_retry_;
    bool armed_ = false;
  };
}  // namespace display_helper::failed_revert_policy
