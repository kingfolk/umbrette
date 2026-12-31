#pragma once
// TPC-H Q3:
//   SELECT l_orderkey, sum(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority
//   FROM customer, orders, lineitem
//   WHERE c_mktsegment = :segment AND c_custkey = o_custkey AND l_orderkey = o_orderkey
//     AND o_orderdate < :date AND l_shipdate > :date
//   GROUP BY l_orderkey, o_orderdate, o_shippriority ORDER BY revenue DESC, o_orderdate LIMIT 10
//
// Three pipelines: customer fills a hash table, orders probes it and fills a second one, and lineitem
// probes that. An order's key determines its group, so the sum lives in the order's hash table entry
// and there is no separate table for the aggregation (a groupjoin).
#include <string>
#include <vector>

#include "queries/program.h"

namespace umb {

struct Q3Params {
  ShortString segment{"BUILDING"};
  Date date = umb::date(1995, 3, 15);
};

struct Q3Row {
  Key<Orders> orderkey;
  Dec<4> revenue;
  Date orderdate;
  Dec<0> shippriority;
  bool operator==(const Q3Row&) const = default;
};
using Q3Result = std::vector<Q3Row>;

struct CustomerEntry {
  using Key = umb::Key<Customer>;
  EntryHeader header;
};

struct OrderEntry {
  using Key = umb::Key<Orders>;
  EntryHeader header;
  Stored<Date, uint16_t> orderdate;
  Stored<Dec<0>, uint8_t> shippriority;
  Dec<4> revenue;
  Count rows; // matching lineitems; an order without any is not in the result
};
static_assert(sizeof(OrderEntry) == 32);

struct Q3State {
  HashTable<CustomerEntry> customers;
  HashTable<OrderEntry> orders;
};

void planQ3(Program<Q3State>& program, const Tpch& tables, const Q3Params& params);

/// The ten rows with the highest revenue; ties go to the earlier date, then to the smaller key.
Q3Result topQ3(const Q3State& state, WorkerPool& pool = WorkerPool::serial());

Q3Result q3Reference(const Tpch& tables, const Q3Params& params); // std::unordered_map, 128-bit sums
Q3Result q3Baseline(const Tpch& tables, const Q3Params& params);  // the generated algorithm written in C++

} // namespace umb
