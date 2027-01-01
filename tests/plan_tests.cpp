// Tests for plans that are data: random ones against an interpreter, and what has to be refused.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

#include "check.h"
#include "queries/program.h"
#include "queries/tiny.h"
#include "umb/compiled_plan.h"
#include "umb/memory.h"

using namespace umb;
using namespace umb::plan;

namespace {

// umb has other things with these names, for plans that are code.
using plan::Aggregate, plan::Column, plan::Filter, plan::Function, plan::HashProbe, plan::Scan;

// ---- Data -----------------------------------------------------------------------------------------

/// Random rows for every column that plans can read. One reference in eight has no partner.
struct Shop {
  template <class T>
  using Values = std::vector<T>;
  struct { Values<uint8_t> nationkey, name, regionkey; } nation;
  struct { Values<uint32_t> suppkey; Values<uint8_t> nationkey; Values<uint32_t> acctbal; } supplier;
  struct { Values<uint32_t> custkey; Values<ShortString> mktsegment; Values<uint8_t> nationkey; Values<uint32_t> acctbal; } customer;
  struct {
    Values<uint32_t> orderkey, custkey;
    Values<uint16_t> orderdate;
    Values<uint8_t> shippriority, orderstatus;
    Values<uint32_t> totalprice;
    Values<uint8_t> orderpriority;
  } orders;
  struct {
    Values<uint16_t> shipdate;
    Values<uint8_t> discount, quantity;
    Values<uint32_t> extendedprice;
    Values<uint8_t> tax, returnflag, linestatus;
    Values<uint32_t> orderkey, partkey, suppkey;
    Values<uint16_t> commitdate, receiptdate;
    Values<uint8_t> shipinstruct, shipmode;
  } lineitem;
  Tpch tables;

  Shop(size_t customers, size_t orderCount, size_t lineitems, uint64_t seed) {
    std::mt19937_64 rng(seed);
    const auto upTo = [&](uint64_t lo, uint64_t hi) { return lo + rng() % (hi - lo + 1); };
    const auto fill = [&]<class T>(Values<T>& column, size_t rows, uint64_t lo, uint64_t hi) {
      while (column.size() < rows) column.push_back(static_cast<T>(upTo(lo, hi)));
    };
    const auto keys = [&](Values<uint32_t>& column, size_t rows, uint32_t step) {
      for (size_t i = 0; i < rows; ++i) column.push_back(static_cast<uint32_t>(1 + i * step));
      std::ranges::shuffle(column, rng);
    };
    const auto refer = [&](Values<uint32_t>& column, size_t rows, const Values<uint32_t>& to) {
      for (size_t i = 0; i < rows; ++i) column.push_back(to.empty() || rng() % 8 == 0 ? static_cast<uint32_t>(rng() | 1) : to[rng() % to.size()]);
    };
    for (uint8_t i = 0; i < 25; ++i) nation.nationkey.push_back(i), nation.name.push_back(24 - i), nation.regionkey.push_back(i % 5);
    keys(supplier.suppkey, 20, 3);
    fill(supplier.nationkey, 20, 0, 24);
    fill(supplier.acctbal, 20, 0, 1'100'000);
    keys(customer.custkey, customers, 7);
    for (size_t i = 0; i < customers; ++i) customer.mktsegment.emplace_back(std::array<std::string_view, 3>{"BUILDING", "BUIL", "MACHINERY"}[rng() % 3]);
    fill(customer.nationkey, customers, 0, 24);
    fill(customer.acctbal, customers, 0, 1'100'000);
    keys(orders.orderkey, orderCount, 5);
    refer(orders.custkey, orderCount, customer.custkey);
    fill(orders.orderdate, orderCount, 0, 2557);
    fill(orders.shippriority, orderCount, 0, 0);
    fill(orders.orderstatus, orderCount, 'F', 'P');
    keys(orders.totalprice, orderCount, 11); // also unique
    fill(orders.orderpriority, orderCount, 0, 4);
    fill(lineitem.shipdate, lineitems, 0, 2557);
    fill(lineitem.discount, lineitems, 0, 10);
    fill(lineitem.quantity, lineitems, 1, 50);
    fill(lineitem.extendedprice, lineitems, 0, 10'495'000);
    fill(lineitem.tax, lineitems, 0, 8);
    fill(lineitem.returnflag, lineitems, 'A', 'R');
    fill(lineitem.linestatus, lineitems, 'F', 'O');
    refer(lineitem.orderkey, lineitems, orders.orderkey);
    fill(lineitem.partkey, lineitems, 1, 100);
    refer(lineitem.suppkey, lineitems, supplier.suppkey);
    fill(lineitem.commitdate, lineitems, 0, 2557);
    fill(lineitem.receiptdate, lineitems, 0, 2557);
    fill(lineitem.shipinstruct, lineitems, 0, 3);
    fill(lineitem.shipmode, lineitems, 0, 6);
    look();
  }
  Shop(const Shop&) = delete;
  std::array<TableData, kTables.size()> data() const { return tableData(tables); }

  /// After a change of the values.
  void look() {
    const auto &n = nation;
    const auto &s = supplier;
    const auto &c = customer;
    const auto &o = orders;
    const auto &l = lineitem;
    tables.nation = TableView<Nation>::check({n.nationkey.data(), n.name.data(), n.regionkey.data()}, n.nationkey.size());
    tables.supplier = TableView<Supplier>::check({s.suppkey.data(), nullptr, nullptr, s.nationkey.data(), nullptr, s.acctbal.data(), nullptr}, s.suppkey.size());
    tables.customer = TableView<Customer>::check({c.custkey.data(), c.mktsegment.data(), nullptr, nullptr, c.nationkey.data(), nullptr, c.acctbal.data(), nullptr},
                                                 c.custkey.size());
    tables.orders = TableView<Orders>::check({o.orderkey.data(), o.custkey.data(), o.orderdate.data(), o.shippriority.data(), o.orderstatus.data(),
                                              o.totalprice.data(), o.orderpriority.data(), nullptr}, o.orderkey.size());
    tables.lineitem = TableView<Lineitem>::check({l.shipdate.data(), l.discount.data(), l.quantity.data(), l.extendedprice.data(), l.tax.data(), l.returnflag.data(),
                                                  l.linestatus.data(), l.orderkey.data(), l.partkey.data(), l.suppkey.data(), l.commitdate.data(),
                                                  l.receiptdate.data(), l.shipinstruct.data(), l.shipmode.data()}, l.shipdate.size());
  }
};

// ---- The meaning of a plan, row by row ------------------------------------------------------------

using Rows = std::vector<std::vector<std::optional<uint64_t>>>; // raw values

/// Follows plan.h literally and knows nothing of pipelines, layouts or ranges.
class Interpreter {
public:
  Interpreter(const Plan& plan, const Tpch& tables) : plan_(plan), tables_(tableData(tables)) {}

  Rows run() const {
    const auto& output = std::get<Output>(plan_.nodes[plan_.output.index]);
    const auto* top = std::get_if<TopK>(&plan_.nodes[output.input.index]);
    std::vector<Group> groups = groupsOf(top ? top->input : output.input);
    if (top) {
      const auto keys = std::span(plan_.sortKeys).subspan(top->order.first, top->order.count);
      std::ranges::stable_sort(groups, [&](const Group& a, const Group& b) {
        for (const SortKey& k : keys)
          if (const auto x = valueOf(k.column, a), y = valueOf(k.column, b); x != y) return k.descending ? x > y : x < y;
        return false;
      });
      if (groups.size() > top->limit) groups.resize(top->limit);
    }
    Rows rows;
    for (const Group& g : groups) {
      auto& row = rows.emplace_back();
      for (ColumnId c : std::span(plan_.columnLists).subspan(output.columns.first, output.columns.count)) row.push_back(valueOf(c, g));
    }
    return rows;
  }

private:
  /// A row that the joins have put together: where each scan is and what each probe has found.
  struct Row {
    std::map<uint32_t, uint64_t> position;
    std::map<uint32_t, std::shared_ptr<const Row>> entry;
  };
  struct Group {
    std::vector<uint64_t> keys;
    std::shared_ptr<const Row> entry;
    std::vector<Row> rows;
  };

  const Node& node(NodeId id) const { return plan_.nodes[id.index]; }
  std::span<const ExprId> list(List<ExprId> l) const { return std::span(plan_.exprLists).subspan(l.first, l.count); }

