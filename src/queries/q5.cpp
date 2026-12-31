// TPC-H Q5: revenue from suppliers and customers of the same nation, for the nations of a region.
#include "queries/common.h"

namespace umb {

namespace {
struct Q5 {
  static constexpr std::string_view kName = "q5";
  inline static const TpchColumns kColumns{
      Region::regionkey, Region::name, Nation::nationkey, Nation::name, Nation::regionkey, Supplier::suppkey, Supplier::nationkey,
      Customer::custkey, Customer::nationkey, Orders::orderkey, Orders::custkey, Orders::orderdate, Lineitem::orderkey,
      Lineitem::suppkey, Lineitem::extendedprice, Lineitem::discount};
  struct Params {
    RegionName region = "ASIA";
    int year = 1994;
  };

  struct Group {
    Dec<4> revenue;
    Count rows;
  };
  struct State {
    DenseTable<Member<Region>> regions;
    DenseTable<InNation<Nation>> nations;
    DenseTable<InNation<Supplier>> suppliers;
    DenseTable<InNation<Customer>> customers;
    DenseTable<InNation<Orders>> orders; // of the customer
    std::array<Group, kGroups<Maybe<NationName>>> groups;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    addNations(p, t, q.region);
    addFromNations(p, t.supplier, Supplier::suppkey, &State::suppliers);
    addFromNations(p, t.customer, Customer::custkey, &State::customers);
    p.reserve(&State::orders, t.orders, Orders::orderkey);
    p.scan(t.orders, [&](auto s) {
      s.filter(s[Orders::orderdate] >= date(q.year, 1, 1), s[Orders::orderdate] < date(q.year + 1, 1, 1));
      const auto nation = s.at(&State::customers, s[Orders::custkey]).get(&InNation<Customer>::nation);
      s.filter(has(nation));
      s.at(&State::orders, s[Orders::orderkey]).set(&InNation<Orders>::nation, nation);
    });
    p.scan(t.lineitem, [](auto s) {
      const auto nation = s.at(&State::orders, s[Lineitem::orderkey]).get(&InNation<Orders>::nation);
      s.filter(has(nation));
      s.filter(s.at(&State::suppliers, s[Lineitem::suppkey]).get(&InNation<Supplier>::nation) == nation);
      const auto group = s.groupBy(&State::groups, nation);
      group[&Group::revenue] += discountedPrice(s);
      ++group[&Group::rows];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    std::vector<std::pair<Dec<4>, NationName>> rows;
    for (size_t i = 1; i < state.groups.size(); ++i)
      if (state.groups[i].rows.raw) rows.emplace_back(state.groups[i].revenue, NationName::at(i - 1));
    std::ranges::sort(rows, [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    Lines lines;
    for (const auto& [revenue, nation] : rows) lines.push_back(std::format("{}|{}", nation.view(), toString(revenue)));
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t region = 0; region <= RegionName::kMax; ++region)
      for (int year = 1993; year <= 1997; ++year) all.push_back({RegionName::at(region), year});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT n_name, sum(l_extendedprice * (1 - l_discount)) AS revenue
FROM customer, orders, lineitem, supplier, nation, region
WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey AND l_suppkey = s_suppkey AND c_nationkey = s_nationkey
  AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey AND r_name = '{}' AND o_orderdate >= {} AND o_orderdate < {}
GROUP BY n_name ORDER BY revenue DESC, n_name)", q.region.view(), sqlDate(date(q.year, 1, 1)), sqlDate(date(q.year + 1, 1, 1)));
  }
};
} // namespace

Query q5() { return makeQuery<Q5>(); }

} // namespace umb
