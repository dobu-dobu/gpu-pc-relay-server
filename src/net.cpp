// GPU PC Relay Server — C++ port
#ifdef _WIN32
#define _WIN32_WINNT 0x0600  // WSAPoll
#endif
#include "net.h"

#include <cstring>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace relay {

#ifdef _WIN32
void net_init() {
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
}
void net_cleanup() { WSACleanup(); }
static void set_nonblock(socket_t s, bool nb) {
  u_long v = nb ? 1 : 0;
  ioctlsocket(s, FIONBIO, &v);
}
void net_set_nosigpipe() {}
#else
void net_init() {}
void net_cleanup() {}
static void set_nonblock(socket_t s, bool nb) {
  int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return;
  fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
}
#endif

socket_t sock_connect(const std::string& host, int port, double timeout_seconds) {
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  const std::string port_s = std::to_string(port);

  struct addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0) return RSOCK_INVALID;

  socket_t best = RSOCK_INVALID;
  for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
    socket_t s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == RSOCK_INVALID) continue;
    set_nonblock(s, true);
    int rc = ::connect(s, ai->ai_addr, ai->ai_addrlen);
    if (rc == 0) {
      set_nonblock(s, false);
      best = s;
      break;
    }
#ifdef _WIN32
    int err = WSAGetLastError();
    if (err != WSAEWOULDBLOCK) {
      sock_close(s);
      continue;
    }
    WSAPOLLFD p;
    p.fd = s;
    p.events = POLLOUT;
    p.revents = 0;
    int ms = timeout_seconds > 0 ? (int)(timeout_seconds * 1000.0) : -1;
    int pr = WSAPoll(&p, 1, ms);
#else
    int err = errno;
    if (err != EINPROGRESS) {
      sock_close(s);
      continue;
    }
    struct pollfd p;
    p.fd = s;
    p.events = POLLOUT;
    p.revents = 0;
    int ms = timeout_seconds > 0 ? (int)(timeout_seconds * 1000.0) : -1;
    int pr = ::poll(&p, 1, ms);
#endif
    if (pr <= 0) {  // timeout / poll error
      sock_close(s);
      continue;
    }
    int soerr = 0;
    socklen_t len = sizeof(soerr);
    if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soerr), &len) != 0 ||
        soerr != 0) {
      sock_close(s);
      continue;
    }
    set_nonblock(s, false);
    best = s;
    break;
  }
  freeaddrinfo(res);
  return best;
}

bool sock_set_recv_timeout(socket_t s, double seconds) {
#ifdef _WIN32
  DWORD ms = seconds > 0 ? (DWORD)(seconds * 1000.0) : 0;
  return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms)) == 0;
#else
  struct timeval tv;
  tv.tv_sec = (time_t)seconds;
  tv.tv_usec = (long)((seconds - tv.tv_sec) * 1e6);
  return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
#endif
}

bool sock_set_send_timeout(socket_t s, double seconds) {
#ifdef _WIN32
  DWORD ms = seconds > 0 ? (DWORD)(seconds * 1000.0) : 0;
  return setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms)) == 0;
#else
  struct timeval tv;
  tv.tv_sec = (time_t)seconds;
  tv.tv_usec = (long)((seconds - tv.tv_sec) * 1e6);
  return setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
#endif
}

void sock_close(socket_t s) {
  if (s == RSOCK_INVALID) return;
#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif
}

int sock_recv(socket_t s, char* buf, size_t len) {
  int n = (int)::recv(s, buf, (int)len, 0);
  return n;  // -1 error, 0 EOF
}

int64_t sock_send(socket_t s, const void* data, size_t len) {
  int n = (int)::send(s, reinterpret_cast<const char*>(data), (int)len, 0);
  return n;
}

bool send_all(socket_t s, const void* data, size_t len) {
  const char* p = reinterpret_cast<const char*>(data);
  size_t left = len;
  while (left > 0) {
    int n = (int)::send(s, p, left, 0);
    if (n <= 0) return false;
    p += n;
    left -= (size_t)n;
  }
  return true;
}

