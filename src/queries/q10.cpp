// TPC-H Q10: the customers who returned the most, by lost revenue, for orders of a quarter.
#include "queries/common.h"

namespace umb {

namespace {
struct Q10 {
  static constexpr std::string_view kName = "q10";
  inline static const TpchColumns kColumns{
      Nation::nationkey, Nation::name, Customer::custkey, Customer::name, Customer::address, Customer::nationkey, Customer::phone,
      Customer::acctbal, Customer::comment, Orders::orderkey, Orders::custkey, Orders::orderdate, Lineitem::orderkey,
      Lineitem::returnflag, Lineitem::extendedprice, Lineitem::discount};
  struct Params {
    int year = 1993;
    unsigned month = 10;
  };

  struct OrderEntry {
    using Key = umb::Key<Orders>;
    EntryHeader header;
    Stored<umb::Key<Customer>, uint32_t> custkey;
  };
  struct CustomerEntry {
    using Key = umb::Key<Customer>;
    Dec<4> revenue;
    Stored<Row, uint32_t> row;
    Stored<Maybe<NationName>, uint8_t> nation;
    Stored<Flag, uint8_t> returned; // anything at all, even if it was for free
  };
  struct State {
    DenseTable<InNation<Nation>> nations;
    DenseTable<CustomerEntry> customers;
    HashTable<OrderEntry> orders;
  };

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    addNations(p, t);
    p.reserve(&State::customers, t.customer, Customer::custkey);
    p.scan(t.customer, [](auto s) {
      const auto nation = s.at(&State::nations, s[Customer::nationkey]).get(&InNation<Nation>::nation);
      const auto customer = s.at(&State::customers, s[Customer::custkey]);
      customer.set(&CustomerEntry::row, s.row());
      customer.set(&CustomerEntry::nation, nation);
    });
    p.scan(t.orders, [&](auto s) {
      s.filter(s[Orders::orderdate] >= date(q.year, q.month, 1), s[Orders::orderdate] < addMonths(q.year, q.month, 3));
      s.insert(&State::orders, s[Orders::orderkey]).set(&OrderEntry::custkey, s[Orders::custkey]);
    });
    p.scan(t.lineitem, [](auto s) {
      s.filter(s[Lineitem::returnflag] == Char{'R'});
      const auto custkey = s.lookup(&State::orders, s[Lineitem::orderkey]).get(&OrderEntry::custkey);
      const auto customer = s.at(&State::customers, custkey);
      customer[&CustomerEntry::revenue] += discountedPrice(s);
      customer.mark(&CustomerEntry::returned);
    });
  }

  static Lines result(const State& state, const Tpch& t, const Params&, WorkerPool& pool) {
    constexpr size_t kLimit = 20;
    const auto before = [](const CustomerEntry* a, const CustomerEntry* b) { // entries are in the order of their keys
      return a->revenue != b->revenue ? a->revenue > b->revenue : a < b;
    };
    using Customers = std::vector<const CustomerEntry*>;
    const auto customers = state.customers.entries();
    auto best = collect<const CustomerEntry*>(pool, customers.size(), [&](uint64_t begin, uint64_t end, Customers& found) {
      for (const CustomerEntry& c : customers.subspan(begin, end - begin))
        if (c.returned.raw && c.nation.raw) found.push_back(&c);
      sortAndLimit(found, kLimit, before);
    });
    sortAndLimit(best, kLimit, before);
    Lines lines;
    for (const CustomerEntry* c : best) {
      const Row row = c->row.value();
      lines.push_back(std::format("{}|{}|{}|{}|{}|{}|{}|{}", t.customer.get(Customer::custkey, row).raw, t.customer.get(Customer::name, row),
                                  toString(c->revenue), toString(t.customer.get(Customer::acctbal, row)), (*c->nation.value()).view(),
                                  t.customer.get(Customer::address, row), t.customer.get(Customer::phone, row),
                                  t.customer.get(Customer::comment, row)));
    }
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (unsigned month = 1; month <= 24; ++month) all.push_back({1993 + static_cast<int>(month / 12), month % 12 + 1});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT c_custkey, c_name, sum(l_extendedprice * (1 - l_discount)) AS revenue, c_acctbal, n_name, c_address, c_phone, c_comment
FROM customer, orders, lineitem, nation
WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey AND o_orderdate >= {} AND o_orderdate < {}
  AND l_returnflag = 'R' AND c_nationkey = n_nationkey
GROUP BY c_custkey, c_name, c_acctbal, c_phone, n_name, c_address, c_comment
ORDER BY revenue DESC, c_custkey LIMIT 20)", sqlDate(date(q.year, q.month, 1)), sqlDate(addMonths(q.year, q.month, 3)));
  }
};
} // namespace

Query q10() { return makeQuery<Q10>(); }

} // namespace umb
