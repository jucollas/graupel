#include "common/types.h"

#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <limits>

namespace graupel {

std::string Type::to_string() const {
  switch (id) {
    case TypeId::Int64: return "INT64";
    case TypeId::Decimal: return "DECIMAL(18," + std::to_string(scale) + ")";
    case TypeId::Date: return "DATE";
    case TypeId::Text: return "TEXT";
    case TypeId::Double: return "DOUBLE";
  }
  return "UNKNOWN";
}

namespace {

std::string lower_trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

int parse_small_int(std::string_view s, std::string_view context) {
  int v = 0;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc() || p != s.data() + s.size()) {
    throw Error("invalid number '" + std::string(s) + "' in " + std::string(context));
  }
  return v;
}

bool is_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

unsigned days_in_month(int y, unsigned m) {
  static constexpr std::array<unsigned, 12> kDays = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  return (m == 2 && is_leap(y)) ? 29u : kDays[m - 1];
}

}  // namespace

Type parse_type(std::string_view s) {
  const std::string t = lower_trim(s);
  if (t == "int64" || t == "bigint" || t == "integer" || t == "int") return Type::int64();
  if (t == "date") return Type::date();
  if (t == "text" || t == "varchar" || t == "string") return Type::text();
  if (t.starts_with("decimal(") && t.ends_with(")")) {
    const std::string inner = t.substr(8, t.size() - 9);
    const size_t comma = inner.find(',');
    if (comma == std::string::npos) throw Error("decimal type needs (precision,scale): '" + t + "'");
    const int precision = parse_small_int(lower_trim(inner.substr(0, comma)), t);
    const int scale = parse_small_int(lower_trim(inner.substr(comma + 1)), t);
    if (precision < 1 || precision > 18 || scale < 0 || scale > precision) {
      throw Error("unsupported decimal type '" + t + "' (precision must be <= 18)");
    }
    return Type::decimal(scale);
  }
  throw Error("unknown type '" + std::string(s) + "'");
}

// Howard Hinnant's algorithms: http://howardhinnant.github.io/date_algorithms.html
int32_t days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2 ? 1 : 0;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int>(doe) - 719468;
}

void civil_from_days(int32_t days, int& y, unsigned& m, unsigned& d) {
  const int z = days + 719468;
  const int era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = static_cast<int>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp < 10 ? mp + 3 : mp - 9;
  y += m <= 2 ? 1 : 0;
}

int32_t parse_date(std::string_view s) {
  auto fail = [&]() -> Error { return Error("invalid date '" + std::string(s) + "' (expected YYYY-MM-DD)"); };
  if (s.size() != 10 || s[4] != '-' || s[7] != '-') throw fail();
  auto digits = [&](size_t pos, size_t n) {
    int v = 0;
    for (size_t k = 0; k < n; ++k) {
      const char c = s[pos + k];
      if (c < '0' || c > '9') throw fail();
      v = v * 10 + (c - '0');
    }
    return v;
  };
  const int y = digits(0, 4);
  const unsigned m = static_cast<unsigned>(digits(5, 2));
  const unsigned d = static_cast<unsigned>(digits(8, 2));
  if (m < 1 || m > 12 || d < 1 || d > days_in_month(y, m)) throw fail();
  return days_from_civil(y, m, d);
}

std::string format_date(int32_t days) {
  int y;
  unsigned m, d;
  civil_from_days(days, y, m, d);
  char buf[32];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", y, m, d);
  return buf;
}

int64_t pow10_i64(int exponent) {
  static constexpr std::array<int64_t, 19> kPow = {1LL,
                                                   10LL,
                                                   100LL,
                                                   1000LL,
                                                   10000LL,
                                                   100000LL,
                                                   1000000LL,
                                                   10000000LL,
                                                   100000000LL,
                                                   1000000000LL,
                                                   10000000000LL,
                                                   100000000000LL,
                                                   1000000000000LL,
                                                   10000000000000LL,
                                                   100000000000000LL,
                                                   1000000000000000LL,
                                                   10000000000000000LL,
                                                   100000000000000000LL,
                                                   1000000000000000000LL};
  if (exponent < 0 || exponent > 18) throw Error("decimal scale out of range: " + std::to_string(exponent));
  return kPow[static_cast<size_t>(exponent)];
}

int64_t parse_int64(std::string_view s) {
  int64_t v = 0;
  const char* begin = s.data();
  if (!s.empty() && s.front() == '+') ++begin;
  auto [p, ec] = std::from_chars(begin, s.data() + s.size(), v);
  if (ec != std::errc() || p != s.data() + s.size() || begin == s.data() + s.size()) {
    throw Error("invalid integer '" + std::string(s) + "'");
  }
  return v;
}

