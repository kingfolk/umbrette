#pragma once
// SQL LIKE.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace umb {

/// At most `length` characters of UTF-8 from position `from` on, counted from 0.
std::string_view substring(std::string_view s, size_t from, size_t length);

/// A pattern such as `PROMO%` or `%special%requests%`. '%' stands for any text and '_' for one character.
class LikePattern {
public:
  explicit LikePattern(std::string_view pattern);
  /// Only the text itself, even if it has characters that are wildcards elsewhere.
  static LikePattern exactly(std::string_view text);
  bool matches(std::string_view s) const;
  /// What a match contains first, if it can begin anywhere, else empty.
  std::string_view floating() const {
    return ends_.size() > 2 && ends_[0] == 0 && !anyCharacter_ ? piece(1) : std::string_view();
  }
  /// What every match begins with, or empty, and whether nothing else matters.
  std::string_view prefix() const { return anyCharacter_ ? std::string_view() : piece(0); }
  bool isPrefix() const { return !anyCharacter_ && ends_.size() == 2 && ends_[0] + 1 == ends_[1]; }
  const std::string& text() const { return text_; }

private:
  LikePattern() = default;
  /// The text before wildcard i, or behind the last one.
  std::string_view piece(size_t i) const {
    const size_t begin = i ? ends_[i - 1] + 1u : 0;
    return std::string_view(text_).substr(begin, ends_[i] - begin);
  }
  std::string text_;
  std::vector<uint32_t> ends_; // where there is a '%', and then the end of the text
  bool anyCharacter_ = false;  // there is a '_'
};

} // namespace umb
