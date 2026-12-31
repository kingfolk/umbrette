// TPC-H Q9: profit on parts with a color in their name, by nation and year.
#include "queries/common.h"

namespace umb {

namespace {
struct Q9 {
  static constexpr std::string_view kName = "q9";
  inline static const TpchColumns kColumns{
      Nation::nationkey, Nation::name, Supplier::suppkey, Supplier::nationkey, Part::partkey, Part::name, Partsupp::partkey,
      Partsupp::suppkey, Partsupp::supplycost, Orders::orderkey, Orders::orderdate, Lineitem::orderkey, Lineitem::partkey,
      Lineitem::suppkey, Lineitem::quantity, Lineitem::extendedprice, Lineitem::discount};
  struct Params {
    std::string_view color = "green";
  };

  struct CostEntry {
    using Key = Pair<umb::Key<Part>, umb::Key<Supplier>>;
    WideHeader header;
    Stored<Dec<2>, uint32_t> supplycost;
  };
  struct OrderEntry {
    using Key = umb::Key<Orders>;
    Stored<Maybe<Year>, uint8_t> year;
  };
  struct Group { // the profit can be negative, so its two parts are added up apart
    Dec<4> revenue;
    Dec<2> cost;
    Count rows;
  };
  using Groups = Combined<Maybe<NationName>, Maybe<Year>>;
  struct State {
    DenseTable<InNation<Nation>> nations;
    DenseTable<InNation<Supplier>> suppliers;
    DenseTable<Member<Part>> parts;
    HashTable<CostEntry> costs;
    DenseTable<OrderEntry> orders;
    std::array<Group, Groups::kMax + 1> groups;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    addNations(p, t);
    addFromNations(p, t.supplier, Supplier::suppkey, &State::suppliers);
    p.reserve(&State::parts, t.part, Part::partkey);
    p.scan(t.part, [&](auto s) {
      s.like(Part::name, std::format("%{}%", q.color));
      s.at(&State::parts, s[Part::partkey]).mark(&Member<Part>::yes);
    });
    p.scan(t.partsupp, [](auto s) {
      s.filter(s.at(&State::parts, s[Partsupp::partkey]).marked(&Member<Part>::yes));
      s.insert(&State::costs, pair(s[Partsupp::partkey], s[Partsupp::suppkey])).set(&CostEntry::supplycost, s[Partsupp::supplycost]);
    });
    p.reserve(&State::orders, t.orders, Orders::orderkey);
    p.scan(t.orders, [](auto s) {
      s.at(&State::orders, s[Orders::orderkey]).set(&OrderEntry::year, just(year(s[Orders::orderdate])));
    });
    p.scan(t.lineitem, [](auto s) {
      s.filter(s.at(&State::parts, s[Lineitem::partkey]).marked(&Member<Part>::yes));
      const auto cost = s.lookup(&State::costs, pair(s[Lineitem::partkey], s[Lineitem::suppkey])).get(&CostEntry::supplycost);
      const auto nation = s.at(&State::suppliers, s[Lineitem::suppkey]).get(&InNation<Supplier>::nation);
      const auto year = s.at(&State::orders, s[Lineitem::orderkey]).get(&OrderEntry::year);
      s.filter(has(nation), has(year));
      const auto group = s.groupBy(&State::groups, nation, year);
      group[&Group::revenue] += discountedPrice(s);
      group[&Group::cost] += cost * s[Lineitem::quantity];
      ++group[&Group::rows];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    Lines lines;
    for (uint64_t nation = 1; nation <= maxRaw<Maybe<NationName>>; ++nation) {
      for (uint64_t year = maxRaw<Maybe<Year>>; year > 0; --year) { // the latest first
        const Group& g = state.groups[nation * kGroups<Maybe<Year>> + year];
        if (!g.rows.raw) continue;
        const auto profit = static_cast<int64_t>(static_cast<__int128>(g.revenue.raw) - static_cast<__int128>(g.cost.raw) * 100);
        lines.push_back(std::format("{}|{}|{}", NationName::at(nation - 1).view(), Year{year - 1}.number(), signedDecimal<4>(profit)));
      }
    }
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (std::string_view color : {"almond", "antique", "blush", "chocolate", "dim", "forest", "ghost", "honeydew", "lace", "mint",
                                   "navy", "orange", "pale", "red", "sky", "tan", "white", "yellow", "nothing"})
      all.push_back({color});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT nation, o_year, sum(amount) FROM (
  SELECT n_name AS nation, extract(year FROM o_orderdate) AS o_year,
    l_extendedprice * (1 - l_discount) - ps_supplycost * l_quantity AS amount
  FROM part, supplier, lineitem, partsupp, orders, nation
  WHERE s_suppkey = l_suppkey AND ps_suppkey = l_suppkey AND ps_partkey = l_partkey AND p_partkey = l_partkey
    AND o_orderkey = l_orderkey AND s_nationkey = n_nationkey AND p_name LIKE '%{}%')
GROUP BY nation, o_year ORDER BY nation, o_year DESC)", q.color);
  }
};
} // namespace

Query q9() { return makeQuery<Q9>(); }

} // namespace umb
