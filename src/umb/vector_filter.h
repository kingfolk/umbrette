#pragma once
// Precompiled filter primitives for strategy C. Each one compares a whole vector of values against
// constants with SIMD, so the query compiler only has to say which column and which interval.
#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include "umb/like.h"

namespace umb {

inline constexpr uint32_t kVectorRows = 1024;

/// lo <= column[row] <= lo + span
struct ColumnFilter {
  uint32_t column;
  uint32_t bytes; // element size: 1, 2 or 4
  uint32_t lo, span;
};

/// Whether a text column matches a pattern. All strategies leave this to the runtime.
struct TextFilter {
  uint32_t column;
  bool wanted; // false for NOT LIKE
  LikePattern pattern;
};

/// Row numbers within a vector.
using SelectionBuffer = std::array<uint16_t, kVectorRows>;

/// Writes the rows of [begin, begin + rows) that pass all filters to `out`, relative to `begin` and
/// ascending, and returns how many there are. Needs at least one filter and at most kVectorRows rows.
uint32_t selectRows(const void* const* columns, uint64_t begin, uint32_t rows, std::span<const ColumnFilter> filters,
                    const std::optional<TextFilter>& text, SelectionBuffer& out) noexcept;

} // namespace umb
