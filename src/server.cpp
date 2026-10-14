#include "server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace kv {

namespace {

constexpr std::size_t kReadChunk = 16 * 1024;       // bytes read from a socket at a time
constexpr std::size_t kOutHighWater = 256 * 1024;   // stop executing requests above this much unsent output
constexpr std::size_t kShrinkAbove = 64 * 1024;     // give big idle buffers back to the allocator
constexpr int kMaxEvents = 256;
constexpr int kListenBacklog = 1024;

std::string describe(const char* what, int error_number) {
  return std::string(what) + ": " + std::strerror(error_number);
}

void signal_eventfd(int fd) noexcept {
  const int saved_errno = errno;
  const std::uint64_t one = 1;
  const ssize_t ignored = ::write(fd, &one, sizeof one);
  (void)ignored;
  errno = saved_errno;
}

void drain_eventfd(int fd) noexcept {
  std::uint64_t value = 0;
  const ssize_t ignored = ::read(fd, &value, sizeof value);
  (void)ignored;
}

// State of one client connection. Owned by exactly one worker thread.
struct Connection {
  int fd = -1;
  std::uint32_t interest = 0;  // epoll events currently registered
  std::string in;              // received bytes not yet consumed
  std::size_t scan = 0;        // bytes at the front of `in` already known to hold no '\n'
  std::string out;             // response bytes; `out_pos` of them are already sent
  std::size_t out_pos = 0;
  bool closing = false;        // close the connection once `out` has been sent

  std::size_t pending() const { return out.size() - out_pos; }
};

}  // namespace

// A worker thread owns a set of connections and serves them from its own epoll loop, so a
// connection never changes thread and needs no locking. Only the hash table is shared.
class Server::Worker {
 public:
  Worker(Store& store, Stats& stats, std::atomic<bool>& stop)
      : store_(store), stats_(stats), stop_(stop) {}

