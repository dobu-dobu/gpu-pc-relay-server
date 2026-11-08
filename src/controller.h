// GPU PC Relay Server — C++ port
// GPU PC power controller: liveness probe, Wake-on-LAN, SSH sleep,
// keep-alive auto-sleep, in-flight request tracking with sleep grace.
#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include "config.h"

namespace relay {

class Controller {
 public:
  explicit Controller(const Config& cfg) : cfg_(cfg) {}
  ~Controller() { stop(); }

  void start();
  void stop();

  // --- observable state (for /status, /health) ---
  bool gpu_pc_awake() const { return awake_.load(); }
  bool sleeping() const { return sleeping_.load(); }
  bool waking() const { return waking_.load(); }
  int in_flight() const { return in_flight_.load(); }
  double idle_seconds() const;
  double awake_seconds() const;  // -1 when not awake
  bool sleep_pending() const { return sleep_pending_.load() > 0; }
  bool is_ready() const {
    return awake_.load() && !sleeping_.load() && api_wait_done_.load();
  }

  // --- proxy integration ---
  void begin_request();
  void end_request();

  // --- power actions (blocking; run on handler threads) ---
  bool wake_gpu_pc();
  bool ensure_awake() { return wake_gpu_pc(); }
  bool sleep_gpu_pc(bool force);
  // /sleep endpoint semantics. Returns: done | failed | canceled | disabled |
  // already_sleeping | in_flight
  std::string request_sleep(bool force);

  bool probe_ssh() const;
  bool probe_api() const;

 private:
  void set_awake(bool v);
  bool boot_gpu_pc();
  bool try_start_sleep(bool force);
  bool wait_until_down(double timeout_seconds);
  void wake_checker_loop();
  void keepalive_loop();
  int run_ssh(const std::string& command, std::string* output);  // -1 = timed out

  Config cfg_;
  mutable std::mutex mu_;
  std::condition_variable cv_;  // notified on waking_/sleeping_ transitions + shutdown

  std::atomic<bool> awake_{false};
  std::atomic<bool> sleeping_{false};
  std::atomic<bool> waking_{false};
  std::atomic<bool> api_wait_done_{false};
  std::atomic<int> sleep_pending_{0};  // 保留中（猶予の待機中・実行中）の /sleep 要求の数
  std::atomic<bool> sleep_cancel_{false};  // cancels a grace-sleep wait
  std::atomic<int> in_flight_{0};

  std::thread wake_checker_, keepalive_;
  std::atomic<bool> shutdown_{false};

  // leader bookkeeping for wake (thread ids of the waking leader)
  std::thread::id leader_{};

  std::atomic<long long> last_activity_ms_{0};  // proxy request activity
  std::atomic<long long> awake_since_ms_{0};
};

}  // namespace relay
