// TCP server: one acceptor thread plus N worker threads, each running its own epoll loop.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "protocol.hpp"
#include "store.hpp"

namespace kv {

struct ServerConfig {
  std::string bind_address = "127.0.0.1";
  std::uint16_t port = 7878;           // 0 = let the kernel pick a free port
  unsigned threads = 0;                // 0 = one worker per hardware thread
  std::size_t shards = 64;
  std::size_t max_connections = 4096;
};

class Server {
 public:
  explicit Server(ServerConfig config);
  ~Server();
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // Opens the listening socket and starts the worker threads.
  // On failure returns false and describes the problem in `error`.
  bool start(std::string& error);

  // Accepts connections until request_stop() is called, then shuts the workers down.
  void run();

  // Asks run() to return. Async-signal-safe, so it may be called from a signal handler.
  void request_stop() noexcept;

  std::uint16_t port() const noexcept { return port_; }
  unsigned worker_count() const noexcept { return stats_.threads; }
  std::size_t shard_count() const noexcept { return store_.shard_count(); }

 private:
  class Worker;

  void accept_connections();
  void shutdown();

  ServerConfig config_;
  Store store_;
  Stats stats_;
  std::atomic<bool> stop_{false};
  int listen_fd_ = -1;
  int accept_epoll_ = -1;
  int stop_fd_ = -1;
  std::uint16_t port_ = 0;
  std::size_t next_worker_ = 0;
  std::vector<std::unique_ptr<Worker>> workers_;
};

}  // namespace kv
