// Unit tests for the hash table and the protocol. No sockets involved.
#include <cstdint>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "minitest.hpp"
#include "protocol.hpp"
#include "store.hpp"

using kv::Action;
using kv::Store;

// ---------------------------------------------------------------- hash function

TEST(fnv1a_matches_published_test_vectors) {
  CHECK_EQ(kv::fnv1a(""), 0xcbf29ce484222325ULL);
  CHECK_EQ(kv::fnv1a("a"), 0xaf63dc4c8601ec8cULL);
  CHECK_EQ(kv::fnv1a("b"), 0xaf63df4c8601f1a5ULL);
  CHECK_EQ(kv::fnv1a("foobar"), 0x85944171f73967e8ULL);
}

TEST(fnv1a_seed_changes_the_hash) {
  CHECK(kv::fnv1a("key", 1) != kv::fnv1a("key", 2));
}

// ---------------------------------------------------------------- Store

TEST(store_set_get_del) {
  Store store;
  std::string value;
  CHECK(!store.get("missing", value));
  store.set("alpha", "1");
  store.set("beta", "2");
  CHECK_EQ(store.size(), std::size_t{2});
  CHECK(store.get("alpha", value));
  CHECK_EQ(value, std::string("1"));
  CHECK(store.del("alpha"));
  CHECK(!store.del("alpha"));
  CHECK(!store.get("alpha", value));
  CHECK_EQ(store.size(), std::size_t{1});
}

TEST(store_overwrite_keeps_one_entry) {
  Store store;
  store.set("k", "old");
  store.set("k", "a much longer replacement value");
  std::string value;
  CHECK(store.get("k", value));
  CHECK_EQ(value, std::string("a much longer replacement value"));
  CHECK_EQ(store.size(), std::size_t{1});
}

TEST(store_get_append_appends_and_leaves_out_alone_on_miss) {
  Store store;
  store.set("k", "world");
  std::string out = "hello ";
  CHECK(store.get_append("k", out));
  CHECK_EQ(out, std::string("hello world"));
  CHECK(!store.get_append("nope", out));
  CHECK_EQ(out, std::string("hello world"));
}

TEST(store_keys_and_values_are_arbitrary_bytes) {
  Store store;
  const std::string key("a b\0c", 5);
  const std::string value("x\0y\r", 4);
  store.set(key, value);
  std::string out;
  CHECK(store.get(key, out));
  CHECK_EQ(out, value);
  CHECK(!store.get("a b", out));
}

TEST(store_shard_counts_are_handled) {
  for (const std::size_t shards : {std::size_t{0}, std::size_t{1}, std::size_t{7}, std::size_t{64}}) {
    Store store(shards);
    CHECK(store.shard_count() >= 1);
    for (int i = 0; i < 500; ++i) {
      store.set("k" + std::to_string(i), std::to_string(i));
    }
    CHECK_EQ(store.size(), std::size_t{500});
    std::string out;
    CHECK(store.get("k499", out));
    CHECK_EQ(out, std::string("499"));
  }
}

TEST(store_grows_and_keeps_every_key) {
  Store store(4);  // few shards, so each one has to rehash many times
  const int count = 100000;
  for (int i = 0; i < count; ++i) {
    store.set("key-" + std::to_string(i), "value-" + std::to_string(i));
  }
  CHECK_EQ(store.size(), static_cast<std::size_t>(count));
  // The table must have grown: at most 75% of the buckets are in use (short chains).
  CHECK(store.size() * 4 <= store.bucket_count() * 3);
  std::string out;
  int wrong = 0;
  for (int i = 0; i < count; ++i) {
    if (!store.get("key-" + std::to_string(i), out) || out != "value-" + std::to_string(i)) {
      ++wrong;
    }
  }
  CHECK_EQ(wrong, 0);
  for (int i = 1; i < count; i += 2) {
    CHECK(store.del("key-" + std::to_string(i)));
  }
  CHECK_EQ(store.size(), static_cast<std::size_t>(count / 2));
  CHECK(!store.get("key-1", out));
  CHECK(store.get("key-2", out));
}

