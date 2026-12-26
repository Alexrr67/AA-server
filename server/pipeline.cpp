#include "server/pipeline.h"

#include "http/http_request.h"
#include "http/http_response.h"

#include <exception>
#include <future>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace pipeline {

namespace {

HttpResponse make_parse_error(std::string message) {
  HttpResponse response;
  response.status = 400;
  response.body = nlohmann::json{{"error", std::move(message)}}.dump();
  response.close = true;
  return response;
}

HttpResponse make_internal_error() {
  HttpResponse response;
  response.status = 500;
  response.body = nlohmann::json{{"error", "internal server error"}}.dump();
  response.close = true;
  return response;
}

} // namespace

Outbound RequestPipeline::run(std::string raw) const {
  // future передаётся из стадии в стадию по значению. Ни один вызов get()
  // не ожидает другого воркера: promise каждой стадии уже заполнен до
  // возврата из неё.
  std::future<ParsedRequest> parsed = parse_stage(std::move(raw));
  std::future<HttpResponse> response = process_stage(std::move(parsed));
  std::future<SerializedResponse> serialized =
      serialize_stage(std::move(response));
  return send_stage(std::move(serialized)).get();
}

std::future<RequestPipeline::ParsedRequest>
RequestPipeline::parse_stage(std::string raw) const {
  std::promise<ParsedRequest> promise;
  std::future<ParsedRequest> future = promise.get_future();

  HttpRequest request;
  const ParseResult result = parse_request(raw, request);
  ParsedRequest parsed;
  if (result.status == ParseStatus::Ok) {
    parsed.ok = true;
    parsed.request = std::move(request);
  } else {
    parsed.ok = false;
    parsed.error = parse_status_message(result.status);
  }
  promise.set_value(std::move(parsed));
  return future;
}

std::future<HttpResponse>
RequestPipeline::process_stage(std::future<ParsedRequest> parsed_future) const {
  std::promise<HttpResponse> promise;
  std::future<HttpResponse> future = promise.get_future();

  ParsedRequest parsed = parsed_future.get();
  if (!parsed.ok) {
    // Явный std::promise для ошибки разбора: обработчик не вызывается, но
    // следующие стадии получают обычный HttpResponse и единообразно его
    // сериализуют и отправляют.
    promise.set_value(make_parse_error(std::move(parsed.error)));
    return future;
  }

  HttpResponse response;
  try {
    response = handler_.handle(parsed.request);
    response.close = !parsed.request.keep_alive || response.close;
  } catch (const std::exception&) {
    response = make_internal_error();
  } catch (...) {
    response = make_internal_error();
  }
  promise.set_value(std::move(response));
  return future;
}

std::future<RequestPipeline::SerializedResponse>
RequestPipeline::serialize_stage(
    std::future<HttpResponse> response_future) const {
  std::promise<SerializedResponse> promise;
  std::future<SerializedResponse> future = promise.get_future();

  HttpResponse response = response_future.get();
  SerializedResponse serialized;
  serialized.close = response.close;
  serialized.bytes = serialize_response(response, !response.close);
  promise.set_value(std::move(serialized));
  return future;
}

std::future<Outbound> RequestPipeline::send_stage(
    std::future<SerializedResponse> serialized_future) const {
  std::promise<Outbound> promise;
  std::future<Outbound> future = promise.get_future();

  SerializedResponse serialized = serialized_future.get();
  Outbound outbound;
  outbound.bytes = std::move(serialized.bytes);
  outbound.close = serialized.close;
  // Сам системный send() выполняет поток реактора: воркер только готовит
  // конверт для отправки и возвращает его через future.
  promise.set_value(std::move(outbound));
  return future;
}

Outbound internal_error() {
  const HttpResponse response = make_internal_error();
  return Outbound{serialize_response(response, false), true};
}

} // namespace pipeline
