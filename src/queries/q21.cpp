// TPC-H Q21: suppliers of a nation who alone kept orders waiting.
#include "queries/common.h"

namespace umb {

namespace {
struct Q21 {
  static constexpr std::string_view kName = "q21";
  inline static const TpchColumns kColumns{Nation::nationkey, Nation::name, Supplier::suppkey, Supplier::name, Supplier::nationkey,
                                           Orders::orderkey, Orders::orderstatus, Lineitem::orderkey, Lineitem::suppkey,
                                           Lineitem::commitdate, Lineitem::receiptdate};
  struct Params {
    NationName nation = "SAUDI ARABIA";
  };

  using SupplierKey = Key<Supplier>;
  /// The suppliers of an order, and those among them that were late: only the first and the last. If these
  /// are the same, there is no other one.
  struct OrderEntry {
    using Key = umb::Key<Orders>;
    EntryHeader header;
    Stored<SupplierKey, uint32_t> first, last, firstLate, lastLate;
    Count lateRows;
    static void merge(OrderEntry&, const OrderEntry&) {}
  };
  struct SupplierEntry {
    using Key = SupplierKey;
    Count waiting;
    Stored<Maybe<Row>, uint32_t> row; // only for suppliers of the nation
  };
  struct State {
    DenseTable<InNation<Nation>> nations;
    DenseTable<SupplierEntry> suppliers;
    HashTable<OrderEntry> orders; // those that a supplier of the nation kept waiting
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    addNation(p, t, q.nation);
    p.reserve(&State::suppliers, t.supplier, Supplier::suppkey);
    p.scan(t.supplier, [](auto s) {
      s.filter(has(s.at(&State::nations, s[Supplier::nationkey]).get(&InNation<Nation>::nation)));
      s.at(&State::suppliers, s[Supplier::suppkey]).set(&SupplierEntry::row, just(s.row()));
    });
    p.scan(t.lineitem, [](auto s) {
      s.filter(has(s.at(&State::suppliers, s[Lineitem::suppkey]).get(&SupplierEntry::row)));
      s.filter(s[Lineitem::commitdate] < s[Lineitem::receiptdate]);
      const auto order = s.insert(&State::orders, s[Lineitem::orderkey]);
      order.set(&OrderEntry::first, SupplierKey{UINT32_MAX});
      order.set(&OrderEntry::firstLate, SupplierKey{UINT32_MAX});
    });
    p.scan(t.lineitem, [](auto s) {
      const auto order = s.lookup(&State::orders, s[Lineitem::orderkey]);
      order.min(&OrderEntry::first, s[Lineitem::suppkey]);
      order.max(&OrderEntry::last, s[Lineitem::suppkey]);
      s.filter(s[Lineitem::commitdate] < s[Lineitem::receiptdate]);
      order.min(&OrderEntry::firstLate, s[Lineitem::suppkey]);
      order.max(&OrderEntry::lastLate, s[Lineitem::suppkey]);
      ++order[&OrderEntry::lateRows];
    });
    p.scan(t.orders, [](auto s) {
      s.filter(s[Orders::orderstatus] == Char{'F'});
      const auto order = s.lookup(&State::orders, s[Orders::orderkey]);
      const auto late = order.get(&OrderEntry::firstLate);
      s.filter(late == order.get(&OrderEntry::lastLate), order.get(&OrderEntry::first) != order.get(&OrderEntry::last));
      s.at(&State::suppliers, late)[&SupplierEntry::waiting] += order.get(&OrderEntry::lateRows);
    });
  }

  static Lines result(const State& state, const Tpch& t, const Params&) {
    std::vector<std::pair<uint64_t, std::string_view>> rows;
    for (const SupplierEntry& s : state.suppliers.entries())
      if (s.waiting.raw && s.row.raw) rows.emplace_back(s.waiting.raw, t.supplier.get(Supplier::name, *s.row.value()));
    sortAndLimit(rows, 100, [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    Lines lines;
    for (const auto& [waiting, name] : rows) lines.push_back(std::format("{}|{}", name, waiting));
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t n = 0; n <= NationName::kMax; ++n) all.push_back({NationName::at(n)});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT s_name, count(*) AS numwait FROM supplier, lineitem l1, orders, nation
WHERE s_suppkey = l1.l_suppkey AND o_orderkey = l1.l_orderkey AND o_orderstatus = 'F' AND l1.l_receiptdate > l1.l_commitdate
  AND EXISTS (SELECT * FROM lineitem l2 WHERE l2.l_orderkey = l1.l_orderkey AND l2.l_suppkey <> l1.l_suppkey)
  AND NOT EXISTS (SELECT * FROM lineitem l3 WHERE l3.l_orderkey = l1.l_orderkey AND l3.l_suppkey <> l1.l_suppkey
    AND l3.l_receiptdate > l3.l_commitdate)
  AND s_nationkey = n_nationkey AND n_name = '{}'
GROUP BY s_name ORDER BY numwait DESC, s_name LIMIT 100)", q.nation.view());
  }
};
} // namespace

Query q21() { return makeQuery<Q21>(); }

} // namespace umb
