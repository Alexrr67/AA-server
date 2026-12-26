#include "http_request.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <iterator>
#include <optional>
#include <string_view>
#include <vector>

namespace {

std::string to_lower(std::string_view input) {
  std::string result;
  result.reserve(input.size());
  std::transform(
      input.begin(), input.end(), std::back_inserter(result),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return result;
}

std::string_view trim_ows(std::string_view input) {
  while (!input.empty() && (input.front() == ' ' || input.front() == '\t')) {
    input.remove_prefix(1);
  }
  while (!input.empty() && (input.back() == ' ' || input.back() == '\t')) {
    input.remove_suffix(1);
  }
  return input;
}

bool is_tchar(unsigned char c) {
  if (std::isalnum(c) != 0) {
    return true;
  }
  switch (c) {
  case '!':
  case '#':
  case '$':
  case '%':
  case '&':
  case '\'':
  case '*':
  case '+':
  case '-':
  case '.':
  case '^':
  case '_':
  case '`':
  case '|':
  case '~':
    return true;
  default:
    return false;
  }
}

bool is_token(std::string_view input) {
  return !input.empty() &&
         std::all_of(input.begin(), input.end(),
                     [](unsigned char c) { return is_tchar(c); });
}

bool is_digits(std::string_view input) {
  return !input.empty() &&
         std::all_of(input.begin(), input.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

// Возвращает nullopt при переполнении size_t. Вызывать только после is_digits.
std::optional<std::size_t> parse_decimal(std::string_view input) {
  std::size_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(input.data(), input.data() + input.size(), value);
  if (ec != std::errc{} || ptr != input.data() + input.size()) {
    return std::nullopt;
  }
  return value;
}

bool has_token(std::string_view header_value, std::string_view wanted) {
  std::size_t start = 0;
  while (start <= header_value.size()) {
    const std::size_t comma = header_value.find(',', start);
    const std::size_t end =
        comma == std::string_view::npos ? header_value.size() : comma;
    const std::string_view token =
        trim_ows(header_value.substr(start, end - start));
    if (to_lower(token) == wanted) {
      return true;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    start = comma + 1;
  }
  return false;
}

bool has_bad_target_char(unsigned char c) {
  return c <= 0x20 || c == 0x7F;
}

} // namespace

std::string HttpRequest::header(std::string_view name) const {
  const auto it = headers.find(to_lower(name));
  return it == headers.end() ? std::string() : it->second;
}

ParseResult parse_request(const std::string& raw, HttpRequest& req) {
  req = HttpRequest{};
  ParseResult result{};

  if (raw.empty()) {
    result.status = ParseStatus::Empty;
    return result;
  }

  // 1. Конец заголовков — только CRLFCRLF. Одиночный LF отвергаем, чтобы
  // запрос не «повис» в ожидании конца заголовков до лимита.
  const std::size_t header_end = raw.find("\r\n\r\n");
  constexpr std::size_t separator_len = 4;
  if (header_end == std::string::npos) {
    for (std::size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '\n' && (i == 0 || raw[i - 1] != '\r')) {
        result.status = ParseStatus::BadHeader;
        return result;
      }
    }
    if (raw.size() > kMaxHeaderBytes) {
      result.status = ParseStatus::PayloadTooLarge;
      return result;
    }
    result.status = ParseStatus::NeedMoreData;
    return result;
  }
  if (header_end > kMaxHeaderBytes) {
    result.status = ParseStatus::PayloadTooLarge;
    return result;
  }

  // Делим блок заголовков на строки. Последняя строка не имеет CRLF: этот
  // CRLF является частью разделителя CRLFCRLF.
  std::vector<std::string_view> lines;
  std::size_t line_start = 0;
  while (line_start <= header_end) {
    std::size_t line_end = raw.find("\r\n", line_start);
    if (line_end == std::string::npos || line_end > header_end) {
      line_end = header_end;
    }
    lines.emplace_back(raw.data() + line_start, line_end - line_start);
    if (line_end == header_end) {
      break;
    }
    line_start = line_end + 2;
  }
  if (lines.empty()) {
    result.status = ParseStatus::BadRequestLine;
    return result;
  }

  // 2. Стартовая строка: METHOD SP request-target SP HTTP-version.
  const std::string_view request_line = lines.front();
  if (request_line.find_first_of("\r\n") != std::string_view::npos) {
    result.status = ParseStatus::BadRequestLine;
    return result;
  }

  const std::size_t first_space = request_line.find(' ');
  const std::size_t second_space =
      first_space == std::string_view::npos
          ? std::string_view::npos
          : request_line.find(' ', first_space + 1);
  if (first_space == std::string_view::npos ||
      second_space == std::string_view::npos ||
      request_line.find(' ', second_space + 1) != std::string_view::npos) {
    result.status = ParseStatus::BadRequestLine;
    return result;
  }

  const std::string_view method = request_line.substr(0, first_space);
  const std::string_view target =
      request_line.substr(first_space + 1, second_space - first_space - 1);
  const std::string_view version = request_line.substr(second_space + 1);
  if (!is_token(method) || target.empty() || target.front() != '/' ||
      target.find('#') != std::string_view::npos ||
      std::any_of(target.begin(), target.end(),
                  [](unsigned char c) { return has_bad_target_char(c); }) ||
      (version != "HTTP/1.1" && version != "HTTP/1.0")) {
    result.status = ParseStatus::BadRequestLine;
    return result;
  }

  req.method = std::string(method);
  req.target = std::string(target);
  const std::size_t question = target.find('?');
  if (question == std::string_view::npos) {
    req.path = std::string(target);
  } else {
    req.path = std::string(target.substr(0, question));
    req.query = std::string(target.substr(question + 1));
  }
  if (req.path.empty() || req.path.front() != '/') {
    result.status = ParseStatus::BadRequestLine;
    return result;
  }
  req.version = std::string(version);

  // 3. Заголовки. Имена приводим к нижнему регистру, повторяющиеся
  // склеиваем через запятую (кроме Content-Length: его дублировать нельзя).
  std::size_t header_count = 0;
  for (std::size_t i = 1; i < lines.size(); ++i) {
    const std::string_view line = lines[i];
    if (line.empty() || line.front() == ' ' || line.front() == '\t' ||
        line.find_first_of("\r\n") != std::string_view::npos) {
      result.status = ParseStatus::BadHeader;
      return result;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
      result.status = ParseStatus::BadHeader;
      return result;
    }
    const std::string_view name = line.substr(0, colon);
    if (!is_token(name)) {
      result.status = ParseStatus::BadHeader;
      return result;
    }
    const std::string_view value = trim_ows(line.substr(colon + 1));
    for (const unsigned char c : value) {
      if ((c < 0x20 && c != '\t') || c == 0x7F) {
        result.status = ParseStatus::BadHeader;
        return result;
      }
    }
    ++header_count;
    if (header_count > kMaxHeaderCount) {
      result.status = ParseStatus::BadHeader;
      return result;
    }
    const std::string lower_name = to_lower(name);
    if (lower_name == "content-length" &&
        req.headers.find(lower_name) != req.headers.end()) {
      result.status = ParseStatus::InvalidContentLength;
      return result;
    }
    const auto [it, inserted] =
        req.headers.emplace(lower_name, std::string(value));
    if (!inserted) {
      it->second += ", ";
      it->second += value;
    }
  }

  // 4. Content-Length и тело. Transfer-Encoding (включая chunked) не
  // поддерживается: API принимает только тело с явным Content-Length.
  if (req.headers.find("transfer-encoding") != req.headers.end()) {
    result.status = ParseStatus::UnsupportedTransferEncoding;
    return result;
  }

  std::size_t content_length = 0;
  const auto cl = req.headers.find("content-length");
  if (cl != req.headers.end()) {
    if (!is_digits(cl->second)) {
      result.status = ParseStatus::InvalidContentLength;
      return result;
    }
    const std::optional<std::size_t> parsed = parse_decimal(cl->second);
    if (!parsed.has_value()) {
      result.status = ParseStatus::PayloadTooLarge;
      return result;
    }
    if (*parsed > kMaxBodyBytes) {
      result.status = ParseStatus::PayloadTooLarge;
      return result;
    }
    content_length = *parsed;
  }

  const std::size_t body_start = header_end + separator_len;
  if (content_length > raw.size() - body_start) {
    result.status = ParseStatus::NeedMoreData;
    return result;
  }
  req.body = raw.substr(body_start, content_length);

  // 5. keep-alive: HTTP/1.1 по умолчанию да, HTTP/1.0 — нет. Заголовок
  // Connection может содержать несколько токенов через запятую.
  const std::string connection = req.header("connection");
  const bool wants_close = has_token(connection, "close");
  const bool wants_keep_alive = has_token(connection, "keep-alive");
  req.keep_alive = (req.version == "HTTP/1.1")
                       ? !wants_close
                       : (wants_keep_alive && !wants_close);

  result.status = ParseStatus::Ok;
  result.consumed = body_start + content_length;
  return result;
}

const char* parse_status_message(ParseStatus status) {
  switch (status) {
  case ParseStatus::Ok:
    return "ok";
  case ParseStatus::Empty:
    return "empty request";
  case ParseStatus::BadRequestLine:
    return "bad request line";
  case ParseStatus::BadHeader:
    return "bad header";
  case ParseStatus::InvalidContentLength:
    return "invalid Content-Length";
  case ParseStatus::UnsupportedTransferEncoding:
    return "Transfer-Encoding is not supported";
  case ParseStatus::PayloadTooLarge:
    return "request is too large";
  case ParseStatus::NeedMoreData:
    return "incomplete request";
  }
  return "unknown error";
}
