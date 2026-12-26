#include "storage/storage.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {

bool add_would_overflow(std::int64_t value, std::int64_t delta) {
  if (delta > 0 && value > std::numeric_limits<std::int64_t>::max() - delta) {
    return true;
  }
  if (delta < 0 && value < std::numeric_limits<std::int64_t>::min() - delta) {
    return true;
  }
  return false;
}

UpdateResult replace_locked(std::map<std::uint64_t, Item>& items,
                            std::uint64_t id, std::string name,
                            std::int64_t value,
                            std::optional<std::uint64_t> expected_version) {
  const auto it = items.find(id);
  if (it == items.end()) {
    return {UpdateStatus::NotFound, {}};
  }
  if (expected_version.has_value() && it->second.version != *expected_version) {
    return {UpdateStatus::VersionConflict, {}};
  }
  it->second.name = std::move(name);
  it->second.value = value;
  ++it->second.version;
  return {UpdateStatus::Ok, it->second};
}

UpdateResult patch_locked(std::map<std::uint64_t, Item>& items,
                          std::uint64_t id,
                          const std::optional<std::string>& name,
                          const std::optional<std::int64_t>& value,
                          std::optional<std::uint64_t> expected_version) {
  const auto it = items.find(id);
  if (it == items.end()) {
    return {UpdateStatus::NotFound, {}};
  }
  if (expected_version.has_value() && it->second.version != *expected_version) {
    return {UpdateStatus::VersionConflict, {}};
  }
  // PATCH без name и value — пустое частичное обновление: объект не меняется,
  // поэтому version тоже не растёт. Если хотя бы одно поле передано, это
  // успешное изменение и version увеличивается ровно на единицу.
  if (!name.has_value() && !value.has_value()) {
    return {UpdateStatus::Ok, it->second};
  }
  if (name.has_value()) {
    it->second.name = *name;
  }
  if (value.has_value()) {
    it->second.value = *value;
  }
  ++it->second.version;
  return {UpdateStatus::Ok, it->second};
}

UpdateResult increment_locked(std::map<std::uint64_t, Item>& items,
                              std::uint64_t id, std::int64_t delta) {
  const auto it = items.find(id);
  if (it == items.end()) {
    return {UpdateStatus::NotFound, {}};
  }
  if (add_would_overflow(it->second.value, delta)) {
    return {UpdateStatus::ValueOverflow, {}};
  }
  // delta == 0 не меняет объект, поэтому version не увеличиваем.
  if (delta != 0) {
    it->second.value += delta;
    ++it->second.version;
  }
  return {UpdateStatus::Ok, it->second};
}

} // namespace

Item MutexStorage::create(std::string name, std::int64_t value) {
  const std::uint64_t id = next_id_.fetch_add(1, std::memory_order_relaxed);
  Item item{id, std::move(name), value, 1};
  std::lock_guard<std::mutex> lock(mutex_);
  items_.emplace(id, item);
  return item;
}

