#pragma once
// TPC-H Q1:
//   SELECT l_returnflag, l_linestatus, sum(l_quantity), sum(l_extendedprice),
//          sum(l_extendedprice * (1 - l_discount)), sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)),
//          avg(l_quantity), avg(l_extendedprice), avg(l_discount), count(*)
//   FROM lineitem WHERE l_shipdate <= :to
//   GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus
#include <string>
#include <vector>

#include "umb/codegen.h"

namespace umb {

struct Q1Params {
  Date to = date(1998, 9, 2); // 1998-12-01 minus 90 days
};

/// One cache-friendly power of two, so that a shift finds the group.
struct alignas(64) Q1Group {
  Dec<0> quantity;
  Dec<2> basePrice;
  Dec<4> discountedPrice;
  Dec<6> charge;
  Dec<2> discount;
  Count rows;
  bool operator==(const Q1Group&) const = default;
};

struct Q1State {
  /// In the order of (returnflag, linestatus), which is the order of the result.
  std::array<Q1Group, groupCount(Lineitem::returnflag, Lineitem::linestatus)> groups;
  bool operator==(const Q1State&) const = default;
};

void planQ1(Scan<Lineitem, Q1State> scan, const Q1Params& params);
/// One line per group: the columns of the query separated by '|', averages with six digits.
std::vector<std::string> resultQ1(const Q1State& state);

Q1State q1Reference(const TableView<Lineitem>& t, const Q1Params& params); // written for clarity, 128-bit sums
Q1State q1Baseline(const TableView<Lineitem>& t, const Q1Params& params);  // the generated algorithm written in C++

} // namespace umb
