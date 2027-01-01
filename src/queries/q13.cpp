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
    WideHeader header;
    Count customers;
    static void merge(Group& into, const Group& from) { into.customers.raw += from.customers.raw; }
  };
  struct State {
    DenseTable<CustomerEntry> customers;
    HashTable<Group> groups;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::customers, t.customer, Customer::custkey);
    p.scan(t.orders, [&](auto s) {
      s.notLike(Orders::comment, std::format("%{}%{}%", q.first, q.second));
      ++s.own(&State::customers, s[Orders::custkey])[&CustomerEntry::orders];
    });
    p.scan(t.customer, [](auto s) {
      const auto orders = s.at(&State::customers, s[Customer::custkey]).get(&CustomerEntry::orders);
      s.insert(&State::groups, orders).set(&Group::customers, Count{1});
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    std::vector<std::pair<uint64_t, uint64_t>> rows;
    state.groups.forEach([&](const Group& g) { rows.emplace_back(g.customers.raw, g.header.key); });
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

} // namespace umb
