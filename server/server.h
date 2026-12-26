#pragma once

#include "config/config.h"

#include <atomic>
#include <cstdint>
#include <mutex>

// HTTP/1.1-сервер с одним epoll-реактором и пулом рабочих потоков.
//
// Поток, вызвавший run(), принимает соединения, читает и пишет сокеты и
// обслуживает таймер epoll_wait. Пул выполняет конвейер запроса. Публичный
// stop() можно вызвать из другого потока; сигналы SIGINT/SIGTERM приходят
// через signalfd и приводят к тому же плавному завершению.
class HttpServer {
public:
  explicit HttpServer(ServerConfig config);
  ~HttpServer();

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  // Блокируется до плавного завершения. Один экземпляр — один вызов run().
  void run();

  // Потокобезопасно просит сервер завершиться. run() перестаёт принимать
  // новые соединения, дорабатывает уже принятые запросы и возвращается.
  void stop();

  // Фактически занятый TCP-порт (полезно при конфигурации с port == 0).
  std::uint16_t port() const noexcept {
    return bound_port_.load(std::memory_order_acquire);
  }

private:
  ServerConfig config_;
  std::atomic<std::uint16_t> bound_port_{0};
  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> running_{false};
  std::mutex control_mutex_;
  int wake_fd_ = -1; // защищён control_mutex_
};
