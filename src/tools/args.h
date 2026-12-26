// Minimal "--key value" / "--flag" command-line parsing for the CLI.
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "common/types.h"

namespace graupel {

class Args {
 public:
  // Parses argv[start..argc). Every argument must be "--name" optionally
  // followed by a value (anything that does not start with "--").
  Args(int argc, char** argv, int start, std::set<std::string> known) {
    for (int i = start; i < argc; ++i) {
      const std::string a = argv[i];
      if (!a.starts_with("--")) throw Error("unexpected argument '" + a + "'");
      const std::string key = a.substr(2);
      if (!known.contains(key)) throw Error("unknown option --" + key);
      if (i + 1 < argc && !std::string(argv[i + 1]).starts_with("--")) {
        values_[key] = argv[++i];
      } else {
        values_[key] = "";
        flags_.insert(key);
      }
    }
  }

  bool has(const std::string& key) const { return values_.contains(key); }
  bool flag(const std::string& key) const { return flags_.contains(key); }

  std::string get(const std::string& key, const std::string& def = "") const {
    auto it = values_.find(key);
    return it == values_.end() ? def : it->second;
  }
  std::string require(const std::string& key) const {
    auto it = values_.find(key);
    if (it == values_.end() || it->second.empty()) throw Error("missing required option --" + key);
    return it->second;
  }
  int64_t get_int(const std::string& key, int64_t def) const {
    return has(key) ? parse_int64(require(key)) : def;
  }
  std::vector<int64_t> get_int_list(const std::string& key, std::vector<int64_t> def) const {
    if (!has(key)) return def;
    std::vector<int64_t> out;
    for (const std::string& s : split(require(key))) out.push_back(parse_int64(s));
    return out;
  }
  std::vector<std::string> get_list(const std::string& key) const { return has(key) ? split(require(key)) : std::vector<std::string>{}; }

  static std::vector<std::string> split(const std::string& s, char sep = ',') {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
      if (c == sep) {
        if (!cur.empty()) out.push_back(cur);
        cur.clear();
      } else {
        cur += c;
      }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
  }

 private:
  std::map<std::string, std::string> values_;
  std::set<std::string> flags_;
};

}  // namespace graupel
