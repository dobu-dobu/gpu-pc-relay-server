// GPU PC Relay Server — C++ port
// Entry point: config (defaults < YAML < env < CLI), logging, signals,
// controller + HTTP server lifecycle.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>

#include "config.h"
#include "controller.h"
#include "net.h"
#include "server.h"

#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#endif

namespace relay {

namespace {

std::atomic<bool> g_stop{false};

#ifndef _WIN32
void on_signal(int) { g_stop.store(true); }
#endif

double env_double(const char* name, double fallback) {
  const char* v = std::getenv(name);
  if (!v || !*v) return fallback;
  return std::strtod(v, nullptr);
}

std::string env_str(const char* name, const std::string& fallback) {
  const char* v = std::getenv(name);
  return (v && *v) ? std::string(v) : fallback;
}

void print_help() {
  std::cout <<
      "Usage: gpu_pc_relay_server [config.yaml] [options]\n"
      "\n"
      "GPU PC:\n"
      "  --gpu-host HOST          GPU PC hostname (default: 192.168.111.111)\n"
      "  --gpu-port PORT          GPU PC API port (default: 8080)\n"
      "  --ssh-port PORT          GPU PC SSH port (default: 20)\n"
      "  --ssh-user USER          SSH user for sleep (default: username)\n"
      "  --ssh-key PATH           SSH private key path\n"
      "  --gpu-mac MAC            MAC address for Wake-on-LAN\n"
      "  --api-key KEY            API key sent to the GPU PC (Bearer)\n"
      "  --sleep-method M         suspend | hibernate\n"
      "  --sleep-command CMD      custom SSH sleep command\n"
      "  --boot-timeout SECONDS   WOL boot timeout (default: 180)\n"
      "  --wol-interval SECONDS   WOL resend interval (default: 30)\n"
      "  --wol-broadcast HOST     WOL broadcast address (default: 255.255.255.255)\n"
      "  --wol-port PORT          WOL UDP port (default: 9)\n"
      "  --no-wait-api            don't wait for the API after boot\n"
      "\n"
      "Relay:\n"
      "  --host HOST              listen address (default: 0.0.0.0)\n"
      "  --port PORT              listen port (default: 8080)\n"
      "  --relay-api-key KEY      API key required by clients (empty = open)\n"
      "  --max-keepalive SECONDS  auto-sleep after idle (default: 300)\n"
      "  --min-awake SECONDS      minimum awake time before auto-sleep\n"
      "  --sleep-mode MODE        relay | external\n"
      "  --connect-timeout SECS   upstream connect timeout (default: 10)\n"
      "  --request-timeout SECS   upstream idle timeout (default: 300)\n"
      "  --verbose                debug logging\n"
      "  --help                   show this help\n";
}

}  // namespace

}  // namespace relay