  ~Worker() {
    join();
    close_everything();
    if (epoll_fd_ >= 0) {
      ::close(epoll_fd_);
    }
    if (wake_fd_ >= 0) {
      ::close(wake_fd_);
    }
  }
  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  bool init(std::string& error) {
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
      error = describe("epoll_create1", errno);
      return false;
    }
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
      error = describe("eventfd", errno);
      return false;
    }
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.ptr = nullptr;  // a null pointer marks the wake-up eventfd
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &event) < 0) {
      error = describe("epoll_ctl", errno);
      return false;
    }
    return true;
  }

  void start() {
    thread_ = std::thread([this] { loop(); });
  }

  void join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  void wake() noexcept { signal_eventfd(wake_fd_); }

  // Called by the acceptor thread: queue a freshly accepted socket for this worker.
  void hand_over(int fd) {
    {
      std::lock_guard<std::mutex> lock(incoming_mutex_);
      incoming_.push_back(fd);
    }
    wake();
  }

 private:
  void loop() {
    std::vector<epoll_event> events(kMaxEvents);
    while (!stop_.load()) {
      const int n = ::epoll_wait(epoll_fd_, events.data(), kMaxEvents, -1);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      for (int i = 0; i < n; ++i) {
        const epoll_event& event = events[static_cast<std::size_t>(i)];
        if (event.data.ptr == nullptr) {
          drain_eventfd(wake_fd_);
          adopt_new_connections();
        } else {
          on_event(static_cast<Connection*>(event.data.ptr), event.events);
        }
      }
    }
    close_everything();
  }

  void adopt_new_connections() {
    std::vector<int> fds;
    {
      std::lock_guard<std::mutex> lock(incoming_mutex_);
      fds.swap(incoming_);
    }
    for (const int fd : fds) {
      auto connection = std::make_unique<Connection>();
      connection->fd = fd;
      connection->interest = EPOLLIN;
      epoll_event event{};
      event.events = EPOLLIN;
      event.data.ptr = connection.get();
      if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) < 0) {
        ::close(fd);
        stats_.active_connections.fetch_sub(1);
        continue;
      }
      connections_.emplace(fd, std::move(connection));
    }
  }

  void on_event(Connection* c, std::uint32_t events) {
    if ((events & EPOLLERR) != 0) {
      close_connection(c);
      return;
    }
    if ((events & EPOLLOUT) != 0) {
      if (!drive(c)) {
        return;
      }
    }
    if ((events & (EPOLLIN | EPOLLHUP)) != 0 && (c->interest & EPOLLIN) != 0) {
      on_readable(c);
      return;
    }
    if ((events & EPOLLHUP) != 0) {
      close_connection(c);
    }
  }

  // Reads once from the socket and serves what arrived. Returns false if `c` was closed.
  bool on_readable(Connection* c) {
    char buffer[kReadChunk];
    for (;;) {
      const ssize_t n = ::recv(c->fd, buffer, sizeof buffer, 0);
      if (n > 0) {
        c->in.append(buffer, static_cast<std::size_t>(n));
        return drive(c);
      }
      if (n == 0) {  // the client closed its end
        close_connection(c);
        return false;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return true;
      }
      close_connection(c);
      return false;
    }
  }

  // Runs requests and sends responses until the connection has nothing left to do.
  //  - while the socket cannot take more output, stop reading (EPOLLOUT only): a client
  //    that does not read its responses cannot make the server buffer without limit;
  //  - otherwise wait for more input (EPOLLIN).
  // Returns false if `c` was closed (it must not be touched afterwards).
  bool drive(Connection* c) {
    for (;;) {
      const bool hit_high_water = process_input(c);
      if (!flush(c)) {
        close_connection(c);
        return false;
      }
      if (c->pending() > 0) {
        if (!set_interest(c, EPOLLOUT)) {
          close_connection(c);
          return false;
        }
        return true;
      }
      if (c->closing) {
        close_connection(c);
        return false;
      }
      if (!hit_high_water) {
        break;
      }
    }
    if (!set_interest(c, EPOLLIN)) {
      close_connection(c);
      return false;
    }
    return true;
  }

  // Executes every complete request line in c->in (stopping when too much output is
  // pending). Returns true if it stopped early because of that limit.
  bool process_input(Connection* c) {
    std::string& in = c->in;
    std::size_t pos = 0;
    bool hit_high_water = false;

    while (!c->closing) {
      if (c->pending() >= kOutHighWater) {
        hit_high_water = true;
        break;
      }
      const std::size_t from = std::max(pos, c->scan);
      const void* found =
          from < in.size() ? std::memchr(in.data() + from, '\n', in.size() - from) : nullptr;
      if (found == nullptr) {
        c->scan = in.size();
        if (in.size() - pos > kMaxLineBytes) {
          reject_oversized_line(c);
        }
        break;
      }
      const std::size_t newline = static_cast<std::size_t>(static_cast<const char*>(found) - in.data());
      const std::size_t length = newline - pos;
      if (length > kMaxLineBytes) {
        reject_oversized_line(c);
        break;
      }
      const std::string_view line(in.data() + pos, length);
      const Action action = handle_line(line, store_, stats_, c->out);
      pos = newline + 1;
      if (action == Action::Close) {
        c->closing = true;
      }
    }

    if (c->closing) {
      in.clear();  // nothing after QUIT or a protocol error is looked at
      c->scan = 0;
    } else {
      if (pos > 0) {
        in.erase(0, pos);
      }
      c->scan = c->scan > pos ? c->scan - pos : 0;
    }
    if (in.capacity() > kShrinkAbove && in.size() < kReadChunk) {
      in.shrink_to_fit();
    }
    return hit_high_water;
  }

  static void reject_oversized_line(Connection* c) {
    c->out += "ERR line too long\n";
    c->closing = true;
  }

  // Sends as much pending output as the socket accepts. Returns false on a socket error.
  bool flush(Connection* c) {
    while (c->pending() > 0) {
      const ssize_t n =
          ::send(c->fd, c->out.data() + c->out_pos, c->pending(), MSG_NOSIGNAL);
      if (n > 0) {
        c->out_pos += static_cast<std::size_t>(n);
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return true;  // the rest stays queued until the socket is writable again
      }
      return false;
    }
    c->out.clear();
    c->out_pos = 0;
    if (c->out.capacity() > kShrinkAbove) {
      c->out.shrink_to_fit();
    }
    return true;
  }

  bool set_interest(Connection* c, std::uint32_t interest) {
    if (c->interest == interest) {
      return true;
    }
    epoll_event event{};
    event.events = interest;
    event.data.ptr = c;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, c->fd, &event) < 0) {
      return false;
    }
    c->interest = interest;
    return true;
  }

  void close_connection(Connection* c) {
    const int fd = c->fd;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    ::close(fd);
    stats_.active_connections.fetch_sub(1);
    connections_.erase(fd);  // destroys *c
  }

  void close_everything() {
    for (auto& entry : connections_) {
      ::close(entry.first);
      stats_.active_connections.fetch_sub(1);
    }
    connections_.clear();
    std::vector<int> leftover;
    {
      std::lock_guard<std::mutex> lock(incoming_mutex_);
      leftover.swap(incoming_);
    }
    for (const int fd : leftover) {
      ::close(fd);
      stats_.active_connections.fetch_sub(1);
    }
  }

  Store& store_;
  Stats& stats_;
  std::atomic<bool>& stop_;
  int epoll_fd_ = -1;
  int wake_fd_ = -1;
  std::thread thread_;
  std::unordered_map<int, std::unique_ptr<Connection>> connections_;  // worker thread only
  std::mutex incoming_mutex_;
  std::vector<int> incoming_;  // sockets from the acceptor, guarded by incoming_mutex_
};

