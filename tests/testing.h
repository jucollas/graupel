// A minimal test framework (no external dependencies) plus helpers shared by
// the test files: temporary directories and random tables.
#pragma once

#include <cstdint>
#include <functional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "common/types.h"
#include "storage/format.h"

namespace tst {

struct TestCase {
  std::string name;
  void (*fn)();
};
std::vector<TestCase>& registry();

struct Registrar {
  Registrar(const char* name, void (*fn)()) { registry().push_back({name, fn}); }
};

struct Failure {
  std::string message;
};

[[noreturn]] void fail(const char* file, int line, const std::string& message);

template <class T>
std::string to_str(const T& v) {
  if constexpr (std::is_same_v<T, graupel::int128_t>) {
    return graupel::format_int128(v);
  } else if constexpr (std::is_same_v<T, graupel::Value>) {
    return v.to_string() + " (" + v.type.to_string() + ")";
  } else if constexpr (requires(std::ostream& o, const T& x) { o << x; }) {
    std::ostringstream os;
    os << v;
    return os.str();
  } else {
    return "<value>";
  }
}

template <class A, class B>
void check_eq(const A& a, const B& b, const char* ea, const char* eb, const char* file, int line) {
  if (!(a == b)) fail(file, line, std::string(ea) + " == " + eb + " failed: " + to_str(a) + " vs " + to_str(b));
}

// A fresh, empty directory; all of them are removed when the test binary exits.
std::string temp_dir();

// Seed for randomized tests: GRAUPEL_TEST_SEED, or 42.
uint64_t seed();
// Scales the number of iterations of randomized tests: GRAUPEL_TEST_SCALE
// (default 1.0; CI uses smaller values under sanitizers).
int scaled(int iterations);

// A random table with every supported type:
//   k  INT64 in [0, 9]          (group key)
//   v  INT64 in [-1000, 1000]
//   d  DECIMAL(15,2) in [-500.00, 500.00]
//   p  DECIMAL(15,2) in [0.00, 1.00]
//   dt DATE in [1995-01-01, +2000 days]
//   s  TEXT, 9 distinct values (dictionary-encoded unless disabled)
//   t  TEXT, mostly distinct values (stored plain with dict_max_values < rows)
struct RandomTable {
  graupel::Schema schema;
  std::vector<graupel::ColumnData> columns;
};
RandomTable random_table(std::mt19937_64& rng, size_t rows);

}  // namespace tst

#define TEST(name)                                                    \
  static void name();                                                 \
  static const ::tst::Registrar name##_registrar(#name, &name);       \
  static void name()

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) ::tst::fail(__FILE__, __LINE__, "CHECK(" #cond ")"); \
  } while (0)

#define CHECK_MSG(cond, msg)                                          \
  do {                                                                \
    if (!(cond)) ::tst::fail(__FILE__, __LINE__, (msg));              \
  } while (0)

#define CHECK_EQ(a, b) ::tst::check_eq((a), (b), #a, #b, __FILE__, __LINE__)

#define CHECK_THROWS(stmt)                                                         \
  do {                                                                             \
    bool thrown_ = false;                                                          \
    try {                                                                          \
      stmt;                                                                        \
    } catch (const std::exception&) {                                              \
      thrown_ = true;                                                              \
    }                                                                              \
    if (!thrown_) ::tst::fail(__FILE__, __LINE__, "expected an exception: " #stmt); \
  } while (0)