int main(int argc, char** argv) {
  using namespace relay;

  std::map<std::string, std::string> flags;
  std::string config_path;
  bool want_help = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--help" || a == "-h") {
      want_help = true;
      continue;
    }
    if (a == "--verbose") {
      flags["verbose"] = "true";
      continue;
    }
    if (a == "--no-wait-api") {
      flags["no-wait-api"] = "true";
      continue;
    }
    if (a.size() > 2 && a[0] == '-' && a[1] == '-') {
      std::string val;
      size_t eq = a.find('=');
      if (eq != std::string::npos) {
        flags[a.substr(0, eq)] = a.substr(eq + 1);
        continue;
      }
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        flags[a] = argv[++i];
      } else {
        flags[a] = "true";  // boolean flag
      }
      continue;
    }
    config_path = a;  // positional config file
  }
  if (want_help) {
    print_help();
    return 0;
  }

  Config cfg;
  if (!config_path.empty()) {
    std::string err;
    std::ifstream probe(config_path);
    if (!probe.good()) {
      LOG_WARN("config file not found: " + config_path + " (using defaults)");
    } else if (!load_config_yaml(config_path, cfg, &err)) {
      LOG_ERROR("config: " + err);
      return 1;
    }
  }

  // Environment overrides.
  cfg.host = env_str("RELAY_HOST", cfg.host);
  cfg.port = (int)env_double("RELAY_PORT", cfg.port);
  cfg.api_key = env_str("GPU_API_KEY", cfg.api_key);
  cfg.relay_api_key = env_str("RELAY_API_KEY", cfg.relay_api_key);
  cfg.gpu_host = env_str("GPU_HOST", cfg.gpu_host);
  cfg.gpu_api_port = (int)env_double("GPU_API_PORT", cfg.gpu_api_port);
  cfg.gpu_mac = env_str("GPU_MAC", cfg.gpu_mac);
  cfg.max_keepalive_seconds =
      env_double("RELAY_MAX_KEEPALIVE", cfg.max_keepalive_seconds);
  cfg.verbose = env_str("RELAY_VERBOSE", "") == "true" ? true : cfg.verbose;

  // Values given wrapped in double quotes ("...") are used unquoted.
  auto unquote = [](std::string v) {
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
      v = v.substr(1, v.size() - 2);
    return v;
  };
  auto flag = [&](const std::string& name, std::string* out) {
    auto it = flags.find(name);
    if (it != flags.end()) *out = unquote(it->second);
  };
  auto flag_d = [&](const std::string& name, double* out) {
    auto it = flags.find(name);
    if (it != flags.end()) *out = std::strtod(it->second.c_str(), nullptr);
  };
  auto flag_i = [&](const std::string& name, int* out) {
    auto it = flags.find(name);
    if (it != flags.end()) *out = (int)std::strtoll(it->second.c_str(), nullptr, 10);
  };
  auto flag_b = [&](const std::string& name, bool* out) {
    auto it = flags.find(name);
    if (it != flags.end()) *out = it->second == "true";
  };

  flag("--host", &cfg.host);
  flag_i("--port", &cfg.port);
  flag("--gpu-host", &cfg.gpu_host);
  flag_i("--gpu-port", &cfg.gpu_api_port);
  flag_i("--ssh-port", &cfg.gpu_ssh_port);
  flag("--ssh-user", &cfg.gpu_ssh_user);
  flag("--ssh-key", &cfg.gpu_ssh_key);
  flag("--gpu-mac", &cfg.gpu_mac);
  flag("--api-key", &cfg.api_key);
  flag("--relay-api-key", &cfg.relay_api_key);
  flag("--sleep-command", &cfg.sleep_command);
  flag("--wol-broadcast", &cfg.wol_broadcast);
  flag_i("--wol-port", &cfg.wol_port);
  flag_d("--boot-timeout", &cfg.boot_timeout_seconds);
  flag_d("--wol-interval", &cfg.wol_interval_seconds);
  flag_d("--max-keepalive", &cfg.max_keepalive_seconds);
  flag_d("--min-awake", &cfg.min_awake_seconds);
  flag_d("--connect-timeout", &cfg.connect_timeout);
  flag_d("--request-timeout", &cfg.request_timeout);
  flag_b("--verbose", &cfg.verbose);
  if (flags.count("--no-wait-api")) cfg.wait_for_api = false;
  {
    std::string sm;
    flag("--sleep-mode", &sm);
    if (sm == "external") cfg.sleep_mode = SleepMode::External;
    if (sm == "relay") cfg.sleep_mode = SleepMode::Relay;
    std::string sm2;
    flag("--sleep-method", &sm2);
    if (sm2 == "hibernate") cfg.sleep_method = SleepMethod::Hibernate;
    if (sm2 == "suspend") cfg.sleep_method = SleepMethod::Suspend;
  }
  cfg.gpu_ssh_key = expand_user_path(cfg.gpu_ssh_key);

  net_init();
#ifndef _WIN32
  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
#endif

  Controller ctrl(cfg);
  ctrl.start();

  Server server(cfg, ctrl);
  std::string err;
  if (!server.start(&err)) {
    LOG_ERROR("failed to listen on " + cfg.host + ":" + std::to_string(cfg.port) +
              ": " + err);
    ctrl.stop();
    net_cleanup();
    return 1;
  }

  LOG_INFO("GPU PC Relay Server (C++) listening on " + cfg.host + ":" +
           std::to_string(cfg.port));
  LOG_INFO("proxying to " + cfg.gpu_url() + " (SSH port " +
           std::to_string(cfg.gpu_ssh_port) + ", wake on demand)");
  LOG_INFO("keep-alive: " + std::to_string((int)cfg.max_keepalive_seconds) +
           "s, sleep mode: " + cfg.sleep_mode_name() + ", method: " +
           cfg.sleep_method_name());
  if (!cfg.relay_api_key.empty()) LOG_INFO("relay API key auth: enabled");

  std::thread accept([&] { server.serve(); });

  while (!g_stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(200));
  LOG_INFO("shutting down");
  server.stop();
  ctrl.stop();
  if (accept.joinable()) accept.join();
  net_cleanup();
  return 0;
}
