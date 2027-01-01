#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace umb {

/// A list that seldom has more than `kInline` elements. Those are stored here, and a longer list on the heap.
template <class T, size_t kInline>
class Few {
public:
  void assign(std::span<const T> all) {
    count_ = static_cast<uint32_t>(all.size());
    if (count_ <= kInline) std::ranges::copy(all, few_.begin());
    else many_.assign(all.begin(), all.end());
  }
  const T* data() const { return count_ <= kInline ? few_.data() : many_.data(); }
  size_t size() const { return count_; }
  const T* begin() const { return data(); }
  const T* end() const { return data() + count_; }
  const T& operator[](size_t i) const { return data()[i]; }

private:
  uint32_t count_ = 0;
  std::array<T, kInline> few_{};
  std::vector<T> many_;
};

} // namespace umb
