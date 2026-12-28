/**
 * @file src/https_listener_startup.h
 * @brief Run the configuration HTTPS listener independently of host startup.
 */
#pragma once

#include <boost/system/system_error.hpp>
#include <chrono>

namespace confighttp {
  inline constexpr auto https_listener_retry_delay = std::chrono::seconds(15);

  // Use an externally owned io_service. Simple-Web-Server then leaves running
  // it to us and cannot restart it after the shutdown thread has stopped it.
  template<class Server, class Shutdown, class Ready, class Report>
  void run_https_listener(Server &server, Shutdown &shutdown, Ready ready, Report report) {
    while (!shutdown.peek()) {
      try {
        server.start(ready);
        server.io_service->run();
        return;
      } catch (const boost::system::system_error &error) {
        // A failed bind leaves an open acceptor. Close it before retrying.
        server.stop();
        if (shutdown.peek()) return;
        report(error);
        if (shutdown.view(https_listener_retry_delay)) return;
      }
    }
  }
}  // namespace confighttp
