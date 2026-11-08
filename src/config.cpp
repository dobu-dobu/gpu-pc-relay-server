// GPU PC Relay Server — C++ port
#include "config.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>

#ifndef _WIN32
#include <cstdlib>
#include <unistd.h>
#endif

namespace relay {

static std::string trimmed(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

// Strip a trailing "# comment" (only when # is at line start or preceded by
// whitespace and not inside quotes), then unquote.
static std::string parse_scalar(const std::string& raw) {
  std::string s = trimmed(raw);

  // 引用符で始まる値: 閉じ引用符までが値。閉じ引用符のあとの "# コメント" は無視する。
  //   "abc"            -> abc
  //   "abc"   # memo   -> abc        （以前は引用符が値に残っていた）
  //   "a#b"  # memo    -> a#b
  //   'it''s'          -> it's
  if (!s.empty() && (s[0] == '"' || s[0] == '\'')) {
    const char q = s[0];
    std::string out;
    for (size_t i = 1; i < s.size(); i++) {
      char c = s[i];
      if (q == '"' && c == '\\' && i + 1 < s.size()) {  // ダブルクォート内のエスケープ: \" \\ \n \t
        char n = s[++i];
        out.push_back(n == 'n' ? '\n' : n == 't' ? '\t' : n == 'r' ? '\r' : n);
        continue;
      }
      if (q == '\'' && c == '\'' && i + 1 < s.size() && s[i + 1] == '\'') {  // シングルクォート内の ''
        out.push_back('\'');
        i++;
        continue;
      }
      if (c == q) return out;  // 閉じ引用符
      out.push_back(c);
    }
    // 閉じ引用符がない: 引用符も含めてそのまま扱う（下の通常の処理へ）
  }

  // 引用符なしの値: 空白の直後の "#" から後ろはコメント
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == '#' && (i == 0 || std::isspace((unsigned char)s[i - 1]))) break;
    out.push_back(c);
  }
  return trimmed(out);
}

// Exception-free numeric parsing: the OpenWrt SDK build compiles with
// -fno-exceptions, so std::stod/stoi (which throw on bad input) cannot be
// used here. strtod/strtol report the same outcomes via endptr/errno:
// no conversion => default, leading-number prefix => that number,
// out-of-range => default (matches the throwing behavior on int overflow).
static double parse_double(const std::string& v, double def) {
  const char* p = v.c_str();
  char* end = nullptr;
  double d = std::strtod(p, &end);
  if (end == p) return def;
  return d;
}

static int parse_int(const std::string& v, int def) {
  const char* p = v.c_str();
  char* end = nullptr;
  errno = 0;
  long n = std::strtol(p, &end, 10);
  if (end == p || errno == ERANGE || n < INT32_MIN || n > INT32_MAX)
    return def;
  return static_cast<int>(n);
}

static bool parse_bool(const std::string& v, bool def) {
  std::string s = v;
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return (char)std::tolower(c); });
  if (s == "true" || s == "yes" || s == "on" || s == "1") return true;
  if (s == "false" || s == "no" || s == "off" || s == "0") return false;
  return def;
}

static std::string lower(const std::string& s) {
  std::string o = s;
  std::transform(o.begin(), o.end(), o.begin(),
                 [](unsigned char c) { return (char)std::tolower(c); });
  return o;
}

std::string expand_user_path(const std::string& p) {
  if (p == "~" || p.compare(0, 2, "~/") == 0) {
    const char* home = nullptr;
#ifdef _WIN32
    home = std::getenv("USERPROFILE");
#else
    home = std::getenv("HOME");
#endif
    if (!home) home = "";
    std::string h(home);
    if (p == "~") return h;
    return h + p.substr(1);
  }
  return p;
}

bool load_config_yaml(const std::string& path, Config& cfg, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    if (err) *err = "cannot open config file: " + path;
    return false;
  }
  std::string line, section;
  while (std::getline(in, line)) {
    // skip indented list items / nested maps we don't support
    std::string t = trimmed(line);
    if (t.empty() || t[0] == '#') continue;

    size_t colon = t.find(':');
    if (colon == std::string::npos) continue;
    std::string key = lower(trimmed(t.substr(0, colon)));
    std::string val = parse_scalar(t.substr(colon + 1));

    bool indented = !line.empty() && (line[0] == ' ' || line[0] == '\t');
    if (!indented) {  // section header ("gpu_pc:")
      section = key;
      continue;
    }
    if (val.empty()) continue;  // e.g. "sleep_command:" on its own line

    if (section == "gpu_pc") {
      if (key == "host") cfg.gpu_host = val;
      else if (key == "ssh_port") cfg.gpu_ssh_port = parse_int(val, cfg.gpu_ssh_port);
      else if (key == "ssh_user") cfg.gpu_ssh_user = val;
      else if (key == "ssh_key") cfg.gpu_ssh_key = val;
      else if (key == "api_port") cfg.gpu_api_port = parse_int(val, cfg.gpu_api_port);
      else if (key == "mac_address") cfg.gpu_mac = val;
      else if (key == "api_key") cfg.api_key = val;  // GPU PC 側 API に付与するキー（上流へ Bearer で送る）
      else if (key == "sleep_method") {
        if (val == "hibernate") cfg.sleep_method = SleepMethod::Hibernate;
        else cfg.sleep_method = SleepMethod::Suspend;
      } else if (key == "sleep_command") cfg.sleep_command = val;
      else if (key == "boot_timeout_seconds")
        cfg.boot_timeout_seconds = parse_double(val, cfg.boot_timeout_seconds);
      else if (key == "wol_interval_seconds")
        cfg.wol_interval_seconds = parse_double(val, cfg.wol_interval_seconds);
      else if (key == "wait_for_api") cfg.wait_for_api = parse_bool(val, cfg.wait_for_api);
      else if (key == "wol_broadcast") cfg.wol_broadcast = val;
    } else if (section == "relay") {
      if (key == "port") cfg.port = parse_int(val, cfg.port);
      else if (key == "host") cfg.host = val;
      else if (key == "api_key" || key == "relay_api_key" || key == "key") cfg.relay_api_key = val;  // リレー利用者の認証キー
      else if (key == "max_keepalive_seconds")
        cfg.max_keepalive_seconds = parse_double(val, cfg.max_keepalive_seconds);
      else if (key == "sleep_mode")
        cfg.sleep_mode = (val == "external") ? SleepMode::External : SleepMode::Relay;
      else if (key == "min_awake_seconds")
        cfg.min_awake_seconds = parse_double(val, cfg.min_awake_seconds);
      else if (key == "connect_timeout")
        cfg.connect_timeout = parse_double(val, cfg.connect_timeout);
      else if (key == "request_timeout")
        cfg.request_timeout = parse_double(val, cfg.request_timeout);
    }
  }
  return true;
}

std::string Config::effective_sleep_command() const {
  static const char* kSuspend = "sudo systemctl suspend";
  static const char* kHibernate = "sudo systemctl hibernate";
  std::string custom = trimmed(sleep_command);
  if (!custom.empty()) return custom;
  return sleep_method == SleepMethod::Hibernate ? kHibernate : kSuspend;
}

void log_msg(const char* level, const std::string& msg) {
  std::fprintf(stderr, "[%s] %s\n", level, msg.c_str());
  std::fflush(stderr);
}

}  // namespace relay
