// GPU PC Relay Server — C++ port
// Minimal HTTP/1.1 message parsing/serialization (request line, headers, body).
#pragma once

#include <map>
#include <string>

namespace relay {

using HeaderList = std::multimap<std::string, std::string>;  // keys lowercase

struct HttpRequest {
  std::string method;
  std::string target;  // path?query
  std::string version;
  HeaderList headers;
  std::string body;

  std::string header(const std::string& key_lower) const {
    auto it = headers.find(key_lower);
    return it == headers.end() ? std::string() : it->second;
  }
  std::string path() const {
    size_t q = target.find('?');
    return q == std::string::npos ? target : target.substr(0, q);
  }
};

// HTTP/1.1 header size guard
constexpr size_t kMaxHeaderBytes = 64u * 1024u;
constexpr size_t kMaxBodyBytes = 64u * 1024u * 1024u;

// Parse "METHOD TARGET VERSION\r\nheaders\r\n\r\n" (headers only; body handled
// by the caller via Content-Length). Returns false on a malformed request.
bool parse_request_head(const std::string& raw, HttpRequest* req, std::string* err);

const char* reason_phrase(int status);

// Serialize a complete non-streaming response.
std::string build_response(int status, const HeaderList& headers, const std::string& body);

std::string json_escape(const std::string& s);

}  // namespace relay
