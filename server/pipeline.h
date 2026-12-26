#pragma once

#include "handlers/handler.h"
#include "http/http_response.h"

#include <future>
#include <string>

namespace pipeline {

struct Outbound {
  std::string bytes;
  bool close = false;
};

// Конвейер одного запроса: парсинг -> обработка -> сериализация -> отправка.
// Все четыре стадии выполняются последовательно в одном вызове run() (то есть
// в одном воркере пула). Каждая стадия возвращает std::future, а следующая
// получает future предыдущей и забирает результат через get(). К моменту
// вызова get() future уже готова, поэтому воркер никогда не ждёт задачу,
// которая ещё должна выполниться в этом же пуле.
class RequestPipeline {
public:
  explicit RequestPipeline(ApiHandler& handler) : handler_(handler) {}

  Outbound run(std::string raw) const;

private:
  struct ParsedRequest {
    bool ok = false;
    HttpRequest request;
    std::string error;
  };

  struct SerializedResponse {
    std::string bytes;
    bool close = false;
  };

  std::future<ParsedRequest> parse_stage(std::string raw) const;
  std::future<HttpResponse>
  process_stage(std::future<ParsedRequest> parsed_future) const;
  std::future<SerializedResponse>
  serialize_stage(std::future<HttpResponse> response_future) const;
  std::future<Outbound>
  send_stage(std::future<SerializedResponse> serialized_future) const;

  ApiHandler& handler_;
};

// Аварийный ответ на случай исключения вне обработчика (например, ошибки
// выделения памяти). Реактор отправит его и закроет соединение.
Outbound internal_error();

} // namespace pipeline
