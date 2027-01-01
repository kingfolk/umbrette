#pragma once
// Results as typed batches of rows, and the step that makes them from what the pipelines of a plan leave behind.
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "umb/row_store.h"
#include "umb/type.h"
#include "umb/worker_pool.h"

namespace umb {

/// Some rows of a result, column by column. A value has 64 bits: a number with a sign, such as the raw value of a
/// decimal, or a double.
class Batch {
public:
  Batch(size_t columns, uint64_t rows) : rows_(rows), values_(columns * rows) {}
  uint64_t rows() const { return rows_; }
  std::span<const uint64_t> column(size_t i) const { return std::span(values_).subspan(i * rows_, rows_); }
  std::span<uint64_t> column(size_t i) { return std::span(values_).subspan(i * rows_, rows_); }
  /// The value of a null is zero.
  bool isNull(size_t column, uint64_t row) const { return !nulls_.empty() && nulls_[column * rows_ + row]; }
  void setNull(size_t column, uint64_t row) {
    nulls_.resize(values_.size());
    nulls_[column * rows_ + row] = true;
    this->column(column)[row] = 0;
  }

  /// Sums can have more than 64 bits.
  __int128 number(size_t column, uint64_t row) const {
    const uint64_t low = values_[column * rows_ + row];
    const int64_t high = high_.empty() ? static_cast<int64_t>(low) >> 63 : high_[column * rows_ + row];
    return static_cast<__int128>(static_cast<unsigned __int128>(static_cast<__int128>(high)) << 64 | low);
  }
  void setNumber(size_t column, uint64_t row, __int128 value) {
    const auto low = static_cast<int64_t>(value);
    values_[column * rows_ + row] = static_cast<uint64_t>(low);
    if (low == value && high_.empty()) return;
    if (high_.empty()) {
      high_.resize(values_.size());
      for (size_t i = 0; i < values_.size(); ++i) high_[i] = static_cast<int64_t>(values_[i]) >> 63;
    }
    high_[column * rows_ + row] = static_cast<int64_t>(value >> 64);
  }

  std::string_view text(size_t column, uint64_t row) const {
    const uint64_t place = values_[column * rows_ + row];
    return std::string_view(text_).substr(place >> 32, place & UINT32_MAX);
  }
  void setText(size_t column, uint64_t row, std::string_view s) {
    if (text_.size() + s.size() > UINT32_MAX) throw std::length_error("a batch of the result has more than 4 GiB of text");
    values_[column * rows_ + row] = text_.size() << 32 | s.size();
    text_ += s;
  }

private:
  uint64_t rows_;
  std::vector<uint64_t> values_;
  std::vector<bool> nulls_;   // empty if there are none
  std::vector<int64_t> high_; // the upper half of every number, or empty if they all fit 64 bits
  std::string text_;
};

/// Owns all that it holds, so it can outlive the plan and the tables.
struct Result {
  std::vector<Type> types; // of the columns
  std::vector<Batch> batches;
  std::vector<std::shared_ptr<const void>> owners = {}; // of dictionaries

  uint64_t rows() const {
    uint64_t rows = 0;
    for (const Batch& b : batches) rows += b.rows();
    return rows;
  }
  /// All values of a column, which has to have this type.
  template <class L>
  std::vector<std::optional<L>> column(size_t i) const {
    if (types.at(i) != typeOf<L>()) throw std::invalid_argument("the column is a " + toString(types[i]) + ", not a " + toString(typeOf<L>()));
    std::vector<std::optional<L>> all;
    for (const Batch& b : batches)
      for (uint64_t row = 0; row < b.rows(); ++row) {
        if (b.isNull(i, row)) all.emplace_back();
        else if constexpr (std::is_same_v<L, double>) all.emplace_back(std::bit_cast<double>(b.column(i)[row]));
        else all.emplace_back(fromRaw<L>(b.column(i)[row]));
      }
    return all;
  }
};

using Lines = std::vector<std::string>; // rows of a result, their columns separated by '|'
/// Doubles have six digits behind the point.
Lines printResult(const Result& result, WorkerPool& pool = WorkerPool::serial());

/// The rows that a pipeline leaves behind, wherever they are.
struct RowSource {
  enum class Kind : uint8_t {
    Single,  // the state itself is the only row
    Groups,  // an array of `count` groups of `stride` bytes at `offset` in the state
    Dense,   // the dense table at `offset` in the state, with entries of `stride` bytes
    Entries, // the hash table at `offset` in the state
    Rows     // the row store at `offset` in the state
  };
  Kind kind = Kind::Single;
  uint32_t offset = 0, stride = 0, count = 0;
  uint32_t rowsAt = UINT32_MAX; // offset in a group or entry of how many rows it stands for. Those without any are left out

  /// Of Groups and Dense: where the first one is.
  const std::byte* begin(const std::byte* state) const;
  /// The largest of the numbers with 64 bits at `field` in all rows, or 0 if there are none.
  uint64_t largest(const std::byte* state, uint32_t field, WorkerPool& pool) const;
  /// Positions, at some of which there can be a row.
  uint64_t positions(const std::byte* state) const;
  /// Calls f(row) for the rows at positions [from, to).
  template <class F>
  void forEach(const std::byte* state, uint64_t from, uint64_t to, F&& f) const;
};

/// Makes the result. It is not generated code but the same C++ code for all plans, which reads aggregates and entries at
/// offsets that CompiledPlan has computed.
struct OutputStep {
  static constexpr uint32_t kNever = UINT32_MAX;
  /// A value of a row.
  struct Field {
    enum class Kind : uint8_t {
      Stored,   // the `bytes` bytes at `offset` plus `base`
      Negated,  // `base` minus these
      Wide,     // a number of 128 bits with a sign
      Average,  // the sum at `offset` divided by the number of rows at `countAt` and by `unit`
      GroupKey, // group / below % width + base, where `group` is the position in the array
    };
    Kind kind = Kind::Stored;
    uint8_t bytes = sizeof(uint64_t); // of an Average: of its sum, which is a number with a sign
    bool real = false;       // of an Average: or the sum is a double
    bool nullable = false;   // what is stored is zero if the value is null
    uint32_t offset = 0;
    uint32_t countAt = kNever; // null if the count there is zero
    int64_t base = 0;
    double unit = 1;
    uint64_t below = 1, width = 1;
    Type type = {};
  };
  struct Order {
    Field field;
    bool descending;
    bool nullsFirst;
  };

  explicit OutputStep(std::pmr::memory_resource* memory) : types(memory), columns(memory), order(memory) {}
  /// `tables` have the strings.
  Result run(const std::byte* state, std::span<const TableData> tables, WorkerPool& pool) const;
  /// Only the rows in their order, for another pipeline.
  RowList list(const std::byte* state, std::span<const TableData> tables, WorkerPool& pool) const;

  RowSource source;
  std::pmr::vector<Type> types;
  std::pmr::vector<Field> columns;
  std::pmr::vector<Order> order;
  std::optional<uint64_t> limit; // only the first rows in this order, after `skip` others
  uint64_t skip = 0;

private:
  std::vector<const std::byte*> topRows(const std::byte* state, std::span<const TableData> tables, WorkerPool& pool) const;
};

} // namespace umb
