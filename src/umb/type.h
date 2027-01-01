#pragma once
// Logical types, columns and tables as data, for plans that are made while the program runs. types.h and schema.h say
// the same to the C++ compiler; typeOf and kTables translate.
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "umb/schema.h"
#include "umb/types.h"

namespace umb {

/// The strings of an Enum.
struct Dictionary {
  std::string_view (*at)(uint64_t position);
  uint64_t size;
};
template <const auto& kNames>
inline constexpr Dictionary kDictionary{[](uint64_t position) { return std::string_view(kNames[position]); }, kNames.size()};

struct Type {
  enum class Kind : uint8_t { Bool, Decimal, Date, Char, Balance, Key, Enum, Count, String, Text, Double };
  Kind kind = Kind::Bool;
  uint8_t scale = 0;                 // Decimal: digits behind the point
  uint16_t table = 0;                // Key: the table that it is the primary key of
  const Dictionary* names = nullptr; // Enum
  bool operator==(const Type&) const = default;
};
/// For messages, such as "decimal(2)" or "key of orders".
std::string toString(const Type& type);

/// All tables. Their position here is their number.
using TpchTables = std::tuple<Region, Nation, Supplier, Customer, Part, Partsupp, Orders, Lineitem>;
template <class Table>
inline constexpr uint16_t kTableNumber = []<class... T>(std::tuple<T...>*) {
  static_assert((std::is_same_v<Table, T> || ...));
  uint16_t number = 0;
  (void)((std::is_same_v<Table, T> || (++number, false)) || ...);
  return number;
}(static_cast<TpchTables*>(nullptr));

namespace detail {
template <class L> struct TypeOf;
template <unsigned S> struct TypeOf<Dec<S>> { static constexpr Type kType{.kind = Type::Kind::Decimal, .scale = S}; };
template <> struct TypeOf<Date> { static constexpr Type kType{.kind = Type::Kind::Date}; };
template <> struct TypeOf<Char> { static constexpr Type kType{.kind = Type::Kind::Char}; };
template <> struct TypeOf<Balance> { static constexpr Type kType{.kind = Type::Kind::Balance}; };
template <class T> struct TypeOf<Key<T>> { static constexpr Type kType{.kind = Type::Kind::Key, .table = kTableNumber<T>}; };
template <const auto& kNames> struct TypeOf<Enum<kNames>> { static constexpr Type kType{.kind = Type::Kind::Enum, .names = &kDictionary<kNames>}; };
template <> struct TypeOf<Count> { static constexpr Type kType{.kind = Type::Kind::Count}; };
template <> struct TypeOf<ShortString> { static constexpr Type kType{.kind = Type::Kind::String}; };
template <> struct TypeOf<Text> { static constexpr Type kType{.kind = Type::Kind::Text}; };
template <> struct TypeOf<double> { static constexpr Type kType{.kind = Type::Kind::Double}; };
} // namespace detail
template <class L>
constexpr Type typeOf() { return detail::TypeOf<L>::kType; }

/// What a Column says, without its C++ types.
struct ColumnSchema {
  const char* name;
  Type type;
  uint8_t bytes;     // of a value
  uint64_t min, max; // not for String and Text
};
struct TableSchema {
  const char* name;
  std::span<const ColumnSchema> columns;
};

template <class Table>
inline constexpr auto kColumnSchemas = std::apply([](const auto&... c) {
  const auto schema = []<class L, class T>(const Column<Table, L, T>& column) {
    ColumnSchema s{.name = column.name, .type = typeOf<L>(), .bytes = sizeof(typename Column<Table, L, T>::Storage), .min = 0, .max = 0};
    if constexpr (requires { column.min; }) s.min = column.min, s.max = column.max;
    return s;
  };
  return std::array{schema(c)...};
}, Table::columns());
/// The table with each number.
inline constexpr auto kTables = []<class... T>(std::tuple<T...>*) {
  return std::array{TableSchema{T::kName, kColumnSchemas<T>}...};
}(static_cast<TpchTables*>(nullptr));

/// The columns of a table in memory, in the order of the schema. Missing ones are null.
struct TableData {
  const void* const* columns = nullptr;
  uint64_t rows = 0;
};

} // namespace umb
