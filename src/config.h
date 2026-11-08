// GPU PC Relay Server — C++ port
// Configuration: built-in defaults + mini-YAML file + CLI overrides.
#pragma once

#include <string>

namespace relay {

enum class SleepMode { Relay, External };
enum class SleepMethod { Suspend, Hibernate };

struct Config {
  // GPU PC
  std::string gpu_host = "192.168.111.111";
  int gpu_ssh_port = 20;
  std::string gpu_ssh_user = "username";
  std::string gpu_ssh_key = "~/.ssh/publickey";
  int gpu_api_port = 8080;
  std::string gpu_mac = "11:22:33:44:55:66";
  SleepMethod sleep_method = SleepMethod::Suspend;
  std::string sleep_command;  // custom command (from gpu_pc.sleep_command)
  double boot_timeout_seconds = 180.0;
  double wol_interval_seconds = 30.0;
  bool wait_for_api = true;

  // Relay
  int port = 8080;
  std::string host = "0.0.0.0";
  std::string api_key;         // gpu_pc.api_key: GPU PC API key, sent upstream as Bearer
  std::string relay_api_key;   // relay.api_key: key required from relay clients; empty = auth disabled
  double max_keepalive_seconds = 300.0;
  SleepMode sleep_mode = SleepMode::Relay;
  double min_awake_seconds = 0.0;
  double connect_timeout = 10.0;
  double request_timeout = 300.0;
  std::string wol_broadcast = "255.255.255.255";
  int wol_port = 9;

  bool verbose = false;

  std::string gpu_url() const { return "http://" + gpu_host + ":" + std::to_string(gpu_api_port); }
  bool manages_sleep() const { return sleep_mode == SleepMode::Relay; }
  std::string sleep_mode_name() const {
    return sleep_mode == SleepMode::Relay ? "relay" : "external";
  }
  std::string sleep_method_name() const {
    return sleep_method == SleepMethod::Hibernate ? "hibernate" : "suspend";
  }
  std::string effective_sleep_command() const;
};

// Parse a simple two-section YAML file (gpu_pc:, relay: with scalar keys).
// Returns false + err on unreadable file. Missing keys keep current values
// (cfg is passed by reference and mutated).
bool load_config_yaml(const std::string& path, Config& cfg, std::string* err);

std::string expand_user_path(const std::string& p);

void log_msg(const char* level, const std::string& msg);
#define LOG_INFO(m) ::relay::log_msg("INFO", m)
#define LOG_WARN(m) ::relay::log_msg("WARN", m)
#define LOG_ERROR(m) ::relay::log_msg("ERROR", m)
#define LOG_DEBUG(m)                \
  do {                              \
    if (cfg_.verbose) ::relay::log_msg("DEBUG", m); \
  } while (0)

}  // namespace relay
