// Logical types, fixed-point decimals, dates and the Value type used for
// constants and query results.
#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace graupel {

__extension__ typedef __int128 int128_t;
__extension__ typedef unsigned __int128 uint128_t;

// All user-visible failures (bad input, type errors, overflow) are reported as
// graupel::Error.
class Error : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

enum class TypeId : uint8_t { Int64 = 0, Decimal = 1, Date = 2, Text = 3, Double = 4 };

// A logical type. Decimals are stored as 64-bit integers scaled by 10^scale,
// so DECIMAL(15,2) value 12.34 is stored as 1234. Precision is limited to the
// 18 digits that fit in an int64. Double only appears in results (AVG).
struct Type {
  TypeId id = TypeId::Int64;
  int8_t scale = 0;

  static constexpr Type int64() { return {TypeId::Int64, 0}; }
  static constexpr Type decimal(int s) { return {TypeId::Decimal, static_cast<int8_t>(s)}; }
  static constexpr Type date() { return {TypeId::Date, 0}; }
  static constexpr Type text() { return {TypeId::Text, 0}; }
  static constexpr Type f64() { return {TypeId::Double, 0}; }

  bool is_numeric() const { return id == TypeId::Int64 || id == TypeId::Decimal; }
  bool operator==(const Type&) const = default;
  std::string to_string() const;
};

// Parses "int64", "bigint", "integer", "decimal(15,2)", "date", "text", "varchar".
Type parse_type(std::string_view s);

// ---- Dates: days since 1970-01-01 in the proleptic Gregorian calendar. ----
int32_t days_from_civil(int y, unsigned m, unsigned d);
void civil_from_days(int32_t days, int& y, unsigned& m, unsigned& d);
int32_t parse_date(std::string_view s);  // "YYYY-MM-DD"
std::string format_date(int32_t days);

// ---- Integers and decimals. ----
int64_t pow10_i64(int exponent);  // exponent in [0, 18]
int64_t parse_int64(std::string_view s);
// Parses "-12.3" into an integer scaled by 10^scale (-1230 for scale 2).
// Rejects inputs with more non-zero fractional digits than `scale`.
int64_t parse_decimal(std::string_view s, int scale);
// Number of digits after the decimal point in a literal such as "0.05" (2).
int decimal_literal_scale(std::string_view s);
std::string format_int128(int128_t v);
std::string format_decimal(int128_t unscaled, int scale);
std::string format_double(double v);

// A single typed value. Used for literals in expressions and for result rows.
// Integers, decimals (unscaled) and dates live in `i`; NULL only appears in
// results (for example SUM over zero rows).
struct Value {
  Type type;
  bool is_null = false;
  int128_t i = 0;
  double d = 0;
  std::string s;

  static Value int64(int64_t v);
  static Value decimal(int128_t unscaled, int scale);
  static Value decimal(std::string_view literal);  // scale taken from the literal
  static Value date(int32_t days);
  static Value date(std::string_view iso);
  static Value text(std::string v);
  static Value f64(double v);
  static Value null(Type t);

  std::string to_string() const;
  // Total order between values of the same logical type (NULL first).
  int compare(const Value& other) const;
  bool operator==(const Value& other) const { return compare(other) == 0; }
};

}  // namespace graupel
