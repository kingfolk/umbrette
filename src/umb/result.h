#pragma once
// Results as typed batches of rows, and the step that makes them from what the pipelines of a plan leave behind.
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include "umb/type.h"
#include "umb/worker_pool.h"

namespace umb {

/// Some rows of a result, column by column. Every value has 64 bits: the raw value of its logical type or a double.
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

private:
  uint64_t rows_;
  std::vector<uint64_t> values_;
  std::vector<bool> nulls_; // empty if there are none
};

/// Owns all that it holds, so it can outlive the plan and the tables.
struct Result {
  std::vector<Type> types; // of the columns
  std::vector<Batch> batches;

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

/// Makes the result. It is not generated code but the same C++ code for all plans, which reads aggregates and entries at
/// offsets that CompiledPlan has computed.
struct OutputStep {
  /// A value of a result row.
  struct Field {
    enum class Kind : uint8_t {
      Stored,   // `bytes` bytes at `offset` in the row
      Average,  // the sum at `offset` divided by the number of rows and by `unit`
      GroupKey, // lo + group / below % width, where `group` is the position in the array
    };
    Kind kind = Kind::Stored;
    uint8_t bytes = sizeof(uint64_t);
    bool nullable = false; // null if the row stands for no rows
    uint32_t offset = 0;
    double unit = 1;
    uint64_t lo = 0, below = 1, width = 1;
  };
  struct Order {
    Field field;
    bool descending;
  };
  enum class Source : uint8_t {
    Single, // the state itself is the only row
    Groups, // an array of `count` groups of `stride` bytes at `offset` in the state
    Entries // the hash table at `offset` in the state
  };

  explicit OutputStep(std::pmr::memory_resource* memory) : types(memory), columns(memory), order(memory) {}
  Result run(const std::byte* state, WorkerPool& pool) const;

  Source source = Source::Single;
  uint32_t offset = 0, stride = 0, count = 0;
  uint32_t rowsAt = 0; // offset in the row of how many rows it stands for. Groups and entries without any are left out
  std::pmr::vector<Type> types;
  std::pmr::vector<Field> columns;
  std::pmr::vector<Order> order;
  std::optional<uint32_t> limit; // only the first rows in this order
};

} // namespace umb
