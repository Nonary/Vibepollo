/**
 * @file src/system_tray.cpp
 * @brief Definitions for the system tray icon and notification system.
 */
// macros
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1

  #if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #include "platform/windows/utils.h"

    #include <Windows.h>
    #include <accctrl.h>
    #include <aclapi.h>
    #include <winreg.h>
    #define TRAY_ICON WEB_DIR "images/apollo.ico"
    #define TRAY_ICON_PLAYING WEB_DIR "images/apollo-playing.ico"
    #define TRAY_ICON_PAUSING WEB_DIR "images/apollo-pausing.ico"
    #define TRAY_ICON_LOCKED WEB_DIR "images/apollo-locked.ico"
    // Dark-tone variants for the light Windows theme. The shell displays
    // tray icons as-is and never recolors them, so the white logo would be
    // invisible against the light Windows 11 taskbar.
    #define TRAY_ICON_DARK WEB_DIR "images/apollo-dark.ico"
    #define TRAY_ICON_PLAYING_DARK WEB_DIR "images/apollo-playing-dark.ico"
    #define TRAY_ICON_PAUSING_DARK WEB_DIR "images/apollo-pausing-dark.ico"
    #define TRAY_ICON_LOCKED_DARK WEB_DIR "images/apollo-locked-dark.ico"
  #elif defined(__linux__) || defined(linux) || defined(__linux)
    #define TRAY_ICON SUNSHINE_TRAY_PREFIX "-tray"
    #define TRAY_ICON_PLAYING SUNSHINE_TRAY_PREFIX "-playing"
    #define TRAY_ICON_PAUSING SUNSHINE_TRAY_PREFIX "-pausing"
    #define TRAY_ICON_LOCKED SUNSHINE_TRAY_PREFIX "-locked"
  #elif defined(__APPLE__) || defined(__MACH__)
    // SVGs stay crisp as menu bar template images; the PNGs have a shadow baked in.
    #define TRAY_ICON WEB_DIR "images/logo-apollo.svg"
    #define TRAY_ICON_PLAYING WEB_DIR "images/apollo-playing.svg"
    #define TRAY_ICON_PAUSING WEB_DIR "images/apollo-pausing.svg"
    #define TRAY_ICON_LOCKED WEB_DIR "images/apollo-locked.svg"
    #include "platform/macos/misc.h"

    #include <dispatch/dispatch.h>
  #endif

  #define TRAY_MSG_NO_APP_RUNNING "Reload Apps"

  // standard includes
  #include <atomic>
  #include <condition_variable>
  #include <csignal>
  #include <cstring>
  #include <cwchar>
  #include <functional>
  #include <mutex>
  #include <queue>
  #include <string>
  #include <thread>
  #include <utility>

  // lib includes
  #include <boost/filesystem.hpp>
  #include <tray/src/tray.h>

  // local includes
  #include "config.h"
  #include "confighttp.h"
  #include "logging.h"
  #include "network.h"
  #include "platform/common.h"
  #include "platform/windows/service_constants.h"
  #include "process.h"
  #include "src/entry_handler.h"
  #include "system_tray_lifecycle.h"
  #include "update.h"

using namespace std::literals;

// system_tray namespace
namespace system_tray {
  static std::atomic<bool> tray_initialized = false;
#ifdef _WIN32
  static std::mutex tray_action_mutex;
  static std::condition_variable tray_action_cv;
  static std::queue<std::function<void()>> tray_actions;
  static detail::worker_t tray_worker;
#else
  static std::atomic<bool> tray_thread_running = false;
  static std::atomic<bool> tray_thread_should_exit = false;
  static std::thread tray_thread;
#endif

  static int init_tray();

  static void tray_log_bridge(enum tray_log_level level, const char *message) {
    if (!message) {
      return;
    }
    switch (level) {
      case TRAY_LOG_DEBUG:
        BOOST_LOG(debug) << message;
        break;
      case TRAY_LOG_INFO:
        BOOST_LOG(info) << message;
        break;
      case TRAY_LOG_WARNING:
        BOOST_LOG(warning) << message;
        break;
      case TRAY_LOG_ERROR:
        BOOST_LOG(error) << message;
        break;
    }
  }

