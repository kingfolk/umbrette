// TPC-H Q15: the suppliers with the highest revenue in a quarter.
#include "queries/common.h"

namespace umb {

namespace {
struct Q15 {
  static constexpr std::string_view kName = "q15";
  inline static const TpchColumns kColumns{Supplier::suppkey, Supplier::name, Supplier::address, Supplier::phone, Lineitem::suppkey,
                                           Lineitem::shipdate, Lineitem::extendedprice, Lineitem::discount};
  struct Params {
    int year = 1996;
    unsigned month = 1;
  };

  struct SupplierEntry {
    using Key = umb::Key<Supplier>;
    Dec<4> revenue;
    Stored<Maybe<Row>, uint32_t> row;
    Stored<Flag, uint8_t> free; // supplied something without a price
    /// Whether there is a sum. It can be zero.
    bool supplied() const { return revenue.raw || free.raw; }
  };
  struct State {
    DenseTable<SupplierEntry> suppliers;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::suppliers, t.supplier, Supplier::suppkey);
    p.scan(t.supplier, [](auto s) { s.at(&State::suppliers, s[Supplier::suppkey]).set(&SupplierEntry::row, just(s.row())); });
    p.scan(t.lineitem, [&](auto s) {
      s.filter(s[Lineitem::shipdate] >= date(q.year, q.month, 1), s[Lineitem::shipdate] < addMonths(q.year, q.month, 3));
      const auto revenue = discountedPrice(s);
      s.own(&State::suppliers, s[Lineitem::suppkey])[&SupplierEntry::revenue] += revenue;
      // Counting the rows of each supplier would take a quarter longer at SF10. But only these matter:
      s.filter(revenue == 0.0000_dec);
      s.at(&State::suppliers, s[Lineitem::suppkey]).mark(&SupplierEntry::free);
    });
  }

  static Lines result(const State& state, const Tpch& t, const Params&) {
    Dec<4> most;
    for (const SupplierEntry& s : state.suppliers.entries()) most = std::max(most, s.revenue);
    Lines lines;
    for (const SupplierEntry& s : state.suppliers.entries()) { // in the order of their keys
      if (s.revenue != most || !s.supplied() || !s.row.raw) continue;
      const Row row = *s.row.value();
      lines.push_back(std::format("{}|{}|{}|{}|{}", t.supplier.get(Supplier::suppkey, row).raw, t.supplier.get(Supplier::name, row),
                                  t.supplier.get(Supplier::address, row), t.supplier.get(Supplier::phone, row), toString(most)));
    }
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (unsigned month = 0; month < 58; month += 2) all.push_back({1993 + static_cast<int>(month / 12), month % 12 + 1});
    all.push_back({2005, 1}); // nothing matches
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
WITH revenue AS (
  SELECT l_suppkey AS supplier_no, sum(l_extendedprice * (1 - l_discount)) AS total_revenue FROM lineitem
  WHERE l_shipdate >= {} AND l_shipdate < {} GROUP BY supplier_no)
SELECT s_suppkey, s_name, s_address, s_phone, total_revenue FROM supplier, revenue
WHERE s_suppkey = supplier_no AND total_revenue = (SELECT max(total_revenue) FROM revenue) ORDER BY s_suppkey)",
                       sqlDate(date(q.year, q.month, 1)), sqlDate(addMonths(q.year, q.month, 3)));
  }
};
} // namespace

Query q15() { return makeQuery<Q15>(); }

} // namespace umb
