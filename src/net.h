// GPU PC Relay Server — C++ port
// Minimal socket layer (POSIX + Winsock). No third-party dependencies.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
#define RSOCK_INVALID INVALID_SOCKET
#else
#include <sys/socket.h>
#include <sys/types.h>
using socket_t = int;
#define RSOCK_INVALID (-1)
#endif

namespace relay {

void net_init();      // WSAStartup on Windows, no-op elsewhere
void net_cleanup();

// Blocking connect with timeout. Returns RSOCK_INVALID on failure.
socket_t sock_connect(const std::string& host, int port, double timeout_seconds);

bool sock_set_recv_timeout(socket_t s, double seconds);
bool sock_set_send_timeout(socket_t s, double seconds);
void sock_close(socket_t s);

// returns bytes read, 0 on EOF, -1 on error (check sock_is_timeout / sock_last_error)
int sock_recv(socket_t s, char* buf, size_t len);
// returns bytes written, -1 on error
int64_t sock_send(socket_t s, const void* data, size_t len);
bool send_all(socket_t s, const void* data, size_t len);

int sock_last_error();
bool sock_is_timeout(int err);

// Listening socket on host:port (SO_REUSEADDR). RSOCK_INVALID on failure (err set).
socket_t sock_listen(const std::string& host, int port, std::string* err);
socket_t sock_accept(socket_t listener);  // RSOCK_INVALID on error/shutdown
// Wait until a connection is pending on the listener (true) or timeout_ms elapses (false).
// accept() blocked in another thread is NOT woken by close(), so serve loops poll with a timeout.
bool sock_wait_readable(socket_t s, int timeout_ms);

// Wake-on-LAN magic packet: 0xFFFFFFFFFFFF + MAC*16, UDP to host:port.
bool wol_send(const std::string& mac, const std::string& host, int port, std::string* err);

}  // namespace relay
