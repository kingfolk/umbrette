// TPC-H Q4: orders of a quarter with a late lineitem, by priority.
#include "queries/common.h"

namespace umb {

namespace {
struct Q4 {
  static constexpr std::string_view kName = "q4";
  inline static const TpchColumns kColumns{Orders::orderkey, Orders::orderdate, Orders::orderpriority, Lineitem::orderkey,
                                           Lineitem::commitdate, Lineitem::receiptdate};
  struct Params {
    int year = 1993;
    unsigned month = 7;
  };

  struct Group {
    Count orders;
  };
  struct State {
    DenseTable<Member<Orders>> late;
    std::array<Group, kGroups<Priority>> groups;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::late, t.orders, Orders::orderkey);
    p.scan(t.lineitem, [](auto s) {
      s.filter(s[Lineitem::commitdate] < s[Lineitem::receiptdate]);
      s.at(&State::late, s[Lineitem::orderkey]).mark(&Member<Orders>::yes);
    });
    p.scan(t.orders, [&](auto s) {
      s.filter(s[Orders::orderdate] >= date(q.year, q.month, 1), s[Orders::orderdate] < addMonths(q.year, q.month, 3));
      s.filter(s.at(&State::late, s[Orders::orderkey]).marked(&Member<Orders>::yes));
      ++s.groupBy(&State::groups, s[Orders::orderpriority])[&Group::orders];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    Lines lines;
    for (size_t i = 0; i < state.groups.size(); ++i)
      if (state.groups[i].orders.raw) lines.push_back(std::format("{}|{}", Priority::at(i).view(), state.groups[i].orders.raw));
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (unsigned month = 0; month < 58; month += 3) all.push_back({1993 + static_cast<int>(month / 12), month % 12 + 1});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT o_orderpriority, count(*) FROM orders
WHERE o_orderdate >= {} AND o_orderdate < {}
  AND EXISTS (SELECT * FROM lineitem WHERE l_orderkey = o_orderkey AND l_commitdate < l_receiptdate)
GROUP BY o_orderpriority ORDER BY o_orderpriority)", sqlDate(date(q.year, q.month, 1)), sqlDate(addMonths(q.year, q.month, 3)));
  }
};
} // namespace

Query q4() { return makeQuery<Q4>(); }

} // namespace umb
