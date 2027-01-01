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

/// Position of a row in its table, which has less than 2^32 of them.
struct Row {
  static constexpr uint64_t kMax = UINT32_MAX - 1;
  uint64_t raw = 0;
  auto operator<=>(const Row&) const = default;
};

/// The value that is stored as `raw`.
template <class L>
constexpr L fromRaw(uint64_t raw) {
  L value{};
  value.raw = raw;
  return value;
}

/// Two values below 2^32 as one, such as a key of two columns. The first is in the upper half.
template <class A, class B>
struct Pair {
  uint64_t raw = 0;
  constexpr A first() const { return fromRaw<A>(raw >> 32); }
  constexpr B second() const { return fromRaw<B>(raw & UINT32_MAX); }
  auto operator<=>(const Pair&) const = default;
};

/// Largest raw value of a logical type. The compiler relies on it for values that come from a field.
template <class L>
constexpr uint64_t maxRaw = UINT64_MAX;
template <class L>
  requires requires { L::kMax; }
constexpr uint64_t maxRaw<L> = L::kMax;

struct Flag {
  static constexpr uint64_t kMax = 1;
  uint64_t raw = 0;
  auto operator<=>(const Flag&) const = default;
};

/// A value or nothing, which is zero. A field of a new entry therefore holds nothing.
template <class L>
struct Maybe {
  static_assert(maxRaw<L> < UINT64_MAX, "the type needs a kMax");
  static constexpr uint64_t kMax = maxRaw<L> + 1;
  uint64_t raw = 0;
  static constexpr Maybe of(L value) { return {value.raw + 1}; }
  constexpr explicit operator bool() const { return raw != 0; }
  constexpr L operator*() const { return fromRaw<L>(raw - 1); }
  auto operator<=>(const Maybe&) const = default;
};

/// A string from a fixed list, held as its position. The list is sorted, so that positions compare like strings.
template <const auto& kNames>
struct Enum {
  static_assert(std::ranges::is_sorted(kNames, {}, [](const auto& n) { return std::string_view(n); }));
  static constexpr uint64_t kMax = kNames.size() - 1;
  uint64_t raw = 0;
  constexpr Enum() = default;
  constexpr Enum(std::string_view name) : raw(kNames.size()) {
    for (uint64_t i = 0; i < kNames.size(); ++i)
      if (std::string_view(kNames[i]) == name) raw = i;
    if (raw == kNames.size()) throw std::out_of_range("unknown name: " + std::string(name));
  }
  constexpr Enum(const char* name) : Enum(std::string_view(name)) {}
  static constexpr Enum at(uint64_t position) { return fromRaw<Enum>(position); }
  constexpr std::string_view view() const { return kNames[raw]; }
  auto operator<=>(const Enum&) const = default;
};

/// An amount of money above -1000.00, the lowest account balance in TPC-H: cents + 100000.
struct Balance {
  static constexpr int64_t kZero = 100'000;
  uint64_t raw = 0;
  int64_t cents() const { return static_cast<int64_t>(raw) - kZero; }
  auto operator<=>(const Balance&) const = default;
};

constexpr Date date(int y, unsigned m, unsigned d) {
  using namespace std::chrono;
  const year_month_day ymd{year{y}, month{m}, day{d}};
  const auto days = (sys_days{ymd} - sys_days{year{1992} / 1 / 1}).count();
  if (!ymd.ok() || days < 0) throw std::out_of_range("date is invalid or before 1992-01-01");
  return {static_cast<uint64_t>(days)};
}

/// Counted from 1992, the first year of the TPC-H calendar. Its last day is 1999-01-01.
struct Year {
  static constexpr uint64_t kMax = 7;
  uint64_t raw = 0;
  uint64_t number() const { return 1992 + raw; }
  auto operator<=>(const Year&) const = default;
};
constexpr Year yearOf(Date d) {
  uint64_t year = 0;
  while (date(static_cast<int>(1993 + year), 1, 1) <= d) ++year;
  return {year};
}
/// The first day of the month that comes `months` later.
constexpr Date addMonths(int year, unsigned month, unsigned months) {
  const unsigned m = month - 1 + months;
  return date(year + static_cast<int>(m / 12), m % 12 + 1, 1);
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

/// raw / 10^scale
inline std::string toString(uint64_t raw, unsigned scale) {
  std::string s = std::to_string(raw);
  if (scale > 0) {
    if (s.size() <= scale) s.insert(0, scale + 1 - s.size(), '0');
    s.insert(s.size() - scale, ".");
  }
  return s;
}
template <unsigned Scale>
std::string toString(Dec<Scale> v) { return toString(v.raw, Scale); }

/// A decimal that can be negative: raw / 10^Scale.
template <unsigned Scale>
std::string signedDecimal(int64_t raw) {
  const auto magnitude = raw < 0 ? -static_cast<uint64_t>(raw) : static_cast<uint64_t>(raw);
  return (raw < 0 ? "-" : "") + toString(Dec<Scale>{magnitude});
}
inline std::string toString(Balance b) { return signedDecimal<2>(b.cents()); }

} // namespace umb
