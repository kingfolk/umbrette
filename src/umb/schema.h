#pragma once
// The TPC-H tables: which columns there are, how they are stored and which values they can have.
#include <array>
#include <cstdint>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "umb/types.h"

namespace umb {

/// Schema entry. `min`/`max` are a promise about the stored values: loading checks it, and the
/// compiler relies on it to drop overflow checks and to simplify predicates.
template <class Table, class L, class T>
struct Column {
  static_assert(std::is_unsigned_v<T> && sizeof(T) <= 4);
  using Logical = L;
  using Storage = T;
  uint32_t index;
  const char* name;
  T min, max;
};

template <class Table>
struct Column<Table, ShortString, ShortString> {
  using Logical = ShortString;
  using Storage = ShortString;
  uint32_t index;
  const char* name;
};

/// Strings of any length. The column is one block of memory: where each string begins, counted in bytes from
/// the start of the block, and where the last one ends; then the strings; then kTextPadding bytes, so that
/// SIMD code may read past the end.
struct Text {};
inline constexpr size_t kTextPadding = 16;

template <class Table>
struct Column<Table, Text, Text> {
  using Logical = Text;
  using Storage = uint32_t; // the positions
  uint32_t index;
  const char* name;
  uint32_t minLength; // a promise, too
};

// The strings that TPC-H chooses from.

inline constexpr std::array<std::string_view, 5> kRegions{"AFRICA", "AMERICA", "ASIA", "EUROPE", "MIDDLE EAST"};
inline constexpr std::array<std::string_view, 25> kNations{
    "ALGERIA", "ARGENTINA", "BRAZIL",  "CANADA",       "CHINA",   "EGYPT",   "ETHIOPIA",       "FRANCE",       "GERMANY",
    "INDIA",   "INDONESIA", "IRAN",    "IRAQ",         "JAPAN",   "JORDAN",  "KENYA",          "MOROCCO",      "MOZAMBIQUE",
    "PERU",    "ROMANIA",   "RUSSIA",  "SAUDI ARABIA", "UNITED KINGDOM",     "UNITED STATES",  "VIETNAM"};
inline constexpr std::array<std::string_view, 5> kPriorities{"1-URGENT", "2-HIGH", "3-MEDIUM", "4-NOT SPECIFIED", "5-LOW"};
inline constexpr std::array<std::string_view, 7> kShipmodes{"AIR", "FOB", "MAIL", "RAIL", "REG AIR", "SHIP", "TRUCK"};
inline constexpr std::array<std::string_view, 4> kShipinstructs{"COLLECT COD", "DELIVER IN PERSON", "NONE", "TAKE BACK RETURN"};
inline constexpr std::array<std::string_view, 5> kMfgrs{"Manufacturer#1", "Manufacturer#2", "Manufacturer#3", "Manufacturer#4",
                                                        "Manufacturer#5"};

/// Text that is put together by the C++ compiler.
struct FixedText {
  std::array<char, 28> chars{};
  size_t length = 0;
  constexpr void append(std::string_view s) {
    for (char c : s) chars[length++] = c;
  }
  constexpr operator std::string_view() const { return {chars.data(), length}; }
};
/// Every combination of one string from each list, the first list being the most significant.
template <size_t... N>
constexpr auto combine(std::string_view separator, const std::array<std::string_view, N>&... lists) {
  std::array<FixedText, (N * ...)> all{};
  for (size_t i = 0; i < all.size(); ++i) {
    size_t below = all.size();
    const auto append = [&](const auto& list) {
      const size_t above = below;
      below /= list.size();
      if (above != all.size()) all[i].append(separator);
      all[i].append(list[i % above / below]);
    };
    (append(lists), ...);
  }
  return all;
}
inline constexpr auto kPartTypes = combine(
    " ", std::array<std::string_view, 6>{"ECONOMY", "LARGE", "MEDIUM", "PROMO", "SMALL", "STANDARD"},
    std::array<std::string_view, 5>{"ANODIZED", "BRUSHED", "BURNISHED", "PLATED", "POLISHED"},
    std::array<std::string_view, 5>{"BRASS", "COPPER", "NICKEL", "STEEL", "TIN"});
inline constexpr auto kContainers = combine(
    " ", std::array<std::string_view, 5>{"JUMBO", "LG", "MED", "SM", "WRAP"},
    std::array<std::string_view, 8>{"BAG", "BOX", "CAN", "CASE", "DRUM", "JAR", "PACK", "PKG"});
inline constexpr auto kBrands = combine("", std::array<std::string_view, 5>{"Brand#1", "Brand#2", "Brand#3", "Brand#4", "Brand#5"},
                                        std::array<std::string_view, 5>{"1", "2", "3", "4", "5"});

using RegionName = Enum<kRegions>;
using NationName = Enum<kNations>;
using Priority = Enum<kPriorities>;
using Shipmode = Enum<kShipmodes>;
using Shipinstruct = Enum<kShipinstructs>;
using Mfgr = Enum<kMfgrs>;
using PartType = Enum<kPartTypes>;
using Container = Enum<kContainers>;
using Brand = Enum<kBrands>;

template <class Table, class E>
constexpr Column<Table, E, uint8_t> enumColumn(uint32_t index, const char* name) {
  static_assert(E::kMax <= UINT8_MAX);
  return {index, name, 0, static_cast<uint8_t>(E::kMax)};
}

struct Region {
  static constexpr const char* kName = "region";
  static constexpr Column<Region, Key<Region>, uint8_t> regionkey{0, "regionkey", 0, 4};
  static constexpr auto name = enumColumn<Region, RegionName>(1, "name");
  static constexpr auto columns() { return std::tuple{regionkey, name}; }
};

struct Nation {
  static constexpr const char* kName = "nation";
  static constexpr Column<Nation, Key<Nation>, uint8_t> nationkey{0, "nationkey", 0, 24};
  static constexpr auto name = enumColumn<Nation, NationName>(1, "name");
  static constexpr Column<Nation, Key<Region>, uint8_t> regionkey{2, "regionkey", 0, 4};
  static constexpr auto columns() { return std::tuple{nationkey, name, regionkey}; }
};

struct Supplier {
  static constexpr const char* kName = "supplier";
  static constexpr Column<Supplier, Key<Supplier>, uint32_t> suppkey{0, "suppkey", 1, UINT32_MAX};
  static constexpr Column<Supplier, Text, Text> name{1, "name", 0};
  static constexpr Column<Supplier, Text, Text> address{2, "address", 0};
  static constexpr Column<Supplier, Key<Nation>, uint8_t> nationkey{3, "nationkey", 0, 24};
  static constexpr Column<Supplier, Text, Text> phone{4, "phone", 2};
  static constexpr Column<Supplier, Balance, uint32_t> acctbal{5, "acctbal", 0, 1'100'000};
  static constexpr Column<Supplier, Text, Text> comment{6, "comment", 0};
  static constexpr auto columns() { return std::tuple{suppkey, name, address, nationkey, phone, acctbal, comment}; }
};

struct Customer {
  static constexpr const char* kName = "customer";
  static constexpr Column<Customer, Key<Customer>, uint32_t> custkey{0, "custkey", 1, UINT32_MAX};
  static constexpr Column<Customer, ShortString, ShortString> mktsegment{1, "mktsegment"};
  static constexpr Column<Customer, Text, Text> name{2, "name", 0};
  static constexpr Column<Customer, Text, Text> address{3, "address", 0};
  static constexpr Column<Customer, Key<Nation>, uint8_t> nationkey{4, "nationkey", 0, 24};
  static constexpr Column<Customer, Text, Text> phone{5, "phone", 2};
  static constexpr Column<Customer, Balance, uint32_t> acctbal{6, "acctbal", 0, 1'100'000};
  static constexpr Column<Customer, Text, Text> comment{7, "comment", 0};
  static constexpr auto columns() { return std::tuple{custkey, mktsegment, name, address, nationkey, phone, acctbal, comment}; }
};

struct Part {
  static constexpr const char* kName = "part";
  static constexpr Column<Part, Key<Part>, uint32_t> partkey{0, "partkey", 1, UINT32_MAX};
  static constexpr Column<Part, Text, Text> name{1, "name", 0};
  static constexpr auto mfgr = enumColumn<Part, Mfgr>(2, "mfgr");
  static constexpr auto brand = enumColumn<Part, Brand>(3, "brand");
  static constexpr auto type = enumColumn<Part, PartType>(4, "type");
  static constexpr Column<Part, Dec<0>, uint8_t> size{5, "size", 1, 50};
  static constexpr auto container = enumColumn<Part, Container>(6, "container");
  static constexpr auto columns() { return std::tuple{partkey, name, mfgr, brand, type, size, container}; }
};

struct Partsupp {
  static constexpr const char* kName = "partsupp";
  static constexpr Column<Partsupp, Key<Part>, uint32_t> partkey{0, "partkey", 1, UINT32_MAX};
  static constexpr Column<Partsupp, Key<Supplier>, uint32_t> suppkey{1, "suppkey", 1, UINT32_MAX};
  static constexpr Column<Partsupp, Dec<0>, uint16_t> availqty{2, "availqty", 1, 9999};
  static constexpr Column<Partsupp, Dec<2>, uint32_t> supplycost{3, "supplycost", 100, 100'000};
  static constexpr auto columns() { return std::tuple{partkey, suppkey, availqty, supplycost}; }
};

struct Orders {
  static constexpr const char* kName = "orders";
  static constexpr Column<Orders, Key<Orders>, uint32_t> orderkey{0, "orderkey", 1, UINT32_MAX};
  static constexpr Column<Orders, Key<Customer>, uint32_t> custkey{1, "custkey", 1, UINT32_MAX};
  static constexpr Column<Orders, Date, uint16_t> orderdate{2, "orderdate", 0, 2557};
  static constexpr Column<Orders, Dec<0>, uint8_t> shippriority{3, "shippriority", 0, 0}; // always 0 in TPC-H
  static constexpr Column<Orders, Char, uint8_t> orderstatus{4, "orderstatus", 'F', 'P'};
  static constexpr Column<Orders, Dec<2>, uint32_t> totalprice{5, "totalprice", 0, UINT32_MAX};
  static constexpr auto orderpriority = enumColumn<Orders, Priority>(6, "orderpriority");
  static constexpr Column<Orders, Text, Text> comment{7, "comment", 0};
  static constexpr auto columns() {
    return std::tuple{orderkey, custkey, orderdate, shippriority, orderstatus, totalprice, orderpriority, comment};
  }
};

struct Lineitem {
  static constexpr const char* kName = "lineitem";
  static constexpr Column<Lineitem, Date, uint16_t> shipdate{0, "shipdate", 0, 2557};
  static constexpr Column<Lineitem, Dec<2>, uint8_t> discount{1, "discount", 0, 10};
  static constexpr Column<Lineitem, Dec<0>, uint8_t> quantity{2, "quantity", 1, 50};
  static constexpr Column<Lineitem, Dec<2>, uint32_t> extendedprice{3, "extendedprice", 0, 10'495'000};
  static constexpr Column<Lineitem, Dec<2>, uint8_t> tax{4, "tax", 0, 8};
  static constexpr Column<Lineitem, Char, uint8_t> returnflag{5, "returnflag", 'A', 'R'};
  static constexpr Column<Lineitem, Char, uint8_t> linestatus{6, "linestatus", 'F', 'O'};
  static constexpr Column<Lineitem, Key<Orders>, uint32_t> orderkey{7, "orderkey", 1, UINT32_MAX};
  static constexpr Column<Lineitem, Key<Part>, uint32_t> partkey{8, "partkey", 1, UINT32_MAX};
  static constexpr Column<Lineitem, Key<Supplier>, uint32_t> suppkey{9, "suppkey", 1, UINT32_MAX};
  static constexpr Column<Lineitem, Date, uint16_t> commitdate{10, "commitdate", 0, 2557};
  static constexpr Column<Lineitem, Date, uint16_t> receiptdate{11, "receiptdate", 0, 2557};
  static constexpr auto shipinstruct = enumColumn<Lineitem, Shipinstruct>(12, "shipinstruct");
  static constexpr auto shipmode = enumColumn<Lineitem, Shipmode>(13, "shipmode");
  static constexpr auto columns() {
    return std::tuple{shipdate, discount, quantity, extendedprice, tax, returnflag, linestatus, orderkey,
                      partkey, suppkey, commitdate, receiptdate, shipinstruct, shipmode};
  }
};

} // namespace umb
