#include <getopt.h>

#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "server.hpp"

namespace {

kv::Server* g_server = nullptr;

void on_signal(int) {
  if (g_server != nullptr) {
    g_server->request_stop();  // only writes to an eventfd: async-signal-safe
  }
}

void usage(std::FILE* to) {
  std::fputs(
      "Usage: kvserver [options]\n"
      "  -b, --bind ADDRESS       IPv4 address to listen on (default 127.0.0.1)\n"
      "  -p, --port PORT          TCP port, 0 picks a free one (default 7878)\n"
      "  -t, --threads N          worker threads (default: number of CPU threads)\n"
      "  -s, --shards N           hash table shards (default 64)\n"
      "  -c, --max-connections N  simultaneous connections allowed (default 4096)\n"
      "  -h, --help               show this help\n"
      "\n"
      "There is no authentication: keep it on 127.0.0.1 unless you know what you are doing.\n",
      to);
}

bool parse_number(const char* text, unsigned long min, unsigned long max, unsigned long& out) {
  if (text == nullptr || std::isdigit(static_cast<unsigned char>(text[0])) == 0) {
    return false;  // also rejects "-1", which strtoul would silently wrap
  }
  errno = 0;
  char* end = nullptr;
  const unsigned long value = std::strtoul(text, &end, 10);
  if (errno != 0 || *end != '\0' || value < min || value > max) {
    return false;
  }
  out = value;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  kv::ServerConfig config;

  static const option kOptions[] = {
      {"bind", required_argument, nullptr, 'b'},
      {"port", required_argument, nullptr, 'p'},
      {"threads", required_argument, nullptr, 't'},
      {"shards", required_argument, nullptr, 's'},
      {"max-connections", required_argument, nullptr, 'c'},
      {"help", no_argument, nullptr, 'h'},
      {nullptr, 0, nullptr, 0},
  };
  int option = 0;
  while ((option = getopt_long(argc, argv, "b:p:t:s:c:h", kOptions, nullptr)) != -1) {
    unsigned long value = 0;
    switch (option) {
      case 'b':
        config.bind_address = optarg;
        break;
      case 'p':
        if (!parse_number(optarg, 0, 65535, value)) {
          std::fprintf(stderr, "kvserver: invalid port '%s'\n", optarg);
          return 2;
        }
        config.port = static_cast<std::uint16_t>(value);
        break;
      case 't':
        if (!parse_number(optarg, 1, 1024, value)) {
          std::fprintf(stderr, "kvserver: invalid thread count '%s' (1-1024)\n", optarg);
          return 2;
        }
        config.threads = static_cast<unsigned>(value);
        break;
      case 's':
        if (!parse_number(optarg, 1, 65536, value)) {
          std::fprintf(stderr, "kvserver: invalid shard count '%s' (1-65536)\n", optarg);
          return 2;
        }
        config.shards = static_cast<std::size_t>(value);
        break;
      case 'c':
        if (!parse_number(optarg, 1, 1000000, value)) {
          std::fprintf(stderr, "kvserver: invalid connection limit '%s'\n", optarg);
          return 2;
        }
        config.max_connections = static_cast<std::size_t>(value);
        break;
      case 'h':
        usage(stdout);
        return 0;
      default:
        usage(stderr);
        return 2;
    }
  }
  if (optind != argc) {
    usage(stderr);
    return 2;
  }

  kv::Server server(config);
  std::string error;
  if (!server.start(error)) {
    std::fprintf(stderr, "kvserver: %s\n", error.c_str());
    return 1;
  }

  g_server = &server;
  struct sigaction action {};
  action.sa_handler = on_signal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
  std::signal(SIGPIPE, SIG_IGN);

  std::printf("kvserver listening on %s:%u (%u threads, %zu shards)\n", config.bind_address.c_str(),
              static_cast<unsigned>(server.port()), server.worker_count(), server.shard_count());
  std::fflush(stdout);

  server.run();
  std::fputs("kvserver: stopped\n", stderr);
  return 0;
}
