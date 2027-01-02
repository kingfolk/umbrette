#pragma once
// How many rows of its tables a query with parameters probably reads, which depends on their values.
//
// A plan that is good for some values can be very slow for others. Making a better one takes only some microseconds, but
// first somebody has to notice. Looking at a sample of each column is enough for that and takes less than one of them.
#include <memory>
#include <span>
#include <vector>

#include "sql/bound.h"

namespace umb::sql {

/// The rows of one table that pass the conditions with parameters, as if nothing connected these. Does not need the table.
class Expectation {
public:
  /// For each table with such conditions.
  static std::vector<Expectation> of(const Query& query);

  /// The share of its rows. `values` are those for Query::slots.
  double share(std::span<const plan::ParameterValue> values) const;

private:
  struct Condition {
    plan::BinaryOp op; // Less, LessEqual or Equal
    bool isLower;      // the parameter is the first one that is compared
    uint32_t slot;
  };
  struct Column {
    std::shared_ptr<const ColumnSample> sample;
    int64_t lo, hi;
    double distinct;
    std::vector<Condition> conditions; // all have to hold
  };
  uint32_t relation_ = 0;
  std::vector<Column> columns_;
};

} // namespace umb::sql
