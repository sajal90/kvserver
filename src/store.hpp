// Sharded, thread-safe hash table (separate chaining) written from scratch.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace kv {

inline constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

// 64-bit FNV-1a. `basis` lets the Store seed the hash differently in every process.
constexpr std::uint64_t fnv1a(std::string_view data,
                              std::uint64_t basis = kFnvOffsetBasis) noexcept {
  std::uint64_t hash = basis;
  for (const char c : data) {
    hash ^= static_cast<unsigned char>(c);
    hash *= kFnvPrime;
  }
  return hash;
}

// The key space is split into shards. Each shard has its own readers-writer lock and
// its own bucket array, so threads working on different shards never contend.
// All public methods are thread-safe.
class Store {
 public:
  explicit Store(std::size_t shard_count = 64);
  ~Store();
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  // Inserts the key or overwrites its value.
  void set(std::string_view key, std::string_view value);
  // Appends the value to `out` and returns true, or returns false (and leaves `out`
  // untouched) if the key does not exist.
  bool get_append(std::string_view key, std::string& out) const;
  // Like get_append, but replaces the contents of `out`.
  bool get(std::string_view key, std::string& out) const;
  // Removes the key. Returns whether it existed.
  bool del(std::string_view key);
  // Number of keys (exact when no other thread is writing).
  std::size_t size() const;
  std::size_t shard_count() const noexcept { return shard_count_; }
  // Total number of buckets over all shards. For diagnostics and tests: size() should
  // never exceed 75% of it, which keeps the chains short.
  std::size_t bucket_count() const;

 private:
  struct Node;
  class Shard;

  std::size_t shard_index(std::uint64_t hash) const noexcept;

  std::size_t shard_count_;
  std::uint64_t seed_;
  std::unique_ptr<Shard[]> shards_;
};

}  // namespace kv
