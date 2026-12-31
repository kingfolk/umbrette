// TPC-H Q12: late lineitems of two ship modes, by whether the order was urgent.
#include "queries/common.h"

namespace umb {

namespace {
struct Q12 {
  static constexpr std::string_view kName = "q12";
  inline static const TpchColumns kColumns{Orders::orderkey, Orders::orderpriority, Lineitem::orderkey, Lineitem::shipmode,
                                           Lineitem::shipdate, Lineitem::commitdate, Lineitem::receiptdate};
  struct Params {
    Shipmode first = "MAIL", second = "SHIP";
    int year = 1994;
  };

  struct OrderEntry {
    using Key = umb::Key<Orders>;
    Stored<Maybe<Flag>, uint8_t> urgent;
  };
  struct Group {
    Count rows;
  };
  using Groups = Combined<Shipmode, Maybe<Flag>>;
  struct State {
    DenseTable<OrderEntry> orders;
    std::array<Group, Groups::kMax + 1> groups;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::orders, t.orders, Orders::orderkey);
    p.scan(t.orders, [](auto s) {
      const auto urgent = map<Maybe<Flag>>(s[Orders::orderpriority], [](Priority p) {
        return Maybe<Flag>::of({p == Priority("1-URGENT") || p == Priority("2-HIGH")});
      });
      s.at(&State::orders, s[Orders::orderkey]).set(&OrderEntry::urgent, urgent);
    });
    p.scan(t.lineitem, [&](auto s) {
      const auto receiptdate = s[Lineitem::receiptdate], commitdate = s[Lineitem::commitdate];
      s.filter(receiptdate >= date(q.year, 1, 1), receiptdate < date(q.year + 1, 1, 1),
               where(s[Lineitem::shipmode], [&](Shipmode m) { return m == q.first || m == q.second; }),
               commitdate < receiptdate, s[Lineitem::shipdate] < commitdate);
      const auto urgent = s.at(&State::orders, s[Lineitem::orderkey]).get(&OrderEntry::urgent);
      s.filter(has(urgent));
      ++s.groupBy(&State::groups, s[Lineitem::shipmode], urgent)[&Group::rows];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    Lines lines;
    for (uint64_t mode = 0; mode <= Shipmode::kMax; ++mode) {
      const auto rows = [&](bool urgent) { return state.groups[mode * kGroups<Maybe<Flag>> + Maybe<Flag>::of({urgent}).raw].rows.raw; };
      if (rows(true) + rows(false)) lines.push_back(std::format("{}|{}|{}", Shipmode::at(mode).view(), rows(true), rows(false)));
    }
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t mode = 0; mode <= Shipmode::kMax; ++mode)
      for (int year = 1993; year <= 1997; ++year)
        all.push_back({Shipmode::at(mode), Shipmode::at((mode + static_cast<uint64_t>(year) % 6 + 1) % 7), year});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT l_shipmode, sum(CASE WHEN o_orderpriority = '1-URGENT' OR o_orderpriority = '2-HIGH' THEN 1 ELSE 0 END),
  sum(CASE WHEN o_orderpriority <> '1-URGENT' AND o_orderpriority <> '2-HIGH' THEN 1 ELSE 0 END)
FROM orders, lineitem
WHERE o_orderkey = l_orderkey AND l_shipmode IN ('{}', '{}') AND l_commitdate < l_receiptdate AND l_shipdate < l_commitdate
  AND l_receiptdate >= {} AND l_receiptdate < {}
GROUP BY l_shipmode ORDER BY l_shipmode)", q.first.view(), q.second.view(), sqlDate(date(q.year, 1, 1)), sqlDate(date(q.year + 1, 1, 1)));
  }
};
} // namespace

Query q12() { return makeQuery<Q12>(); }

} // namespace umb
