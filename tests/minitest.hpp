// A tiny test harness (no external dependency): TEST(name) { CHECK(...); CHECK_EQ(a, b); }
#pragma once

#include <atomic>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace minitest {

struct TestCase {
  const char* name;
  void (*function)();
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> tests;
  return tests;
}

// Atomic, because tests may call CHECK from several threads.
inline std::atomic<int>& failure_count() {
  static std::atomic<int> count{0};
  return count;
}

struct Registrar {
  Registrar(const char* name, void (*function)()) { registry().push_back({name, function}); }
};

inline void report(const char* file, int line, const std::string& message) {
  std::fprintf(stderr, "  %s:%d: %s\n", file, line, message.c_str());
  failure_count().fetch_add(1);
}

template <typename Actual, typename Expected>
void check_equal(const Actual& actual, const Expected& expected, const char* actual_text,
                 const char* expected_text, const char* file, int line) {
  if (actual == expected) {
    return;
  }
  std::ostringstream message;
  message << "CHECK_EQ(" << actual_text << ", " << expected_text << ") failed: got <" << actual
          << ">, expected <" << expected << ">";
  report(file, line, message.str());
}

// Runs every registered test whose name contains argv[1] (all of them without an argument).
inline int run_all(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : "";
  int ran = 0;
  int failed = 0;
  for (const TestCase& test : registry()) {
    if (std::strstr(test.name, filter) == nullptr) {
      continue;
    }
    std::printf("[ RUN  ] %s\n", test.name);
    std::fflush(stdout);
    const int before = failure_count().load();
    test.function();
    ++ran;
    if (failure_count().load() == before) {
      std::printf("[  OK  ] %s\n", test.name);
    } else {
      std::printf("[ FAIL ] %s\n", test.name);
      ++failed;
    }
  }
  std::printf("%d tests, %d failed\n", ran, failed);
  return failed == 0 && ran > 0 ? 0 : 1;
}

}  // namespace minitest

#define TEST(name)                                           \
  static void name();                                        \
  static minitest::Registrar registrar_##name(#name, name);  \
  static void name()

#define CHECK(condition)                                                          \
  do {                                                                            \
    if (!(condition)) {                                                           \
      minitest::report(__FILE__, __LINE__, "CHECK(" #condition ") failed");       \
    }                                                                             \
  } while (false)

#define CHECK_EQ(actual, expected) \
  minitest::check_equal((actual), (expected), #actual, #expected, __FILE__, __LINE__)