  void tray_open_ui_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Opening UI from system tray"sv;
    launch_ui();
  }

  void
    tray_force_stop_cb(struct tray_menu *item) {
    BOOST_LOG(info) << "Force stop from system tray"sv;
    proc::proc.terminate(true);
  }

  void tray_restart_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Restarting from system tray"sv;

    proc::proc.terminate();
    platf::restart();
  }

  void tray_quit_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Quitting from system tray"sv;

    proc::proc.terminate();

  #ifdef _WIN32
    // If we're running in a service, return a special status to
    // tell it to terminate too, otherwise it will just respawn us.
    if (GetEnvironmentVariableW(platf::service_launch::launched_by_service_env_var, nullptr, 0) != 0) {
      lifetime::exit_sunshine(ERROR_SHUTDOWN_IN_PROGRESS, true);
      return;
    }
  #endif

    lifetime::exit_sunshine(0, true);
  }

  #if defined(__APPLE__) || defined(__MACH__)
  static void tray_open_at_login_cb(struct tray_menu *item);
  #endif

  // Tray menu
  static struct tray tray = {
    .icon = TRAY_ICON,
    .tooltip = PROJECT_NAME,
    .menu =
      (struct tray_menu[]) {
        // todo - use boost/locale to translate menu strings
        {.text = "Open Vibepollo", .cb = tray_open_ui_cb},
        {.text = "-"},
        // { .text = "-" },
        // { .text = "Donate",
        //   .submenu =
        //   (struct tray_menu[]) {
        //   { .text = "GitHub Sponsors", .cb = tray_donate_github_cb },
        //   { .text = "MEE6", .cb = tray_donate_mee6_cb },
        //   { .text = "Patreon", .cb = tray_donate_patreon_cb },
        //   { .text = "PayPal", .cb = tray_donate_paypal_cb },
        //   { .text = nullptr } } },
        // { .text = "-" },
        {.text = TRAY_MSG_NO_APP_RUNNING, .cb = tray_force_stop_cb},
        {.text = "Check for Update", .cb = [](tray_menu *) {
           BOOST_LOG(info) << "Manual update check requested from tray"sv;
           update::trigger_check(true);
         }},
  #if defined(__APPLE__) || defined(__MACH__)
        {.text = "Open at Login", .checkbox = 1, .cb = tray_open_at_login_cb},
  #endif

        {.text = "Restart", .cb = tray_restart_cb},
        {.text = "Quit", .cb = tray_quit_cb},
        {.text = nullptr}
      },
    #ifdef _WIN32
      // The tray library caches icons by path; pre-warm both tones so a theme
      // switch never hits a cold icon load on the tray thread.
      .iconPathCount = 8,
      .allIconPaths = {
        TRAY_ICON, TRAY_ICON_DARK, TRAY_ICON_LOCKED, TRAY_ICON_LOCKED_DARK,
        TRAY_ICON_PLAYING, TRAY_ICON_PLAYING_DARK, TRAY_ICON_PAUSING, TRAY_ICON_PAUSING_DARK,
      },
    #else
      .iconPathCount = 4,
      .allIconPaths = {TRAY_ICON, TRAY_ICON_LOCKED, TRAY_ICON_PLAYING, TRAY_ICON_PAUSING},
    #endif
  };

  #if defined(__APPLE__) || defined(__MACH__)
  static void tray_open_at_login_cb(struct tray_menu *item) {
    bool enable = !item->checked;
    BOOST_LOG(info) << (enable ? "Enabling"sv : "Disabling"sv) << " open at login from system tray"sv;
    platf::set_opens_at_login(enable);
    // Show what actually happened: the user may still need to approve it in System Settings.
    item->checked = platf::opens_at_login();
    tray_update(&tray);
  }
  #endif

