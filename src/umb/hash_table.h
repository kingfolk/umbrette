#pragma once
// Hash table for joins on a unique key, filled by one pipeline and then probed by others.
//
// Building has two phases. Generated code appends entries to one contiguous array; the array is
// reserved for the largest possible number of rows, so appending only moves a cursor and generated code
// never calls out. Then `build` links the entries into a directory of the right size.
//
// A directory slot holds the address of a chain's first entry in its upper 48 bits and a small Bloom
// filter over the chain in its lower 16. Most probes that find nothing stop there.
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace umb {

/// Every entry begins with this. `next` is written by `build`. The struct has no padding at its end, so
/// small fields of an entry can share a word with the key.
struct [[gnu::packed, gnu::aligned(4)]] EntryHeader {
  uint64_t next;
  uint32_t key;
};

static_assert(sizeof(EntryHeader) == 12);

/// Four of the sixteen filter bits, chosen by 11 bits of the hash.
inline constexpr auto kBloomTags = [] {
  std::array<uint16_t, 2048> tags{};
  size_t n = 0;
  while (n < tags.size())
    for (uint32_t v = 0; v < 1u << 16 && n < tags.size(); ++v)
      if (std::popcount(v) == 4) tags[n++] = static_cast<uint16_t>(v);
  return tags;
}();

/// Generated code relies on the member order and on the constants below.
class HashTableBase {
public:
  static constexpr uint64_t kHashFactor = 0x9e3779b97f4a7c15; // the slot comes from the top bits of key * factor
  static constexpr uint32_t kTagShift = 21, kTagBits = 11;

  constexpr HashTableBase() = default;
  HashTableBase(const HashTableBase&) = delete;
  HashTableBase& operator=(const HashTableBase&) = delete;
  constexpr ~HashTableBase() {
    if (begin) free();
  }

  /// Makes room for `rows` zeroed entries. A table can be filled only once.
  void reserve(uint64_t rows, uint32_t entryBytes);
  /// Links the entries. Throws if two of them have the same key.
  void build();
  /// What generated code does for a lookup. Returns null if there is no such key.
  const EntryHeader* find(uint32_t key) const {
    const uint64_t hash = key * kHashFactor;
    const uint64_t slot = directory[hash >> shift];
    if (tagOf(hash) & ~slot) return nullptr;
    auto* entry = reinterpret_cast<const EntryHeader*>(slot >> 16);
    while (entry && entry->key != key) entry = reinterpret_cast<const EntryHeader*>(entry->next);
    return entry;
  }
  static uint16_t tagOf(uint64_t hash) { return kBloomTags[hash >> kTagShift & ((1u << kTagBits) - 1)]; }

  // All data is public: that keeps the layout standard, and generated code reads the first three anyway.
  uint64_t* directory = nullptr; // null until built
  uint64_t shift = 0;            // slot = hash >> shift
  std::byte* cursor = nullptr;   // end of the entries
  std::byte* begin = nullptr;
  uint64_t reservedBytes = 0, slots = 0;
  uint32_t stride = 0;

private:
  void free() noexcept;
};

template <class Entry>
class HashTable : public HashTableBase {
  static_assert(offsetof(Entry, header) == 0 && std::is_same_v<decltype(Entry::header), EntryHeader>);

public:
  std::span<const Entry> entries() const {
    return {reinterpret_cast<const Entry*>(begin), reinterpret_cast<const Entry*>(cursor)};
  }
  Entry* find(uint32_t key) { return const_cast<Entry*>(reinterpret_cast<const Entry*>(HashTableBase::find(key))); }
  /// Appends an entry from C++.
  Entry& append(uint32_t key) {
    Entry& e = *reinterpret_cast<Entry*>(cursor);
    cursor += sizeof(Entry);
    e.header.key = key;
    return e;
  }
};

} // namespace umb
