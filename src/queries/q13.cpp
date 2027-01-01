// TPC-H Q13: how many customers have how many orders, without orders whose comment matches a pattern.
#include "queries/common.h"

namespace umb {

namespace {
struct Q13 {
  static constexpr std::string_view kName = "q13";
  inline static const TpchColumns kColumns{Customer::custkey, Orders::custkey, Orders::comment};
  struct Params {
    std::string_view first = "special", second = "requests";
  };

  struct CustomerEntry {
    using Key = umb::Key<Customer>;
    Count orders;
  };
  struct Group {
    using Key = Count; // of orders
    Count customers;
  };
  struct State {
    DenseTable<CustomerEntry> customers;
    DenseTable<Group> groups;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::customers, t.customer, Customer::custkey);
    p.scan(t.orders, [&](auto s) {
      s.notLike(Orders::comment, std::format("%{}%{}%", q.first, q.second));
      ++s.own(&State::customers, s[Orders::custkey])[&CustomerEntry::orders];
    });
    // Nobody has many orders, so the groups need no hash table.
    p.then([](State& state, WorkerPool& pool) {
      const auto customers = state.customers.entries();
      const auto most = collect<uint64_t>(pool, customers.size(), [&](uint64_t begin, uint64_t end, std::vector<uint64_t>& found) {
        uint64_t orders = 0;
        for (const CustomerEntry& c : customers.subspan(begin, end - begin)) orders = std::max(orders, c.orders.raw);
        found.push_back(orders);
      });
      state.groups.reserve(std::ranges::max(most));
    });
    p.scan(t.customer, [](auto s) {
      const auto orders = s.at(&State::customers, s[Customer::custkey]).get(&CustomerEntry::orders);
      ++s.own(&State::groups, orders)[&Group::customers];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    std::vector<std::pair<uint64_t, uint64_t>> rows;
    const auto groups = state.groups.entries();
    for (uint64_t orders = 0; orders < groups.size(); ++orders)
      if (groups[orders].customers.raw) rows.emplace_back(groups[orders].customers.raw, orders);
    std::ranges::sort(rows, std::greater{});
    Lines lines;
    for (const auto& [customers, orders] : rows) lines.push_back(std::format("{}|{}", orders, customers));
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (std::string_view first : {"special", "pending", "unusual", "express"})
      for (std::string_view second : {"packages", "requests", "accounts", "deposits"}) all.push_back({first, second});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT c_count, count(*) AS custdist FROM (
  SELECT c_custkey, count(o_orderkey) AS c_count
  FROM customer LEFT OUTER JOIN orders ON c_custkey = o_custkey AND o_comment NOT LIKE '%{}%{}%'
  GROUP BY c_custkey)
GROUP BY c_count ORDER BY custdist DESC, c_count DESC)", q.first, q.second);
  }
};
} // namespace

Query q13() { return makeQuery<Q13>(); }

namespace {
struct Q13Plan : Q13 {
  static constexpr std::string_view kName = "q13-plan";
  static void plan(plan::Builder b, const Params& q) {
    const auto order = b.scan<Orders>();
    const auto usual = b.filter(order, {!b.like(order[Orders::comment], std::format("%{}%{}%", q.first, q.second))});
    const auto orders = b.aggregate(usual, {order[Orders::custkey]}, plan::Grouping::Local);
    const auto customer = b.scan<Customer>();
    const auto all = b.hashProbe(customer, orders, customer[Customer::custkey], plan::Join::Outer);
    const auto counted = b.value(b.fromEntry(all, b.countRows(orders)));
    // The largest count says how many groups there can be when this pipeline begins.
    const auto groups = b.aggregate(all, {counted.isNull().choose(b.constant(Count{0}), counted)}, plan::Grouping::Local);
    const auto customers = b.countRows(groups), count = b.groupKey(groups, 0);
    b.output(b.topK(groups, UINT32_MAX, {{.column = customers, .descending = true}, {.column = count, .descending = true}}), {count, customers});
  }
};
} // namespace

Query q13Plan() { return makePlanQuery<Q13Plan>(); }

} // namespace umb
