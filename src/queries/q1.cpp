#include "queries/q1.h"

#include <cmath>
#include <map>

#include "queries/program.h"

namespace umb {

void planQ1(Scan<Lineitem, Q1State> scan, const Q1Params& q) {
  scan.filter(scan[Lineitem::shipdate] <= q.to);
  const auto price = scan[Lineitem::extendedprice];
  const auto discount = scan[Lineitem::discount];
  const auto discountedPrice = price * (1.00_dec - discount);

  const auto group = scan.groupBy(&Q1State::groups, scan[Lineitem::returnflag], scan[Lineitem::linestatus]);
  group[&Q1Group::quantity] += scan[Lineitem::quantity];
  group[&Q1Group::basePrice] += price;
  group[&Q1Group::discountedPrice] += discountedPrice;
  group[&Q1Group::charge] += discountedPrice * (1.00_dec + scan[Lineitem::tax]);
  group[&Q1Group::discount] += discount;
  ++group[&Q1Group::rows];
}

namespace {
/// The line of group number i, which has rows.
std::string lineQ1(size_t i, Dec<0> quantity, Dec<2> basePrice, Dec<4> discountedPrice, Dec<6> charge, Dec<2> discount, Count rows) {
  constexpr size_t statuses = groupCount(Lineitem::linestatus);
  const auto average = [&](auto sum, unsigned scale) {
    return static_cast<double>(sum.raw) / static_cast<double>(rows.raw) / std::pow(10.0, scale);
  };
  return std::format("{}|{}|{}|{}|{}|{}|{:.6f}|{:.6f}|{:.6f}|{}", static_cast<char>(Lineitem::returnflag.min + i / statuses),
                     static_cast<char>(Lineitem::linestatus.min + i % statuses), toString(quantity), toString(basePrice),
                     toString(discountedPrice), toString(charge), average(quantity, 0), average(basePrice, 2), average(discount, 2), rows.raw);
}
} // namespace

std::vector<std::string> resultQ1(const Q1State& state) {
  std::vector<std::string> lines;
  for (size_t i = 0; i < state.groups.size(); ++i) {
    const Q1Group& g = state.groups[i];
    if (g.rows.raw) lines.push_back(lineQ1(i, g.quantity, g.basePrice, g.discountedPrice, g.charge, g.discount, g.rows));
  }
  return lines;
}

Q1State q1Reference(const TableView<Lineitem>& t, const Q1Params& q) {
  struct Sums {
    unsigned __int128 quantity = 0, basePrice = 0, discountedPrice = 0, charge = 0, discount = 0;
    uint64_t rows = 0;
  };
  std::map<std::pair<char, char>, Sums> groups;
  for (uint64_t i = 0; i < t.rows(); ++i) {
    if (t.data(Lineitem::shipdate)[i] > q.to.raw) continue;
    Sums& s = groups[{static_cast<char>(t.data(Lineitem::returnflag)[i]), static_cast<char>(t.data(Lineitem::linestatus)[i])}];
    const unsigned __int128 price = t.data(Lineitem::extendedprice)[i];
    const unsigned discount = t.data(Lineitem::discount)[i], tax = t.data(Lineitem::tax)[i];
    s.quantity += t.data(Lineitem::quantity)[i];
    s.basePrice += price;
    s.discountedPrice += price * (100 - discount);
    s.charge += price * (100 - discount) * (100 + tax);
    s.discount += discount;
    ++s.rows;
  }
  Q1State state{};
  for (const auto& [key, s] : groups) {
    if (s.charge >> 64) throw std::overflow_error("Q1 charge exceeds 64 bits"); // the largest of the sums
    const auto narrow = [](unsigned __int128 v) { return static_cast<uint64_t>(v); };
    const size_t i = static_cast<size_t>(key.first - 'A') * groupCount(Lineitem::linestatus) + static_cast<size_t>(key.second - 'F');
    state.groups.at(i) = {{narrow(s.quantity)}, {narrow(s.basePrice)}, {narrow(s.discountedPrice)},
                          {narrow(s.charge)},   {narrow(s.discount)},  {s.rows}};
  }
  return state;
}

Q1State q1Baseline(const TableView<Lineitem>& t, const Q1Params& q) {
  const auto* shipdate = t.data(Lineitem::shipdate);
  const auto* discount = t.data(Lineitem::discount);
  const auto* quantity = t.data(Lineitem::quantity);
  const auto* price = t.data(Lineitem::extendedprice);
  const auto* tax = t.data(Lineitem::tax);
  const auto* returnflag = t.data(Lineitem::returnflag);
  const auto* linestatus = t.data(Lineitem::linestatus);
  const auto to = static_cast<uint32_t>(q.to.raw);
  Q1State state{};
  for (uint64_t i = 0; i < t.rows(); ++i) {
    if (shipdate[i] > to) continue;
    Q1Group& g = state.groups[(returnflag[i] - size_t{'A'}) * groupCount(Lineitem::linestatus) + (linestatus[i] - size_t{'F'})];
    const uint64_t discounted = uint64_t{price[i]} * (100u - discount[i]);
    g.quantity.raw += quantity[i];
    g.basePrice.raw += price[i];
    g.discountedPrice.raw += discounted;
    g.charge.raw += discounted * (100u + tax[i]);
    g.discount.raw += discount[i];
    ++g.rows.raw;
  }
  return state;
}

namespace {
struct Q1 {
  static constexpr std::string_view kName = "q1";
  inline static const TpchColumns kColumns{Lineitem::shipdate, Lineitem::returnflag, Lineitem::linestatus, Lineitem::quantity,
                                           Lineitem::extendedprice, Lineitem::discount, Lineitem::tax};
  using Params = Q1Params;
  using State = Q1State;

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.scan(t.lineitem, [&](auto s) { planQ1(s, q); });
  }
  static Lines result(const State& state, const Tpch&, const Params&) { return resultQ1(state); }
  static Lines reference(const Tpch& t, const Params& q) { return resultQ1(q1Reference(t.lineitem, q)); }
  static constexpr Baseline kBaselines[] = {
      {"C++ -O2, same algorithm (baseline)", [](const Tpch& t) { return resultQ1(q1Baseline(t.lineitem, {})); }}};