int64_t parse_decimal(std::string_view s, int scale) {
  auto fail = [&](const char* why) { return Error("invalid decimal '" + std::string(s) + "': " + why); };
  size_t i = 0;
  bool negative = false;
  if (i < s.size() && (s[i] == '-' || s[i] == '+')) {
    negative = s[i] == '-';
    ++i;
  }
  constexpr int128_t kMax = std::numeric_limits<int64_t>::max();
  int128_t v = 0;
  bool any_digit = false;
  for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
    v = v * 10 + (s[i] - '0');
    any_digit = true;
    if (v > kMax) throw fail("overflow");
  }
  int frac = 0;
  if (i < s.size() && s[i] == '.') {
    ++i;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
      any_digit = true;
      if (frac == scale) {
        if (s[i] != '0') throw fail("more fractional digits than the column scale");
        continue;
      }
      v = v * 10 + (s[i] - '0');
      ++frac;
      if (v > kMax) throw fail("overflow");
    }
  }
  if (i != s.size() || !any_digit) throw fail("not a number");
  for (; frac < scale; ++frac) {
    v *= 10;
    if (v > kMax) throw fail("overflow");
  }
  return static_cast<int64_t>(negative ? -v : v);
}

int decimal_literal_scale(std::string_view s) {
  const size_t dot = s.find('.');
  if (dot == std::string_view::npos) return 0;
  return static_cast<int>(s.size() - dot - 1);
}

std::string format_int128(int128_t v) {
  if (v == 0) return "0";
  const bool negative = v < 0;
  uint128_t u = negative ? -static_cast<uint128_t>(v) : static_cast<uint128_t>(v);
  char buf[64];
  int p = sizeof buf;
  while (u != 0) {
    buf[--p] = static_cast<char>('0' + static_cast<int>(u % 10));
    u /= 10;
  }
  if (negative) buf[--p] = '-';
  return std::string(buf + p, sizeof buf - static_cast<size_t>(p));
}

std::string format_decimal(int128_t unscaled, int scale) {
  if (scale == 0) return format_int128(unscaled);
  const bool negative = unscaled < 0;
  std::string digits = format_int128(negative ? -unscaled : unscaled);
  if (digits.size() <= static_cast<size_t>(scale)) {
    digits.insert(0, static_cast<size_t>(scale) + 1 - digits.size(), '0');
  }
  digits.insert(digits.size() - static_cast<size_t>(scale), 1, '.');
  return negative ? "-" + digits : digits;
}

std::string format_double(double v) {
  char buf[64];
  auto [p, ec] = std::to_chars(buf, buf + sizeof buf, v);
  if (ec != std::errc()) return "nan";
  return std::string(buf, p);
}

Value Value::int64(int64_t v) {
  Value out;
  out.type = Type::int64();
  out.i = v;
  return out;
}

Value Value::decimal(int128_t unscaled, int scale) {
  Value out;
  out.type = Type::decimal(scale);
  out.i = unscaled;
  return out;
}

Value Value::decimal(std::string_view literal) {
  const int scale = decimal_literal_scale(literal);
  if (scale > 18) throw Error("decimal literal has too many digits: " + std::string(literal));
  return decimal(parse_decimal(literal, scale), scale);
}

Value Value::date(int32_t days) {
  Value out;
  out.type = Type::date();
  out.i = days;
  return out;
}

Value Value::date(std::string_view iso) { return date(parse_date(iso)); }

Value Value::text(std::string v) {
  Value out;
  out.type = Type::text();
  out.s = std::move(v);
  return out;
}

Value Value::f64(double v) {
  Value out;
  out.type = Type::f64();
  out.d = v;
  return out;
}

Value Value::null(Type t) {
  Value out;
  out.type = t;
  out.is_null = true;
  return out;
}

std::string Value::to_string() const {
  if (is_null) return "NULL";
  switch (type.id) {
    case TypeId::Int64: return format_int128(i);
    case TypeId::Decimal: return format_decimal(i, type.scale);
    case TypeId::Date: return format_date(static_cast<int32_t>(i));
    case TypeId::Text: return s;
    case TypeId::Double: return format_double(d);
  }
  return "?";
}

int Value::compare(const Value& other) const {
  if (is_null || other.is_null) return static_cast<int>(other.is_null) - static_cast<int>(is_null);
  auto three_way = [](auto a, auto b) { return a < b ? -1 : (b < a ? 1 : 0); };
  switch (type.id) {
    case TypeId::Int64:
    case TypeId::Decimal:
    case TypeId::Date: {
      int128_t a = i, b = other.i;
      if (type.scale < other.type.scale) a *= pow10_i64(other.type.scale - type.scale);
      if (other.type.scale < type.scale) b *= pow10_i64(type.scale - other.type.scale);
      return three_way(a, b);
    }
    case TypeId::Text: return three_way(s.compare(other.s), 0);
    case TypeId::Double: return three_way(d, other.d);
  }
  return 0;
}

}  // namespace graupel