std::optional<Item> MutexStorage::get(std::uint64_t id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = items_.find(id);
  if (it == items_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::vector<Item> MutexStorage::list(std::size_t offset,
                                     std::size_t limit) const {
  std::vector<Item> result;
  if (limit == 0) {
    return result;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (offset >= items_.size()) {
    return result;
  }

  auto it = items_.begin();
  std::size_t skipped = 0;
  while (it != items_.end() && skipped < offset) {
    ++it;
    ++skipped;
  }
  for (; it != items_.end() && result.size() < limit; ++it) {
    result.push_back(it->second);
  }
  return result;
}

UpdateResult
MutexStorage::replace(std::uint64_t id, std::string name, std::int64_t value,
                      std::optional<std::uint64_t> expected_version) {
  std::lock_guard<std::mutex> lock(mutex_);
  return replace_locked(items_, id, std::move(name), value, expected_version);
}

UpdateResult
MutexStorage::patch(std::uint64_t id, const std::optional<std::string>& name,
                    const std::optional<std::int64_t>& value,
                    std::optional<std::uint64_t> expected_version) {
  std::lock_guard<std::mutex> lock(mutex_);
  return patch_locked(items_, id, name, value, expected_version);
}

UpdateResult MutexStorage::increment(std::uint64_t id, std::int64_t delta) {
  std::lock_guard<std::mutex> lock(mutex_);
  return increment_locked(items_, id, delta);
}

bool MutexStorage::erase(std::uint64_t id) {
  std::lock_guard<std::mutex> lock(mutex_);
  return items_.erase(id) != 0;
}

std::size_t MutexStorage::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return items_.size();
}

ShardedStorage::ShardedStorage(std::size_t shard_count)
    : shard_count_(shard_count),
      shards_(shard_count == 0 ? throw std::invalid_argument(
                                     "ShardedStorage needs at least one shard")
                               : std::make_unique<Shard[]>(shard_count)) {}

Item ShardedStorage::create(std::string name, std::int64_t value) {
  const std::uint64_t id = next_id_.fetch_add(1, std::memory_order_relaxed);
  Item item{id, std::move(name), value, 1};
  Shard& shard = shards_[shard_index(id)];
  std::lock_guard<std::mutex> lock(shard.mutex);
  shard.items.emplace(id, item);
  return item;
}

std::optional<Item> ShardedStorage::get(std::uint64_t id) const {
  const Shard& shard = shards_[shard_index(id)];
  std::lock_guard<std::mutex> lock(shard.mutex);
  const auto it = shard.items.find(id);
  if (it == shard.items.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::vector<Item> ShardedStorage::list(std::size_t offset,
                                       std::size_t limit) const {
  std::vector<Item> result;
  if (limit == 0) {
    return result;
  }

  // Захватываем все шарды в порядке возрастания индекса. Ни одна другая
  // операция не держит больше одного шарда, поэтому цикл ожидания невозможен.
  std::vector<std::unique_lock<std::mutex>> locks;
  locks.reserve(shard_count_);
  for (std::size_t i = 0; i < shard_count_; ++i) {
    locks.emplace_back(shards_[i].mutex);
  }

  std::vector<Item> all;
  for (std::size_t i = 0; i < shard_count_; ++i) {
    for (const auto& [id, item] : shards_[i].items) {
      (void)id;
      all.push_back(item);
    }
  }
  std::sort(all.begin(), all.end(),
            [](const Item& lhs, const Item& rhs) { return lhs.id < rhs.id; });

  if (offset >= all.size()) {
    return result;
  }
  const std::size_t count = std::min(limit, all.size() - offset);
  result.reserve(count);
  const auto first = all.begin() + static_cast<std::ptrdiff_t>(offset);
  result.insert(result.end(), first,
                first + static_cast<std::ptrdiff_t>(count));
  return result;
}

UpdateResult
ShardedStorage::replace(std::uint64_t id, std::string name, std::int64_t value,
                        std::optional<std::uint64_t> expected_version) {
  Shard& shard = shards_[shard_index(id)];
  std::lock_guard<std::mutex> lock(shard.mutex);
  return replace_locked(shard.items, id, std::move(name), value,
                        expected_version);
}

UpdateResult
ShardedStorage::patch(std::uint64_t id, const std::optional<std::string>& name,
                      const std::optional<std::int64_t>& value,
                      std::optional<std::uint64_t> expected_version) {
  Shard& shard = shards_[shard_index(id)];
  std::lock_guard<std::mutex> lock(shard.mutex);
  return patch_locked(shard.items, id, name, value, expected_version);
}

UpdateResult ShardedStorage::increment(std::uint64_t id, std::int64_t delta) {
  Shard& shard = shards_[shard_index(id)];
  std::lock_guard<std::mutex> lock(shard.mutex);
  return increment_locked(shard.items, id, delta);
}

bool ShardedStorage::erase(std::uint64_t id) {
  Shard& shard = shards_[shard_index(id)];
  std::lock_guard<std::mutex> lock(shard.mutex);
  return shard.items.erase(id) != 0;
}

std::size_t ShardedStorage::size() const {
  std::vector<std::unique_lock<std::mutex>> locks;
  locks.reserve(shard_count_);
  for (std::size_t i = 0; i < shard_count_; ++i) {
    locks.emplace_back(shards_[i].mutex);
  }
  std::size_t total = 0;
  for (std::size_t i = 0; i < shard_count_; ++i) {
    total += shards_[i].items.size();
  }
  return total;
}
