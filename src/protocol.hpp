// The text protocol: one request line in, exactly one response line out.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "store.hpp"

namespace kv {

inline constexpr std::size_t kMaxKeyBytes = 256;
inline constexpr std::size_t kMaxValueBytes = 64 * 1024;
// Longest request line a client may send: "SET " + key + " " + value + "\r" with room to spare.
inline constexpr std::size_t kMaxLineBytes = 66 * 1024;

// Counters shared by all threads.
struct Stats {
  std::atomic<std::uint64_t> commands{0};
  std::atomic<std::uint64_t> total_connections{0};
  std::atomic<std::int64_t> active_connections{0};
  unsigned threads = 0;  // set once before the workers start
};

enum class Action { Continue, Close };

// Executes one request line (without its '\n'; one trailing '\r' is ignored) and appends
// exactly one response line, ending in '\n', to `out`. Returns Action::Close when the
// connection must be closed after the response has been sent (QUIT).
//
//   PING                -> PONG
//   SET <key> <value>   -> OK                  (the value is everything after the space
//                                               that follows the key, spaces included)
//   GET <key>           -> VALUE <value> | NOT_FOUND
//   DEL <key>           -> DELETED | NOT_FOUND
//   STATS               -> STATS keys=.. connections=.. total_connections=.. commands=.. threads=..
//   QUIT                -> BYE (then the connection is closed)
//   anything else       -> ERR <reason>
// Command names are case-insensitive.
Action handle_line(std::string_view line, Store& store, Stats& stats, std::string& out);

}  // namespace kv
