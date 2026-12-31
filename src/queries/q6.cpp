#include "queries/q6.h"

#include <arm_neon.h>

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

/// SIMD all the way: widen and add 16 masked products per block that has a match.
Q6State q6Neon(const TableView<Lineitem>& t, const Q6Params& q) {
  const auto* shipdate = t.data(Lineitem::shipdate);
  const auto* discount = t.data(Lineitem::discount);
  const auto* quantity = t.data(Lineitem::quantity);
  const auto* price = t.data(Lineitem::extendedprice);
  const Bounds b(q);
  const auto date = vdupq_n_u16(b.date), dateSpan = vdupq_n_u16(b.dateSpan);
  const auto disc = vdupq_n_u8(b.disc), discSpan = vdupq_n_u8(b.discSpan), qty = vdupq_n_u8(b.qty);
  uint64x2_t sums = vdupq_n_u64(0);
  uint64_t rows = 0, i = 0;
  for (; i + 16 <= t.rows(); i += 16) {
    const auto d = vuzp1q_u8(vreinterpretq_u8_u16(vcltq_u16(vsubq_u16(vld1q_u16(shipdate + i), date), dateSpan)),
                             vreinterpretq_u8_u16(vcltq_u16(vsubq_u16(vld1q_u16(shipdate + i + 8), date), dateSpan)));
    const auto values = vld1q_u8(discount + i);
    const auto m = vandq_u8(vandq_u8(d, vcleq_u8(vsubq_u8(values, disc), discSpan)), vcltq_u8(vld1q_u8(quantity + i), qty));
    if (vmaxvq_u32(vreinterpretq_u32_u8(m)) == 0) continue;
    rows += vaddvq_u8(vshrq_n_u8(m, 7));
    const auto kept = vandq_u8(values, m);
    const uint16x8_t halves[2] = {vmovl_u8(vget_low_u8(kept)), vmovl_u8(vget_high_u8(kept))};
    for (int h = 0; h < 2; ++h) {
      const auto lo = vmovl_u16(vget_low_u16(halves[h])), hi = vmovl_u16(vget_high_u16(halves[h]));
      const auto p0 = vld1q_u32(price + i + 8 * h), p1 = vld1q_u32(price + i + 8 * h + 4);
      sums = vmlal_u32(vmlal_high_u32(sums, p0, lo), vget_low_u32(p0), vget_low_u32(lo));
      sums = vmlal_u32(vmlal_high_u32(sums, p1, hi), vget_low_u32(p1), vget_low_u32(hi));
    }
  }
  uint64_t revenue = vaddvq_u64(sums);
  for (; i < t.rows(); ++i) {
    if (shipdate[i] - b.date < b.dateSpan && discount[i] - b.disc <= b.discSpan && quantity[i] < b.qty) {
      revenue += static_cast<uint64_t>(price[i]) * discount[i];
      ++rows;
    }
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
