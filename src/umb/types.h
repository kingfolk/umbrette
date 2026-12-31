#pragma once
// Logical SQL types. A plain `Date` or `Dec<S>` is a constant known while code is being generated;
// `Val<Date>` (codegen.h) is the same type of value, but known only when the generated code runs.
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace umb {

/// Days since 1992-01-01, the first day of the TPC-H calendar.
struct Date {
  uint64_t raw = 0;
  auto operator<=>(const Date&) const = default;
};

/// Non-negative fixed-point number: raw / 10^Scale.
template <unsigned Scale>
struct Dec {
  uint64_t raw = 0;
  auto operator<=>(const Dec&) const = default;
};

/// A one-character code such as l_returnflag.
struct Char {
  uint64_t raw = 0;
  auto operator<=>(const Char&) const = default;
};

/// Number of rows.
struct Count {
  uint64_t raw = 0;
  auto operator<=>(const Count&) const = default;
};

constexpr Date date(int y, unsigned m, unsigned d) {
  using namespace std::chrono;
  const year_month_day ymd{year{y}, month{m}, day{d}};
  const auto days = (sys_days{ymd} - sys_days{year{1992} / 1 / 1}).count();
  if (!ymd.ok() || days < 0) throw std::out_of_range("date is invalid or before 1992-01-01");
  return {static_cast<uint64_t>(days)};
}

/// `0.05_dec` is Dec<2>{5} and `24_dec` is Dec<0>{24}: exact, the scale comes from the digits written.
template <char... C>
consteval auto operator""_dec() {
  constexpr auto parsed = [] {
    struct { uint64_t raw = 0; unsigned scale = 0; } r;
    bool point = false;
    for (char c : {C...}) {
      if (c == '.') { point = true; continue; }
      if (c < '0' || c > '9') throw std::invalid_argument("not a decimal literal");
      r.raw = r.raw * 10 + static_cast<uint64_t>(c - '0');
      r.scale += point;
    }
    return r;
  }();
  return Dec<parsed.scale>{parsed.raw};
}

template <unsigned Scale>
std::string toString(Dec<Scale> v) {
  std::string s = std::to_string(v.raw);
  if constexpr (Scale > 0) {
    if (s.size() <= Scale) s.insert(0, Scale + 1 - s.size(), '0');
    s.insert(s.size() - Scale, ".");
  }
  return s;
}

} // namespace umb
