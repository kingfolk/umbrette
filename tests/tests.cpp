// Unit and differential tests. Those for plans that are data are in plan_tests.cpp.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <numeric>
#include <optional>
#include <print>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "check.h"
#include "queries/common.h"
#include "queries/q1.h"
#include "queries/q3.h"
#include "queries/q6.h"
#include "queries/tiny.h"
#include "umb/memory.h"

using namespace umb;

namespace {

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

// What an entry with a computed layout allows depends on how the plan got it.
template <class E, class F> concept Gets = requires(E e, F f) { e.get(f); };
template <class E, class F, class V> concept Sets = requires(E e, F f, V v) { e.set(f, v); };
template <class E, class F> concept Updates = requires(E e, F f) { ++e[f]; };
using DateField = Field<Date, uint16_t>;
using RowsField = AggregateField<CountRows>;
static_assert(Gets<EntryRef<Access::Read>, DateField> && Gets<EntryRef<Access::Update>, DateField> && Gets<EntryRef<Access::Write>, DateField>);
static_assert(!Sets<EntryRef<Access::Read>, DateField, Date> && !Sets<EntryRef<Access::Update>, DateField, Date> &&
              Sets<EntryRef<Access::Write>, DateField, Date> && Sets<EntryRef<Access::Write>, DateField, Val<Date>>);
static_assert(!Updates<EntryRef<Access::Read>, RowsField> && Updates<EntryRef<Access::Update>, RowsField> && Updates<EntryRef<Access::Write>, RowsField>);
static_assert(!Sets<EntryRef<Access::Write>, DateField, Dec<0>>, "a number is not a date");
static_assert(!Sets<EntryRef<Access::Write>, RowsField, Count> && !Gets<EntryRef<Access::Write>, RowsField>, "an aggregate has operations of its own");
static_assert(!std::is_copy_constructible_v<Layout> && !std::is_copy_constructible_v<QueryState>);
template <class S, class T, class K> concept Finds = requires(S s, T t, K k) { s.lookup(t, k), s.update(t, k), s.insert(t, k); };
static_assert(Finds<Scan<Orders, QueryState>, HashTableSlot<Key<Orders>>, Val<Key<Orders>>> &&
              !Finds<Scan<Orders, QueryState>, HashTableSlot<Key<Orders>>, Val<Key<Customer>>>);

static_assert(std::same_as<decltype(0.05_dec), Dec<2>> && (0.05_dec).raw == 5 && (24_dec).raw == 24);
static_assert(date(1992, 1, 1).raw == 0 && date(1994, 1, 1).raw == 731 && date(1998, 12, 31).raw == 2556);

// ---- A table for things Q6 does not do ------------------------------------------------------------

struct Wide {
  static constexpr const char* kName = "wide";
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
template <class P, class F> concept Reads = requires(P p, F f) { p.get(f); };
static_assert(Reads<Place<WideState>, Count WideState::*> && !Reads<Sums<WideState>, Count WideState::*>,
              "what a worker has added up is not the sum");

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
    fn.boundSums();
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

/// A morsel must read exactly rows [begin, end) and add to what the frame already holds.
void testMorsels(Strategy strategy) {
  const LineitemData data(1000, 5);
  const auto view = data.view();
  Compiler compiler;
  const auto pipeline = compiler.compile<Lineitem, Q6State>(1000, strategy, [](auto s) { planQ6(s, {}); });
  Q6State state; // laid out like the frame: the revenue at 0, the count at 8
  check(pipeline.code().frameBytes == sizeof state, "the frame of Q6");
  for (uint64_t begin = 0, step = 1; begin < 1000; begin += step, step = step * 2 + 1) {
    const uint64_t end = std::min<uint64_t>(begin + step, 1000);
    Morsel m{view.pointers(), begin, end};
    SelectionBuffer selection;
    if (const auto& code = pipeline.code(); code.filterCount) {
      const std::span filters(code.filters.data(), code.filterCount);
      m = {view.pointers(), 0, selectRows(view.pointers(), begin, static_cast<uint32_t>(end - begin), filters, {}, selection),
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
    const uint32_t n = selectRows(columns, begin, rows, filters, {}, got);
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

/// Comparisons with a number that is known only later, against the same with more bits.
void testBoundFilters() {
  using Test = BoundFilter::Test;
  constexpr uint64_t kAll = UINT64_MAX;
  const std::array<uint64_t, 12> numbers{0, 1, 5, 254, 255, 256, 300, 65'535, 65'536, kAll - 255, kAll - 1, kAll};
  for (const uint32_t bytes : {1u, 2u, 4u})
    for (const Test test : {Test::Less, Test::LessEqual, Test::Equal, Test::Greater, Test::GreaterEqual})
      for (const uint64_t k : numbers)
        for (const uint64_t add : {uint64_t{0}, uint64_t{1}, uint64_t{255}, uint64_t{70'000}})
          for (const uint64_t plus : {uint64_t{0}, uint64_t{3}}) {
            if (k > kAll - plus) continue;
            const BoundFilter filter{.column = 0, .bytes = bytes, .test = test, .at = 8, .add = add, .plus = plus};
            const std::array<uint64_t, 2> state{1, k};
            uint32_t lo = 0, hi = 0;
            const bool any = filter.resolve(reinterpret_cast<const std::byte*>(state.data()), lo, hi);
            bool same = true;
            const uint64_t largest = kAll >> (64 - 8 * bytes);
            for (const uint64_t from : {uint64_t{0}, largest > 70'000 ? uint64_t{69'990} : uint64_t{0}, largest - std::min<uint64_t>(largest, 1000)})
              for (uint64_t v = from; v <= std::min(largest, from + 1000); ++v) {
                const __int128 left = __int128{v} + add, right = __int128{k} + plus;
                const bool want = test == Test::Less ? left < right : test == Test::LessEqual ? left <= right : test == Test::Equal ? left == right : test == Test::Greater ? left > right : left >= right;
                same &= want == (any && v >= lo && v <= hi);
              }
            check(same, std::format("{} bytes, test {}, {} + {} and {}", bytes, static_cast<int>(test), k, plus, add));
          }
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

/// What the result of a query is made with.
void testRows() {
  std::mt19937_64 random(83);
  for (unsigned size : {1u, 2u, 3u, 8u}) {
    WorkerPool pool(size);
    for (uint64_t items : {0, 1, 2, 2047, 2048, 2049, 4096, 4097, 6145, 12'289, 100'000}) {
      const std::string what = std::format("{} rows, {} workers", items, size);
      std::vector<uint64_t> values(items);
      for (uint64_t& v : values) v = random();
      const auto isWanted = [](uint64_t v) { return v % 3 != 0; };
      std::vector<uint64_t> want;
      std::ranges::copy_if(values, std::back_inserter(want), isWanted);
      std::ranges::sort(want);

      auto rows = collect<uint64_t>(pool, items, [&](uint64_t begin, uint64_t end, std::vector<uint64_t>& found) {
        for (uint64_t i = begin; i < end; ++i)
          if (isWanted(values[i])) found.push_back(values[i]);
      });
      sortRows(pool, rows);
      check(rows == want, what + ": sorted");
      sortRows(pool, rows, std::greater{});
      std::ranges::reverse(want);
      check(rows == want, what + ": the other way round");

      const Lines lines = printLines(pool, rows, [](uint64_t v) { return std::to_string(v); });
      check(std::ranges::equal(lines, want, {}, {}, [](uint64_t v) { return std::to_string(v); }), what + ": printed");
    }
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
  Tpch view() const {
    return {.customer = TableView<Customer>::check({custkey.data(), segment.data()}, custkey.size()),
            .orders = TableView<Orders>::check({orderkey.data(), orderCustkey.data(), orderdate.data(), shippriority.data()}, orderkey.size()),
            .lineitem = lineitem.view()};
  }
};

Program<Q3State> q3Program(Compiler& compiler, const Tpch& tables, Strategy strategy, const Q3Params& q) {
  Program<Q3State> program(compiler, strategy);
  planQ3(program, tables, q);
  return program;
}

void testQ3(Strategy strategy) {
  Compiler compiler;
  size_t rows = 0;
  uint64_t seed = 53;
  for (const auto& [customers, orders, lineitems] : {std::array<size_t, 3>{0, 0, 0}, {1, 1, 1}, {0, 5, 5}, {5, 0, 5}, {5, 5, 0},
                                                     {40, 300, 900}, {1000, 9000, 70000}}) {
    for (bool dense : {false, true}) {
      const Q3Data data(customers, orders, lineitems, dense, ++seed);
      const Tpch tables = data.view();
      for (std::string_view segment : {"BUILDING", "BUIL", "MACHINERY", "MACHINERZ", "NONE"}) {
        for (uint64_t day : {0, 1200, 2557}) {
          const Q3Params q{segment, {day}};
          const Q3Result want = q3Reference(tables, q);
          rows += want.size();
          check(topQ3(*q3Program(compiler, tables, strategy, q).run(WorkerPool::serial())) == want && q3Baseline(tables, q) == want,
                std::format("Q3 with {} lineitems, segment {}, day {}", lineitems, segment, day));
        }
      }
    }
  }
  check(rows > 100, "the queries find something");

  WorkerPool pool(6);
  const Q3Data data(20'000, 60'000, 200'000, false, 73);
  const Tpch tables = data.view();
  for (uint64_t day : {500, 1200, 2000}) {
    const Q3Params q{std::string_view("BUILDING"), {day}};
    const Program<Q3State> query = q3Program(compiler, tables, strategy, q);
    const Q3Result want = q3Reference(tables, q);
    for (int i = 0; i < 10; ++i) check(topQ3(*query.run(pool), pool) == want && want.size() == 10, "Q3 by several workers");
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
  std::vector<uint32_t> keys = distinctKeys(6000, true, rng);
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
    check(fill.run(build.view(), state) == Status::Ok && state.table.size() == 5990, "insert");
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
  static constexpr const char* kName = "narrow";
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
  std::vector<uint64_t> frame(pipeline.code().frameBytes / sizeof(uint64_t));
  std::array<uint16_t, 1000> all;
  std::iota(all.begin(), all.end(), uint16_t{0});
  const auto view = data.view();
  const Morsel m{view.pointers(), 0, 1000, all.data(), 0};
  std::array<uint64_t, 10> registers{};
  callWithKnownRegisters(pipeline.code().fn, &m, frame.data(), registers.data());
  check(registers == std::array<uint64_t, 10>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, "x19 to x28 are restored");
  check(pipeline.code().entry != 0, "Q1 needs callee-saved registers, else this tests nothing");
}

/// What is known about a value behind a filter must not change the filter, nor a map that was made before.
void testAssumptions(Strategy strategy) {
  struct State {
    Count rows;
    Dec<0> mapped;
  };
  std::vector<uint32_t> a, b;
  for (uint32_t i = 0; i < 1000; ++i) a.push_back(i % 10), b.push_back(i);
  const WideData data(a, b);
  Compiler compiler;
  for (const auto& [lo, hi] : {std::pair<uint64_t, uint64_t>{1, 9}, {1, 8}, {3, 5}, {4, 4}, {0, 6}}) {
    const auto pipeline = compiler.compile<Wide, State>(a.size(), strategy, [&](auto s) {
      ir::Function& fn = *s[Wide::a].function();
      const ir::ValueId v = fn.inRange(s[Wide::a].id(), {0, 9});
      fn.filter(std::span(&v, 1));
      const ir::ValueId position = fn.wrap(ir::Op::Add, s[Wide::a].id(), fn.constant(0), {0, 9}), map = fn.map(position, std::array<uint8_t, 10>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
      const ir::ValueId fits = fn.inRange(position, {lo, hi});
      fn.filter(std::span(&fits, 1));
      fn.assume(position, {lo, hi});
      fn.sum({ir::kFrame}, static_cast<uint32_t>(offsetOf(&State::mapped)), map);
      ++s.state(&State::rows);
    });
    State state{};
    check(pipeline.run(data.view(), state) == Status::Ok && state.rows.raw == 100 * (hi - lo + 1) && state.mapped.raw == 100 * (hi * (hi + 1) - (lo - 1) * lo) / 2 + state.rows.raw,
          std::format("rows from {} to {}: {}, {}", lo, hi, state.rows.raw, state.mapped.raw));
  }
}

/// Pipelines that are published together run only then, and give their memory back together.
void testBatch(Strategy strategy) {
  struct State {
    Dec<0> sum;
    Count rows;
  };
  const WideData data({1, 2, 3}, {4, 5, 6});
  Compiler compiler;
  const auto plan = [](auto column) {
    return [column](auto s) { s.filter(s[column] >= 2_dec), s.state(&State::sum) += s[column], ++s.state(&State::rows); };
  };
  const auto sumOf = [&](const CompiledPipeline& p) {
    State state{};
    check(p.run(data.view().pointers(), 3, memoryOf(state), WorkerPool::serial()) == Status::Ok, "a pipeline of a batch");
    return std::pair(state.sum.raw, state.rows.raw);
  };
  for (int round = 0; round < 3; ++round) {
    CodeBlock block;
    std::vector<Pipeline<Wide, State>> pipelines;
    {
      const Compiler::Batch batch(compiler);
      for (const auto& column : {Wide::a, Wide::b}) pipelines.push_back(compiler.compile<Wide, State>(3, strategy, plan(column)));
      checkThrows<std::logic_error>([&] { sumOf(pipelines[0]); }, "a pipeline that has not been published");
      if (round == 0) checkThrows<ir::CompileError>([&] { compiler.compile<Wide, State>(3, strategy, [](auto) { throw ir::CompileError("no"); }); }, "no");
      block = batch.publish();
    }
    for (auto& p : pipelines) p.place(block);
    const auto alone = compiler.compile<Wide, State>(3, strategy, plan(Wide::b)); // not in the batch any more
    check(sumOf(pipelines[0]) == std::pair<uint64_t, uint64_t>(5, 2) && sumOf(pipelines[1]) == std::pair<uint64_t, uint64_t>(15, 3), "both pipelines of a batch");
    check(sumOf(alone) == std::pair<uint64_t, uint64_t>(15, 3), "a pipeline after a batch");
  }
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

// ---- Operators that only the larger queries need ---------------------------------------------------

inline constexpr std::array<std::string_view, 6> kFruitNames{"APPLE", "APPLE GREEN", "APPLE RED", "BANANA", "PEAR GREEN", "PLUM"};
using Fruit = Enum<kFruitNames>;

struct Notes {
  static constexpr const char* kName = "notes";
  static constexpr Column<Notes, Key<Notes>, uint32_t> key{0, "key", 0, UINT32_MAX};
  static constexpr Column<Notes, Text, Text> text{1, "text", 0};
  static constexpr Column<Notes, Text, Text> code{2, "code", 3};
  static constexpr Column<Notes, Fruit, uint8_t> fruit{3, "fruit", 0, Fruit::kMax};
  static constexpr Column<Notes, Dec<0>, uint16_t> k{4, "k", 5, 1004};
  static constexpr Column<Notes, Dec<0>, uint32_t> v{5, "v", 0, 1'000'000};
  static constexpr Column<Notes, Date, uint16_t> day{6, "day", 0, 2921};
  static constexpr auto columns() { return std::tuple{key, text, code, fruit, k, v, day}; }
};

/// A text column in its layout. The buffer ends right behind the padding, so that ASan sees longer reads.
std::vector<uint32_t> textColumn(const std::vector<std::string>& strings) {
  std::vector<uint32_t> begins{static_cast<uint32_t>((strings.size() + 1) * sizeof(uint32_t))};
  std::string all;
  for (const std::string& s : strings) all += s, begins.push_back(static_cast<uint32_t>(begins.front() + all.size()));
  const size_t words = begins.size();
  begins.resize(words + (all.size() + kTextPadding + 3) / 4);
  std::memcpy(begins.data() + words, all.data(), all.size());
  return begins;
}

struct NotesData {
  std::vector<uint32_t> key, v, textBytes, codeBytes;
  std::vector<std::string> text, code;
  std::vector<uint8_t> fruit;
  std::vector<uint16_t> k, day;

  /// Text over a small alphabet, so that it often matches, also across the border of two strings.
  NotesData(size_t rows, uint32_t keys, uint64_t seed) {
    std::mt19937_64 rng(seed);
    const auto random = [&](size_t length) {
      std::string s;
      while (s.size() < length) s += "aabcx"[rng() % 5];
      return s;
    };
    for (size_t i = 0; i < rows; ++i) {
      key.push_back(static_cast<uint32_t>(rng() % keys));
      text.push_back(random(rng() % 4 ? rng() % 40 : 0));
      code.push_back(random(3 + rng() % 3));
      fruit.push_back(static_cast<uint8_t>(rng() % kFruitNames.size()));
      k.push_back(static_cast<uint16_t>(5 + rng() % 1000));
      v.push_back(static_cast<uint32_t>(rng() % 1'000'001));
      day.push_back(static_cast<uint16_t>(rng() % 2922));
    }
    textBytes = textColumn(text);
    codeBytes = textColumn(code);
  }
  TableView<Notes> view() const {
    return TableView<Notes>::check({key.data(), textBytes.data(), codeBytes.data(), fruit.data(), k.data(), v.data(), day.data()}, key.size());
  }
};

/// Rows that a pipeline let through: how many and which.
struct RowsState {
  Count rows;
  Count positions;
  bool operator==(const RowsState&) const = default;
};
template <class F>
RowsState rowsWhere(size_t rows, F&& f) {
  RowsState s;
  for (size_t i = 0; i < rows; ++i)
    if (f(i)) ++s.rows.raw, s.positions.raw += i;
  return s;
}
/// Adds what `rowsWhere` returns to a pipeline.
template <class State>
void collectRows(const Scan<Notes, State>& s) {
  ++s.state(&State::rows);
  const auto row = s.row();
  s.state(&State::positions) += Val<Count>(row.function(), row.id());
}

/// LIKE as its definition says, without any cleverness.
bool matchesNaively(std::string_view s, std::string_view pattern) {
  if (pattern.empty()) return s.empty();
  if (pattern.front() == '%') return matchesNaively(s, pattern.substr(1)) || (!s.empty() && matchesNaively(s.substr(1), pattern));
  return !s.empty() && s.front() == pattern.front() && matchesNaively(s.substr(1), pattern.substr(1));
}

void testSqlTypes() {
  check(Fruit("BANANA").raw == 3 && Fruit::at(3).view() == "BANANA" && Fruit("APPLE") < Fruit("PLUM"), "names have positions");
  checkThrows<std::out_of_range>([] { Fruit("KIWI"); }, "unknown name");
  static_assert(Maybe<Fruit>::kMax == Fruit::kMax + 1 && !Maybe<Fruit>{} && *Maybe<Fruit>::of(Fruit::at(0)) == Fruit::at(0));
  check(yearOf(date(1992, 12, 31)).number() == 1992 && yearOf(date(1993, 1, 1)).number() == 1993, "year of a date");
  check(addMonths(1995, 11, 3) == date(1996, 2, 1) && addMonths(1995, 1, 1) == date(1995, 2, 1) && addMonths(1995, 12, 1) == date(1996, 1, 1), "months");
  check(signedDecimal<2>(-5) == "-0.05" && signedDecimal<2>(1234) == "12.34" && signedDecimal<2>(INT64_MIN) == "-92233720368547758.08", "signed");
  check(toString(Balance{100'000 - 99'999}) == "-999.99" && toString(Balance{100'001}) == "0.01", "balance");
  using Three = Combined<Flag, Fruit, Year>;
  static_assert(Three::kMax == 2 * 6 * 8 - 1);
  const Three c{1 * 48 + 4 * 8 + 7};
  check(c.get<0>().raw == 1 && c.get<1>().raw == 4 && c.get<2>().raw == 7, "parts of a combination");
  const Pair<Key<Notes>, Fruit> pair{(uint64_t{7} << 32) | 5};
  check(pair.first().raw == 7 && pair.second().raw == 5, "parts of a pair");
}

void testLikePattern() {
  std::mt19937_64 rng(101);
  size_t matches = 0;
  for (int i = 0; i < 200'000; ++i) {
    std::string pattern, s;
    for (size_t n = rng() % 8; pattern.size() < n;) pattern += "ab%"[rng() % 3];
    if (std::ranges::count(pattern, '%') > 4) continue;
    for (size_t n = rng() % 10; s.size() < n;) s += "ab"[rng() % 2];
    const bool want = matchesNaively(s, pattern);
    matches += want;
    check(LikePattern(pattern).matches(s) == want, std::format("'{}' LIKE '{}'", s, pattern));
  }
  check(matches > 10'000, "some strings match");
  check(LikePattern("%ab%c%").floating() == "ab" && LikePattern("ab%c%").floating().empty() && LikePattern("%ab").floating().empty(), "floating text");
}

/// Prefixes are compared several characters at a time, and each of them has to count.
void testPrefixes() {
  const std::string letters = "abcdefghijklmnopqrst";
  for (size_t n = 1; n <= letters.size(); ++n) {
    const std::string prefix = letters.substr(0, n);
    std::vector<std::string> texts{prefix + "z", "", prefix + "yz"};
    for (size_t i = 0; i < n; ++i) {
      texts.push_back(prefix + "z");
      texts.back()[i] = '-';
      texts.push_back(prefix.substr(0, i));
    }
    texts.push_back(prefix);
    const auto column = textColumn(texts);
    const void* const columns[] = {column.data()};
    for (const std::string& pattern : {prefix + "%", prefix, prefix + "%z", prefix + "%y%", prefix + "_"})
      for (const bool wanted : {true, false}) {
        std::vector<uint8_t> got(texts.size());
        const TextFilter filter{.column = 0, .wanted = wanted, .pattern = LikePattern(pattern)};
        testRows(columns, 0, static_cast<uint32_t>(texts.size()), filter, got.data());
        for (size_t i = 0; i < texts.size(); ++i) check(got[i] == filter.matches(texts[i]), std::format("'{}' {} '{}'", texts[i], wanted ? "like" : "not like", pattern));
      }
  }
}

void testText(Strategy strategy, WorkerPool& pool) {
  Compiler compiler;
  for (size_t rows : {0, 1, 1023, 1025, 30'000}) {
    const NotesData data(rows, 100, 103 + rows);
    const auto view = data.view();
    const auto run = [&](auto plan, auto accepts, const std::string& what) {
      const auto pipeline = compiler.compile<Notes, RowsState>(rows, strategy, [&](auto s) {
        plan(s);
        collectRows(s);
      });
      const RowsState want = rowsWhere(rows, accepts);
      for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
        RowsState got;
        check(pipeline.run(view, got, *p) == Status::Ok && got == want, std::format("{} over {} rows", what, rows));
      }
      return want.rows.raw;
    };
    for (std::string_view pattern : {"%abca%", "%a%", "%cab%aa%", "%xaabc%b%", "%abc", "abc%", "a%c", "%", "", "%%", "%aabcxaabcxaabcxaabcx%"}) {
      const LikePattern like(pattern);
      run([&](auto s) { s.like(Notes::text, pattern); }, [&](size_t i) { return like.matches(data.text[i]); }, std::format("LIKE '{}'", pattern));
      const auto others = run([&](auto s) { s.notLike(Notes::text, pattern); }, [&](size_t i) { return !like.matches(data.text[i]); },
                              std::format("NOT LIKE '{}'", pattern));
      if (rows == 30'000 && pattern == "%abca%") check(others > 1000 && others < 29'000, "the pattern decides something");
      run([&](auto s) {
            s.like(Notes::text, pattern);
            s.filter(s[Notes::k] >= 300_dec, s[Notes::fruit] != "PLUM");
          },
          [&](size_t i) { return like.matches(data.text[i]) && data.k[i] >= 300 && data.fruit[i] != 5; }, "LIKE and more");
    }
    run([](auto s) { s.filter(s.character(Notes::code, 0) == Char{'a'}, s.character(Notes::code, 2) != Char{'b'}); },
        [&](size_t i) { return data.code[i][0] == 'a' && data.code[i][2] != 'b'; }, "characters");
    run([](auto s) {
          s.filter(s[Notes::k] < 500_dec);
          s.filter(s.character(Notes::code, 1) == s.character(Notes::code, 2));
        },
        [&](size_t i) { return data.k[i] < 500 && data.code[i][1] == data.code[i][2]; }, "characters behind a filter");
  }
  for (size_t before : {0, 1, 15, 16, 17, 31, 32}) { // the only match is the end of all text
    NotesData data(3, 1, 104);
    data.text = {"", std::string(before, 'x') + "abca", ""};
    data.textBytes = textColumn(data.text);
    const auto pipeline = compiler.compile<Notes, RowsState>(3, strategy, [](auto s) {
      s.like(Notes::text, "%abca%");
      collectRows(s);
    });
    RowsState got;
    check(pipeline.run(data.view(), got) == Status::Ok && got == RowsState{{1}, {1}}, "match at the very end");
  }
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, RowsState>(1, strategy, [](auto s) { s.filter(s.character(Notes::code, 3) == Char{'a'}); });
  }, "character that may not exist");
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, RowsState>(1, strategy, [](auto s) {
      ++s.state(&RowsState::rows);
      s.like(Notes::text, "%a%");
    });
  }, "LIKE behind an effect");
}

Val<Dec<0>> asNumber(Val<Date> v) { return {v.function(), v.id()}; }

/// Comparisons of two values, and functions of a value that become tables.
void testComparisonsAndMaps(Strategy strategy) {
  const NotesData data(20'000, 1000, 107);
  const auto view = data.view();
  Compiler compiler;
  const auto run = [&](auto plan, auto accepts, const std::string& what) {
    const auto pipeline = compiler.compile<Notes, RowsState>(view.rows(), strategy, [&](auto s) {
      plan(s);
      collectRows(s);
    });
    RowsState got;
    check(pipeline.run(view, got) == Status::Ok && got == rowsWhere(view.rows(), accepts), what);
  };
  const auto k = [&](size_t i) { return uint64_t{data.k[i]}; };
  // Each alone, and as the second of two predicates, which takes another instruction.
  const auto compare = [&](auto runtime, auto plain, const char* what) {
    const auto day = [&](size_t i) { return uint64_t{data.day[i]}; };
    run([&](auto s) { s.filter(runtime(s[Notes::k], asNumber(s[Notes::day]))); },
        [&](size_t i) { return plain(k(i), day(i)); }, what);
    run([&](auto s) { s.filter(s[Notes::v] <= 700000_dec, runtime(s[Notes::k], asNumber(s[Notes::day]))); },
        [&](size_t i) { return data.v[i] <= 700'000 && plain(k(i), day(i)); }, what);
    run([&](auto s) { // 64 bits wide, with equal pairs
          const auto square = s[Notes::k] * s[Notes::k] * 1000000_dec, other = s[Notes::k] * 500000000_dec;
          s.filter(s[Notes::v] <= 700000_dec, runtime(square, other));
        },
        [&](size_t i) { return data.v[i] <= 700'000 && plain(k(i), uint64_t{500}); }, what);
  };
  compare([](auto a, auto b) { return a < b; }, std::less{}, "less");
  compare([](auto a, auto b) { return a <= b; }, std::less_equal{}, "at most");
  compare([](auto a, auto b) { return a == b; }, std::equal_to{}, "equal");
  compare([](auto a, auto b) { return a != b; }, std::not_equal_to{}, "not equal");
  run([](auto s) { s.filter(s[Notes::k] != 77_dec, s[Notes::v] > 5_dec); }, [&](size_t i) { return k(i) != 77 && data.v[i] > 5; }, "not a constant");
  run([](auto s) { s.filter(s[Notes::k] == s[Notes::k]); }, [](size_t) { return true; }, "equal to itself");

  // Sets that are an interval, scattered, empty and everything.
  const auto set = [&](auto f, const char* what) {
    run([&](auto s) { s.filter(where(s[Notes::k], [&](Dec<0> d) { return f(d.raw); })); }, [&](size_t i) { return f(k(i)); }, what);
  };
  set([](uint64_t d) { return d >= 200 && d < 300; }, "interval");
  set([](uint64_t d) { return d == 5 || d == 1004; }, "both ends");
  set([](uint64_t d) { return d % 3 == 0; }, "every third");
  set([](uint64_t) { return false; }, "nothing");
  set([](uint64_t) { return true; }, "everything");
  set([](uint64_t d) { return d == 1004; }, "the last");
  for (std::string_view pattern : {"APPLE%", "%GREEN", "%", "KIWI", "%E%E%", "PLUM"}) {
    const LikePattern p(pattern);
    run([&](auto s) { s.filter(like(s[Notes::fruit], pattern)); }, [&](size_t i) { return p.matches(kFruitNames[data.fruit[i]]); }, "LIKE a name");
    run([&](auto s) { s.filter(notLike(s[Notes::fruit], pattern)); }, [&](size_t i) { return !p.matches(kFruitNames[data.fruit[i]]); }, "NOT LIKE a name");
  }
  run([](auto s) { s.filter(year(s[Notes::day]) == Year{3}); }, [&](size_t i) { return yearOf({data.day[i]}).raw == 3; }, "year");
  run([](auto s) { // a map of a map, and maps with other smallest values
        const auto tens = map<Dec<0>>(s[Notes::k], [](Dec<0> d) { return Dec<0>{d.raw / 10}; });
        s.filter(map<Dec<0>>(tens, [](Dec<0> d) { return Dec<0>{d.raw % 7}; }) == 3_dec);
      },
      [&](size_t i) { return k(i) / 10 % 7 == 3; }, "map of a map");
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, RowsState>(1, strategy, [](auto s) { map<Dec<0>>(s[Notes::v], [](Dec<0>) { return 1_dec; }); });
  }, "map of too many values");
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, RowsState>(1, strategy, [](auto s) { map<Dec<0>>(s[Notes::k], [](Dec<0> d) { return d; }); });
  }, "map to large values");

  // Groups by a combination of values.
  using Groups = Combined<Fruit, Flag, Year>;
  struct Group {
    Count rows;
  };
  struct GroupState {
    std::array<Group, Groups::kMax + 1> groups;
  };
  const auto pipeline = compiler.compile<Notes, GroupState>(view.rows(), strategy, [](auto s) {
    s.filter(s[Notes::k] > 100_dec);
    const auto odd = map<Flag>(s[Notes::k], [](Dec<0> d) { return Flag{d.raw % 2}; });
    ++s.groupBy(&GroupState::groups, combined(s[Notes::fruit], odd, year(s[Notes::day])))[&Group::rows];
  });
  GroupState got{}, want{};
  for (size_t i = 0; i < view.rows(); ++i)
    if (k(i) > 100) ++want.groups[(data.fruit[i] * 2u + k(i) % 2) * 8 + yearOf({data.day[i]}).raw].rows.raw;
  check(pipeline.run(view, got) == Status::Ok && std::memcmp(&got, &want, sizeof got) == 0, "groups by a combination");
}

/// Fields of every width, keys beyond the end, sums, minima and maxima, by one worker and by many.
void testDenseTable(Strategy strategy, WorkerPool& pool) {
  struct Entry { // no power of two, so that the address takes a multiplication
    using Key = umb::Key<Notes>;
    Dec<0> sum;
    Count rows;
    Count constant;
    Stored<Dec<0>, uint32_t> least, most;
    Stored<Maybe<Row>, uint32_t> row;
    Stored<Dec<0>, uint16_t> k;
    Stored<Flag, uint8_t> seen;
    Stored<Maybe<Fruit>, uint8_t> fruit;
  };
  static_assert(sizeof(Entry) == 40);
  struct State {
    DenseTable<Entry> table;
    Count rows;
    Dec<0> sum;
  };
  constexpr uint32_t kKeys = 700;
  // One row for each even key, then many for all.
  NotesData build(kKeys / 2, 1, 109);
  for (uint32_t i = 0; i < build.key.size(); ++i) build.key[i] = 2 * i;
  const NotesData probe(50'000, kKeys + 100, 113);
  Compiler compiler;
  const auto fill = compiler.compile<Notes, State>(build.key.size(), strategy, [](auto s) {
    const auto e = s.at(&State::table, s[Notes::key]);
    e.set(&Entry::least, Dec<0>{UINT32_MAX});
    e.set(&Entry::row, just(s.row()));
    e.set(&Entry::k, s[Notes::k]);
    e.set(&Entry::fruit, just(s[Notes::fruit]));
    e.set(&Entry::constant, Count{uint64_t{1} << 40});
    e.mark(&Entry::seen);
  });
  const auto aggregate = compiler.compile<Notes, State>(probe.key.size(), strategy, [](auto s) {
    s.filter(s[Notes::k] <= 900_dec);
    const auto e = s.at(&State::table, s[Notes::key]);
    s.filter(e.marked(&Entry::seen));
    s.filter(s[Notes::k] != e.get(&Entry::k));
    e.min(&Entry::least, s[Notes::v]);
    e.max(&Entry::most, s[Notes::v]);
    e[&Entry::sum] += s[Notes::v];
    ++e[&Entry::rows];
    ++s.state(&State::rows);
  });
  const auto read = compiler.compile<Notes, State>(probe.key.size(), strategy, [](auto s) {
    const auto e = s.at(&State::table, s[Notes::key]), fixed = s.at(&State::table, Key<Notes>{4});
    const auto fruit = e.get(&Entry::fruit);
    s.filter(e.get(&Entry::constant) > Count{0}, has(fruit), fruit != fixed.get(&Entry::fruit), e.get(&Entry::rows) >= Count{60});
    ++s.state(&State::rows);
    s.state(&State::sum) += e.get(&Entry::k);
  });
  const auto skipped = compiler.compile<Notes, State>(probe.key.size(), strategy, [](auto s) {
    s.filter(s.at(&State::table, s[Notes::key]).unmarked(&Entry::seen));
    ++s.state(&State::rows);
  });

  std::vector<Entry> want(kKeys - 1);
  for (uint32_t i = 0; i < build.key.size(); ++i)
    want[build.key[i]] = {{}, {}, {uint64_t{1} << 40}, {UINT32_MAX}, {}, {i + 1}, {build.k[i]}, {1}, {static_cast<uint8_t>(build.fruit[i] + 1)}};
  uint64_t rows = 0, unmarked = 0;
  for (size_t i = 0; i < probe.key.size(); ++i) {
    if (probe.key[i] >= want.size()) continue;
    Entry& e = want[probe.key[i]];
    unmarked += !e.seen.raw;
    if (probe.k[i] > 900 || !e.seen.raw || e.k.raw == probe.k[i]) continue;
    e.least.raw = std::min(e.least.raw, probe.v[i]);
    e.most.raw = std::max(e.most.raw, probe.v[i]);
    e.sum.raw += probe.v[i];
    ++e.rows.raw, ++rows;
  }
  uint64_t readRows = 0, readSum = 0;
  for (size_t i = 0; i < probe.key.size(); ++i) {
    if (probe.key[i] >= want.size()) continue;
    const Entry& e = want[probe.key[i]];
    if (e.fruit.raw && e.fruit.raw != want[4].fruit.raw && e.rows.raw >= 60) ++readRows, readSum += e.k.raw;
  }
  check(readRows > 100 && readRows < rows, "the fields decide something");
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    State state;
    checkThrows<std::logic_error>([&] { static_cast<void>(fill.run(build.view(), state, *p)); }, "dense table that is not reserved");
    state.table.reserve(build.view().largest(Notes::key), *p);
    check(state.table.entries().size() == want.size(), "an entry for every key");
    check(fill.run(build.view(), state, *p) == Status::Ok && aggregate.run(probe.view(), state, *p) == Status::Ok, "dense pipelines");
    check(state.rows.raw == rows, "rows with an entry");
    check(std::memcmp(state.table.entries().data(), want.data(), want.size() * sizeof(Entry)) == 0, "entries of the dense table");
    state.rows = {};
    check(read.run(probe.view(), state, *p) == Status::Ok && state.rows.raw == readRows && state.sum.raw == readSum, "fields of the dense table");
    state.rows = {};
    check(skipped.run(probe.view(), state, *p) == Status::Ok && state.rows.raw == unmarked, "entries without a mark");
  }
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, State>(1, strategy, [](auto s) {
      const auto e = s.at(&State::table, s[Notes::key]);
      ++e[&Entry::rows];
      s.filter(e.get(&Entry::rows) > Count{0});
    });
  }, "reading a field that the pipeline aggregates");
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, State>(1, strategy, [](auto s) {
      s.filter(s.at(&State::table, Key<Notes>{4}).get(&Entry::rows) > Count{0});
      ++s.at(&State::table, s[Notes::key])[&Entry::rows]; // may be the same entry
    });
  }, "aggregating a field that the pipeline has read");
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, State>(1, strategy, [](auto s) {
      const auto fruit = s[Notes::fruit]; // fits the field, but is no flag
      s.at(&State::table, s[Notes::key]).set(&Entry::seen, Val<Flag>(fruit.function(), fruit.id()));
    });
  }, "value that is too large for its type");
  checkThrows<ir::CompileError>([&] {
    compiler.compile<Notes, State>(1, strategy, [](auto s) { pair(s[Notes::fruit], s[Notes::v] * 100000_dec); });
  }, "value that is too large for half a pair");
}

/// Sums in arrays of the workers: counts that fill their byte, and entries that held something before.
void testOwnSums(Strategy strategy, WorkerPool& pool) {
  struct Entry { // no power of two
    using Key = Dec<0>;
    Dec<0> sum, product;
    Count rows, before;
    Stored<Flag, uint8_t> skipped;
  };
  struct Single {
    using Key = Dec<0>;
    Count rows;
  };
  struct State {
    DenseTable<Entry> table;
    DenseTable<Single> counts;
    Count rows;
  };
  static_assert(sizeof(Entry) == 40);
  constexpr uint32_t kKeys = 5000;
  std::vector<uint32_t> a, b;
  // Key 0 has 255 rows and so on, key 4 many, and key 5 none.
  for (const size_t rows : {255, 256, 257, 512, 70'000}) a.resize(a.size() + rows, a.empty() ? 0 : a.back() + 1);
  std::mt19937_64 rng(127);
  while (a.size() < 200'000) a.push_back(static_cast<uint32_t>(6 + rng() % kKeys)); // some lie beyond the end
  std::ranges::shuffle(a, rng);
  for (size_t i = 0; i < a.size(); ++i) b.push_back(static_cast<uint32_t>(rng()));

  Compiler compiler;
  const auto plan = [](auto s) {
    s.filter(s.at(&State::table, s[Wide::a]).unmarked(&Entry::skipped));
    const auto e = s.own(&State::table, s[Wide::a]);
    e[&Entry::sum] += s[Wide::b] * s[Wide::c];     // cannot overflow
    e[&Entry::product] += s[Wide::b] * s[Wide::b]; // needs a check
    ++e[&Entry::rows];
    ++s.own(&State::counts, s[Wide::a])[&Single::rows];
    ++s.state(&State::rows);
  };
  const auto pipeline = compiler.compile<Wide, State>(a.size(), strategy, plan);
  const auto prepare = [&](State& state, WorkerPool& p) {
    state.table.reserve(kKeys - 1, p);
    state.counts.reserve(kKeys - 1, p);
    for (uint32_t key = 0; key < kKeys; ++key) state.table[key] = {{key}, {2 * key}, {3 * key}, {4 * key}, {key % 10 == 9}};
  };
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    State state;
    checkThrows<std::logic_error>([&] { static_cast<void>(pipeline.run(WideData(a, b).view(), state, *p)); }, "own sums of a table that is not reserved");
    prepare(state, *p);
    check(pipeline.run(WideData(a, b).view(), state, *p) == Status::Overflow, "overflow in the array of a worker");
  }

  for (uint32_t& v : b) v >>= 9; // now even the squares fit
  const WideData data(a, b);
  State want;
  prepare(want, WorkerPool::serial());
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i] >= kKeys || want.table[a[i]].skipped.raw) continue;
    Entry& e = want.table[a[i]];
    e.sum.raw += uint64_t{b[i]} * 7, e.product.raw += uint64_t{b[i]} * b[i], ++e.rows.raw, ++want.counts[a[i]].rows.raw, ++want.rows.raw;
  }
  check(want.counts[0].rows.raw == 255 && want.counts[2].rows.raw == 257 && want.counts[5].rows.raw == 0, "the counts that are hard");
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    for (int i = 0; i < 5; ++i) { // from the second time on with memory that is not zero
      State state;
      prepare(state, *p);
      check(pipeline.run(data.view(), state, *p) == Status::Ok && state.rows == want.rows, "pipeline with own sums");
      check(std::memcmp(state.table.entries().data(), want.table.entries().data(), kKeys * sizeof(Entry)) == 0, "own sums");
      check(std::memcmp(state.counts.entries().data(), want.counts.entries().data(), kKeys * sizeof(Single)) == 0, "own counts");
    }
    // One worker is enough for these, so the arrays of the others stay as they were after the last run.
    State few;
    prepare(few, *p);
    few.table[a[0]].skipped = {};
    check(pipeline.run(WideData({a[0], kKeys}, {1, 1}).view(), few, *p) == Status::Ok && few.rows.raw == 1, "one row");
    uint64_t counted = 0;
    for (const Single& s : few.counts.entries()) counted += s.rows.raw;
    check(counted == 1, "arrays of workers without rows");

    State state;
    prepare(state, *p);
    state.table[kKeys - 2].product.raw = ~0ull; // the last key that is not skipped
    check(pipeline.run(data.view(), state, *p) == Status::Overflow, "overflow when the arrays are added up");
  }

  checkThrows<ir::CompileError>([&] {
    (void)compiler.compile<Wide, State>(1, strategy, [](auto s) {
      ++s.own(&State::table, s[Wide::a])[&Entry::rows];
      s.filter(s.at(&State::table, s[Wide::b]).get(&Entry::rows) > Count{0});
    });
  }, "reading a field that has own sums");

  // More arrays than have room in the code of a pipeline without allocating.
  struct Many {
    DenseTable<Single> a, b, c, d, e, f;
  };
  constexpr std::array kTables{&Many::a, &Many::b, &Many::c, &Many::d, &Many::e, &Many::f};
  for (uint32_t& v : a) v %= kKeys;
  const std::vector<uint32_t> reversed(a.rbegin(), a.rend());
  const auto many = compiler.compile<Wide, Many>(a.size(), strategy, [&](auto s) {
    for (size_t i = 0; i < kTables.size(); ++i) ++s.own(kTables[i], s[i % 2 ? Wide::b : Wide::a])[&Single::rows];
  });
  std::vector<uint64_t> counts(kKeys); // for both columns, which have the same values
  for (const uint32_t v : a) ++counts[v];
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    Many state;
    for (const auto table : kTables) (state.*table).reserve(kKeys - 1, *p);
    check(many.run(WideData(a, reversed).view(), state, *p) == Status::Ok, "pipeline with many own sums");
    for (size_t i = 0; i < kTables.size(); ++i)
      for (uint32_t key = 0; key < kKeys; ++key)
        if (const uint64_t got = (state.*kTables[i])[key].rows.raw, want = counts[key]; got != want)
          return check(false, std::format("own sums {}: {} rows of key {} instead of {}", i, got, key, want));
  }
}

/// Keys of 64 bits, and entries that are merged.
void testMergedEntries(Strategy strategy, WorkerPool& pool) {
  struct Entry {
    using Key = Pair<umb::Key<Notes>, Fruit>;
    WideHeader header;
    Dec<0> sum;
    Count rows;
    static void merge(Entry& into, const Entry& from) {
      into.sum.raw += from.sum.raw;
      into.rows.raw += from.rows.raw;
    }
  };
  struct State {
    HashTable<Entry> table;
    Count rows;
    Dec<0> sum;
  };
  Compiler compiler;
  for (uint32_t keys : {1u, 40u, 100'000u}) { // the keys of a pair differ in the upper half only, too
    const NotesData data(60'000, keys, 127 + keys);
    const auto view = data.view();
    const auto fill = compiler.compile<Notes, State>(view.rows(), strategy, [](auto s) {
      s.filter(s[Notes::k] > 50_dec);
      const auto e = s.insert(&State::table, pair(s[Notes::key], s[Notes::fruit]));
      e.set(&Entry::rows, Count{1});
      e[&Entry::sum] += s[Notes::v];
    });
    const auto probe = compiler.compile<Notes, State>(view.rows(), strategy, [](auto s) {
      const auto e = s.lookup(&State::table, pair(s[Notes::key], map<Fruit>(s[Notes::fruit], [](Fruit f) { return Fruit::at((f.raw + 1) % 6); })));
      s.filter(e.get(&Entry::rows) > Count{0});
      ++s.state(&State::rows);
    });
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> want;
    for (size_t i = 0; i < view.rows(); ++i) {
      if (data.k[i] <= 50) continue;
      auto& [sum, rows] = want[uint64_t{data.key[i]} << 32 | data.fruit[i]];
      sum += data.v[i];
      ++rows;
    }
    uint64_t found = 0;
    for (size_t i = 0; i < view.rows(); ++i) found += want.contains(uint64_t{data.key[i]} << 32 | (data.fruit[i] + 1) % 6);
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      State state;
      check(fill.run(view, state, *p) == Status::Ok, "insert");
      size_t entries = 0;
      bool same = true;
      state.table.forEach([&](const Entry& e) {
        const auto w = want.find(e.header.key);
        same &= w != want.end() && w->second == std::pair(e.sum.raw, e.rows.raw);
        ++entries;
      });
      check(same && entries == want.size(), std::format("groups of {} keys", keys));
      check(probe.run(view, state, *p) == Status::Ok && state.rows.raw == found, "lookup of wide keys");
    }
  }
}

/// Several instructions that change the same field. Each of them would fit 64 bits, but not all together.
void testSumBounds(Strategy strategy, WorkerPool& pool) {
  struct Entry {
    using Key = Dec<0>;
    Dec<0> sum;
    Count rows;
  };
  struct Joined {
    using Key = Dec<0>;
    EntryHeader header;
    Dec<0> sum;
    Count rows;
  };
  struct Group {
    Dec<0> sum;
    Count rows;
  };
  struct State {
    Dec<0> sum;
    Count rows;
    std::array<Group, 2> groups;
    DenseTable<Entry> dense;
    HashTable<Joined> joined, added;
  };
  constexpr uint32_t m = UINT32_MAX;
  Compiler compiler;
  const auto prepare = [](State& state, WorkerPool& p) {
    state.dense.reserve(1, p);
    state.joined.reserve(1, sizeof(Joined));
    state.joined.append(0);
    state.joined.build();
  };
  // One row, so that the largest product is within the bound of a single sum. The column c is always 7.
  const auto product = [](auto s) { return s[Wide::a] * s[Wide::b]; };
  const auto zero = [](auto s) { return Val<Dec<0>>(s[Wide::a].function(), s[Wide::a].function()->constant(0)); };
  const auto twice = [&](const char* what, auto add, auto sumOf) {
    const auto pipeline = compiler.compile<Wide, State>(1, strategy, [&](auto s) {
      s.filter(s[Wide::a] > 0_dec);
      add(s, product(s));
    });
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      State fits, overflows;
      prepare(fits, *p), prepare(overflows, *p);
      check(pipeline.run(WideData({1u << 31}, {m}).view(), fits, *p) == Status::Ok && sumOf(fits) == (uint64_t{m} << 32), std::format("{}: fits", what));
      check(pipeline.run(WideData({m}, {m}).view(), overflows, *p) == Status::Overflow, std::format("{}: overflow", what));
    }
  };
  twice("two sums in the state", [](auto s, auto x) { s.state(&State::sum) += x, s.state(&State::sum) += x; }, [](const State& s) { return s.sum.raw; });
  twice("two sums of a group, which is found in two ways", [&](auto s, auto x) {
    s.groupBy(&State::groups, s[Wide::c])[&Group::sum] += x; // the smallest key is 7
    s.groupBy(&State::groups, zero(s))[&Group::sum] += x;    // and here 0
  }, [](const State& s) { return s.groups[0].sum.raw; });
  twice("two handles of an entry", [&](auto s, auto x) {
    s.at(&State::dense, zero(s))[&Entry::sum] += x;
    s.at(&State::dense, Dec<0>{0})[&Entry::sum] += x;
  }, [](const State& s) { return s.dense[0].sum.raw; });
  twice("a shared sum and one of the worker", [&](auto s, auto x) {
    s.at(&State::dense, zero(s))[&Entry::sum] += x;
    s.own(&State::dense, zero(s))[&Entry::sum] += x;
  }, [](const State& s) { return s.dense[0].sum.raw; });
  twice("two lookups of an entry", [&](auto s, auto x) {
    s.lookup(&State::joined, zero(s))[&Joined::sum] += x;
    s.lookup(&State::joined, zero(s))[&Joined::sum] += x;
  }, [](const State& s) { return const_cast<State&>(s).joined.find(0)->sum.raw; });
  twice("a new entry", [&](auto s, auto x) {
    const auto e = s.insert(&State::added, zero(s));
    e[&Joined::sum] += x, e[&Joined::sum] += x;
  }, [](const State& s) { return const_cast<State&>(s).added.find(0)->sum.raw; });

  // A count is what makes the sum too large: a * b + 2 * a = 2^64 - 1, and 1 more.
  const auto counts = [&](const char* what, auto place, auto rowsOf) {
    for (const bool counted : {false, true}) {
      const auto pipeline = compiler.compile<Wide, State>(1, strategy, [&](auto s) {
        s.filter(s[Wide::a] > 0_dec);
        const auto as = [](auto v) { return Val<Count>(v.function(), v.id()); };
        place(s) += as(product(s));
        place(s) += as(s[Wide::a] * 2_dec);
        if (counted) ++place(s);
      });
      for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
        State state;
        prepare(state, *p);
        const Status status = pipeline.run(WideData({m}, {m}).view(), state, *p);
        check(counted ? status == Status::Overflow : status == Status::Ok && rowsOf(state) == ~0ull, std::format("{}: {}", what, counted ? "one too many" : "fits"));
      }
    }
  };
  counts("count in the state", [](auto s) { return s.state(&State::rows); }, [](const State& s) { return s.rows.raw; });
  counts("count of a group", [&](auto s) { return s.groupBy(&State::groups, zero(s))[&Group::rows]; }, [](const State& s) { return s.groups[0].rows.raw; });
  counts("count of an entry", [&](auto s) { return s.at(&State::dense, zero(s))[&Entry::rows]; }, [](const State& s) { return s.dense[0].rows.raw; });

  // The counts of a worker have one byte and go to the entry each time this is full: for 600 rows twice, before the end.
  for (const size_t rows : {300, 600}) {
    WideData data(std::vector<uint32_t>(rows, 0), std::vector<uint32_t>(rows, 0));
    data.a[0] = data.a[1] = m, data.b[0] = m, data.b[1] = 1;
    data.a[2] = m - 300, data.b[2] = 1; // altogether 2^64 - 1 - 300
    const auto pipeline = compiler.compile<Wide, State>(rows, strategy, [&](auto s) {
      s.at(&State::dense, zero(s))[&Entry::rows] += Val<Count>(product(s).function(), product(s).id());
      ++s.own(&State::dense, zero(s))[&Entry::rows];
    });
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      State state;
      prepare(state, *p);
      const Status status = pipeline.run(data.view(), state, *p);
      check(rows == 300 ? status == Status::Ok && state.dense[0].rows.raw == ~0ull : status == Status::Overflow, std::format("{} counts of a worker", rows));
    }
  }

  // Two pipelines that add to the same entry.
  const auto add = [&](auto s) { s.at(&State::dense, zero(s))[&Entry::sum] += product(s); };
  const auto lookupAndAdd = [&](auto s) { s.lookup(&State::joined, zero(s))[&Joined::sum] += product(s); };
  const WideData most({m}, {m}), half({1u << 31}, {m});
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    const auto alone = compiler.compile<Wide, State>(1, strategy, add);
    const auto aloneJoined = compiler.compile<Wide, State>(1, strategy, lookupAndAdd);
    State state;
    prepare(state, *p);
    check(alone.run(half.view(), state, *p) == Status::Ok && aloneJoined.run(half.view(), state, *p) == Status::Ok, "the first pipeline");
    checkThrows<std::logic_error>([&] { (void)alone.run(half.view(), state, *p); }, "a pipeline that was compiled for an empty table");
    checkThrows<std::logic_error>([&] { (void)aloneJoined.run(half.view(), state, *p); }, "the same for a hash table");

    const auto both = [&](const WideData& data) -> std::optional<uint64_t> {
      Program<State> program(compiler, strategy);
      program.then(prepare);
      program.scan(data.view(), add);
      program.scan(data.view(), add); // knows about the other one
      try {
        return program.run(*p)->dense[0].sum.raw;
      } catch (const std::overflow_error&) {
        return {};
      }
    };
    check(both(half) == uint64_t{m} << 32 && !both(most), "two pipelines of a program");
  }
  // Small sums leave enough room, so the same pipeline may run again and again.
  const auto small = compiler.compile<Wide, State>(1, strategy, [&](auto s) { ++s.at(&State::dense, zero(s))[&Entry::rows]; });
  State state;
  prepare(state, pool);
  for (int i = 0; i < 100; ++i) check(small.run(most.view(), state) == Status::Ok, "a small sum");
  check(state.dense[0].rows.raw == 100, "a hundred times");

  // The runtime adds up merged entries without a check.
  struct Merged {
    using Key = Dec<0>;
    EntryHeader header;
    Dec<0> sum;
    static void merge(Merged& into, const Merged& from) { into.sum.raw += from.sum.raw; }
  };
  struct MergedState {
    HashTable<Merged> table;
  };
  const auto merging = [&](uint64_t rows) {
    return compiler.compile<Wide, MergedState>(rows, strategy, [&](auto s) { s.insert(&MergedState::table, zero(s))[&Merged::sum] += product(s); });
  };
  (void)merging(1);
  checkThrows<ir::CompileError>([&] { (void)merging(2); }, "merged entries whose sums may be too large");
}

struct Cents {
  static constexpr uint64_t kMax = 99;
  uint64_t raw = 0;
};
/// A table with a column that can be NULL.
struct Payment {
  static constexpr const char* kName = "payment";
  static constexpr Column<Payment, Dec<0>, uint8_t> account{0, "account", 0, 4};
  static constexpr Column<Payment, Maybe<Cents>, uint8_t> cents{1, "cents", 0, 100};
  static constexpr auto columns() { return std::tuple{account, cents}; }
};

/// Which groups exist and whether a sum has a value are two questions: SUM over nothing but NULL is NULL.
void testNullAndZero(Strategy strategy, WorkerPool& pool) {
  struct Group {
    Dec<2> sum;
    Count rows, values;
  };
  struct State {
    std::array<Group, 5> accounts;
    Dec<2> sum; // of all accounts
    Count rows, values;
  };
  const auto plan = [](auto s) {
    const auto cents = s[Payment::cents];
    const auto sum = map<Dec<2>>(cents, [](Maybe<Cents> c) { return Dec<2>{c ? (*c).raw : 0}; });
    const auto values = map<Count>(cents, [](Maybe<Cents> c) { return Count{bool(c)}; });
    const auto account = s.groupBy(&State::accounts, s[Payment::account]);
    account[&Group::sum] += sum;
    account[&Group::values] += values;
    ++account[&Group::rows];
    s.state(&State::sum) += sum;
    s.state(&State::values) += values;
    ++s.state(&State::rows);
  };
  constexpr uint8_t null = 0, free = 1; // as Maybe keeps them
  std::vector<uint8_t> accounts, amounts;
  for (int i = 0; i < 20'000; ++i) // account 0 has no rows, and the one that has nothing but NULL comes first and last
    for (const auto& [a, c] : {std::pair<uint8_t, uint8_t>{1, null}, {2, free}, {3, null}, {3, free}, {4, 100}, {4, null}, {1, null}}) accounts.push_back(a), amounts.push_back(c);
  Compiler compiler;
  const auto pipeline = compiler.compile<Payment, State>(accounts.size(), strategy, plan);
  const auto text = [](const Group& g) { return !g.rows.raw ? "no group" : !g.values.raw ? "NULL" : toString(g.sum); };
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    State state{}, empty{};
    check(pipeline.run(TableView<Payment>::check({accounts.data(), amounts.data()}, accounts.size()), state, *p) == Status::Ok, "payments");
    std::vector<std::string> got;
    for (const Group& g : state.accounts) got.push_back(text(g));
    check(got == std::vector<std::string>{"no group", "NULL", "0.00", "0.00", "19800.00"}, "groups without rows, without values, with a sum of zero");
    check(text({state.sum, state.rows, state.values}) == "19800.00", "sum over all groups");
    check(pipeline.run(TableView<Payment>{}, empty, *p) == Status::Ok && std::ranges::all_of(empty.accounts, [&](const Group& g) { return text(g) == "no group"; }), "no input");
  }
}

/// All queries on a database that fits the screen. The results come from DuckDB.
void testTinyTpch(Strategy strategy, WorkerPool& pool) {
  const std::map<std::string_view, Lines> want{
      {"q1", {"A|F|23|2300.00|2140.0000|2182.800000|5.750000|575.000000|0.020000|4", "N|F|15|1500.00|1420.0000|1448.400000|7.500000|750.000000|0.055000|2", "N|O|364|36400.00|36320.0000|37046.400000|36.400000|3640.000000|0.010000|10", "R|F|3|300.00|297.0000|302.940000|3.000000|300.000000|0.010000|1"}},
      {"q2", {"1000.00|Supplier#1|GERMANY|1|Manufacturer#1|1 Main Street|11-555|quick"}},
      {"q3", {"1|950.0000|1995-01-10|0"}},
      {"q4", {"3-MEDIUM|1"}},
      {"q5", {"JAPAN|470.0000"}},
      {"q6", {"30.0000"}},
      {"q7", {"GERMANY|FRANCE|1995|950.0000"}},
      {"q8", {"1995|0.782609"}},
      {"q9", {"BRAZIL|1995|672.0000", "CANADA|1995|190.0000", "CANADA|1994|1740.0000"}},
      {"q10", {"1|Customer#1|297.0000|100.00|FRANCE|1 Side Street|16-1|"}},
      {"q11", {"1|1000.00"}},
      {"q12", {"MAIL|1|0"}},
      {"q13", {"2|2", "1|2", "0|1"}},
      {"q14", {"35.714286"}},
      {"q15", {"5|Supplier#5|5 Main Street|14-555|20000.0000"}},
      {"q16", {"Brand#12|ECONOMY ANODIZED STEEL|3|2"}},
      {"q17", {"85.714286"}},
      {"q18", {"Customer#5|5|6|1996-01-05|35000.00|350"}},
      {"q19", {"720.0000"}},
      {"q20", {"Supplier#4|4 Main Street"}},
      {"q21", {"Supplier#6|1"}},
      {"q22", {"13|1|1000.00"}},
  };
  // The same if everything is for free: an empty sum is not the same as a sum of zero.
  const std::map<std::string_view, Lines> wantFree{
      {"q1", {"A|F|23|0.00|0.0000|0.000000|5.750000|0.000000|0.020000|4", "N|F|15|0.00|0.0000|0.000000|7.500000|0.000000|0.055000|2", "N|O|364|0.00|0.0000|0.000000|36.400000|0.000000|0.010000|10", "R|F|3|0.00|0.0000|0.000000|3.000000|0.000000|0.010000|1"}},
      {"q2", {"1000.00|Supplier#1|GERMANY|1|Manufacturer#1|1 Main Street|11-555|quick"}},
      {"q3", {"1|0.0000|1995-01-10|0"}},
      {"q4", {"3-MEDIUM|1"}},
      {"q5", {"JAPAN|0.0000"}},
      {"q6", {"0.0000"}},
      {"q7", {"GERMANY|FRANCE|1995|0.0000"}},
      {"q8", {"1995|nan"}},
      {"q9", {"BRAZIL|1995|-48.0000", "CANADA|1995|-10.0000", "CANADA|1994|-100.0000"}},
      {"q10", {"1|Customer#1|0.0000|100.00|FRANCE|1 Side Street|16-1|"}},
      {"q11", {"1|1000.00"}},
      {"q12", {"MAIL|1|0"}},
      {"q13", {"2|2", "1|2", "0|1"}},
      {"q14", {"nan"}},
      {"q15", {"5|Supplier#5|5 Main Street|14-555|0.0000", "6|Supplier#6|6 Main Street|15-555|0.0000"}},
      {"q16", {"Brand#12|ECONOMY ANODIZED STEEL|3|2"}},
      {"q17", {"0.000000"}},
      {"q18", {"Customer#5|5|6|1996-01-05|35000.00|350"}},
      {"q19", {"0.0000"}},
      {"q20", {"Supplier#4|4 Main Street"}},
      {"q21", {"Supplier#6|1"}},
      {"q22", {"13|1|1000.00"}},
  };
  Compiler compiler;
  for (const auto& [prices, results] : {std::pair{TinyTpch::Prices::Usual, &want}, {TinyTpch::Prices::Zero, &wantFree}}) {
    const TinyTpch tiny(prices);
    for (const auto queries : {tpchQueries(), layoutQueries(), planQueries()}) {
      for (const Query& query : queries) {
        const auto compiled = query.compile(compiler, tiny.view(), strategy, 0);
        Lines expected = results->at(query.name.substr(0, query.name.find('-')));
        if (query.name == "q8-plan") // in C++ zero divided by zero is no number, and in plans it is null
          for (std::string& line : expected)
            if (const size_t at = line.find("nan"); at != line.npos) line.replace(at, 3, "NULL");
        for (WorkerPool* p : {&WorkerPool::serial(), &pool})
          check(compiled->run(*p) == expected,
                std::format("{} on the tiny database{}", query.name, results == &want ? "" : " without prices"));
      }
    }
  }
}

// ---- Computed layouts ------------------------------------------------------------------------------

void testLayout() {
  using ir::CompileError;
  {
    Layout layout;
    const auto a = layout.field<Date, uint16_t>();
    const auto b = layout.field<Dec<0>, uint8_t>();
    const auto sum = layout.aggregate<Sum<Dec<4>>>();
    const auto c = layout.field<Dec<0>, uint8_t>();
    const auto packed = layout.field<Dec<0>, uint32_t>(1);
    checkThrows<CompileError>([&] { layout.offsetOf(a); }, "an offset before the layout is frozen");
    checkThrows<CompileError>([&] { layout.stride(); }, "a stride before the layout is frozen");
    layout.freeze();
    check(layout.offsetOf(a) == 0 && layout.offsetOf(b) == 2 && layout.offsetOf(sum) == 8 && layout.offsetOf(c) == 16 &&
              layout.offsetOf(packed) == 17 && layout.stride() == 24 && layout.alignment() == 8, "offsets and padding");
    checkThrows<CompileError>([&] { layout.field<Date>(); }, "a field after the layout is frozen");
    checkThrows<CompileError>([&] { layout.freeze(); }, "freezing twice");

    std::array<std::byte, 24> entry{};
    const uint32_t raw = 0x01020304;
    std::memcpy(entry.data() + 17, &raw, sizeof raw);
    check(layout.reader(packed)(entry.data()).raw == raw && layout.reader(sum)(entry.data()).raw == 0, "readers");

    Layout other;
    const auto foreign = other.field<Date, uint16_t>();
    other.freeze();
    checkThrows<CompileError>([&] { layout.offsetOf(foreign); }, "a field of another layout");
    checkThrows<CompileError>([&] { other.offsetOf(a); }, "a field of another layout");
    checkThrows<CompileError>([&] { other.offsetOf(Field<Date, uint16_t>()); }, "a field of no layout");
    const Layout moved = std::move(layout);
    check(moved.offsetOf(c) == 16, "fields follow a layout that moves");
    checkThrows<CompileError>([&] { layout.offsetOf(a); }, "a field of a layout that was moved away");
    checkThrows<CompileError>([&] { layout.field<Date>(); }, "a new field of a layout that was moved away");
  }
  for (const uint32_t alignment : {1u, 8u, 64u}) {
    Layout layout;
    for (int i = 0; i < 6; ++i) layout.aggregate<CountRows>();
    layout.freeze(alignment);
    check(layout.stride() == (alignment == 64 ? 64 : 48), "the stride is a multiple of the alignment");
  }
  for (const uint32_t alignment : {0u, 3u, 12u}) {
    checkThrows<CompileError>([&] { Layout().field<Date>(alignment); }, "a field with an impossible alignment");
    checkThrows<CompileError>([&] { Layout().freeze(alignment); }, "an impossible alignment");
  }
  {
    HashEntryLayout<Key<Customer>> customer;
    HashEntryLayout<Key<Orders>> order;
    HashEntryLayout<Dec<0>, uint64_t> wide;
    const auto key = order.key;
    const auto orderdate = order.field<Date, uint16_t>();
    const auto shippriority = order.field<Dec<0>, uint8_t>();
    const auto revenue = order.aggregate<Sum<Dec<4>>>();
    const auto rows = order.aggregate<CountRows>();
    customer.freeze(), order.freeze(), wide.freeze();
    check(customer.stride() == sizeof(CustomerEntry) && order.stride() == sizeof(OrderEntry) && wide.stride() == sizeof(WideHeader), "the entries of Q3");
    check(order.offsetOf(key) == offsetof(EntryHeader, key) && order.offsetOf(orderdate) == offsetOf(&OrderEntry::orderdate) &&
              order.offsetOf(shippriority) == offsetOf(&OrderEntry::shippriority) && order.offsetOf(revenue) == offsetOf(&OrderEntry::revenue) &&
              order.offsetOf(rows) == offsetOf(&OrderEntry::rows), "the fields of an order");
  }
  {
    const auto group = [](auto... field) {
      Layout layout;
      (field(layout), ...);
      return layout;
    };
    const auto count = [](Layout& l) { l.aggregate<CountRows>(); };
    StateLayout state;
    checkThrows<CompileError>([&] { state.groups(group(), 1); }, "groups without fields");
    checkThrows<CompileError>([&] { state.groups(group(count), 0); }, "no groups");
    checkThrows<CompileError>([&] { state.groups(group(count, [](Layout& l) { l.field<Date>(); }), 1); }, "groups with a field that nobody merges");
    checkThrows<CompileError>([&] { state.groups(group(count), uint64_t{1} << 28); }, "more than 2 GiB of groups");
    checkThrows<CompileError>([&] { state.groups(group(count), ~0ull / 8 + 2); }, "groups whose size exceeds 64 bits");
    const auto half = (uint64_t{1} << 27) - 1;
    state.groups(group(count), half);
    state.groups(group(count), half);
    checkThrows<CompileError>([&] { state.groups(group(count), half); }, "more than 2 GiB of slots");
  }
}

/// The plans of Q6, Q1 and Q3 without structs have to become the same code as those with structs.
void testLayoutCode(Strategy strategy) {
  struct Compiled {
    std::string ir;
    std::vector<uint32_t> code;
    std::vector<ir::Merge> merges;
    std::vector<ir::Table> tables;
    uint32_t frameBytes;
  };
  const TinyTpch tiny;
  Compiler compiler;
  const auto compile = [&](std::string_view name) {
    std::vector<Compiled> all;
    compiler.onCompile = [&](const char*, const ir::Function& fn) {
      const auto code = compiler.lastCode();
      all.push_back({fn.dump(), {code.begin(), code.end()}, {fn.merges().begin(), fn.merges().end()}, {fn.tables().begin(), fn.tables().end()}, fn.frameBytes()});
    };
    for (const auto queries : {tpchQueries(), layoutQueries()})
      for (const Query& q : queries)
        if (q.name == name) q.compile(compiler, tiny.view(), strategy, 0);
    return all;
  };
  std::map<std::string, std::vector<Compiled>> layouts;
  for (const std::string name : {"q6", "q1", "q3"}) {
    const auto structs = compile(name);
    const auto& computed = layouts[name] = compile(name + "-layout");
    check(!structs.empty() && std::ranges::equal(structs, computed, {}, &Compiled::ir, &Compiled::ir), name + ": IR of both plans");
    check(std::ranges::equal(structs, computed, {}, &Compiled::code, &Compiled::code), name + ": machine code of both plans");
  }
  const auto isMerge = [](const ir::Merge& m, uint32_t frameOffset, Cells cells) {
    return m.frameOffset == frameOffset && m.kind == &kAddition && m.cells.bytes == cells.bytes && m.cells.stride == cells.stride && m.cells.count == cells.count;
  };
  const Compiled &q6 = layouts["q6"].at(0), &q1 = layouts["q1"].at(0);
  check(q6.frameBytes == 16 && q6.merges.size() == 1 && isMerge(q6.merges[0], 0, {16, 0, 1}), "Q6 merges both of its aggregates at once");
  check(q1.merges.size() == 1 && isMerge(q1.merges[0], q1.frameBytes - 180 * 64, {48, 64, 180}), "Q1 merges 48 of the 64 bytes of a group");
  const auto& q3 = layouts["q3"];
  check(q3.size() == 3 && q3[0].frameBytes == 24 && q3[1].frameBytes == 48 && q3[2].frameBytes == 24, "Q3 binds the tables that a pipeline uses");
  check(q3[1].tables.at(1).stateOffset == q3[2].tables.at(0).stateOffset && q3[1].tables[1].frameOffset == 24 && q3[2].tables[0].frameOffset == 0,
        "the orders lie elsewhere in every frame");
}

/// What has to be rejected before there is any code.
void testLayoutErrors(Strategy strategy) {
  StateLayout layout, other;
  HashEntryLayout<Dec<0>> entry, second, tight;
  const auto value = entry.field<Dec<0>, uint32_t>();
  const auto sum = entry.aggregate<Sum<Dec<0>>>();
  const auto foreign = second.field<Dec<0>, uint32_t>();
  const auto foreignSum = second.aggregate<Sum<Dec<0>>>();
  const auto unaligned = tight.aggregate<CountRows>(4); // at 12
  const auto items = layout.hashTable(std::move(entry));
  const auto tightItems = layout.hashTable(std::move(tight));
  layout.hashTable(std::move(second));
  Layout group;
  const auto groupRows = group.aggregate<CountRows>();
  const auto groups = layout.groups(std::move(group), 1);
  const auto total = layout.aggregate<Sum<Dec<0>>>();
  const auto elsewhere = other.aggregate<Sum<Dec<0>>>();
  const auto otherItems = other.hashTable(HashEntryLayout<Dec<0>>());
  const auto otherGroups = other.groups([] { Layout l; l.aggregate<CountRows>(); return l; }(), 1);

  Compiler compiler;
  const auto compile = [&](auto plan) { compiler.compile<Wide, QueryState>(10, strategy, plan, nullptr, layout); };
  const auto fails = [&](const char* what, auto plan, std::source_location at = std::source_location::current()) {
    checkThrows<ir::CompileError>([&] { compile(plan); }, what, at);
  };
  fails("a layout that is not frozen", [&](auto s) { s[total] += s[Wide::a]; });
  layout.freeze(), other.freeze();
  compile([&](auto s) { s[total] += s[Wide::a]; });
  fails("an aggregate of another state", [&](auto s) { s[elsewhere] += s[Wide::a]; });
  fails("an aggregate of a group without the group", [&](auto s) { ++s[groupRows]; });
  fails("a hash table of another state", [&](auto s) { s.insert(otherItems, s[Wide::a]); });
  fails("groups of another state", [&](auto s) { s.groupBy(otherGroups, s[Wide::c]); });
  fails("too few groups", [&](auto s) { s.groupBy(groups, s[Wide::a]); });
  fails("an aggregate of the state in a group", [&](auto s) { s.groupBy(groups, s[Wide::c])[total] += s[Wide::a]; });
  fails("reading a field of another entry", [&](auto s) { s.filter(s.lookup(items, s[Wide::a]).get(foreign) == 1_dec); });
  fails("writing a field of another entry", [&](auto s) { s.insert(items, s[Wide::a]).set(foreign, s[Wide::b]); });
  fails("updating a field of another entry", [&](auto s) { s.update(items, s[Wide::a])[foreignSum] += s[Wide::b]; });
  fails("an atomic update of an unaligned field", [&](auto s) { ++s.update(tightItems, s[Wide::a])[unaligned]; });
  compile([&](auto s) { ++s.insert(tightItems, s[Wide::a])[unaligned]; }); // nobody else knows the entry
  fails("reading a field that the pipeline aggregates", [&](auto s) {
    s.update(items, s[Wide::a])[sum] += s[Wide::b];
    s.filter(s.lookup(items, s[Wide::a]).get(value) == 1_dec);
    s.insert(items, s[Wide::a]);
  });
  Program<QueryState> program(compiler, strategy);
  const auto rows = program.slots().aggregate<CountRows>();
  program.scan(WideData({1}, {1}).view(), [&](auto s) { ++s[rows]; });
  checkThrows<ir::CompileError>([&] { program.slots().aggregate<CountRows>(); }, "a slot after the first scan");

  const auto function = [](auto f) {
    ir::Function fn(std::pmr::get_default_resource(), 10);
    f(fn, fn.load(0, 4, {0, 9}));
  };
  const auto rejects = [&](const char* what, auto f) { checkThrows<ir::CompileError>([&] { function(f); }, what); };
  function([](ir::Function& fn, auto v) { fn.sum(fn.at(0, 16, v), 8, v); });
  rejects("an atomic sum at 4", [](ir::Function& fn, auto v) { fn.sum(fn.at(0, 16, v), 4, v); });
  rejects("an atomic count in entries of 12 bytes", [](ir::Function& fn, auto v) { fn.count(fn.lookup(0, 12, v, 4), 0); });
  rejects("an atomic minimum at 2", [](ir::Function& fn, auto v) { fn.extreme(ir::Op::Min, fn.at(0, 16, v), 2, 4, v); });
  function([](ir::Function& fn, auto v) { fn.extreme(ir::Op::Min, fn.at(0, 12, v), 4, 4, v); });
  function([](ir::Function& fn, auto v) { fn.sum(fn.own(fn.at(0, 16, v)), 8, v); });
  rejects("sums of the worker in an entry of a hash table", [](ir::Function& fn, auto v) { fn.own(fn.lookup(0, 16, v, 4)); });
  rejects("sums of the worker for an entry that is not there", [](ir::Function& fn, auto v) { fn.own(fn.at(0, 16, v, ir::kOptional)); });
  rejects("a value that does not fit the field", [](ir::Function& fn, auto v) { fn.storeNew(fn.at(0, 16, v), 8, 1, fn.load(1, 4, {0, 256})); });
  const auto sums = [](uint32_t n) { return [n](ir::Function& fn, auto v) { for (uint32_t i = 0; i < n; ++i) fn.sum({ir::kFrame}, 8 * i, v); }; };
  function(sums(64));
  rejects("more sums than the head of a frame can hold", sums(65));
  function([](ir::Function& fn, auto v) { fn.element(v, 0, 64, 1 << 24), fn.element(v, 8, 64, 1 << 23); });
  rejects("arrays of more than 2 GiB", [](ir::Function& fn, auto v) { fn.element(v, 0, 64, 1 << 24), fn.element(v, 8, 64, 1 << 24); });
}

/// A store that leaves out what is there already, for fields of each size and for several workers.
void testStoreNew(Strategy strategy, WorkerPool& pool) {
  constexpr uint32_t kKeys = 300, kEntry = 24;
  struct State {
    DenseTable<std::array<uint64_t, 3>> table;
  };
  const NotesData data(20'000, kKeys, 211);
  Compiler compiler;
  for (const uint8_t bytes : {1, 2, 4, 8}) {
    // All rows of a key have the same value, which is zero for the first one.
    const auto code = compiler.build("notes", data.key.size(), strategy, nullptr, [&](ir::Function& fn) {
      const auto key = fn.load(0, 4, {0, kKeys - 1});
      const auto value = bytes == 1 ? fn.constant(200) : key;
      fn.storeNew(fn.at(0, kEntry, key, ir::kInside), 8, bytes, value);
    });
    State state;
    state.table.reserve(kKeys - 1);
    const void* const columns[]{data.key.data()};
    check(code.run(columns, data.key.size(), memoryOf(state), pool) == Status::Ok, "the values are stored");
    std::vector<bool> seen(kKeys);
    for (const uint32_t k : data.key) seen[k] = true;
    size_t wrong = 0;
    for (uint32_t k = 0; k < kKeys; ++k) {
      const auto& entry = state.table[k];
      const uint64_t want = !seen[k] ? 0 : bytes == 1 ? 200 : k;
      wrong += entry[0] != 0 || entry[1] != want || entry[2] != 0;
    }
    check(wrong == 0, std::format("{} entries are wrong with {} bytes", wrong, bytes));
  }
}

/// Aggregates that a pipeline updates in any order and several times. Everything arrives in the state once, and
/// what lies between stays as it is.
void testMerges(Strategy strategy, WorkerPool& pool) {
  constexpr size_t kFields = 6;
  struct Group {
    std::array<uint64_t, kFields> sums;
    uint64_t other;
  };
  const auto columns = [](size_t rows) {
    std::vector<uint32_t> a(rows), b(rows);
    for (size_t i = 0; i < rows; ++i) a[i] = static_cast<uint32_t>(i % 1000), b[i] = static_cast<uint32_t>(i % 3);
    return WideData(a, b);
  };
  struct State {
    uint64_t before;
    std::array<uint64_t, kFields> sums;
    std::array<Group, 3> groups;
    uint64_t after;
  };
  const WideData data = columns(100'000);
  Compiler compiler;
  std::mt19937_64 rng(151);
  for (int round = 0; round < 20; ++round) {
    std::vector<size_t> order(kFields + 3);
    for (size_t i = 0; i < order.size(); ++i) order[i] = i % kFields; // three of them come twice
    std::ranges::shuffle(order, rng);
    order.resize(1 + rng() % order.size());
    std::vector<ir::Merge> merges;
    compiler.onCompile = [&](const char*, const ir::Function& fn) { merges.assign(fn.merges().begin(), fn.merges().end()); };
    const auto pipeline = compiler.compile<Wide, State>(data.a.size(), strategy, [&](auto s) {
      ir::Function& fn = *s[Wide::a].function();
      s.filter(s[Wide::a] >= 10_dec);
      const auto group = fn.element(fn.map(s[Wide::c].id(), std::array<uint8_t, 1>{1}), offsetOf(&State::groups) + sizeof(Group), sizeof(Group), 2);
      for (const size_t i : order) {
        fn.sum({ir::kFrame}, static_cast<uint32_t>(offsetOf(&State::sums) + 8 * i), s[Wide::a].id());
        fn.sum(group, static_cast<uint32_t>(8 * i), s[Wide::b].id());
      }
    });
    compiler.onCompile = nullptr;
    size_t fields = 0;
    for (const ir::Merge& m : merges) fields += m.cells.bytes / 8;
    std::ranges::sort(order);
    State want{.before = 1, .sums = {}, .groups = {}, .after = 2};
    for (Group& g : want.groups) g.other = 3, g.sums.fill(4);
    want.sums.fill(5);
    State got = want;
    for (size_t r = 0; r < data.a.size(); ++r)
      for (const size_t i : order)
        if (data.a[r] >= 10) want.sums[i] += data.a[r], want.groups[1].sums[i] += data.b[r];
    order.erase(std::ranges::unique(order).begin(), order.end());
    check(fields == 2 * order.size(), "each field is merged once");
    WorkerPool& p = round % 2 ? pool : WorkerPool::serial();
    check(pipeline.run(data.view(), got, p) == Status::Ok && std::memcmp(&got, &want, sizeof got) == 0, std::format("merges, round {}", round));
  }

  // Nothing of these can be merged together, and there are more than have room in the code without allocating.
  struct Scattered {
    std::array<std::array<uint64_t, 2>, 31> sums; // the second number is not touched
  };
  const auto scattered = compiler.compile<Wide, Scattered>(data.a.size(), strategy, [&](auto s) {
    ir::Function& fn = *s[Wide::a].function();
    const auto group = fn.element(fn.constant(0), 0, sizeof(Scattered), 1);
    for (uint32_t i = 0; i < 31; ++i) fn.sum(group, 16 * i, s[i % 2 ? Wide::b : Wide::a].id());
  });
  Scattered want;
  for (size_t i = 0; i < want.sums.size(); ++i) {
    const auto& column = i % 2 ? data.b : data.a;
    want.sums[i] = {std::accumulate(column.begin(), column.end(), uint64_t{i}), ~uint64_t{i}};
  }
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    Scattered got;
    for (size_t i = 0; i < got.sums.size(); ++i) got.sums[i] = {i, ~uint64_t{i}};
    check(scattered.run(data.view(), got, *p) == Status::Ok && got.sums == want.sums, "scattered aggregates");
  }
}

/// Counts like CountRows, but begins at one and knows how many of its kind there are.
struct Tracked {
  using Input = Count;
  static inline std::atomic<int64_t> live = 0, made = 0;
  static void each(std::byte* at, const Cells& cells, auto f) {
    for (uint32_t i = 0; i < cells.count; ++i)
      for (uint32_t field = 0; field < cells.bytes; field += 8) f(*reinterpret_cast<uint64_t*>(at + i * cells.stride + field), i * cells.stride + field);
  }
  static constexpr Aggregation kKind{
      .initialize = [](std::byte* at, const Cells& cells) noexcept { each(at, cells, [](uint64_t& v, size_t) { v = 1, ++live, ++made; }); },
      .merge = [](std::byte* into, const std::byte* from, const Cells& cells) noexcept {
        each(into, cells, [&](uint64_t& v, size_t offset) { v += *reinterpret_cast<const uint64_t*>(from + offset) - 1; });
        return cells.bytes == 8; // the tests have no two of them next to each other, so the others are of another kind
      },
      .destroy = [](std::byte* at, const Cells& cells) noexcept { each(at, cells, [](uint64_t& v, size_t) { v = 0, --live; }); }};
  static Count finalize(uint64_t state) { return {state - 1}; }
};
static_assert(Aggregate<Tracked> && Aggregate<CountRows> && !Aggregate<Count>);

/// Executions that end early give everything back, and the next one starts from nothing.
void testAbortedExecution(Strategy strategy, WorkerPool& pool) {
  constexpr uint32_t m = UINT32_MAX;
  constexpr size_t kItems = 60'000, kRows = 150'000, kKeys = 80'000;
  WideData items{std::vector<uint32_t>(kItems), std::vector<uint32_t>(kItems)}, sales{std::vector<uint32_t>(kRows), std::vector<uint32_t>(kRows)};
  for (size_t i = 0; i < kItems; ++i) items.a[i] = static_cast<uint32_t>(3 * i + 1), items.b[i] = static_cast<uint32_t>(i % 100);
  for (size_t i = 0; i < kRows; ++i) sales.a[i] = static_cast<uint32_t>(i * 7919 % kKeys), sales.b[i] = static_cast<uint32_t>(i % 1000);

  Compiler compiler;
  Program<QueryState> program(compiler, strategy);
  HashEntryLayout<Dec<0>> entry;
  const auto key = entry.key;
  const auto price = entry.field<Dec<0>, uint32_t>();
  const auto squares = entry.aggregate<Sum<Dec<0>>>();
  const auto rows = entry.aggregate<CountRows>();
  const auto table = program.slots().hashTable(std::move(entry));
  Layout group;
  const auto groupRows = group.aggregate<Tracked>();
  const auto groupSum = group.aggregate<Sum<Dec<0>>>();
  const auto groups = program.slots().groups(std::move(group), 1);
  const auto matches = program.slots().aggregate<Tracked>();
  checkThrows<ir::CompileError>([&] {
    HashEntryLayout<Dec<0>> e;
    e.aggregate<Tracked>();
    program.slots().hashTable(std::move(e));
  }, "a hash table with aggregates that it cannot initialize");

  program.scan(items.view(), [&](auto s) {
    const auto g = s.groupBy(groups, s[Wide::c]);
    g[groupSum] += s[Wide::b] * s[Wide::b];
    ++g[groupRows];
    s.insert(table, s[Wide::a]).set(price, s[Wide::b]);
  });
  program.scan(sales.view(), [&](auto s) {
    const auto e = s.update(table, s[Wide::a]);
    e[squares] += s[Wide::b] * s[Wide::b];
    ++e[rows];
    ++s[matches];
  });

  const auto isRight = [&](WorkerPool& p) {
    const auto state = program.run(p);
    std::unordered_map<uint64_t, std::array<uint64_t, 3>> want; // by key: price, squares and rows
    uint64_t sum = 0, found = 0;
    for (size_t i = 0; i < kItems; ++i) want[items.a[i]] = {items.b[i], 0, 0}, sum += uint64_t{items.b[i]} * items.b[i];
    for (size_t i = 0; i < kRows; ++i)
      if (const auto e = want.find(sales.a[i]); e != want.end()) e->second[1] += uint64_t{sales.b[i]} * sales.b[i], ++e->second[2], ++found;
    const Layout &layout = state->layout()[table].entry, &inGroup = state->layout()[groups].group;
    bool right = (*state)[table].size() == kItems && (*state)[matches].raw == found && inGroup.reader(groupRows)(state->group(groups, 0)).raw == kItems &&
                 inGroup.reader(groupSum)(state->group(groups, 0)).raw == sum;
    (*state)[table].forEachRange(0, kItems, [&](const std::byte* e, const std::byte* last) {
      for (; e != last; e += layout.stride())
        right &= want.at(layout.reader(key)(e).raw) == std::array{layout.reader(price)(e).raw, layout.reader(squares)(e).raw, layout.reader(rows)(e).raw};
    });
    return right;
  };
  const size_t before = memoryInUse();
  for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
    const auto givesBack = [&](const char* what) {
      check(Tracked::live == 0, std::format("{}: aggregates are destroyed", what));
      check(memoryInUse() == before, std::format("{}: memory of tables is given back", what));
    };
    const auto aborts = [&]<class E>(std::type_identity<E>, const char* what, uint32_t& x, uint32_t& y, uint32_t value) {
      const uint32_t oldX = std::exchange(x, value), oldY = std::exchange(y, value);
      checkThrows<E>([&] { program.run(*p); }, what);
      givesBack(what);
      x = oldX, y = oldY;
      check(isRight(*p), std::format("{}: the next execution", what));
      givesBack("the next execution");
    };
    const size_t late = kItems - 5;
    aborts(std::type_identity<std::overflow_error>(), "overflow while a table is filled", items.b[7], items.b[late], m);
    aborts(std::type_identity<std::runtime_error>(), "keys that are not unique", items.a[7], items.a[late], 5);
    aborts(std::type_identity<std::overflow_error>(), "overflow while a table is used", sales.b[2], sales.b[2 + kKeys], m); // both have a partner, the same
  }

  // Frames belong to workers that get rows, not to all of them.
  for (const size_t n : {size_t{0}, size_t{100}}) {
    WideData few{std::vector<uint32_t>(items.a.begin(), items.a.begin() + static_cast<ptrdiff_t>(n)), std::vector<uint32_t>(n)};
    Program<QueryState> small(compiler, strategy);
    const auto count = small.slots().aggregate<Tracked>();
    small.scan(few.view(), [&](auto s) { ++s[count]; });
    Tracked::made = 0;
    check((*small.run(pool))[count].raw == n && Tracked::made == (n ? 2 : 1), std::format("frames for {} rows", n));
  }
}

/// More constants than registers. Those that got none are computed for each row.
void testManyConstants(Strategy strategy) {
  constexpr size_t kConstants = 24;
  struct Group {
    Dec<0> sum;
    Count rows;
  };
  struct State {
    std::array<Group, Fruit::kMax + 1> groups;
  };
  const NotesData data(5000, 1000, 131);
  Compiler compiler;
  const auto factor = [](size_t i) { return 100'003 + i * 1'000'003; }; // no immediate operands
  const auto pipeline = compiler.compile<Notes, State>(data.key.size(), strategy, [&](auto s) {
    s.filter(s[Notes::k] >= 77_dec);
    const auto group = s.groupBy(&State::groups, s[Notes::fruit]);
    for (size_t i = 0; i < kConstants; ++i) group[&Group::sum] += (i % 2 ? s[Notes::k] : s[Notes::v]) * Dec<0>{factor(i)};
    ++group[&Group::rows];
  });
  State got{}, want{};
  for (size_t r = 0; r < data.key.size(); ++r) {
    if (data.k[r] < 77) continue;
    Group& group = want.groups[data.fruit[r]];
    for (size_t i = 0; i < kConstants; ++i) group.sum.raw += (i % 2 ? data.k[r] : data.v[r]) * factor(i);
    ++group.rows.raw;
  }
  check(pipeline.run(data.view(), got) == Status::Ok && std::memcmp(&got, &want, sizeof got) == 0, "many constants");
}

void testMissingColumns() {
  const NotesData data(10, 10, 137);
  const auto view = TableView<Notes>::check({data.key.data(), nullptr, nullptr, nullptr, data.k.data(), nullptr, nullptr}, 10);
  check(view.largest(Notes::key) == std::ranges::max(data.key), "largest key");
  checkThrows<std::logic_error>([&] { static_cast<void>(view.largest(Notes::v)); }, "largest value of a missing column");
  checkThrows<std::logic_error>([&] { static_cast<void>(view.get(Notes::text, Row{0})); }, "value of a missing column");
  Compiler compiler;
  const auto compile = [&](auto plan) {
    return compiler.compile<Notes, RowsState>(10, Strategy::VectorFilter, [&](auto s) {
      plan(s);
      ++s.state(&RowsState::rows);
    });
  };
  RowsState state;
  check(compile([](auto s) { s.filter(s[Notes::k] > 5_dec); }).run(view, state) == Status::Ok, "a pipeline that needs no missing column");
  checkThrows<std::logic_error>([&] { static_cast<void>(compile([](auto s) { s.filter(s[Notes::v] > 5_dec); }).run(view, state)); }, "filter on a missing column");
  checkThrows<std::logic_error>([&] { static_cast<void>(compile([](auto s) { s.like(Notes::text, "%a%"); }).run(view, state)); }, "LIKE on a missing column");
  checkThrows<std::logic_error>([&] {
    static_cast<void>(compile([](auto s) { s.filter(s.character(Notes::code, 0) == Char{'a'}); }).run(view, state));
  }, "character of a missing column");
  check(data.view().get(Notes::text, Row{3}) == data.text[3] && data.view().get(Notes::fruit, Row{3}).raw == data.fruit[3], "values of a row");

  const auto damaged = [&](size_t word, uint32_t value) {
    auto bytes = data.codeBytes;
    bytes[word] = value;
    checkThrows<std::runtime_error>([&] {
      TableView<Notes>::check({data.key.data(), nullptr, bytes.data(), nullptr, nullptr, nullptr, nullptr}, 10);
    }, "malformed text");
  };
  damaged(0, 0);                          // the first string does not begin behind the positions
  damaged(4, data.codeBytes[5] - 2);      // a string that is shorter than the schema promises
  damaged(4, data.codeBytes[5] + 1);      // a negative length
}

} // namespace

/// Everything about plans that are code, and what they are made of.
void testEngine(WorkerPool& pool) {
  testTypes();
  testIr();
  testSelectRows();
  testBoundFilters();
  testHashTable();
  testShortString();
  testWorkerPool();
  testRows();
  testParallelBuild();
  testSqlTypes();
  testLikePattern();
  testPrefixes();
  testMissingColumns();
  testLayout();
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
    testText(s, pool);
    testComparisonsAndMaps(s);
    testDenseTable(s, pool);
    testOwnSums(s, pool);
    testMergedEntries(s, pool);
    testSumBounds(s, pool);
    testNullAndZero(s, pool);
    testTinyTpch(s, pool);
    testLayoutCode(s);
    testLayoutErrors(s);
    testStoreNew(s, pool);
    testMerges(s, pool);
    testBatch(s);
    testAssumptions(s);
    testAbortedExecution(s, pool);
    testManyConstants(s);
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
}

/// Without an argument, all tests run. With one of these names only some do, so that several can run at the same time.
int main(int argc, char** argv) {
  const std::string_view part = argc > 1 ? argv[1] : "";
  constexpr std::string_view parts[] = {"", "engine", "plans", "prepared", "sql", "typed"};
  if (std::ranges::find(parts, part) == std::end(parts)) return std::println(stderr, "there are no tests with the name {}", part), 2;
  WorkerPool pool(6);
  if (part.empty() || part == "engine") testEmitter(), testCatalog(), testEngine(pool);
  if (part.empty() || part == "plans") testPlans(pool);
  if (part.empty() || part == "prepared") testPrepared(pool);
  if (part.empty() || part == "sql") testSql(pool);
  if (part == "typed" && argc > 3) testTypedPlans(pool, std::stoull(argv[2]), std::stoull(argv[3]));
  else if (part.empty() || part == "typed") testTypedPlans(pool);
  if (failures) std::println(stderr, "{} checks failed", failures);
  else std::println("all tests passed");
  return failures != 0;
}
