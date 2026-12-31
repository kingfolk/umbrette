#pragma once
// TPC-H Q6:
//   SELECT sum(l_extendedprice * l_discount) FROM lineitem
//   WHERE l_shipdate >= :from AND l_shipdate < :to
//     AND l_discount BETWEEN :discountLo AND :discountHi AND l_quantity < :quantity
#include <optional>

#include "umb/codegen.h"

namespace umb {

struct Q6Params {
  Date from = date(1994, 1, 1), to = date(1995, 1, 1);
  Dec<2> discountLo = 0.05_dec, discountHi = 0.07_dec;
  Dec<0> quantity = 24_dec;
};

struct Q6State {
  Dec<4> revenue;
  Count rows;
  /// SUM over no rows is NULL.
  std::optional<Dec<4>> result() const { return rows.raw ? std::optional(revenue) : std::nullopt; }
  bool operator==(const Q6State&) const = default;
};

void planQ6(Scan<Lineitem, Q6State> scan, const Q6Params& params);

/// Independent C++ versions. They share the column layout with the generated code and nothing else.
Q6State q6Reference(const TableView<Lineitem>& t, const Q6Params& params);  // written for clarity, 128-bit sum
Q6State q6Baseline(const TableView<Lineitem>& t, const Q6Params& params);   // fastest scalar loop we know
Q6State q6Neon(const TableView<Lineitem>& t, const Q6Params& params);       // fastest SIMD loop we know
Q6State q6ShortCircuit(const TableView<Lineitem>& t, const Q6Params& params); // strategy A written in C++

} // namespace umb
