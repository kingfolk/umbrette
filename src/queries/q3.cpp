#include "queries/q3.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace umb {

void planQ3Customer(Scan<Customer, Q3State> scan, const Q3Params& q) {
  scan.filter(scan[Customer::mktsegment] == q.segment);
  scan.insert(&Q3State::customers, scan[Customer::custkey]);
}

void planQ3Orders(Scan<Orders, Q3State> scan, const Q3Params& q) {
  const auto orderdate = scan[Orders::orderdate];
  scan.filter(orderdate < q.date);
  scan.lookup(&Q3State::customers, scan[Orders::custkey]);
  const auto order = scan.insert(&Q3State::orders, scan[Orders::orderkey]);
  order.set(&OrderEntry::orderdate, orderdate);
  order.set(&OrderEntry::shippriority, scan[Orders::shippriority]);
}

void planQ3Lineitem(Scan<Lineitem, Q3State> scan, const Q3Params& q) {
  scan.filter(scan[Lineitem::shipdate] > q.date);
  const auto order = scan.lookup(&Q3State::orders, scan[Lineitem::orderkey]);
  order[&OrderEntry::revenue] += scan[Lineitem::extendedprice] * (1.00_dec - scan[Lineitem::discount]);
  ++order[&OrderEntry::rows];
}

Q3Query::Q3Query(Compiler& compiler, const Q3Tables& t, Strategy s, const Q3Params& q)
    : customer_(compiler.compile<Customer, Q3State>(t.customer.rows(), s, [&](auto scan) { planQ3Customer(scan, q); })),
      orders_(compiler.compile<Orders, Q3State>(t.orders.rows(), s, [&](auto scan) { planQ3Orders(scan, q); })),
      lineitem_(compiler.compile<Lineitem, Q3State>(t.lineitem.rows(), s, [&](auto scan) { planQ3Lineitem(scan, q); })) {}

Q3Result Q3Query::run(const Q3Tables& t, WorkerPool& pool) const {
  Q3State state;
  if (customer_.run(t.customer, state, pool) != Status::Ok || orders_.run(t.orders, state, pool) != Status::Ok ||
      lineitem_.run(t.lineitem, state, pool) != Status::Ok)
    throw std::overflow_error("Q3 revenue exceeds 64 bits");
  return topQ3(state, pool);
}

namespace {
constexpr size_t kLimit = 10;
bool ranksBefore(const Q3Row& a, const Q3Row& b) {
  if (a.revenue != b.revenue) return a.revenue > b.revenue;
  if (a.orderdate != b.orderdate) return a.orderdate < b.orderdate;
  return a.orderkey < b.orderkey;
}

/// Adds a row to a heap of the best rows, whose front is the worst of them.
void offer(Q3Result& top, const Q3Row& row) {
  top.push_back(row);
  std::ranges::push_heap(top, ranksBefore);
  if (top.size() > kLimit) {
    std::ranges::pop_heap(top, ranksBefore);
    top.pop_back();
  }
}
} // namespace

Q3Result topQ3(const Q3State& state, WorkerPool& pool) {
  struct alignas(kCacheLine) Local {
    Q3Result top;
  };
  std::vector<Local> locals(pool.size());
  constexpr uint64_t kGrain = 4096;
  pool.parallelFor(state.orders.size(), kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) {
    Q3Result& top = locals[worker].top;
    state.orders.forEachSpan(begin, end, [&](std::span<const OrderEntry> orders) {
      for (const OrderEntry& e : orders) {
        if (!e.rows.raw) continue;
        if (top.size() == kLimit && e.revenue < top.front().revenue) continue; // almost every order
        offer(top, {{e.header.key}, e.revenue, e.orderdate.value(), e.shippriority.value()});
      }
    });
  });
  Q3Result top;
  for (const Local& local : locals)
    for (const Q3Row& row : local.top) offer(top, row);
  std::ranges::sort_heap(top, ranksBefore);
  return top;
}

Q3Result q3Reference(const Q3Tables& t, const Q3Params& q) {
  std::unordered_set<uint32_t> customers;
  for (uint64_t i = 0; i < t.customer.rows(); ++i)
    if (t.customer.data(Customer::mktsegment)[i].view() == q.segment.view()) customers.insert(t.customer.data(Customer::custkey)[i]);

  struct Order {
    uint16_t orderdate;
    uint8_t shippriority;
    bool matched = false;
    unsigned __int128 revenue = 0;
  };
  std::unordered_map<uint32_t, Order> orders;
  for (uint64_t i = 0; i < t.orders.rows(); ++i) {
    if (t.orders.data(Orders::orderdate)[i] >= q.date.raw || !customers.contains(t.orders.data(Orders::custkey)[i])) continue;
    orders.emplace(t.orders.data(Orders::orderkey)[i],
                   Order{t.orders.data(Orders::orderdate)[i], t.orders.data(Orders::shippriority)[i]});
  }
  for (uint64_t i = 0; i < t.lineitem.rows(); ++i) {
    if (t.lineitem.data(Lineitem::shipdate)[i] <= q.date.raw) continue;
    const auto order = orders.find(t.lineitem.data(Lineitem::orderkey)[i]);
    if (order == orders.end()) continue;
    order->second.matched = true;
    order->second.revenue += static_cast<unsigned __int128>(t.lineitem.data(Lineitem::extendedprice)[i]) *
                             (100u - t.lineitem.data(Lineitem::discount)[i]);
  }
  Q3Result all;
  for (const auto& [key, o] : orders) {
    if (!o.matched) continue;
    if (o.revenue >> 64) throw std::overflow_error("Q3 revenue exceeds 64 bits");
    all.push_back({{key}, {static_cast<uint64_t>(o.revenue)}, {o.orderdate}, {o.shippriority}});
  }
  std::ranges::sort(all, ranksBefore);
  if (all.size() > kLimit) all.resize(kLimit);
  return all;
}

Q3Result q3Baseline(const Q3Tables& t, const Q3Params& q) {
  Q3State state;
  state.customers.reserve(t.customer.rows(), sizeof(CustomerEntry));
  const auto segment = q.segment.words();
  for (uint64_t i = 0; i < t.customer.rows(); ++i)
    if (t.customer.data(Customer::mktsegment)[i].words() == segment) state.customers.append(t.customer.data(Customer::custkey)[i]);
  state.customers.build();

  state.orders.reserve(t.orders.rows(), sizeof(OrderEntry));
  const auto* orderdate = t.orders.data(Orders::orderdate);
  for (uint64_t i = 0; i < t.orders.rows(); ++i) {
    if (orderdate[i] >= q.date.raw || !state.customers.find(t.orders.data(Orders::custkey)[i])) continue;
    OrderEntry& e = state.orders.append(t.orders.data(Orders::orderkey)[i]);
    e.orderdate.raw = orderdate[i];
    e.shippriority.raw = t.orders.data(Orders::shippriority)[i];
  }
  state.orders.build();

  const auto* shipdate = t.lineitem.data(Lineitem::shipdate);
  const auto* orderkey = t.lineitem.data(Lineitem::orderkey);
  const auto* price = t.lineitem.data(Lineitem::extendedprice);
  const auto* discount = t.lineitem.data(Lineitem::discount);
  for (uint64_t i = 0; i < t.lineitem.rows(); ++i) {
    if (shipdate[i] <= q.date.raw) continue;
    OrderEntry* e = state.orders.find(orderkey[i]);
    if (!e) continue;
    e->revenue.raw += uint64_t{price[i]} * (100u - discount[i]);
    ++e->rows.raw;
  }
  return topQ3(state);
}

} // namespace umb