// Random operations compared, step by step, against std::unordered_map.
TEST(store_matches_a_reference_model_under_random_operations) {
  Store store(8);
  std::unordered_map<std::string, std::string> model;
  std::mt19937_64 random(12345);
  int mismatches = 0;
  for (int step = 0; step < 200000; ++step) {
    const std::string key = "k" + std::to_string(random() % 3000);
    const int operation = static_cast<int>(random() % 3);
    if (operation == 0) {
      const std::string value(random() % 40 + 1, static_cast<char>('a' + random() % 26));
      store.set(key, value);
      model[key] = value;
    } else if (operation == 1) {
      std::string out;
      const bool found = store.get(key, out);
      const auto it = model.find(key);
      if (found != (it != model.end()) || (found && out != it->second)) {
        ++mismatches;
      }
    } else {
      if (store.del(key) != (model.erase(key) == 1)) {
        ++mismatches;
      }
    }
  }
  CHECK_EQ(mismatches, 0);
  CHECK_EQ(store.size(), model.size());
}

// Run under ThreadSanitizer (make tsan-test) this also proves the locking is right.
TEST(store_is_safe_under_concurrent_access) {
  Store store(16);
  const int threads = 8;
  const int per_thread = 5000;
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t) {
    pool.emplace_back([&store, t] {
      std::string out;
      for (int i = 0; i < per_thread; ++i) {
        const std::string own = "own-" + std::to_string(t) + "-" + std::to_string(i);
        store.set(own, own);
        CHECK(store.get(own, out));
        CHECK_EQ(out, own);
        store.set("hot-" + std::to_string(i % 10), own);  // many writers, same keys
        store.get("hot-" + std::to_string((i + 3) % 10), out);
        if (i % 2 == 0) {
          CHECK(store.del(own));
        }
      }
    });
  }
  for (std::thread& thread : pool) {
    thread.join();
  }
  // Each thread keeps the odd-numbered keys, and the ten hot keys exist once.
  CHECK_EQ(store.size(), static_cast<std::size_t>(threads * (per_thread / 2) + 10));
}

// ---------------------------------------------------------------- protocol

namespace {

struct Session {
  Store store;
  kv::Stats stats;

  std::string run(const std::string& line, Action* action = nullptr) {
    std::string out;
    const Action result = kv::handle_line(line, store, stats, out);
    if (action != nullptr) {
      *action = result;
    }
    return out;
  }
};

}  // namespace

TEST(protocol_basic_commands) {
  Session s;
  CHECK_EQ(s.run("PING"), std::string("PONG\n"));
  CHECK_EQ(s.run("SET name Sajal"), std::string("OK\n"));
  CHECK_EQ(s.run("GET name"), std::string("VALUE Sajal\n"));
  CHECK_EQ(s.run("GET other"), std::string("NOT_FOUND\n"));
  CHECK_EQ(s.run("DEL name"), std::string("DELETED\n"));
  CHECK_EQ(s.run("DEL name"), std::string("NOT_FOUND\n"));
  CHECK_EQ(s.run("GET name"), std::string("NOT_FOUND\n"));
}

TEST(protocol_command_names_are_case_insensitive) {
  Session s;
  CHECK_EQ(s.run("set k v"), std::string("OK\n"));
  CHECK_EQ(s.run("Get k"), std::string("VALUE v\n"));
  CHECK_EQ(s.run("pInG"), std::string("PONG\n"));
  CHECK_EQ(s.run("dEl k"), std::string("DELETED\n"));
}

TEST(protocol_value_is_everything_after_the_key_including_spaces) {
  Session s;
  CHECK_EQ(s.run("SET k hello brave new world"), std::string("OK\n"));
  CHECK_EQ(s.run("GET k"), std::string("VALUE hello brave new world\n"));
  CHECK_EQ(s.run("SET k   padded  "), std::string("OK\n"));
  CHECK_EQ(s.run("GET k"), std::string("VALUE   padded  \n"));
}

