// TPC-H Q18: customers with orders of a large quantity.
#include "queries/common.h"

namespace umb {

namespace {
struct Q18 {
  static constexpr std::string_view kName = "q18";
  inline static const TpchColumns kColumns{Customer::custkey, Customer::name, Orders::orderkey, Orders::custkey, Orders::orderdate,
                                           Orders::totalprice, Lineitem::orderkey, Lineitem::quantity};
  struct Params {
    uint64_t quantity = 300;
  };

  struct CustomerEntry {
    using Key = umb::Key<Customer>;
    Stored<Maybe<Row>, uint32_t> row;
  };
  struct OrderEntry {
    using Key = umb::Key<Orders>;
    Dec<0> quantity;
  };
  struct LargeOrder {
    using Key = umb::Key<Orders>;
    EntryHeader header;
    Stored<Row, uint32_t> row;
  };
  struct State {
    DenseTable<CustomerEntry> customers;
    DenseTable<OrderEntry> orders;
    HashTable<LargeOrder> large;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.reserve(&State::orders, t.orders, Orders::orderkey);
    p.scan(t.lineitem, [](auto s) { s.at(&State::orders, s[Lineitem::orderkey])[&OrderEntry::quantity] += s[Lineitem::quantity]; });
    p.reserve(&State::customers, t.customer, Customer::custkey);
    p.scan(t.customer, [](auto s) { s.at(&State::customers, s[Customer::custkey]).set(&CustomerEntry::row, just(s.row())); });
    p.scan(t.orders, [&](auto s) {
      s.filter(s.at(&State::orders, s[Orders::orderkey]).get(&OrderEntry::quantity) > Dec<0>{q.quantity});
      s.filter(has(s.at(&State::customers, s[Orders::custkey]).get(&CustomerEntry::row)));
      s.insert(&State::large, s[Orders::orderkey]).set(&LargeOrder::row, s.row());
    });
  }

  static Lines result(const State& state, const Tpch& t, const Params&) {
    std::vector<Row> rows;
    state.large.forEach([&](const LargeOrder& o) { rows.push_back(o.row.value()); });
    sortAndLimit(rows, 100, [&](Row a, Row b) {
      const auto key = [&](Row r) {
        return std::tuple(UINT32_MAX - t.orders.get(Orders::totalprice, r).raw, t.orders.get(Orders::orderdate, r), t.orders.get(Orders::orderkey, r));
      };
      return key(a) < key(b);
    });
    Lines lines;
    for (const Row row : rows) {
      const auto custkey = t.orders.get(Orders::custkey, row);
      const auto orderkey = t.orders.get(Orders::orderkey, row);
      lines.push_back(std::format("{}|{}|{}|{}|{}|{}", t.customer.get(Customer::name, *state.customers[custkey.raw].row.value()), custkey.raw,
                                  orderkey.raw, toString(t.orders.get(Orders::orderdate, row)), toString(t.orders.get(Orders::totalprice, row)),
                                  state.orders[orderkey.raw].quantity.raw));
    }
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t quantity : {312, 313, 314, 315, 250, 200, 400}) all.push_back({quantity});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice, sum(l_quantity)::BIGINT FROM customer, orders, lineitem
WHERE o_orderkey IN (SELECT l_orderkey FROM lineitem GROUP BY l_orderkey HAVING sum(l_quantity) > {})
  AND c_custkey = o_custkey AND o_orderkey = l_orderkey
GROUP BY c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice
ORDER BY o_totalprice DESC, o_orderdate, o_orderkey LIMIT 100)", q.quantity);
  }
};
} // namespace

Query q18() { return makeQuery<Q18>(); }

} // namespace umb
