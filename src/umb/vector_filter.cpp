#include "umb/vector_filter.h"

#include <algorithm>
#include <arm_neon.h>
#include <bit>
#include <cstring>

#include "umb/schema.h"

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

/// The first occurrence of `needle` that ends before `end`, or null. Reads up to kTextPadding bytes too far.
const char* findText(const char* p, const char* end, std::string_view needle) {
  const auto n = static_cast<ptrdiff_t>(needle.size());
  const auto* bytes = reinterpret_cast<const uint8_t*>(p);
  const uint8x16_t first = splat(static_cast<uint8_t>(needle.front())), last = splat(static_cast<uint8_t>(needle.back()));
  for (; end - p >= n; p += 16, bytes += 16) {
    const uint8x16_t candidates = vandq_u8(vceqq_u8(load(bytes), first), vceqq_u8(load(bytes + n - 1), last));
    uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(candidates), 4)), 0);
    bits &= 0x8888888888888888; // one of the four that belong to a byte
    for (; bits; bits &= bits - 1) {
      const char* at = p + std::countr_zero(bits) / 4;
      if (end - at < n) return nullptr;
      if (std::memcmp(at, needle.data(), needle.size()) == 0) return at;
    }
  }
  return nullptr;
}

/// mask[i] = all ones if string i begins with the same as the pattern, and rest(i) holds or nothing else matters. `Word` has
/// at most as many bytes as the prefix: its first and last ones are compared at once.
template <class Word, class F>
void filterPrefix(const char* base, const uint32_t* begins, uint32_t rows, const LikePattern& pattern, uint8_t* mask, F&& rest) {
  const auto load = [](const char* p) {
    Word w;
    std::memcpy(&w, p, sizeof w);
    return w;
  };
  const std::string_view prefix = pattern.prefix();
  const size_t n = prefix.size(), tail = n - sizeof(Word);
  const Word first = load(prefix.data()), last = load(prefix.data() + tail);
  const bool all = pattern.isPrefix() && n <= 2 * sizeof(Word);
  for (uint32_t i = 0; i < rows; ++i) {
    const char* const s = base + begins[i];
    const bool same = begins[i + 1] - begins[i] >= n && load(s) == first && load(s + tail) == last;
    mask[i] = same && (all || rest(i)) ? 0xff : 0;
  }
}

/// mask[i] = all ones if string i matches the filter, else zero
void filterText(const void* column, uint64_t begin, uint32_t rows, const TextFilter& f, uint8_t* mask) {
  const char* const base = static_cast<const char*>(column);
  const uint32_t* const begins = static_cast<const uint32_t*>(column) + begin;
  const uint8_t yes = f.wanted ? 0xff : 0, no = static_cast<uint8_t>(~yes);
  const auto text = [&](uint32_t from, uint32_t row) { return std::string_view(base + from, begins[row + 1] - from); };
  const std::string_view needle = f.test == TextFilter::Test::Like ? f.pattern.floating() : std::string_view();
  if (const size_t prefix = f.test == TextFilter::Test::Like ? f.pattern.prefix().size() : 0) {
    const auto matches = [&](uint32_t i) { return f.pattern.matches(text(begins[i], i)); };
    if (prefix >= 8) filterPrefix<uint64_t>(base, begins, rows, f.pattern, mask, matches);
    else if (prefix >= 4) filterPrefix<uint32_t>(base, begins, rows, f.pattern, mask, matches);
    else filterPrefix<char>(base, begins, rows, f.pattern, mask, matches);
    for (uint32_t i = 0; i < rows && !f.wanted; ++i) mask[i] = static_cast<uint8_t>(~mask[i]);
    return;
  }
  if (needle.empty()) {
    for (uint32_t i = 0; i < rows; ++i) mask[i] = f.matches(text(begins[i], i)) ? 0xff : 0;
    return;
  }
  // Few strings contain the needle, so search all of them at once and look at the hits only.
  std::fill_n(mask, rows, no);
  const char* const end = base + begins[rows];
  uint32_t row = 0;
  for (const char* p = base + begins[0]; (p = findText(p, end, needle));) {
    while (base + begins[row + 1] <= p) ++row;
    // The hit may reach into the next string, and then this is no match either.
    if (f.pattern.matches(text(static_cast<uint32_t>(p - base), row))) mask[row] = yes;
    p = base + begins[row + 1]; // if the leftmost occurrence does not lead to a match, no other does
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

bool BoundFilter::resolve(const std::byte* state, uint32_t& lo, uint32_t& hi) const {
  uint64_t k;
  std::memcpy(&k, state + at, sizeof k);
  k += plus;
  const uint64_t largest = UINT64_MAX >> (64 - 8 * bytes), same = k - add; // where both sides are equal
  uint64_t from = 0, to = largest;
  if (k < add) { // then the left side is always larger
    if (test < Test::Greater) return false;
  } else switch (test) {
    case Test::Less:
      if (!same) return false;
      to = same - 1;
      break;
    case Test::LessEqual: to = same; break;
    case Test::Equal: from = to = same; break;
    case Test::Greater:
      if (same >= largest) return false;
      from = same + 1;
      break;
    case Test::GreaterEqual: from = same; break;
  }
  if (from > largest) return false;
  lo = static_cast<uint32_t>(from), hi = static_cast<uint32_t>(std::min(to, largest));
  return true;
}

uint32_t selectRows(const void* const* columns, uint64_t begin, uint32_t rows, std::span<const ColumnFilter> filters,
                    std::span<const TextFilter> texts, SelectionBuffer& out) noexcept {
  alignas(16) uint8_t mask[kVectorRows];
  bool first = true;
  for (const TextFilter& t : texts) {
    if (t.into != TextFilter::kSelect) continue;
    if (std::exchange(first, false)) {
      filterText(columns[t.column], begin, rows, t, mask);
      continue;
    }
    alignas(16) uint8_t more[kVectorRows];
    filterText(columns[t.column], begin, rows, t, more);
    for (uint32_t i = 0; i < rows; ++i) mask[i] &= more[i];
  }
  if (first) {
    applyFilter<true>(columns, begin, rows, filters.front(), mask);
    filters = filters.subspan(1);
  }
  for (const ColumnFilter& f : filters) applyFilter<false>(columns, begin, rows, f, mask);
  for (uint32_t i = rows; i % 64; ++i) mask[i] = 0; // compact reads whole blocks
  return compact(mask, rows, out.data());
}

void testRows(const void* const* columns, uint64_t begin, uint32_t rows, const TextFilter& text, uint8_t* out) noexcept {
  filterText(columns[text.column], begin, rows, text, out);
  for (uint32_t i = 0; i < rows; ++i) out[i] &= 1;
}

} // namespace umb
