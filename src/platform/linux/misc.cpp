/**
 * @file src/platform/linux/misc.cpp
 * @brief Miscellaneous definitions for Linux.
 */

// Required for in6_pktinfo with glibc headers
#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif

// standard includes
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

// platform includes
#include <arpa/inet.h>
#include <dlfcn.h>
#include <gio/gio.h>  // For RTKit
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <pwd.h>
#include <sys/resource.h>  // For setpriority
#include <sys/socket.h>

#if !defined(__FreeBSD__)
  #include <sys/capability.h>
  #include <sys/prctl.h>
#endif
#ifdef __FreeBSD__
  #include <net/if_dl.h>  // For sockaddr_dl, LLADDR, and AF_LINK
  #include <sys/syscall.h>  // For syscall: SYS_thr_self
  #include <sys/thr.h>  // For thr_self
#endif

// lib includes
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <boost/asio/system_executor.hpp>
#include <boost/program_options/parsers.hpp>
#include <fcntl.h>
#include <unistd.h>

#ifdef SUNSHINE_BUILD_DRM
  #include <dirent.h>
  #include <xf86drm.h>
  #include <xf86drmMode.h>
#endif

// local includes
#include "graphics.h"
#include "misc.h"
#include "render_device.h"
#include "src/platform/common_services.h"
#include "src/boost_process_shim.h"
#include "src/config.h"
#include "capture_target.h"
#include "src/entry_handler.h"
#include "src/logging.h"
#ifdef SUNSHINE_BUILD_DRM
  #include "kmsgrab.h"
#endif
#include "src/platform/common.h"
#include "src/video.h"
#include "packaging/linux/vibepollo-session-stream-environment.h"
#ifdef __linux__
  #include "src/platform/linux/display_backend.h"
  #include "src/platform/linux/display_restore_capture.h"
  #include "src/platform/linux/private_display.h"
  #include "src/platform/linux/private_display_capture_policy.h"
  #include "src/platform/linux/process_group.h"
  #include "src/platform/linux/scoped_capability.h"
  #include "src/steam_integration.h"
  #include "src/lutris_integration.h"
#endif
#include "vaapi.h"
#ifdef SUNSHINE_BUILD_STEAMOS
  #include "private_vaapi_environment.h"
#endif
#ifdef SUNSHINE_BUILD_GAMESCOPE
  #include "capture_fallback.h"
  #include "gamescope_session.h"
  #include "gamescopegrab.h"
#endif

#ifdef __linux__
  #include <linux/rtnetlink.h>
#endif

#ifdef __GNUC__
  #define SUNSHINE_GNUC_EXTENSION __extension__
#else
  #define SUNSHINE_GNUC_EXTENSION
#endif

#ifndef SOL_IP
  #define SOL_IP IPPROTO_IP
#endif
#ifndef SOL_IPV6
  #define SOL_IPV6 IPPROTO_IPV6
#endif
#ifndef SOL_UDP
  #define SOL_UDP IPPROTO_UDP
#endif

using namespace std::literals;
namespace fs = std::filesystem;
namespace bp = boost_process_shim;
namespace v2 = boost::process::v2;

window_system_e window_system;

namespace dyn {
  void *handle(const std::vector<const char *> &libs) {
    void *handle;

    for (auto lib : libs) {
      handle = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
      if (handle) {
        return handle;
      }
    }

    std::stringstream ss;
    ss << "Couldn't find any of the following libraries: ["sv << libs.front();
    std::for_each(std::begin(libs) + 1, std::end(libs), [&](auto lib) {
      ss << ", "sv << lib;
    });

    ss << ']';

    BOOST_LOG(error) << ss.str();

    return nullptr;
  }

  int load(void *handle, const std::vector<std::tuple<apiproc *, const char *>> &funcs, bool strict) {
    int err = 0;
    for (auto &func : funcs) {
      TUPLE_2D_REF(fn, name, func);

      *fn = SUNSHINE_GNUC_EXTENSION(apiproc) dlsym(handle, name);

      if (!*fn && strict) {
        BOOST_LOG(error) << "Couldn't find function: "sv << name;

        err = -1;
      }
    }

    return err;
  }
}  // namespace dyn

namespace platf {
  using ifaddr_t = util::safe_ptr<ifaddrs, freeifaddrs>;

  ifaddr_t get_ifaddrs() {
    ifaddrs *p {nullptr};

    getifaddrs(&p);

    return ifaddr_t {p};
  }

  /**
   * @brief Performs migration if necessary, then returns the appdata directory.
   * @details This is used for the log directory, so it cannot invoke Boost logging!
   * @return The path of the appdata directory that should be used.
   */
  fs::path appdata() {
    static std::once_flag migration_flag;
    static fs::path config_path;

    // Ensure migration is only attempted once
    std::call_once(migration_flag, []() {
      bool found = false;
      bool migrate_config = true;
      const char *dir;
      const char *homedir;
      const char *migrate_envvar;

      // Get the home directory
      if ((homedir = getenv("HOME")) == nullptr || strlen(homedir) == 0) {
        // If HOME is empty or not set, use the current user's home directory
        homedir = getpwuid(geteuid())->pw_dir;
      }

      // May be set if running under a systemd service with the ConfigurationDirectory= option set.
      if ((dir = getenv("CONFIGURATION_DIRECTORY")) != nullptr && strlen(dir) > 0) {
        found = true;
        config_path = fs::path(dir) / "vibepollo"sv;
      }
      // Otherwise, follow the XDG base directory specification:
      // https://specifications.freedesktop.org/basedir-spec/basedir-spec-latest.html
      if (!found && (dir = getenv("XDG_CONFIG_HOME")) != nullptr && strlen(dir) > 0) {
        found = true;
        config_path = fs::path(dir) / "vibepollo"sv;
      }
      // As a last resort, use the home directory
      if (!found) {
        migrate_config = false;
        config_path = fs::path(homedir) / ".config/vibepollo"sv;
      }

      // migrate from the old config location if necessary
      migrate_envvar = getenv("VIBEPOLLO_MIGRATE_CONFIG");
      if (migrate_config && found && migrate_envvar && strcmp(migrate_envvar, "1") == 0) {
        std::error_code ec;
        fs::path old_config_path = fs::path(homedir) / ".config/vibepollo"sv;
        if (old_config_path != config_path && fs::exists(old_config_path, ec)) {
          if (!fs::exists(config_path, ec)) {
            std::cout << "Migrating config from "sv << old_config_path << " to "sv << config_path << std::endl;
            if (!ec) {
              // Create the new directory tree if it doesn't already exist
              fs::create_directories(config_path, ec);
            }
            if (!ec) {
              // Copy the old directory into the new location
              // NB: We use a copy instead of a move so that cross-volume migrations work
              fs::copy(old_config_path, config_path, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
            }
            if (!ec) {
              // If the copy was successful, delete the original directory
              fs::remove_all(old_config_path, ec);
              if (ec) {
                std::cerr << "Failed to clean up old config directory: " << ec.message() << std::endl;

                // This is not fatal. Next time we start, we'll warn the user to delete the old one.
                ec.clear();
              }
            }
            if (ec) {
              std::cerr << "Migration failed: " << ec.message() << std::endl;
              config_path = old_config_path;
            }
          } else {
            // We cannot use Boost logging because it hasn't been initialized yet!
            std::cerr << "Config exists in both "sv << old_config_path << " and "sv << config_path << ". Using "sv << config_path << " for config" << std::endl;
            std::cerr << "It is recommended to remove "sv << old_config_path << std::endl;
          }
        }
      }
    });

    return config_path;
  }

  std::string from_sockaddr(const sockaddr *const ip_addr) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
    }

