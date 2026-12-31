#include "queries/q3.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace umb {

void planQ3(Program<Q3State>& p, const Tpch& t, const Q3Params& q) {
  p.scan(t.customer, [&](auto s) {
    s.filter(s[Customer::mktsegment] == q.segment);
    s.insert(&Q3State::customers, s[Customer::custkey]);
  });
  p.scan(t.orders, [&](auto s) {
    const auto orderdate = s[Orders::orderdate];
    s.filter(orderdate < q.date);
    s.lookup(&Q3State::customers, s[Orders::custkey]);
    const auto order = s.insert(&Q3State::orders, s[Orders::orderkey]);
    order.set(&OrderEntry::orderdate, orderdate);
    order.set(&OrderEntry::shippriority, s[Orders::shippriority]);
  });
  p.scan(t.lineitem, [&](auto s) {
    s.filter(s[Lineitem::shipdate] > q.date);
    const auto order = s.lookup(&Q3State::orders, s[Lineitem::orderkey]);
    order[&OrderEntry::revenue] += s[Lineitem::extendedprice] * (1.00_dec - s[Lineitem::discount]);
    ++order[&OrderEntry::rows];
  });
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

Q3Result q3Reference(const Tpch& t, const Q3Params& q) {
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

Q3Result q3Baseline(const Tpch& t, const Q3Params& q) {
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

namespace {
struct Q3 {
  static constexpr std::string_view kName = "q3";
  inline static const TpchColumns kColumns{Customer::custkey, Customer::mktsegment, Orders::orderkey, Orders::custkey, Orders::orderdate,
                                           Orders::shippriority, Lineitem::orderkey, Lineitem::shipdate, Lineitem::extendedprice,
                                           Lineitem::discount};
  using Params = Q3Params;
  using State = Q3State;

  static void plan(Program<State>& p, const Tpch& t, const Params& q) { planQ3(p, t, q); }
  static Lines lines(const Q3Result& rows) {
    Lines lines;
    for (const Q3Row& row : rows)
      lines.push_back(std::format("{}|{}|{}|{}", row.orderkey.raw, toString(row.revenue), toString(row.orderdate), row.shippriority.raw));
    return lines;
  }
  static Lines result(const State& state, const Tpch&, const Params&, WorkerPool& pool) { return lines(topQ3(state, pool)); }
  static Lines reference(const Tpch& t, const Params& q) { return lines(q3Reference(t, q)); }
  static constexpr Baseline kBaselines[] = {
      {"C++ -O2, same algorithm (baseline)", [](const Tpch& t) { return lines(q3Baseline(t, {})); }}};

  /// Every segment with every day of March 1995, plus a segment that does not exist.
  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (std::string_view segment : {"AUTOMOBILE", "BUILDING", "FURNITURE", "HOUSEHOLD", "MACHINERY"})
      for (unsigned day = 1; day <= 31; ++day) all.push_back({segment, date(1995, 3, day)});
    all.push_back({std::string_view("NONE"), date(1995, 3, 15)});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT l_orderkey, sum(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority
FROM customer, orders, lineitem
WHERE c_mktsegment = '{0}' AND c_custkey = o_custkey AND l_orderkey = o_orderkey AND o_orderdate < DATE '{1}' AND l_shipdate > DATE '{1}'
GROUP BY l_orderkey, o_orderdate, o_shippriority ORDER BY revenue DESC, o_orderdate, l_orderkey LIMIT 10)", q.segment.view(), toString(q.date));
  }
};
} // namespace

Query q3() { return makeQuery<Q3>(); }

} // namespace umb
