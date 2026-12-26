#include "storage/storage.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

template <typename T> class StorageTest : public ::testing::Test {
protected:
  T storage;
};

using StorageTypes = ::testing::Types<MutexStorage, ShardedStorage>;
TYPED_TEST_SUITE(StorageTest, StorageTypes);

TYPED_TEST(StorageTest, CreateGetAndErase) {
  std::optional<Item> missing = this->storage.get(1);
  EXPECT_FALSE(missing.has_value());

  const Item first = this->storage.create("first", 10);
  const Item second = this->storage.create("second", -5);
  EXPECT_EQ(first.id, 1u);
  EXPECT_EQ(second.id, 2u);
  EXPECT_EQ(first.version, 1u);
  EXPECT_EQ(second.version, 1u);
  EXPECT_EQ(first.name, "first");
  EXPECT_EQ(first.value, 10);
  EXPECT_EQ(this->storage.size(), 2u);

  const std::optional<Item> loaded = this->storage.get(1);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(*loaded, first);
  EXPECT_TRUE(this->storage.erase(1));
  EXPECT_FALSE(this->storage.erase(1));
  EXPECT_FALSE(this->storage.get(1).has_value());
  ASSERT_TRUE(this->storage.get(2).has_value());
  EXPECT_EQ(this->storage.size(), 1u);
}

TYPED_TEST(StorageTest, ListReturnsCopiesSortedByIdWithPagination) {
  for (int i = 1; i <= 12; ++i) {
    this->storage.create("item-" + std::to_string(i), i);
  }

  std::vector<Item> all = this->storage.list(0, 100);
  ASSERT_EQ(all.size(), 12u);
  for (std::size_t i = 0; i < all.size(); ++i) {
    EXPECT_EQ(all[i].id, i + 1);
    EXPECT_EQ(all[i].value, static_cast<std::int64_t>(i + 1));
  }

  const std::vector<Item> middle = this->storage.list(3, 4);
  ASSERT_EQ(middle.size(), 4u);
  EXPECT_EQ(middle.front().id, 4u);
  EXPECT_EQ(middle.back().id, 7u);

  EXPECT_TRUE(this->storage.list(0, 0).empty());
  EXPECT_TRUE(this->storage.list(12, 10).empty());
  EXPECT_TRUE(this->storage.list(1000, 10).empty());
  const std::vector<Item> tail = this->storage.list(10, 100);
  ASSERT_EQ(tail.size(), 2u);
  EXPECT_EQ(tail.front().id, 11u);
  EXPECT_EQ(tail.back().id, 12u);

  // list() отдаёт копии: изменение результата не меняет хранилище.
  all.front().name = "mutated outside";
  EXPECT_EQ(this->storage.get(1)->name, "item-1");
}

TYPED_TEST(StorageTest, ReplaceChecksVersionAndIncrementsIt) {
  const Item item = this->storage.create("old", 1);

  UpdateResult result = this->storage.replace(item.id, "new", 10, item.version);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.name, "new");
  EXPECT_EQ(result.item.value, 10);
  EXPECT_EQ(result.item.version, 2u);

  result = this->storage.replace(item.id, "stale", 20, item.version);
  EXPECT_EQ(result.status, UpdateStatus::VersionConflict);
  EXPECT_EQ(this->storage.get(item.id)->name, "new");
  EXPECT_EQ(this->storage.get(item.id)->value, 10);
  EXPECT_EQ(this->storage.get(item.id)->version, 2u);

  // Без expected_version PUT безусловный, но version всё равно растёт.
  result = this->storage.replace(item.id, "new", 10, std::nullopt);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.version, 3u);

  result = this->storage.replace(999, "missing", 1, std::nullopt);
  EXPECT_EQ(result.status, UpdateStatus::NotFound);
  EXPECT_FALSE(result.ok());
}

