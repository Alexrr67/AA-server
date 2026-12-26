#pragma once

#include "http/http_request.h"
#include "http/http_response.h"
#include "storage/storage.h"

// HTTP-маршрутизация и бизнес-логика API. Класс не хранит состояние, кроме
// ссылки на потокобезопасное хранилище, поэтому его handle() можно вызывать
// из разных рабочих потоков пула одновременно.
class ApiHandler {
public:
  explicit ApiHandler(Storage& storage) : storage_(storage) {}

  HttpResponse handle(const HttpRequest& request) const;

private:
  Storage& storage_;
};
