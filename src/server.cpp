// GPU PC Relay Server — C++ port
// HTTP/1.1 server implementation (thread-per-connection).
#include "server.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>
#include <sstream>
#include <thread>

namespace relay {

namespace {

std::string lower_str(const std::string& s) {
  std::string o = s;
  std::transform(o.begin(), o.end(), o.begin(),
                 [](unsigned char ch) { return (char)std::tolower(ch); });
  return o;
}

std::string trim_str(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

const char* kHopByHop[] = {"connection", "keep-alive", "proxy-authenticate",
                           "proxy-authorization", "te", "trailers",
                           "transfer-encoding", "upgrade"};

bool is_hop_by_hop(const std::string& name_lower) {
  for (const char* h : kHopByHop)
    if (name_lower == h) return true;
  return false;
}

// Header names enumerated in the Connection header are also hop-by-hop.
std::set<std::string> connection_listed(const HeaderList& headers) {
  std::set<std::string> out;
  auto range = headers.equal_range("connection");
  for (auto it = range.first; it != range.second; ++it) {
    std::istringstream in(it->second);
    std::string tok;
    while (std::getline(in, tok, ',')) {
      std::string n = lower_str(trim_str(tok));
      if (!n.empty()) out.insert(n);
    }
  }
  return out;
}

// リレーの認証用に、クエリへ付けられた api_key=<リレー用のキー> を取り除く。
// （is_authorized() は ?api_key= でも認証を通すので、そのまま転送すると、リレー用のキーが上流へ漏れる）
std::string strip_relay_key_param(const std::string& target, const std::string& relay_key) {
  if (relay_key.empty()) return target;
  size_t q = target.find('?');
  if (q == std::string::npos) return target;
  std::string out;
  std::istringstream in(target.substr(q + 1));
  std::string part;
  while (std::getline(in, part, '&')) {
    if (part == "api_key=" + relay_key) continue;
    if (!out.empty()) out += '&';
    out += part;
  }
  return out.empty() ? target.substr(0, q) : target.substr(0, q) + "?" + out;
}

bool send_response(socket_t conn, int status, const HeaderList& headers,
                   const std::string& body) {
  std::string out = build_response(status, headers, body);
  return send_all(conn, out.data(), out.size());
}

bool send_json(socket_t conn, int status, const std::string& json,
               const HttpRequest& req) {
  HeaderList h;
  h.emplace("content-type", "application/json");
  for (const auto& kv : cors_headers(req)) h.emplace(kv.first, kv.second);
  return send_response(conn, status, h, json);
}

// Parse "HTTP/1.1 200 OK" + headers. Returns false on malformed.
bool parse_response_head(const std::string& raw, int* status,
                         HeaderList* headers) {
  size_t sep = raw.find("\r\n\r\n");
  if (sep == std::string::npos) return false;
  std::istringstream in(raw.substr(0, sep));
  std::string line;
  if (!std::getline(in, line)) return false;
  if (!line.empty() && line.back() == '\r') line.pop_back();
  std::istringstream sl(line);
  std::string ver, code;
  sl >> ver >> code;
  if (ver.compare(0, 5, "HTTP/") != 0 || code.empty()) return false;
  *status = std::atoi(code.c_str());
  if (*status <= 0) return false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) break;
    size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    headers->emplace(lower_str(trim_str(line.substr(0, colon))),
                     trim_str(line.substr(colon + 1)));
  }
  return true;
}

struct EndGuard {
  Controller& c;
  explicit EndGuard(Controller& c) : c(c) {}
  ~EndGuard() { c.end_request(); }
};

}  // namespace

// --------------------------------------------------------------- auth / CORS

bool is_authorized(const Config& cfg, const HttpRequest& req) {
  if (cfg.relay_api_key.empty()) return true;
  std::string auth = req.header("authorization");
  if (!auth.empty()) {
    if (auth == "Bearer " + cfg.relay_api_key) return true;
    if (auth.size() > 7 && lower_str(auth.substr(0, 7)) == "bearer ") {
      if (trim_str(auth.substr(7)) == cfg.relay_api_key) return true;
    }
  }
  std::string xkey = req.header("x-api-key");
  if (!xkey.empty() && xkey == cfg.relay_api_key) return true;
  std::string qkey = query_param(req.target, "api_key");
  if (!qkey.empty() && qkey == cfg.relay_api_key) return true;
  return false;
}

HeaderList cors_headers(const HttpRequest& req) {
  HeaderList h;
  std::string origin = req.header("origin");
  if (origin.empty()) return h;
  h.emplace("access-control-allow-origin", origin);
  h.emplace("access-control-allow-credentials", "true");
  h.emplace("vary", "Origin, Access-Control-Request-Headers");
  return h;
}

