#include "http_response.h"

#include <string>
#include <string_view>

const char* status_text(int status) {
  switch (status) {
  case 200:
    return "OK";
  case 201:
    return "Created";
  case 204:
    return "No Content";
  case 400:
    return "Bad Request";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 409:
    return "Conflict";
  case 500:
    return "Internal Server Error";
  default:
    return "Unknown";
  }
}

std::string serialize_response(const HttpResponse& resp, bool keep_alive) {
  std::string out;
  // RFC 9110: ответ 204 не содержит тела, даже если оно случайно не пустое.
  const std::string_view body =
      resp.status == 204 ? std::string_view{} : std::string_view{resp.body};

  out += "HTTP/1.1 ";
  out += std::to_string(resp.status);
  out += " ";
  out += status_text(resp.status);
  out += "\r\n";
  out += "Content-Type: " + resp.content_type + "\r\n";
  out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  for (const auto& [name, value] : resp.headers) {
    out += name + ": " + value + "\r\n";
  }
  out += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
  out += "\r\n";
  out.append(body);
  return out;
}