  std::array<uint64_t, 2> words(ExprId id, const Row& row) const {
    const Expr& e = plan_.exprs[id.index];
    if (const auto* c = std::get_if<Constant>(&e)) return c->raw;
    if (const auto* r = std::get_if<ColumnRef>(&e)) return words(r->column, row);
    const Binary& b = std::get<Binary>(e);
    const auto x = words(b.a, row), y = words(b.b, row);
    switch (b.op) {
    case BinaryOp::Add: return {x[0] + y[0]};
    case BinaryOp::Sub: return {x[0] - y[0]};
    case BinaryOp::Mul: return {x[0] * y[0]};
    case BinaryOp::Less: return {x[0] < y[0]};
    case BinaryOp::LessEqual: return {x[0] <= y[0]};
    case BinaryOp::Equal: return {x == y};
    case BinaryOp::NotEqual: return {x != y};
    default: std::abort(); // see typed_plan_tests.cpp
    }
    std::abort();
  }
  std::array<uint64_t, 2> words(ColumnId id, const Row& row) const {
    const plan::Column& c = plan_.columns[id.index];
    if (const auto* t = std::get_if<TableColumn>(&c.value)) {
      const uint32_t table = std::get<Scan>(node(c.node)).table;
      const size_t bytes = kTables[table].columns[t->index].bytes;
      std::array<uint64_t, 2> value{};
      std::memcpy(&value, static_cast<const std::byte*>(tables_[table].columns[t->index]) + row.position.at(c.node.index) * bytes, bytes);
      return value;
    }
    if (const auto* v = std::get_if<Computed>(&c.value)) return words(v->value, row);
    return words(std::get<FromEntry>(c.value).kept, *row.entry.at(c.node.index));
  }

  std::vector<Row> rowsOf(NodeId id) const {
    std::vector<Row> rows;
    if (const auto* scan = std::get_if<Scan>(&node(id))) {
      for (uint64_t i = 0; i < tables_[scan->table].rows; ++i) rows.push_back({{{id.index, i}}, {}});
      return rows;
    }
    if (const auto* project = std::get_if<Project>(&node(id))) return rowsOf(project->input);
    if (const auto* filter = std::get_if<Filter>(&node(id))) {
      rows = rowsOf(filter->input);
      std::erase_if(rows, [&](const Row& r) { return std::ranges::any_of(list(filter->predicates), [&](ExprId p) { return !words(p, r)[0]; }); });
      return rows;
    }
    const auto& probe = std::get<HashProbe>(node(id));
    const auto table = tableOf(probe.build);
    for (Row& r : rowsOf(probe.input))
      if (const auto e = table.find(words(list(probe.keys)[0], r)[0]); e != table.end()) r.entry[id.index] = e->second, rows.push_back(std::move(r));
    return rows;
  }
  std::map<uint64_t, std::shared_ptr<const Row>> tableOf(NodeId id) const {
    const auto& build = std::get<HashBuild>(node(id));
    std::map<uint64_t, std::shared_ptr<const Row>> table;
    for (const Row& r : rowsOf(build.input)) check(table.emplace(words(list(build.keys)[0], r)[0], std::make_shared<Row>(r)).second, "keys are unique");
    return table;
  }

  std::vector<Group> groupsOf(NodeId id) const {
    source_ = id;
    std::map<std::vector<uint64_t>, Group> groups;
    if (const auto* join = std::get_if<GroupJoin>(&node(id))) {
      const auto table = tableOf(join->build);
      for (Row& r : rowsOf(join->input)) {
        const uint64_t key = words(list(join->keys)[0], r)[0];
        const auto e = table.find(key);
        if (e == table.end()) continue;
        r.entry[id.index] = e->second;
        Group& g = groups[{key}];
        g.entry = e->second;
        g.rows.push_back(std::move(r));
      }
    } else {
      const auto keys = list(std::get<Aggregate>(node(id)).keys);
      if (keys.empty()) groups[{}];
      for (Row& r : rowsOf(std::get<Aggregate>(node(id)).input)) {
        std::vector<uint64_t> key;
        for (ExprId k : keys) key.push_back(words(k, r)[0]);
        Group& g = groups[key];
        g.keys = key;
        g.rows.push_back(std::move(r));
      }
    }
    std::vector<Group> all;
    for (auto& [key, g] : groups) all.push_back(std::move(g));
    return all;
  }

  std::optional<uint64_t> valueOf(ColumnId id, const Group& g) const {
    const plan::Column& c = plan_.columns[id.index];
    if (const auto* key = std::get_if<GroupKey>(&c.value)) return g.keys[key->index];
    if (const auto* kept = std::get_if<FromEntry>(&c.value)) return words(kept->kept, *g.entry)[0];
    const auto& aggregated = std::get<Aggregated>(c.value);
    if (aggregated.function == plan::Function::CountRows) return g.rows.size();
    if (g.rows.empty()) return {};
    unsigned __int128 sum = 0;
    for (const Row& r : g.rows) sum += words(aggregated.argument, r)[0];
    check(!(sum >> 64), "the sums of random plans are small enough");
    if (aggregated.function == plan::Function::Sum) return static_cast<uint64_t>(sum);
    return std::bit_cast<uint64_t>(static_cast<double>(static_cast<uint64_t>(sum)) / static_cast<double>(g.rows.size()) / std::pow(10.0, scaleOf(aggregated.argument)));
  }
  unsigned scaleOf(ExprId id) const {
    const Expr& e = plan_.exprs[id.index];
    if (const auto* c = std::get_if<Constant>(&e)) return c->type.scale;
    if (const auto* b = std::get_if<Binary>(&e)) return b->op == BinaryOp::Mul ? scaleOf(b->a) + scaleOf(b->b) : scaleOf(b->a);
    const plan::Column* c = &plan_.columns[std::get<ColumnRef>(e).column.index];
    while (const auto* kept = std::get_if<FromEntry>(&c->value)) c = &plan_.columns[kept->kept.index];
    if (const auto* v = std::get_if<Computed>(&c->value)) return scaleOf(v->value);
    return kTables[std::get<Scan>(node(c->node)).table].columns[std::get<TableColumn>(c->value).index].type.scale;
  }

  const Plan& plan_;
  const std::array<TableData, kTables.size()> tables_;
  mutable NodeId source_;
};

Rows rowsOf(const Result& result) {
  Rows rows;
  for (const Batch& b : result.batches)
    for (uint64_t r = 0; r < b.rows(); ++r) {
      auto& row = rows.emplace_back();
      for (size_t c = 0; c < result.types.size(); ++c) row.push_back(b.isNull(c, r) ? std::nullopt : std::optional(b.column(c)[r]));
    }
  return rows;
}

// ---- Random plans ---------------------------------------------------------------------------------

/// Filters, projections, joins, keys, aggregates, their order and their number are all up to chance.
class RandomPlan {
public:
  RandomPlan(Plan& plan, uint64_t seed) : plan_(plan), b_(plan), rng_(seed) {}