std::string query_param(const std::string& target, const std::string& key) {
  size_t q = target.find('?');
  if (q == std::string::npos) return "";
  std::istringstream in(target.substr(q + 1));
  std::string pair;
  while (std::getline(in, pair, '&')) {
    size_t eq = pair.find('=');
    if (eq == std::string::npos) continue;
    if (pair.substr(0, eq) == key) return pair.substr(eq + 1);
  }
  return "";
}

// ------------------------------------------------------------------- server

bool Server::start(std::string* err) {
  listener_ = sock_listen(cfg_.host, cfg_.port, err);
  return listener_ != RSOCK_INVALID;
}

void Server::stop() {
  // accept() で待っているスレッドは、別スレッドから close() しても起きない。
  // serve() が一定間隔で stop_ を確認して抜け、自分でリスナーを閉じる。
  stop_.store(true);
}

void Server::serve() {
  while (!stop_.load()) {
    if (!sock_wait_readable(listener_, 200)) continue;  // 200ms ごとに停止要求を確認する
    socket_t conn = sock_accept(listener_);
    if (conn == RSOCK_INVALID) continue;
    std::thread([this, conn] { handle_connection(conn); }).detach();
  }
  sock_close(listener_);
  listener_ = RSOCK_INVALID;
}

bool Server::read_request(socket_t conn, HttpRequest* req, std::string* err) {
  std::string buf;
  char tmp[16384];
  sock_set_recv_timeout(conn, 30.0);
  size_t head_end = std::string::npos;
  while (true) {
    head_end = buf.find("\r\n\r\n");
    if (head_end != std::string::npos) break;
    if (buf.size() > kMaxHeaderBytes) {
      *err = "request head too large";
      return false;
    }
    int n = sock_recv(conn, tmp, sizeof(tmp));
    if (n <= 0) {
      *err = n == 0 ? "client closed" : "recv error";
      return false;
    }
    buf.append(tmp, (size_t)n);
  }
  if (!parse_request_head(buf, req, err)) return false;

  // read body (Content-Length only; chunked client bodies are not used)
  size_t have = buf.size() - head_end - 4;
  std::string cl = req->header("content-length");
  if (!cl.empty()) {
    size_t want = (size_t)std::strtoull(cl.c_str(), nullptr, 10);
    if (want > kMaxBodyBytes) {
      *err = "body too large";
      return false;
    }
    req->body = buf.substr(head_end + 4, have);
    while (req->body.size() < want) {
      int n = sock_recv(conn, tmp, sizeof(tmp));
      if (n <= 0) {
        *err = "body recv error";
        return false;
      }
      req->body.append(tmp, (size_t)n);
    }
  }
  return true;
}

void Server::handle_connection(socket_t conn) {
  while (!stop_.load()) {
    HttpRequest req;
    std::string err;
    if (!read_request(conn, &req, &err)) {
      if (err == "request head too large" || err == "body too large") {
        HeaderList h;
        h.emplace("content-type", "application/json");
        send_response(conn, 413, h, "{\"error\":\"request too large\"}");
      }
      break;
    }
    bool close_conn = true;
    dispatch(conn, req, &close_conn);
    if (close_conn) break;
  }
  sock_close(conn);
}

