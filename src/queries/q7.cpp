// TPC-H Q7: trade between two nations, by direction and year.
#include "queries/common.h"

namespace umb {

namespace {
struct Q7 {
  static constexpr std::string_view kName = "q7";
  inline static const TpchColumns kColumns{Nation::nationkey, Nation::name, Supplier::suppkey, Supplier::nationkey, Customer::custkey,
                                           Customer::nationkey, Orders::orderkey, Orders::custkey, Lineitem::orderkey, Lineitem::suppkey,
                                           Lineitem::shipdate, Lineitem::extendedprice, Lineitem::discount};
  struct Params {
    NationName first = "FRANCE", second = "GERMANY";
  };

  struct Group {
    Dec<4> revenue;
    Count rows;
  };
  using Direction = Combined<Maybe<NationName>, Year>;
  struct State {
    DenseTable<InNation<Nation>> nations; // only the two
    DenseTable<InNation<Supplier>> suppliers;
    DenseTable<InNation<Customer>> customers;
    DenseTable<InNation<Orders>> orders; // of the customer
    std::array<Group, Direction::kMax + 1> groups; // by the supplier's nation, which determines the other one
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::nations, t.nation, Nation::nationkey);
    p.scan(t.nation, [&](auto s) {
      s.filter(where(s[Nation::name], [&](NationName n) { return n == q.first || n == q.second; }));
      s.at(&State::nations, s[Nation::nationkey]).set(&InNation<Nation>::nation, just(s[Nation::name]));
    });
    addFromNations(p, t.supplier, Supplier::suppkey, &State::suppliers);
    addFromNations(p, t.customer, Customer::custkey, &State::customers);
    p.reserve(&State::orders, t.orders, Orders::orderkey);
    p.scan(t.orders, [](auto s) {
      const auto nation = s.at(&State::customers, s[Orders::custkey]).get(&InNation<Customer>::nation);
      s.filter(has(nation));
      s.at(&State::orders, s[Orders::orderkey]).set(&InNation<Orders>::nation, nation);
    });
    p.scan(t.lineitem, [](auto s) {
      s.filter(s[Lineitem::shipdate] >= date(1995, 1, 1), s[Lineitem::shipdate] <= date(1996, 12, 31));
      const auto from = s.at(&State::suppliers, s[Lineitem::suppkey]).get(&InNation<Supplier>::nation);
      s.filter(has(from));
      const auto to = s.at(&State::orders, s[Lineitem::orderkey]).get(&InNation<Orders>::nation);
      s.filter(has(to), from != to);
      const auto group = s.groupBy(&State::groups, from, year(s[Lineitem::shipdate]));
      group[&Group::revenue] += discountedPrice(s);
      ++group[&Group::rows];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params& q) {
    Lines lines;
    for (size_t i = 0; i < state.groups.size(); ++i) {
      const Group& g = state.groups[i];
      if (!g.rows.raw) continue;
      const NationName from = *Direction{i}.get<0>(), to = from == q.first ? q.second : q.first;
      lines.push_back(std::format("{}|{}|{}|{}", from.view(), to.view(), Direction{i}.get<1>().number(), toString(g.revenue)));
    }
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t n = 0; n <= NationName::kMax; ++n) all.push_back({NationName::at(n), NationName::at((n * 7 + 3) % 25)});
    std::erase_if(all, [](const Params& q) { return q.first == q.second; });
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT supp_nation, cust_nation, l_year, sum(volume) FROM (
  SELECT n1.n_name AS supp_nation, n2.n_name AS cust_nation, extract(year FROM l_shipdate) AS l_year,
    l_extendedprice * (1 - l_discount) AS volume
  FROM supplier, lineitem, orders, customer, nation n1, nation n2
  WHERE s_suppkey = l_suppkey AND o_orderkey = l_orderkey AND c_custkey = o_custkey AND s_nationkey = n1.n_nationkey
    AND c_nationkey = n2.n_nationkey
    AND ((n1.n_name = '{0}' AND n2.n_name = '{1}') OR (n1.n_name = '{1}' AND n2.n_name = '{0}'))
    AND l_shipdate BETWEEN DATE '1995-01-01' AND DATE '1996-12-31')
GROUP BY ALL ORDER BY ALL)", q.first.view(), q.second.view());
  }
};
} // namespace

Query q7() { return makeQuery<Q7>(); }

} // namespace umb
