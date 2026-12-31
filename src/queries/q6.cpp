#include "queries/q6.h"

namespace umb {

void planQ6(Scan<Lineitem, Q6State> scan, const Q6Params& q) {
  const auto shipdate = scan[Lineitem::shipdate];
  const auto discount = scan[Lineitem::discount];
  scan.filter(shipdate >= q.from, shipdate < q.to,
              between(discount, q.discountLo, q.discountHi),
              scan[Lineitem::quantity] < q.quantity);
  scan.state(&Q6State::revenue) += scan[Lineitem::extendedprice] * discount;
  ++scan.state(&Q6State::rows);
}

Q6State q6Reference(const TableView<Lineitem>& t, const Q6Params& q) {
  const auto* shipdate = t.data(Lineitem::shipdate);
  const auto* discount = t.data(Lineitem::discount);
  const auto* quantity = t.data(Lineitem::quantity);
  const auto* price = t.data(Lineitem::extendedprice);
  unsigned __int128 revenue = 0;
  uint64_t rows = 0;
  for (uint64_t i = 0; i < t.rows(); ++i) {
    if (!(shipdate[i] >= q.from.raw && shipdate[i] < q.to.raw)) continue;
    if (!(discount[i] >= q.discountLo.raw && discount[i] <= q.discountHi.raw)) continue;
    if (!(quantity[i] < q.quantity.raw)) continue;
    revenue += static_cast<unsigned __int128>(price[i]) * discount[i];
    ++rows;
  }
  if (revenue >> 64) throw std::overflow_error("Q6 revenue exceeds 64 bits");
  return {{static_cast<uint64_t>(revenue)}, {rows}};
}

namespace {
struct Bounds {
  uint32_t date, dateSpan, disc, discSpan, qty;
  explicit Bounds(const Q6Params& q)
      : date(q.from.raw), dateSpan(q.to.raw - q.from.raw), disc(q.discountLo.raw),
        discSpan(q.discountHi.raw - q.discountLo.raw), qty(q.quantity.raw) {}
};
} // namespace

Q6State q6Baseline(const TableView<Lineitem>& t, const Q6Params& q) {
  const auto* __restrict shipdate = t.data(Lineitem::shipdate);
  const auto* __restrict discount = t.data(Lineitem::discount);
  const auto* __restrict quantity = t.data(Lineitem::quantity);
  const auto* __restrict price = t.data(Lineitem::extendedprice);
  const Bounds b(q);
  uint64_t revenue = 0, rows = 0;
  // Reading the price up front keeps clang from bringing back a branch; its 2-wide vector version is slower.
#pragma clang loop vectorize(disable) interleave(disable)
  for (uint64_t i = 0; i < t.rows(); ++i) {
    const uint32_t p = price[i];
    const uint32_t match = (shipdate[i] - b.date < b.dateSpan) & (discount[i] - b.disc <= b.discSpan) & (quantity[i] < b.qty);
    revenue += static_cast<uint64_t>(p & (0u - match)) * discount[i];
    rows += match;
  }
  return {{revenue}, {rows}};
}

Q6State q6ShortCircuit(const TableView<Lineitem>& t, const Q6Params& q) {
  const auto* shipdate = t.data(Lineitem::shipdate);
  const auto* discount = t.data(Lineitem::discount);
  const auto* quantity = t.data(Lineitem::quantity);
  const auto* price = t.data(Lineitem::extendedprice);
  const Bounds b(q);
  uint64_t revenue = 0, rows = 0;
  for (uint64_t i = 0; i < t.rows(); ++i) {
    if (shipdate[i] - b.date < b.dateSpan && discount[i] - b.disc <= b.discSpan && quantity[i] < b.qty) {
      revenue += static_cast<uint64_t>(price[i]) * discount[i];
      ++rows;
    }
  }
  return {{revenue}, {rows}};
}

} // namespace umb