void Server::dispatch(socket_t conn, const HttpRequest& req, bool* close_conn) {
  std::string path = req.path();
  std::string method = req.method;

  // CORS preflight — always open (no auth).
  if (method == "OPTIONS") {
    std::string origin = req.header("origin");
    std::string acrm = req.header("access-control-request-method");
    HeaderList h = cors_headers(req);
    if (!origin.empty() && !acrm.empty()) {
      h.emplace("access-control-allow-methods",
                "GET, POST, PUT, PATCH, DELETE, OPTIONS");
      std::string acrh = req.header("access-control-request-headers");
      h.emplace("access-control-allow-headers", acrh.empty() ? "*" : acrh);
      h.emplace("access-control-max-age", "600");
      send_response(conn, 200, h, "");
      return;
    }
    if (path == "/health" || path == "/api/health") {
      send_response(conn, 200, h, "");
      return;
    }
    send_response(conn, 405, h, "");
    return;
  }

  // Health — no auth.
  if (method == "GET" && (path == "/health" || path == "/api/health")) {
    char buf[128];
    std::snprintf(buf, sizeof(buf),
                  "{\"status\":\"ok\",\"gpu_pc_awake\":%s}",
                  ctrl_.gpu_pc_awake() ? "true" : "false");
    send_json(conn, 200, buf, req);
    return;
  }

  // Status — auth required.
  if (method == "GET" && (path == "/status" || path == "/api/status")) {
    if (!is_authorized(cfg_, req)) {
      HeaderList h;
      h.emplace("www-authenticate", "Bearer");
      h.emplace("content-type", "application/json");
      for (const auto& kv : cors_headers(req)) h.emplace(kv.first, kv.second);
      send_response(conn, 401, h, "{\"error\":\"unauthorized\"}");
      return;
    }
    double idle = ctrl_.idle_seconds();
    double awake = ctrl_.awake_seconds();
    double keep = -1.0;
    if (awake >= 0.0 && cfg_.max_keepalive_seconds > 0) {
      keep = cfg_.max_keepalive_seconds - awake;
      if (keep < 0) keep = 0;
    }
    // Stable storage for the %.1f-then-c_str() temporaries (single-threaded
    // printf evaluation makes the naive form a dangling pointer).
    const std::string keep_s = keep < 0 ? "null" : std::to_string(keep);
    const std::string awake_s = awake < 0 ? "null" : std::to_string(awake);
    char buf[1024];
    std::snprintf(buf, sizeof(buf),
                  "{\"gpu_pc_awake\":%s,\"sleeping\":%s,\"waking\":%s,"
                  "\"in_flight_requests\":%d,\"idle_seconds\":%.1f,"
                  "\"keepalive_seconds\":%s,\"awake_seconds\":%s,"
                  "\"sleep_pending\":%s,"
                  "\"min_awake_seconds\":%.1f,\"max_keepalive_seconds\":%.1f,"
                  "\"sleep_mode\":\"%s\",\"sleep_method\":\"%s\","
                  "\"gpu_host\":\"%s\",\"gpu_api_port\":%d,\"port\":%d}",
                  ctrl_.gpu_pc_awake() ? "true" : "false",
                  ctrl_.sleeping() ? "true" : "false",
                  ctrl_.waking() ? "true" : "false",
                  ctrl_.in_flight(), idle,
                  keep_s.c_str(), awake_s.c_str(),
                  ctrl_.sleep_pending() ? "true" : "false",
                  cfg_.min_awake_seconds, cfg_.max_keepalive_seconds,
                  cfg_.sleep_mode_name().c_str(), cfg_.sleep_method_name().c_str(),
                  json_escape(cfg_.gpu_host).c_str(), cfg_.gpu_api_port, cfg_.port);
    send_json(conn, 200, buf, req);
    return;
  }

  // Wake — auth required.
  if (method == "POST" && (path == "/wake" || path == "/api/wake")) {
    if (!is_authorized(cfg_, req)) {
      HeaderList h;
      h.emplace("www-authenticate", "Bearer");
      h.emplace("content-type", "application/json");
      for (const auto& kv : cors_headers(req)) h.emplace(kv.first, kv.second);
      send_response(conn, 401, h, "{\"error\":\"unauthorized\"}");
      return;
    }
    if (ctrl_.wake_gpu_pc()) {
      send_json(conn, 200, "{\"status\":\"awake\",\"message\":\"GPU PC is awake\"}",
                req);
    } else {
      send_json(conn, 504, "{\"error\":\"GPU PC did not wake in time\"}", req);
    }
    return;
  }

  // Sleep — auth required.
  if (method == "POST" && (path == "/sleep" || path == "/api/sleep")) {
    if (!is_authorized(cfg_, req)) {
      HeaderList h;
      h.emplace("www-authenticate", "Bearer");
      h.emplace("content-type", "application/json");
      for (const auto& kv : cors_headers(req)) h.emplace(kv.first, kv.second);
      send_response(conn, 401, h, "{\"error\":\"unauthorized\"}");
      return;
    }
    bool force = query_param(req.target, "force") == "true";
    std::string outcome = ctrl_.request_sleep(force);
    if (outcome == "done" || outcome == "already_sleeping") {
      send_json(conn, 200, "{\"status\":\"asleep\",\"message\":\"GPU PC is asleep\"}",
                req);
    } else if (outcome == "disabled") {
      // sleep_mode: external（PC 側に任せる）では、リレーはスリープさせない
      send_json(conn, 501,
                "{\"error\":\"Sleep control is disabled (relay.sleep_mode: external)\"}",
                req);
    } else if (outcome == "in_flight") {
      char buf[192];
      std::snprintf(buf, sizeof(buf),
                    "{\"error\":\"requests in flight; retry after they finish "
                    "or use ?force=true\",\"in_flight_requests\":%d}",
                    ctrl_.in_flight());
      send_json(conn, 409, buf, req);
    } else if (outcome == "canceled") {
      // 保留中に GPU PC を使う新しいリクエストが来た。応答待ちの /sleep には 502 を返す
      send_json(conn, 502, "{\"error\":\"Sleep canceled by a new request\"}", req);
    } else {
      send_json(conn, 502, "{\"error\":\"Sleep command failed\"}", req);
    }
    return;
  }

  // Everything else: reverse proxy (auth required).
  if (!is_authorized(cfg_, req)) {
    HeaderList h;
    h.emplace("www-authenticate", "Bearer");
    h.emplace("content-type", "application/json");
    for (const auto& kv : cors_headers(req)) h.emplace(kv.first, kv.second);
    send_response(conn, 401, h, "{\"error\":\"unauthorized\"}");
    return;
  }
  proxy(conn, req);
}

