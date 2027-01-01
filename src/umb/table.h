#pragma once
// Table views and the mmap-backed column store.
#include <array>
#include <bitset>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <format>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

#include "umb/schema.h"

namespace umb {

template <class Table>
inline constexpr size_t columnCount = std::tuple_size_v<decltype(Table::columns())>;

/// Calls f(column) for every column of the table.
template <class Table, class F>
void forEachColumn(F&& f) {
  std::apply([&](const auto&... c) { (f(c), ...); }, Table::columns());
}

/// Some columns of a table, one bit each.
template <class Table>
using ColumnSet = std::bitset<columnCount<Table>>;

/// Non-owning columns whose values were checked against the schema bounds. Only `check` makes one that has
/// rows. Columns that nobody needs can be missing.
template <class Table>
class TableView {
public:
  using Pointers = std::array<const void*, columnCount<Table>>;

  TableView() = default;

  /// A null pointer stands for a missing column.
  static TableView check(const Pointers& pointers, uint64_t rows) {
    TableView view(pointers, rows);
    forEachColumn<Table>([&]<class L, class T>(const Column<Table, L, T>& c) {
      if (!pointers[c.index] || !rows) return;
      if constexpr (std::same_as<T, Text>) {
        const auto* begins = static_cast<const uint32_t*>(pointers[c.index]);
        bool ok = begins[0] == (rows + 1) * sizeof(uint32_t);
        for (uint64_t i = 0; i < rows; ++i) ok &= begins[i] <= begins[i + 1] && begins[i + 1] - begins[i] >= c.minLength;
        if (!ok) throw std::runtime_error(std::format("column {}: malformed text", c.name));
      } else {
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
          if (lo < c.min || hi > c.max)
            throw std::runtime_error(std::format("column {}: values [{}, {}] are outside the schema bounds [{}, {}]",
                                                 c.name, lo, hi, c.min, c.max));
          view.largest_[c.index] = hi;
        }
      }
    });
    return view;
  }

  uint64_t rows() const { return rows_; }
  const void* const* pointers() const { return pointers_.data(); }
  template <class L, class T>
  const typename Column<Table, L, T>::Storage* data(const Column<Table, L, T>& c) const {
    if (rows_ && !pointers_[c.index]) throw std::logic_error(std::format("column {}.{} is not loaded", Table::kName, c.name));
    return static_cast<const typename Column<Table, L, T>::Storage*>(pointers_[c.index]);
  }
  /// The value in one row; a string for text.
  template <class L, class T>
  auto get(const Column<Table, L, T>& c, Row row) const {
    const auto* values = data(c);
    if constexpr (std::same_as<T, Text>) {
      return std::string_view(reinterpret_cast<const char*>(values) + values[row.raw], values[row.raw + 1] - values[row.raw]);
    } else {
      return fromRaw<L>(values[row.raw]);
    }
  }
  /// The same for all columns by position. Anything for text.
  const uint64_t* largest() const { return largest_.data(); }
  /// The largest value in the column, 0 if there are no rows.
  template <class L, class T>
  uint64_t largest(const Column<Table, L, T>& c) const {
    data(c); // throws if it is missing
    return largest_[c.index];
  }

private:
  TableView(const Pointers& pointers, uint64_t rows) : pointers_(pointers), rows_(rows) {}
  Pointers pointers_{};
  std::array<uint64_t, columnCount<Table>> largest_{};
  uint64_t rows_ = 0;
};

/// Read-only file mapping.
class MappedFile {
public:
  MappedFile() = default;
  explicit MappedFile(const std::filesystem::path& path);
  MappedFile(MappedFile&& o) noexcept : data_(std::exchange(o.data_, nullptr)), size_(std::exchange(o.size_, 0)) {}
  MappedFile& operator=(MappedFile&& o) noexcept {
    std::swap(data_, o.data_);
    std::swap(size_, o.size_);
    return *this;
  }
  ~MappedFile();
  const void* data() const { return data_; }
  size_t size() const { return size_; }

private:
  void* data_ = nullptr;
  size_t size_ = 0;
};

/// One file per column, `<dir>/<table>/<column>.bin`, with its values as they are in memory.
template <class Table>
class MappedTable {
public:
  /// Maps only the given columns, or all of them.
  explicit MappedTable(const std::filesystem::path& dir, ColumnSet<Table> columns = ColumnSet<Table>().set()) {
    typename TableView<Table>::Pointers pointers{};
    uint64_t rows = 0;
    bool first = true;
    forEachColumn<Table>([&]<class L, class T>(const Column<Table, L, T>& c) {
      if (!columns[c.index]) return;
      const MappedFile& file = files_[c.index] = MappedFile(dir / Table::kName / std::format("{}.bin", c.name));
      const auto fail = [&] { throw std::runtime_error(std::format("column {}.{}: file has a wrong size", Table::kName, c.name)); };
      uint64_t count;
      if constexpr (std::same_as<T, Text>) {
        if (file.size() < sizeof(uint32_t)) fail();
        const auto* begins = static_cast<const uint32_t*>(file.data());
        count = begins[0] / sizeof(uint32_t) - 1;
        if (begins[0] < sizeof(uint32_t) || begins[0] > file.size() || begins[count] + kTextPadding != file.size()) fail();
      } else {
        count = file.size() / sizeof(T);
        if (count * sizeof(T) != file.size()) fail();
      }
      if (std::exchange(first, false)) rows = count;
      if (count != rows) fail();
      pointers[c.index] = file.data();
    });
    view_ = TableView<Table>::check(pointers, rows);
  }
  const TableView<Table>& view() const { return view_; }

private:
  std::array<MappedFile, columnCount<Table>> files_;
  TableView<Table> view_;
};

} // namespace umb
