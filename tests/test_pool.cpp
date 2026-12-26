#include "src/pool/thread_pool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

TEST(ThreadPoolTest, RejectsZeroWorkers) {
  EXPECT_THROW(ThreadPool{0}, std::invalid_argument);
}

TEST(ThreadPoolTest, SubmitReturnsFutureWithResult) {
  ThreadPool pool(2);
  std::future<int> answer = pool.submit([] { return 42; });
  EXPECT_EQ(answer.get(), 42);

  std::future<std::string> text =
      pool.submit([] { return std::string("hello"); });
  EXPECT_EQ(text.get(), "hello");

  std::future<std::unique_ptr<int>> move_only =
      pool.submit([] { return std::make_unique<int>(7); });
  const std::unique_ptr<int> pointer = move_only.get();
  ASSERT_NE(pointer, nullptr);
  EXPECT_EQ(*pointer, 7);
}

TEST(ThreadPoolTest, EffectsOfVoidTaskAreVisibleBeforeShutdownReturns) {
  std::atomic<int> counter{0};
  {
    ThreadPool pool(1);
    for (int i = 0; i < 100; ++i) {
      (void)pool.submit([&counter] { counter.fetch_add(1); });
    }
  }
  EXPECT_EQ(counter.load(), 100);
}

TEST(ThreadPoolTest, ExceptionsTravelThroughFutureAndPoolStaysAlive) {
  ThreadPool pool(2);
  std::future<void> failing =
      pool.submit([] { throw std::runtime_error("task failed"); });
  EXPECT_THROW(failing.get(), std::runtime_error);

  // Исключение задачи не завершает воркер и не ломает пул.
  EXPECT_EQ(pool.submit([] { return 5; }).get(), 5);
}

TEST(ThreadPoolTest, ConcurrentProducersSubmitWithoutLosingTasks) {
  ThreadPool pool(4);
  constexpr int kProducers = 8;
  constexpr int kPerProducer = 100;
  std::vector<std::vector<std::future<int>>> futures(
      static_cast<std::size_t>(kProducers));
  std::vector<std::thread> producers;
  producers.reserve(kProducers);

  for (int producer = 0; producer < kProducers; ++producer) {
    producers.emplace_back([&pool, &futures, producer] {
      auto& local = futures[static_cast<std::size_t>(producer)];
      local.reserve(kPerProducer);
      for (int i = 0; i < kPerProducer; ++i) {
        local.push_back(
            pool.submit([producer, i] { return producer * kPerProducer + i; }));
      }
    });
  }
  for (std::thread& producer : producers) {
    producer.join();
  }

  std::vector<bool> seen(static_cast<std::size_t>(kProducers * kPerProducer),
                         false);
  for (auto& local : futures) {
    for (std::future<int>& future : local) {
      const int value = future.get();
      ASSERT_GE(value, 0);
      ASSERT_LT(value, kProducers * kPerProducer);
      EXPECT_FALSE(seen[static_cast<std::size_t>(value)]);
      seen[static_cast<std::size_t>(value)] = true;
    }
  }
  for (const bool was_seen : seen) {
    EXPECT_TRUE(was_seen);
  }
}

TEST(ThreadPoolTest, ShutdownWaitsForRunningTaskAndProcessesQueue) {
  ThreadPool pool(1);
  std::promise<void> started;
  std::promise<void> release;
  std::future<void> release_future = release.get_future();

  std::future<int> first = pool.submit([&started, &release_future] {
    started.set_value();
    release_future.wait();
    return 1;
  });
  started.get_future().wait();

  std::atomic<int> queued_finished{0};
  std::future<int> queued = pool.submit([&queued_finished] {
    queued_finished.store(7);
    return 2;
  });
  EXPECT_EQ(queued_finished.load(), 0);

  std::future<void> stopped =
      std::async(std::launch::async, [&pool] { pool.shutdown(); });
  EXPECT_EQ(stopped.wait_for(50ms), std::future_status::timeout);

  release.set_value();
  EXPECT_EQ(first.get(), 1);
  EXPECT_EQ(queued.get(), 2);
  stopped.get();
  EXPECT_EQ(queued_finished.load(), 7);
  EXPECT_TRUE(pool.stopped());
}

TEST(ThreadPoolTest, SubmitAfterShutdownThrowsAndShutdownIsIdempotent) {
  ThreadPool pool(2);
  EXPECT_EQ(pool.submit([] { return 1; }).get(), 1);
  pool.shutdown();
  EXPECT_TRUE(pool.stopped());
  EXPECT_THROW((void)pool.submit([] { return 2; }), std::runtime_error);
  EXPECT_NO_THROW(pool.shutdown());
}

TEST(ThreadPoolTest, ManyTasksCompleteAndShutdownJoinsWorkers) {
  constexpr int kTasks = 5000;
  std::atomic<long long> sum{0};
  std::vector<std::future<int>> futures;
  futures.reserve(kTasks);
  ThreadPool pool(4);

  for (int i = 0; i < kTasks; ++i) {
    futures.push_back(pool.submit([i, &sum] {
      sum.fetch_add(i);
      return i;
    }));
  }
  pool.shutdown();

  long long expected_sum = 0;
  for (int i = 0; i < kTasks; ++i) {
    EXPECT_EQ(futures[static_cast<std::size_t>(i)].get(), i);
    expected_sum += i;
  }
  EXPECT_EQ(sum.load(), expected_sum);
  EXPECT_EQ(pool.thread_count(), 4u);
}

} // namespace