#ifdef _WIN32
  // Windows tray icon theme adaptation.
  //
  // The shell displays notification-area icons exactly as stored and never
  // recolors them, so the white logo is barely visible against the light
  // Windows 11 taskbar. Read the system color mode from the registry -- the
  // same source the shell itself uses -- and swap in the dark-tone assets
  // when the taskbar is light.
  //
  // Live switching is event-driven through RegNotifyChangeKeyValue: the
  // kernel signals only when the key actually changed, so an idle tray does
  // no extra work. The non-blocking wait rides the loop's existing 50ms tick.
  static bool s_system_light_theme = false;
  static HKEY s_theme_reg_key = nullptr;
  static HANDLE s_theme_change_event = nullptr;

  static constexpr char k_theme_reg_key[] =
      "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

  /**
   * @brief Reads whether the shell (taskbar, start menu) uses the light color mode.
   * @return true for the light mode, false for the dark mode; Windows only writes
   *         the value after the user changed the setting once, and a missing
   *         value means the system UI defaults to dark.
   */
  static bool read_system_light_theme() {
    HKEY key = nullptr;
    if(RegOpenKeyExA(HKEY_CURRENT_USER, k_theme_reg_key, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
      return false;
    }

    auto close_key = util::fail_guard([key]() {
      RegCloseKey(key);
    });

    DWORD value = 0;
    DWORD type = 0;
    DWORD size = sizeof(value);
    if(RegQueryValueExA(key, "SystemUsesLightTheme", nullptr, &type, reinterpret_cast<BYTE*>(&value), &size) != ERROR_SUCCESS) {
      return false;
    }

    return value != 0;
  }

  /**
   * @brief Maps a base tray icon asset to its dark-tone variant when the taskbar is light.
   * @param base_path The light-tone asset path; unknown paths pass through unchanged.
   * @return The asset matching the current system color mode.
   */
  static const char *resolve_tray_icon(const char *base_path) {
    if(!s_system_light_theme) {
      return base_path;
    }

    if(strcmp(base_path, TRAY_ICON) == 0) {
      return TRAY_ICON_DARK;
    }
    if(strcmp(base_path, TRAY_ICON_LOCKED) == 0) {
      return TRAY_ICON_LOCKED_DARK;
    }
    if(strcmp(base_path, TRAY_ICON_PLAYING) == 0) {
      return TRAY_ICON_PLAYING_DARK;
    }
    if(strcmp(base_path, TRAY_ICON_PAUSING) == 0) {
      return TRAY_ICON_PAUSING_DARK;
    }

    return base_path;
  }

  /**
   * @brief Maps a possibly dark-tone icon path back to its base state asset.
   * @param path The currently applied icon path.
   * @return The base asset for the same state, so a theme switch keeps the state.
   */
  static const char *light_variant_of(const char *path) {
    if(strcmp(path, TRAY_ICON_DARK) == 0) {
      return TRAY_ICON;
    }
    if(strcmp(path, TRAY_ICON_LOCKED_DARK) == 0) {
      return TRAY_ICON_LOCKED;
    }
    if(strcmp(path, TRAY_ICON_PLAYING_DARK) == 0) {
      return TRAY_ICON_PLAYING;
    }
    if(strcmp(path, TRAY_ICON_PAUSING_DARK) == 0) {
      return TRAY_ICON_PAUSING;
    }

    return path;
  }

  static void arm_theme_watch() {
    if(s_theme_reg_key == nullptr || s_theme_change_event == nullptr) {
      return;
    }

    if(RegNotifyChangeKeyValue(s_theme_reg_key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, s_theme_change_event, TRUE) != ERROR_SUCCESS) {
      BOOST_LOG(warning) << "Failed to arm the tray icon theme watch"sv;
    }
  }

  static void cleanup_theme_watch() {
    if(s_theme_change_event != nullptr) {
      CloseHandle(s_theme_change_event);
      s_theme_change_event = nullptr;
    }

    if(s_theme_reg_key != nullptr) {
      RegCloseKey(s_theme_reg_key);
      s_theme_reg_key = nullptr;
    }
  }

  static void init_theme_watch() {
    // Defensive: a re-initialized tray must never leak the previous watch.
    cleanup_theme_watch();

    if(RegOpenKeyExA(HKEY_CURRENT_USER, k_theme_reg_key, 0, KEY_NOTIFY | KEY_QUERY_VALUE, &s_theme_reg_key) != ERROR_SUCCESS) {
      s_theme_reg_key = nullptr;
      BOOST_LOG(warning) << "Tray icon theme watch unavailable; the icon keeps its startup tone"sv;
      return;
    }

    s_theme_change_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if(s_theme_change_event == nullptr) {
      RegCloseKey(s_theme_reg_key);
      s_theme_reg_key = nullptr;
      BOOST_LOG(warning) << "Tray icon theme watch: failed to create the change event"sv;
      return;
    }

    arm_theme_watch();
  }

  /**
   * @brief Applies a pending system color mode change, if the kernel signaled one.
   *
   * Returns immediately when no change is pending; the event is only set when
   * the registry key changed, so this costs nothing while the theme is stable.
   */
  static void handle_theme_change_if_any() {
    if(s_theme_change_event == nullptr) {
      return;
    }

    if(WaitForSingleObject(s_theme_change_event, 0) != WAIT_OBJECT_0) {
      return;
    }

    ResetEvent(s_theme_change_event);

    const bool light_theme = read_system_light_theme();
    if(light_theme != s_system_light_theme) {
      s_system_light_theme = light_theme;
      if(tray.icon != nullptr) {
        tray.icon = resolve_tray_icon(light_variant_of(tray.icon));
        tray_update(&tray);
      }

      if(light_theme) {
        BOOST_LOG(info) << "Switched the tray icon to the dark tone (light taskbar)"sv;
      } else {
        BOOST_LOG(info) << "Switched the tray icon to the light tone (dark taskbar)"sv;
      }
    }

    arm_theme_watch();
  }
#else
  /**
   * @brief Identity mapping: only Windows adapts tray icons to the system color mode.
   */
  static const char *resolve_tray_icon(const char *path) {
    return path;
  }
#endif

#ifdef _WIN32
  static void clear_pending_quit_messages() {
    MSG msg {};
    while (PeekMessageA(&msg, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
  }

  static void run_pending_tray_actions() {
    std::queue<std::function<void()>> pending_actions;
    {
      std::lock_guard lock(tray_action_mutex);
      pending_actions.swap(tray_actions);
    }

    while (!pending_actions.empty()) {
      auto action = std::move(pending_actions.front());
      pending_actions.pop();
      action();
    }
  }
#endif

  template<typename Fn>
  static void run_on_tray_thread(Fn &&fn) {
    if (!tray_initialized.load()) {
      return;
    }

#ifdef _WIN32
    {
      std::lock_guard lock(tray_action_mutex);
      if (!tray_initialized.load() || tray_worker.stop_requested()) {
        return;
      }
      tray_actions.emplace(std::forward<Fn>(fn));
    }
    tray_action_cv.notify_one();
#else
    fn();
#endif
  }

  static int init_tray() {
  #ifdef _WIN32
    // Pick the icon tone that matches the current system color mode before
    // the shell registers the icon.
    s_system_light_theme = read_system_light_theme();
    tray.icon = resolve_tray_icon(TRAY_ICON);

    // If we're running as SYSTEM, Explorer.exe will not have permission to open our thread handle
    // to monitor for thread termination. If Explorer fails to open our thread, our tray icon
    // will persist forever if we terminate unexpectedly. To avoid this, we will modify our thread
    // DACL to add an ACE that allows SYNCHRONIZE access to Everyone.
    {
      PACL old_dacl;
      PSECURITY_DESCRIPTOR sd;
      auto error = GetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old_dacl, nullptr, &sd);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "GetSecurityInfo() failed: "sv << error;
        return 1;
      }

      auto free_sd = util::fail_guard([sd]() {
        LocalFree(sd);
      });

      SID_IDENTIFIER_AUTHORITY sid_authority = SECURITY_WORLD_SID_AUTHORITY;
      PSID world_sid;
      if (!AllocateAndInitializeSid(&sid_authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &world_sid)) {
        error = GetLastError();
        BOOST_LOG(warning) << "AllocateAndInitializeSid() failed: "sv << error;
        return 1;
      }

      auto free_sid = util::fail_guard([world_sid]() {
        FreeSid(world_sid);
      });

      EXPLICIT_ACCESS ea {};
      ea.grfAccessPermissions = SYNCHRONIZE;
      ea.grfAccessMode = GRANT_ACCESS;
      ea.grfInheritance = NO_INHERITANCE;
      ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
      ea.Trustee.ptstrName = (LPSTR) world_sid;

      PACL new_dacl;
      error = SetEntriesInAcl(1, &ea, old_dacl, &new_dacl);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetEntriesInAcl() failed: "sv << error;
        return 1;
      }

      auto free_new_dacl = util::fail_guard([new_dacl]() {
        LocalFree(new_dacl);
      });

      error = SetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl, nullptr);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetSecurityInfo() failed: "sv << error;
        return 1;
      }
    }

    // Wait for the shell to be initialized before registering the tray icon.
    // This ensures the tray icon works reliably after a logoff/logon cycle.
    while (!tray_worker.stop_requested() && GetShellWindow() == nullptr) {
      if (tray_worker.wait_for_stop(1s)) {
        return 1;
      }
    }

    auto wait_for_default_desktop = []() {
      constexpr int attempts = 60;
      for (int attempt = 0; attempt < attempts; ++attempt) {
        if (tray_worker.stop_requested()) {
          return false;
        }
        HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
        if (desktop != nullptr) {
          auto close_desktop = util::fail_guard([desktop]() {
            CloseDesktop(desktop);
          });

          WCHAR desktop_name[256] = {};
          DWORD required_length = 0;
          if (GetUserObjectInformationW(desktop, UOI_NAME, desktop_name, sizeof(desktop_name), &required_length)) {
            if (_wcsicmp(desktop_name, L"Default") == 0) {
              return true;
            }
          }
        }

        if (tray_worker.wait_for_stop(1s)) {
          return false;
        }
      }

      return false;
    };

    const bool desktop_ready = wait_for_default_desktop();
    if (tray_worker.stop_requested()) {
      return 1;
    }
    if (!desktop_ready) {
      BOOST_LOG(warning) << "Timed out waiting for interactive desktop; system tray may not appear"sv;
    } else {
      BOOST_LOG(debug) << "Interactive desktop ready for tray initialization"sv;
    }
  #endif

    int attempt = 0;
    int tray_init_result = -1;
    while (tray_init_result < 0 && attempt < 30) {
#ifdef _WIN32
      if (tray_worker.stop_requested()) {
        return 1;
      }
#endif
      tray_init_result = tray_init(&tray);
      if (tray_init_result >= 0) {
        break;
      }
#ifdef _WIN32
      clear_pending_quit_messages();
#endif
      BOOST_LOG(warning) << "Failed to create system tray (attempt "sv << attempt + 1 << ')';
#ifdef _WIN32
      if (tray_worker.wait_for_stop(2s)) {
        return 1;
      }
#else
      std::this_thread::sleep_for(2s);
#endif
      ++attempt;
    }

    if (tray_init_result < 0) {
      BOOST_LOG(warning) << "Failed to create system tray after retries"sv;
      return 1;
    }

    BOOST_LOG(info) << "System tray created"sv;
    tray_initialized = true;
  #ifdef _WIN32
    init_theme_watch();
  #endif
    return 0;
  }

  int system_tray() {
    if (init_tray() != 0) {
      return 1;
    }

#ifdef _WIN32
    while (!tray_worker.stop_requested()) {
      run_pending_tray_actions();
      if (tray_loop(0) < 0) {
        break;
      }

      bool idle = false;
      {
        std::unique_lock lock(tray_action_mutex);
        idle = !tray_action_cv.wait_for(lock, 50ms, []() {
          return tray_worker.stop_requested() || !tray_actions.empty();
        });
      }

      if (idle) {
        // Kernel-signaled theme changes only -- no polling, no extra wakeups.
        handle_theme_change_if_any();
      }
    }

    tray_exit();
    clear_pending_quit_messages();
    cleanup_theme_watch();
#else
    while (tray_loop(1) == 0) {
      BOOST_LOG(debug) << "System tray loop"sv;
    }

    tray_exit();
#endif

    tray_initialized = false;
    return 0;
  }

  void run_tray() {
  #if defined(__APPLE__) || defined(__MACH__)
    // The user can also change this in System Settings while Vibepollo isn't running.
    for (auto *item = tray.menu; item->text != nullptr; ++item) {
      if (item->cb == tray_open_at_login_cb) {
        item->checked = platf::opens_at_login();
      }
    }

    // AppKit only runs the menu bar on the main thread, which is where main() calls this from.
    // main() then runs the AppKit event loop there once startup is done.
    // No retries: unlike Windows' shell, a status item that fails once won't recover.
    tray_set_log_callback(&tray_log_bridge);
    if (tray_init(&tray) < 0) {
      BOOST_LOG(warning) << "Failed to create the menu bar icon"sv;
      return;
    }
    BOOST_LOG(info) << "System tray created"sv;
    tray_initialized = true;
  #else  // Windows, Linux
#ifdef _WIN32
    tray_worker.start([]() {
      tray_set_log_callback(&tray_log_bridge);
      system_tray();
    });
#else
    if (tray_thread.joinable()) {
      return;
    }
    tray_set_log_callback(&tray_log_bridge);
    tray_thread = std::thread(system_tray);
#endif
  #endif
  }

  int end_tray() {
    tray_initialized = false;
#ifdef _WIN32
    tray_worker.stop();
    tray_action_cv.notify_all();
#elif defined(__APPLE__) || defined(__MACH__)
    // No tray thread on macOS: this wakes the main thread's event loop, and is safe from any thread.
    tray_exit();
#else
    if (tray_thread.joinable()) {
      tray_exit();
    }
    if (tray_thread.joinable()) {
      // end_tray() can run on the tray thread itself: a tray menu action
      // Keep self-join protection for any tray-thread caller. Joining our own
      // thread throws std::system_error(resource_deadlock_would_occur); detach
      // in that case and let the tray loop unwind after the callback returns.
      // The main-thread shutdown path still joins.
      if (tray_thread.get_id() == std::this_thread::get_id()) {
        tray_thread.detach();
      } else {
        tray_thread.join();
      }
    }
#endif
#ifdef _WIN32
    std::lock_guard lock(tray_action_mutex);
    std::queue<std::function<void()>> empty;
    tray_actions.swap(empty);
#endif
    return 0;
  }

  // Persistent storage for tooltip/notification strings to avoid dangling pointers
  static std::string s_tooltip;
  static std::string s_notification_text;
  static std::string s_last_playing_app;

  void update_tray_playing(std::string app_name) {
    run_on_tray_thread([app_name = std::move(app_name)]() mutable {
      if (!app_name.empty() && app_name == s_last_playing_app && tray.icon && std::strcmp(tray.icon, resolve_tray_icon(TRAY_ICON_PLAYING)) == 0) {
        return;
      }

      tray.notification_title = nullptr;
      tray.notification_text = nullptr;
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON_PLAYING);

      char msg[256];
      static char force_close_msg[256];
      snprintf(msg, std::size(msg), "%s launched.", app_name.c_str());
      snprintf(force_close_msg, std::size(force_close_msg), "Force close [%s]", app_name.c_str());
  #ifdef _WIN32
      auto msg_acp = utf8ToAcp(msg);
      auto force_msg_acp = utf8ToAcp(force_close_msg);
      strncpy(msg, msg_acp.c_str(), std::size(msg) - 1);
      msg[std::size(msg) - 1] = '\0';
      strncpy(force_close_msg, force_msg_acp.c_str(), std::size(force_close_msg) - 1);
      force_close_msg[std::size(force_close_msg) - 1] = '\0';
  #endif
      s_notification_text = msg;
      s_tooltip = "Streaming started for " + app_name;
      tray.notification_title = "App launched";
      tray.notification_text = s_notification_text.c_str();
      tray.notification_icon = resolve_tray_icon(TRAY_ICON_PLAYING);
      tray.tooltip = s_tooltip.c_str();
      tray.menu[2].text = force_close_msg;
      s_last_playing_app = std::move(app_name);
      tray_update(&tray);
    });
  }

  void update_tray_pausing(std::string app_name) {
    run_on_tray_thread([app_name = std::move(app_name)]() {
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.notification_text = nullptr;
      tray.notification_title = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON_PAUSING);

      char msg[256];
      snprintf(msg, std::size(msg), "Streaming paused for %s", app_name.c_str());
  #ifdef _WIN32
      auto msg_acp = utf8ToAcp(msg);
      strncpy(msg, msg_acp.c_str(), std::size(msg) - 1);
      msg[std::size(msg) - 1] = '\0';
  #endif
      s_notification_text = msg;
      tray.notification_title = "Stream Paused";
      tray.notification_text = s_notification_text.c_str();
      tray.notification_icon = resolve_tray_icon(TRAY_ICON_PAUSING);
      tray.tooltip = s_notification_text.c_str();
      tray_update(&tray);
    });
  }

  void update_tray_stopped(std::string app_name) {
    run_on_tray_thread([app_name = std::move(app_name)]() {
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.notification_text = nullptr;
      tray.notification_title = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON);

      char msg[256];
      snprintf(msg, std::size(msg), "Streaming stopped for %s", app_name.c_str());
  #ifdef _WIN32
      auto msg_acp = utf8ToAcp(msg);
      strncpy(msg, msg_acp.c_str(), std::size(msg) - 1);
      msg[std::size(msg) - 1] = '\0';
  #endif
      s_notification_text = msg;
      tray.notification_icon = resolve_tray_icon(TRAY_ICON);
      tray.notification_title = "Application Stopped";
      tray.notification_text = s_notification_text.c_str();
      tray.tooltip = PROJECT_NAME;
      tray.menu[2].text = TRAY_MSG_NO_APP_RUNNING;
      s_last_playing_app.clear();
      tray_update(&tray);
    });
  }

  void
    update_tray_launch_error(std::string app_name, int exit_code) {
    run_on_tray_thread([app_name = std::move(app_name), exit_code]() {
      tray.notification_title = nullptr;
      tray.notification_text = nullptr;
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON);

      char msg[256];
      snprintf(msg, std::size(msg), "Application %s exited too fast with code %d. Click here to terminate the stream.", app_name.c_str(), exit_code);
  #ifdef _WIN32
      auto msg_acp = utf8ToAcp(msg);
      strncpy(msg, msg_acp.c_str(), std::size(msg) - 1);
      msg[std::size(msg) - 1] = '\0';
  #endif
      s_notification_text = msg;
      tray.notification_icon = resolve_tray_icon(TRAY_ICON);
      tray.notification_title = "Launch Error";
      tray.notification_text = s_notification_text.c_str();
      tray.notification_cb = []() {
        BOOST_LOG(info) << "Force stop from notification"sv;
        proc::proc.terminate();
      };
      tray.tooltip = PROJECT_NAME;
      s_last_playing_app.clear();
      tray_update(&tray);
    });
  }

  void update_tray_require_pin() {
    run_on_tray_thread([]() {
      tray.notification_title = nullptr;
      tray.notification_text = nullptr;
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON);

      tray.notification_title = "Incoming Pairing Request";
      tray.notification_text = "Click here to complete the pairing process";
      tray.notification_icon = resolve_tray_icon(TRAY_ICON_LOCKED);
      tray.tooltip = PROJECT_NAME;
      tray.notification_cb = []() {
        launch_ui("/clients");
      };
      tray_update(&tray);
    });
  }

  void
    update_tray_paired(std::string device_name) {
    run_on_tray_thread([device_name = std::move(device_name)]() {
      tray.notification_title = nullptr;
      tray.notification_text = nullptr;
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;

      char msg[256];
      snprintf(msg, std::size(msg), "Device %s paired Succesfully. Please make sure you have access to the device.", device_name.c_str());
  #ifdef _WIN32
      auto msg_acp = utf8ToAcp(msg);
      strncpy(msg, msg_acp.c_str(), std::size(msg) - 1);
      msg[std::size(msg) - 1] = '\0';
  #endif
      tray.notification_title = "Device Paired Succesfully";
      static std::string s_paired_text;
      s_paired_text = msg;
      tray.notification_text = s_paired_text.c_str();
      tray.notification_icon = resolve_tray_icon(TRAY_ICON);
      tray.tooltip = PROJECT_NAME;
      tray_update(&tray);
    });
  }

  void
    update_tray_client_connected(std::string client_name) {
    run_on_tray_thread([client_name = std::move(client_name)]() {
      tray.notification_title = nullptr;
      tray.notification_text = nullptr;
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON);

      char msg[256];
      snprintf(msg, std::size(msg), "%s has connected to the session.", client_name.c_str());
  #ifdef _WIN32
      auto msg_acp = utf8ToAcp(msg);
      strncpy(msg, msg_acp.c_str(), std::size(msg) - 1);
      msg[std::size(msg) - 1] = '\0';
  #endif
      tray.notification_title = "Client Connected";
      static std::string s_client_text;
      s_client_text = msg;
      tray.notification_text = s_client_text.c_str();
      tray.notification_icon = resolve_tray_icon(TRAY_ICON);
      tray.tooltip = PROJECT_NAME;
      tray_update(&tray);
    });
  }

  void update_tray_vigem_missing() {
    run_on_tray_thread([]() {
      tray.notification_title = nullptr;
      tray.notification_text = nullptr;
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON);

      tray.notification_title = "Gamepad Input Unavailable";
      tray.notification_text = "ViGEm is not installed. Click for setup info";
      tray.notification_icon = resolve_tray_icon(TRAY_ICON);
      tray.tooltip = PROJECT_NAME;
      tray.notification_cb = []() {
        launch_ui("/");
      };
      tray_update(&tray);
    });
  }

  // Threading functions available on all platforms
