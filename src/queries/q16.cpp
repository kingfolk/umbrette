// TPC-H Q16: how many suppliers without complaints offer parts of some brands, types and sizes.
#include "queries/common.h"

namespace umb {

namespace {
struct Q16 {
  static constexpr std::string_view kName = "q16";
  inline static const TpchColumns kColumns{Supplier::suppkey, Supplier::comment, Part::partkey, Part::brand, Part::type, Part::size,
                                           Partsupp::partkey, Partsupp::suppkey};
  struct Params {
    Brand brand = "Brand#45";
    std::string_view type = "MEDIUM POLISHED";
    std::array<uint64_t, 8> sizes{49, 14, 23, 45, 19, 3, 36, 9};
  };

  struct Size {
    static constexpr uint64_t kMax = 50;
    uint64_t raw;
  };
  using Group = Combined<Brand, PartType, Size>;
  struct PartEntry {
    using Key = umb::Key<Part>;
    Stored<Maybe<Group>, uint32_t> group;
  };
  struct Offer { // one for every combination of group and supplier
    using Key = Pair<Maybe<Group>, umb::Key<Supplier>>;
    WideHeader header;
    static void merge(Offer&, const Offer&) {}
  };
  struct State {
    DenseTable<Member<Supplier>> complaints;
    DenseTable<PartEntry> parts;
    HashTable<Offer> offers;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::complaints, t.supplier, Supplier::suppkey);
    p.scan(t.supplier, [](auto s) {
      s.like(Supplier::comment, "%Customer%Complaints%");
      s.at(&State::complaints, s[Supplier::suppkey]).mark(&Member<Supplier>::yes);
    });
    p.reserve(&State::parts, t.part, Part::partkey);
    p.scan(t.part, [&](auto s) {
      s.filter(s[Part::brand] != q.brand, notLike(s[Part::type], std::format("{}%", q.type)),
               where(s[Part::size], [&](Dec<0> size) { return std::ranges::contains(q.sizes, size.raw); }));
      const auto size = map<Size>(s[Part::size], [](Dec<0> size) { return Size{size.raw}; });
      s.at(&State::parts, s[Part::partkey]).set(&PartEntry::group, just(combined(s[Part::brand], s[Part::type], size)));
    });
    p.scan(t.partsupp, [](auto s) {
      const auto group = s.at(&State::parts, s[Partsupp::partkey]).get(&PartEntry::group);
      s.filter(has(group));
      s.filter(s.at(&State::complaints, s[Partsupp::suppkey]).unmarked(&Member<Supplier>::yes));
      s.insert(&State::offers, pair(group, s[Partsupp::suppkey]));
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&, WorkerPool& pool) {
    struct Suppliers {
      uint32_t count;
    };
    std::vector<DenseTable<Suppliers>> counted(pool.size()); // by each worker, for all groups
    pool.parallelFor(state.offers.size(), 1 << 12, [&](unsigned worker, uint64_t begin, uint64_t end) {
      DenseTable<Suppliers>& groups = counted[worker];
      if (!groups.access.entries) groups.reserve(maxRaw<Maybe<Group>>);
      state.offers.forEachSpan(begin, end, [&](std::span<const Offer> offers) {
        for (const Offer& o : offers)
          if (o.header.next != HashTableBase::kMerged) ++groups[Offer::Key{o.header.key}.first().raw].count;
      });
    });
    std::vector<std::span<const Suppliers>> counts; // of the workers that took part
    for (const auto& groups : counted)
      if (groups.access.entries) counts.push_back(groups.entries());

    // One number per row, the count inverted above the group, so that sorting compares nothing but integers.
    auto rows = collect<uint64_t>(pool, kGroups<Maybe<Group>>, [&](uint64_t begin, uint64_t end, std::vector<uint64_t>& found) {
      for (uint64_t group = begin; group < end; ++group) {
        uint32_t count = 0;
        for (const auto groups : counts) count += groups[group].count;
        if (count) found.push_back(uint64_t{~count} << 32 | group);
      }
    });
    sortRows(pool, rows);
    return printLines(pool, rows, [](uint64_t row) {
      const Group g = *Maybe<Group>{row & UINT32_MAX};
      return std::format("{}|{}|{}|{}", g.get<0>().view(), g.get<1>().view(), g.get<2>().raw, ~static_cast<uint32_t>(row >> 32));
    });
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    constexpr std::string_view kTypes[]{"SMALL PLATED", "ECONOMY BRUSHED", "PROMO ANODIZED", "STANDARD BURNISHED", "LARGE POLISHED"};
    for (uint64_t i = 0; i < 10; ++i) {
      Params q{Brand::at(i * 7 % 25), kTypes[i % 5]};
      for (uint64_t k = 0; k < 8; ++k) q.sizes[k] = (i * 11 + k * 6) % 50 + 1;
      all.push_back(q);
    }
    return all;
  }
  static std::string sql(const Params& q) {
    std::string sizes;
    for (uint64_t size : q.sizes) sizes += std::format("{}{}", sizes.empty() ? "" : ", ", size);
    return std::format(R"(
SELECT p_brand, p_type, p_size, count(DISTINCT ps_suppkey) AS supplier_cnt FROM partsupp, part
WHERE p_partkey = ps_partkey AND p_brand <> '{}' AND p_type NOT LIKE '{}%' AND p_size IN ({})
  AND ps_suppkey NOT IN (SELECT s_suppkey FROM supplier WHERE s_comment LIKE '%Customer%Complaints%')
GROUP BY p_brand, p_type, p_size ORDER BY supplier_cnt DESC, p_brand, p_type, p_size)", q.brand.view(), q.type, sizes);
  }
};
} // namespace

Query q16() { return makeQuery<Q16>(); }

namespace {
struct Q16Plan : Q16 {
  static constexpr std::string_view kName = "q16-plan";
  static void plan(plan::Builder b, const Params& q) {
    const auto supplier = b.scan<Supplier>();
    const auto complaints = b.directBuild(b.filter(supplier, {b.like(supplier[Supplier::comment], "%Customer%Complaints%")}), supplier[Supplier::suppkey]);

    const auto part = b.scan<Part>();
    const auto brand = part[Part::brand], type = part[Part::type], size = part[Part::size];
    const auto wanted = b.filter(part, {brand != q.brand,
                                        b.where(type, 0, PartType::kMax, [&](unsigned t) { return !PartType::at(t).view().starts_with(q.type); }),
                                        b.where(size, 1, Size::kMax, [&](unsigned s) { return std::ranges::contains(q.sizes, s); })});
    const auto parts = b.directBuild(wanted, part[Part::partkey]);

    const auto offer = b.scan<Partsupp>();
    const auto offered = b.hashProbe(offer, parts, offer[Partsupp::partkey]);
    const auto good = b.hashProbe(offered, complaints, offer[Partsupp::suppkey], plan::Join::Anti);
    const auto kept = [&](plan::Value v) { return b.value(b.fromEntry(offered, b.computed(parts, v))); };
    const auto distinct = b.aggregate(good, {kept(brand), kept(type), kept(size), offer[Partsupp::suppkey]}, plan::Grouping::Hash);

    const auto key = [&](uint32_t i) { return b.value(b.groupKey(distinct, i)); };
    const auto groups = b.aggregate(distinct, {key(0), key(1), key(2)}, plan::Grouping::Local);
    const auto suppliers = b.countRows(groups);
    const std::array keys{b.groupKey(groups, 0), b.groupKey(groups, 1), b.groupKey(groups, 2)};
    b.output(b.topK(groups, UINT32_MAX, {{.column = suppliers, .descending = true}, {keys[0]}, {keys[1]}, {keys[2]}}), {keys[0], keys[1], keys[2], suppliers});
  }
};
} // namespace

Query q16Plan() { return makePlanQuery<Q16Plan>(); }

} // namespace umb
