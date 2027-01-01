#include "sql/parameters.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>

#include "sql/ast.h"

namespace umb::sql {

namespace {
using Int = __int128;
using Kind = Type::Kind;
using Number = Argument::Number;
constexpr std::chrono::sys_days kFirstDay = std::chrono::year{1992} / 1 / 1;

/// Such as -12.50. Also the shortest way to write a double.
std::optional<Number> parseNumber(std::string_view s) {
  Number n{0, 0};
  const bool negative = s.starts_with('-');
  if (negative || s.starts_with('+')) s.remove_prefix(1);
  bool point = false, any = false;
  for (char c : s) {
    if (c == '.' && !point) {
      point = true;
      continue;
    }
    if (c < '0' || c > '9' || __builtin_mul_overflow(n.digits, 10, &n.digits) || __builtin_add_overflow(n.digits, c - '0', &n.digits)) return {};
    n.scale += point, any = true;
  }
  if (!any) return {};
  if (negative) n.digits = -n.digits;
  return n;
}

/// A value and whether the real one is larger, by less than one.
struct Rounded {
  Int value;
  bool more = false;
};
Rounded rescaled(const Number& n, unsigned scale) {
  Int value = n.digits;
  for (unsigned s = n.scale; s < scale; ++s) value *= 10; // at most 18 times
  Rounded r{value};
  for (unsigned s = scale; s < n.scale; ++s) {
    const Int down = r.value >= 0 ? r.value / 10 : -((-r.value + 9) / 10);
    r.more |= down * 10 != r.value;
    r.value = down;
  }
  return r;
}
} // namespace

std::string toString(const Argument& argument) {
  const auto& v = argument.value();
  if (const auto* b = std::get_if<bool>(&v)) return *b ? "true" : "false";
  if (const auto* d = std::get_if<double>(&v)) return std::format("{}", *d);
  if (const auto* s = std::get_if<std::string>(&v)) return "'" + *s + "'";
  if (const auto* n = std::get_if<Number>(&v)) {
    if (!n->scale) return std::to_string(n->digits);
    std::string digits = std::to_string(n->digits < 0 ? -static_cast<uint64_t>(n->digits) : static_cast<uint64_t>(n->digits));
    if (digits.size() <= n->scale) digits.insert(0, n->scale + 1 - digits.size(), '0');
    return (n->digits < 0 ? "-" : "") + digits.insert(digits.size() - n->scale, ".");
  }
  return "null";
}

std::optional<int64_t> parseDay(std::string_view s) {
  int y = 0;
  unsigned m = 0, d = 0;
  const auto part = [&](size_t from, size_t n, auto& to) { return std::from_chars(s.data() + from, s.data() + from + n, to).ptr == s.data() + from + n; };
  if (s.size() != 10 || s[4] != '-' || s[7] != '-' || !part(0, 4, y) || !part(5, 2, m) || !part(8, 2, d)) return {};
  const std::chrono::year_month_day date = std::chrono::year{y} / std::chrono::month{m} / std::chrono::day{d};
  if (!date.ok() || !y) return {};
  return (std::chrono::sys_days{date} - kFirstDay).count();
}
std::string dayToString(int64_t day) { return std::format("{:%Y-%m-%d}", std::chrono::year_month_day{kFirstDay + std::chrono::days{day}}); }
int64_t addToDay(int64_t day, int32_t months, int32_t days) {
  if (months) {
    std::chrono::year_month_day to = std::chrono::year_month_day{kFirstDay + std::chrono::days{day}} + std::chrono::months{months};
    if (!to.ok()) to = to.year() / to.month() / std::chrono::last; // the month is shorter
    day = (std::chrono::sys_days{to} - kFirstDay).count();
  }
  return day + days;
}

plan::ParameterValue valueFor(const Slot& slot, std::span<const Argument> arguments) {
  const std::string name = std::format("parameter {}", slot.parameter + 1);
  if (slot.parameter >= arguments.size()) throw SqlError(name + " has no value");
  const auto& v = arguments[slot.parameter].value();
  if (slot.use == Slot::Use::IsNull) return {std::holds_alternative<std::monostate>(v)};
  if (std::holds_alternative<std::monostate>(v)) return slot.use == Slot::Use::Fits ? plan::ParameterValue{1} : plan::ParameterValue{.null = true};
  const auto refuse = [&](std::string_view why) { throw SqlError(std::format("{} is {}, which {}", name, toString(arguments[slot.parameter]), why)); };
  const auto* text = std::get_if<std::string>(&v);

  Rounded r{0};
  switch (slot.type.kind) {
  case Kind::Bool: {
    const auto* b = std::get_if<bool>(&v);
    if (!b) refuse("is neither true nor false");
    return {*b};
  }
  case Kind::Double: {
    double d = 0;
    if (const auto* real = std::get_if<double>(&v)) d = *real;
    else if (const auto* n = std::get_if<Number>(&v)) d = static_cast<double>(n->digits) / std::pow(10., n->scale);
    else if (char* end = nullptr; !text || text->empty() || (d = std::strtod(text->c_str(), &end), end != text->c_str() + text->size())) refuse("is not a number");
    return {std::bit_cast<int64_t>(std::isnan(d) ? std::numeric_limits<double>::quiet_NaN() : d)};
  }
  case Kind::Decimal: {
    std::optional<Number> n;
    if (const auto* number = std::get_if<Number>(&v)) n = *number;
    if (text) n = parseNumber(*text);
    if (const auto* real = std::get_if<double>(&v)) {
      std::array<char, 400> digits;
      const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), *real, std::chars_format::fixed);
      n = parseNumber({digits.data(), end.ptr});
    }
    if (!n) refuse("is not a number with at most 18 digits");
    r = rescaled(*n, slot.type.scale);
    if (r.more && slot.use == Slot::Use::Exact) refuse(std::format("has more than {} digits behind the point", slot.type.scale));
    break;
  }
  case Kind::Date: {
    const auto day = text ? parseDay(*text) : std::nullopt;
    if (!day) refuse("is not a date such as 1995-03-15");
    r = {addToDay(*day, slot.months, slot.days)};
    break;
  }
  case Kind::Enum: {
    if (!text) refuse("is not a string");
    const Dictionary& names = *slot.type.names;
    const uint64_t below = names.lowerBound(*text);
    const bool exists = below < names.size && names.at(below) == *text;
    if (!exists && slot.use == Slot::Use::Exact) refuse("is not one of the strings of the other values, which is not supported");
    r = {static_cast<Int>(below) - !exists, !exists};
    break;
  }
  default: refuse(std::format("cannot be a {}", umb::toString(slot.type)));
  }

  // The other side can be the first or the last number if nothing else is known, and then no number is outside. But that is
  // no problem if x < p never holds for such a small p anyway, or x <= p always for a large one.
  constexpr Int kFirst = -INT64_MAX, kLast = INT64_MAX;
  if (slot.use == Slot::Use::Fits) return {!r.more && r.value >= kFirst && r.value <= kLast};
  const bool hasBelow = slot.lo > kFirst || slot.use == Slot::Use::Above, hasAbove = slot.hi < kLast || slot.use == Slot::Use::Below;
  if (slot.use == Slot::Use::Above) r.value += r.more;
  if (slot.use == Slot::Use::Equal && (r.more || r.value < slot.lo || r.value > slot.hi)) r.value = hasAbove ? kLast + 1 : hasBelow ? kFirst - 1 : 0;
  if ((r.value < slot.lo && !(slot.clamps && hasBelow)) || (r.value > slot.hi && !(slot.clamps && hasAbove))) refuse(std::format("does not fit a {}", umb::toString(slot.type)));
  return {static_cast<int64_t>(std::clamp<Int>(r.value, slot.lo, slot.hi))};
}

} // namespace umb::sql