Server::Server(ServerConfig config) : config_(std::move(config)), store_(config_.shards) {}

Server::~Server() {
  shutdown();
  workers_.clear();
  for (const int fd : {listen_fd_, accept_epoll_, stop_fd_}) {
    if (fd >= 0) {
      ::close(fd);
    }
  }
}

bool Server::start(std::string& error) {
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (listen_fd_ < 0) {
    error = describe("socket", errno);
    return false;
  }
  const int yes = 1;
  if (::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) < 0) {
    error = describe("setsockopt(SO_REUSEADDR)", errno);
    return false;
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(config_.port);
  if (::inet_pton(AF_INET, config_.bind_address.c_str(), &address.sin_addr) != 1) {
    error = "invalid IPv4 address: " + config_.bind_address;
    return false;
  }
  if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&address), sizeof address) < 0) {
    error = describe("bind", errno);
    return false;
  }
  if (::listen(listen_fd_, kListenBacklog) < 0) {
    error = describe("listen", errno);
    return false;
  }
  socklen_t length = sizeof address;
  if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) < 0) {
    error = describe("getsockname", errno);
    return false;
  }
  port_ = ntohs(address.sin_port);

  stop_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  accept_epoll_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (stop_fd_ < 0 || accept_epoll_ < 0) {
    error = describe("eventfd/epoll_create1", errno);
    return false;
  }
  for (const int fd : {listen_fd_, stop_fd_}) {
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = fd;
    if (::epoll_ctl(accept_epoll_, EPOLL_CTL_ADD, fd, &event) < 0) {
      error = describe("epoll_ctl", errno);
      return false;
    }
  }

  unsigned count = config_.threads;
  if (count == 0) {
    count = std::max(1U, std::thread::hardware_concurrency());
  }
  stats_.threads = count;
  for (unsigned i = 0; i < count; ++i) {
    auto worker = std::make_unique<Worker>(store_, stats_, stop_);
    if (!worker->init(error)) {
      return false;
    }
    workers_.push_back(std::move(worker));
  }
  for (auto& worker : workers_) {
    worker->start();
  }
  return true;
}

void Server::run() {
  epoll_event events[8];
  bool running = true;
  while (running) {
    const int n = ::epoll_wait(accept_epoll_, events, 8, -1);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    for (int i = 0; i < n; ++i) {
      if (events[i].data.fd == stop_fd_) {
        running = false;
      } else if (events[i].data.fd == listen_fd_) {
        accept_connections();
      }
    }
  }
  shutdown();
}

void Server::request_stop() noexcept { signal_eventfd(stop_fd_); }

void Server::shutdown() {
  stop_.store(true);
  for (auto& worker : workers_) {
    worker->wake();
  }
  for (auto& worker : workers_) {
    worker->join();
  }
}

void Server::accept_connections() {
  for (;;) {
    const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) {
        continue;
      }
      if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
        // Out of descriptors or memory: back off briefly instead of spinning.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      return;  // EAGAIN (nothing left to accept) or an error to retry on the next wake-up
    }
    if (stats_.active_connections.load() >= static_cast<std::int64_t>(config_.max_connections)) {
      static const char kBusy[] = "ERR too many connections\n";
      const ssize_t ignored = ::send(fd, kBusy, sizeof kBusy - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
      (void)ignored;
      ::close(fd);
      continue;
    }
    const int yes = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    stats_.total_connections.fetch_add(1);
    stats_.active_connections.fetch_add(1);
    workers_[next_worker_]->hand_over(fd);
    next_worker_ = (next_worker_ + 1) % workers_.size();
  }
}

}  // namespace kv
