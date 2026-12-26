#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>

// Ограничения нужны и парсеру, и сетевому слою: реактор не должен
// бесконечно копить байты от медленного или вредного клиента.
inline constexpr std::size_t kMaxHeaderBytes = 16 * 1024;
inline constexpr std::size_t kMaxBodyBytes = 1024 * 1024;
inline constexpr std::size_t kMaxHeaderCount = 100;

// Чем закончился разбор запроса.
enum class ParseStatus {
  Ok,    // запрос разобран
  Empty, // пришла пустая строка
  BadRequestLine, // стартовая строка не "МЕТОД ПУТЬ ВЕРСИЯ"
  BadHeader,            // некорректный заголовок
  InvalidContentLength, // Content-Length не число или задан дважды
  UnsupportedTransferEncoding, // chunked и другие TE не поддерживаются
  PayloadTooLarge, // превышен лимит заголовков или тела
  NeedMoreData, // запрос пришёл не целиком
};

struct HttpRequest {
  std::string method;  // GET, POST ...
  std::string target;  // исходный request-target
  std::string path;    // /health, /items/42 (без query)
  std::string query;   // offset=0&limit=100 (без '?')
  std::string version; // HTTP/1.1 или HTTP/1.0
  std::map<std::string, std::string> headers; // ключи в нижнем регистре
  std::string body;                           // тело запроса (JSON)
  bool keep_alive = false; // можно ли использовать соединение дальше

  // Значение заголовка по имени (регистр не важен). Пусто, если нет.
  std::string header(std::string_view name) const;
};

struct ParseResult {
  ParseStatus status = ParseStatus::Empty;
  std::size_t consumed = 0; // сколько байт от начала raw занимает запрос
};

// Разбирает один HTTP-запрос из начала raw. Лишние байты после запроса не
// ошибка: они могут быть началом следующего запроса (HTTP pipelining).
ParseResult parse_request(const std::string& raw, HttpRequest& req);

// Текст причины ошибки (для тела ответа 400).
const char* parse_status_message(ParseStatus status);
