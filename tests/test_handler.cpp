#include "handlers/handler.h"
#include "http/http_request.h"
#include "http/http_response.h"
#include "storage/storage.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>

#include <nlohmann/json.hpp>

namespace {

using json = nlohmann::json;

HttpRequest make_request(const std::string& method, const std::string& target,
                         const std::string& body = "") {
  HttpRequest request;
  request.method = method;
  request.target = target;
  const std::size_t question = target.find('?');
  if (question == std::string::npos) {
    request.path = target;
  } else {
    request.path = target.substr(0, question);
    request.query = target.substr(question + 1);
  }
  request.version = "HTTP/1.1";
  request.keep_alive = true;
  request.body = body;
  return request;
}

json body_json(const HttpResponse& response) {
  return json::parse(response.body);
}

class HandlerTest : public ::testing::Test {
protected:
  MutexStorage storage;
  ApiHandler handler{storage};

  HttpResponse post_item(const std::string& name = "widget",
                         std::int64_t value = 0) {
    return handler.handle(make_request(
        "POST", "/items", json{{"name", name}, {"value", value}}.dump()));
  }

  std::uint64_t create_item(const std::string& name = "widget",
                            std::int64_t value = 0) {
    const HttpResponse response = post_item(name, value);
    EXPECT_EQ(response.status, 201);
    return body_json(response).at("id").get<std::uint64_t>();
  }
};

TEST_F(HandlerTest, HealthAndMethodNotAllowed) {
  const HttpResponse health = handler.handle(make_request("GET", "/health"));
  EXPECT_EQ(health.status, 200);
  EXPECT_EQ(health.content_type, "application/json");
  EXPECT_EQ(health.body, R"({"status":"ok"})");

  const HttpResponse wrong_method =
      handler.handle(make_request("POST", "/health"));
  EXPECT_EQ(wrong_method.status, 405);
  EXPECT_EQ(wrong_method.headers.at("Allow"), "GET");
  EXPECT_TRUE(body_json(wrong_method).contains("error"));

  EXPECT_EQ(handler.handle(make_request("GET", "/unknown")).status, 404);
}

TEST_F(HandlerTest, CreateGetPatchPutDeleteLifecycle) {
  const HttpResponse created = post_item("widget", 7);
  ASSERT_EQ(created.status, 201);
  const json created_json = body_json(created);
  EXPECT_EQ(created_json.at("id"), 1);
  EXPECT_EQ(created_json.at("name"), "widget");
  EXPECT_EQ(created_json.at("value"), 7);
  EXPECT_EQ(created_json.at("version"), 1);

  HttpResponse response = handler.handle(make_request("GET", "/items/1"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response), created_json);

  response =
      handler.handle(make_request("PATCH", "/items/1", R"({"value":42})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("name"), "widget");
  EXPECT_EQ(body_json(response).at("value"), 42);
  EXPECT_EQ(body_json(response).at("version"), 2);

  response = handler.handle(
      make_request("PATCH", "/items/1", R"({"name":"renamed","version":2})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("name"), "renamed");
  EXPECT_EQ(body_json(response).at("value"), 42);
  EXPECT_EQ(body_json(response).at("version"), 3);

  response = handler.handle(
      make_request("PUT", "/items/1", R"({"name":"full","value":9})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("name"), "full");
  EXPECT_EQ(body_json(response).at("value"), 9);
  EXPECT_EQ(body_json(response).at("version"), 4);

  response = handler.handle(make_request(
      "PUT", "/items/1", R"({"name":"stale","value":100,"version":2})"));
  EXPECT_EQ(response.status, 409);
  EXPECT_EQ(body_json(response).at("error"), "version conflict");

  response = handler.handle(make_request("GET", "/items/1"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("name"), "full");
  EXPECT_EQ(body_json(response).at("value"), 9);
  EXPECT_EQ(body_json(response).at("version"), 4);

  response = handler.handle(make_request(
      "PUT", "/items/1", R"({"name":"current","value":10,"version":4})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("version"), 5);

  response = handler.handle(
      make_request("PATCH", "/items/1", R"({"value":1,"version":1})"));
  EXPECT_EQ(response.status, 409);

  response = handler.handle(make_request(
      "PATCH", "/items/1", R"({"name":"next","value":11,"version":5})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("name"), "next");
  EXPECT_EQ(body_json(response).at("value"), 11);
  EXPECT_EQ(body_json(response).at("version"), 6);

  response = handler.handle(make_request("DELETE", "/items/1"));
  EXPECT_EQ(response.status, 204);
  EXPECT_TRUE(response.body.empty());

  EXPECT_EQ(handler.handle(make_request("GET", "/items/1")).status, 404);
  EXPECT_EQ(handler.handle(make_request("DELETE", "/items/1")).status, 404);
  EXPECT_EQ(handler.handle(make_request("PATCH", "/items/1", R"({"value":1})"))
                .status,
            404);
  EXPECT_EQ(
      handler
          .handle(make_request("PUT", "/items/1", R"({"name":"x","value":1})"))
          .status,
      404);
  EXPECT_EQ(
      handler
          .handle(make_request("POST", "/items/1/increment", R"({"delta":1})"))
          .status,
      404);
}

TEST_F(HandlerTest, IncrementIsAtomicAndVersioned) {
  const std::uint64_t id = create_item("counter", 10);
  const std::string path = "/items/" + std::to_string(id) + "/increment";

  HttpResponse response =
      handler.handle(make_request("POST", path, R"({"delta":5})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("value"), 15);
  EXPECT_EQ(body_json(response).at("version"), 2);

  response = handler.handle(make_request("POST", path, R"({"delta":-3})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("value"), 12);
  EXPECT_EQ(body_json(response).at("version"), 3);

  response = handler.handle(make_request("POST", path, R"({"delta":0})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("value"), 12);
  EXPECT_EQ(body_json(response).at("version"), 3);

  response = handler.handle(
      make_request("PUT", "/items/" + std::to_string(id),
                   json{{"name", "counter"},
                        {"value", std::numeric_limits<std::int64_t>::max()}}
                       .dump()));
  ASSERT_EQ(response.status, 200);
  const std::uint64_t version_before = body_json(response).at("version");

  response = handler.handle(make_request("POST", path, R"({"delta":1})"));
  EXPECT_EQ(response.status, 400);
  const HttpResponse stored =
      handler.handle(make_request("GET", "/items/" + std::to_string(id)));
  EXPECT_EQ(body_json(stored).at("value"),
            std::numeric_limits<std::int64_t>::max());
  EXPECT_EQ(body_json(stored).at("version"), version_before);
}

TEST_F(HandlerTest, EmptyPatchDoesNotChangeVersionButChecksIt) {
  const std::uint64_t id = create_item("widget", 1);
  const std::string path = "/items/" + std::to_string(id);

  HttpResponse response = handler.handle(make_request("PATCH", path, "{}"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("version"), 1);

  response = handler.handle(make_request("PATCH", path, R"({"version":1})"));
  ASSERT_EQ(response.status, 200);
  EXPECT_EQ(body_json(response).at("version"), 1);

  response = handler.handle(make_request("PATCH", path, R"({"version":9})"));
  EXPECT_EQ(response.status, 409);
}

TEST_F(HandlerTest, PaginationAndQueryValidation) {
  for (int i = 1; i <= 5; ++i) {
    create_item("item-" + std::to_string(i), i);
  }

  HttpResponse response =
      handler.handle(make_request("GET", "/items?offset=1&limit=2"));
  ASSERT_EQ(response.status, 200);
  json items = body_json(response);
  ASSERT_TRUE(items.is_array());
  ASSERT_EQ(items.size(), 2u);
  EXPECT_EQ(items[0].at("id"), 2);
  EXPECT_EQ(items[1].at("id"), 3);

  response = handler.handle(make_request("GET", "/items?offset=10&limit=2"));
  ASSERT_EQ(response.status, 200);
  EXPECT_TRUE(body_json(response).empty());

  response = handler.handle(make_request("GET", "/items?limit=0"));
  ASSERT_EQ(response.status, 200);
  EXPECT_TRUE(body_json(response).empty());

  response = handler.handle(make_request("GET", "/items"));
  ASSERT_EQ(response.status, 200);
  items = body_json(response);
  ASSERT_EQ(items.size(), 5u);
  EXPECT_EQ(items[0].at("id"), 1);
  EXPECT_EQ(items[4].at("id"), 5);

  for (const char* query :
       {"offset=-1", "offset=abc", "offset=", "limit=-1", "limit=abc",
        "limit=", "offset=184467440737095516160"}) {
    response =
        handler.handle(make_request("GET", std::string("/items?") + query));
    EXPECT_EQ(response.status, 400) << query;
  }
}

TEST_F(HandlerTest, DefaultListLimitIsOneHundred) {
  for (int i = 1; i <= 105; ++i) {
    create_item("item", i);
  }
  const HttpResponse response = handler.handle(make_request("GET", "/items"));
  ASSERT_EQ(response.status, 200);
  const json items = body_json(response);
  ASSERT_EQ(items.size(), 100u);
  EXPECT_EQ(items.front().at("id"), 1);
  EXPECT_EQ(items.back().at("id"), 100);

  const json tail = body_json(
      handler.handle(make_request("GET", "/items?offset=100&limit=100")));
  ASSERT_EQ(tail.size(), 5u);
  EXPECT_EQ(tail.front().at("id"), 101);
  EXPECT_EQ(tail.back().at("id"), 105);
}

TEST_F(HandlerTest, InvalidBodiesAndFieldsReturnBadRequest) {
  const HttpResponse response = post_item("widget", 1);
  ASSERT_EQ(response.status, 201);
  const std::uint64_t id = body_json(response).at("id");
  const std::string item_path = "/items/" + std::to_string(id);
  const std::string increment_path = item_path + "/increment";

  for (const std::string body : {"", "{", "not json", "[]", "null", "42"}) {
    EXPECT_EQ(handler.handle(make_request("POST", "/items", body)).status, 400)
        << body;
  }
  for (const std::string body :
       {R"({})", R"({"value":1})", R"({"name":1,"value":1})", R"({"name":"x"})",
        R"({"name":"x","value":"1"})", R"({"name":"x","value":1.5})",
        R"({"name":"x","value":9223372036854775808})"}) {
    EXPECT_EQ(handler.handle(make_request("POST", "/items", body)).status, 400)
        << body;
  }

  EXPECT_EQ(
      handler.handle(make_request("PUT", item_path, R"({"name":"x"})")).status,
      400);
  EXPECT_EQ(handler
                .handle(make_request("PUT", item_path,
                                     R"({"name":"x","value":1,"version":-1})"))
                .status,
            400);
  EXPECT_EQ(handler
                .handle(make_request("PUT", item_path,
                                     R"({"name":"x","value":1,"version":"1"})"))
                .status,
            400);
  EXPECT_EQ(
      handler.handle(make_request("PATCH", item_path, R"({"name":5})")).status,
      400);
  EXPECT_EQ(
      handler.handle(make_request("PATCH", item_path, R"({"value":false})"))
          .status,
      400);
  EXPECT_EQ(handler
                .handle(make_request("PATCH", item_path,
                                     R"({"value":1,"version":-2})"))
                .status,
            400);

  for (const std::string body :
       {"", "[]", "{}", R"({"delta":"1"})", R"({"delta":1.5})",
        R"({"delta":9223372036854775808})"}) {
    EXPECT_EQ(handler.handle(make_request("POST", increment_path, body)).status,
              400)
        << body;
  }

  // Ошибочные запросы не должны были изменить объект.
  const HttpResponse stored = handler.handle(make_request("GET", item_path));
  ASSERT_EQ(stored.status, 200);
  EXPECT_EQ(body_json(stored).at("version"), 1);
  EXPECT_EQ(storage.size(), 1u);
}

TEST_F(HandlerTest, RoutingDistinguishes404And405) {
  const std::uint64_t id = create_item("widget", 1);
  const std::string item_path = "/items/" + std::to_string(id);

  EXPECT_EQ(handler.handle(make_request("GET", "/nope")).status, 404);
  EXPECT_EQ(handler.handle(make_request("POST", "/items/1/unknown")).status,
            404);
  EXPECT_EQ(handler.handle(make_request("GET", "/items/abc")).status, 400);
  EXPECT_EQ(handler.handle(make_request("GET", "/items/1/increment/")).status,
            404);

  HttpResponse response = handler.handle(make_request("DELETE", "/items"));
  EXPECT_EQ(response.status, 405);
  EXPECT_EQ(response.headers.at("Allow"), "GET, POST");

  response = handler.handle(make_request("POST", item_path));
  EXPECT_EQ(response.status, 405);
  EXPECT_EQ(response.headers.at("Allow"), "GET, PUT, PATCH, DELETE");

  response = handler.handle(make_request("GET", item_path + "/increment"));
  EXPECT_EQ(response.status, 405);
  EXPECT_EQ(response.headers.at("Allow"), "POST");
}

TEST_F(HandlerTest, ResponseSerializationAddsFramingAndHeaders) {
  HttpResponse response;
  response.status = 405;
  response.body = R"({"error":"method not allowed"})";
  response.headers["Allow"] = "GET";
  const std::string serialized = serialize_response(response, false);
  EXPECT_EQ(serialized.rfind("HTTP/1.1 405 Method Not Allowed\r\n", 0), 0u);
  EXPECT_NE(serialized.find("Content-Type: application/json\r\n"),
            std::string::npos);
  EXPECT_NE(serialized.find("Content-Length: 30\r\n"), std::string::npos);
  EXPECT_NE(serialized.find("Allow: GET\r\n"), std::string::npos);
  EXPECT_NE(serialized.find("Connection: close\r\n"), std::string::npos);
  EXPECT_EQ(serialized.substr(serialized.size() - response.body.size()),
            response.body);

  HttpResponse no_content;
  no_content.status = 204;
  no_content.body = "must be ignored";
  const std::string empty = serialize_response(no_content);
  EXPECT_NE(empty.find("HTTP/1.1 204 No Content\r\n"), std::string::npos);
  EXPECT_NE(empty.find("Content-Length: 0\r\n"), std::string::npos);
  EXPECT_NE(empty.find("Connection: keep-alive\r\n"), std::string::npos);
  EXPECT_EQ(empty.substr(empty.find("\r\n\r\n") + 4), "");
}

} // namespace
