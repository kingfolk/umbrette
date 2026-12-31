#pragma once
// Column layout, table views and the mmap-backed column store.
#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <span>
#include <stdexcept>
#include <tuple>
#include <utility>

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

// The TPC-H tables, reduced to what the queries need.

struct Customer {
  static constexpr const char* kName = "customer";
  static constexpr Column<Customer, Key<Customer>, uint32_t> custkey{0, "custkey", 1, UINT32_MAX};
  static constexpr Column<Customer, ShortString, ShortString> mktsegment{1, "mktsegment"};
  static constexpr auto columns() { return std::tuple{custkey, mktsegment}; }
};

struct Orders {
  static constexpr const char* kName = "orders";
  static constexpr Column<Orders, Key<Orders>, uint32_t> orderkey{0, "orderkey", 1, UINT32_MAX};
  static constexpr Column<Orders, Key<Customer>, uint32_t> custkey{1, "custkey", 1, UINT32_MAX};
  static constexpr Column<Orders, Date, uint16_t> orderdate{2, "orderdate", 0, 2557};
  static constexpr Column<Orders, Dec<0>, uint8_t> shippriority{3, "shippriority", 0, 0}; // always 0 in TPC-H
  static constexpr auto columns() { return std::tuple{orderkey, custkey, orderdate, shippriority}; }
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
  static constexpr auto columns() {
    return std::tuple{shipdate, discount, quantity, extendedprice, tax, returnflag, linestatus, orderkey};
  }
};

template <class Table>
inline constexpr size_t columnCount = std::tuple_size_v<decltype(Table::columns())>;

/// Calls f(column) for every column of the table.
template <class Table, class F>
void forEachColumn(F&& f) {
  std::apply([&](const auto&... c) { (f(c), ...); }, Table::columns());
}

/// Non-owning columns whose values were checked against the schema bounds. Only `check` makes one.
template <class Table>
class TableView {
public:
  using Pointers = std::array<const void*, columnCount<Table>>;

  static TableView check(const Pointers& pointers, uint64_t rows) {
    forEachColumn<Table>([&]<class L, class T>(const Column<Table, L, T>& c) {
      const std::span values(static_cast<const T*>(pointers[c.index]), rows);
      if constexpr (std::same_as<T, ShortString>) {
        for (const T& v : values)
          if (v.length > v.chars.size() || v != ShortString(v.view()))
            throw std::runtime_error(std::format("column {}: malformed string", c.name));
      } else {
        T lo = c.max, hi = c.min;
        for (T v : values) { // vectorizes, unlike an early exit
          lo = v < lo ? v : lo;
          hi = v > hi ? v : hi;
        }
        if (rows && (lo < c.min || hi > c.max))
          throw std::runtime_error(std::format("column {}: values [{}, {}] are outside the schema bounds [{}, {}]",
                                               c.name, lo, hi, c.min, c.max));
      }
    });
    return TableView(pointers, rows);
  }

  uint64_t rows() const { return rows_; }
  const void* const* pointers() const { return pointers_.data(); }
  template <class L, class T>
  const T* data(const Column<Table, L, T>& c) const {
    return static_cast<const T*>(pointers_[c.index]);
  }

private:
  TableView(const Pointers& pointers, uint64_t rows) : pointers_(pointers), rows_(rows) {}
  Pointers pointers_;
  uint64_t rows_;
};

/// Read-only file mapping.
class MappedFile {
public:
  explicit MappedFile(const std::filesystem::path& path);
  MappedFile(MappedFile&& o) noexcept : data_(std::exchange(o.data_, nullptr)), size_(std::exchange(o.size_, 0)) {}
  MappedFile& operator=(MappedFile&&) = delete;
  ~MappedFile();
  const void* data() const { return data_; }
  size_t size() const { return size_; }

private:
  void* data_ = nullptr;
  size_t size_ = 0;
};

/// One raw little-endian array per column, in `<dir>/<table>/<column>.bin`.
template <class Table>
class MappedTable {
public:
  explicit MappedTable(const std::filesystem::path& dir) : files_(open(dir)), view_(makeView(files_)) {}
  const TableView<Table>& view() const { return view_; }

private:
  using Files = std::array<MappedFile, columnCount<Table>>;
  static Files open(const std::filesystem::path& dir) {
    return std::apply([&](const auto&... c) { return Files{MappedFile(dir / Table::kName / std::format("{}.bin", c.name))...}; },
                      Table::columns());
  }
  static TableView<Table> makeView(const Files& files) {
    typename TableView<Table>::Pointers pointers{};
    const uint64_t rows = files[0].size() / sizeof(typename std::tuple_element_t<0, decltype(Table::columns())>::Storage);
    forEachColumn<Table>([&]<class L, class T>(const Column<Table, L, T>& c) {
      if (files[c.index].size() != rows * sizeof(T))
        throw std::runtime_error(std::format("column {}: file size does not match {} rows", c.name, rows));
      pointers[c.index] = files[c.index].data();
    });
    return TableView<Table>::check(pointers, rows);
  }
  Files files_;
  TableView<Table> view_;
};

} // namespace umb
