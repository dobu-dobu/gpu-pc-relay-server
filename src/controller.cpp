// GPU PC Relay Server — C++ port
#include "controller.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "net.h"

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

namespace relay {

static long long now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// ---------------------------------------------------------------- probes

bool Controller::probe_ssh() const {
  socket_t s = sock_connect(cfg_.gpu_host, cfg_.gpu_ssh_port, 3.0);
  if (s == RSOCK_INVALID) return false;
  sock_close(s);
  return true;
}

bool Controller::probe_api() const {
  socket_t s = sock_connect(cfg_.gpu_host, cfg_.gpu_api_port, 3.0);
  if (s == RSOCK_INVALID) return false;
  sock_close(s);
  return true;
}

// ---------------------------------------------------------------- state

void Controller::set_awake(bool v) {
  bool was = awake_.exchange(v);
  if (v && !was) {
    awake_since_ms_.store(now_ms());
    last_activity_ms_.store(now_ms());
  } else if (!v && was) {
    awake_since_ms_.store(0);
  }
}

double Controller::idle_seconds() const {
  return (now_ms() - last_activity_ms_.load()) / 1000.0;
}

double Controller::awake_seconds() const {
  if (!awake_.load()) return -1.0;
  return (now_ms() - awake_since_ms_.load()) / 1000.0;
}

void Controller::begin_request() {
  in_flight_.fetch_add(1);
  last_activity_ms_.store(now_ms());
  sleep_cancel_.store(true);  // cancel a grace-sleep in progress
}

void Controller::end_request() {
  in_flight_.fetch_sub(1);
  last_activity_ms_.store(now_ms());
}

// ---------------------------------------------------------------- wake

bool Controller::boot_gpu_pc() {
  if (probe_ssh()) {
    LOG_INFO("GPU PC is already up (SSH port responds)");
    api_wait_done_.store(true);
    set_awake(true);
    return true;
  }
  LOG_INFO("GPU PC is down; sending Wake-on-LAN to " + cfg_.gpu_mac + " via " + cfg_.wol_broadcast);
  using fsecs = std::chrono::duration<double>;
  auto wake_start = std::chrono::steady_clock::now();
  auto deadline = wake_start + fsecs(cfg_.boot_timeout_seconds);
  auto next_wol = std::chrono::time_point<std::chrono::steady_clock, fsecs>(
      wake_start);

  bool up = false;
  int sent = 0;
  while (std::chrono::steady_clock::now() < deadline && !shutdown_.load()) {
    if (std::chrono::steady_clock::now() >= next_wol) {
      std::string err;
      std::string bhost = cfg_.wol_broadcast;
      size_t c = bhost.rfind(':');
      int bport = cfg_.wol_port;
      if (c != std::string::npos) {
        bport = std::atoi(bhost.c_str() + c + 1);
        bhost = bhost.substr(0, c);
      }
      if (!wol_send(cfg_.gpu_mac, bhost, bport, &err)) {
        LOG_ERROR("WOL send failed: " + err);
        if (sent == 0) return false;  // likely a config error (MAC etc.); it will never boot
      } else {
        ++sent;
        LOG_INFO("WOL packet sent to GPU PC (#" + std::to_string(sent) + ")");
      }
      if (cfg_.wol_interval_seconds > 0)
        next_wol += fsecs(cfg_.wol_interval_seconds);
      else
        next_wol = deadline;  // send once
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    socket_t s = sock_connect(cfg_.gpu_host, cfg_.gpu_ssh_port, 1.5);
    if (s != RSOCK_INVALID) {
      sock_close(s);
      up = true;
      break;
    }
  }
  if (!up) {
    set_awake(false);
    LOG_WARN("GPU PC did not wake up in time (" + std::to_string(sent) + " WOL packets sent)");
    return false;
  }
  double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - wake_start).count();
  LOG_INFO("GPU PC is reachable (SSH port " + std::to_string(cfg_.gpu_ssh_port) + ") after " +
           std::to_string((long long)took) + "s");

  if (cfg_.wait_for_api) {
    auto api_deadline = deadline;
    bool api_ok = false;
    while (std::chrono::steady_clock::now() < api_deadline && !shutdown_.load()) {
      socket_t s = sock_connect(cfg_.gpu_host, cfg_.gpu_api_port, 1.5);
      if (s != RSOCK_INVALID) {
        sock_close(s);
        api_ok = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (!api_ok)
      LOG_WARN("GPU PC API (port " + std::to_string(cfg_.gpu_api_port) +
               ") did not respond within the boot timeout; continuing");
  }
  api_wait_done_.store(true);
  set_awake(true);
  last_activity_ms_.store(now_ms());  // 起動直後にアイドル判定で即スリープしないようにする
  LOG_INFO("GPU PC is awake");
  return true;
}

bool Controller::wake_gpu_pc() {
  while (!shutdown_.load()) {
    // Python parity: awake + api done + not sleeping. (is_ready() is false
    // for the sleep-transition case handled below, so don't use it here.)
    if (api_wait_done_.load() && gpu_pc_awake() && !sleeping_.load()) return true;

    {
      std::unique_lock<std::mutex> lk(mu_);
      if (!cfg_.manages_sleep()) {
        lk.unlock();
        bool ok = probe_api();
        if (ok) {
          api_wait_done_.store(true);
          set_awake(true);
        }
        return ok;
      }
      if (sleeping_.load()) {
        lk.unlock();
        LOG_INFO("Wake requested while sleep is in progress; waiting for it to finish");
        std::this_thread::sleep_for(std::chrono::seconds(1));
        continue;
      }
      if (waking_.load()) {
        std::thread::id me = std::this_thread::get_id();
        if (leader_ == me) {
          lk.unlock();
          std::this_thread::sleep_for(std::chrono::seconds(1));
          continue;
        }
        LOG_INFO("Wake already in progress (leader thread); waiting for it to finish");
        bool done = cv_.wait_for(lk, std::chrono::seconds(90), [&] {
          return shutdown_.load() || !waking_.load();
        });
        lk.unlock();
        if (shutdown_.load()) return false;
        if (!done) {
          LOG_WARN("Wake wait timed out (90s); probing API directly");
          bool ok = probe_api();
          if (ok) {
            api_wait_done_.store(true);
            set_awake(true);
          }
          return ok;
        }
        continue;
      }
      // become leader
      waking_.store(true);
      api_wait_done_.store(false);
      leader_ = std::this_thread::get_id();
    }

    bool ok = boot_gpu_pc();
    {
      std::lock_guard<std::mutex> lk(mu_);
      waking_.store(false);
      leader_ = std::thread::id();
      cv_.notify_all();
    }
    return ok;
  }
  return false;
}

// ---------------------------------------------------------------- sleep

bool Controller::try_start_sleep(bool force) {
  std::lock_guard<std::mutex> lk(mu_);
  if (in_flight_.load() > 0 && !force) return false;
  sleeping_.store(true);
  return true;
}

int Controller::run_ssh(const std::string& command, std::string* output) {
  const std::string target = cfg_.gpu_ssh_user + "@" + cfg_.gpu_host;
  const std::string key = expand_user_path(cfg_.gpu_ssh_key);
  const std::string port = std::to_string(cfg_.gpu_ssh_port);
  const int kTimeoutMs = 30000;

#ifdef _WIN32
  std::string cl = "ssh -o ConnectTimeout=5 -o StrictHostKeyChecking=accept-new -o BatchMode=yes -p ";
  cl += port + " -i \"" + key + "\" " + target + " \"" + command + "\"";

  SECURITY_ATTRIBUTES sa;
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  sa.lpSecurityDescriptor = nullptr;
  HANDLE r = nullptr, w = nullptr;
  if (!CreatePipe(&r, &w, &sa, 0)) return -1;
  SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOA si;
  std::memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  si.hStdError = w;
  si.hStdOutput = w;

  PROCESS_INFORMATION pi;
  std::memset(&pi, 0, sizeof(pi));
  std::vector<char> mutable_cl(cl.begin(), cl.end());
  mutable_cl.push_back('\0');
  BOOL ok = CreateProcessA(nullptr, mutable_cl.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  CloseHandle(w);
  if (!ok) {
    CloseHandle(r);
    *output = "failed to launch ssh.exe (is Win32-OpenSSH installed?)";
    return -1;
  }

  std::string out;
  DWORD t0 = GetTickCount();
  for (;;) {
    char buf[4096];
    DWORD avail = 0;
    if (PeekNamedPipe(r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      DWORD got = 0;
      if (ReadFile(r, buf, sizeof(buf), &got, nullptr) && got > 0) out.append(buf, got);
    }
    DWORD res = WaitForSingleObject(pi.hProcess, 50);
    if (res == WAIT_OBJECT_0) break;
    if (shutdown_.load() || (LONG)(GetTickCount() - t0) > kTimeoutMs) {
      TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 1000);
      CloseHandle(pi.hProcess);
      CloseHandle(pi.hThread);
      CloseHandle(r);
      *output = out;
      return -1;  // timed out
    }
  }
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  // drain remaining output
  for (;;) {
    char buf[4096];
    DWORD avail = 0, got = 0;
    if (PeekNamedPipe(r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      if (ReadFile(r, buf, sizeof(buf), &got, nullptr) && got > 0) out.append(buf, got);
    } else
      break;
  }
  CloseHandle(r);
  *output = out;
  return (int)code;
#else
  int fds[2];
  if (pipe(fds) != 0) return -1;
  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return -1;
  }
  if (pid == 0) {
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[0]);
    close(fds[1]);
    execlp("ssh", "ssh", "-o", "ConnectTimeout=5", "-o", "StrictHostKeyChecking=accept-new",
           "-o", "BatchMode=yes", "-p", port.c_str(), "-i", key.c_str(), target.c_str(),
           command.c_str(), (char*)nullptr);
    _exit(127);
  }
  close(fds[1]);
  std::string out;
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTimeoutMs);
  int status = -1;
  bool timed_out = false;
  for (;;) {
    char buf[4096];
    ssize_t n = read(fds[0], buf, sizeof(buf));
    if (n > 0) {
      out.append(buf, (size_t)n);
      continue;
    }
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      // final drain
      for (;;) {
        n = read(fds[0], buf, sizeof(buf));
        if (n > 0)
          out.append(buf, (size_t)n);
        else
          break;
      }
      break;
    }
    if (shutdown_.load() || std::chrono::steady_clock::now() > deadline) {  // 時間切れ、または終了要求
      timed_out = true;
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  close(fds[0]);
  *output = out;
  if (timed_out) return -1;
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  return -1;
#endif
}

bool Controller::wait_until_down(double timeout_seconds) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_seconds);
  while (!shutdown_.load() && std::chrono::steady_clock::now() < deadline) {
    socket_t s = sock_connect(cfg_.gpu_host, cfg_.gpu_ssh_port, 1.5);
    if (s == RSOCK_INVALID) return true;
    sock_close(s);
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  return false;
}

bool Controller::sleep_gpu_pc(bool force) {
  if (!cfg_.manages_sleep()) {
    LOG_WARN("Sleep requested but relay.sleep_mode is external");
    return false;
  }
  if (!awake_.load()) {
    LOG_INFO("GPU PC is already asleep");
    return true;
  }
  if (!try_start_sleep(force)) {
    LOG_WARN("Sleep refused: " + std::to_string(in_flight_.load()) + " request(s) in flight");
    return false;
  }
  LOG_INFO("Sending sleep command to " + cfg_.gpu_ssh_user + "@" + cfg_.gpu_host +
           " over SSH port " + std::to_string(cfg_.gpu_ssh_port));
  std::string out;
  int rc = run_ssh(cfg_.effective_sleep_command(), &out);
  bool ok = false;
  // rc==255: SSH connection dropped (the machine went to sleep mid-session) —
  // treat like success. rc==-1 (timeout): command likely fired; verify power state.
  if (rc == 0 || rc == 255) {
    ok = wait_until_down(60.0);
    if (ok) {
      set_awake(false);
      api_wait_done_.store(false);
      LOG_INFO("GPU PC put to sleep");
    } else {
      LOG_WARN("GPU PC is still reachable after sleep command");
    }
  } else if (rc < 0) {
    LOG_INFO("Sleep command did not return in time; verifying power state");
    ok = wait_until_down(60.0);
    if (ok) {
      set_awake(false);
      api_wait_done_.store(false);
      LOG_INFO("GPU PC put to sleep");
    } else {
      LOG_WARN("GPU PC is still reachable after sleep command");
    }
  } else {
    LOG_WARN("Sleep command failed (exit " + std::to_string(rc) + ")");
    if (!out.empty()) LOG_WARN("ssh output: " + out.substr(0, 200));
  }
  {
    std::lock_guard<std::mutex> lk(mu_);
    sleeping_.store(false);
    cv_.notify_all();
  }
  return ok;
}

std::string Controller::request_sleep(bool force) {
  if (!cfg_.manages_sleep()) return "disabled";
  if (!awake_.load()) return "already_sleeping";
  if (in_flight_.load() > 0 && !force) return "in_flight";

  // 猶予の待機中も、実行中も、「保留中」として /status に出す。
  // 複数の /sleep が重なっても数えられるよう、フラグではなくカウンタにする。
  sleep_pending_.fetch_add(1);
  struct PendingGuard {
    std::atomic<int>& n;
    ~PendingGuard() { n.fetch_sub(1); }
  } pending_guard{sleep_pending_};

  if (cfg_.min_awake_seconds > 0) {
    double a = awake_seconds();
    if (a >= 0 && a < cfg_.min_awake_seconds) {
      double wait_s = cfg_.min_awake_seconds - a;
      LOG_INFO("Grace period: waiting " + std::to_string((long long)wait_s) +
               "s before sleeping (min_awake_seconds)");
      sleep_cancel_.store(false);
      auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(wait_s);
      while (std::chrono::steady_clock::now() < deadline && !shutdown_.load()) {
        if (sleep_cancel_.load()) return "canceled";
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
      if (sleep_cancel_.load()) return "canceled";
    }
  }
  if (in_flight_.load() > 0 && !force) return "canceled";

  bool done = sleep_gpu_pc(force);
  return done ? "done" : "failed";
}

// ---------------------------------------------------------------- background

void Controller::wake_checker_loop() {
  while (!shutdown_.load()) {
    bool alive = probe_ssh();
    bool was = awake_.load();
    if (alive != was) LOG_INFO("GPU PC " + std::string(alive ? "is up" : "is down") +
                               " (SSH port probe)");
    set_awake(alive);
    if (alive && !api_wait_done_.load()) {
      socket_t s = sock_connect(cfg_.gpu_host, cfg_.gpu_api_port, 1.5);
      if (s != RSOCK_INVALID) {
        sock_close(s);
        api_wait_done_.store(true);
      }
    }
    if (!alive) api_wait_done_.store(false);
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::seconds(alive ? 10 : 30),
                 [&] { return shutdown_.load(); });
  }
}

void Controller::keepalive_loop() {
  while (!shutdown_.load()) {
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait_for(lk, std::chrono::seconds(60), [&] { return shutdown_.load(); });
    }  // ここでロックを解放する。sleep_gpu_pc() → try_start_sleep() が同じ mu_ を取るので、
       // 保持したまま呼ぶと自己デッドロックする（std::mutex は同じスレッドから再度ロックできない）。
    if (shutdown_.load()) break;
    if (!cfg_.manages_sleep()) continue;
    if (!awake_.load() || sleeping_.load() || waking_.load()) continue;
    if (in_flight_.load() > 0) continue;
    if (idle_seconds() > cfg_.max_keepalive_seconds) {
      LOG_INFO("Idle for " + std::to_string((long long)idle_seconds()) +
               "s (max_keepalive_seconds exceeded); auto-sleeping GPU PC");
      sleep_gpu_pc(false);
    }
  }
}

void Controller::start() {
  last_activity_ms_.store(now_ms());
  wake_checker_ = std::thread([this] { wake_checker_loop(); });
  if (cfg_.manages_sleep()) keepalive_ = std::thread([this] { keepalive_loop(); });
}

void Controller::stop() {
  shutdown_.store(true);
  cv_.notify_all();
  if (wake_checker_.joinable()) wake_checker_.join();
  if (keepalive_.joinable()) keepalive_.join();
}

}  // namespace relay
