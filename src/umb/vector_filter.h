#pragma once
// Precompiled filter primitives for strategy C. Each one compares a whole vector of values against
// constants with SIMD, so the query compiler only has to say which column and which interval.
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "umb/like.h"

namespace umb {

inline constexpr uint32_t kVectorRows = 1024;

/// lo <= column[row] <= lo + span
struct ColumnFilter {
  uint32_t column;
  uint32_t bytes; // element size: 1, 2 or 4
  uint32_t lo, span;
};

/// A test of the strings in a text column. All strategies leave this to the runtime.
struct TextFilter {
  enum class Test : uint8_t { Like, Less, LessEqual }; // the last two compare with the text of the pattern
  static constexpr uint32_t kSelect = UINT32_MAX;
  uint32_t column;
  bool wanted; // false for NOT LIKE
  LikePattern pattern;
  Test test = Test::Like;
  uint32_t into = kSelect; // position of a column of bytes for the results, or kSelect to drop the other rows
  bool matches(std::string_view s) const {
    return (test == Test::Like ? pattern.matches(s) : test == Test::Less ? s < pattern.text() : s <= pattern.text()) == wanted;
  }
};

/// Row numbers within a vector.
using SelectionBuffer = std::array<uint16_t, kVectorRows>;

/// Writes the rows of [begin, begin + rows) that pass all filters to `out`, relative to `begin` and
/// ascending, and returns how many there are. Needs at least one filter and at most kVectorRows rows. Skips texts
/// that do not select.
uint32_t selectRows(const void* const* columns, uint64_t begin, uint32_t rows, std::span<const ColumnFilter> filters,
                    std::span<const TextFilter> texts, SelectionBuffer& out) noexcept;

/// out[i] = 1 if the text in row begin + i passes, else 0.
void testRows(const void* const* columns, uint64_t begin, uint32_t rows, const TextFilter& text, uint8_t* out) noexcept;

} // namespace umb