TEST(protocol_ignores_one_trailing_carriage_return) {
  Session s;
  CHECK_EQ(s.run("SET k v\r"), std::string("OK\n"));
  CHECK_EQ(s.run("GET k\r"), std::string("VALUE v\n"));
  CHECK_EQ(s.run("PING\r"), std::string("PONG\n"));
}

TEST(protocol_errors) {
  Session s;
  CHECK_EQ(s.run(""), std::string("ERR empty command\n"));
  CHECK_EQ(s.run("\r"), std::string("ERR empty command\n"));
  CHECK_EQ(s.run("FLY"), std::string("ERR unknown command\n"));
  for (const char* bad : {"PING x", "GET", "GET a b", "GET  a", "DEL", "DEL a b", "SET", "SET k",
                          "SET k ", "SET  v", "STATS x", "QUIT now"}) {
    CHECK_EQ(s.run(bad), std::string("ERR wrong number of arguments\n"));
  }
}

TEST(protocol_key_and_value_limits) {
  Session s;
  const std::string key_ok(kv::kMaxKeyBytes, 'k');
  const std::string key_long(kv::kMaxKeyBytes + 1, 'k');
  const std::string value_ok(kv::kMaxValueBytes, 'v');
  const std::string value_big(kv::kMaxValueBytes + 1, 'v');
  CHECK_EQ(s.run("SET " + key_ok + " x"), std::string("OK\n"));
  CHECK_EQ(s.run("SET " + key_long + " x"), std::string("ERR key too long\n"));
  CHECK_EQ(s.run("GET " + key_long), std::string("ERR key too long\n"));
  CHECK_EQ(s.run("DEL " + key_long), std::string("ERR key too long\n"));
  CHECK_EQ(s.run("SET k " + value_ok), std::string("OK\n"));
  CHECK_EQ(s.run("GET k"), "VALUE " + value_ok + "\n");
  CHECK_EQ(s.run("SET k " + value_big), std::string("ERR value too large\n"));
  CHECK_EQ(s.run("GET k"), "VALUE " + value_ok + "\n");  // the failed SET changed nothing
}

TEST(protocol_quit_closes_after_bye) {
  Session s;
  Action action = Action::Continue;
  CHECK_EQ(s.run("QUIT", &action), std::string("BYE\n"));
  CHECK(action == Action::Close);
  CHECK_EQ(s.run("PING", &action), std::string("PONG\n"));
  CHECK(action == Action::Continue);
}

TEST(protocol_stats_line) {
  Session s;
  s.stats.threads = 3;
  s.stats.active_connections = 2;
  s.stats.total_connections = 9;
  s.run("SET a 1");
  s.run("SET b 2");
  CHECK_EQ(s.run("STATS"),
           std::string("STATS keys=2 connections=2 total_connections=9 commands=3 threads=3\n"));
}

// Whatever a client sends, it gets exactly one line back (a single '\n' at the very end).
TEST(protocol_always_answers_with_exactly_one_line) {
  Session s;
  s.run("SET known value");
  std::mt19937 random(2024);
  const std::vector<std::string> words = {"GET", "SET", "DEL", "PING", "STATS", "QUIT", "known",
                                          "x",   "",    " ",   "\r",   "value", "\t",    "é"};
  int bad = 0;
  for (int i = 0; i < 20000; ++i) {
    std::string line;
    const int parts = static_cast<int>(random() % 5);
    for (int p = 0; p < parts; ++p) {
      line += words[random() % words.size()];
      if (random() % 3 != 0) {
        line += ' ';
      }
    }
    const std::string reply = s.run(line);
    if (reply.empty() || reply.back() != '\n' || reply.find('\n') != reply.size() - 1) {
      ++bad;
    }
  }
  CHECK_EQ(bad, 0);
}

int main(int argc, char** argv) { return minitest::run_all(argc, argv); }
