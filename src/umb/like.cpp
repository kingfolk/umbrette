#include "umb/like.h"

#include <algorithm>
#include <stdexcept>
#include <string>

namespace umb {

LikePattern::LikePattern(std::string_view pattern) {
  const auto fail = [&](const char* why) { throw std::invalid_argument("LIKE pattern '" + std::string(pattern) + "' " + why); };
  if (pattern.size() > kMaxLength) fail("is too long");
  if (pattern.contains('_')) fail("uses '_', which is not supported");
  std::ranges::copy(pattern, text_.begin());
  for (size_t i = 0; i < pattern.size(); ++i) {
    if (pattern[i] != '%') continue;
    if (wildcards_ == kMaxWildcards) fail("has too many wildcards");
    ends_[wildcards_++] = static_cast<uint8_t>(i);
  }
  ends_[wildcards_] = static_cast<uint8_t>(pattern.size());
  prefix_ = ends_[0];
}

bool LikePattern::matches(std::string_view s) const {
  if (wildcards_ == 0) return s == piece(0);
  const std::string_view prefix = piece(0), suffix = piece(wildcards_);
  if (s.size() < prefix.size() + suffix.size() || !s.starts_with(prefix) || !s.ends_with(suffix)) return false;
  s = s.substr(prefix.size(), s.size() - prefix.size() - suffix.size());
  for (size_t i = 1; i < wildcards_; ++i) { // the leftmost occurrence leaves the most for the pieces behind it
    const size_t at = s.find(piece(i));
    if (at == s.npos) return false;
    s.remove_prefix(at + piece(i).size());
  }
  return true;
}

} // namespace umb
