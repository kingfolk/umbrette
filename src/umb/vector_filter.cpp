#include "umb/vector_filter.h"

#include <arm_neon.h>
#include <bit>

namespace umb {

namespace {

// Overloads that let one loop serve every element type.
uint8x16_t load(const uint8_t* p) { return vld1q_u8(p); }
uint16x8_t load(const uint16_t* p) { return vld1q_u16(p); }
uint32x4_t load(const uint32_t* p) { return vld1q_u32(p); }
uint8x16_t splat(uint8_t v) { return vdupq_n_u8(v); }
uint16x8_t splat(uint16_t v) { return vdupq_n_u16(v); }
uint32x4_t splat(uint32_t v) { return vdupq_n_u32(v); }
uint8x16_t within(uint8x16_t v, uint8x16_t lo, uint8x16_t span) { return vcleq_u8(vsubq_u8(v, lo), span); }
uint16x8_t within(uint16x8_t v, uint16x8_t lo, uint16x8_t span) { return vcleq_u16(vsubq_u16(v, lo), span); }
uint32x4_t within(uint32x4_t v, uint32x4_t lo, uint32x4_t span) { return vcleq_u32(vsubq_u32(v, lo), span); }

/// 16 comparison results as bytes of ones or zeros.
template <class T, class V>
uint8x16_t match16(const T* p, V lo, V span) {
  if constexpr (sizeof(T) == 1) {
    return within(load(p), lo, span);
  } else if constexpr (sizeof(T) == 2) {
    return vuzp1q_u8(vreinterpretq_u8_u16(within(load(p), lo, span)), vreinterpretq_u8_u16(within(load(p + 8), lo, span)));
  } else {
    const auto half = [&](const T* q) {
      return vuzp1q_u16(vreinterpretq_u16_u32(within(load(q), lo, span)), vreinterpretq_u16_u32(within(load(q + 4), lo, span)));
    };
    return vuzp1q_u8(vreinterpretq_u8_u16(half(p)), vreinterpretq_u8_u16(half(p + 8)));
  }
}

/// mask[i] = (First ? all ones : mask[i]) & (value in interval)
template <class T, bool First>
void filterColumn(const void* column, uint64_t begin, uint32_t rows, const ColumnFilter& f, uint8_t* mask) {
  const T* values = static_cast<const T*>(column) + begin;
  const T lo = static_cast<T>(f.lo), span = static_cast<T>(f.span);
  const auto los = splat(lo), spans = splat(span);
  uint32_t i = 0;
  for (; i + 16 <= rows; i += 16) {
    uint8x16_t m = match16(values + i, los, spans);
    if constexpr (!First) m = vandq_u8(m, vld1q_u8(mask + i));
    vst1q_u8(mask + i, m);
  }
  for (; i < rows; ++i) {
    const uint8_t m = static_cast<T>(values[i] - lo) <= span ? 0xff : 0;
    mask[i] = First ? m : mask[i] & m;
  }
}

template <bool First>
void applyFilter(const void* const* columns, uint64_t begin, uint32_t rows, const ColumnFilter& f, uint8_t* mask) {
  const void* column = columns[f.column];
  switch (f.bytes) {
  case 1: return filterColumn<uint8_t, First>(column, begin, rows, f, mask);
  case 2: return filterColumn<uint16_t, First>(column, begin, rows, f, mask);
  case 4: return filterColumn<uint32_t, First>(column, begin, rows, f, mask);
  }
}

/// kPositions[bits] lists the set bits of a byte, lowest first.
constexpr auto kPositions = [] {
  std::array<std::array<uint8_t, 8>, 256> table{};
  for (unsigned bits = 0; bits < 256; ++bits)
    for (unsigned bit = 0, n = 0; bit < 8; ++bit)
      if (bits >> bit & 1) table[bits][n++] = static_cast<uint8_t>(bit);
  return table;
}();

/// Bit i is set if row i of the 64 rows at `mask` matches.
uint64_t matchBits(const uint8_t* mask) {
  static constexpr uint8_t kBits[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
  const uint8x16_t bit = vld1q_u8(kBits);
  const auto part = [&](size_t i) { return vandq_u8(vld1q_u8(mask + 16 * i), bit); };
  const uint8x16_t sums = vpaddq_u8(vpaddq_u8(part(0), part(1)), vpaddq_u8(part(2), part(3)));
  return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(sums, sums)), 0);
}

/// Lists the matching rows. The number of matches in a block is hard to predict, so a block with few
/// of them always writes four rows and one with more always writes 64; only the valid ones count.
/// The list never gets ahead of the rows seen, so these writes stay inside `out`.
uint32_t compact(const uint8_t* mask, uint32_t rows, uint16_t* out) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < rows; i += 64) {
    uint64_t bits = matchBits(mask + i);
    const auto matches = static_cast<uint32_t>(std::popcount(bits));
    if (matches <= 4) {
      for (uint32_t k = 0; k < 4; ++k, bits &= bits - 1) out[n + k] = static_cast<uint16_t>(i + static_cast<uint32_t>(std::countr_zero(bits)));
    } else {
      for (uint32_t byte = 0, m = n; byte < 8; ++byte) {
        const auto b = static_cast<uint8_t>(bits >> 8 * byte);
        vst1q_u16(out + m, vaddw_u8(splat(static_cast<uint16_t>(i + 8 * byte)), vld1_u8(kPositions[b].data())));
        m += static_cast<uint32_t>(std::popcount(b));
      }
    }
    n += matches;
  }
  return n;
}

} // namespace

uint32_t selectRows(const void* const* columns, uint64_t begin, uint32_t rows, std::span<const ColumnFilter> filters,
                    SelectionBuffer& out) noexcept {
  alignas(16) uint8_t mask[kVectorRows];
  applyFilter<true>(columns, begin, rows, filters.front(), mask);
  for (const ColumnFilter& f : filters.subspan(1)) applyFilter<false>(columns, begin, rows, f, mask);
  for (uint32_t i = rows; i % 64; ++i) mask[i] = 0; // compact reads whole blocks
  return compact(mask, rows, out.data());
}

} // namespace umb
