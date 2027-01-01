// TPC-H Q11: parts that make up a large share of the stock in a nation.
#include "queries/common.h"

namespace umb {

namespace {
struct Q11 {
  static constexpr std::string_view kName = "q11";
  inline static const TpchColumns kColumns{Nation::nationkey, Nation::name, Supplier::suppkey, Supplier::nationkey, Partsupp::partkey,
                                           Partsupp::suppkey, Partsupp::availqty, Partsupp::supplycost};
  struct Params {
    NationName nation = "GERMANY";
    Dec<10> fraction = 0.0001000000_dec; // the specification divides it by the scale factor
  };

  struct PartEntry {
    using Key = umb::Key<Part>;
    Dec<2> value;
  };
  struct State {
    DenseTable<InNation<Nation>> nations;
    DenseTable<InNation<Supplier>> suppliers;
    DenseTable<PartEntry> parts;
    Dec<2> total;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    addNation(p, t, q.nation);
    addFromNations(p, t.supplier, Supplier::suppkey, &State::suppliers);
    p.reserve(&State::parts, t.partsupp, Partsupp::partkey);
    p.scan(t.partsupp, [](auto s) {
      s.filter(has(s.at(&State::suppliers, s[Partsupp::suppkey]).get(&InNation<Supplier>::nation)));
      const auto value = s[Partsupp::supplycost] * s[Partsupp::availqty];
      s.at(&State::parts, s[Partsupp::partkey])[&PartEntry::value] += value;
      s.state(&State::total) += value;
    });
  }

  static Lines result(const State& state, const Tpch&, const Params& q, WorkerPool& pool) {
    const Dec<2> limit{static_cast<uint64_t>(static_cast<unsigned __int128>(state.total.raw) * q.fraction.raw / 10'000'000'000)}; // rounded down
    using Found = std::pair<Dec<2>, uint64_t>; // value and key of a part
    const auto parts = state.parts.entries();
    auto rows = collect<Found>(pool, parts.size(), [&](uint64_t begin, uint64_t end, std::vector<Found>& found) {
      for (uint64_t key = begin; key < end; ++key)
        if (parts[key].value > limit) found.emplace_back(parts[key].value, key);
    });
    std::ranges::sort(rows, [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    return printLines(pool, rows, [](const Found& row) { return std::format("{}|{}", row.second, toString(row.first)); });
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t n = 0; n <= NationName::kMax; ++n) all.push_back({NationName::at(n)});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT ps_partkey, sum(ps_supplycost * ps_availqty) AS value FROM partsupp, supplier, nation
WHERE ps_suppkey = s_suppkey AND s_nationkey = n_nationkey AND n_name = '{0}'
GROUP BY ps_partkey HAVING sum(ps_supplycost * ps_availqty) > (
  SELECT sum(ps_supplycost * ps_availqty) * {1} FROM partsupp, supplier, nation
  WHERE ps_suppkey = s_suppkey AND s_nationkey = n_nationkey AND n_name = '{0}')
ORDER BY value DESC, ps_partkey)", q.nation.view(), toString(q.fraction));
  }
};
} // namespace

Query q11() { return makeQuery<Q11>(); }

} // namespace umb
