/**
 * @file src/https_listener_startup.h
 * @brief Run a Simple-Web-Server listener independently of host startup.
 */
#pragma once

#include <boost/system/system_error.hpp>

#include "startup_retry.h"

namespace confighttp {
  inline constexpr auto https_listener_retry_delay = startup::retry_delay;

  // Use an externally owned io_service. Simple-Web-Server then leaves running
  // it to us and cannot restart it after the shutdown thread has stopped it.
  template<class Server, class Shutdown, class Ready, class Report>
  void run_https_listener(Server &server, Shutdown &shutdown, Ready ready, Report report) {
    startup::retry(shutdown, [&] {
      try {
        server.start(ready);
        if (!shutdown.peek()) server.io_service->run();
        return true;
      } catch (const boost::system::system_error &error) {
        // A failed bind leaves an open acceptor. Close it before retrying.
        server.stop();
        if (!shutdown.peek()) report(server.config.port, error);
        return false;
      }
    });
  }
}  // namespace confighttp
