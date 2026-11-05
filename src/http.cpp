// GPU PC Relay Server — C++ port
#include "http.h"

#include <cctype>
#include <cstdio>
#include <sstream>

namespace relay {

static std::string lower_str(const std::string& s) {
  std::string o = s;
  for (char& c : o) c = (char)std::tolower((unsigned char)c);
  return o;
}

static std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

bool parse_request_head(const std::string& raw, HttpRequest* req, std::string* err) {
  size_t sep = raw.find("\r\n\r\n");
  if (sep == std::string::npos) {
    if (err) *err = "malformed request head";
    return false;
  }
  std::istringstream in(raw.substr(0, sep));
  std::string line;
  if (!std::getline(in, line)) {
    if (err) *err = "empty request";
    return false;
  }
  if (!line.empty() && line.back() == '\r') line.pop_back();
  {
    size_t sp1 = line.find(' ');
    if (sp1 == std::string::npos) {
      if (err) *err = "malformed request line";
      return false;
    }
    size_t sp2 = line.find(' ', sp1 + 1);
    req->method = line.substr(0, sp1);
    if (sp2 == std::string::npos) {
      req->target = line.substr(sp1 + 1);
      req->version = "HTTP/1.1";
    } else {
      req->target = line.substr(sp1 + 1, sp2 - sp1 - 1);
      req->version = line.substr(sp2 + 1);
    }
  }
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) break;
    size_t colon = line.find(':');
    if (colon == std::string::npos) continue;  // ignore obs-fold/odd lines
    std::string k = lower_str(trim(line.substr(0, colon)));
    std::string v = trim(line.substr(colon + 1));
    if (!k.empty()) req->headers.emplace(k, v);
  }
  return true;
}

const char* reason_phrase(int status) {
  switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Unknown";
  }
}

std::string build_response(int status, const HeaderList& headers, const std::string& body) {
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason_phrase(status) + "\r\n";
  for (const auto& kv : headers) out += kv.first + ": " + kv.second + "\r\n";
  out += "\r\n";
  out += body;
  return out;
}

std::string json_escape(const std::string& s) {
  std::string o;
  o.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if ((unsigned char)c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
          o += buf;
        } else
          o.push_back(c);
    }
  }
  return o;
}

}  // namespace relay
