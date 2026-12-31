// TPC-H Q19: revenue from parts that were handed over in person, for three kinds of parts and quantities.
#include "queries/common.h"

namespace umb {

namespace {
struct Q19 {
  static constexpr std::string_view kName = "q19";
  inline static const TpchColumns kColumns{Part::partkey, Part::brand, Part::size, Part::container, Lineitem::partkey, Lineitem::quantity,
                                           Lineitem::extendedprice, Lineitem::discount, Lineitem::shipinstruct, Lineitem::shipmode};
  struct Params {
    std::array<Brand, 3> brands{"Brand#12", "Brand#23", "Brand#34"};
    std::array<uint64_t, 3> quantities{1, 10, 20};
  };

  /// The three alternatives of the condition. No part fits two of them, because their containers differ.
  struct Kind {
    static constexpr uint64_t kMax = 2;
    uint64_t raw = 0;
  };
  static constexpr std::array<std::array<std::string_view, 4>, 3> kContainersOf{
      {{"SM CASE", "SM BOX", "SM PACK", "SM PKG"}, {"MED BAG", "MED BOX", "MED PKG", "MED PACK"}, {"LG CASE", "LG BOX", "LG PACK", "LG PKG"}}};
  static constexpr std::array<uint64_t, 3> kLargestSize{5, 10, 15};
  static Maybe<Kind> kindOf(Container c) {
    for (uint64_t kind = 0; kind < 3; ++kind)
      if (std::ranges::contains(kContainersOf[kind], c.view())) return Maybe<Kind>::of({kind});
    return {};
  }

  struct PartEntry {
    using Key = umb::Key<Part>;
    Stored<Maybe<Kind>, uint8_t> kind;
  };
  struct State {
    DenseTable<PartEntry> parts;
    Dec<4> revenue;
    Count rows;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::parts, t.part, Part::partkey);
    p.scan(t.part, [&](auto s) {
      const auto kind = map<Maybe<Kind>>(s[Part::container], kindOf);
      s.filter(has(kind));
      s.filter(s[Part::brand] == map<Brand>(kind, [&](Maybe<Kind> k) { return k ? q.brands[(*k).raw] : Brand(); }),
               s[Part::size] <= map<Dec<0>>(kind, [](Maybe<Kind> k) { return Dec<0>{k ? kLargestSize[(*k).raw] : 0}; }));
      s.at(&State::parts, s[Part::partkey]).set(&PartEntry::kind, kind);
    });
    p.scan(t.lineitem, [&](auto s) {
      // The specification also lists the mode 'AIR REG', but the data has 'REG AIR'.
      s.filter(s[Lineitem::shipmode] == "AIR", s[Lineitem::shipinstruct] == "DELIVER IN PERSON");
      const auto kind = s.at(&State::parts, s[Lineitem::partkey]).get(&PartEntry::kind);
      s.filter(has(kind));
      const auto from = map<Dec<0>>(kind, [&](Maybe<Kind> k) { return Dec<0>{k ? q.quantities[(*k).raw] : 0}; });
      s.filter(from <= s[Lineitem::quantity], s[Lineitem::quantity] <= from + 10_dec);
      s.state(&State::revenue) += discountedPrice(s);
      ++s.state(&State::rows);
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) { return {state.rows.raw ? toString(state.revenue) : "NULL"}; }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t i = 0; i < 30; ++i)
      all.push_back({{Brand::at(i * 3 % 25), Brand::at(i * 7 % 25), Brand::at(i * 11 % 25)}, {i % 10 + 1, i % 11 + 10, i * 3 % 11 + 20}});
    return all;
  }
  static std::string sql(const Params& q) {
    std::string any;
    for (size_t k = 0; k < 3; ++k) {
      const auto& c = kContainersOf[k];
      any += std::format("{}(p_partkey = l_partkey AND p_brand = '{}' AND p_container IN ('{}', '{}', '{}', '{}') AND l_quantity >= {} "
                         "AND l_quantity <= {} AND p_size BETWEEN 1 AND {} AND l_shipmode IN ('AIR', 'AIR REG') "
                         "AND l_shipinstruct = 'DELIVER IN PERSON')",
                         k ? "\n  OR " : "", q.brands[k].view(), c[0], c[1], c[2], c[3], q.quantities[k], q.quantities[k] + 10, kLargestSize[k]);
    }
    return std::format("\nSELECT coalesce(sum(l_extendedprice * (1 - l_discount))::VARCHAR, 'NULL') FROM lineitem, part\nWHERE {}", any);
  }
};
} // namespace

Query q19() { return makeQuery<Q19>(); }

} // namespace umb
