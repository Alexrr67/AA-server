#include "handlers/handler.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

namespace {

using json = nlohmann::json;

HttpResponse make_error(int status, std::string message,
                        std::string allow = {}) {
  HttpResponse response;
  response.status = status;
  response.body = json{{"error", std::move(message)}}.dump();
  if (!allow.empty()) {
    response.headers["Allow"] = std::move(allow);
  }
  return response;
}

HttpResponse make_json(int status, const json& body) {
  HttpResponse response;
  response.status = status;
  response.body = body.dump();
  return response;
}

json item_to_json(const Item& item) {
  return json{{"id", item.id},
              {"name", item.name},
              {"value", item.value},
              {"version", item.version}};
}

std::optional<json> parse_json_object(const std::string& body,
                                      std::string& error) {
  const json parsed = json::parse(body, nullptr, false);
  if (parsed.is_discarded()) {
    error = "invalid JSON";
    return std::nullopt;
  }
  if (!parsed.is_object()) {
    error = "JSON body must be an object";
    return std::nullopt;
  }
  return parsed;
}

bool json_to_int64(const json& value, std::int64_t& out) {
  if (!value.is_number_integer()) {
    return false;
  }
  try {
    if (value.is_number_unsigned()) {
      const std::uint64_t parsed = value.get<std::uint64_t>();
      if (parsed > static_cast<std::uint64_t>(
                       std::numeric_limits<std::int64_t>::max())) {
        return false;
      }
      out = static_cast<std::int64_t>(parsed);
    } else {
      out = value.get<std::int64_t>();
    }
  } catch (const json::exception&) {
    return false;
  }
  return true;
}

bool json_to_uint64(const json& value, std::uint64_t& out) {
  if (!value.is_number_integer()) {
    return false;
  }
  try {
    if (value.is_number_unsigned()) {
      out = value.get<std::uint64_t>();
    } else {
      const std::int64_t signed_value = value.get<std::int64_t>();
      if (signed_value < 0) {
        return false;
      }
      out = static_cast<std::uint64_t>(signed_value);
    }
  } catch (const json::exception&) {
    return false;
  }
  return true;
}

bool read_name(const json& object, std::string& name, std::string& error) {
  const auto it = object.find("name");
  if (it == object.end()) {
    error = "field 'name' is required";
    return false;
  }
  if (!it->is_string()) {
    error = "field 'name' must be a string";
    return false;
  }
  name = it->get<std::string>();
  return true;
}

bool read_value(const json& object, std::int64_t& value, std::string& error) {
  const auto it = object.find("value");
  if (it == object.end()) {
    error = "field 'value' is required";
    return false;
  }
  if (!json_to_int64(*it, value)) {
    error = "field 'value' must be an integer";
    return false;
  }
  return true;
}

bool read_optional_version(const json& object,
                           std::optional<std::uint64_t>& version,
                           std::string& error) {
  const auto it = object.find("version");
  if (it == object.end()) {
    version.reset();
    return true;
  }
  std::uint64_t parsed = 0;
  if (!json_to_uint64(*it, parsed)) {
    error = "field 'version' must be a non-negative integer";
    return false;
  }
  version = parsed;
  return true;
}

bool parse_size_field(std::string_view value, std::size_t& out) {
  if (value.empty()) {
    return false;
  }
  for (const char c : value) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  std::size_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (ec != std::errc{} || ptr != value.data() + value.size()) {
    return false;
  }
  out = parsed;
  return true;
}

struct ListQuery {
  std::size_t offset = 0;
  std::size_t limit = 100;
};

bool parse_list_query(std::string_view query, ListQuery& result,
                      std::string& error) {
  std::size_t start = 0;
  while (start <= query.size()) {
    const std::size_t ampersand = query.find('&', start);
    const std::size_t end =
        ampersand == std::string_view::npos ? query.size() : ampersand;
    const std::string_view pair = query.substr(start, end - start);
    if (!pair.empty()) {
      const std::size_t equals = pair.find('=');
      const std::string_view key = pair.substr(0, equals);
      const std::string_view value = equals == std::string_view::npos
                                         ? std::string_view{}
                                         : pair.substr(equals + 1);
      if (key == "offset" || key == "limit") {
        std::size_t parsed = 0;
        if (!parse_size_field(value, parsed)) {
          error =
              key == "offset"
                  ? "query parameter 'offset' must be a non-negative integer"
                  : "query parameter 'limit' must be a non-negative integer";
          return false;
        }
        if (key == "offset") {
          result.offset = parsed;
        } else {
          result.limit = parsed;
        }
      }
      // Неизвестные query-параметры не участвуют в API и игнорируются.
    }
    if (ampersand == std::string_view::npos) {
      break;
    }
    start = ampersand + 1;
  }
  return true;
}

std::optional<std::uint64_t> parse_id(std::string_view value) {
  if (value.empty()) {
    return std::nullopt;
  }
  for (const char c : value) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
  }
  std::uint64_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (ec != std::errc{} || ptr != value.data() + value.size()) {
    return std::nullopt;
  }
  return parsed;
}

HttpResponse update_response(const UpdateResult& result) {
  switch (result.status) {
  case UpdateStatus::Ok:
    return make_json(200, item_to_json(result.item));
  case UpdateStatus::NotFound:
    return make_error(404, "item not found");
  case UpdateStatus::VersionConflict:
    return make_error(409, "version conflict");
  case UpdateStatus::ValueOverflow:
    return make_error(400, "value is out of int64 range");
  }
  return make_error(500, "unexpected storage result");
}

