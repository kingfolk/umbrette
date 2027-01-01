#pragma once
// What the runtime does with aggregates. An aggregate goes through five steps:
//   initialize  the state of a group without rows
//   update      takes in a row. This is generated code, see Ref in codegen.h
//   merge       takes in what another worker has
//   finalize    the result, see Sum in layout.h
//   destroy     gives back what the state owns
#include <cstddef>
#include <cstdint>

namespace umb {

/// Aggregates of one kind: `bytes` bytes of neighboring fields in each of `count` groups, which begin `stride`
/// bytes apart.
struct Cells {
  uint32_t bytes, stride, count;
};

/// The steps that the runtime takes, for many aggregates at once.
struct Aggregation {
  void (*initialize)(std::byte* at, const Cells& cells) noexcept = nullptr; // null: all bytes are zero
  bool (*merge)(std::byte* into, const std::byte* from, const Cells& cells) noexcept = nullptr; // false if the result does not fit
  void (*destroy)(std::byte* at, const Cells& cells) noexcept = nullptr; // null: it owns nothing
};

/// Sums and counts of 64 bits.
bool addUp(std::byte* into, const std::byte* from, const Cells& cells) noexcept;
inline constexpr Aggregation kAddition{.merge = addUp};

/// Sums of numbers with a sign, of which the plan knows that they fit.
bool addUpWrapping(std::byte* into, const std::byte* from, const Cells& cells) noexcept;
inline constexpr Aggregation kWrappingAddition{.merge = addUpWrapping};

/// Sums of doubles.
bool addUpFloats(std::byte* into, const std::byte* from, const Cells& cells) noexcept;
inline constexpr Aggregation kFloatAddition{.merge = addUpFloats};

/// The largest of 64-bit values.
bool takeMaximum(std::byte* into, const std::byte* from, const Cells& cells) noexcept;
inline constexpr Aggregation kMaximum{.merge = takeMaximum};

/// Sums of 128 bits.
bool addUpWide(std::byte* into, const std::byte* from, const Cells& cells) noexcept;
inline constexpr Aggregation kWideAddition{.merge = addUpWide};

} // namespace umb
