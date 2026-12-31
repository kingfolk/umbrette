// TPC-H Q17: yearly revenue from small orders of parts of a brand in a container.
#include "queries/common.h"

namespace umb {

namespace {
struct Q17 {
  static constexpr std::string_view kName = "q17";
  inline static const TpchColumns kColumns{Part::partkey, Part::brand, Part::container, Lineitem::partkey, Lineitem::quantity,
                                           Lineitem::extendedprice};
  struct Params {
    Brand brand = "Brand#23";
    Container container = "MED BOX";
  };

  struct PartEntry {
    using Key = umb::Key<Part>;
    EntryHeader header;
    Stored<Dec<0>, uint32_t> limit; // quantities below it are less than a fifth of the average
    Dec<0> quantity;
    Count rows;
  };
  struct State {
    HashTable<PartEntry> parts;
    Dec<2> revenue;
    Count rows;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.scan(t.part, [&](auto s) {
      s.filter(s[Part::brand] == q.brand, s[Part::container] == q.container);
      s.insert(&State::parts, s[Part::partkey]);
    });
    p.scan(t.lineitem, [](auto s) {
      const auto part = s.lookup(&State::parts, s[Lineitem::partkey]);
      part[&PartEntry::quantity] += s[Lineitem::quantity];
      ++part[&PartEntry::rows];
    });
    p.then([](State& state, WorkerPool&) {
      state.parts.forEach([&](const PartEntry& part) {
        if (!part.rows.raw) return;
        const uint64_t limit = (part.quantity.raw + 5 * part.rows.raw - 1) / (5 * part.rows.raw); // rounded up
        state.parts.find(part.header.key)->limit.raw = static_cast<uint32_t>(limit);
      });
    });
    p.scan(t.lineitem, [](auto s) {
      const auto part = s.lookup(&State::parts, s[Lineitem::partkey]);
      s.filter(s[Lineitem::quantity] < part.get(&PartEntry::limit));
      s.state(&State::revenue) += s[Lineitem::extendedprice];
      ++s.state(&State::rows);
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    return {state.rows.raw ? std::format("{:.6f}", static_cast<double>(state.revenue.raw) / 100 / 7) : "NULL"};
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t i = 0; i < 30; ++i) all.push_back({Brand::at(i * 7 % 25), Container::at(i * 11 % 40)});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT coalesce(printf('%.6f', sum(l_extendedprice) / 7.0), 'NULL') FROM lineitem, part
WHERE p_partkey = l_partkey AND p_brand = '{}' AND p_container = '{}'
  AND l_quantity < (SELECT 0.2 * avg(l_quantity) FROM lineitem WHERE l_partkey = p_partkey))", q.brand.view(), q.container.view());
  }
};
} // namespace

Query q17() { return makeQuery<Q17>(); }

} // namespace umb