    return std::string {data};
  }

  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const ip_addr) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    std::uint16_t port = 0;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
      port = ((sockaddr_in6 *) ip_addr)->sin6_port;
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
      port = ((sockaddr_in *) ip_addr)->sin_port;
    }

    return {port, std::string {data}};
  }

  std::string get_mac_address(const std::string_view &address) {
    auto ifaddrs = get_ifaddrs();

#ifdef __FreeBSD__
    // On FreeBSD, we need to find the interface name first, then look for its AF_LINK entry
    std::string interface_name;
    for (auto pos = ifaddrs.get(); pos != nullptr; pos = pos->ifa_next) {
      if (pos->ifa_addr && address == from_sockaddr(pos->ifa_addr)) {
        interface_name = pos->ifa_name;
        break;
      }
    }

    if (!interface_name.empty()) {
      // Find the AF_LINK entry for this interface to get MAC address
      for (auto pos = ifaddrs.get(); pos != nullptr; pos = pos->ifa_next) {
        if (pos->ifa_addr && pos->ifa_addr->sa_family == AF_LINK && interface_name == pos->ifa_name) {
          auto sdl = (struct sockaddr_dl *) pos->ifa_addr;
          auto mac = (unsigned char *) LLADDR(sdl);

          // Format MAC address as XX:XX:XX:XX:XX:XX
          std::ostringstream mac_stream;
          mac_stream << std::hex << std::setfill('0');
          for (int i = 0; i < sdl->sdl_alen; i++) {
            if (i > 0) {
              mac_stream << ':';
            }
            mac_stream << std::setw(2) << (int) mac[i];
          }
          return mac_stream.str();
        }
      }
    }
#else
    // On Linux, read MAC address from sysfs
    for (auto pos = ifaddrs.get(); pos != nullptr; pos = pos->ifa_next) {
      if (pos->ifa_addr && address == from_sockaddr(pos->ifa_addr)) {
        std::ifstream mac_file("/sys/class/net/"s + pos->ifa_name + "/address");
        if (mac_file.good()) {
          std::string mac_address;
          std::getline(mac_file, mac_address);
          return mac_address;
        }
      }
    }
#endif

    BOOST_LOG(warning) << "Unable to find MAC address for "sv << address;
    return "00:00:00:00:00:00"s;
  }

  std::string get_local_ip_for_gateway() {
#ifdef __linux__
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (fd < 0) {
      BOOST_LOG(warning) << "Socket creation failed: " << strerror(errno);
      return "";
    }

    char buffer[8192];
    struct nlmsghdr *nlMsg = (struct nlmsghdr *) buffer;
    struct rtmsg *rtMsg = (struct rtmsg *) NLMSG_DATA(nlMsg);
    struct rtattr *rtAttr;
    int len = 0;

    memset(nlMsg, 0, sizeof(struct nlmsghdr));
    nlMsg->nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
    nlMsg->nlmsg_type = RTM_GETROUTE;
    nlMsg->nlmsg_flags = NLM_F_DUMP | NLM_F_REQUEST;
    nlMsg->nlmsg_seq = 1;
    nlMsg->nlmsg_pid = getpid();

    if (send(fd, nlMsg, nlMsg->nlmsg_len, 0) < 0) {
      BOOST_LOG(warning) << "Send message failed: " << strerror(errno);
      close(fd);
      return "";
    }

    std::string local_ip;
    bool found = false;

    while ((len = recv(fd, nlMsg, sizeof(buffer), 0)) > 0) {
      for (; NLMSG_OK(nlMsg, len); nlMsg = NLMSG_NEXT(nlMsg, len)) {
        if (nlMsg->nlmsg_type == NLMSG_DONE) {
          found = true;
          break;
        }

        rtMsg = (struct rtmsg *) NLMSG_DATA(nlMsg);
        if (rtMsg->rtm_family != AF_INET || rtMsg->rtm_table != RT_TABLE_MAIN) {
          continue;
        }

        rtAttr = (struct rtattr *) RTM_RTA(rtMsg);
        int rtLen = RTM_PAYLOAD(nlMsg);

        in_addr gateway;
        in_addr local;
        memset(&gateway, 0, sizeof(gateway));
        memset(&local, 0, sizeof(local));

        for (; RTA_OK(rtAttr, rtLen); rtAttr = RTA_NEXT(rtAttr, rtLen)) {
          switch (rtAttr->rta_type) {
            case RTA_GATEWAY:
              gateway.s_addr = *reinterpret_cast<uint32_t *>(RTA_DATA(rtAttr));
              break;
            case RTA_PREFSRC:
              local.s_addr = *reinterpret_cast<uint32_t *>(RTA_DATA(rtAttr));
              break;
            default:
              break;
          }
        }

        if (gateway.s_addr != 0 && local.s_addr != 0) {
          local_ip = inet_ntoa(local);
          found = true;
          break;
        }
      }

      if (found) {
        break;
      }
    }

    close(fd);

    if (local_ip.empty()) {
      BOOST_LOG(warning) << "No associated IP address found for the default gateway";
    }

    return local_ip;
#else
    return "";
#endif
  }

  bp::child run_command(bool elevated, bool interactive, const std::string &cmd, boost::filesystem::path &working_dir, const bp::environment &env, FILE *file, std::error_code &ec, bp::group *group) {
    (void) interactive;
    ec.clear();

    std::vector<std::string> args;
    v2::filesystem::path exe_path;
    const bool session_command = std::getenv("VIBEPOLLO_MACHINE_HOST") != nullptr;
    if (session_command) {
      if (cmd.empty()) {
        ec = std::make_error_code(std::errc::invalid_argument);
        return bp::child();
      }
      exe_path = v2::filesystem::path("/usr/libexec/vibeshine/vibepollo-session-exec");
      const auto environment_value = [&env](std::string_view name) {
        const auto it = std::find_if(env.cbegin(), env.cend(), [name](const auto &entry) {
          return entry.get_name() == name;
        });
        return it == env.cend() ? std::string {} : it->to_string();
      };
      const bool wayland_hdr_compatibility =
        environment_value("SUNSHINE_CLIENT_HDR") == "true" &&
        environment_value("ENABLE_HDR_WSI") == "1";
      // The broker resolves an empty directory from the command's executable.
      const std::string directory = working_dir.is_absolute() ? working_dir.string() : std::string {};
      if (elevated) {
        // "Run elevated" runs the exact command as root through the
        // system manager, like sudo. Everything else runs as the desktop user.
        args = {"app-elevated", directory, cmd};
      } else if (const auto semantic_steam = platf::steam::session_launch_arguments(cmd)) {
        // Direct Steam launch is deliberately semantic: the capability-free
        // client sends only validated policy values, and the broker resolves
        // all user-owned metadata after entering the selected desktop UID.
        args = *semantic_steam;
      } else if (const auto semantic_lutris = platf::lutris::session_launch_arguments(cmd, wayland_hdr_compatibility)) {
        // Managed Lutris launches carry only a numeric ID. The broker builds
        // the URI after entering the desktop identity.
        args = *semantic_lutris;
      } else {
        args = {wayland_hdr_compatibility ? "app-wayland-hdr" : "app", directory, cmd};
        // The broker clears the network host's environment. Send only the
        // supported stream metadata as literal assignments; user/session and
        // loader settings remain broker-owned.
        size_t stream_environment_bytes = 0;
        for (const auto &field : vibepollo_stream_environment_fields) {
          const auto it = std::find_if(env.cbegin(), env.cend(), [&field](const auto &entry) {
            return entry.get_name() == field.name;
          });
          if (it == env.cend()) continue;
          const auto value = it->to_string();
          // Empty optional toggles/numeric settings must not turn a bootstrap
          // request into a failed launch. Text fields preserve empty values.
          if (value.empty() && field.type != VIBEPOLLO_STREAM_TEXT) continue;
          // This newly exported alias is optional. Existing paired identities
          // may contain control characters that the broker cannot represent;
          // omit the alias rather than failing a previously valid app launch.
          if (std::string_view {field.name} == "SUNSHINE_CLIENT_NAME" &&
              (value.find('\0') != std::string::npos ||
               !vibepollo_stream_environment_value_is_safe(&field, value.c_str()))) continue;
          auto assignment = std::string {field.name} + '=' + value;
          if (!vibepollo_stream_environment_entry_is_safe(assignment.c_str(), nullptr) ||
              assignment.size() + 1 > VIBEPOLLO_STREAM_ENVIRONMENT_MAX_BYTES - stream_environment_bytes) {
            BOOST_LOG(error) << "Invalid session launch metadata: " << field.name;
            ec = std::make_error_code(std::errc::invalid_argument);
            return bp::child();
          }
          stream_environment_bytes += assignment.size() + 1;
          args.emplace_back(std::move(assignment));
        }
      }
    } else {
      if (elevated && geteuid() != 0) {
        // Only the machine service has a root broker to run elevated commands.
        BOOST_LOG(warning) << "[misc] \"Run elevated\" requires the Vibepollo machine service; running as the current user: "sv << cmd;
      }
      std::vector<std::string> parts;
      try {
        parts = boost::program_options::split_unix(cmd);
      } catch (...) {
      }
      if (parts.empty()) {
        ec = std::make_error_code(std::errc::invalid_argument);
        return bp::child();
      }
      exe_path = v2::filesystem::path(parts.front());
      if (!exe_path.is_absolute() && exe_path.parent_path().empty()) {
        exe_path = v2::environment::find_executable(exe_path);
      }
      if (exe_path.empty()) {
        ec = std::make_error_code(std::errc::no_such_file_or_directory);
        return bp::child();
      }
      if (parts.size() > 1) args.assign(parts.begin() + 1, parts.end());
    }

    v2::process_stdio stdio {};
    stdio.in = nullptr;
    if (file) {
      stdio.out = file;
      stdio.err = file;
    } else {
      stdio.out = nullptr;
      stdio.err = nullptr;
    }

#ifdef SUNSHINE_BUILD_STEAMOS
    const auto child_env = linux_private_vaapi::child_environment(
      env,
      std::getenv("VIBEPOLLO_PRIVATE_VAAPI"),
      std::getenv("LIBVA_DRIVERS_PATH"),
      std::getenv("LIBVA_DRIVER_NAME")
    );
    auto env_init = child_env.to_process_environment();
#else
    auto env_init = env.to_process_environment();
#endif
    boost::asio::system_executor exec;

    try {
#ifndef _WIN32
      if (group) {
        if (!session_command && !working_dir.empty()) {
          auto start = v2::process_start_dir(v2::filesystem::path(working_dir.string()));
          auto proc = v2::process(exec, exe_path, args, start, stdio, env_init, bp::detail::posix_group_initer {group});
          return bp::child(std::move(proc));
        }
        auto proc = v2::process(exec, exe_path, args, stdio, env_init, bp::detail::posix_group_initer {group});
        return bp::child(std::move(proc));
      }
#endif
      if (!session_command && !working_dir.empty()) {
        auto start = v2::process_start_dir(v2::filesystem::path(working_dir.string()));
        auto proc = v2::process(exec, exe_path, args, start, stdio, env_init);
        return bp::child(std::move(proc));
      }
      auto proc = v2::process(exec, exe_path, args, stdio, env_init);
      return bp::child(std::move(proc));
    } catch (const std::system_error &e) {
      ec = e.code();
      return bp::child();
    } catch (...) {
      ec = std::make_error_code(std::errc::invalid_argument);
      return bp::child();
    }
  }

  /**
   * @brief Open a url in the default web browser.
   * @param url The url to open.
   */
  void open_url(const std::string &url) {
    // set working dir to user home directory
    auto working_dir = boost::filesystem::path(std::getenv("HOME"));
    std::string cmd = R"(xdg-open ")" + url + R"(")";

    bp::environment _env = bp::this_process::env();
    std::error_code ec;
    auto child = run_command(false, false, cmd, working_dir, _env, nullptr, ec, nullptr);
    if (ec) {
      BOOST_LOG(warning) << "Couldn't open url ["sv << url << "]: System: "sv << ec.message();
    } else {
      BOOST_LOG(info) << "Opened url ["sv << url << "]"sv;
      child.detach();
    }
  }

  void adjust_thread_priority(thread_priority_e priority) {
#if defined(__FreeBSD__)
    pid_t tid = syscall(SYS_thr_self);
#else
    pid_t tid = syscall(SYS_gettid);
#endif
    bool success = false;
    int32_t linux_nice;

    using enum thread_priority_e;
    switch (priority) {
      case low:
        linux_nice = 10;
        break;
      case normal:
        linux_nice = 0;
        break;
      case high:
        linux_nice = -10;
        break;
      case critical:
        linux_nice = -15;
        break;
      default:
        BOOST_LOG(debug) << "Unknown thread priority: "sv << std::to_underlying(priority);
        return;
    }

    g_autoptr(GError) err = nullptr;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);

    if (conn) {
      g_dbus_connection_call_sync(
        conn,
        "org.freedesktop.RealtimeKit1",
        "/org/freedesktop/RealtimeKit1",
        "org.freedesktop.RealtimeKit1",
        "MakeThreadHighPriority",
        g_variant_new("(ti)", (guint64) tid, linux_nice),
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        nullptr,
        &err
      );

      if (!err) {
        success = true;
        BOOST_LOG(debug) << "RTKit: Successfully set priority to "sv << linux_nice;
      } else {
        BOOST_LOG(debug) << "RTKit: Could not set priority: "sv << err->message;
        g_clear_error(&err);
      }
    }

    if (!success) {
      // This will run on FreeBSD OR Linux if RTKit failed/was missing
#if !defined(__FreeBSD__)
      errno = 0;
      const int current_nice = getpriority(PRIO_PROCESS, 0);
      const int getpriority_error = errno;
      const bool raises_priority =
        getpriority_error == 0 ? linux_nice < current_nice : linux_nice < 0;

      if (raises_priority) {
        int setpriority_result = -1;
        int setpriority_error = 0;
        linux_security::scoped_effective_capability::state_e capability_state;
        {
          linux_security::scoped_effective_capability nice {CAP_SYS_NICE};
          capability_state = nice.state();
          if (nice.active()) {
            setpriority_result = setpriority(PRIO_PROCESS, 0, linux_nice);
            setpriority_error = errno;
          }
        }

        if (capability_state != linux_security::scoped_effective_capability::state_e::active) {
          BOOST_LOG(warning) << "Cannot raise thread priority to nice "sv << linux_nice
                             << " because CAP_SYS_NICE "sv
                             << (capability_state == linux_security::scoped_effective_capability::state_e::unavailable ?
                                   "is not permitted"sv : "could not be raised safely"sv);
        } else if (setpriority_result == -1) {
          BOOST_LOG(warning) << "setpriority failed for nice "sv << linux_nice << ": "sv << strerror(setpriority_error);
        } else {
          BOOST_LOG(debug) << "setpriority success for nice "sv << linux_nice;
        }
        return;
      }
#endif
      if (setpriority(PRIO_PROCESS, 0, linux_nice) == -1) {
        BOOST_LOG(warning) << "setpriority failed for nice "sv << linux_nice << ": "sv << strerror(errno);
      } else {
        BOOST_LOG(debug) << "setpriority success for nice "sv << linux_nice;
      }
    }
  }

  void set_thread_name(std::string_view name) {
    // Truncate name to fit in Linux/FreeBSD kernel's 16 byte limit
    std::string tr_name {name.substr(0, 15)};
    pthread_setname_np(pthread_self(), tr_name.c_str());
  }

  void enable_mouse_keys() {
    // Unimplemented
  }

  void streaming_will_start() {
    // Display power is owned by pending/active capture, not retained topology.
  }

  void streaming_will_stop() {
    // Display power is released with the last pending/active capture lease.
  }

  void restart_on_exit() {
    char executable[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", executable, PATH_MAX - 1);
    if (len == -1) {
      BOOST_LOG(fatal) << "readlink() failed: "sv << errno;
      return;
    }
    executable[len] = '\0';

    // ASIO doesn't use O_CLOEXEC, so we have to close all fds ourselves
    int openmax = (int) sysconf(_SC_OPEN_MAX);
    for (int fd = STDERR_FILENO + 1; fd < openmax; fd++) {
      close(fd);
    }

    // Re-exec ourselves with the same arguments
    if (execv(executable, lifetime::get_argv()) < 0) {
      BOOST_LOG(fatal) << "execv() failed: "sv << errno;
      return;
    }
  }

  void restart() {
    const char *machine_host = std::getenv("VIBEPOLLO_MACHINE_HOST");
    if (machine_host && machine_host[0] == '1' && machine_host[1] == '\0') {
      // The machine-service wrapper owns readiness and the controller owns
      // restart authority. Re-execing this private child would bypass the
      // wrapper's KMS/encoder gate and could leave a failed second startup
      // reported as the already-ready systemd service.
      lifetime::exit_sunshine(0, true);
      return;
    }
    // Gracefully clean up and restart ourselves instead of exiting
    atexit(restart_on_exit);
    lifetime::exit_sunshine(0, true);
  }

  int set_env(const std::string &name, const std::string &value) {
    return services::process_environment().set(name, value);
  }

  int unset_env(const std::string &name) {
    return services::process_environment().unset(name);
  }

  bool request_process_group_exit(std::uintptr_t native_handle) {
    if (kill(-((pid_t) native_handle), SIGTERM) == 0 || errno == ESRCH) {
      BOOST_LOG(debug) << "Successfully sent SIGTERM to process group: "sv << native_handle;
      return true;
    } else {
      BOOST_LOG(warning) << "Unable to send SIGTERM to process group ["sv << native_handle << "]: "sv << errno;
      return false;
    }
  }

  bool process_group_running(std::uintptr_t native_handle) {
#ifdef __linux__
    return linux_process::cached_group_running(static_cast<pid_t>(native_handle));
#else
    return waitpid(-((pid_t) native_handle), nullptr, WNOHANG) >= 0;
#endif
  }

  struct sockaddr_in to_sockaddr(boost::asio::ip::address_v4 address, uint16_t port) {
    struct sockaddr_in saddr_v4 = {};

    saddr_v4.sin_family = AF_INET;
    saddr_v4.sin_port = htons(port);

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v4.sin_addr, addr_bytes.data(), sizeof(saddr_v4.sin_addr));

    return saddr_v4;
  }

  struct sockaddr_in6 to_sockaddr(boost::asio::ip::address_v6 address, uint16_t port) {
    struct sockaddr_in6 saddr_v6 = {};

    saddr_v6.sin6_family = AF_INET6;
    saddr_v6.sin6_port = htons(port);
    saddr_v6.sin6_scope_id = address.scope_id();

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v6.sin6_addr, addr_bytes.data(), sizeof(saddr_v6.sin6_addr));

    return saddr_v6;
  }

  bool send_batch(batched_send_info_t &send_info) {
    send_info.socket_error = 0;
    auto sockfd = (int) send_info.native_socket;
    struct msghdr msg = {};

    // Convert the target address into a sockaddr
    struct sockaddr_in taddr_v4 = {};
    struct sockaddr_in6 taddr_v6 = {};
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v6;
      msg.msg_namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v4;
      msg.msg_namelen = sizeof(taddr_v4);
    }

    union {
#ifdef IP_PKTINFO
      char buf[CMSG_SPACE(sizeof(uint16_t)) + std::max(CMSG_SPACE(sizeof(struct in_pktinfo)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO with struct in_pktinfo
      char buf[CMSG_SPACE(sizeof(uint16_t)) + std::max(CMSG_SPACE(sizeof(struct in_addr)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#endif
      struct cmsghdr alignment;
    } cmbuf = {};  // Must be zeroed for CMSG_NXTHDR()

    socklen_t cmbuflen = 0;

    msg.msg_control = cmbuf.buf;
    msg.msg_controllen = sizeof(cmbuf.buf);

    // The PKTINFO option will always be first, then we will conditionally
    // append the UDP_SEGMENT option next if applicable.
    auto pktinfo_cm = CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      struct in6_pktinfo pktInfo;

      struct sockaddr_in6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IPV6;
      pktinfo_cm->cmsg_type = IPV6_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
    } else {
#ifdef IP_PKTINFO
      struct in_pktinfo pktInfo;

      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_spec_dst = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO
      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      struct in_addr src_addr = saddr_v4.sin_addr;

      cmbuflen += CMSG_SPACE(sizeof(src_addr));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_SENDSRCADDR;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(src_addr));
      memcpy(CMSG_DATA(pktinfo_cm), &src_addr, sizeof(src_addr));
#endif
    }

    auto const max_iovs_per_msg = send_info.payload_buffers.size() + (send_info.headers ? 1 : 0);

#ifdef UDP_SEGMENT
    {
      // UDP GSO on Linux currently only supports sending 64K or 64 segments at a time
      size_t seg_index = 0;
      const size_t seg_max = 65536 / 1500;
      struct iovec iovs[(send_info.headers ? std::min(seg_max, send_info.block_count) : 1) * max_iovs_per_msg];
      auto msg_size = send_info.header_size + send_info.payload_size;
      while (seg_index < send_info.block_count) {
        int iovlen = 0;
        auto segs_in_batch = std::min(send_info.block_count - seg_index, seg_max);
        if (send_info.headers) {
          // Interleave iovs for headers and payloads
          for (auto i = 0; i < segs_in_batch; i++) {
            iovs[iovlen].iov_base = (void *) &send_info.headers[(send_info.block_offset + seg_index + i) * send_info.header_size];
            iovs[iovlen].iov_len = send_info.header_size;
            iovlen++;
            auto payload_desc = send_info.buffer_for_payload_offset((send_info.block_offset + seg_index + i) * send_info.payload_size);
            iovs[iovlen].iov_base = (void *) payload_desc.buffer;
            iovs[iovlen].iov_len = send_info.payload_size;
            iovlen++;
          }
        } else {
          // Translate buffer descriptors into iovs
          auto payload_offset = (send_info.block_offset + seg_index) * send_info.payload_size;
          auto payload_length = payload_offset + (segs_in_batch * send_info.payload_size);
          while (payload_offset < payload_length) {
            auto payload_desc = send_info.buffer_for_payload_offset(payload_offset);
            iovs[iovlen].iov_base = (void *) payload_desc.buffer;
            iovs[iovlen].iov_len = std::min(payload_desc.size, payload_length - payload_offset);
            payload_offset += iovs[iovlen].iov_len;
            iovlen++;
          }
        }

        msg.msg_iov = iovs;
        msg.msg_iovlen = iovlen;

        // We should not use GSO if the data is <= one full block size
        if (segs_in_batch > 1) {
          msg.msg_controllen = cmbuflen + CMSG_SPACE(sizeof(uint16_t));

          // Enable GSO to perform segmentation of our buffer for us
          auto cm = CMSG_NXTHDR(&msg, pktinfo_cm);
          cm->cmsg_level = SOL_UDP;
          cm->cmsg_type = UDP_SEGMENT;
          cm->cmsg_len = CMSG_LEN(sizeof(uint16_t));
          *((uint16_t *) CMSG_DATA(cm)) = msg_size;
        } else {
          msg.msg_controllen = cmbuflen;
        }

        // This will fail if GSO is not available, so we will fall back to non-GSO if
        // it's the first sendmsg() call. On subsequent calls, we will treat errors as
        // actual failures and return to the caller.
        auto bytes_sent = sendmsg(sockfd, &msg, 0);
        if (bytes_sent < 0) {
          // If there's no send buffer space, wait for some to be available
          if (errno == EAGAIN) {
            struct pollfd pfd;

            pfd.fd = sockfd;
            pfd.events = POLLOUT;

            if (poll(&pfd, 1, -1) != 1) {
              send_info.socket_error = errno;
              BOOST_LOG(warning) << "poll() failed: "sv << send_info.socket_error;
              break;
            }

            // Try to send again
            continue;
          }

          send_info.socket_error = errno;
          BOOST_LOG(verbose) << "sendmsg() failed: "sv << send_info.socket_error;
          break;
        }

        seg_index += bytes_sent / msg_size;
      }

      // If we sent something, return the status and don't fall back to the non-GSO path.
      if (seg_index != 0) {
        return seg_index >= send_info.block_count;
      }
    }
#endif

    {
      // If GSO is not supported, use sendmmsg() instead.
      send_info.socket_error = 0;
      std::vector<struct mmsghdr> msgs(send_info.block_count);
      std::vector<struct iovec> iovs(send_info.block_count * (send_info.headers ? 2 : 1));
      int iov_idx = 0;
      for (size_t i = 0; i < send_info.block_count; i++) {
        msgs[i].msg_len = 0;
        msgs[i].msg_hdr.msg_iov = &iovs[iov_idx];
        msgs[i].msg_hdr.msg_iovlen = send_info.headers ? 2 : 1;

        if (send_info.headers) {
          iovs[iov_idx].iov_base = (void *) &send_info.headers[(send_info.block_offset + i) * send_info.header_size];
          iovs[iov_idx].iov_len = send_info.header_size;
          iov_idx++;
        }
        auto payload_desc = send_info.buffer_for_payload_offset((send_info.block_offset + i) * send_info.payload_size);
        iovs[iov_idx].iov_base = (void *) payload_desc.buffer;
        iovs[iov_idx].iov_len = send_info.payload_size;
        iov_idx++;

        msgs[i].msg_hdr.msg_name = msg.msg_name;
        msgs[i].msg_hdr.msg_namelen = msg.msg_namelen;
        msgs[i].msg_hdr.msg_control = cmbuf.buf;
        msgs[i].msg_hdr.msg_controllen = cmbuflen;
        msgs[i].msg_hdr.msg_flags = 0;
      }

      // Call sendmmsg() until all messages are sent
      size_t blocks_sent = 0;
      while (blocks_sent < send_info.block_count) {
        int msgs_sent = sendmmsg(sockfd, &msgs[blocks_sent], send_info.block_count - blocks_sent, 0);
        if (msgs_sent < 0) {
          // If there's no send buffer space, wait for some to be available
          if (errno == EAGAIN) {
            struct pollfd pfd;

            pfd.fd = sockfd;
            pfd.events = POLLOUT;

            if (poll(&pfd, 1, -1) != 1) {
              send_info.socket_error = errno;
              BOOST_LOG(warning) << "poll() failed: "sv << send_info.socket_error;
              break;
            }

            // Try to send again
            continue;
          }

          send_info.socket_error = errno;
          BOOST_LOG(warning) << "sendmmsg() failed: "sv << send_info.socket_error;
          return false;
        }

        blocks_sent += msgs_sent;
      }

      return true;
    }
  }

  bool send(send_info_t &send_info) {
    send_info.socket_error = 0;
    auto sockfd = (int) send_info.native_socket;
    struct msghdr msg = {};

    // Convert the target address into a sockaddr
    struct sockaddr_in taddr_v4 = {};
    struct sockaddr_in6 taddr_v6 = {};
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v6;
      msg.msg_namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v4;
      msg.msg_namelen = sizeof(taddr_v4);
    }

    union {
#ifdef IP_PKTINFO
      char buf[std::max(CMSG_SPACE(sizeof(struct in_pktinfo)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO with struct in_pktinfo
      char buf[std::max(CMSG_SPACE(sizeof(struct in_addr)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#endif
      struct cmsghdr alignment;
    } cmbuf;

    socklen_t cmbuflen = 0;

    msg.msg_control = cmbuf.buf;
    msg.msg_controllen = sizeof(cmbuf.buf);

    auto pktinfo_cm = CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      struct in6_pktinfo pktInfo;

      struct sockaddr_in6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IPV6;
      pktinfo_cm->cmsg_type = IPV6_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
    } else {
#ifdef IP_PKTINFO
      struct in_pktinfo pktInfo;

      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_spec_dst = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO
      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      struct in_addr src_addr = saddr_v4.sin_addr;

      cmbuflen += CMSG_SPACE(sizeof(src_addr));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_SENDSRCADDR;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(src_addr));
      memcpy(CMSG_DATA(pktinfo_cm), &src_addr, sizeof(src_addr));
#endif
    }

    struct iovec iovs[2];
    int iovlen = 0;
    if (send_info.header) {
      iovs[iovlen].iov_base = (void *) send_info.header;
      iovs[iovlen].iov_len = send_info.header_size;
      iovlen++;
    }
    iovs[iovlen].iov_base = (void *) send_info.payload;
    iovs[iovlen].iov_len = send_info.payload_size;
    iovlen++;

    msg.msg_iov = iovs;
    msg.msg_iovlen = iovlen;

    msg.msg_controllen = cmbuflen;

    auto bytes_sent = sendmsg(sockfd, &msg, 0);

    // If there's no send buffer space, wait for some to be available
    while (bytes_sent < 0 && errno == EAGAIN) {
      struct pollfd pfd;

      pfd.fd = sockfd;
      pfd.events = POLLOUT;

      if (poll(&pfd, 1, -1) != 1) {
        send_info.socket_error = errno;
        BOOST_LOG(warning) << "poll() failed: "sv << send_info.socket_error;
        return false;
      }

      // Try to send again
      bytes_sent = sendmsg(sockfd, &msg, 0);
    }

    if (bytes_sent < 0) {
      send_info.socket_error = errno;
      BOOST_LOG(warning) << "sendmsg() failed: "sv << send_info.socket_error;
      return false;
    }

    return true;
  }

  // We can't track QoS state separately for each destination on this OS,
  // so we keep a ref count to only disable QoS options when all clients
  // are disconnected.
  static std::atomic<int> qos_ref_count = 0;

  class qos_t: public deinit_t {
  public:
    qos_t(int sockfd, std::vector<std::tuple<int, int, int>> options):
        sockfd(sockfd),
        options(options) {
      qos_ref_count++;
    }

    virtual ~qos_t() {
      if (--qos_ref_count == 0) {
        for (const auto &tuple : options) {
          auto reset_val = std::get<2>(tuple);
          if (setsockopt(sockfd, std::get<0>(tuple), std::get<1>(tuple), &reset_val, sizeof(reset_val)) < 0) {
            BOOST_LOG(warning) << "Failed to reset option: "sv << errno;
          }
        }
      }
    }

  private:
    int sockfd;
    std::vector<std::tuple<int, int, int>> options;
  };

  /**
   * @brief Enables QoS on the given socket for traffic to the specified destination.
   * @param native_socket The native socket handle.
   * @param address The destination address for traffic sent on this socket.
   * @param port The destination port for traffic sent on this socket.
   * @param data_type The type of traffic sent on this socket.
   * @param dscp_tagging Specifies whether to enable DSCP tagging on outgoing traffic.
   */
  std::unique_ptr<deinit_t> enable_socket_qos(uintptr_t native_socket, boost::asio::ip::address &address, uint16_t port, qos_data_type_e data_type, bool dscp_tagging) {
    int sockfd = (int) native_socket;
    std::vector<std::tuple<int, int, int>> reset_options;

    if (dscp_tagging) {
      int level;
      int option;

      // With dual-stack sockets, Linux uses IPV6_TCLASS for IPv6 traffic
      // and IP_TOS for IPv4 traffic.
      if (address.is_v6() && !address.to_v6().is_v4_mapped()) {
        level = SOL_IPV6;
        option = IPV6_TCLASS;
      } else {
        level = SOL_IP;
        option = IP_TOS;
      }

      // The specific DSCP values here are chosen to be consistent with Windows,
      // except that we use CS6 instead of CS7 for audio traffic.
      int dscp = 0;
      switch (data_type) {
        case qos_data_type_e::video:
          dscp = 40;
          break;
        case qos_data_type_e::audio:
          dscp = 48;
          break;
        default:
          BOOST_LOG(error) << "Unknown traffic type: "sv << (int) data_type;
          break;
      }

      if (dscp) {
        // Shift to put the DSCP value in the correct position in the TOS field
        dscp <<= 2;

        if (setsockopt(sockfd, level, option, &dscp, sizeof(dscp)) == 0) {
          // Reset TOS to -1 when QoS is disabled
          reset_options.emplace_back(std::make_tuple(level, option, -1));
        } else {
          BOOST_LOG(error) << "Failed to set TOS/TCLASS: "sv << errno;
        }
      }
    }

    // We can use SO_PRIORITY to set outgoing traffic priority without DSCP tagging.
    //
    // NB: We set this after IP_TOS/IPV6_TCLASS since setting TOS value seems to
    // reset SO_PRIORITY back to 0.
    //
    // 6 is the highest priority that can be used without SYS_CAP_ADMIN.
#ifndef SO_PRIORITY
    // FreeBSD doesn't support SO_PRIORITY, so we skip this
    BOOST_LOG(debug) << "SO_PRIORITY not supported on this platform, skipping traffic priority setting";
#else
    int priority = data_type == qos_data_type_e::audio ? 6 : 5;
    if (setsockopt(sockfd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority)) == 0) {
      // Reset SO_PRIORITY to 0 when QoS is disabled
      reset_options.emplace_back(std::make_tuple(SOL_SOCKET, SO_PRIORITY, 0));
    } else {
      BOOST_LOG(error) << "Failed to set SO_PRIORITY: "sv << errno;
    }
#endif

    return std::make_unique<qos_t>(sockfd, reset_options);
  }

  std::string get_host_name() {
    services::function_host_name_provider_t provider {[]() -> std::optional<std::string> {
      try {
        return boost::asio::ip::host_name();
      } catch (boost::system::system_error &err) {
        BOOST_LOG(error) << "Failed to get hostname: "sv << err.what();
        return std::nullopt;
      }
    }};
    return services::host_name_or(provider);
  }

  namespace source {
    enum source_e : std::size_t {
#ifdef SUNSHINE_BUILD_GAMESCOPE
      GAMESCOPE,  ///< Gamescope compositor-owned PipeWire stream
#endif
#ifdef SUNSHINE_BUILD_CUDA
      NVFBC,  ///< NvFBC
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
      WAYLAND,  ///< Wayland
#endif
#ifdef SUNSHINE_BUILD_DRM
      KMS,  ///< KMS
#endif
#ifdef SUNSHINE_BUILD_X11
      X11,  ///< X11
#endif
#ifdef SUNSHINE_BUILD_KWIN
      KWIN,  ///< KWin ScreenCast
#endif
#ifdef SUNSHINE_BUILD_PORTAL
      PORTAL,  ///< XDG PORTAL
#endif
      MAX_FLAGS  ///< The maximum number of flags
    };
  }  // namespace source

  static std::bitset<source::MAX_FLAGS> sources;

#ifdef SUNSHINE_BUILD_GAMESCOPE
  bool gamescope_capture_selected() {
    return sources[source::GAMESCOPE];
  }
#endif

#ifdef SUNSHINE_BUILD_CUDA
  std::vector<std::string> nvfbc_display_names(bool connector_names = false);
  std::shared_ptr<display_t> nvfbc_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_nvfbc() {
    return !nvfbc_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_WAYLAND
  std::vector<std::string> wl_display_names();
  std::vector<std::string> wl_display_names_for_restore(std::chrono::steady_clock::time_point deadline, const std::function<bool()> &allowed);
  std::shared_ptr<display_t> wl_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_wl() {
    return window_system == window_system_e::WAYLAND && !wl_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_DRM
  std::vector<std::string> kms_display_names(mem_type_e hwdevice_type);

  bool verify_kms() {
    return !kms_display_names(mem_type_e::unknown).empty();
  }
#endif

#ifdef SUNSHINE_BUILD_X11
  std::vector<std::string> x11_display_names(bool connector_names = false);
  std::shared_ptr<display_t> x11_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_x11() {
    return window_system == window_system_e::X11 && !x11_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_PORTAL
  std::vector<std::string> portal_display_names();
  std::shared_ptr<display_t> portal_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_portal() {
    return !portal_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_KWIN
  bool kwin_available();
  std::vector<std::string> kwin_display_names();
  std::vector<std::string> kwin_display_names_for_restore(std::chrono::steady_clock::time_point deadline, const std::function<bool()> &allowed);
  std::shared_ptr<display_t> kwin_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_kwin() {
    // The separate availability check is necessary because startup may use a
    // dummy KWin name while CAP_SYS_ADMIN is awaiting its normal permanent drop.
    return window_system == window_system_e::WAYLAND && kwin_available() && !kwin_display_names().empty();
  }
#endif

  bool pyrowave_capture_supported() {
#ifdef SUNSHINE_BUILD_CUDA
    return !sources[source::NVFBC];
#else
    return true;
#endif
  }

  static std::vector<std::string> selected_display_names(
    mem_type_e hwdevice_type, display_switch_source_e *switch_source, const capture_deadline_t &limits = {}
  ) {
#ifdef SUNSHINE_BUILD_GAMESCOPE
    if (sources[source::GAMESCOPE]) {
      // Preserve the session's logical target even if Gamescope discovery now
      // fails, so capture creation can reach the regular-display fallback.
      return {"gamescope"};
    }
#endif
#ifdef SUNSHINE_BUILD_CUDA
    // display using NvFBC only supports mem_type_e::cuda
    if (sources[source::NVFBC] && hwdevice_type == mem_type_e::cuda) {
      if (switch_source) *switch_source = display_switch_source_e::indexed;
      return nvfbc_display_names(switch_source != nullptr);
    }
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
    if (sources[source::WAYLAND]) {
      if (switch_source) return wl_display_names_for_restore(limits.until, limits.allowed);
      return wl_display_names();
    }
#endif
#ifdef SUNSHINE_BUILD_DRM
    if (sources[source::KMS]) {
      if (switch_source) {
        *switch_source = display_switch_source_e::kms;
        return kms_capture_targets(hwdevice_type, limits);
      }
      return kms_display_names(hwdevice_type);
    }
#endif
#ifdef SUNSHINE_BUILD_X11
    if (sources[source::X11]) {
      if (switch_source) *switch_source = display_switch_source_e::indexed;
      return x11_display_names(switch_source != nullptr);
    }
#endif
#ifdef SUNSHINE_BUILD_PORTAL
    if (sources[source::PORTAL]) {
  #ifdef SUNSHINE_BUILD_DRM
      if (switch_source) {
        *switch_source = display_switch_source_e::kms;
        auto labels = portal_display_names();
        if (!limits.active()) return {};
        return linux_private_display_capture::qualify_portal_switch_targets(std::move(labels), kms_capture_targets(hwdevice_type, limits));
      }
  #endif
      return portal_display_names();
    }
#endif
#ifdef SUNSHINE_BUILD_KWIN
    if (sources[source::KWIN]) {
      if (switch_source) return kwin_display_names_for_restore(limits.until, limits.allowed);
      return kwin_display_names();
    }
#endif
    return {};
  }

  std::vector<std::string> display_names(mem_type_e hwdevice_type) {
    return selected_display_names(hwdevice_type, nullptr);
  }

  std::vector<std::string> display_switch_targets(mem_type_e hwdevice_type, display_switch_source_e &source, const capture_deadline_t &limits) {
    source = display_switch_source_e::named;
    return selected_display_names(hwdevice_type, &source, limits);
  }

  std::vector<std::string> display_names_for_restore(
    mem_type_e hwdevice_type,
    std::chrono::steady_clock::time_point deadline,
    const std::function<bool()> &allowed
  ) {
    const auto valid = [&] {
      return std::chrono::steady_clock::now() < deadline && (!allowed || allowed());
    };
    if (!valid()) return {};
#ifdef SUNSHINE_BUILD_GAMESCOPE
    if (sources[source::GAMESCOPE]) return {};
#endif
#ifdef SUNSHINE_BUILD_CUDA
    if (sources[source::NVFBC] && hwdevice_type == mem_type_e::cuda) return {};
#endif
    std::vector<std::string> outputs;
#ifdef SUNSHINE_BUILD_WAYLAND
    if (sources[source::WAYLAND]) {
      outputs = wl_display_names_for_restore(deadline, allowed);
    } else
#endif
#ifdef SUNSHINE_BUILD_DRM
    if (sources[source::KMS]) {
      outputs = kms_display_names(hwdevice_type);
    } else
#endif
#ifdef SUNSHINE_BUILD_X11
    if (sources[source::X11]) {
      outputs = x11_display_names();
    } else
#endif
#ifdef SUNSHINE_BUILD_PORTAL
    if (sources[source::PORTAL]) {
      // Preserve backend precedence without opening an interactive session.
      static std::atomic_bool warned {false};
      if (!warned.exchange(true, std::memory_order_relaxed)) {
        BOOST_LOG(warning) << "Linux display restore: portal capture requires interactive discovery; preserving outputs because noninteractive capture readiness is unavailable.";
      }
      return {};
    } else
#endif
#ifdef SUNSHINE_BUILD_KWIN
    if (sources[source::KWIN]) {
      outputs = kwin_display_names_for_restore(deadline, allowed);
    } else
#endif
    {
      // Portal enumeration can wait for consent indefinitely. A cleanup
      // observation must neither open that dialog nor guess capture readiness.
      return {};
    }
    return valid() ? outputs : std::vector<std::string> {};
  }

  /**
   * @brief Returns if GPUs/drivers have changed since the last call to this function.
   * @return `true` if a change has occurred or if it is unknown whether a change occurred.
   */
  bool needs_encoder_reenumeration() {
    // We don't track GPU state, so we will always reenumerate. Fortunately, it is fast on Linux.
    return true;
  }

#ifdef SUNSHINE_BUILD_GAMESCOPE
  static std::shared_ptr<display_t> gamescope_capture_fallback(mem_type_e hwdevice_type, const video::config_t &config) {
    // Keep the Gamescope session's existing-scene ownership. Falling back in
    // capture must not activate a saved Desktop Mode virtual connector.
    const auto eligible = [](const std::string &name) {
      // KMS qualifies duplicate connector names with their DRM card path.
      const auto separator = name.find_last_of(':');
      const auto connector = separator == std::string::npos ? name : name.substr(separator + 1);
      return !linux_private_display::is_private_output(connector) &&
             !linux_private_display::is_kernel_output(connector);
    };
    const bool hdr_required = config.dynamicRange && !config.force_sdr;
    const auto try_backend = [&](const char *backend_name, auto enumerate, auto create_display) {
      const auto capture = [&](const std::string &name) {
        return create_display(hwdevice_type, name, config);
      };
      auto result = linux_capture::try_outputs(enumerate, capture, eligible, hdr_required);
      if (result) {
        BOOST_LOG(warning) << "Gamescope capture failed; using " << backend_name << " capture for the existing display.";
      }
      return result;
    };
#ifdef SUNSHINE_BUILD_DRM
    if (auto result = try_backend("KMS", [&] { return kms_display_names(hwdevice_type); },
                                  [](auto type, const auto &name, const auto &format) { return kms_display(type, name, format); })) {
      return result;
    }
#endif
#ifdef SUNSHINE_BUILD_X11
    // Verified Gamescope discovery imports its Xwayland DISPLAY at startup.
    // X11 supplies the ordinary SDR path on rootless SteamOS installations.
    if (!hdr_required && std::getenv("DISPLAY")) {
      if (auto result = try_backend("X11", [] { return x11_display_names(); }, x11_display)) {
        return result;
      }
    }
#endif
    BOOST_LOG(error) << "Gamescope and regular display capture are unavailable for the requested format.";
    return nullptr;
  }
#endif

  std::shared_ptr<display_t> display(
    mem_type_e hwdevice_type,
    const std::string &requested_display_name,
    const video::config_t &config,
    const std::optional<adapter_id_t> &required_adapter
  ) {
    (void) required_adapter;
    auto display_name = requested_display_name;
#ifdef __linux__
    display_name = linux_display::backend().capture_target(requested_display_name);
#endif
    // Keep KMS as first element to check before dropping CAP_SYS_ADMIN
#ifdef SUNSHINE_BUILD_DRM
    const bool private_output = linux_private_display::is_private_output(display_name);
    const bool prefer_private_kms =
      !sources[source::KMS] && linux_private_display_capture::prefer_kms(
        config::video.capture.empty(), private_output
      );
    if (private_output && !config::video.capture.empty() && config::video.capture != "kms") {
      BOOST_LOG(warning) << "Using explicitly selected capture method [" << config::video.capture
                         << "] for a virtual display. KMS is recommended for maximum compatibility; "
                         << "other methods may not work properly and do not use Vibepollo's low-latency virtual-display capture.";
    }
    if (prefer_private_kms) {
      BOOST_LOG(info) << "Capturing the private display through completed DRM frames."sv;

      // KMS display initialization resolves stable connector names through the
      // state populated by enumeration. This must run while CAP_SYS_ADMIN is
      // still available, before the normal compositor path drops it below.
      const auto kms_outputs = kms_display_names(hwdevice_type);
      if (!kms_outputs.empty()) {
        if (auto kms = kms_display(hwdevice_type, display_name, config)) {
          BOOST_LOG(info) << "Screencasting private display ["sv << display_name << "] with KMS"sv;
          return kms;
        }
      }
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
      if (auto recovery = session_kwin_capture::open(hwdevice_type, display_name, config)) return recovery;
#endif
      BOOST_LOG(error) << "Could not open the requested capture format on private display ["sv
                       << display_name << "] after KMS "sv
                       << (kms_outputs.empty() ? "found no outputs."sv : "failed to open the display."sv);
      return nullptr;
    }

    if (sources[source::KMS]) {
      // A dormant private connector is activated immediately before encoder
      // probing. Refresh its connector-to-CRTC map so pre-login capture does
      // not reuse the physical-output enumeration recorded at startup.
      if (linux_private_display::is_private_output(display_name)) {
        (void) kms_display_names(hwdevice_type);
      }
      auto kms = kms_display(hwdevice_type, display_name, config);
      if (kms) {
        BOOST_LOG(info) << "Screencasting with KMS"sv;
      }
#ifdef SUNSHINE_BUILD_SESSION_KWIN_CAPTURE
      else if (private_output) {
        return session_kwin_capture::open(hwdevice_type, display_name, config);
      }
#endif
      return kms;
    }
#endif

    // Keep a permitted KMS capability when automatic private capture or a Gamescope
    // fallback may need it later. Compositor capture runs with it ineffective.
    if (has_elevated_privileges(false)) {
      bool retain_kms_capability = platf::linux_private_display_capture::retain_kms_capability(
        config::video.capture.empty() && linux_private_display::kernel_pool_available()
      );
#if defined(SUNSHINE_BUILD_GAMESCOPE) && defined(SUNSHINE_BUILD_DRM)
      retain_kms_capability = retain_kms_capability || sources[source::GAMESCOPE];
#endif
      if (retain_kms_capability) {
        if (!drop_effective_elevated_privileges(false)) {
          BOOST_LOG(error) << "Failed to clear effective CAP_SYS_ADMIN while retaining it for KMS capture."sv;
          return nullptr;
        }
        BOOST_LOG(debug) << "Retaining permitted CAP_SYS_ADMIN for automatic private or Gamescope fallback KMS capture."sv;
      } else {
        if (!drop_elevated_privileges(false)) {
          BOOST_LOG(error) << "Failed to permanently drop CAP_SYS_ADMIN before compositor capture."sv;
          return nullptr;
        }
      }
    }

#ifdef SUNSHINE_BUILD_GAMESCOPE
    if (sources[source::GAMESCOPE]) {
      if (auto result = gamescope_display(hwdevice_type, display_name, config)) {
        return result;
      }
      return gamescope_capture_fallback(hwdevice_type, config);
    }
#endif
#ifdef SUNSHINE_BUILD_CUDA
    if (sources[source::NVFBC] && hwdevice_type == mem_type_e::cuda) {
      BOOST_LOG(info) << "Screencasting with NvFBC"sv;
      return nvfbc_display(hwdevice_type, display_name, config);
    }
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
    if (sources[source::WAYLAND]) {
      BOOST_LOG(info) << "Screencasting with Wayland's protocol"sv;
      return wl_display(hwdevice_type, display_name, config);
    }
#endif
#ifdef SUNSHINE_BUILD_X11
    if (sources[source::X11]) {
      BOOST_LOG(info) << "Screencasting with X11"sv;
      return x11_display(hwdevice_type, display_name, config);
    }
#endif
#ifdef SUNSHINE_BUILD_PORTAL
    if (sources[source::PORTAL]) {
      BOOST_LOG(info) << "Screencasting with XDG portal"sv;
      return portal_display(hwdevice_type, display_name, config);
    }
#endif
#ifdef SUNSHINE_BUILD_KWIN
    if (sources[source::KWIN]) {
      BOOST_LOG(info) << "Screencasting with KWin ScreenCast"sv;
      return kwin_display(hwdevice_type, display_name, config);
    }
#endif

    return nullptr;
  }

  std::unique_ptr<deinit_t> init() {
    sources.reset();
    // enable low latency mode for AMD
    // https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/30039
    set_env("AMD_DEBUG", "lowlatencyenc");

    // enable Vulkan video extensions for AMD RADV
    set_env("RADV_PERFTEST", "video_encode");

    // These are allowed to fail.
    gbm::init();

    window_system = window_system_e::NONE;
#ifdef SUNSHINE_BUILD_WAYLAND
    if (std::getenv("WAYLAND_DISPLAY")) {
      window_system = window_system_e::WAYLAND;
    }
#endif
#if defined(SUNSHINE_BUILD_X11) || defined(SUNSHINE_BUILD_CUDA)
    if (std::getenv("DISPLAY") && window_system != window_system_e::WAYLAND) {
      if (std::getenv("WAYLAND_DISPLAY")) {
        BOOST_LOG(warning) << "Wayland detected, yet sunshine will use X11 for screencasting, screencasting will only work on XWayland applications"sv;
      }

      window_system = window_system_e::X11;
    }
#endif

#ifdef SUNSHINE_BUILD_GAMESCOPE
    if ((config::video.capture.empty() || config::video.capture == "gamescope") && gamescope_available()) {
      sources[source::GAMESCOPE] = true;
      // SteamOS publishes DISPLAY in gamescope-environment rather than in
      // the user manager. Import it only after verifying the compositor.
      (void) gamescope_session::import_x11_display();
      BOOST_LOG(info) << "Using Gamescope compositor capture for the current session."sv;
    }
    bool native_compositor_selected = sources[source::GAMESCOPE];
#else
    bool native_compositor_selected = false;
#endif
#ifdef SUNSHINE_BUILD_DRM
    if (config::video.capture.empty() && sources.none() &&
        config::video.virtual_display_mode != config::video_t::virtual_display_mode_e::disabled &&
        linux_private_display::kernel_pool_available()) {
      sources[source::KMS] = true;
      BOOST_LOG(info) << "Preferring KMS for managed virtual-display compatibility and low-latency capture."sv;
    }
#endif
#if defined(SUNSHINE_BUILD_STEAMOS) && defined(SUNSHINE_BUILD_KWIN)
    // Desktop Mode provides KWin's native screencast interface. Select it
    // before portal enumeration, which can open an interactive consent dialog.
    // Gaming Mode keeps the Gamescope backend selected above.
    if (config::video.capture.empty() && sources.none() && verify_kwin()) {
      sources[source::KWIN] = true;
      native_compositor_selected = true;
      BOOST_LOG(info) << "Using KWin compositor capture for SteamOS Desktop Mode."sv;
    }
#endif
#ifdef SUNSHINE_BUILD_CUDA
    if (((config::video.capture.empty() && sources.none()) || config::video.capture == "nvfbc") && verify_nvfbc()) {
      sources[source::NVFBC] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
    if (((config::video.capture.empty() && sources.none()) || config::video.capture == "wlr") && verify_wl()) {
      sources[source::WAYLAND] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_DRM
    if ((config::video.capture.empty() && sources.none()) || config::video.capture == "kms") {
      const bool outputs_available = verify_kms();
      sources[source::KMS] = linux_private_display_capture::enable_kms(config::video.capture == "kms", outputs_available);
      if (sources[source::KMS] && !outputs_available) {
        BOOST_LOG(warning) << "KMS has no active capture output yet; retaining the requested backend for recovery."sv;
      }
    }
#endif
#ifdef SUNSHINE_BUILD_X11
    // We enumerate this capture backend regardless of other suitable sources,
    // since it may be needed as a NvFBC fallback for software encoding on X11.
    if (((config::video.capture.empty() && !native_compositor_selected) || config::video.capture == "x11") && verify_x11()) {
      sources[source::X11] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_PORTAL
    if (linux_private_display_capture::probe_portal(
          config::video.capture.empty(), config::video.capture == "portal",
          native_compositor_selected,
#ifdef SUNSHINE_BUILD_DRM
          sources[source::KMS]
#else
          false
#endif
        ) && verify_portal()) {
      sources[source::PORTAL] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_KWIN
    if (((config::video.capture.empty() && sources.none()) || config::video.capture == "kwin") && verify_kwin()) {
      sources[source::KWIN] = true;
    }
#endif

    if (sources.none()) {
      BOOST_LOG(error) << "Unable to initialize capture method"sv;
      return nullptr;
    }

    if (!egl::ensure_loader()) {
      return nullptr;
    }

    return std::make_unique<deinit_t>();
  }

  class linux_high_precision_timer: public high_precision_timer {
  public:
    void sleep_for(const std::chrono::nanoseconds &duration) override {
      std::this_thread::sleep_for(duration);
    }

    operator bool() override {
      return true;
    }
  };

  std::unique_ptr<high_precision_timer> create_high_precision_timer() {
    return std::make_unique<linux_high_precision_timer>();
  }

  std::string
    get_clipboard() {
    // Placeholder
    return "";
  }

  bool
    set_clipboard(const std::string &content) {
    // Placeholder
    return false;
  }

  std::string find_render_node_with_display() {
#if defined(SUNSHINE_BUILD_DRM) && defined(__linux__)
    // Renderer discovery is metadata-only. Opening a primary node and forcing
    // drmModeGetConnector can enter a wedged GPU driver after system resume.
    return drm_topology::find_render_node_with_display();
#elif defined(SUNSHINE_BUILD_DRM)
    auto *dir = opendir("/dev/dri");
    if (!dir) {
      return {};
    }

    std::string result;
    while (auto *entry = readdir(dir)) {
      if (strncmp(entry->d_name, "card", 4) != 0 || !isdigit(entry->d_name[4])) {
        continue;
      }

      std::string path = std::string("/dev/dri/") + entry->d_name;
      int fd = open(path.c_str(), O_RDWR);
      if (fd < 0) {
        continue;
      }

      auto *res = drmModeGetResources(fd);
      if (res) {
        for (int i = 0; i < res->count_connectors && result.empty(); i++) {
          auto *conn = drmModeGetConnector(fd, res->connectors[i]);
          if (conn) {
            if (conn->connection == DRM_MODE_CONNECTED) {
              char *render = drmGetRenderDeviceNameFromFd(fd);
              if (render) {
                result = render;
                free(render);
              }
            }
            drmModeFreeConnector(conn);
          }
        }
        drmModeFreeResources(res);
      }
      close(fd);
      if (!result.empty()) {
        break;
      }
    }
    closedir(dir);
    return result;
#else
    return {};
#endif
  }

  std::string resolve_render_device() {
    if (!config::video.adapter_name.empty()) {
      return config::video.adapter_name;
    }
    auto detected = find_render_node_with_display();
    return detected.empty() ? "/dev/dri/renderD128" : detected;
  }

#if !defined(__FreeBSD__)
  static constexpr cap_value_t FULL_CAPS[] = {CAP_SYS_ADMIN, CAP_SYS_NICE};
  static constexpr cap_value_t ADMIN_CAPS[] = {CAP_SYS_ADMIN};

  constexpr std::span<const cap_value_t> ELEVATED_PRIVILEGES_FULL {FULL_CAPS};
  constexpr std::span<const cap_value_t> ELEVATED_PRIVILEGES_ADMIN {ADMIN_CAPS};
#endif

  bool has_elevated_privileges(bool all_caps) {
#if !defined(__FreeBSD__)
    const auto caps_to_check = all_caps ? ELEVATED_PRIVILEGES_FULL : ELEVATED_PRIVILEGES_ADMIN;
    const cap_t caps = cap_get_proc();
    if (!caps) {
      BOOST_LOG(error) << "[misc] has_elevated_privileges failed to get process capabilities."sv;
      return false;
    }
    for (const auto c : caps_to_check) {
      cap_flag_value_t cap_flags_value;
      cap_get_flag(caps, c, CAP_EFFECTIVE, &cap_flags_value);
      if (cap_flags_value == CAP_SET) {
        BOOST_LOG(debug) << "[misc] has_elevated_privileges found effective cap:"sv << c;
        cap_free(caps);
        return true;
      }
    }
    for (const auto c : caps_to_check) {
      cap_flag_value_t cap_flags_value;
      cap_get_flag(caps, c, CAP_PERMITTED, &cap_flags_value);
      if (cap_flags_value == CAP_SET) {
        BOOST_LOG(debug) << "[misc] has_elevated_privileges found permitted cap:"sv << c;
        cap_free(caps);
        return true;
      }
    }
    cap_free(caps);
#endif
    return false;
  }

  bool drop_effective_elevated_privileges(bool all_caps) {
#if !defined(__FreeBSD__)
    const auto caps_to_drop = all_caps ? ELEVATED_PRIVILEGES_FULL : ELEVATED_PRIVILEGES_ADMIN;
    const cap_t caps = cap_get_proc();
    if (!caps) {
      BOOST_LOG(error) << "[misc] drop_effective_elevated_privileges failed to get process capabilities"sv;
      return false;
    }

    if (cap_set_flag(caps, CAP_EFFECTIVE, caps_to_drop.size(), caps_to_drop.data(), CAP_CLEAR) != 0) {
      BOOST_LOG(error) << "[misc] drop_effective_elevated_privileges failed to update the capability set: "sv << std::strerror(errno);
      cap_free(caps);
      return false;
    }
    if (cap_set_proc(caps) != 0) {
      BOOST_LOG(error) << "[misc] drop_effective_elevated_privileges failed to clear effective capabilities: "sv << std::strerror(errno);
      cap_free(caps);
      return false;
    }
    cap_free(caps);

    const cap_t verified_caps = cap_get_proc();
    if (!verified_caps) {
      BOOST_LOG(error) << "[misc] drop_effective_elevated_privileges failed to verify process capabilities"sv;
      return false;
    }
    for (const auto capability : caps_to_drop) {
      cap_flag_value_t effective_value;
      if (cap_get_flag(verified_caps, capability, CAP_EFFECTIVE, &effective_value) != 0 ||
          effective_value != CAP_CLEAR) {
        BOOST_LOG(error) << "[misc] drop_effective_elevated_privileges verification found effective capability: "sv << capability;
        cap_free(verified_caps);
        return false;
      }
    }
    cap_free(verified_caps);

    // Executing a binary with file capabilities clears the process dumpable
    // flag. KWin uses /proc/<pid>/exe to authorize its privileged ScreenCast
    // protocol, so restore normal same-user inspection after clearing the
    // effective set. CAP_SYS_ADMIN remains permitted and is raised only inside
    // the short-lived KMS operations guarded by cap_sys_admin.
    if (prctl(PR_SET_DUMPABLE, 1) != 0) {
      BOOST_LOG(error) << "[misc] drop_effective_elevated_privileges failed to set PR_SET_DUMPABLE: "sv << std::strerror(errno);
      return false;
    }
#endif
    return true;
  }

  bool drop_elevated_privileges(bool all_caps) {
#if !defined(__FreeBSD__)
    const auto caps_to_drop = all_caps ? ELEVATED_PRIVILEGES_FULL : ELEVATED_PRIVILEGES_ADMIN;
    const cap_t caps = cap_get_proc();
    if (!caps) {
      BOOST_LOG(error) << "[misc] drop_elevated_privileges failed to get process capabilities"sv;
      return false;
    }

    const int capability_count = static_cast<int>(caps_to_drop.size());
    if (cap_set_flag(caps, CAP_EFFECTIVE, capability_count, caps_to_drop.data(), CAP_CLEAR) != 0 ||
        cap_set_flag(caps, CAP_PERMITTED, capability_count, caps_to_drop.data(), CAP_CLEAR) != 0) {
      BOOST_LOG(error) << "[misc] drop_elevated_privileges failed to construct the pruned capability set: "sv << std::strerror(errno);
      cap_free(caps);
      return false;
    }

    if (cap_set_proc(caps) != 0) {
      BOOST_LOG(error) << "[misc] drop_elevated_privileges failed to prune capabilities: "sv << std::strerror(errno);
      cap_free(caps);
      return false;
    }

    const cap_t verified_caps = cap_get_proc();
    if (!verified_caps) {
      BOOST_LOG(error) << "[misc] drop_elevated_privileges failed to read back process capabilities"sv;
      cap_free(caps);
      return false;
    }
    const int comparison = cap_compare(caps, verified_caps);
    cap_free(verified_caps);
    if (comparison != 0) {
      BOOST_LOG(error) << "[misc] drop_elevated_privileges failed exact capability verification"sv;
      cap_free(caps);
      return false;
    }
    cap_free(caps);

    // Reset dumpable AFTER the caps have been pruned to ensure /proc/pid/root is accessible.
    if (prctl(PR_SET_DUMPABLE, 1) != 0) {
      BOOST_LOG(error) << "[misc] drop_elevated_privileges failed to set PR_SET_DUMPABLE: "sv << std::strerror(errno);
      return false;
    }
    BOOST_LOG(info) << "[misc] drop_elevated_privileges succeeded in dropping capabilities"sv;
#endif
    return true;
  }
}  // namespace platf
