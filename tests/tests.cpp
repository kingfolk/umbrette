// Unit and differential tests. No framework: CHECK counts failures, main reports them.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <numeric>
#include <optional>
#include <print>
#include <random>
#include <source_location>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "queries/q1.h"
#include "queries/q3.h"
#include "queries/q6.h"

using namespace umb;

namespace {

int failures = 0;
void check(bool ok, const std::string& what, std::source_location at = std::source_location::current()) {
  if (ok) return;
  ++failures;
  std::println(stderr, "{}:{}: FAILED {}", at.file_name(), at.line(), what);
}

template <class E, class F>
void checkThrows(F&& f, const std::string& what, std::source_location at = std::source_location::current()) {
  try {
    f();
  } catch (const E&) {
    return;
  }
  check(false, what + " did not throw", at);
}

// ---- What the type system must reject -------------------------------------------------------------

template <class A, class B> concept Comparable = requires(A a, B b) { a < b; };
template <class R, class V> concept Accumulates = requires(R r, V v) { r += v; };
template <class R> concept Counts = requires(R r) { ++r; };
template <class S, class C> concept Scans = requires(S s, C c) { s[c]; };

static_assert(Comparable<Val<Date>, Date>);
static_assert(!Comparable<Val<Date>, Dec<2>>, "a date is not a number");
static_assert(!Comparable<Val<Dec<2>>, Dec<0>>, "scales must match");
static_assert(!std::is_constructible_v<bool, Val<Date>> && !std::is_constructible_v<bool, Pred>,
              "a runtime value cannot steer code generation");
static_assert(!std::is_constructible_v<Date, Val<Date>>, "a runtime value is not a constant");
static_assert(std::same_as<decltype(std::declval<Val<Dec<2>>>() * std::declval<Val<Dec<2>>>()), Val<Dec<4>>>);
static_assert(Accumulates<Ref<Dec<4>>, Val<Dec<4>>> && !Accumulates<Ref<Dec<4>>, Val<Dec<2>>>);
static_assert(Counts<Ref<Count>> && !Counts<Ref<Dec<4>>>);

template <class S, class K> concept LooksUp = requires(S s, K k) { s.lookup(&Q3State::orders, k); };
static_assert(LooksUp<Scan<Orders, Q3State>, Val<Key<Orders>>>);
static_assert(!LooksUp<Scan<Orders, Q3State>, Val<Key<Customer>>>, "keys of different tables do not join");

static_assert(std::same_as<decltype(0.05_dec), Dec<2>> && (0.05_dec).raw == 5 && (24_dec).raw == 24);
static_assert(date(1992, 1, 1).raw == 0 && date(1994, 1, 1).raw == 731 && date(1998, 12, 31).raw == 2556);

// ---- A table for things Q6 does not do ------------------------------------------------------------

struct Wide {
  static constexpr Column<Wide, Dec<0>, uint32_t> a{0, "a", 0, UINT32_MAX};
  static constexpr Column<Wide, Dec<0>, uint32_t> b{1, "b", 0, UINT32_MAX};
  static constexpr Column<Wide, Dec<0>, uint16_t> c{2, "c", 7, 7};
  static constexpr auto columns() { return std::tuple{a, b, c}; }
};
static_assert(!Scans<Scan<Wide, Q6State>, decltype(Lineitem::shipdate)>, "a column of another table");

struct WideState {
  Dec<0> sum;
  Count rows;
};

struct WideData {
  std::vector<uint32_t> a, b;
  std::vector<uint16_t> c;
  WideData(std::vector<uint32_t> a, std::vector<uint32_t> b) : a(a), b(b), c(a.size(), 7) {}
  TableView<Wide> view() const { return TableView<Wide>::check({a.data(), b.data(), c.data()}, a.size()); }
};

struct LineitemData {
  std::vector<uint16_t> shipdate;
  std::vector<uint8_t> discount, quantity, tax, returnflag, linestatus;
  std::vector<uint32_t> price, orderkey;
  LineitemData(size_t rows, uint64_t seed) {
    std::mt19937_64 rng(seed);
    const auto pick = [&](const auto& c) { return static_cast<decltype(c.min)>(c.min + rng() % (uint64_t{c.max} - c.min + 1)); };
    for (size_t i = 0; i < rows; ++i) {
      shipdate.push_back(pick(Lineitem::shipdate));
      discount.push_back(pick(Lineitem::discount));
      quantity.push_back(pick(Lineitem::quantity));
      price.push_back(pick(Lineitem::extendedprice));
      tax.push_back(pick(Lineitem::tax));
      returnflag.push_back(pick(Lineitem::returnflag));
      linestatus.push_back(pick(Lineitem::linestatus));
      orderkey.push_back(pick(Lineitem::orderkey));
    }
  }
  TableView<Lineitem> view() const {
    return TableView<Lineitem>::check({shipdate.data(), discount.data(), quantity.data(), price.data(), tax.data(),
                                       returnflag.data(), linestatus.data(), orderkey.data()}, shipdate.size());
  }
};

size_t countOps(const ir::Function& fn, ir::Op op) {
  return static_cast<size_t>(std::ranges::count(fn.insts(), op, &ir::Inst::op));
}

// ---- Tests -----------------------------------------------------------------------------------------

void testTypes() {
  check(toString(Dec<4>{1231410782283}) == "123141078.2283", "decimal output");
  check(toString(Dec<4>{5}) == "0.0005" && toString(Dec<0>{0}) == "0", "leading zeros");
  checkThrows<std::out_of_range>([] { date(1991, 12, 31); }, "date before the epoch");
  checkThrows<std::out_of_range>([] { date(1994, 2, 30); }, "invalid date");
}

void testIr() {
  using ir::Op, ir::Range;
  const auto arena = std::pmr::get_default_resource();
  {
    ir::Function fn(arena, 100);
    const auto x = fn.load(0, 1, {1, 50});
    check(fn.load(0, 1, {1, 50}) == x, "a column is loaded once");
    check(fn.range(fn.inRange(x, {0, 50})) == Range{1, 1}, "always true");
    check(fn.range(fn.inRange(x, {51, 99})) == Range{0, 0}, "never true");
    check(fn.range(fn.inRange(x, {1, 0})) == Range{0, 0}, "empty interval");
    check(fn.range(fn.inRange(x, {0, 23})) == Range{0, 1}, "undecided");
    check(fn.range(fn.mul(fn.constant(6), fn.constant(7))) == Range{42, 42}, "constant folding");
    check(fn.range(fn.mul(x, fn.constant(0))) == Range{0, 0}, "multiplication by zero");
    check(fn.range(fn.mul(x, fn.constant(3))) == Range{3, 150}, "range of a product");
    check(fn.range(fn.add(fn.constant(3), x)) == Range{4, 53}, "range of a sum");
    check(fn.range(fn.sub(fn.constant(50), x)) == Range{0, 49}, "range of a difference");
    checkThrows<ir::CompileError>([&] { fn.sub(fn.constant(49), x); }, "difference that may be negative");
    checkThrows<ir::CompileError>([&] { fn.add(fn.constant(~0ull - 49), x); }, "sum beyond 64 bits");
    checkThrows<ir::CompileError>([&] { fn.mul(fn.constant(~0ull), x); }, "product beyond 64 bits");
  }
  {
    ir::Function fn(arena, 100);
    planQ6(Scan<Lineitem, Q6State>(&fn), {});
    fn.countUses();
    const auto filter = std::ranges::find(fn.insts(), Op::Filter, &ir::Inst::op);
    check(filter->b == 3, "both date predicates merge into one");
    const auto first = fn[fn.operands(*filter)[0]];
    check(fn.interval(first) == Range{731, 1095}, "merged interval keeps its place");
    check(std::ranges::none_of(fn.insts(), [](const ir::Inst& i) { return i.checked; }), "Q6 needs no overflow check");
    size_t dead = 0;
    for (const auto& i : fn.insts()) dead += i.op == Op::InRange && i.uses == 0;
    check(dead == 2, "the two halves of the date range are dead");
  }
  {
    ir::Function fn(arena, 100);
    Q6Params never;
    never.quantity = 1_dec; // quantity >= 1
    planQ6(Scan<Lineitem, Q6State>(&fn), never);
    check(!countOps(fn, Op::Sum) && !countOps(fn, Op::Count), "effects behind a false filter are dropped");
  }
}

void testQ6Edges(Strategy strategy) {
  Compiler compiler;
  for (size_t rows : {0, 1, 2, 3, 65535, 65536, 65537, 200000}) {
    const LineitemData data(rows, rows);
    const auto pipeline = compiler.compile<Lineitem, Q6State>(rows, strategy, [](auto s) { planQ6(s, {}); });
    Q6State state;
    check(pipeline.run(data.view(), state) == Status::Ok && state == q6Reference(data.view(), {}), std::format("{} rows", rows));
    check(q6Baseline(data.view(), {}) == state && q6ShortCircuit(data.view(), {}) == state &&
              q6Neon(data.view(), {}) == state, "C++ variants agree");
  }
  const LineitemData data(1000, 1);
  Q6Params none;
  none.from = date(2005, 1, 1), none.to = date(2006, 1, 1);
  const auto pipeline = compiler.compile<Lineitem, Q6State>(1000, strategy, [&](auto s) { planQ6(s, none); });
  Q6State state;
  check(pipeline.run(data.view(), state) == Status::Ok && !state.result(), "SUM over no rows is NULL");
  const auto small = compiler.compile<Lineitem, Q6State>(999, strategy, [](auto s) { planQ6(s, {}); });
  checkThrows<std::invalid_argument>([&] { (void)small.run(data.view(), state); }, "more rows than compiled for");
}

/// A morsel must read exactly rows [begin, end) and add to what the state already holds.
void testMorsels(Strategy strategy) {
  const LineitemData data(1000, 5);
  const auto view = data.view();
  Compiler compiler;
  const auto pipeline = compiler.compile<Lineitem, Q6State>(1000, strategy, [](auto s) { planQ6(s, {}); });
  Q6State state;
  for (uint64_t begin = 0, step = 1; begin < 1000; begin += step, step = step * 2 + 1) {
    const uint64_t end = std::min<uint64_t>(begin + step, 1000);
    Morsel m{view.pointers(), begin, end};
    SelectionBuffer selection;
    if (const auto& code = pipeline.code(); code.filterCount) {
      const std::span filters(code.filters.data(), code.filterCount);
      m = {view.pointers(), 0, selectRows(view.pointers(), begin, static_cast<uint32_t>(end - begin), filters, selection),
           selection.data(), begin};
    }
    check(pipeline.code().fn(&m, &state) == Status::Ok, "morsel status");
  }
  check(state == q6Reference(view, {}), "morsels of growing size add up");
}

/// Every element type, vector length and density, against a scalar loop.
void testSelectRows() {
  std::mt19937_64 rng(23);
  std::vector<uint8_t> a(3000);
  std::vector<uint16_t> b(3000);
  std::vector<uint32_t> c(3000);
  for (size_t i = 0; i < a.size(); ++i) a[i] = static_cast<uint8_t>(rng()), b[i] = static_cast<uint16_t>(rng()), c[i] = static_cast<uint32_t>(rng());
  const void* columns[]{a.data(), b.data(), c.data()};
  const auto value = [&](uint32_t column, size_t row) -> uint32_t { return column == 0 ? a[row] : column == 1 ? b[row] : c[row]; };
  for (int round = 0; round < 4000; ++round) {
    const uint64_t begin = rng() % 1900;
    const auto rows = static_cast<uint32_t>(round % 3 ? rng() % (kVectorRows + 1) : kVectorRows);
    std::vector<ColumnFilter> filters(1 + rng() % 3);
    for (auto& f : filters) {
      f.column = static_cast<uint32_t>(rng() % 3), f.bytes = 1u << f.column;
      const uint32_t max = f.bytes == 4 ? UINT32_MAX : (1u << 8 * f.bytes) - 1;
      f.lo = static_cast<uint32_t>(rng() >> (rng() % 32)) & max;
      f.span = static_cast<uint32_t>(rng() >> (rng() % 32)) & max;
      f.span = std::min(f.span, max - f.lo);
      if (rng() % 4 == 0) f.lo = 0, f.span = max; // everything passes
    }
    std::vector<uint16_t> want;
    for (uint32_t i = 0; i < rows; ++i)
      if (std::ranges::all_of(filters, [&](const auto& f) { return value(f.column, begin + i) - f.lo <= f.span; }))
        want.push_back(static_cast<uint16_t>(i));
    SelectionBuffer got;
    const uint32_t n = selectRows(columns, begin, rows, filters, got);
    check(std::ranges::equal(std::span(got).first(n), want), std::format("selection round {}", round));
  }
}

/// Random parameters, including inverted and out-of-domain intervals.
void testQ6Random(Strategy strategy) {
  Compiler compiler;
  const LineitemData data(3000, 7);
  const auto view = data.view();
  std::mt19937_64 rng(11);
  for (int i = 0; i < 3000; ++i) {
    const Q6Params q{{rng() % 2700}, {rng() % 2700}, {rng() % 13}, {rng() % 13}, {rng() % 53}};
    const auto pipeline = compiler.compile<Lineitem, Q6State>(view.rows(), strategy, [&](auto s) { planQ6(s, q); });
    Q6State state;
    check(pipeline.run(view, state) == Status::Ok && state == q6Reference(view, q),
          std::format("Q6 from={} to={} disc=[{},{}] qty<{}", q.from.raw, q.to.raw, q.discountLo.raw, q.discountHi.raw, q.quantity.raw));
  }
}

/// Bounds that do not fit an instruction, 64-bit comparisons and every comparison operator.
void testWide(Strategy strategy) {
  Compiler compiler;
  std::mt19937_64 rng(3);
  const auto random32 = [&] { return static_cast<uint32_t>(rng() >> (32 + rng() % 32)); };
  std::vector<uint32_t> a, b;
  for (int i = 0; i < 500; ++i) a.push_back(random32()), b.push_back(random32());
  a[0] = b[1] = 0, a[1] = b[0] = UINT32_MAX;
  const WideData data(a, b);
  for (int round = 0; round < 2000; ++round) {
    const uint64_t k = round % 7 ? random32() : a[static_cast<size_t>(round) % a.size()];
    const uint64_t p = rng() >> (rng() % 64);
    const int op = round % 5;
    // sum(a) where a <op> k and a * b >= p; the product is a 64-bit value
    const auto pipeline = compiler.compile<Wide, WideState>(a.size(), strategy, [&](auto s) {
      const auto x = s[Wide::a];
      const Dec<0> c{k};
      s.filter(op == 0 ? x < c : op == 1 ? x <= c : op == 2 ? x > c : op == 3 ? x >= c : x == c, x * s[Wide::b] >= Dec<0>{p});
      s.state(&WideState::sum) += x;
      ++s.state(&WideState::rows);
    });
    WideState got, want;
    for (size_t i = 0; i < a.size(); ++i) {
      const uint64_t x = a[i];
      const bool match = op == 0 ? x < k : op == 1 ? x <= k : op == 2 ? x > k : op == 3 ? x >= k : x == k;
      if (match && x * b[i] >= p) want.sum.raw += x, ++want.rows.raw;
    }
    check(pipeline.run(data.view(), got) == Status::Ok && got.sum == want.sum && got.rows == want.rows,
          std::format("op {} k={} p={}", op, k, p));
  }
}

/// One predicate in two filters: its operand must stay available for the second one.
void testRepeatedPredicate(Strategy strategy) {
  const LineitemData data(500, 17);
  Compiler compiler;
  const auto pipeline = compiler.compile<Lineitem, Q6State>(500, strategy, [](auto s) {
    const auto cheap = s[Lineitem::discount] <= 0.04_dec;
    s.filter(cheap);
    s.filter(s[Lineitem::quantity] < 30_dec, cheap);
    s.state(&Q6State::revenue) += s[Lineitem::extendedprice] * s[Lineitem::discount];
    ++s.state(&Q6State::rows);
  });
  Q6State got;
  check(pipeline.run(data.view(), got) == Status::Ok &&
            got == q6Reference(data.view(), {{0}, {9999}, {0}, {4}, {30}}), "predicate used by two filters");
}

/// Accumulators before, between and after two filters see different rows.
void testTwoFilters(Strategy strategy) {
  struct State {
    Count all, some;
    Dec<2> price;
    Count few;
  } got, want;
  const LineitemData data(2000, 13);
  for (size_t i = 0; i < data.price.size(); ++i) {
    ++want.all.raw;
    if (data.discount[i] < 3 || data.quantity[i] > 40) continue;
    ++want.some.raw;
    if (data.shipdate[i] < 1000 || data.price[i] < 5'000'001) continue;
    want.price.raw += data.price[i];
    ++want.few.raw;
  }
  Compiler compiler;
  const auto pipeline = compiler.compile<Lineitem, State>(2000, strategy, [](auto s) {
    ++s.state(&State::all);
    s.filter(s[Lineitem::discount] >= 0.03_dec, s[Lineitem::quantity] <= 40_dec);
    ++s.state(&State::some);
    s.filter(s[Lineitem::shipdate] >= Date{1000}, s[Lineitem::extendedprice] > 50000.00_dec);
    s.state(&State::price) += s[Lineitem::extendedprice];
    ++s.state(&State::few);
  });
  check(pipeline.run(data.view(), got) == Status::Ok && got.all == want.all && got.some == want.some &&
            got.price == want.price && got.few == want.few, "two filters");
}

/// Products whose factors themselves exceed 32 bits.
void testProductChain(Strategy strategy) {
  LineitemData data(1000, 9);
  data.price[0] = Lineitem::extendedprice.max, data.discount[0] = 10, data.quantity[0] = 50;
  struct ChainState {
    Dec<6> sum;
  } got, want;
  for (size_t i = 0; i < data.price.size(); ++i)
    want.sum.raw += uint64_t{data.price[i]} * data.discount[i] * data.quantity[i] * data.discount[i];
  Compiler compiler;
  const auto pipeline = compiler.compile<Lineitem, ChainState>(1000, strategy, [](auto s) {
    const auto discount = s[Lineitem::discount];
    s.state(&ChainState::sum) += s[Lineitem::extendedprice] * discount * s[Lineitem::quantity] * discount;
  });
  check(pipeline.run(data.view(), got) == Status::Ok && got.sum == want.sum, "price * discount * quantity * discount");
}

void testOverflow(Strategy strategy) {
  Compiler compiler;
  const auto plan = [](auto s) {
    s.state(&WideState::sum) += s[Wide::a] * s[Wide::b];
    ++s.state(&WideState::rows);
  };
  const uint32_t m = UINT32_MAX;
  const auto pipeline = compiler.compile<Wide, WideState>(100'000, strategy, plan);
  const auto run = [](const auto& p, const WideData& data) {
    WideState state;
    return p.run(data.view(), state) == Status::Ok ? std::optional(state.sum.raw) : std::nullopt;
  };
  check(run(pipeline, WideData({m}, {m})) == uint64_t{m} * m, "largest product fits");
  // m*m + 2m = 2^64 - 1, the largest representable sum
  check(run(pipeline, WideData({m, m}, {m, 2})) == ~0ull, "largest sum fits");
  check(!run(pipeline, WideData({m, m, 1}, {m, 2, 1})), "one more overflows in the loop");
  std::vector<uint32_t> x(70'000, 0), y(70'000, 1); // two morsels, each fits on its own
  x[0] = y[0] = x[69'999] = y[69'999] = m;
  check(!run(pipeline, WideData(x, y)), "overflow while merging into the state");
  // One row cannot overflow, so the check disappears.
  check(run(compiler.compile<Wide, WideState>(1, strategy, plan), WideData({m}, {m})) == uint64_t{m} * m, "unchecked sum");
}

void testQ1(Strategy strategy) {
  Compiler compiler;
  std::mt19937_64 rng(31);
  for (size_t rows : {0, 1, 1023, 1024, 1025, 70000}) {
    const LineitemData data(rows, rows + 1);
    for (uint64_t to : {uint64_t{0}, rng() % 2557, uint64_t{2436}, uint64_t{2557}}) {
      const Q1Params q{{to}};
      const auto pipeline = compiler.compile<Lineitem, Q1State>(rows, strategy, [&](auto s) { planQ1(s, q); });
      Q1State state;
      const Q1State want = q1Reference(data.view(), q);
      check(pipeline.run(data.view(), state) == Status::Ok && state == want, std::format("Q1 with {} rows up to day {}", rows, to));
      check(q1Baseline(data.view(), q) == want, "C++ version of Q1");
    }
  }
}

/// Groups by three keys, a group size that is no power of two, sums that need checks, and more live
/// values than there are caller-saved registers.
void testGroups(Strategy strategy) {
  struct Group {
    Count rows;
    Dec<4> a;
    Dec<8> b;
  };
  struct State {
    Count all;
    std::array<Group, groupCount(Lineitem::linestatus, Lineitem::discount, Lineitem::tax)> groups;
    Dec<2> total;
  };
  const LineitemData data(5000, 41);
  Compiler compiler;
  // The large row bound forces overflow checks on b.
  const auto pipeline = compiler.compile<Lineitem, State>(1'000'000'000, strategy, [](auto s) {
    ++s.state(&State::all);
    s.filter(s[Lineitem::shipdate] >= Date{300}, s[Lineitem::quantity] < 45_dec);
    const auto price = s[Lineitem::extendedprice];
    const auto keep = 1.00_dec - s[Lineitem::discount];
    const auto taxed = 1.00_dec + s[Lineitem::tax];
    const auto group = s.groupBy(&State::groups, s[Lineitem::linestatus], s[Lineitem::discount], s[Lineitem::tax]);
    group[&Group::b] += price * keep * taxed * (5000.00_dec + s[Lineitem::tax]);
    ++group[&Group::rows];
    group[&Group::a] += price * taxed;
    s.state(&State::total) += price;
  });
  State want{}, got;
  for (size_t i = 0; i < data.price.size(); ++i) {
    ++want.all.raw;
    if (data.shipdate[i] < 300 || data.quantity[i] >= 45) continue;
    Group& g = want.groups[((data.linestatus[i] - size_t{'F'}) * 11 + data.discount[i]) * 9 + data.tax[i]];
    const uint64_t price = data.price[i], keep = 100u - data.discount[i], taxed = 100u + data.tax[i];
    g.b.raw += price * keep * taxed * (500'000u + data.tax[i]);
    ++g.rows.raw;
    g.a.raw += price * taxed;
    want.total.raw += price;
  }
  const auto same = [](const Group& x, const Group& y) { return x.rows == y.rows && x.a == y.a && x.b == y.b; };
  check(pipeline.run(data.view(), got) == Status::Ok && got.all == want.all && got.total == want.total &&
            std::ranges::equal(got.groups, want.groups, same), "three keys");

  struct Small {
    std::array<Group, 9> groups;
  };
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Lineitem, Small>(1, strategy, [](auto s) { ++s.groupBy(&Small::groups, s[Lineitem::linestatus])[&Group::rows]; });
  }, "ten groups in nine places");
}