TYPED_TEST(StorageTest, PatchChangesOnlyProvidedFields) {
  const Item item = this->storage.create("old", 10);

  UpdateResult result = this->storage.patch(item.id, std::string("new"),
                                            std::nullopt, std::nullopt);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.name, "new");
  EXPECT_EQ(result.item.value, 10);
  EXPECT_EQ(result.item.version, 2u);

  result = this->storage.patch(item.id, std::nullopt, std::int64_t{20},
                               std::uint64_t{2});
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.name, "new");
  EXPECT_EQ(result.item.value, 20);
  EXPECT_EQ(result.item.version, 3u);

  // Пустой PATCH не меняет объект и не двигает version.
  result = this->storage.patch(item.id, std::nullopt, std::nullopt,
                               std::uint64_t{3});
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.version, 3u);

  // Но неверная ожидаемая version — это всё равно конфликт.
  result = this->storage.patch(item.id, std::nullopt, std::nullopt,
                               std::uint64_t{1});
  EXPECT_EQ(result.status, UpdateStatus::VersionConflict);

  result =
      this->storage.patch(999, std::string("x"), std::nullopt, std::nullopt);
  EXPECT_EQ(result.status, UpdateStatus::NotFound);
}

TYPED_TEST(StorageTest, IncrementHandlesNegativeZeroAndOverflow) {
  const Item item = this->storage.create("counter", 10);

  UpdateResult result = this->storage.increment(item.id, 5);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.value, 15);
  EXPECT_EQ(result.item.version, 2u);

  result = this->storage.increment(item.id, -8);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.value, 7);
  EXPECT_EQ(result.item.version, 3u);

  result = this->storage.increment(item.id, 0);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  EXPECT_EQ(result.item.value, 7);
  EXPECT_EQ(result.item.version, 3u);

  result = this->storage.replace(item.id, "counter",
                                 std::numeric_limits<std::int64_t>::max(),
                                 std::nullopt);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  const std::uint64_t max_version = result.item.version;
  result = this->storage.increment(item.id, 1);
  EXPECT_EQ(result.status, UpdateStatus::ValueOverflow);
  EXPECT_EQ(this->storage.get(item.id)->value,
            std::numeric_limits<std::int64_t>::max());
  EXPECT_EQ(this->storage.get(item.id)->version, max_version);

  result = this->storage.replace(item.id, "counter",
                                 std::numeric_limits<std::int64_t>::min(),
                                 std::nullopt);
  ASSERT_EQ(result.status, UpdateStatus::Ok);
  const std::uint64_t min_version = result.item.version;
  result = this->storage.increment(item.id, -1);
  EXPECT_EQ(result.status, UpdateStatus::ValueOverflow);
  EXPECT_EQ(this->storage.get(item.id)->value,
            std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(this->storage.get(item.id)->version, min_version);

  result = this->storage.increment(item.id + 1000, 1);
  EXPECT_EQ(result.status, UpdateStatus::NotFound);
}

