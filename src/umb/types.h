#pragma once
// Logical SQL types. A plain `Date` or `Dec<S>` is a constant known while code is being generated;
// `Val<Date>` (codegen.h) is the same type of value, but known only when the generated code runs.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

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

/// Primary key of a table. Keys of different tables do not compare.
template <class Table>
struct Key {
  uint64_t raw = 0;
  auto operator<=>(const Key&) const = default;
};

/// A string of up to 12 bytes in Umbra's 16-byte layout: length, then the characters, padded with zeros.
/// Two of them are equal if both 8-byte words are. (Longer strings would keep a prefix and a pointer.)
struct ShortString {
  uint32_t length = 0;
  std::array<char, 12> chars{};
  constexpr ShortString() = default;
  constexpr ShortString(std::string_view s) : length(static_cast<uint32_t>(s.size())) {
    if (s.size() > chars.size()) throw std::length_error("string is longer than 12 bytes");
    std::ranges::copy(s, chars.begin());
  }
  constexpr std::array<uint64_t, 2> words() const { return std::bit_cast<std::array<uint64_t, 2>>(*this); }
  std::string_view view() const { return {chars.data(), length}; }
  bool operator==(const ShortString&) const = default;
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

inline std::string toString(Date d) {
  const std::chrono::year_month_day ymd{std::chrono::sys_days{std::chrono::year{1992} / 1 / 1} + std::chrono::days{d.raw}};
  return std::format("{:04}-{:02}-{:02}", static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
                     static_cast<unsigned>(ymd.day()));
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
