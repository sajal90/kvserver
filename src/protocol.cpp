#include "protocol.hpp"

namespace kv {

namespace {

// `upper` must already be upper-case ASCII.
bool iequals(std::string_view text, std::string_view upper) {
  if (text.size() != upper.size()) {
    return false;
  }
  for (std::size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c >= 'a' && c <= 'z') {
      c = static_cast<char>(c - 'a' + 'A');
    }
    if (c != upper[i]) {
      return false;
    }
  }
  return true;
}

void error(std::string& out, const char* message) {
  out += "ERR ";
  out += message;
  out += '\n';
}

// A key is a single token: 1..kMaxKeyBytes bytes without a space.
// Returns nullptr if valid, otherwise the error message.
const char* check_key(std::string_view key) {
  if (key.empty() || key.find(' ') != std::string_view::npos) {
    return "wrong number of arguments";
  }
  if (key.size() > kMaxKeyBytes) {
    return "key too long";
  }
  return nullptr;
}

}  // namespace

Action handle_line(std::string_view line, Store& store, Stats& stats, std::string& out) {
  stats.commands.fetch_add(1, std::memory_order_relaxed);

  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    error(out, "empty command");
    return Action::Continue;
  }

  const std::size_t space = line.find(' ');
  const std::string_view command = line.substr(0, space);
  const std::string_view rest =
      space == std::string_view::npos ? std::string_view() : line.substr(space + 1);

  if (iequals(command, "PING")) {
    if (!rest.empty()) {
      error(out, "wrong number of arguments");
    } else {
      out += "PONG\n";
    }
    return Action::Continue;
  }

  if (iequals(command, "QUIT")) {
    if (!rest.empty()) {
      error(out, "wrong number of arguments");
      return Action::Continue;
    }
    out += "BYE\n";
    return Action::Close;
  }

  if (iequals(command, "STATS")) {
    if (!rest.empty()) {
      error(out, "wrong number of arguments");
      return Action::Continue;
    }
    out += "STATS keys=" + std::to_string(store.size());
    out += " connections=" + std::to_string(stats.active_connections.load());
    out += " total_connections=" + std::to_string(stats.total_connections.load());
    out += " commands=" + std::to_string(stats.commands.load());
    out += " threads=" + std::to_string(stats.threads);
    out += '\n';
    return Action::Continue;
  }

  if (iequals(command, "GET")) {
    if (const char* problem = check_key(rest)) {
      error(out, problem);
      return Action::Continue;
    }
    const std::size_t mark = out.size();
    out += "VALUE ";
    if (store.get_append(rest, out)) {
      out += '\n';
    } else {
      out.resize(mark);
      out += "NOT_FOUND\n";
    }
    return Action::Continue;
  }

  if (iequals(command, "DEL")) {
    if (const char* problem = check_key(rest)) {
      error(out, problem);
      return Action::Continue;
    }
    out += store.del(rest) ? "DELETED\n" : "NOT_FOUND\n";
    return Action::Continue;
  }

  if (iequals(command, "SET")) {
    const std::size_t split = rest.find(' ');
    if (split == std::string_view::npos) {
      error(out, "wrong number of arguments");
      return Action::Continue;
    }
    const std::string_view key = rest.substr(0, split);
    const std::string_view value = rest.substr(split + 1);
    if (key.empty() || value.empty()) {
      error(out, "wrong number of arguments");
    } else if (key.size() > kMaxKeyBytes) {
      error(out, "key too long");
    } else if (value.size() > kMaxValueBytes) {
      error(out, "value too large");
    } else {
      store.set(key, value);
      out += "OK\n";
    }
    return Action::Continue;
  }

  error(out, "unknown command");
  return Action::Continue;
}

}  // namespace kv