int sock_last_error() {
#ifdef _WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}

bool sock_is_timeout(int err) {
#ifdef _WIN32
  return err == WSAETIMEDOUT || err == WSAEWOULDBLOCK;
#else
  return err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT;
#endif
}

socket_t sock_listen(const std::string& host, int port, std::string* err) {
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  const std::string port_s = std::to_string(port);

  struct addrinfo* res = nullptr;
  int gai = getaddrinfo(host.empty() ? nullptr : host.c_str(), port_s.c_str(), &hints, &res);
  if (gai != 0) {
    if (err) *err = "cannot resolve " + host + ": " + gai_strerror(gai);
    return RSOCK_INVALID;
  }
  socket_t out = RSOCK_INVALID;
  for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
    socket_t s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == RSOCK_INVALID) continue;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    if (::bind(s, ai->ai_addr, ai->ai_addrlen) != 0) {
#ifdef __APPLE__
      if (ai->ai_family == AF_INET6) {
        sock_close(s);
        continue;  // IPv6 bind may fail on some hosts; IPv4 is enough
      }
#endif
      if (err) *err = "bind failed";
      sock_close(s);
      continue;
    }
    if (::listen(s, 128) != 0) {
      if (err) *err = "listen failed";
      sock_close(s);
      continue;
    }
    out = s;
    break;
  }
  freeaddrinfo(res);
  if (out == RSOCK_INVALID && err && err->empty()) *err = "no usable address for " + host;
  return out;
}

socket_t sock_accept(socket_t listener) {
  return ::accept(listener, nullptr, nullptr);
}

bool sock_wait_readable(socket_t s, int timeout_ms) {
#ifdef _WIN32
  WSAPOLLFD p;
  p.fd = s;
  p.events = POLLRDNORM;
  p.revents = 0;
  return WSAPoll(&p, 1, timeout_ms) > 0;
#else
  struct pollfd p;
  p.fd = s;
  p.events = POLLIN;
  p.revents = 0;
  return ::poll(&p, 1, timeout_ms) > 0;
#endif
}

static bool parse_mac(const std::string& mac, unsigned char out[6]) {
  auto hv = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  size_t pos = 0;
  for (size_t i = 0; i < 6; i++) {
    if (pos + 1 >= mac.size()) return false;
    int h = hv(mac[pos]), l = hv(mac[pos + 1]);
    if (h < 0 || l < 0) return false;
    out[i] = (unsigned char)(h * 16 + l);
    pos += 2;
    if (i < 5) {
      if (pos >= mac.size() || (mac[pos] != ':' && mac[pos] != '-')) return false;
      pos += 1;
    }
  }
  return pos == mac.size();
}

bool wol_send(const std::string& mac, const std::string& host, int port, std::string* err) {
  unsigned char macb[6];
  if (!parse_mac(mac, macb)) {
    if (err) *err = "invalid MAC address: " + mac;
    return false;
  }
  std::vector<unsigned char> packet(6 + 16 * 6, 0xFF);
  for (int i = 0; i < 16; i++)
    for (int j = 0; j < 6; j++) packet[6 + i * 6 + j] = macb[j];

  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  struct addrinfo* res = nullptr;
  const std::string port_s = std::to_string(port);
  if (getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0) {
    if (err) *err = "cannot resolve broadcast host: " + host;
    return false;
  }
  socket_t s = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s == RSOCK_INVALID) {
    freeaddrinfo(res);
    if (err) *err = "UDP socket creation failed";
    return false;
  }
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof(one));
  int sent = -1;
  for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
    sent = (int)::sendto(s, reinterpret_cast<const char*>(packet.data()), (int)packet.size(), 0,
                         ai->ai_addr, ai->ai_addrlen);
    if (sent > 0) break;
  }
  freeaddrinfo(res);
  sock_close(s);
  if (sent <= 0) {
    if (err) *err = "sendto failed (errno " + std::to_string(sock_last_error()) + ")";
    return false;
  }
  return true;
}

}  // namespace relay
