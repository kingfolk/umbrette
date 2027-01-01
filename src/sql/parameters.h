#pragma once
// Values that stand for the parameters of a query, such as `?` or `$1`, and what the code gets for them.
//
// The code only compares and computes with numbers of the types that it was made for. So a value is changed before: a
// string becomes a position in a dictionary, and a number gets as many digits as the column that it is compared with.
#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

#include "umb/plan.h"

namespace umb::sql {

/// The value of a parameter. A string can also be a date or a number, as they are written in SQL.
class Argument {
public:
  struct Number {
    int64_t digits;
    unsigned scale; // how many of them are behind the point
    bool operator==(const Number&) const = default;
  };
  Argument(std::nullptr_t) {}
  Argument(std::same_as<bool> auto v) : value_(v) {}
  Argument(std::integral auto v) requires(!std::same_as<decltype(v), bool>) : value_(Number{static_cast<int64_t>(v), 0}) {}
  Argument(double v) : value_(v) {}
  Argument(std::string_view s) : value_(std::string(s)) {}
  Argument(const char* s) : value_(std::string(s)) {}
  Argument(std::string s) : value_(std::move(s)) {}
  static Argument decimal(int64_t digits, unsigned scale) { return Argument(Number{digits, scale}); }

  const auto& value() const { return value_; }
  bool operator==(const Argument&) const = default;

private:
  explicit Argument(Number n) : value_(n) {}
  std::variant<std::monostate, bool, Number, double, std::string> value_;
};
/// For people to read.
std::string toString(const Argument& argument);

/// How a value that the code gets follows from a parameter.
struct Slot {
  enum class Use : uint8_t {
    Exact,  // it has to fit the type
    Equal,  // for x = p: if it does not fit, a value that no x has
    Above,  // the smallest value that is not less, for x < p and p <= x
    Below,  // the largest value that is not greater, for x <= p and p < x
    IsNull, // whether it is null
    Fits,   // for x = p where x can be any number, so that no value is left for Equal: whether an x could be equal to it. True for null
  };
  uint32_t parameter;
  Use use = Use::Exact;
  Type type;
  int32_t months = 0, days = 0; // are added to a date, in this order
  int64_t lo = INT64_MIN, hi = INT64_MAX; // not for doubles
  // A value outside of these becomes the nearest one inside, and is no error. That makes no difference for a comparison
  // if they are just outside of what the other side can be.
  bool clamps = false;
  bool operator==(const Slot&) const = default;
};
/// Throws SqlError if the value does not suit the slot, or if it is missing.
plan::ParameterValue valueFor(const Slot& slot, std::span<const Argument> arguments);

/// Days since 1992-01-01, of a date such as 1995-03-15.
std::optional<int64_t> parseDay(std::string_view s);
std::string dayToString(int64_t day);
/// If the month is shorter, the result is its last day.
int64_t addToDay(int64_t day, int32_t months, int32_t days);

} // namespace umb::sql