  /// DELTA from 60 to 120 days, plus a date before all orders.
  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t delta = 60; delta <= 120; ++delta) all.push_back({{date(1998, 12, 1).raw - delta}});
    all.push_back({{0}});
    return all;
  }
  static std::string sql(const Params& q) {
    return std::format(R"(
SELECT l_returnflag, l_linestatus, sum(l_quantity)::BIGINT, sum(l_extendedprice), sum(l_extendedprice * (1 - l_discount)),
  sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)), printf('%.6f', avg(l_quantity)), printf('%.6f', avg(l_extendedprice)),
  printf('%.6f', avg(l_discount)), count(*)
FROM lineitem WHERE l_shipdate <= DATE '{}'
GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus)", toString(q.to));
  }
};
} // namespace

Query q1() { return makeQuery<Q1>(); }

namespace {
struct Q1Layout : Q1 {
  static constexpr std::string_view kName = "q1-layout";
  using State = QueryState;
  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    Layout group;
    const auto quantity = group.aggregate<Sum<Dec<0>>>();
    const auto basePrice = group.aggregate<Sum<Dec<2>>>();
    const auto discountedPrice = group.aggregate<Sum<Dec<4>>>();
    const auto charge = group.aggregate<Sum<Dec<6>>>();
    const auto discount = group.aggregate<Sum<Dec<2>>>();
    const auto rows = group.aggregate<CountRows>();
    group.freeze(64); // a power of two, so that a shift finds the group
    constexpr size_t kCount = groupCount(Lineitem::returnflag, Lineitem::linestatus);
    const auto groups = p.slots().groups(std::move(group), kCount);

    p.scan(t.lineitem, [&](auto s) {
      s.filter(s[Lineitem::shipdate] <= q.to);
      const auto price = s[Lineitem::extendedprice];
      const auto rebate = s[Lineitem::discount];
      const auto discounted = price * (1.00_dec - rebate);
      const auto g = s.groupBy(groups, s[Lineitem::returnflag], s[Lineitem::linestatus]);
      g[quantity] += s[Lineitem::quantity];
      g[basePrice] += price;
      g[discountedPrice] += discounted;
      g[charge] += discounted * (1.00_dec + s[Lineitem::tax]);
      g[discount] += rebate;
      ++g[rows];
    });

    p.output([=](const State& state, WorkerPool&) {
      const Layout& layout = state.layout()[groups].group;
      const auto count = layout.reader(rows);
      Lines lines;
      for (uint32_t i = 0; i < kCount; ++i) {
        const std::byte* const g = state.group(groups, i);
        if (!count(g).raw) continue;
        lines.push_back(lineQ1(i, layout.reader(quantity)(g), layout.reader(basePrice)(g), layout.reader(discountedPrice)(g),
                               layout.reader(charge)(g), layout.reader(discount)(g), count(g)));
      }
      return lines;
    });
  }
};
} // namespace

Query q1Layout() { return makeQuery<Q1Layout>(); }

namespace {
struct Q1Plan : Q1 {
  static constexpr std::string_view kName = "q1-plan";
  static void plan(plan::Builder b, const Params& q) {
    const auto lineitem = b.scan<Lineitem>();
    const auto rows = b.filter(lineitem, {lineitem[Lineitem::shipdate] <= q.to});
    const auto quantity = lineitem[Lineitem::quantity], price = lineitem[Lineitem::extendedprice], discount = lineitem[Lineitem::discount];
    const auto discounted = price * (1.00_dec - discount);
    const auto groups = b.aggregate(rows, {lineitem[Lineitem::returnflag], lineitem[Lineitem::linestatus]});
    b.output(groups, {b.groupKey(groups, 0), b.groupKey(groups, 1), b.sum(groups, quantity), b.sum(groups, price), b.sum(groups, discounted),
                      b.sum(groups, discounted * (1.00_dec + lineitem[Lineitem::tax])), b.average(groups, quantity), b.average(groups, price),
                      b.average(groups, discount), b.countRows(groups)});
  }
};
} // namespace

Query q1Plan() { return makePlanQuery<Q1Plan>(); }

} // namespace umb
