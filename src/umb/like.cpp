#include "umb/like.h"

#include <algorithm>

namespace umb {

LikePattern::LikePattern(std::string_view pattern) : text_(pattern), anyCharacter_(pattern.contains('_')) {
  for (uint32_t i = 0; i < pattern.size(); ++i)
    if (pattern[i] == '%') ends_.push_back(i);
  ends_.push_back(static_cast<uint32_t>(pattern.size()));
}

LikePattern LikePattern::exactly(std::string_view text) {
  LikePattern p;
  p.text_ = text;
  p.ends_ = {static_cast<uint32_t>(text.size())};
  return p;
}

namespace {
/// A character is what begins with a byte that does not continue another one in UTF-8.
size_t characterAt(std::string_view s, size_t i) {
  size_t end = i + 1;
  while (end < s.size() && (static_cast<unsigned char>(s[end]) & 0xc0) == 0x80) ++end;
  return end - i;
}

/// Where the n-th character after the one at `i` begins.
size_t skip(std::string_view s, size_t i, size_t n) {
  for (; n && i < s.size(); --n) i += characterAt(s, i);
  return i;
}

/// Goes back to the last '%' when something does not fit, and lets it stand for one more character.
bool matchesSlowly(std::string_view s, std::string_view p) {
  size_t i = 0, k = 0, star = p.npos, from = 0;
  while (i < s.size()) {
    if (k < p.size() && p[k] == '%') {
      star = ++k;
      from = i;
    } else if (k < p.size() && p[k] == '_') {
      i += characterAt(s, i);
      ++k;
    } else if (k < p.size() && p[k] == s[i]) {
      ++i, ++k;
    } else if (star != p.npos) {
      from += characterAt(s, from);
      i = from, k = star;
    } else {
      return false;
    }
  }
  return std::ranges::all_of(p.substr(k), [](char c) { return c == '%'; });
}
} // namespace

std::string_view substring(std::string_view s, size_t from, size_t length) {
  const size_t begin = skip(s, 0, from);
  return s.substr(begin, skip(s, begin, length) - begin);
}

bool LikePattern::matches(std::string_view s) const {
  if (anyCharacter_) return matchesSlowly(s, text_);
  const size_t wildcards = ends_.size() - 1;
  if (wildcards == 0) return s == text_;
  const std::string_view prefix = piece(0), suffix = piece(wildcards);
  if (s.size() < prefix.size() + suffix.size() || !s.starts_with(prefix) || !s.ends_with(suffix)) return false;
  s = s.substr(prefix.size(), s.size() - prefix.size() - suffix.size());
  for (size_t i = 1; i < wildcards; ++i) { // the leftmost occurrence leaves the most for the pieces behind it
    const size_t at = s.find(piece(i));
    if (at == s.npos) return false;
    s.remove_prefix(at + piece(i).size());
  }
  return true;
}

} // namespace umb
