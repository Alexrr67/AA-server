#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// Пул потоков с очередью std::function<void()>.
//
// submit() упаковывает произвольную callable-сущность в
// std::packaged_task<R()>, кладёт в очередь обёртку, вызывающую task(), и
// сразу возвращает std::future<R>. Воркеры не ждут future других задач этого
// же пула, поэтому остановка очереди не может привести к взаимной блокировке.
class ThreadPool {
public:
  explicit ThreadPool(std::size_t thread_count) : thread_count_(thread_count) {
    if (thread_count == 0) {
      throw std::invalid_argument("ThreadPool needs at least one worker");
    }
    workers_.reserve(thread_count);
    try {
      for (std::size_t i = 0; i < thread_count; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
      }
    } catch (...) {
      // Если создание одного из потоков не удалось, уже созданные потоки
      // нужно корректно остановить и присоединить.
      shutdown();
      throw;
    }
  }

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;
  ThreadPool(ThreadPool&&) = delete;
  ThreadPool& operator=(ThreadPool&&) = delete;

  ~ThreadPool() {
    try {
      shutdown();
    } catch (...) {
      // Деструктор не должен приводить к std::terminate.
    }
  }

  // Принимает любую задачу без аргументов и возвращает future её результата.
  // Пример: auto f = pool.submit([] { return 42; }); f.get() == 42.
  template <typename F>
  auto submit(F&& task) -> std::future<std::invoke_result_t<std::decay_t<F>>> {
    using Result = std::invoke_result_t<std::decay_t<F>>;

    auto packaged =
        std::make_shared<std::packaged_task<Result()>>(std::forward<F>(task));
    std::future<Result> future = packaged->get_future();

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) {
        throw std::runtime_error("ThreadPool is stopped");
      }
      tasks_.emplace_back([packaged] { (*packaged)(); });
    }
    condition_.notify_one();
    return future;
  }

  // Перестаёт принимать новые задачи, дорабатывает уже поставленные в
  // очередь, дожидается завершения воркеров и присоединяет их (без detach).
  // Повторный вызов безопасен. Вызывать из задачи этого же пула нельзя:
  // поток не может присоединить сам себя.
  void shutdown() {
    std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex_);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
    }
    condition_.notify_all();
    for (std::thread& worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    workers_.clear();
  }

  bool stopped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopping_;
  }

  std::size_t thread_count() const noexcept {
    return thread_count_;
  }

private:
  void worker_loop() {
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
        if (tasks_.empty()) {
          // Очередь пуста и shutdown() уже запрошен: все поставленные задачи
          // выполнены, воркер может завершиться.
          if (stopping_) {
            return;
          }
          continue;
        }
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      // Исключение задачи сохраняется внутри packaged_task и будет доставлено
      // потоку-потребителю через future::get(), а не уронит воркер.
      task();
    }
  }

  std::size_t thread_count_;
  std::vector<std::thread> workers_;
  std::deque<std::function<void()>> tasks_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  bool stopping_ = false;
  std::mutex shutdown_mutex_;
};