TYPED_TEST(StorageTest, ConcurrentCreatesProduceUniqueMonotonicIds) {
  constexpr int kThreads = 8;
  constexpr int kPerThread = 150;
  std::vector<std::vector<Item>> local(static_cast<std::size_t>(kThreads));
  std::atomic<int> errors{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([this, t, &local, &errors] {
      for (int i = 0; i < kPerThread; ++i) {
        const Item created = this->storage.create(
            "t" + std::to_string(t) + "-" + std::to_string(i),
            static_cast<std::int64_t>(t * 1000 + i));
        if (created.version != 1u) {
          errors.fetch_add(1);
        }
        local[static_cast<std::size_t>(t)].push_back(created);
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  EXPECT_EQ(errors.load(), 0);

  std::vector<Item> all;
  for (const auto& items : local) {
    all.insert(all.end(), items.begin(), items.end());
  }
  std::sort(all.begin(), all.end(),
            [](const Item& lhs, const Item& rhs) { return lhs.id < rhs.id; });
  ASSERT_EQ(all.size(), static_cast<std::size_t>(kThreads * kPerThread));
  EXPECT_EQ(this->storage.size(), all.size());
  std::set<std::uint64_t> ids;
  for (std::size_t i = 0; i < all.size(); ++i) {
    EXPECT_EQ(all[i].id, i + 1) << "ids must be unique and contiguous";
    ids.insert(all[i].id);
    const std::optional<Item> stored = this->storage.get(all[i].id);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->name, all[i].name);
    EXPECT_EQ(stored->value, all[i].value);
  }
  EXPECT_EQ(ids.size(), all.size());
}

TYPED_TEST(StorageTest, ConcurrentIncrementsAreAtomic) {
  const Item item = this->storage.create("hot", 0);
  constexpr int kThreads = 8;
  constexpr int kPerThread = 400;
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([this, id = item.id, &failures] {
      for (int i = 0; i < kPerThread; ++i) {
        const UpdateResult result = this->storage.increment(id, 1);
        if (result.status != UpdateStatus::Ok) {
          failures.fetch_add(1);
        }
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }

  EXPECT_EQ(failures.load(), 0);
  const std::optional<Item> final_item = this->storage.get(item.id);
  ASSERT_TRUE(final_item.has_value());
  EXPECT_EQ(final_item->value, kThreads * kPerThread);
  EXPECT_EQ(final_item->version, 1u + kThreads * kPerThread);
}

TYPED_TEST(StorageTest, OptimisticLockAllowsExactlyOneWinner) {
  const Item item = this->storage.create("locked", 0);
  constexpr int kThreads = 8;
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::vector<std::thread> workers;
  std::vector<UpdateStatus> statuses(static_cast<std::size_t>(kThreads),
                                     UpdateStatus::NotFound);
  workers.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([this, &ready, &go, &statuses, t, id = item.id,
                          version = item.version] {
      ready.fetch_add(1);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      statuses[static_cast<std::size_t>(t)] =
          this->storage
              .replace(id, "winner-" + std::to_string(t), t + 1, version)
              .status;
    });
  }
  while (ready.load() != kThreads) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (std::thread& worker : workers) {
    worker.join();
  }

  int ok_count = 0;
  int conflict_count = 0;
  for (const UpdateStatus status : statuses) {
    if (status == UpdateStatus::Ok) {
      ++ok_count;
    } else if (status == UpdateStatus::VersionConflict) {
      ++conflict_count;
    }
  }
  EXPECT_EQ(ok_count, 1);
  EXPECT_EQ(conflict_count, kThreads - 1);
  const std::optional<Item> stored = this->storage.get(item.id);
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->version, 2u);
}

TYPED_TEST(StorageTest, ConcurrentDeleteGetAndListDoNotCrash) {
  constexpr std::uint64_t kItems = 300;
  for (std::uint64_t i = 0; i < kItems; ++i) {
    this->storage.create("item-" + std::to_string(i),
                         static_cast<std::int64_t>(i));
  }

  std::atomic<bool> start{false};
  std::atomic<bool> done{false};
  std::atomic<int> invalid_reads{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([this, &start, &done, &invalid_reads, t] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      std::uint64_t seed = static_cast<std::uint64_t>(t) + 1;
      while (!done.load(std::memory_order_acquire)) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        const std::uint64_t id = seed % kItems + 1;
        const std::optional<Item> item = this->storage.get(id);
        if (item.has_value() && (item->id != id || item->version == 0 ||
                                 item->name.rfind("item-", 0) != 0)) {
          invalid_reads.fetch_add(1);
        }
        if (!this->storage.list(0, 20).empty()) {
          // list() возвращает копии; одновременно с erase это безопасно.
        }
      }
    });
  }

  std::vector<std::thread> deleters;
  for (int t = 0; t < 4; ++t) {
    deleters.emplace_back([this, &start, t] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (std::uint64_t id = static_cast<std::uint64_t>(t) + 1; id <= kItems;
           id += 4) {
        (void)this->storage.erase(id);
        (void)this->storage.replace(id, "after-delete", 1, std::nullopt);
        (void)this->storage.increment(id, 1);
      }
    });
  }

  start.store(true, std::memory_order_release);
  for (std::thread& worker : deleters) {
    worker.join();
  }
  done.store(true, std::memory_order_release);
  for (std::thread& worker : readers) {
    worker.join();
  }

  EXPECT_EQ(invalid_reads.load(), 0);
  EXPECT_EQ(this->storage.size(), 0u);
  for (std::uint64_t id = 1; id <= kItems; ++id) {
    EXPECT_FALSE(this->storage.get(id).has_value());
  }
}

TEST(ShardedStorageConstruction, RejectsZeroShardsAndUsesSixteenByDefault) {
  EXPECT_THROW(ShardedStorage{0}, std::invalid_argument);
  ShardedStorage default_storage;
  EXPECT_EQ(default_storage.shard_count(), 16u);
  ShardedStorage two_shards{2};
  EXPECT_EQ(two_shards.shard_count(), 2u);
  const Item first = two_shards.create("a", 1);
  const Item second = two_shards.create("b", 2);
  EXPECT_EQ(first.id, 1u);
  EXPECT_EQ(second.id, 2u);
  EXPECT_EQ(two_shards.list(0, 10).size(), 2u);
}

} // namespace