// -------------------------------------------------------------------- proxy

void Server::proxy(socket_t conn, const HttpRequest& req) {
  EndGuard guard(ctrl_);
  ctrl_.begin_request();

  // Wake on demand.
  if (!ctrl_.ensure_awake()) {
    send_json(conn, 503, "{\"error\":\"GPU PC is not awake\"}", req);
    return;
  }

  // Connect, send, and read the response head. A single transparent retry
  // covers listen-backlog overflow (ECONNRESET right after connect under a
  // concurrent burst).
  socket_t up = RSOCK_INVALID;
  int status = 0;
  HeaderList uheaders;
  std::string body_tail;
  bool ok = false;
  for (int attempt = 0; attempt < 2 && !ok; attempt++) {
    up = sock_connect(cfg_.gpu_host, cfg_.gpu_api_port, cfg_.connect_timeout);
    if (up == RSOCK_INVALID) {
      std::string e = sock_last_error() ? std::to_string(sock_last_error()) : "connect failed";
      if (attempt == 0) {
        LOG_DEBUG("upstream connect failed, retrying: " + e);
        continue;
      }
      LOG_WARN("upstream connect failed: " + e);
      send_json(conn, 502,
                "{\"error\":\"GPU PC API is unreachable: " + json_escape(e) + "\"}",
                req);
      return;
    }
    sock_set_recv_timeout(up, cfg_.request_timeout);
    sock_set_send_timeout(up, cfg_.connect_timeout);

    // Build the upstream request.
    std::set<std::string> listed = connection_listed(req.headers);
    std::string head;
    head += req.method + " " + strip_relay_key_param(req.target, cfg_.relay_api_key) + " HTTP/1.1\r\n";
    for (const auto& kv : req.headers) {
      if (is_hop_by_hop(kv.first)) continue;
      if (listed.count(kv.first)) continue;
      if (kv.first == "host" || kv.first == "content-length" ||
          kv.first == "authorization") {
        continue;
      }
      // リレーの認証に使われた X-Api-Key（リレー用のキーと同じ値）は、上流へ漏らさない
      if (kv.first == "x-api-key" && !cfg_.relay_api_key.empty() && kv.second == cfg_.relay_api_key) continue;
      head += kv.first + ": " + kv.second + "\r\n";
    }
    head += "Host: " + cfg_.gpu_host + ":" + std::to_string(cfg_.gpu_api_port) + "\r\n";
    if (!cfg_.api_key.empty()) head += "Authorization: Bearer " + cfg_.api_key + "\r\n";
    if (!req.body.empty())
      head += "Content-Length: " + std::to_string(req.body.size()) + "\r\n";
    head += "Connection: close\r\n\r\n";

    if (!send_all(up, head.data(), head.size()) ||
        (!req.body.empty() && !send_all(up, req.body.data(), req.body.size()))) {
      sock_close(up);
      up = RSOCK_INVALID;
      if (attempt == 0) continue;
      send_json(conn, 502, "{\"error\":\"failed to send the request to the GPU PC\"}",
                req);
      return;
    }

    // Read the upstream response head (idle = request_timeout).
    std::string rbuf;
    char tmp[16384];
    bool head_done = false;
    while (true) {
      size_t sep = rbuf.find("\r\n\r\n");
      if (sep != std::string::npos) {
        head_done = true;
        break;
      }
      if (rbuf.size() > kMaxHeaderBytes) break;
      int n = sock_recv(up, tmp, sizeof(tmp));
      if (n <= 0) break;
      rbuf.append(tmp, (size_t)n);
    }
    size_t head_end2 = rbuf.find("\r\n\r\n");
    if (head_end2 != std::string::npos) body_tail = rbuf.substr(head_end2 + 4);
    if (head_done && parse_response_head(rbuf, &status, &uheaders)) {
      ok = true;
      break;
    }
    sock_close(up);
    up = RSOCK_INVALID;
  }
  if (!ok) {
    LOG_WARN("upstream returned a malformed response head");
    if (up != RSOCK_INVALID) sock_close(up);
    send_json(conn, 502, "{\"error\":\"GPU PC API returned a malformed response\"}",
              req);
    return;
  }

  // Framing.
  enum Mode { CL, CHUNKED, EOF_MODE } mode = EOF_MODE;
  size_t remaining = 0;
  std::string te = uheaders.count("transfer-encoding")
                       ? lower_str(uheaders.find("transfer-encoding")->second)
                       : "";
  if (te.find("chunked") != std::string::npos) {
    mode = CHUNKED;
  } else if (uheaders.count("content-length")) {
    mode = CL;
    remaining = (size_t)std::strtoull(uheaders.find("content-length")->second.c_str(),
                                      nullptr, 10);
  }

  // Forward the response head (drop hop-by-hop, keep framing).
  std::set<std::string> ulisted = connection_listed(uheaders);
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " +
                    (status == 200 ? "OK" : status == 502 ? "Bad Gateway" :
                     status == 503 ? "Service Unavailable" : "Status") + "\r\n";
  for (const auto& kv : uheaders) {
    if (is_hop_by_hop(kv.first)) continue;
    if (ulisted.count(kv.first)) continue;
    out += kv.first + ": " + kv.second + "\r\n";
  }
  if (mode == CHUNKED) out += "Transfer-Encoding: chunked\r\n";
  if (mode != CHUNKED) out += "Connection: close\r\n";
  out += "\r\n";
  if (!send_all(conn, out.data(), out.size())) {
    sock_close(up);
    return;
  }

  // Stream the body incrementally.
  char tmp[16384];
  bool client_gone = false;
  std::string pending = body_tail;
  auto forward = [&](const char* data, size_t len) -> bool {
    return send_all(conn, data, len);
  };

  // CHUNKED: forward RAW chunk frames (size line, payload, CRLF, terminator)
  // so the client sees valid chunked encoding. `idx` = consumed offset in
  // `pending`; returns true when the zero-size terminator was forwarded.
  size_t idx = 0;
  auto parse_chunked = [&]() -> bool {
    while (true) {
      size_t frame_start = idx;
      size_t j = idx;
      bool have = false;
      while (j < pending.size()) {
        if (pending[j] == '\r') {
          if (j + 1 < pending.size()) { have = true; j += 2; break; }
          return false;  // need the '\n'
        }
        j++;
      }
      if (!have) return false;  // size line CRLF not fully buffered
      std::string line = pending.substr(frame_start, j - frame_start - 2);
      unsigned long sz = strtoul(line.c_str(), nullptr, 16);
      if (sz == 0) {
        // Terminator: "0\r\n" + trailers + "\r\n\r\n".
        size_t term = pending.find("\r\n\r\n", j - 2);
        if (term == std::string::npos) return false;  // need trailers
        size_t endt = term + 4;
        if (!forward(pending.data() + frame_start, endt - frame_start)) {
          client_gone = true;
          return false;
        }
        idx = endt;
        return true;
      }
      size_t endf = j + sz + 2;  // size line + payload + trailing CRLF
      if (pending.size() < endf) return false;  // frame incomplete
      if (!forward(pending.data() + frame_start, endf - frame_start)) {
        client_gone = true;
        return false;
      }
      idx = endf;
    }
  };

  bool done = false;
  while (!done && !client_gone) {
    if (mode == CHUNKED) {
      if (parse_chunked()) { done = true; continue; }
      if (idx > 0) pending.erase(0, idx);
      idx = 0;
    } else if (mode == CL) {
      size_t take = remaining < pending.size() ? remaining : pending.size();
      if (take && !forward(pending.data(), take)) { client_gone = true; break; }
      pending.erase(0, take);
      remaining -= take;
      if (remaining == 0) { done = true; continue; }
    }
    int n = sock_recv(up, tmp, sizeof(tmp));
    if (n > 0) {
      if (mode == EOF_MODE) {
        if (!forward(tmp, (size_t)n)) { client_gone = true; break; }
      } else {
        pending.append(tmp, (size_t)n);
      }
      continue;
    }
    if (mode == EOF_MODE) break;
    if (mode == CHUNKED && !pending.empty()) {
      if (!forward(pending.data(), pending.size())) client_gone = true;
      pending.clear();
    }
    LOG_DEBUG("proxy: upstream EOF");
    break;
  }
  if (client_gone) LOG_DEBUG("proxy: client disconnected mid-response");
  sock_close(up);
}

}  // namespace relay

