#include "testing.h"

#include <unistd.h>

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>

#include "common/util.h"

namespace tst {

std::vector<TestCase>& registry() {
  static std::vector<TestCase> tests;
  return tests;
}

void fail(const char* file, int line, const std::string& message) {
  throw Failure{std::string(file) + ":" + std::to_string(line) + ": " + message};
}

namespace {

struct TempDirs {
  std::vector<std::filesystem::path> dirs;
  ~TempDirs() {
    for (const auto& d : dirs) {
      std::error_code ec;
      std::filesystem::remove_all(d, ec);
    }
  }
};
TempDirs& temp_dirs() {
  static TempDirs t;
  return t;
}

}  // namespace

std::string temp_dir() {
  static int counter = 0;
  const auto dir = std::filesystem::temp_directory_path() /
                   ("graupel_test_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  temp_dirs().dirs.push_back(dir);
  return dir.string();
}

uint64_t seed() {
  const char* s = std::getenv("GRAUPEL_TEST_SEED");
  return s != nullptr ? std::strtoull(s, nullptr, 10) : 42;
}

int scaled(int iterations) {
  const char* s = std::getenv("GRAUPEL_TEST_SCALE");
  const double f = s != nullptr ? std::strtod(s, nullptr) : 1.0;
  const int n = static_cast<int>(iterations * f);
  return n < 1 ? 1 : n;
}

RandomTable random_table(std::mt19937_64& rng, size_t rows) {
  using namespace graupel;
  RandomTable t;
  t.schema = parse_schema("k:int64,v:int64,d:decimal(15,2),p:decimal(15,2),dt:date,s:text,t:text");
  for (const ColumnSpec& c : t.schema) t.columns.emplace_back(c.type);
  auto uni = [&](int64_t lo, int64_t hi) { return std::uniform_int_distribution<int64_t>(lo, hi)(rng); };
  static const char* kWords[] = {"", "a", "ab", "b", "ba", "c", "zz", "AIR", "MAIL"};
  static const char kAlphabet[] = "abcxyz ";
  const int32_t base = parse_date("1995-01-01");
  for (size_t r = 0; r < rows; ++r) {
    t.columns[0].ints.push_back(uni(0, 9));
    t.columns[1].ints.push_back(uni(-1000, 1000));
    t.columns[2].ints.push_back(uni(-50000, 50000));
    t.columns[3].ints.push_back(uni(0, 100));
    t.columns[4].dates.push_back(base + static_cast<int32_t>(uni(0, 2000)));
    t.columns[5].append_text(kWords[uni(0, 8)]);
    std::string s;
    for (int64_t n = uni(0, 12); n > 0; --n) s += kAlphabet[uni(0, 6)];
    t.columns[6].append_text(s);
  }
  return t;
}

}  // namespace tst

int main(int argc, char** argv) {
  const std::string filter = argc > 1 ? argv[1] : "";
  int passed = 0;
  int failed = 0;
  for (const tst::TestCase& t : tst::registry()) {
    if (!filter.empty() && t.name.find(filter) == std::string::npos) continue;
    const double t0 = graupel::now_ms();
    try {
      t.fn();
      ++passed;
      std::cout << "[ PASS ] " << t.name << " (" << static_cast<int>(graupel::now_ms() - t0) << " ms)" << std::endl;
    } catch (const tst::Failure& f) {
      ++failed;
      std::cout << "[ FAIL ] " << t.name << "\n         " << f.message << std::endl;
    } catch (const std::exception& e) {
      ++failed;
      std::cout << "[ FAIL ] " << t.name << "\n         unexpected exception: " << e.what() << std::endl;
    }
  }
  std::cout << passed << " passed, " << failed << " failed (seed " << tst::seed() << ")" << std::endl;
  return failed == 0 && passed > 0 ? 0 : 1;
}
