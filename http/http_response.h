#pragma once

#include <map>
#include <string>

struct HttpResponse {
  int status = 200;
  std::string content_type = "application/json";
  std::string body;
  // Дополнительные заголовки, например Allow для 405.
  std::map<std::string, std::string> headers;
  // true — после отправки этого ответа соединение нужно закрыть.
  bool close = false;
};

const char* status_text(int status);
std::string serialize_response(const HttpResponse& resp,
                               bool keep_alive = true);
