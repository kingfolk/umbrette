// TPC-H Q8: market share of a nation in its region for a type of part, by year.
#include "queries/common.h"

namespace umb {

namespace {
struct Q8 {
  static constexpr std::string_view kName = "q8";
  inline static const TpchColumns kColumns{
      Region::regionkey, Region::name, Nation::nationkey, Nation::name, Nation::regionkey, Supplier::suppkey, Supplier::nationkey,
      Customer::custkey, Customer::nationkey, Part::partkey, Part::type, Orders::orderkey, Orders::custkey, Orders::orderdate,
      Lineitem::orderkey, Lineitem::partkey, Lineitem::suppkey, Lineitem::extendedprice, Lineitem::discount};
  struct Params {
    NationName nation = "BRAZIL";
    RegionName region = "AMERICA";
    PartType type = "ECONOMY ANODIZED STEEL";
  };

  struct OrderEntry {
    using Key = umb::Key<Orders>;
    Stored<Maybe<Year>, uint8_t> year;
  };
  struct NationIs {
    using Key = umb::Key<Nation>;
    Stored<Maybe<Flag>, uint8_t> wanted;
  };
  struct SupplierEntry {
    using Key = umb::Key<Supplier>;
    Stored<Maybe<Flag>, uint8_t> wanted;
  };
  struct Group {
    Dec<4> volume;
    Count rows;
  };
  using Share = Combined<Maybe<Year>, Maybe<Flag>>;
  struct State {
    DenseTable<Member<Region>> regions;
    DenseTable<InNation<Nation>> nations; // of the region
    DenseTable<NationIs> isWanted;        // for all nations
    DenseTable<InNation<Customer>> customers;
    DenseTable<SupplierEntry> suppliers;
    DenseTable<Member<Part>> parts;
    DenseTable<OrderEntry> orders;
    std::array<Group, Share::kMax + 1> groups;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    addNations(p, t, q.region);
    addFromNations(p, t.customer, Customer::custkey, &State::customers);
    p.reserve(&State::isWanted, t.nation, Nation::nationkey);
    p.scan(t.nation, [&](auto s) {
      const auto wanted = map<Maybe<Flag>>(s[Nation::name], [&](NationName n) { return Maybe<Flag>::of({n == q.nation}); });
      s.at(&State::isWanted, s[Nation::nationkey]).set(&NationIs::wanted, wanted);
    });
    p.reserve(&State::suppliers, t.supplier, Supplier::suppkey);
    p.scan(t.supplier, [](auto s) {
      const auto wanted = s.at(&State::isWanted, s[Supplier::nationkey]).get(&NationIs::wanted);
      s.at(&State::suppliers, s[Supplier::suppkey]).set(&SupplierEntry::wanted, wanted);
    });
    p.reserve(&State::parts, t.part, Part::partkey);
    p.scan(t.part, [&](auto s) {
      s.filter(s[Part::type] == q.type);
      s.at(&State::parts, s[Part::partkey]).mark(&Member<Part>::yes);
    });
    p.reserve(&State::orders, t.orders, Orders::orderkey);
    p.scan(t.orders, [](auto s) {
      s.filter(s[Orders::orderdate] >= date(1995, 1, 1), s[Orders::orderdate] <= date(1996, 12, 31));
      s.filter(has(s.at(&State::customers, s[Orders::custkey]).get(&InNation<Customer>::nation)));
      s.at(&State::orders, s[Orders::orderkey]).set(&OrderEntry::year, just(year(s[Orders::orderdate])));
    });
    p.scan(t.lineitem, [](auto s) {
      s.filter(s.at(&State::parts, s[Lineitem::partkey]).marked(&Member<Part>::yes));
      const auto year = s.at(&State::orders, s[Lineitem::orderkey]).get(&OrderEntry::year);
      s.filter(has(year));
      const auto wanted = s.at(&State::suppliers, s[Lineitem::suppkey]).get(&SupplierEntry::wanted);
      s.filter(has(wanted));
      const auto group = s.groupBy(&State::groups, year, wanted);
      group[&Group::volume] += discountedPrice(s);
      ++group[&Group::rows];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    std::array<uint64_t, kGroups<Year>> wanted{}, all{}, rows{};
    for (size_t i = 0; i < state.groups.size(); ++i) {
      const Group& g = state.groups[i];
      if (!g.rows.raw) continue;
      const uint64_t year = (*Share{i}.get<0>()).raw;
      if ((*Share{i}.get<1>()).raw) wanted[year] += g.volume.raw;
      all[year] += g.volume.raw;
      rows[year] += g.rows.raw;
    }
    Lines lines;
    for (size_t year = 0; year < all.size(); ++year)
      if (rows[year])
        lines.push_back(std::format("{}|{:.6f}", Year{year}.number(), static_cast<double>(wanted[year]) / static_cast<double>(all[year])));
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    constexpr std::pair<std::string_view, std::string_view> kPlaces[]{
        {"KENYA", "AFRICA"}, {"UNITED STATES", "AMERICA"}, {"CHINA", "ASIA"}, {"RUSSIA", "EUROPE"}, {"EGYPT", "MIDDLE EAST"},
        {"PERU", "AMERICA"}, {"JAPAN", "ASIA"}};
    for (uint64_t i = 0; i < 25; ++i) all.push_back({kPlaces[i % 7].first, kPlaces[i % 7].second, PartType::at(i * 6 + i % 6)});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT o_year, printf('%.6f', sum(CASE WHEN nation = '{}' THEN volume ELSE 0 END) / sum(volume)) FROM (
  SELECT extract(year FROM o_orderdate) AS o_year, l_extendedprice * (1 - l_discount) AS volume, n2.n_name AS nation
  FROM part, supplier, lineitem, orders, customer, nation n1, nation n2, region
  WHERE p_partkey = l_partkey AND s_suppkey = l_suppkey AND l_orderkey = o_orderkey AND o_custkey = c_custkey
    AND c_nationkey = n1.n_nationkey AND n1.n_regionkey = r_regionkey AND r_name = '{}' AND s_nationkey = n2.n_nationkey
    AND o_orderdate BETWEEN DATE '1995-01-01' AND DATE '1996-12-31' AND p_type = '{}')
GROUP BY o_year ORDER BY o_year)", q.nation.view(), q.region.view(), q.type.view());
  }
};
} // namespace

Query q8() { return makeQuery<Q8>(); }

namespace {
struct Q8Plan : Q8 {
  static constexpr std::string_view kName = "q8-plan";
  static void plan(plan::Builder b, const Params& q) {
    const auto region = b.scan<Region>();
    const auto regions = b.directBuild(b.filter(region, {region[Region::name] == q.region}), region[Region::regionkey]);
    const auto nation = b.scan<Nation>();
    const auto nations = b.directBuild(b.hashProbe(nation, regions, nation[Nation::regionkey], plan::Join::Semi), nation[Nation::nationkey]);
    const auto customer = b.scan<Customer>();
    const auto customers = b.directBuild(b.hashProbe(customer, nations, customer[Customer::nationkey], plan::Join::Semi), customer[Customer::custkey]);

    const auto other = b.scan<Nation>();
    const auto others = b.directBuild(other, other[Nation::nationkey]);
    const auto supplier = b.scan<Supplier>();
    const auto from = b.hashProbe(supplier, others, supplier[Supplier::nationkey]);
    const auto suppliers = b.directBuild(from, supplier[Supplier::suppkey]);
    const auto isWanted = b.fromEntry(from, b.computed(others, other[Nation::name] == q.nation));

    const auto part = b.scan<Part>();
    const auto parts = b.directBuild(b.filter(part, {part[Part::type] == q.type}), part[Part::partkey]);
    const auto order = b.scan<Orders>();
    const auto orderdate = order[Orders::orderdate];
    const auto inTime = b.filter(order, {orderdate >= date(1995, 1, 1), orderdate <= date(1996, 12, 31)});
    const auto orders = b.directBuild(b.hashProbe(inTime, customers, order[Orders::custkey], plan::Join::Semi), order[Orders::orderkey]);

    const auto line = b.scan<Lineitem>();
    const auto wantedParts = b.hashProbe(line, parts, line[Lineitem::partkey], plan::Join::Semi);
    const auto ordered = b.hashProbe(wantedParts, orders, line[Lineitem::orderkey]);
    const auto supplied = b.hashProbe(ordered, suppliers, line[Lineitem::suppkey]);
    const auto year = b.value(b.fromEntry(ordered, b.computed(orders, orderdate.year())));
    const auto wanted = b.value(b.fromEntry(supplied, b.computed(suppliers, b.value(isWanted))));
    const auto volume = line[Lineitem::extendedprice] * (1.00_dec - line[Lineitem::discount]);
    const auto years = b.aggregate(supplied, {year});
    const auto ofNation = b.sum(years, wanted.choose(volume, b.constant(Dec<4>{0}))), all = b.sum(years, volume);

    const auto shares = b.collect(years);
    const auto first = b.computed(shares, b.value(b.groupKey(years, 0)));
    const auto share = b.computed(shares, b.value(ofNation).toDouble() / b.value(all).toDouble());
    b.output(b.topK(shares, UINT32_MAX, {{first}}), {first, share});
  }
};
} // namespace

Query q8Plan() { return makePlanQuery<Q8Plan>(); }

} // namespace umb