  /// Returns whether the order of the result is defined.
  bool make() {
    const auto nation = b_.scan<Nation>();
    Stream nations{nation};
    filter(nations, {[&] { return nation[Nation::regionkey] <= Key<Region>{pick(5)}; }, [&] { return nation[Nation::name] != NationName::at(pick(25)); }});
    const NodeId nationTable = b_.hashBuild(nations.node, nation[Nation::nationkey]);
    const ColumnId nationName = b_.computed(nationTable, nation[Nation::name]);

    const auto customer = b_.scan<Customer>();
    Stream customers{customer};
    filter(customers, {[&] { return customer[Customer::mktsegment] == ShortString(chance(2) ? "BUILDING" : "BUIL"); },
                       [&] { return customer[Customer::acctbal] > Balance{pick(1'000'000)}; }});
    if (chance(2)) {
      customers.node = b_.hashProbe(customers.node, nationTable, customer[Customer::nationkey]);
      customers.small.push_back(b_.value(b_.fromEntry(customers.node, nationName)));
    }
    customers.small.push_back(customer[Customer::nationkey]);
    customers.others.push_back(customer[Customer::acctbal]);
    const NodeId customerTable = b_.hashBuild(customers.node, customer[Customer::custkey]);

    const auto order = b_.scan<Orders>();
    Stream orders{order};
    orders.decimals = {{order[Orders::totalprice], 4e9}};
    orders.small = {order[Orders::orderpriority], order[Orders::orderstatus], order[Orders::shippriority]};
    orders.others = {order[Orders::orderdate], order[Orders::custkey]};
    filter(orders, {[&] { return order[Orders::orderdate] < Date{pick(2600)}; }, [&] { return order[Orders::orderpriority] >= Priority::at(pick(4)); },
                    [&] { return order[Orders::totalprice] > Dec<2>{pick(4000)}; }});
    if (chance(2)) join(orders, customers, customerTable, order[Orders::custkey]);
    project(orders);
    const Value orderkey = order[Orders::orderkey];
    const NodeId orderTable = b_.hashBuild(orders.node, orderkey);
    orders.others.push_back(orderkey);

    const auto supplier = b_.scan<Supplier>();
    Stream suppliers{supplier};
    suppliers.node = b_.hashProbe(supplier, nationTable, supplier[Supplier::nationkey]);
    suppliers.small = {b_.value(b_.fromEntry(suppliers.node, nationName)), supplier[Supplier::nationkey]};
    const NodeId supplierTable = b_.hashBuild(suppliers.node, supplier[Supplier::suppkey]);

    const auto line = b_.scan<Lineitem>();
    Stream lines{line};
    const Value price = line[Lineitem::extendedprice], discount = line[Lineitem::discount], tax = line[Lineitem::tax];
    lines.decimals = {{price, 1e7}, {discount, 10}, {tax, 8}, {line[Lineitem::quantity], 50}, {1.00_dec - discount, 100}, {1.00_dec + tax, 108}, {discount + tax, 18}};
    lines.small = {line[Lineitem::returnflag], line[Lineitem::linestatus], line[Lineitem::shipmode], tax, discount};
    filter(lines, {[&] { return line[Lineitem::shipdate] >= Date{pick(2000)}; }, [&] { return line[Lineitem::shipdate] < Date{600 + pick(2200)}; },
                   [&] { return discount != Dec<2>{pick(11)}; }, [&] { return line[Lineitem::quantity] <= Dec<0>{10 + pick(50)}; },
                   [&] { return line[Lineitem::shipmode] < Shipmode::at(1 + pick(6)); }, [&] { return line[Lineitem::commitdate] <= line[Lineitem::receiptdate]; },
                   [&] { return price * discount > Dec<4>{pick(30'000'000)}; }});
    project(lines);
    if (chance(3)) join(lines, suppliers, supplierTable, line[Lineitem::suppkey]);
    const bool grouping = chance(2);
    if (!grouping && chance(2)) join(lines, orders, orderTable, line[Lineitem::orderkey]);
    filter(lines, {[&] { return discount + tax <= Dec<2>{4 + pick(14)}; }});

    std::vector<ColumnId> results;
    std::vector<SortKey> unique; // columns that tell all rows apart
    NodeId source;
    if (grouping) {
      source = b_.groupJoin(lines.node, orderTable, line[Lineitem::orderkey]);
      const auto add = [&](Value v) { results.push_back(b_.fromEntry(source, b_.computed(orderTable, v))); };
      for (Value v : orders.small) if (chance(2)) add(v);
      for (Value v : orders.others) if (chance(2)) add(v);
      for (const Decimal& d : orders.decimals) if (chance(3)) add(d.value);
      unique.push_back({b_.fromEntry(source, b_.computed(orderTable, orderkey)), chance(2)});
      // what the entry keeps can be aggregated, too
      if (chance(3)) lines.decimals.push_back({b_.value(b_.fromEntry(source, b_.computed(orderTable, order[Orders::totalprice]))), 4e9});
    } else {
      std::vector<Value> keys;
      for (uint64_t n = pick(4); n && !lines.small.empty(); --n) {
        const size_t i = pick(lines.small.size());
        keys.push_back(lines.small[i]);
        lines.small.erase(lines.small.begin() + static_cast<ptrdiff_t>(i));
      }
      source = b_.aggregate(lines.node, keys);
      for (uint32_t i = 0; i < keys.size(); ++i) {
        results.push_back(b_.groupKey(source, i));
        unique.push_back({results.back(), chance(2)});
      }
    }
    for (uint64_t n = pick(6) + results.empty(); n; --n) {
      const Value v = decimal(lines).value;
      results.push_back(chance(4) ? b_.countRows(source) : chance(3) ? b_.average(source, v) : b_.sum(source, v));
    }
    std::ranges::shuffle(results, rng_);

    const bool top = chance(2);
    NodeId last = source;
    if (top) {
      std::vector<SortKey> order;
      for (ColumnId c : results) if (chance(3)) order.push_back({c, chance(2)});
      order.insert(order.end(), unique.begin(), unique.end());
      last = b_.topK(source, std::array{0u, 1u, 7u, 10'000u}[pick(4)], order);
    }
    b_.output(last, results);
    return top || !grouping;
  }

private:
  struct Decimal {
    Value value;
    double largest;
  };
  struct Stream {
    NodeId node;
    std::vector<Decimal> decimals = {};
    std::vector<Value> small = {}, others = {}; // values that can be group keys, and those that cannot
  };
  uint64_t pick(uint64_t n) { return rng_() % n; }
  bool chance(uint64_t n) { return pick(n) == 0; }

  void filter(Stream& s, std::vector<std::function<Value()>> predicates) {
    std::vector<Value> chosen;
    for (const auto& p : predicates) if (chance(3)) chosen.push_back(p());
    if (chosen.empty() && chance(2)) return;
    std::ranges::shuffle(chosen, rng_);
    s.node = b_.filter(s.node, chosen);
  }
  /// One of the values, or a product or, if the scales are the same, a sum of two.
  Decimal decimal(const Stream& s) {
    const Decimal &x = s.decimals[pick(s.decimals.size())], &y = s.decimals[pick(s.decimals.size())];
    if (chance(2) || x.largest * y.largest > 1e13) return x;
    return {x.value * y.value, x.largest * y.largest};
  }
  void project(Stream& s) {
    if (chance(2)) return;
    s.node = b_.project(s.node);
    std::vector<Decimal> added;
    for (uint64_t n = pick(3); n; --n) {
      const Decimal d = decimal(s);
      added.push_back({b_.value(b_.computed(s.node, d.value)), d.largest});
    }
    s.decimals.insert(s.decimals.end(), added.begin(), added.end());
  }
  void join(Stream& s, const Stream& with, NodeId build, Value key) {
    s.node = b_.hashProbe(s.node, build, key);
    const auto fetch = [&](Value v) { return b_.value(b_.fromEntry(s.node, b_.computed(build, v))); };
    for (const Decimal& d : with.decimals) s.decimals.push_back({fetch(d.value), d.largest});
    for (Value v : with.small) s.small.push_back(fetch(v));
    for (Value v : with.others) s.others.push_back(fetch(v));
  }

  Plan& plan_;
  Builder b_;
  std::mt19937_64 rng_;
};

/// A plan with the tables that it is for.
struct Runnable {
  const Tpch* tables = nullptr;
  std::unique_ptr<CompiledPlan> plan = nullptr;
  Result run(WorkerPool& pool = WorkerPool::serial()) const { return plan->run(tableData(*tables), pool); }
};

/// The compiler gets a plan in memory that is overwritten before the code runs, so nothing may refer to it.
Runnable compileAndForget(Compiler& compiler, const Tpch& tables, Strategy strategy, const std::function<void(Plan&)>& make) {
  std::vector<std::byte> memory(1 << 16);
  Runnable compiled{&tables};
  {
    std::pmr::monotonic_buffer_resource resource(memory.data(), memory.size(), std::pmr::null_memory_resource());
    Plan plan(&resource);
    make(plan);
    compiled.plan = std::make_unique<CompiledPlan>(compiler, plan, tableData(tables), strategy);
  }
  std::ranges::fill(memory, std::byte{0xa5});
  return compiled;
}

void testRandomPlans(Strategy strategy, WorkerPool& pool) {
  const Shop shop(60, 400, 3000, 7), large(300, 12'000, 40'000, 8), empty(0, 0, 0, 9);
  Compiler compiler;
  size_t found = 0, shared = 0;
  constexpr uint64_t kPlans = 150;
  for (uint64_t seed = 0; seed < kPlans; ++seed) {
    const Tpch& tables = (seed % 25 == 3 ? empty : seed % 25 == 4 ? large : shop).tables;
    Plan plan;
    const bool ordered = RandomPlan(plan, seed).make();
    const Runnable compiled = compileAndForget(compiler, tables, strategy, [&](Plan& p) { RandomPlan(p, seed).make(); });
    Rows want = Interpreter(plan, tables).run();
    found += want.size();
    if (!ordered) std::ranges::sort(want);
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      Rows got = rowsOf(compiled.run(*p));
      if (!ordered) std::ranges::sort(got);
      check(got == want, std::format("random plan {} with {} workers", seed, p->size()));
    }
    std::map<uint32_t, int> users;
    uint64_t filled = 0, updated = 0, released = 0;
    for (const Stage& s : compiled.plan->stages()) {
      for (const TableUse& u : s.uses) {
        ++users[u.table];
        (u.access == Access::Write ? filled : updated) |= uint64_t{u.access != Access::Read} << u.table;
      }
      check(!(released & s.releases), "a table is given back once");
      released |= s.releases;
    }
    filled &= ~(uint64_t{1} << (compiled.plan->stages().size() - 1)); // groups are the result
    check(released == (filled & ~updated), std::format("random plan {}: all tables but that of the result are given back", seed));
    for (const auto& [table, n] : users) shared += n > 2;
  }
  check(found > 1000 && shared > 5, std::format("random plans: {} rows, {} tables with several readers", found, shared));
}

// ---- Changes while the program runs ---------------------------------------------------------------

/// One function makes all these plans. What differs is data, such as a user could have typed.
void testChangedPlans(Strategy strategy, WorkerPool& pool) {
  const Shop shop(60, 400, 3000, 17);
  const auto& l = shop.lineitem;
  struct Request {
    std::vector<uint32_t> columns; // to multiply
    std::vector<std::tuple<uint32_t, BinaryOp, uint64_t>> predicates;
    std::vector<plan::Function> functions;
  };
  const std::vector<Request> requests{
      {{Lineitem::extendedprice.index, Lineitem::discount.index}, {{Lineitem::quantity.index, BinaryOp::Less, 24}}, {plan::Function::Sum}},
      {{Lineitem::extendedprice.index}, {{Lineitem::quantity.index, BinaryOp::Less, 24}}, {plan::Function::Sum}},
      {{Lineitem::extendedprice.index}, {{Lineitem::tax.index, BinaryOp::Equal, 3}}, {plan::Function::Sum}},
      {{Lineitem::extendedprice.index}, {{Lineitem::tax.index, BinaryOp::Equal, 3}}, {plan::Function::CountRows, plan::Function::Average, plan::Function::Sum}},
      {{Lineitem::quantity.index}, {}, {plan::Function::Average}},
      {{Lineitem::quantity.index}, {{Lineitem::tax.index, BinaryOp::Equal, 99}}, {plan::Function::Average, plan::Function::CountRows, plan::Function::Sum}}};
  const auto value = [&](uint32_t column, size_t row) -> uint64_t {
    if (column == Lineitem::extendedprice.index) return l.extendedprice[row];
    return (column == Lineitem::discount.index ? l.discount : column == Lineitem::quantity.index ? l.quantity : l.tax)[row];
  };
  Compiler compiler;
  for (const Request& q : requests) {
    unsigned scale = 0;
    for (uint32_t c : q.columns) scale += kTables[kTableNumber<Lineitem>].columns[c].type.scale;
    const auto compiled = compileAndForget(compiler, shop.tables, strategy, [&](Plan& plan) {
      const NodeId scan = plan.add(Scan{kTableNumber<Lineitem>});
      const auto column = [&](uint32_t c) { return plan.add(Expr(ColumnRef{plan.add(plan::Column{scan, TableColumn{c}})})); };
      std::vector<ExprId> predicates;
      for (const auto& [c, op, constant] : q.predicates)
        predicates.push_back(plan.add(Expr(Binary{op, column(c), plan.add(Expr(Constant{kTables[kTableNumber<Lineitem>].columns[c].type, {constant}}))})));
      ExprId product = column(q.columns[0]);
      for (size_t i = 1; i < q.columns.size(); ++i) product = plan.add(Expr(Binary{BinaryOp::Mul, product, column(q.columns[i])}));
      const NodeId total = plan.add(Aggregate{plan.add(Filter{scan, plan.list(predicates)}), {}});
      std::vector<ColumnId> columns;
      for (plan::Function f : q.functions) columns.push_back(plan.add(plan::Column{total, Aggregated{f, f == plan::Function::CountRows ? ExprId{} : product}}));
      plan.output = plan.add(Output{total, plan.list(columns)});
    });
    uint64_t sum = 0, rows = 0;
    for (size_t i = 0; i < l.shipdate.size(); ++i) {
      if (!std::ranges::all_of(q.predicates, [&](const auto& p) {
            const uint64_t v = value(std::get<0>(p), i), c = std::get<2>(p);
            return std::get<1>(p) == BinaryOp::Less ? v < c : v == c;
          })) continue;
      uint64_t product = 1;
      for (uint32_t c : q.columns) product *= value(c, i);
      sum += product, ++rows;
    }
    const Result result = compiled.run(pool);
    check(result.rows() == 1 && result.types.size() == q.functions.size(), "a single row");
    for (size_t i = 0; i < q.functions.size(); ++i) {
      if (q.functions[i] == plan::Function::CountRows) {
        check(result.column<Count>(i)[0] == Count{rows}, "changed plan: count");
      } else if (q.functions[i] == plan::Function::Average) {
        const auto got = result.column<double>(i)[0];
        check(got.has_value() == (rows > 0) && (!rows || std::abs(*got * std::pow(10, scale) * static_cast<double>(rows) / static_cast<double>(sum) - 1) < 1e-12),
              "changed plan: average");
      } else {
        check(result.types[i] == Type{.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(scale)}, "changed plan: the scale of a product");
        const Batch& b = result.batches[0];
        check(rows ? !b.isNull(i, 0) && b.column(i)[0] == sum : b.isNull(i, 0), "changed plan: sum");
      }
    }
  }
}

// ---- Code -----------------------------------------------------------------------------------------

/// The plans as data against the handwritten ones.
void testPlanCode(Strategy strategy) {
  const TinyTpch tiny;
  Compiler compiler;
  std::vector<uint32_t> code;
  std::vector<size_t> operations; // how often each instruction of the IR occurs in each pipeline
  compiler.onCompile = [&](const char*, const ir::Function& fn) {
    const auto last = compiler.lastCode();
    code.insert(code.end(), last.begin(), last.end());
    std::array<size_t, static_cast<size_t>(ir::Op::Max) + 1> counts{};
    for (const ir::Inst& i : fn.insts())
      if (i.op != ir::Op::Const && (i.uses || i.op >= ir::Op::Filter)) ++counts[static_cast<size_t>(i.op)];
    operations.insert(operations.end(), counts.begin(), counts.end());
  };
  for (const Query& query : planQueries()) {
    const auto name = query.name.substr(0, query.name.find('-'));
    if (name != "q1" && name != "q3" && name != "q6") continue; // the others lay out their tables and groups differently
    const Query& byHand = *std::ranges::find(tpchQueries(), name, &Query::name);
    byHand.compile(compiler, tiny.view(), strategy, 0);
    const auto wantCode = std::exchange(code, {});
    const auto wantOperations = std::exchange(operations, {});
    query.compile(compiler, tiny.view(), strategy, 0);
    // The order of independent instructions can differ, but not how many there are.
    check(name == "q6" ? code == wantCode : code.size() == wantCode.size(), std::format("the code of {}", query.name));
    check(operations == wantOperations, std::format("the IR of {}", query.name));
    code.clear(), operations.clear();
  }
}

/// What nobody uses costs nothing, and what is used twice is computed once.
void testUnusedColumns(Strategy strategy) {
  const TinyTpch tiny;
  Compiler compiler;
  std::vector<std::string> irs;
  compiler.onCompile = [&](const char*, const ir::Function& fn) { irs.push_back(fn.dump()); };
  const auto make = [](bool extra) {
    return [extra](Plan& plan) {
      Builder b(plan);
      const auto order = b.scan<Orders>();
      const NodeId orders = b.hashBuild(order, order[Orders::orderkey]);
      const auto line = b.scan<Lineitem>();
      NodeId lines = line;
      const Value revenue = line[Lineitem::extendedprice] * (1.00_dec - line[Lineitem::discount]);
      if (extra) {
        lines = b.project(lines);
        b.computed(lines, revenue * line[Lineitem::tax]);
        b.computed(orders, order[Orders::totalprice]);
      }
      const NodeId sales = b.groupJoin(lines, orders, line[Lineitem::orderkey]);
      const ColumnId sum = b.sum(sales, revenue), key = b.fromEntry(sales, b.computed(orders, order[Orders::orderkey]));
      if (extra) b.sum(sales, line[Lineitem::quantity]), b.average(sales, line[Lineitem::tax]);
      b.output(sales, extra ? std::vector{key, sum, b.average(sales, revenue)} : std::vector{key, sum});
    };
  };
  compileAndForget(compiler, tiny.view(), strategy, make(false));
  const auto plain = std::exchange(irs, {});
  compileAndForget(compiler, tiny.view(), strategy, make(true));
  check(irs == plain && irs.size() == 2, "columns that nobody uses change nothing");
  check(irs[0].contains("24 bytes") == false && irs[0].contains("insert [frame+0], 32 bytes"), "an entry has the key, a sum and a count: " + irs[0]);
}

/// A column with only one possible value is not read, neither from the table nor from an entry.
void testConstantColumns(Strategy strategy) {
  const TinyTpch tiny;
  Compiler compiler;
  size_t reads = 0;
  compiler.onCompile = [&](const char*, const ir::Function& fn) { reads = static_cast<size_t>(std::ranges::count(fn.insts(), ir::Op::Field, &ir::Inst::op)); };
  for (const bool constant : {false, true}) {
    compileAndForget(compiler, tiny.view(), strategy, [&](Plan& plan) {
      Builder b(plan);
      const auto order = b.scan<Orders>();
      const auto line = b.scan<Lineitem>();
      const NodeId orders = b.hashBuild(order, order[Orders::orderkey]);
      const NodeId probe = b.hashProbe(line, orders, line[Lineitem::orderkey]);
      const NodeId groups = b.aggregate(probe, {b.value(b.fromEntry(probe, b.computed(orders, constant ? order[Orders::shippriority] : order[Orders::orderpriority])))});
      b.output(groups, {b.groupKey(groups, 0), b.countRows(groups)});
    });
    check(reads == !constant, std::format("{} reads of a {} field", reads, constant ? "constant" : "usual"));
  }
}

// ---- What is refused -------------------------------------------------------------------------------

void testRefusedPlans(Strategy strategy) {
  const TinyTpch tiny;
  Compiler compiler;
  size_t published = 0;
  compiler.onCompile = [&](const char*, const ir::Function&) { ++published; };
  const auto refuses = [&](std::string_view why, const std::function<void(Plan&, Builder&)>& make, std::source_location at = std::source_location::current()) {
    Plan plan;
    Builder b(plan);
    make(plan, b);
    published = 0;
    try {
      const CompiledPlan compiled(compiler, plan, tiny.data(), strategy);
      check(false, std::format("a plan was not refused: {}", why), at);
    } catch (const ir::CompileError& e) {
      check(std::string_view(e.what()).contains(why), std::format("refused for another reason than '{}': {}", why, e.what()), at);
    }
    check(published == 0, std::format("no code is made: {}", why), at);
  };
  /// A plan that is fine, except for what f does to its parts.
  struct Parts {
    Plan& plan;
    Builder& b;
    Builder::ScanOf<Customer> customer;
    Builder::ScanOf<Orders> order;
    Builder::ScanOf<Lineitem> line;
    NodeId customers, probe, orders, late, sales;
    ColumnId orderkey, revenue;
  };
  const auto broken = [](const std::function<void(Parts&)>& f) {
    return [f](Plan& plan, Builder& b) {
      Parts p{plan, b, b.scan<Customer>(), b.scan<Orders>(), b.scan<Lineitem>(), {}, {}, {}, {}, {}, {}, {}};
      p.customers = b.hashBuild(p.customer, p.customer[Customer::custkey]);
      p.probe = b.hashProbe(p.order, p.customers, p.order[Orders::custkey]);
      p.orders = b.hashBuild(p.probe, p.order[Orders::orderkey]);
      p.late = b.filter(p.line, {p.line[Lineitem::shipdate] > Date{1}});
      p.sales = b.groupJoin(p.late, p.orders, p.line[Lineitem::orderkey]);
      p.orderkey = b.fromEntry(p.sales, b.computed(p.orders, p.order[Orders::orderkey]));
      p.revenue = b.sum(p.sales, p.line[Lineitem::extendedprice]);
      b.output(p.sales, {p.orderkey, p.revenue});
      f(p);
    };
  };
  const auto node = []<class T>(Parts& p, NodeId id, std::type_identity<T>) -> T& { return std::get<T>(p.plan.nodes[id.index]); };
  const auto filters = [&](const std::function<Value(Parts&)>& predicate) {
    return broken([=](Parts& p) { node(p, p.sales, std::type_identity<GroupJoin>()).input = p.b.filter(p.late, {predicate(p)}); });
  };
  const auto sums = [&](const std::function<Value(Parts&)>& argument) {
    return broken([=](Parts& p) { p.b.output(p.sales, {p.b.sum(p.sales, argument(p))}); });
  };
  {
    Plan plan;
    Builder b(plan);
    broken([](Parts&) {})(plan, b);
    check(CompiledPlan(compiler, plan, tiny.data(), strategy).run(tiny.data()).rows() > 0 && published == 3, "the plan is fine before it is broken");
  }

  // Cycles.
  refuses("needs its own result", broken([&](Parts& p) { node(p, p.probe, std::type_identity<HashProbe>()).build = p.orders; }));
  refuses("needs its own result", broken([&](Parts& p) { // two tables that need each other
    node(p, p.customers, std::type_identity<HashBuild>()).input = p.b.hashProbe(p.customer, p.orders, p.order[Orders::orderkey]);
  }));
  refuses("needs its own result", broken([&](Parts& p) { node(p, p.late, std::type_identity<Filter>()).input = p.late; }));
  refuses("needs its own result", broken([&](Parts& p) { node(p, p.late, std::type_identity<Filter>()).input = p.sales; }));
  refuses("computed from itself", broken([&](Parts& p) {
    const NodeId project = p.b.project(p.late);
    const ColumnId c = p.b.computed(project, p.line[Lineitem::tax]);
    p.plan.columns[c.index].value = Computed{p.b.value(c).id()};
    node(p, p.sales, std::type_identity<GroupJoin>()).input = project;
    p.b.output(p.sales, {p.b.sum(p.sales, p.b.value(c))});
  }));

  // Joins that make no sense.
  refuses("looks for a key of orders in a table with a key of customer", broken([&](Parts& p) { node(p, p.probe, std::type_identity<HashProbe>()).keys = p.plan.list(std::array{p.order[Orders::orderkey].id()}); }));
  refuses("looks for a key of part in a table with a key of orders", broken([&](Parts& p) { node(p, p.sales, std::type_identity<GroupJoin>()).keys = p.plan.list(std::array{p.line[Lineitem::partkey].id()}); }));
  refuses("needs a hash build to look into, not a filter", broken([&](Parts& p) { node(p, p.probe, std::type_identity<HashProbe>()).build = p.b.filter(p.customer, {}); }));
  refuses("needs a hash build to look into, not a aggregate", broken([&](Parts& p) { node(p, p.probe, std::type_identity<HashProbe>()).build = p.b.aggregate(p.customer); }));
  refuses("do not keep column", broken([&](Parts& p) { // what another table keeps
    p.b.output(p.sales, {p.b.fromEntry(p.sales, p.b.computed(p.customers, p.customer[Customer::nationkey]))});
  }));
  refuses("do not keep column", broken([&](Parts& p) { p.b.output(p.sales, {p.b.fromEntry(p.sales, p.b.sum(p.sales, p.line[Lineitem::tax]))}); }));

  // Columns where they are not available.
  refuses("is not available here", filters([](Parts& p) { return p.order[Orders::orderdate] > Date{1}; }));
  refuses("is not available here", filters([](Parts& p) { return p.b.value(p.b.fromEntry(p.probe, p.b.computed(p.customers, p.customer[Customer::nationkey]))) == Key<Nation>{1}; }));
  refuses("is not available here", filters([](Parts& p) { return p.b.value(p.orderkey) > Key<Orders>{1}; })); // found only later
  refuses("is not available here", filters([](Parts& p) { return p.b.value(p.revenue) > Dec<2>{1}; }));
  refuses("is not available here", filters([](Parts& p) { return p.b.value(p.b.computed(p.b.project(p.late), p.line[Lineitem::tax])) > Dec<2>{1}; })); // not in the pipeline
  refuses("is not available here", broken([&](Parts& p) { // columns of a project do not see each other
    const NodeId project = p.b.project(p.late);
    const Value twice = p.b.value(p.b.computed(project, p.line[Lineitem::tax] + p.line[Lineitem::tax]));
    node(p, p.sales, std::type_identity<GroupJoin>()).input = project;
    p.b.output(p.sales, {p.b.sum(p.sales, p.b.value(p.b.computed(project, twice + twice)))});
  }));
  refuses("is not available here", sums([](Parts& p) { return p.b.value(p.revenue); }));
  refuses("is not available here", sums([](Parts& p) { return p.order[Orders::totalprice]; }));
  refuses("is not available here", broken([&](Parts& p) { p.b.output(p.sales, {p.b.fromEntry(p.sales, p.b.computed(p.orders, p.line[Lineitem::tax]))}); }));
  refuses("is not in the rows of node", broken([](Parts& p) { p.b.output(p.sales, {p.plan.add(plan::Column{p.line, TableColumn{Lineitem::tax.index}})}); }));
  refuses("is not in the rows of node", broken([](Parts& p) { p.b.output(p.b.topK(p.sales, 3, {{p.b.countRows(p.customers)}}), {p.revenue}); }));

  // Types.
  refuses("there is no date < decimal(2)", filters([](Parts& p) { return p.line[Lineitem::shipdate] < 1.00_dec; }));
  refuses("there is no decimal(2) < decimal(0)", filters([](Parts& p) { return p.line[Lineitem::tax] < 1_dec; }));
  refuses("there is no name such as COLLECT COD = name such as AIR", filters([](Parts& p) { return p.line[Lineitem::shipinstruct] == p.line[Lineitem::shipmode]; }));
  refuses("there is no key of part = key of supplier", filters([](Parts& p) { return p.line[Lineitem::partkey] == p.line[Lineitem::suppkey]; }));
  refuses("there is no condition = condition", filters([](Parts& p) { return (p.line[Lineitem::tax] < 0.01_dec) == (p.line[Lineitem::tax] < 0.02_dec); }));
  refuses("a decimal(2) is not a condition", filters([](Parts& p) { return p.line[Lineitem::tax]; }));
  refuses("there is no decimal(2) + decimal(0)", sums([](Parts& p) { return p.line[Lineitem::tax] + 1_dec; }));
  refuses("there is no date * decimal(2)", sums([](Parts& p) { return p.line[Lineitem::shipdate] * p.line[Lineitem::tax]; }));
  refuses("not a date", sums([](Parts& p) { return p.line[Lineitem::shipdate]; }));
  refuses("there is no decimal(18) * decimal(2)", sums([](Parts& p) {
    Value price = p.line[Lineitem::extendedprice];
    for (int i = 0; i < 9; ++i) price = price * p.line[Lineitem::tax];
    return price;
  }));
  refuses("not a text", sums([](Parts& p) { return p.order[Orders::comment]; }));
  const auto customerFilter = [&](const std::function<Value(Parts&)>& predicate) {
    return broken([=](Parts& p) { node(p, p.customers, std::type_identity<HashBuild>()).input = p.b.filter(p.customer, {predicate(p)}); });
  };
  refuses("a string can only be equal", customerFilter([](Parts& p) { return p.customer[Customer::mktsegment] < ShortString("BUILDING"); }));
  refuses("a string can only be equal", customerFilter([](Parts& p) { return p.customer[Customer::mktsegment] == p.customer[Customer::mktsegment]; }));
  refuses("a string can only be used in a filter", broken([](Parts& p) { p.b.output(p.sales, {p.b.fromEntry(p.sales, p.b.computed(p.orders, p.customer[Customer::mktsegment]))}); }));
  refuses("too many values for an array", broken([](Parts& p) {
    const NodeId groups = p.b.aggregate(p.line, {p.line[Lineitem::partkey]});
    p.b.output(groups, {p.b.countRows(groups)});
  }));
  refuses("too many values for an array", broken([](Parts& p) { // each alone would do
    const NodeId groups = p.b.aggregate(p.line, {p.line[Lineitem::shipdate], p.line[Lineitem::commitdate]});
    p.b.output(groups, {p.b.countRows(groups)});
  }));

  refuses("too many values for an array", broken([](Parts& p) { // as many as 2^64 and a few more
    const auto valuesOf = [](const auto& c) { return kTables[kTableNumber<Lineitem>].columns[c.index].max + 1; };
    const uint64_t factor = UINT64_MAX / (valuesOf(Lineitem::discount) * (valuesOf(Lineitem::tax) - 1)) + 1;
    const NodeId groups = p.b.aggregate(p.line, {p.line[Lineitem::discount], p.line[Lineitem::tax] * Dec<0>{factor}});
    p.b.output(groups, {p.b.countRows(groups)});
  }));

  // Shapes.
  refuses("has to end with an output", [](Plan&, Builder&) {});
  refuses("has to end with an output", broken([](Parts& p) { p.plan.output = p.sales; }));
  refuses("there are no columns", broken([](Parts& p) { p.b.output(p.sales, {}); }));
  refuses("only the rows of an aggregate, a group join or a collect", broken([](Parts& p) { p.b.output(p.line, {p.revenue}); }));
  refuses("only the rows of an aggregate, a group join or a collect", broken([](Parts& p) { p.b.output(p.orders, {p.revenue}); }));
  refuses("its rows are only for probes", broken([](Parts& p) {
    const NodeId again = p.b.aggregate(p.orders);
    p.b.output(again, {p.b.countRows(again)});
  }));
  refuses("its rows cannot be the input", broken([](Parts& p) {
    const NodeId again = p.b.aggregate(p.plan.output);
    p.b.output(again, {p.b.countRows(again)});
  }));
  refuses("does not suit node", broken([](Parts& p) { p.b.output(p.sales, {p.b.groupKey(p.sales, 0)}); }));
  refuses("does not suit node", broken([](Parts& p) { p.plan.columns[p.revenue.index].value = TableColumn{1}; }));
  refuses("does not suit node", filters([](Parts& p) { return p.b.value(p.plan.add(plan::Column{p.line, TableColumn{99}})) > Date{1}; }));
  refuses("there is no such table", broken([&](Parts& p) { node(p, p.line, std::type_identity<Scan>()).table = 99; }));
  refuses("there is no number 12345", broken([&](Parts& p) { node(p, p.probe, std::type_identity<HashProbe>()).build = {12345}; }));
  refuses("there is no number 12345", broken([&](Parts& p) { node(p, p.probe, std::type_identity<HashProbe>()).keys = p.plan.list(std::array{ExprId{12345}}); }));
  refuses("there is no number 12345", broken([](Parts& p) { p.b.output(p.sales, {{12345}}); }));
  refuses("a list ends behind the plan", broken([&](Parts& p) { node(p, p.late, std::type_identity<Filter>()).predicates.count = 99; }));
  refuses("nested too deeply", sums([](Parts& p) {
    Value v = p.line[Lineitem::tax];
    for (int i = 0; i < 400; ++i) v = v + 0.01_dec;
    return v;
  }));
  refuses("nested too deeply", broken([](Parts& p) { // also if half of it is known already
    Value v = p.line[Lineitem::tax];
    std::vector<ColumnId> columns;
    for (int i = 0; i < 400; ++i)
      if (v = v + 0.01_dec; i % 200 == 199) columns.push_back(p.b.sum(p.sales, v));
    p.b.output(p.sales, columns);
  }));
  refuses("the plan is too large", broken([](Parts& p) { for (int i = 0; i < 5000; ++i) p.b.project(p.line); }));
  refuses("too many pipelines", broken([&](Parts& p) {
    NodeId rows = p.line;
    for (int i = 0; i < 70; ++i) rows = p.b.hashProbe(rows, p.b.hashBuild(p.order, p.order[Orders::orderkey]), p.line[Lineitem::orderkey]);
    node(p, p.sales, std::type_identity<GroupJoin>()).input = rows;
  }));
}

void testSchedule() {
  constexpr TableUse fill0{0, Access::Write}, read0{0, Access::Read}, update0{0, Access::Update}, fill1{1, Access::Write};
  const auto accepts = [](std::vector<std::pair<uint64_t, std::vector<TableUse>>> pipelines, std::vector<uint64_t> releases = {}) {
    std::vector<Stage> stages;
    for (const auto& [after, uses] : pipelines) stages.push_back({after, uses});
    for (size_t i = 0; i < releases.size(); ++i) stages[i].releases = releases[i];
    try {
      checkSchedule(stages);
      return true;
    } catch (const std::logic_error&) {
      return false;
    }
  };
  check(accepts({{0, {fill0}}, {1, {read0, fill1}}, {1, {read0}}}), "two pipelines read a table at the same time");
  check(accepts({{0, {fill0}}, {1, {update0}}, {3, {read0}}}), "a table is read after it was changed");
  check(accepts({{0, {fill0}}, {1, {read0, update0}}}), "a pipeline reads and changes the same table");
  check(!accepts({{1, {fill0}}}) && !accepts({{2, {fill0}}, {0, {fill1}}}), "a pipeline waits for itself or a later one");
  check(!accepts({{0, {read0}}}) && !accepts({{0, {read0}}, {1, {fill0}}}), "a table is read before it is filled");
  check(!accepts({{0, {fill0}}, {0, {read0}}}), "a table is read while it may be filled");
  check(!accepts({{0, {fill0}}, {1, {fill0}}}), "a table is filled twice");
  check(!accepts({{0, {fill0}}, {1, {update0}}, {1, {read0}}}) && !accepts({{0, {fill0}}, {1, {read0}}, {1, {update0}}}), "a table is read while it changes");
  check(!accepts({{0, {fill0}}, {1, {update0}}, {1, {update0}}}), "two pipelines change a table at the same time");

  check(accepts({{0, {fill0}}, {1, {read0}}}, {0, 1}), "a table is given back after it was used");
  check(!accepts({{0, {fill0}}, {1, {read0}}}, {1, 0}), "a table is used after it was given back");

  const TinyTpch tiny;
  Compiler compiler;
  Plan plan;
  std::ranges::find(planQueries(), "q3-plan", &Query::name)->plan(plan, 0);
  const CompiledPlan q3(compiler, plan, tiny.data(), Strategy::VectorFilter);
  const auto stages = q3.stages();
  check(stages.size() == 3 && stages[0].after == 0 && stages[1].after == 1 && stages[2].after == 3, "the pipelines of Q3 wait for each other");
  check(stages[0].releases == 0 && stages[1].releases == 1 && stages[2].releases == 0, "customers are given back when orders have been joined");
}

// ---- Execution ------------------------------------------------------------------------------------

/// Keys of 32 and of 64 bits in all combinations, and fields of every size.
void testWideKeys(Strategy strategy, WorkerPool& pool) {
  Shop shop(60, 400, 3000, 27);
  for (size_t i = 0; i < shop.lineitem.extendedprice.size(); i += 2) shop.lineitem.extendedprice[i] = shop.orders.totalprice[i % 400];
  shop.look();
  Compiler compiler;
  for (const bool wideBuild : {false, true}) {
    for (const bool wideProbe : {false, true}) {
      const auto make = [&](Plan& plan) {
        Builder b(plan);
        const auto order = b.scan<Orders>();
        const auto line = b.scan<Lineitem>();
        const Dec<0> large{1'000'000};
        // All have the same type. A product with one is as large as its factor, so the other one goes to zero or stays.
        const Value buildKey = wideBuild ? order[Orders::totalprice] * large : order[Orders::totalprice] * Dec<0>{1};
        const Value probeKey = wideProbe ? line[Lineitem::extendedprice] * large : line[Lineitem::extendedprice] * Dec<0>{1};
        const NodeId orders = b.hashBuild(order, buildKey);
        const Value wide = order[Orders::totalprice] * order[Orders::totalprice];
        const NodeId probe = b.hashProbe(line, orders, probeKey);
        const auto kept = [&](NodeId n, Value v) { return b.fromEntry(n, b.computed(orders, v)); };
        const NodeId sales = b.groupJoin(b.filter(probe, {b.value(kept(probe, wide)) > Dec<4>{400}, b.value(kept(probe, order[Orders::orderdate])) > Date{100}}), orders, probeKey);
        b.output(sales, {kept(sales, buildKey), kept(sales, order[Orders::orderkey]), kept(sales, order[Orders::orderdate]), kept(sales, order[Orders::orderstatus]),
                         kept(sales, wide), b.countRows(sales), b.sum(sales, line[Lineitem::quantity])});
      };
      Plan plan;
      make(plan);
      Rows want = Interpreter(plan, shop.tables).run();
      std::ranges::sort(want);
      check(wideBuild == wideProbe ? want.size() > 100 : true, "keys find each other");
      const auto compiled = compileAndForget(compiler, shop.tables, strategy, make);
      for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
        Rows got = rowsOf(compiled.run(*p));
        std::ranges::sort(got);
        check(got == want, std::format("keys of {} bits in a table with {}", wideProbe ? 64 : 32, wideBuild ? 64 : 32));
      }
    }
  }
}

/// An execution that fails gives everything back, and the next one starts from nothing.
void testAbortedPlans(Strategy strategy, WorkerPool& pool) {
  Shop shop(60, 20'000, 60'000, 37);
  const auto make = [](Plan& plan) {
    Builder b(plan);
    const auto order = b.scan<Orders>();
    const auto line = b.scan<Lineitem>();
    const NodeId orders = b.hashBuild(order, order[Orders::orderkey]);
    const NodeId other = b.hashBuild(order, order[Orders::totalprice]);
    const NodeId sales = b.groupJoin(b.hashProbe(line, other, line[Lineitem::extendedprice]), orders, line[Lineitem::orderkey]);
    const Value square = line[Lineitem::extendedprice] * line[Lineitem::extendedprice];
    b.output(sales, {b.fromEntry(sales, b.computed(orders, order[Orders::orderkey])), b.sum(sales, square * line[Lineitem::quantity] * Dec<0>{3000})});
  };
  for (size_t i = 0; i < shop.lineitem.extendedprice.size(); ++i) shop.lineitem.extendedprice[i] = shop.orders.totalprice[i % 1000];
  shop.look();
  Compiler compiler;
  const auto compiled = compileAndForget(compiler, shop.tables, strategy, make);
  Plan plan;
  make(plan);
  Rows want = Interpreter(plan, shop.tables).run();
  std::ranges::sort(want);
  const size_t before = memoryInUse();
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    const auto isRight = [&] {
      Rows got = rowsOf(compiled.run(*p));
      std::ranges::sort(got);
      return got == want && want.size() > 1000 && memoryInUse() == before;
    };
    check(isRight(), "before an execution fails");
    const uint32_t key = std::exchange(shop.orders.orderkey[3], shop.orders.orderkey[19'990]);
    checkThrows<std::runtime_error>([&] { compiled.run(*p); }, "two orders with the same key");
    check(memoryInUse() == before, "tables are given back after keys that are not unique");
    shop.orders.orderkey[3] = key;
    check(isRight(), "after keys that were not unique");

    // The largest price makes one term of 50 * 3000 * 2^46, which is more than half of what fits.
    auto& l = shop.lineitem;
    const auto oldPrice = l.extendedprice;
    const auto oldQuantity = l.quantity;
    const auto oldKey = l.orderkey;
    const uint32_t oldTotal = std::exchange(shop.orders.totalprice[5], 10'495'000);
    for (size_t i : {size_t{9}, size_t{59'990}}) l.extendedprice[i] = 10'495'000, l.quantity[i] = 50, l.orderkey[i] = shop.orders.orderkey[5];
    checkThrows<std::overflow_error>([&] { compiled.run(*p); }, "a sum that is too large");
    check(memoryInUse() == before, "tables are given back after an overflow");
    l.extendedprice = oldPrice, l.quantity = oldQuantity, l.orderkey = oldKey, shop.orders.totalprice[5] = oldTotal;
    const auto again = compileAndForget(compiler, shop.tables, strategy, make); // the columns have moved
    Rows got = rowsOf(again.run(*p));
    std::ranges::sort(got);
    check(got == want, "after an overflow");
  }
  // A table that is not needed any more is given back at once.
  StateLayout layout;
  Layout entry;
  entry.addField(sizeof(uint64_t), 4), entry.addField(sizeof(uint32_t), 4);
  const auto slot = layout.addHashTable(std::move(entry), sizeof(uint32_t));
  layout.freeze();
  QueryState state(layout);
  auto& table = const_cast<HashTableBase&>(state[slot]);
  table.reserve(100, 12);
  table.build();
  check(memoryInUse() > before, "a table takes memory");
  state.release(slot);
  check(memoryInUse() == before && !table.access.directory && table.size() == 0, "a released table has none");
  state.release(slot);
}

/// So many rows that workers which divide them by their keys merge their own ones in between.
void testPartitionedGroups(WorkerPool& pool) {
  constexpr Strategy strategy = Strategy::VectorFilter; // does not matter here
  Shop shop(60, 20'000, 600'000, 57);
  auto& l = shop.lineitem;
  for (size_t i = 0; i < l.orderkey.size(); ++i) l.orderkey[i] = shop.orders.orderkey[i * 7919 % 20'000];
  shop.look();
  Compiler compiler;
  const auto groupsBy = [](bool many, Grouping grouping) {
    return [=](Plan& plan) {
      Builder b(plan);
      const auto line = b.scan<Lineitem>();
      const Value order = line[Lineitem::orderkey], price = line[Lineitem::extendedprice];
      const NodeId groups = many ? b.aggregate(line, {order, price}, grouping) : b.aggregate(line, {order}, grouping);
      b.output(groups, {b.groupKey(groups, 0), b.countRows(groups), b.sum(groups, price), b.aggregated(groups, plan::Function::Min, price), b.aggregated(groups, plan::Function::Max, price)});
    };
  };
  struct Group {
    uint64_t rows = 0, sum = 0, least = UINT64_MAX, most = 0;
  };
  const auto groupsOf = [&](const auto& keyOf) {
    std::map<std::pair<uint64_t, uint64_t>, Group> groups;
    for (size_t i = 0; i < l.orderkey.size(); ++i) {
      Group& g = groups[keyOf(i)];
      const uint64_t price = l.extendedprice[i];
      g = {g.rows + 1, g.sum + price, std::min(g.least, price), std::max(g.most, price)};
    }
    return groups;
  };
  const size_t before = memoryInUse();
  for (const bool many : {false, true}) {
    const auto want = groupsOf([&](size_t i) { return std::pair<uint64_t, uint64_t>(l.orderkey[i], many ? l.extendedprice[i] : 0); });
    check(many ? want.size() > 300'000 : want.size() == 20'000, std::format("{} groups", want.size()));
    Plan reference;
    groupsBy(many, Grouping::Hash)(reference);
    Rows rows = rowsOf(CompiledPlan(compiler, reference, shop.data(), strategy).run(shop.data(), WorkerPool::serial()));
    std::ranges::sort(rows);
    check(rows.size() == want.size(), "as many groups as there are keys");
    const auto compiled = compileAndForget(compiler, shop.tables, strategy, groupsBy(many, Grouping::Partitioned));
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      for (const size_t limit : {size_t{0}, before + (many ? size_t{120} << 20 : size_t{40} << 20)}) { // enough, if they merge what they can
        setMemoryLimit(limit);
        Rows got = rowsOf(compiled.run(*p));
        setMemoryLimit(0);
        std::ranges::sort(got);
        check(got == rows, std::format("{} groups, divided by their keys{}", want.size(), limit ? ", with little memory" : ""));
        check(memoryInUse() == before, "their memory is given back");
      }
      setMemoryLimit(before + (size_t{1} << 20));
      checkThrows<std::exception>([&] { compiled.run(*p); }, "groups that take too much memory");
      setMemoryLimit(0);
      check(memoryInUse() == before, "memory is given back if it was not enough");
    }
  }

  // A number that does not fit, in the first rows of a worker and after it has merged some.
  const auto compiled = compileAndForget(compiler, shop.tables, strategy, [](Plan& plan) {
    Builder b(plan);
    const auto line = b.scan<Lineitem>();
    const Value price = line[Lineitem::extendedprice];
    const NodeId groups = b.aggregate(line, {line[Lineitem::orderkey]}, Grouping::Partitioned);
    b.output(groups, {b.groupKey(groups, 0), b.sum(groups, price * price * line[Lineitem::quantity] * Dec<0>{3000})});
  });
  std::ranges::fill(l.extendedprice, 100);
  for (const size_t at : {size_t{9}, size_t{599'990}}) {
    const uint8_t quantity = std::exchange(l.quantity[at], 50);
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      l.extendedprice[at] = 10'495'000;
      checkThrows<std::overflow_error>([&] { compiled.run(*p); }, "a number that is too large");
      check(memoryInUse() == before, "memory is given back after an overflow");
      l.extendedprice[at] = 100;
      check(rowsOf(compiled.run(*p)).size() == 20'000, "after an overflow");
    }
    l.quantity[at] = quantity;
  }
}

void testResults(WorkerPool& pool) {
  Batch batch(2, 3);
  batch.column(0)[1] = static_cast<uint64_t>(-2); // the numbers of this column are known to fit 64 bits
  const __int128 wide = __int128{5} << 70;
  batch.setNumber(1, 0, wide), batch.setNumber(1, 1, -wide - 1), batch.setNumber(1, 2, -7);
  check(batch.number(0, 1) == -2 && batch.number(1, 0) == wide && batch.number(1, 1) == -wide - 1 && batch.number(1, 2) == -7 && batch.number(0, 0) == 0, "numbers with up to 128 bits in a batch");

  check(kTableNumber<Region> == 0 && kTableNumber<Lineitem> == 7 && std::string_view(kTables[kTableNumber<Orders>].name) == "orders", "numbers of tables");
  const auto inOrder = []<class... T>(std::tuple<T...>*) {
    const auto columns = []<class Table>(std::type_identity<Table>) {
      uint32_t next = 0;
      bool right = true;
      forEachColumn<Table>([&](const auto& c) { right &= c.index == next++; });
      return right && next == kTables[kTableNumber<Table>].columns.size();
    };
    return (columns(std::type_identity<T>()) && ...);
  };
  check(inOrder(static_cast<TpchTables*>(nullptr)), "columns are numbered by their position");
  check(typeOf<Dec<2>>() != typeOf<Dec<4>>() && typeOf<Key<Part>>() != typeOf<Key<Orders>>() && typeOf<Shipmode>() != typeOf<Priority>(), "types differ");

  const Shop shop(60, 400, 3000, 47);
  Compiler compiler;
  Plan plan;
  Builder b(plan);
  const auto line = b.scan<Lineitem>();
  const NodeId groups = b.aggregate(line, {line[Lineitem::shipmode], line[Lineitem::returnflag]});
  b.output(groups, {b.groupKey(groups, 0), b.groupKey(groups, 1), b.average(groups, line[Lineitem::quantity]), b.countRows(groups)});
  const Result result = CompiledPlan(compiler, plan, shop.data(), Strategy::VectorFilter).run(shop.data(), pool); // outlives its plan
  const auto modes = result.column<Shipmode>(0);
  const auto flags = result.column<Char>(1);
  uint64_t rows = 0;
  for (const auto& n : result.column<Count>(3)) rows += n->raw;
  check(rows == 3000 && modes.size() == 7 * 18 && modes.front()->view() == "AIR" && modes.back()->view() == "TRUCK" && flags.back()->raw == 'R', "a result with types");
  checkThrows<std::invalid_argument>([&] { result.column<Char>(0); }, "a column as another type");
  checkThrows<std::invalid_argument>([&] { result.column<Dec<0>>(2); }, "an average as a decimal");
  const Lines lines = printResult(result, pool);
  check(lines.size() == modes.size() && lines[0].starts_with("AIR|A|") && lines[0].ends_with(std::format("|{}", result.column<Count>(3)[0]->raw)), "a printed result");
}

} // namespace

void testPlans(WorkerPool& pool) {
  testSchedule();
  testResults(pool);
  testPartitionedGroups(pool);
  for (Strategy s : kStrategies) {
    testPlanCode(s);
    testUnusedColumns(s);
    testConstantColumns(s);
    testChangedPlans(s, pool);
    testRefusedPlans(s);
    testWideKeys(s, pool);
    testAbortedPlans(s, pool);
    testRandomPlans(s, pool);
    if (failures) {
      std::println(stderr, "plans with strategy {}", name(s));
      return;
    }
  }
}