// ---- Several workers -------------------------------------------------------------------------------

void testWorkerPool() {
  for (unsigned size : {1u, 2u, 5u, 8u}) {
    WorkerPool pool(size);
    check(pool.size() == size, "pool size");
    std::vector<std::atomic<bool>> active(size);
    for (uint64_t items : {0, 1, 7, 8, 9, 1000, 50'000}) {
      for (uint64_t grain : {1, 8, 1000}) {
        std::vector<std::atomic<int>> visits(items);
        std::atomic<bool> ok = true;
        pool.parallelFor(items, grain, [&](unsigned worker, uint64_t begin, uint64_t end) {
          if (worker >= size || begin >= end || begin % grain || active[worker].exchange(true)) ok = false;
          for (uint64_t i = begin; i < end; ++i) ++visits[i];
          active[worker] = false;
        });
        check(ok && std::ranges::all_of(visits, [](const auto& n) { return n == 1; }), std::format("{} items by {} workers", items, size));
      }
    }
    // Loops that end before anybody can help, back to back: nobody may join a loop that is over.
    uint64_t want = 0;
    std::atomic<uint64_t> sum = 0;
    for (uint64_t round = 0; round < 20'000; ++round) {
      pool.parallelFor(3, 1, [&, round](unsigned, uint64_t begin, uint64_t end) { sum.fetch_add((end - begin) * round, std::memory_order_relaxed); });
      want += 3 * round;
    }
    check(sum == want, "short loops");
    // A loop inside a loop and loops of several threads at once.
    sum = 0;
    std::vector<std::thread> callers;
    for (int t = 0; t < 4; ++t)
      callers.emplace_back([&] {
        for (int round = 0; round < 200; ++round)
          pool.parallelFor(16, 1, [&](unsigned, uint64_t begin, uint64_t end) {
            pool.parallelFor((end - begin) * 10, 1, [&](unsigned, uint64_t from, uint64_t to) { sum += to - from; });
          });
      });
    for (std::thread& t : callers) t.join();
    check(sum == 4 * 200 * 160, "a pool that is busy");
  }
}

void testParallelScans(Strategy strategy) {
  WorkerPool pool(6);
  Compiler compiler;
  const LineitemData data(300'000, 67);
  const auto view = data.view();
  const auto q6 = compiler.compile<Lineitem, Q6State>(view.rows(), strategy, [](auto s) { planQ6(s, {}); });
  const auto q1 = compiler.compile<Lineitem, Q1State>(view.rows(), strategy, [](auto s) { planQ1(s, {}); });
  const Q6State want6 = q6Reference(view, {});
  const Q1State want1 = q1Reference(view, {});
  for (int i = 0; i < 20; ++i) {
    Q6State got6;
    Q1State got1;
    check(q6.run(view, got6, pool) == Status::Ok && got6 == want6, "Q6 by several workers");
    check(q1.run(view, got1, pool) == Status::Ok && got1 == want1, "Q1 by several workers");
  }

  // Each worker's sum may fit although the total does not.
  const uint32_t m = UINT32_MAX;
  std::vector<uint32_t> x(100'000, 0), y(100'000, 1);
  x[0] = y[0] = m;
  const auto product = compiler.compile<Wide, WideState>(x.size(), strategy, [](auto s) { s.state(&WideState::sum) += s[Wide::a] * s[Wide::b]; });
  for (size_t second : {size_t{1}, size_t{50'000}, size_t{99'999}}) {
    x[second] = m, y[second] = 2; // m*m + 2m = 2^64 - 1
    WideState fits, overflows;
    check(product.run(WideData(x, y).view(), fits, pool) == Status::Ok && fits.sum.raw == ~0ull, "largest sum by several workers");
    x[second / 2 + 1] = m;
    y[second / 2 + 1] = m;
    check(product.run(WideData(x, y).view(), overflows, pool) == Status::Overflow, "overflow by several workers");
    x[second] = x[second / 2 + 1] = 0;
  }
}

// ---- Joins -----------------------------------------------------------------------------------------

/// `count` distinct keys, dense or spread over all 32 bits.
std::vector<uint32_t> distinctKeys(size_t count, bool dense, std::mt19937_64& rng) {
  std::unordered_set<uint32_t> seen;
  std::vector<uint32_t> keys;
  while (keys.size() < count) {
    const auto k = dense ? static_cast<uint32_t>(keys.size() + 1) : static_cast<uint32_t>(rng() | 1);
    if (seen.insert(k).second) keys.push_back(k);
  }
  std::ranges::shuffle(keys, rng);
  return keys;
}

struct PlainEntry {
  using Key = Dec<0>;
  EntryHeader header;
};

void testHashTable() {
  std::mt19937_64 rng(47);
  for (size_t rows : {0, 1, 2, 3, 1000, 50000}) {
    std::unordered_set<uint32_t> keys;
    while (keys.size() < rows) keys.insert(static_cast<uint32_t>(rng() >> (32 + rng() % 16)));
    HashTable<PlainEntry> table;
    table.reserve(rows, sizeof(PlainEntry));
    for (uint32_t k : keys) table.append(k);
    table.build();
    bool ok = table.size() == rows;
    for (uint32_t k : keys) ok &= table.find(k) && table.find(k)->header.key == k;
    for (size_t i = 0; i < 100'000; ++i) {
      const auto k = static_cast<uint32_t>(rng() >> (32 + rng() % 16));
      ok &= (table.find(k) != nullptr) == keys.contains(k);
    }
    check(ok, std::format("hash table with {} keys", rows));
  }
  HashTable<PlainEntry> twice;
  twice.reserve(2, sizeof(PlainEntry));
  twice.append(7), twice.append(7);
  checkThrows<std::runtime_error>([&] { twice.build(); }, "duplicate join key");
  checkThrows<std::logic_error>([&] { twice.reserve(2, sizeof(PlainEntry)); }, "filling a table twice");
}

/// Entries that several workers appended, some of them none or all.
void testParallelBuild() {
  std::mt19937_64 rng(71);
  WorkerPool pool(5);
  for (size_t rows : {0, 1, 63, 64, 65, 4095, 4096, 100'000}) {
    for (unsigned spread : {1u, 3u, 5u}) {
      const std::vector<uint32_t> keys = distinctKeys(rows, rows % 2, rng);
      HashTable<PlainEntry> table;
      table.reserve(rows, sizeof(PlainEntry), pool.size());
      for (uint32_t k : keys) table.append(k, static_cast<unsigned>(rng() % spread) + 5 - spread);
      table.build(pool);
      bool ok = table.size() == rows;
      for (uint32_t k : keys) ok &= table.find(k) && table.find(k)->header.key == k;
      const std::unordered_set<uint32_t> known(keys.begin(), keys.end());
      for (size_t i = 0; i < 10'000; ++i) {
        const auto k = static_cast<uint32_t>(rng());
        ok &= (table.find(k) != nullptr) == known.contains(k);
      }
      // Parts of any size cover every entry once.
      std::unordered_multiset<uint32_t> seen;
      for (uint64_t from = 0, step = 1; from < rows; from += step, step = step * 3 + 1)
        table.forEachSpan(from, std::min<uint64_t>(from + step, rows), [&](std::span<const PlainEntry> entries) {
          for (const PlainEntry& e : entries) seen.insert(e.header.key);
        });
      ok &= seen.size() == rows && std::ranges::all_of(keys, [&](uint32_t k) { return seen.count(k) == 1; });
      check(ok, std::format("{} keys from {} workers", rows, spread));

      if (rows == 0) continue;
      HashTable<PlainEntry> twice;
      twice.reserve(rows + 1, sizeof(PlainEntry), pool.size());
      for (uint32_t k : keys) twice.append(k, static_cast<unsigned>(rng() % 5));
      twice.append(keys[rng() % rows], static_cast<unsigned>(rng() % 5));
      checkThrows<std::runtime_error>([&] { twice.build(pool); }, "duplicate join key among several workers");
    }
  }
}

void testShortString() {
  check(ShortString("BUILDING").view() == "BUILDING" && ShortString("twelve bytes").view() == "twelve bytes", "round trip");
  check(ShortString("BUILDING") != ShortString("BUILDIN") && ShortString("") == ShortString{}, "length counts");
  checkThrows<std::length_error>([] { ShortString("thirteen byte"); }, "string that does not fit");
  // Equality compares whole words, so bytes after the end must be zero.
  const uint32_t key = 1;
  ShortString dirty("ABC"), tooLong("ABC");
  dirty.chars[7] = 'x';
  tooLong.length = 13;
  checkThrows<std::runtime_error>([&] { TableView<Customer>::check({&key, &dirty}, 1); }, "string with a dirty tail");
  checkThrows<std::runtime_error>([&] { TableView<Customer>::check({&key, &tooLong}, 1); }, "string with a bad length");
}

struct Q3Data {
  std::vector<uint32_t> custkey, orderkey, orderCustkey;
  std::vector<ShortString> segment;
  std::vector<uint16_t> orderdate;
  std::vector<uint8_t> shippriority;
  LineitemData lineitem;

  Q3Data(size_t customers, size_t orders, size_t lineitems, bool dense, uint64_t seed) : lineitem(lineitems, seed) {
    // The third is a prefix of the second, and the last two differ only in the second word.
    constexpr std::string_view kSegments[]{"AUTOMOBILE", "BUILDING", "BUIL", "MACHINERY", "MACHINERZ"};
    std::mt19937_64 rng(seed);
    custkey = distinctKeys(customers, dense, rng);
    orderkey = distinctKeys(orders, dense, rng);
    const auto keyFrom = [&](const auto& keys) { // one in eight usually has no partner
      return keys.empty() || rng() % 8 == 0 ? static_cast<uint32_t>(rng() | 1) : keys[rng() % keys.size()];
    };
    for (size_t i = 0; i < customers; ++i) segment.emplace_back(kSegments[rng() % std::size(kSegments)]);
    for (size_t i = 0; i < orders; ++i) {
      orderCustkey.push_back(keyFrom(custkey));
      orderdate.push_back(static_cast<uint16_t>(rng() % 2558));
      shippriority.push_back(0);
    }
    for (uint32_t& k : lineitem.orderkey) k = keyFrom(orderkey);
  }
  Q3Tables view() const {
    return {TableView<Customer>::check({custkey.data(), segment.data()}, custkey.size()),
            TableView<Orders>::check({orderkey.data(), orderCustkey.data(), orderdate.data(), shippriority.data()}, orderkey.size()),
            lineitem.view()};
  }
};

void testQ3(Strategy strategy) {
  Compiler compiler;
  size_t rows = 0;
  uint64_t seed = 53;
  for (const auto& [customers, orders, lineitems] : {std::array<size_t, 3>{0, 0, 0}, {1, 1, 1}, {0, 5, 5}, {5, 0, 5}, {5, 5, 0},
                                                     {40, 300, 900}, {1000, 9000, 70000}}) {
    for (bool dense : {false, true}) {
      const Q3Data data(customers, orders, lineitems, dense, ++seed);
      const Q3Tables tables = data.view();
      for (std::string_view segment : {"BUILDING", "BUIL", "MACHINERY", "MACHINERZ", "NONE"}) {
        for (uint64_t day : {0, 1200, 2557}) {
          const Q3Params q{segment, {day}};
          const Q3Result want = q3Reference(tables, q);
          rows += want.size();
          check(Q3Query(compiler, tables, strategy, q).run(tables) == want && q3Baseline(tables, q) == want,
                std::format("Q3 with {} lineitems, segment {}, day {}", lineitems, segment, day));
        }
      }
    }
  }
  check(rows > 100, "the queries find something");

  WorkerPool pool(6);
  const Q3Data data(20'000, 60'000, 200'000, false, 73);
  const Q3Tables tables = data.view();
  for (uint64_t day : {500, 1200, 2000}) {
    const Q3Params q{std::string_view("BUILDING"), {day}};
    const Q3Query query(compiler, tables, strategy, q);
    const Q3Result want = q3Reference(tables, q);
    for (int i = 0; i < 10; ++i) check(query.run(tables, pool) == want && want.size() == 10, "Q3 by several workers");
  }
}

template <class Field, size_t N>
struct EntryWith {
  using Key = Dec<0>;
  EntryHeader header;
  std::array<Field, N> fields;
};

/// Memory of an earlier table must not show through in the fields that a plan does not set.
template <class Entry>
void testReusedMemory(Strategy strategy) {
  struct State {
    HashTable<Entry> table;
  };
  std::mt19937_64 rng(89);
  std::vector<uint32_t> keys = distinctKeys(3000, true, rng);
  const WideData build(keys, keys);
  Compiler compiler;
  const auto fill = compiler.compile<Wide, State>(keys.size(), strategy, [](auto s) {
    s.filter(s[Wide::b] > 10_dec);
    s.insert(&State::table, s[Wide::a]);
  });
  const void* memory = nullptr;
  bool reused = false;
  for (int i = 0; i < 3; ++i) {
    State state;
    check(fill.run(build.view(), state) == Status::Ok && state.table.size() == 2990, "insert");
    reused |= std::exchange(memory, state.table.memory) == state.table.memory;
    bool zero = true;
    state.table.forEachSpan(0, state.table.size(), [&](std::span<const Entry> entries) {
      for (const Entry& e : entries) zero &= std::ranges::all_of(e.fields, [](auto f) { return f == 0; });
    });
    check(zero, std::format("other fields of an entry of {} bytes are zero", sizeof(Entry)));
    for (uint32_t key = 0; key <= 10; ++key) check(!state.table.find(key), "no entry of the last table");
    std::memset(state.table.memory, 0xff, state.table.size() * sizeof(Entry));
  }
  check(reused, "the memory is used again, else this tests nothing");
}
/// Many workers add to a few entries at once.
void testSharedSums(Strategy strategy) {
  struct Entry {
    using Key = Dec<0>;
    EntryHeader header;
    Dec<0> sum, product;
    Count rows;
  };
  struct State {
    HashTable<Entry> table;
    Count rows;
  };
  WorkerPool pool(6);
  Compiler compiler;
  const WideData build({0, 1, 2}, {0, 0, 0});
  std::mt19937_64 rng(79);
  std::vector<uint32_t> a, b;
  for (size_t i = 0; i < 200'000; ++i) a.push_back(static_cast<uint32_t>(rng() % 4)), b.push_back(static_cast<uint32_t>(rng()));
  const auto fill = compiler.compile<Wide, State>(3, strategy, [](auto s) { s.insert(&State::table, s[Wide::a]); });
  const auto probe = compiler.compile<Wide, State>(a.size(), strategy, [](auto s) {
    const auto e = s.lookup(&State::table, s[Wide::a]);
    e[&Entry::sum] += s[Wide::b];                  // cannot overflow
    e[&Entry::product] += s[Wide::b] * s[Wide::b]; // needs a check
    ++e[&Entry::rows];
    ++s.state(&State::rows);
  });
  const auto run = [&](State& state) {
    check(fill.run(build.view(), state) == Status::Ok, "three entries");
    return probe.run(WideData(a, b).view(), state, pool);
  };
  State overflows;
  check(run(overflows) == Status::Overflow, "overflow of a shared sum");

  for (uint32_t& v : b) v >>= 9; // now even the squares fit
  std::array<Entry, 4> want{};
  for (size_t i = 0; i < a.size(); ++i) want[a[i]].sum.raw += b[i], want[a[i]].product.raw += uint64_t{b[i]} * b[i], ++want[a[i]].rows.raw;
  for (int i = 0; i < 10; ++i) {
    State state;
    bool ok = run(state) == Status::Ok && state.rows.raw == a.size() - want[3].rows.raw;
    for (uint32_t key = 0; key < 3; ++key) {
      const Entry* e = state.table.find(key);
      ok = ok && e && e->sum == want[key].sum && e->product == want[key].product && e->rows == want[key].rows;
    }
    check(ok, "shared sums");
  }
}

/// Strings in a pipeline whose other predicate can move to a precompiled filter.
void testStringColumn(Strategy strategy) {
  struct State {
    Count rows;
  };
  const Q3Data data(5000, 0, 0, true, 61);
  const auto view = data.view().customer;
  Compiler compiler;
  for (std::string_view segment : {"BUILDING", "BUIL", "MACHINERZ"}) {
    const auto pipeline = compiler.compile<Customer, State>(view.rows(), strategy, [&](auto s) {
      s.filter(s[Customer::custkey] <= Key<Customer>{3000}, s[Customer::mktsegment] == ShortString(segment));
      ++s.state(&State::rows);
    });
    State state;
    uint64_t want = 0;
    for (size_t i = 0; i < view.rows(); ++i) want += data.custkey[i] <= 3000 && data.segment[i].view() == segment;
    check(pipeline.run(view, state) == Status::Ok && state.rows.raw == want && want > 100, std::format("customers in {}", segment));
  }
}

struct Narrow {
  static constexpr Column<Narrow, Dec<0>, uint16_t> k{0, "k", 0, 4095};
  static constexpr Column<Narrow, Dec<0>, uint32_t> v{1, "v", 0, 1'000'000};
  static constexpr Column<Narrow, Dec<0>, uint8_t> w{2, "w", 0, 15};
  static constexpr auto columns() { return std::tuple{k, v, w}; }
};

/// Entry fields of every width, two lookups in one pipeline whose entries are both used later, a key that
/// is computed, and an insert with more predicates after a lookup.
void testJoinFields(Strategy strategy) {
  struct Entry {
    using Key = Dec<0>;
    EntryHeader header;
    Stored<Dec<0>, uint32_t> b;
    Stored<Dec<0>, uint16_t> c;
    Stored<Dec<0>, uint8_t> small;
    Dec<0> sum;
    Count rows;
    Dec<0> other;
  };
  struct State {
    HashTable<Entry> left, right, copy;
    Dec<0> total;
    Count rows;
  };
  std::mt19937_64 rng(59);
  std::vector<uint32_t> a = distinctKeys(3000, true, rng), b;
  for (size_t i = 0; i < a.size(); ++i) b.push_back(static_cast<uint32_t>(rng()));
  const WideData build(a, b);
  std::vector<uint16_t> k;
  std::vector<uint32_t> v;
  std::vector<uint8_t> w;
  for (size_t i = 0; i < 5000; ++i) k.push_back(rng() % 4096), v.push_back(rng() % 1'000'001), w.push_back(rng() % 16);
  const auto probe = TableView<Narrow>::check({k.data(), v.data(), w.data()}, k.size());

  Compiler compiler;
  const auto fill = [&](auto table, uint32_t limit) {
    return compiler.compile<Wide, State>(a.size(), strategy, [&](auto s) {
      s.filter(s[Wide::a] <= Dec<0>{limit}, s[Wide::b] >= Dec<0>{1000});
      const auto e = s.insert(table, s[Wide::a]);
      e.set(&Entry::b, s[Wide::b]);
      e.set(&Entry::c, s[Wide::c]);
      e.set(&Entry::small, s[Wide::c]);
    });
  };
  const auto left = fill(&State::left, 2500), right = fill(&State::right, 40'000);
  const auto join = compiler.compile<Narrow, State>(k.size(), strategy, [](auto s) {
    s.filter(s[Narrow::w] < 14_dec);
    const auto l = s.lookup(&State::left, s[Narrow::k]);
    const auto r = s.lookup(&State::right, 1_dec + s[Narrow::w] * s[Narrow::w]);
    s.filter(s[Narrow::v] > 1000_dec);
    l[&Entry::sum] += s[Narrow::v];
    ++l[&Entry::rows];
    r[&Entry::other] += s[Narrow::v] * s[Narrow::w];
    s.state(&State::total) += s[Narrow::v];
    ++s.state(&State::rows);
  });

  State state;
  checkThrows<std::logic_error>([&] { (void)join.run(probe, state); }, "lookup before the table is built");
  const auto view = build.view();
  check(left.run(view, state) == Status::Ok && right.run(view, state) == Status::Ok && join.run(probe, state) == Status::Ok, "status");
  checkThrows<std::logic_error>([&] { (void)left.run(view, state); }, "filling a table twice");

  struct Want {
    uint32_t b;
    uint64_t sum = 0, rows = 0, other = 0;
  };
  std::unordered_map<uint32_t, Want> wantLeft, wantRight;
  for (size_t i = 0; i < a.size(); ++i) {
    if (b[i] < 1000) continue;
    if (a[i] <= 2500) wantLeft[a[i]] = {b[i]};
    wantRight[a[i]] = {b[i]};
  }
  uint64_t total = 0, rows = 0;
  for (size_t i = 0; i < k.size(); ++i) {
    const auto l = wantLeft.find(k[i]), r = wantRight.find(w[i] * w[i] + 1u);
    if (w[i] >= 14 || l == wantLeft.end() || r == wantRight.end() || v[i] <= 1000) continue;
    l->second.sum += v[i], ++l->second.rows, r->second.other += uint64_t{v[i]} * w[i], total += v[i], ++rows;
  }
  check(state.total.raw == total && state.rows.raw == rows && rows > 1000, "sums in the state");
  for (const auto& [table, want] : {std::pair{&state.left, &wantLeft}, {&state.right, &wantRight}}) {
    bool ok = table->size() == want->size();
    table->forEachSpan(0, table->size(), [&](std::span<const Entry> entries) {
      for (const Entry& e : entries) {
        const auto x = want->find(e.header.key);
        ok = ok && x != want->end() && e.b.raw == x->second.b && e.c.raw == 7 && e.small.raw == 7 && e.sum.raw == x->second.sum &&
             e.rows.raw == x->second.rows && e.other.raw == x->second.other;
      }
    });
    check(ok, "entries hold the stored fields and sums");
  }

  checkThrows<ir::CompileError>([&] {
    (void)compiler.compile<Wide, State>(1, strategy, [](auto s) { s.insert(&State::copy, s[Wide::a]).set(&Entry::c, s[Wide::b]); });
  }, "a field that is too narrow");
  checkThrows<ir::CompileError>([&] {
    (void)compiler.compile<Wide, State>(1, strategy, [](auto s) { s.insert(&State::copy, s[Wide::a]), s.insert(&State::copy, s[Wide::b]); });
  }, "two inserts into one table");
  checkThrows<ir::CompileError>([&] {
    (void)compiler.compile<Wide, State>(1, strategy, [](auto s) { s.lookup(&State::left, s[Wide::a] * s[Wide::b]); });
  }, "a key of more than 32 bits");
}

/// Fills x19-x28 with 1 to 10, calls fn(morsel, state) and stores what the registers hold then.
extern "C" void callWithKnownRegisters(PipelineFn fn, const Morsel* morsel, void* state, uint64_t* registers) asm("umb_test_call");
asm(R"(
.text
.balign 4
.globl umb_test_call
umb_test_call:
  stp x29, x30, [sp, #-112]!
  stp x19, x20, [sp, #16]
  stp x21, x22, [sp, #32]
  stp x23, x24, [sp, #48]
  stp x25, x26, [sp, #64]
  stp x27, x28, [sp, #80]
  str x3, [sp, #96]
  mov x9, x0
  mov x0, x1
  mov x1, x2
  mov x19, #1
  mov x20, #2
  mov x21, #3
  mov x22, #4
  mov x23, #5
  mov x24, #6
  mov x25, #7
  mov x26, #8
  mov x27, #9
  mov x28, #10
  blr x9
  ldr x9, [sp, #96]
  stp x19, x20, [x9]
  stp x21, x22, [x9, #16]
  stp x23, x24, [x9, #32]
  stp x25, x26, [x9, #48]
  stp x27, x28, [x9, #64]
  ldp x19, x20, [sp, #16]
  ldp x21, x22, [sp, #32]
  ldp x23, x24, [sp, #48]
  ldp x25, x26, [sp, #64]
  ldp x27, x28, [sp, #80]
  ldp x29, x30, [sp], #112
  ret
)");

void testSavedRegisters(Strategy strategy) {
  const LineitemData data(1000, 43);
  Compiler compiler;
  const auto pipeline = compiler.compile<Lineitem, Q1State>(1000, strategy, [](auto s) { planQ1(s, {}); });
  Q1State state{};
  std::array<uint16_t, 1000> all;
  std::iota(all.begin(), all.end(), uint16_t{0});
  const auto view = data.view();
  const Morsel m{view.pointers(), 0, 1000, all.data(), 0};
  std::array<uint64_t, 10> registers{};
  callWithKnownRegisters(pipeline.code().fn, &m, &state, registers.data());
  check(registers == std::array<uint64_t, 10>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, "x19 to x28 are restored");
  check(pipeline.code().fn != pipeline.code().memory, "Q1 needs callee-saved registers, else this tests nothing");
}

void testSchema(Strategy strategy) {
  WideData data({1}, {1});
  data.c[0] = 8;
  checkThrows<std::runtime_error>([&] { data.view(); }, "value outside the schema bounds");
  data.c[0] = 7;
  Compiler compiler;
  // c is always 7, so the sum is over a constant.
  const auto pipeline = compiler.compile<Wide, WideState>(1, strategy, [](auto s) { s.state(&WideState::sum) += s[Wide::a] * s[Wide::c]; });
  WideState state;
  check(pipeline.run(data.view(), state) == Status::Ok && state.sum.raw == 7, "constant column");
}

} // namespace

int main() {
  testTypes();
  testIr();
  testSelectRows();
  testHashTable();
  testShortString();
  testWorkerPool();
  testParallelBuild();
  for (Strategy s : kStrategies) {
    testQ6Edges(s);
    testMorsels(s);
    testQ6Random(s);
    testWide(s);
    testTwoFilters(s);
    testRepeatedPredicate(s);
    testProductChain(s);
    testOverflow(s);
    testSchema(s);
    testQ1(s);
    testGroups(s);
    testSavedRegisters(s);
    testQ3(s);
    testJoinFields(s);
    testStringColumn(s);
    testParallelScans(s);
    testSharedSums(s);
    testReusedMemory<EntryWith<uint32_t, 1>>(s);
    testReusedMemory<EntryWith<uint32_t, 2>>(s);
    testReusedMemory<EntryWith<uint16_t, 10>>(s);
    testReusedMemory<EntryWith<uint64_t, 1>>(s);
    testReusedMemory<EntryWith<uint64_t, 4>>(s);
    testReusedMemory<EntryWith<uint64_t, 101>>(s);
    if (failures) {
      std::println(stderr, "with strategy {}", name(s));
      break;
    }
  }
  if (failures) std::println(stderr, "{} checks failed", failures);
  else std::println("all tests passed");
  return failures != 0;
}