HttpResponse handle_list(const HttpRequest& request, Storage& storage) {
  ListQuery query;
  std::string error;
  if (!parse_list_query(request.query, query, error)) {
    return make_error(400, std::move(error));
  }

  json items = json::array();
  for (const Item& item : storage.list(query.offset, query.limit)) {
    items.push_back(item_to_json(item));
  }
  return make_json(200, items);
}

HttpResponse handle_create(const HttpRequest& request, Storage& storage) {
  std::string error;
  const std::optional<json> body = parse_json_object(request.body, error);
  if (!body.has_value()) {
    return make_error(400, std::move(error));
  }

  std::string name;
  std::int64_t value = 0;
  if (!read_name(*body, name, error)) {
    return make_error(400, std::move(error));
  }
  if (!read_value(*body, value, error)) {
    return make_error(400, std::move(error));
  }
  return make_json(201, item_to_json(storage.create(std::move(name), value)));
}

HttpResponse handle_replace(std::uint64_t id, const HttpRequest& request,
                            Storage& storage) {
  std::string error;
  const std::optional<json> body = parse_json_object(request.body, error);
  if (!body.has_value()) {
    return make_error(400, std::move(error));
  }

  std::string name;
  std::int64_t value = 0;
  std::optional<std::uint64_t> version;
  if (!read_name(*body, name, error)) {
    return make_error(400, std::move(error));
  }
  if (!read_value(*body, value, error)) {
    return make_error(400, std::move(error));
  }
  if (!read_optional_version(*body, version, error)) {
    return make_error(400, std::move(error));
  }
  return update_response(storage.replace(id, std::move(name), value, version));
}

HttpResponse handle_patch(std::uint64_t id, const HttpRequest& request,
                          Storage& storage) {
  std::string error;
  const std::optional<json> body = parse_json_object(request.body, error);
  if (!body.has_value()) {
    return make_error(400, std::move(error));
  }

  std::optional<std::string> name;
  std::optional<std::int64_t> value;
  std::optional<std::uint64_t> version;
  const auto name_it = body->find("name");
  if (name_it != body->end()) {
    if (!name_it->is_string()) {
      return make_error(400, "field 'name' must be a string");
    }
    name = name_it->get<std::string>();
  }
  const auto value_it = body->find("value");
  if (value_it != body->end()) {
    std::int64_t parsed = 0;
    if (!json_to_int64(*value_it, parsed)) {
      return make_error(400, "field 'value' must be an integer");
    }
    value = parsed;
  }
  if (!read_optional_version(*body, version, error)) {
    return make_error(400, std::move(error));
  }
  return update_response(storage.patch(id, name, value, version));
}

HttpResponse handle_increment(std::uint64_t id, const HttpRequest& request,
                              Storage& storage) {
  std::string error;
  const std::optional<json> body = parse_json_object(request.body, error);
  if (!body.has_value()) {
    return make_error(400, std::move(error));
  }
  const auto delta_it = body->find("delta");
  if (delta_it == body->end()) {
    return make_error(400, "field 'delta' is required");
  }
  std::int64_t delta = 0;
  if (!json_to_int64(*delta_it, delta)) {
    return make_error(400, "field 'delta' must be an integer");
  }
  return update_response(storage.increment(id, delta));
}

} // namespace

HttpResponse ApiHandler::handle(const HttpRequest& request) const {
  if (request.path == "/health") {
    if (request.method != "GET") {
      return make_error(405, "method not allowed", "GET");
    }
    return make_json(200, json{{"status", "ok"}});
  }

  if (request.path == "/items") {
    if (request.method == "GET") {
      return handle_list(request, storage_);
    }
    if (request.method == "POST") {
      return handle_create(request, storage_);
    }
    return make_error(405, "method not allowed", "GET, POST");
  }

  if (request.path.rfind("/items/", 0) != 0) {
    return make_error(404, "not found");
  }

  const std::string_view rest =
      std::string_view(request.path).substr(std::string_view("/items/").size());
  const std::size_t slash = rest.find('/');
  std::string_view id_part;
  bool increment_route = false;
  if (slash == std::string_view::npos) {
    id_part = rest;
  } else {
    id_part = rest.substr(0, slash);
    const std::string_view action = rest.substr(slash + 1);
    if (action != "increment") {
      return make_error(404, "not found");
    }
    increment_route = true;
  }

  const std::optional<std::uint64_t> id = parse_id(id_part);
  if (!id.has_value()) {
    return make_error(400, "invalid item id");
  }

  if (increment_route) {
    if (request.method != "POST") {
      return make_error(405, "method not allowed", "POST");
    }
    return handle_increment(*id, request, storage_);
  }

  if (request.method == "GET") {
    const std::optional<Item> item = storage_.get(*id);
    if (!item.has_value()) {
      return make_error(404, "item not found");
    }
    return make_json(200, item_to_json(*item));
  }
  if (request.method == "PUT") {
    return handle_replace(*id, request, storage_);
  }
  if (request.method == "PATCH") {
    return handle_patch(*id, request, storage_);
  }
  if (request.method == "DELETE") {
    if (!storage_.erase(*id)) {
      return make_error(404, "item not found");
    }
    HttpResponse response;
    response.status = 204;
    return response;
  }
  return make_error(405, "method not allowed", "GET, PUT, PATCH, DELETE");
}
