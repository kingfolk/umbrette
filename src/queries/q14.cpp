// TPC-H Q14: share of promoted parts in the revenue of a month.
#include "queries/common.h"

namespace umb {

namespace {
struct Q14 {
  static constexpr std::string_view kName = "q14";
  inline static const TpchColumns kColumns{Part::partkey, Part::type, Lineitem::partkey, Lineitem::shipdate, Lineitem::extendedprice,
                                           Lineitem::discount};
  struct Params {
    int year = 1995;
    unsigned month = 9;
  };

  struct PartEntry {
    using Key = umb::Key<Part>;
    Stored<Maybe<Flag>, uint8_t> promoted;
  };
  struct Group {
    Dec<4> revenue;
  };
  struct State {
    DenseTable<PartEntry> parts;
    std::array<Group, kGroups<Maybe<Flag>>> groups;
    Count rows;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::parts, t.part, Part::partkey);
    p.scan(t.part, [](auto s) {
      const auto promoted = map<Maybe<Flag>>(s[Part::type], [](PartType t) { return Maybe<Flag>::of({t.view().starts_with("PROMO")}); });
      s.at(&State::parts, s[Part::partkey]).set(&PartEntry::promoted, promoted);
    });
    p.scan(t.lineitem, [&](auto s) {
      s.filter(s[Lineitem::shipdate] >= date(q.year, q.month, 1), s[Lineitem::shipdate] < addMonths(q.year, q.month, 1));
      const auto promoted = s.at(&State::parts, s[Lineitem::partkey]).get(&PartEntry::promoted);
      s.filter(has(promoted));
      s.groupBy(&State::groups, promoted)[&Group::revenue] += discountedPrice(s);
      ++s.state(&State::rows);
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    if (!state.rows.raw) return {"NULL"};
    const auto promoted = static_cast<double>(state.groups[Maybe<Flag>::of({true}).raw].revenue.raw);
    const auto other = static_cast<double>(state.groups[Maybe<Flag>::of({false}).raw].revenue.raw);
    return {std::format("{:.6f}", 100 * promoted / (promoted + other))}; // nan if nothing had a price, as in DuckDB
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (unsigned month = 0; month < 60; month += 2) all.push_back({1993 + static_cast<int>(month / 12), month % 12 + 1});
    all.push_back({2005, 1}); // nothing matches
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT coalesce(printf('%.6f', 100.00 * sum(CASE WHEN p_type LIKE 'PROMO%' THEN l_extendedprice * (1 - l_discount) ELSE 0 END)
  / sum(l_extendedprice * (1 - l_discount))), 'NULL')
FROM lineitem, part WHERE l_partkey = p_partkey AND l_shipdate >= {} AND l_shipdate < {})",
                       sqlDate(date(q.year, q.month, 1)), sqlDate(addMonths(q.year, q.month, 1)));
  }
};
} // namespace

Query q14() { return makeQuery<Q14>(); }

} // namespace umb