#ifndef _WIN32
  static void tray_thread_worker() {
    BOOST_LOG(info) << "System tray thread started"sv;

    // Initialize the tray in this thread
    if (init_tray() != 0) {
      BOOST_LOG(error) << "Failed to initialize tray in thread"sv;
      tray_thread_running = false;
      return;
    }

    tray_thread_running = true;

    // Run the event loop
    while (!tray_thread_should_exit) {
      tray_loop(1);
    }

    // Cleanup
    tray_exit();
    tray_initialized = false;
    tray_thread_running = false;
    BOOST_LOG(info) << "System tray thread ended"sv;
  }
#endif

  int init_tray_threaded() {
#ifdef _WIN32
    bool started = false;
    try {
      started = tray_worker.start([]() {
        tray_set_log_callback(&tray_log_bridge);
        // Only the worker that owns startup may change the live tray menu.
        static const std::string title = utf8ToAcp("Open Apollo (" + config::nvhttp.sunshine_name + ":" + std::to_string(net::map_port(confighttp::PORT_HTTPS)) + ")");
        tray.menu[0].text = title.c_str();
        if (config::sunshine.hide_tray_controls) {
          tray.menu[1].text = nullptr;
        }
        system_tray();
      });
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Failed to create tray thread: " << e.what();
      return 1;
    }
    if (!started) {
      return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!tray_initialized.load() && !tray_worker.stop_requested()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        BOOST_LOG(error) << "Tray thread initialization timeout"sv;
        end_tray();
        return 1;
      }
      tray_worker.wait_for_stop(10ms);
    }
    return tray_initialized.load() ? 0 : 1;
  #else
    if (tray_thread_running) {
      BOOST_LOG(warning) << "Tray thread is already running"sv;
      return 1;
    }

    static const std::string title_str = "Open Apollo (" + config::nvhttp.sunshine_name + ":" + std::to_string(net::map_port(confighttp::PORT_HTTPS)) + ")";
    tray.menu[0].text = title_str.c_str();

    if (config::sunshine.hide_tray_controls) {
      tray.menu[1].text = nullptr;
    }

    tray_thread_should_exit = false;

    try {
      tray_thread = std::thread(tray_thread_worker);

      // Wait for the thread to start and initialize
      const auto start_time = std::chrono::steady_clock::now();
      while (!tray_thread_running && !tray_thread_should_exit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        // Timeout after 10 seconds
        if (std::chrono::steady_clock::now() - start_time > std::chrono::seconds(10)) {
          BOOST_LOG(error) << "Tray thread initialization timeout"sv;
          tray_thread_should_exit = true;
          if (tray_thread.joinable()) {
            tray_thread.join();
          }
          return 1;
        }
      }

      if (!tray_thread_running) {
        BOOST_LOG(error) << "Tray thread failed to start"sv;
        if (tray_thread.joinable()) {
          tray_thread.join();
        }
        return 1;
      }

      BOOST_LOG(info) << "System tray thread initialized successfully"sv;
      return 0;
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Failed to create tray thread: " << e.what();
      return 1;
    }
  #endif
  }

  int end_tray_threaded() {
#ifdef _WIN32
    return end_tray();
#else
    if (!tray_thread_running) {
      return 0;
    }

    BOOST_LOG(info) << "Stopping system tray thread"sv;
    tray_thread_should_exit = true;

    if (tray_thread.joinable()) {
      tray_thread.join();
    }

    return 0;
#endif
  }

  void tray_notify(const char *title, const char *text, void (*cb)()) {
    std::string title_copy = title ? std::string {title} : std::string {};
    std::string text_copy = text ? std::string {text} : std::string {};

    run_on_tray_thread([title_copy = std::move(title_copy), text_copy = std::move(text_copy), cb]() {
      tray.notification_title = nullptr;
      tray.notification_text = nullptr;
      tray.notification_cb = nullptr;
      tray.notification_icon = nullptr;
      tray.icon = resolve_tray_icon(TRAY_ICON);
      tray_update(&tray);

      static std::string s_notify_title;
      s_notify_title = title_copy;
      s_notification_text = text_copy;

      tray.icon = resolve_tray_icon(TRAY_ICON);
      tray.notification_title = s_notify_title.empty() ? nullptr : s_notify_title.c_str();
      tray.notification_text = s_notification_text.c_str();
      tray.notification_icon = resolve_tray_icon(TRAY_ICON);
      tray.tooltip = PROJECT_NAME;
      tray.notification_cb = cb;
      tray_update(&tray);
    });
  }

}  // namespace system_tray

#endif