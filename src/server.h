// GPU PC Relay Server — C++ port
// HTTP/1.1 server: admin endpoints (health/status/wake/sleep) + transparent
// reverse proxy to the GPU PC API with wake-on-demand and in-flight tracking.
#pragma once

#include <atomic>
#include <string>
#include <thread>

#include "config.h"
#include "controller.h"
#include "http.h"
#include "net.h"

namespace relay {

class Server {
 public:
  Server(const Config& cfg, Controller& ctrl) : cfg_(cfg), ctrl_(ctrl) {}

  bool start(std::string* err);
  void serve();  // accept loop (blocking)
  void stop();   // unblocks serve()

 private:
  void handle_connection(socket_t conn);
  bool read_request(socket_t conn, HttpRequest* req, std::string* err);
  void dispatch(socket_t conn, const HttpRequest& req, bool* close_conn);
  void proxy(socket_t conn, const HttpRequest& req);

  Config cfg_;
  Controller& ctrl_;
  socket_t listener_ = RSOCK_INVALID;
  std::atomic<bool> stop_{false};
};

// --- shared helpers (used by Server and tests) ---
bool is_authorized(const Config& cfg, const HttpRequest& req);
HeaderList cors_headers(const HttpRequest& req);
std::string query_param(const std::string& target, const std::string& key);

}  // namespace relay
