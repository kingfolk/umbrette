// TPC-H Q20: suppliers of a nation with much more stock of parts of a color than they shipped in a year.
#include "queries/common.h"

namespace umb {

namespace {
struct Q20 {
  static constexpr std::string_view kName = "q20";
  inline static const TpchColumns kColumns{
      Nation::nationkey, Nation::name, Supplier::suppkey, Supplier::name, Supplier::address, Supplier::nationkey, Part::partkey,
      Part::name, Partsupp::partkey, Partsupp::suppkey, Partsupp::availqty, Lineitem::partkey, Lineitem::suppkey, Lineitem::quantity,
      Lineitem::shipdate};
  struct Params {
    std::string_view color = "forest";
    int year = 1994;
    NationName nation = "CANADA";
  };

  struct StockEntry {
    using Key = Pair<umb::Key<Part>, umb::Key<Supplier>>;
    WideHeader header;
    Dec<0> shipped;
  };
  struct Found {
    using Key = umb::Key<Supplier>;
    EntryHeader header;
    Stored<Row, uint32_t> row;
  };
  struct State {
    DenseTable<InNation<Nation>> nations;
    DenseTable<Member<Part>> parts;
    HashTable<StockEntry> stock;
    DenseTable<Member<Supplier>> excess;
    HashTable<Found> found;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::parts, t.part, Part::partkey);
    p.scan(t.part, [&](auto s) {
      s.like(Part::name, std::format("{}%", q.color));
      s.at(&State::parts, s[Part::partkey]).mark(&Member<Part>::yes);
    });
    p.scan(t.partsupp, [](auto s) {
      s.filter(s.at(&State::parts, s[Partsupp::partkey]).marked(&Member<Part>::yes));
      s.insert(&State::stock, pair(s[Partsupp::partkey], s[Partsupp::suppkey]));
    });
    p.scan(t.lineitem, [&](auto s) {
      s.filter(s[Lineitem::shipdate] >= date(q.year, 1, 1), s[Lineitem::shipdate] < date(q.year + 1, 1, 1));
      s.filter(s.at(&State::parts, s[Lineitem::partkey]).marked(&Member<Part>::yes));
      s.lookup(&State::stock, pair(s[Lineitem::partkey], s[Lineitem::suppkey]))[&StockEntry::shipped] += s[Lineitem::quantity];
    });
    p.reserve(&State::excess, t.partsupp, Partsupp::suppkey);
    p.scan(t.partsupp, [](auto s) {
      s.filter(s.at(&State::parts, s[Partsupp::partkey]).marked(&Member<Part>::yes));
      const auto shipped = s.lookup(&State::stock, pair(s[Partsupp::partkey], s[Partsupp::suppkey])).get(&StockEntry::shipped);
      // If nothing was shipped, SQL compares with NULL.
      s.filter(shipped > 0_dec, shipped < s[Partsupp::availqty] * 2_dec);
      s.at(&State::excess, s[Partsupp::suppkey]).mark(&Member<Supplier>::yes);
    });
    addNation(p, t, q.nation);
    p.scan(t.supplier, [](auto s) {
      s.filter(has(s.at(&State::nations, s[Supplier::nationkey]).get(&InNation<Nation>::nation)));
      s.filter(s.at(&State::excess, s[Supplier::suppkey]).marked(&Member<Supplier>::yes));
      s.insert(&State::found, s[Supplier::suppkey]).set(&Found::row, s.row());
    });
  }

  static Lines result(const State& state, const Tpch& t, const Params&) {
    Lines lines;
    state.found.forEach([&](const Found& f) {
      lines.push_back(std::format("{}|{}", t.supplier.get(Supplier::name, f.row.value()), t.supplier.get(Supplier::address, f.row.value())));
    });
    std::ranges::sort(lines); // names have the same length and are unique
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    constexpr std::string_view kColors[]{"almond", "blue", "cream", "dark", "green", "indian", "lemon", "misty", "olive", "peru"};
    for (uint64_t i = 0; i < 25; ++i) all.push_back({kColors[i % 10], 1993 + static_cast<int>(i % 5), NationName::at(i)});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT s_name, s_address FROM supplier, nation
WHERE s_suppkey IN (SELECT ps_suppkey FROM partsupp
    WHERE ps_partkey IN (SELECT p_partkey FROM part WHERE p_name LIKE '{}%')
      AND ps_availqty > (SELECT 0.5 * sum(l_quantity) FROM lineitem
        WHERE l_partkey = ps_partkey AND l_suppkey = ps_suppkey AND l_shipdate >= {} AND l_shipdate < {}))
  AND s_nationkey = n_nationkey AND n_name = '{}'
ORDER BY s_name)", q.color, sqlDate(date(q.year, 1, 1)), sqlDate(date(q.year + 1, 1, 1)), q.nation.view());
  }
};
} // namespace

Query q20() { return makeQuery<Q20>(); }

} // namespace umb
