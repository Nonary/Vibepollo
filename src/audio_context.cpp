/**
 * @file src/audio_context.cpp
 * @brief Production context acquisition, routing and resumable restoration.
 */
#include "audio_context.h"

#include "audio_lifecycle_policy.h"

namespace audio {
  context_manager_t::context_manager_t(context_environment_t environment):
      environment_ {std::move(environment)},
      shared_ {[this](audio_ctx_t &ctx) {
                 return start(ctx);
               },
               [this](audio_ctx_t &ctx) {
                 stop(ctx);
               }} {
  }

  void context_manager_t::log(std::string_view message) {
    if (environment_.log) {
      environment_.log(message);
    }
  }

  audio_ctx_ref_t context_manager_t::acquire(std::shared_ptr<void> *join_hold) {
    auto ref = shared_.ref();
    if (join_hold && !*join_hold && ref &&
        (ref->failed_refresh_control || (ref->control && ref->control->defer_capture_release_until_join()))) {
      *join_hold = std::make_shared<audio_ctx_ref_t>(ref);
    }
    return ref;
  }

  std::shared_ptr<void> context_manager_t::before_display_change(bool audio_enabled) {
    if (!audio_enabled) {
      return {};
    }
    auto ref = acquire();
    if (!ref || !ref->control) {
      return {};
    }
    return std::make_shared<audio_ctx_ref_t>(std::move(ref));
  }

  int context_manager_t::assign(audio_ctx_t &ctx, const std::string &sink, bool capture_only,
                                const std::function<bool()> &cancelled, bool allow_host_monitor,
                                const std::function<bool()> &wait_for_retry) {
    if (!ctx.control) {
      return -1;
    }
    // Reserve the first request through discovery. A cancelled or unresolved
    // request releases its turn without claiming the shared route.
    std::unique_lock lock {assignment_mutex_, std::defer_lock};
    while (!lock.try_lock_for(std::chrono::milliseconds {25})) {
      if (cancelled && cancelled()) {
        return 0;
      }
    }
    if (ctx.sink_flag->load(std::memory_order_acquire) || (cancelled && cancelled())) {
      return 0;
    }
    const auto claim = [&] {
      return (!cancelled || !cancelled()) && !ctx.sink_flag->exchange(true, std::memory_order_acquire);
    };
    if (capture_only) {
      return claim() ? ctx.control->set_capture_sink(sink) : 0;
    }
    if (ctx.sink.host == sink) {
      claim();
      return 0;
    }
    auto request = sink;
    for (;;) {
      const auto result = ctx.control->set_sink_when(request, [&] {
        if (!claim()) {
          return false;
        }
        ctx.restore_sink = true;
        return true;
      });
      // A cancelled claim also returns success. Only announce a route that
      // was actually claimed and accepted by the audio backend.
      if (result == 0 && ctx.restore_sink) {
        log("Assigned audio sink: " + request);
      }
      const bool monitor = result == platf::audio_control_t::host_monitor_available;
      if (monitor && allow_host_monitor) {
        claim();
        ctx.retry_discovery = false;
        return 0;
      }
      ctx.retry_discovery = result != 0 && !ctx.restore_sink;
      if (!ctx.retry_discovery || (!monitor && result != platf::audio_control_t::retry_sink_discovery)) {
        return result;
      }
      if (!wait_for_retry) {
        return platf::audio_control_t::retry_sink_discovery;
      }
      // Preserve the first live client's route across read-only retries.
      // Other clients can still disconnect while waiting on the timed lock.
      if (wait_for_retry() || (cancelled && cancelled())) {
        return 0;
      }
    }
  }

