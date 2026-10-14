#include "store.hpp"

#include <chrono>
#include <exception>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace kv {

namespace {

// Every process seeds its hash differently, so an attacker cannot precompute keys
// that all land in one bucket (hash flooding).
std::uint64_t make_seed() {
  std::uint64_t entropy = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  try {
    std::random_device device;
    entropy ^= (static_cast<std::uint64_t>(device()) << 32) ^ static_cast<std::uint64_t>(device());
  } catch (const std::exception&) {
    // keep the clock-based value
  }
  return kFnvOffsetBasis ^ entropy;
}

}  // namespace

struct Store::Node {
  std::uint64_t hash;
  std::string key;
  std::string value;
  std::unique_ptr<Node> next;

  Node(std::uint64_t h, std::string_view k, std::string_view v) : hash(h), key(k), value(v) {}
};

// One shard: a chained hash table that doubles its bucket array when it is 75% full.
// alignas(64) keeps neighbouring shards' locks on different cache lines (no false sharing).
class alignas(64) Store::Shard {
 public:
  Shard() : buckets_(kInitialBuckets) {}
  ~Shard() { release_all(); }
  Shard(const Shard&) = delete;
  Shard& operator=(const Shard&) = delete;

  void set(std::uint64_t hash, std::string_view key, std::string_view value) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    std::size_t index = index_for(hash);
    for (Node* node = buckets_[index].get(); node != nullptr; node = node->next.get()) {
      if (node->hash == hash && node->key == key) {
        node->value.assign(value.data(), value.size());
        return;
      }
    }
    if (count_ + 1 > buckets_.size() / 4 * 3) {
      rehash(buckets_.size() * 2);
      index = index_for(hash);
    }
    auto node = std::make_unique<Node>(hash, key, value);
    node->next = std::move(buckets_[index]);
    buckets_[index] = std::move(node);
    ++count_;
  }

  bool get_append(std::uint64_t hash, std::string_view key, std::string& out) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const Node* node = buckets_[index_for(hash)].get(); node != nullptr;
         node = node->next.get()) {
      if (node->hash == hash && node->key == key) {
        out.append(node->value);
        return true;
      }
    }
    return false;
  }

  bool erase(std::uint64_t hash, std::string_view key) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    std::unique_ptr<Node>* link = &buckets_[index_for(hash)];
    while (*link) {
      Node* node = link->get();
      if (node->hash == hash && node->key == key) {
        *link = std::move(node->next);  // unlink; the old node is destroyed here
        --count_;
        return true;
      }
      link = &node->next;
    }
    return false;
  }

  std::size_t size() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return count_;
  }

  std::size_t bucket_count() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return buckets_.size();
  }

 private:
  static constexpr std::size_t kInitialBuckets = 16;  // must stay a power of two

  std::size_t index_for(std::uint64_t hash) const noexcept {
    return static_cast<std::size_t>(hash) & (buckets_.size() - 1);
  }

  // Moves every node into a bigger bucket array. Relinks nodes, allocates nothing per node.
  void rehash(std::size_t new_size) {
    std::vector<std::unique_ptr<Node>> fresh(new_size);
    for (auto& head : buckets_) {
      while (head) {
        std::unique_ptr<Node> node = std::move(head);
        head = std::move(node->next);
        const std::size_t index = static_cast<std::size_t>(node->hash) & (new_size - 1);
        node->next = std::move(fresh[index]);
        fresh[index] = std::move(node);
      }
    }
    buckets_.swap(fresh);
  }

  // Frees all nodes in a loop. Destroying a long chain of unique_ptrs would recurse.
  void release_all() noexcept {
    for (auto& head : buckets_) {
      while (head) {
        std::unique_ptr<Node> next = std::move(head->next);
        head = std::move(next);
      }
    }
    count_ = 0;
  }

  mutable std::shared_mutex mutex_;
  std::vector<std::unique_ptr<Node>> buckets_;
  std::size_t count_ = 0;
};

Store::Store(std::size_t shard_count)
    : shard_count_(shard_count == 0 ? 1 : shard_count),
      seed_(make_seed()),
      shards_(new Shard[shard_count_]) {}

Store::~Store() = default;

std::size_t Store::shard_index(std::uint64_t hash) const noexcept {
  // Shard from the high bits, bucket (inside the shard) from the low bits.
  return static_cast<std::size_t>((hash >> 32) % shard_count_);
}

void Store::set(std::string_view key, std::string_view value) {
  const std::uint64_t hash = fnv1a(key, seed_);
  shards_[shard_index(hash)].set(hash, key, value);
}

bool Store::get_append(std::string_view key, std::string& out) const {
  const std::uint64_t hash = fnv1a(key, seed_);
  return shards_[shard_index(hash)].get_append(hash, key, out);
}

bool Store::get(std::string_view key, std::string& out) const {
  std::string value;
  if (!get_append(key, value)) {
    return false;
  }
  out = std::move(value);
  return true;
}

bool Store::del(std::string_view key) {
  const std::uint64_t hash = fnv1a(key, seed_);
  return shards_[shard_index(hash)].erase(hash, key);
}

std::size_t Store::size() const {
  std::size_t total = 0;
  for (std::size_t i = 0; i < shard_count_; ++i) {
    total += shards_[i].size();
  }
  return total;
}

std::size_t Store::bucket_count() const {
  std::size_t total = 0;
  for (std::size_t i = 0; i < shard_count_; ++i) {
    total += shards_[i].bucket_count();
  }
  return total;
}

}  // namespace kv
