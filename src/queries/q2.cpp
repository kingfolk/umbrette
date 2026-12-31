// TPC-H Q2: the cheapest suppliers of a region for parts of a size and type.
#include "queries/common.h"

namespace umb {

namespace {
struct Q2 {
  static constexpr std::string_view kName = "q2";
  inline static const TpchColumns kColumns{
      Region::regionkey, Region::name, Nation::nationkey, Nation::name, Nation::regionkey, Supplier::suppkey, Supplier::name,
      Supplier::address, Supplier::nationkey, Supplier::phone, Supplier::acctbal, Supplier::comment, Part::partkey, Part::mfgr,
      Part::type, Part::size, Partsupp::partkey, Partsupp::suppkey, Partsupp::supplycost};
  struct Params {
    uint64_t size = 15;
    std::string_view type = "BRASS";
    RegionName region = "EUROPE";
  };

  struct SupplierEntry {
    using Key = umb::Key<Supplier>;
    Stored<Row, uint32_t> row;
    Stored<Maybe<NationName>, uint8_t> nation;
  };
  struct PartEntry {
    using Key = umb::Key<Part>;
    EntryHeader header;
    Stored<Row, uint32_t> row;
    Stored<Dec<2>, uint32_t> lowestCost;
  };
  struct Offer {
    using Key = Row; // of partsupp
    EntryHeader header;
    Stored<Row, uint32_t> part, supplier;
    Stored<Maybe<NationName>, uint8_t> nation;
  };
  struct State {
    DenseTable<Member<Region>> regions;
    DenseTable<InNation<Nation>> nations;
    DenseTable<SupplierEntry> suppliers;
    HashTable<PartEntry> parts;
    HashTable<Offer> offers;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    addNations(p, t, q.region);
    p.reserve(&State::suppliers, t.supplier, Supplier::suppkey);
    p.scan(t.supplier, [](auto s) {
      const auto nation = s.at(&State::nations, s[Supplier::nationkey]).get(&InNation<Nation>::nation);
      s.filter(has(nation));
      const auto supplier = s.at(&State::suppliers, s[Supplier::suppkey]);
      supplier.set(&SupplierEntry::row, s.row());
      supplier.set(&SupplierEntry::nation, nation);
    });
    p.scan(t.part, [&](auto s) {
      s.filter(s[Part::size] == Dec<0>{q.size}, like(s[Part::type], std::format("%{}", q.type)));
      const auto part = s.insert(&State::parts, s[Part::partkey]);
      part.set(&PartEntry::row, s.row());
      part.set(&PartEntry::lowestCost, Dec<2>{UINT32_MAX});
    });
    p.scan(t.partsupp, [](auto s) {
      const auto part = s.lookup(&State::parts, s[Partsupp::partkey]);
      s.filter(has(s.at(&State::suppliers, s[Partsupp::suppkey]).get(&SupplierEntry::nation)));
      part.min(&PartEntry::lowestCost, s[Partsupp::supplycost]);
    });
    p.scan(t.partsupp, [](auto s) {
      const auto part = s.lookup(&State::parts, s[Partsupp::partkey]);
      s.filter(s[Partsupp::supplycost] == part.get(&PartEntry::lowestCost));
      const auto supplier = s.at(&State::suppliers, s[Partsupp::suppkey]);
      const auto nation = supplier.get(&SupplierEntry::nation);
      s.filter(has(nation));
      const auto offer = s.insert(&State::offers, s.row());
      offer.set(&Offer::part, part.get(&PartEntry::row));
      offer.set(&Offer::supplier, supplier.get(&SupplierEntry::row));
      offer.set(&Offer::nation, nation);
    });
  }

  static Lines result(const State& state, const Tpch& t, const Params&) {
    struct Best {
      Row part, supplier;
      NationName nation;
    };
    std::vector<Best> best;
    state.offers.forEach([&](const Offer& o) { best.push_back({o.part.value(), o.supplier.value(), *o.nation.value()}); });
    sortAndLimit(best, 100, [&](const Best& a, const Best& b) {
      const auto key = [&](const Best& r) {
        return std::tuple(-t.supplier.get(Supplier::acctbal, r.supplier).cents(), r.nation, t.supplier.get(Supplier::name, r.supplier),
                          t.part.get(Part::partkey, r.part));
      };
      return key(a) < key(b);
    });
    Lines lines;
    for (const Best& r : best)
      lines.push_back(std::format("{}|{}|{}|{}|{}|{}|{}|{}", toString(t.supplier.get(Supplier::acctbal, r.supplier)),
                                  t.supplier.get(Supplier::name, r.supplier), r.nation.view(), t.part.get(Part::partkey, r.part).raw,
                                  t.part.get(Part::mfgr, r.part).view(), t.supplier.get(Supplier::address, r.supplier),
                                  t.supplier.get(Supplier::phone, r.supplier), t.supplier.get(Supplier::comment, r.supplier)));
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    constexpr std::string_view kMetals[]{"TIN", "NICKEL", "BRASS", "STEEL", "COPPER"};
    for (uint64_t size = 1; size <= 50; size += 2) all.push_back({size, kMetals[size % 5], RegionName::at(size / 2 % 5)});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT s_acctbal, s_name, n_name, p_partkey, p_mfgr, s_address, s_phone, s_comment
FROM part, supplier, partsupp, nation, region
WHERE p_partkey = ps_partkey AND s_suppkey = ps_suppkey AND p_size = {0} AND p_type LIKE '%{1}'
  AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey AND r_name = '{2}'
  AND ps_supplycost = (SELECT min(ps_supplycost) FROM partsupp, supplier, nation, region
    WHERE p_partkey = ps_partkey AND s_suppkey = ps_suppkey AND s_nationkey = n_nationkey
      AND n_regionkey = r_regionkey AND r_name = '{2}')
ORDER BY s_acctbal DESC, n_name, s_name, p_partkey LIMIT 100)", q.size, q.type, q.region.view());
  }
};
} // namespace

Query q2() { return makeQuery<Q2>(); }

} // namespace umb
