// Unit and differential tests. No framework: CHECK counts failures, main reports them.
#include <algorithm>
#include <numeric>
#include <print>
#include <random>
#include <source_location>
#include <vector>

#include "queries/q1.h"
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
  std::vector<uint32_t> price;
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
    }
  }
  TableView<Lineitem> view() const {
    return TableView<Lineitem>::check({shipdate.data(), discount.data(), quantity.data(), price.data(), tax.data(),
                                       returnflag.data(), linestatus.data()}, shipdate.size());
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
    Q6State state{{99}, {99}}; // run() must reset it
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
  WideState state;
  check(pipeline.run(WideData({m}, {m}).view(), state) == Status::Ok && state.sum.raw == uint64_t{m} * m, "largest product fits");
  // m*m + 2m = 2^64 - 1, the largest representable sum
  check(pipeline.run(WideData({m, m}, {m, 2}).view(), state) == Status::Ok && state.sum.raw == ~0ull, "largest sum fits");
  check(pipeline.run(WideData({m, m, 1}, {m, 2, 1}).view(), state) == Status::Overflow, "one more overflows in the loop");
  std::vector<uint32_t> x(70'000, 0), y(70'000, 1); // two morsels, each fits on its own
  x[0] = y[0] = x[69'999] = y[69'999] = m;
  check(pipeline.run(WideData(x, y).view(), state) == Status::Overflow, "overflow while merging into the state");
  // One row cannot overflow, so the check disappears.
  check(compiler.compile<Wide, WideState>(1, strategy, plan).run(WideData({m}, {m}).view(), state) == Status::Ok, "unchecked sum");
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
    if (failures) {
      std::println(stderr, "with strategy {}", name(s));
      break;
    }
  }
  if (failures) std::println(stderr, "{} checks failed", failures);
  else std::println("all tests passed");
  return failures != 0;
}
