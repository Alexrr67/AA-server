#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct Item {
  std::uint64_t id = 0;
  std::string name;
  std::int64_t value = 0;
  std::uint64_t version = 0;

  bool operator==(const Item&) const = default;
};

enum class UpdateStatus {
  Ok,
  NotFound,
  VersionConflict,
  ValueOverflow,
};

struct UpdateResult {
  UpdateStatus status = UpdateStatus::NotFound;
  Item item{};

  bool ok() const {
    return status == UpdateStatus::Ok;
  }
};

// Общий интерфейс хранилища. Все методы возвращают копии Item, а не
// ссылки на элементы внутри map: после снятия блокировки запись может быть
// удалена другим потоком.
class Storage {
public:
  virtual ~Storage() = default;

  virtual Item create(std::string name, std::int64_t value) = 0;
  virtual std::optional<Item> get(std::uint64_t id) const = 0;
  virtual std::vector<Item> list(std::size_t offset,
                                 std::size_t limit) const = 0;
  virtual UpdateResult
  replace(std::uint64_t id, std::string name, std::int64_t value,
          std::optional<std::uint64_t> expected_version) = 0;
  virtual UpdateResult patch(std::uint64_t id,
                             const std::optional<std::string>& name,
                             const std::optional<std::int64_t>& value,
                             std::optional<std::uint64_t> expected_version) = 0;
  virtual UpdateResult increment(std::uint64_t id, std::int64_t delta) = 0;
  virtual bool erase(std::uint64_t id) = 0;
  virtual std::size_t size() const = 0;
};

// Базовая реализация из задания: один std::map под одним std::mutex.
// Все операции с элементами (включая проверку version и increment) выполняются
// под одним замком, поэтому результаты линейизируемы и просты для проверки.
class MutexStorage final : public Storage {
public:
  Item create(std::string name, std::int64_t value) override;
  std::optional<Item> get(std::uint64_t id) const override;
  std::vector<Item> list(std::size_t offset, std::size_t limit) const override;
  UpdateResult replace(std::uint64_t id, std::string name, std::int64_t value,
                       std::optional<std::uint64_t> expected_version) override;
  UpdateResult patch(std::uint64_t id, const std::optional<std::string>& name,
                     const std::optional<std::int64_t>& value,
                     std::optional<std::uint64_t> expected_version) override;
  UpdateResult increment(std::uint64_t id, std::int64_t delta) override;
  bool erase(std::uint64_t id) override;
  std::size_t size() const override;

private:
  mutable std::mutex mutex_;
  std::map<std::uint64_t, Item> items_;
  std::atomic<std::uint64_t> next_id_{1};
};

inline constexpr std::size_t kDefaultShardCount = 16;

// Бонусная реализация: 16 независимых map/mutex. Одиночные операции над
// разными id идут параллельно. list блокирует все шарды в фиксированном
// порядке, чтобы вернуть согласованный снимок и не допустить дедлока.
class ShardedStorage final : public Storage {
public:
  explicit ShardedStorage(std::size_t shard_count = kDefaultShardCount);

  Item create(std::string name, std::int64_t value) override;
  std::optional<Item> get(std::uint64_t id) const override;
  std::vector<Item> list(std::size_t offset, std::size_t limit) const override;
  UpdateResult replace(std::uint64_t id, std::string name, std::int64_t value,
                       std::optional<std::uint64_t> expected_version) override;
  UpdateResult patch(std::uint64_t id, const std::optional<std::string>& name,
                     const std::optional<std::int64_t>& value,
                     std::optional<std::uint64_t> expected_version) override;
  UpdateResult increment(std::uint64_t id, std::int64_t delta) override;
  bool erase(std::uint64_t id) override;
  std::size_t size() const override;

  std::size_t shard_count() const {
    return shard_count_;
  }

private:
  struct Shard {
    mutable std::mutex mutex;
    std::map<std::uint64_t, Item> items;
  };

  std::size_t shard_index(std::uint64_t id) const {
    return static_cast<std::size_t>(id % shard_count_);
  }

  std::size_t shard_count_;
  std::unique_ptr<Shard[]> shards_;
  std::atomic<std::uint64_t> next_id_{1};
};
