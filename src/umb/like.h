#pragma once
// SQL LIKE with the wildcard '%'.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace umb {

/// A pattern such as `PROMO%` or `%special%requests%`. Holds its text, so it can be copied into a pipeline.
class LikePattern {
public:
  /// Throws if the pattern is too long, or uses '_', which TPC-H does not need.
  explicit LikePattern(std::string_view pattern);
  bool matches(std::string_view s) const;
  /// What a match contains first, if it can begin anywhere, else empty.
  std::string_view floating() const { return prefix_ == 0 && wildcards_ > 1 ? piece(1) : std::string_view(); }

private:
  static constexpr size_t kMaxLength = 63, kMaxWildcards = 4;
  /// The text before wildcard i, or behind the last one.
  std::string_view piece(size_t i) const {
    const size_t begin = i ? ends_[i - 1] + 1u : 0;
    return std::string_view(text_.data() + begin, ends_[i] - begin);
  }
  std::array<char, kMaxLength> text_{};
  std::array<uint8_t, kMaxWildcards + 1> ends_{};
  uint8_t wildcards_ = 0, prefix_ = 0;
};

} // namespace umb