  int context_manager_t::start(audio_ctx_t &ctx) {
    ctx.sink_flag = std::make_unique<std::atomic_bool>(false);
    if (environment_.retain_for_app) {
      state_.wait_for_restore();
      retained_t retained;
      if (lifecycle::can_reclaim_retained_audio(true, environment_.app_active(), state_.terminal_pending()) && state_.reclaim(retained, environment_.app_active())) {
        ctx.control = std::move(retained.control);
        // A read-only attempt owns its modules but no route. Refresh the
        // host selected during the pause before accepting a new assignment.
        if (retained.restore_sink) {
          ctx.sink = std::move(retained.sink);
        } else if (auto current = ctx.control->sink_info()) {
          ctx.sink = std::move(*current);
        } else {
          if (ctx.control->defer_capture_release_until_join()) {
            // Leave the unusable control with the shared context until the
            // transport releases its join hold.
            ctx.failed_refresh_control = std::move(ctx.control);
          } else {
            ctx.control.reset();
          }
          return 0;
        }
        ctx.restore_sink = retained.restore_sink;
        ctx.sink_flag->store(retained.restore_sink, std::memory_order_release);
        log("Audio retained for resumable app; reclaimed on reconnect.");
        return 0;
      }
    }
    ctx.restore_sink = false;
    ctx.control = environment_.create_control();
    if (ctx.control) {
      if (auto sink = ctx.control->sink_info()) {
        ctx.sink = std::move(*sink);
        return 0;
      }
      ctx.control.reset();
    }
    log("There will be no audio");
    return 0;
  }

  void context_manager_t::restore(audio_ctx_t &ctx) {
    if (!ctx.restore_sink || !ctx.control) {
      return;
    }
    const auto sink = ctx.sink.host.empty() ? environment_.configured_sink() : ctx.sink.host;
    if (!sink.empty()) {
      ctx.control->restore_sink(sink);
    }
    ctx.control->reset_default_device(sink);
  }

  void context_manager_t::stop(audio_ctx_t &ctx) {
    // Preserve the control and its modules across a failed read-only
    // discovery. Unlike a submitted mutation this leaves routing unclaimed.
    const bool keep_control = ctx.restore_sink || ctx.retry_discovery;
    if (!keep_control) {
      return;
    }
    if (environment_.retain_for_app && lifecycle::final_owner_release_action(keep_control, environment_.app_active(), state_.terminal_pending()) == lifecycle::release_action_e::retain) {
      retained_t value {std::move(ctx.control), std::move(ctx.sink), ctx.restore_sink};
      if (state_.retain(value, environment_.app_active())) {
        log("Audio retained for resumable app after final transport owner ended.");
        return;
      }
      ctx.control = std::move(value.control);
      ctx.sink = std::move(value.sink);
    }
    log("Restoring audio state after terminal app end.");
    restore(ctx);
  }

  void context_manager_t::app_started() {
    if (environment_.retain_for_app) {
      state_.app_started();
    }
  }

  void context_manager_t::app_termination_requested() {
    if (!environment_.retain_for_app) {
      return;
    }
    auto retained = state_.begin_terminal();
    if (!retained) {
      return;
    }
    audio_ctx_t ctx;
    ctx.control = std::move(retained->control);
    ctx.sink = std::move(retained->sink);
    ctx.restore_sink = retained->restore_sink;
    auto completion = util::fail_guard([this] {
      state_.complete_terminal_restore();
    });
    log("Restoring retained audio state after terminal app end.");
    restore(ctx);
  }

  void context_manager_t::owner_acquired() {
    if (environment_.retain_for_app) {
      state_.owner_acquired();
    }
  }

  void context_manager_t::owner_released() {
    if (environment_.retain_for_app) {
      state_.owner_released();
    }
  }

  void join_rtsp_capture(std::shared_ptr<void> &hold, std::thread &video, std::thread &audio, const std::function<void()> &control_end, const std::function<std::shared_ptr<void>()> &watchdog, const std::function<void(join_stage_e)> &stage) {
    join_capture_and_release(hold, [&] {
      // The watchdog covers capture and control joins. Restoring audio on
      // final release can block on the audio server after those joins finish.
      auto deadline = watchdog();
      stage(join_stage_e::video);
      video.join();
      stage(join_stage_e::audio);
      if (audio.joinable()) {
        audio.join();
      }
      stage(join_stage_e::control);
      control_end();
    });
  }

  void join_webrtc_capture(std::shared_ptr<void> &hold, std::thread &audio, const std::function<void()> &after_join) {
    join_capture_and_release(hold, [&] {
      if (audio.joinable()) {
        audio.join();
      }
      if (after_join) {
        after_join();
      }
    });
  }
}  // namespace audio
