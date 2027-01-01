#pragma once
// Hash table for joins on a unique key, filled by one pipeline and then probed by others. If the entries say
// how to merge two of them, a key may also occur several times: that makes it a GROUP BY or a DISTINCT.
//
// Building has two phases. Generated code appends entries to a contiguous array, one per worker. The
// arrays are reserved for the largest possible number of rows, so appending only moves a cursor and
// generated code never calls out. Then `build` links the entries into a directory of the right size.
//
// Workers link without atomic instructions: the top bits of the hash divide the directory into partitions,
// and one worker links all entries of a partition. The entries are sorted into partitions right after
// they were written, while they are in the cache.
//
// A directory slot holds the address of a chain's first entry in its upper 48 bits and a small Bloom
// filter over the chain in its lower 16. Most probes that find nothing stop there.
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <type_traits>
#include <vector>

#include "umb/worker_pool.h"

namespace umb {

/// Every entry begins with this or with a WideHeader. `next` is written by `build`. The struct has no padding
/// at its end, so small fields of an entry can share a word with the key.
struct [[gnu::packed, gnu::aligned(4)]] EntryHeader {
  uint64_t next;
  uint32_t key;
};
struct [[gnu::packed, gnu::aligned(4)]] WideHeader {
  uint64_t next;
  uint64_t key;
};
static_assert(sizeof(EntryHeader) == 12 && sizeof(WideHeader) == 16);
static_assert(offsetof(EntryHeader, key) == offsetof(WideHeader, key));

/// Entries of this type can be merged: `static void merge(Entry& into, const Entry& from)`. Sums that it adds up
/// need no check, because pipelines that could make them too large do not compile.
template <class Entry>
concept Mergeable = requires(Entry& into, const Entry& from) { Entry::merge(into, from); };

/// Four of the sixteen filter bits, chosen by 11 bits of the hash.
inline constexpr auto kBloomTags = [] {
  std::array<uint16_t, 2048> tags{};
  size_t n = 0;
  while (n < tags.size())
    for (uint32_t v = 0; v < 1u << 16 && n < tags.size(); ++v)
      if (std::popcount(v) == 4) tags[n++] = static_cast<uint16_t>(v);
  return tags;
}();

/// What generated code knows about a hash table. It relies on the member order.
struct HashTableAccess {
  uint64_t* directory = nullptr; // null until built
  uint64_t shift = 0;            // slot = hash >> shift
  std::byte* cursor = nullptr;   // where the worker's next entry goes
};

/// Generated code relies on the constants.
class HashTableBase {
public:
  static constexpr uint64_t kHashFactor = 0x9e3779b97f4a7c15; // the slot comes from the top bits of key * factor
  static constexpr uint32_t kTagShift = 21, kTagBits = 11;
  static constexpr uint32_t kPartitionBits = 6, kPartitions = 1u << kPartitionBits;

  constexpr HashTableBase() = default;
  HashTableBase(const HashTableBase&) = delete;
  HashTableBase& operator=(const HashTableBase&) = delete;
  constexpr ~HashTableBase() {
    if (memory) free();
  }
  /// Gives the memory back before the table itself goes. It is then as if it had never been filled, so lookups fail.
  void release() noexcept {
    if (memory) free();
    memory = nullptr;
    access = {};
    runs.clear();
  }

  /// Makes room for `rows` entries per worker, with any content. A table can be filled only once.
  void reserve(uint64_t rows, uint32_t entryBytes, unsigned workers = 1);
  /// Adds the entries that a worker has written behind its last one, up to `end`.
  void publish(unsigned worker, std::byte* end) {
    Run& run = runs[worker];
    if (runs.size() > 1)
      for (std::byte* p = run.end; p != end; p += stride) {
        auto* entry = reinterpret_cast<EntryHeader*>(p);
        run.partitions[keyOf(*entry) * kHashFactor >> (64 - kPartitionBits)].push_back(entry);
      }
    run.end = end;
  }
  /// Links the entries. If two of them have the same key, they are merged, or this throws.
  void build(WorkerPool& pool = WorkerPool::serial());

  /// How many entries were added, including those that were merged into others.
  uint64_t size() const {
    uint64_t bytes = 0;
    for (const Run& run : runs) bytes += run.bytes();
    return bytes / stride;
  }
  /// What generated code does for a lookup. Returns null if there is no such key.
  const EntryHeader* find(uint64_t key) const {
    const uint64_t hash = key * kHashFactor;
    const uint64_t slot = access.directory[hash >> access.shift];
    if (tagOf(hash) & ~slot) return nullptr;
    auto* entry = reinterpret_cast<const EntryHeader*>(slot >> 16);
    while (entry && keyOf(*entry) != key) entry = reinterpret_cast<const EntryHeader*>(entry->next);
    return entry;
  }
  /// Calls f(first, last) for ranges of memory that together hold the entries at positions [from, to).
  template <class F>
  void forEachRange(uint64_t from, uint64_t to, F&& f) const {
    for (const Run& run : runs) {
      const uint64_t count = run.bytes() / stride;
      const std::byte* const begin = run.begin;
      if (from < count && from < to) f(begin + from * stride, begin + std::min(to, count) * stride);
      from -= std::min(from, count);
      to -= std::min(to, count);
    }
  }
  uint64_t keyOf(const EntryHeader& entry) const {
    const auto* p = reinterpret_cast<const std::byte*>(&entry) + offsetof(EntryHeader, key);
    uint64_t key = 0;
    if (wide) std::memcpy(&key, p, sizeof key);
    else std::memcpy(&key, p, sizeof(uint32_t)); // little-endian
    return key;
  }
  static uint16_t tagOf(uint64_t hash) { return kBloomTags[hash >> kTagShift & ((1u << kTagBits) - 1)]; }

  /// The entries of one worker.
  struct alignas(kCacheLine) Run {
    std::byte *begin = nullptr, *end = nullptr;
    std::array<std::vector<EntryHeader*>, kPartitions> partitions; // unused if there is only one worker
    uint64_t bytes() const { return static_cast<uint64_t>(end - begin); }
  };

  // All data is public: that keeps the layout standard. The access comes first, where generated code looks.
  HashTableAccess access; // without a cursor; every worker has its own copy in its frame
  std::vector<Run> runs;
  std::byte* memory = nullptr;
  uint64_t reservedBytes = 0, usedBytes = 0, slots = 0;
  uint32_t stride = 1;
  bool wide = false;                                                // the keys have 64 bits
  void (*merge)(EntryHeader& into, const EntryHeader& from) = nullptr; // null if keys have to be unique
  bool keepsAll = false;                                            // or if all entries with a key stay
  uint64_t sumBound = 0; // no sum in an entry is larger, as in a DenseTable

  static constexpr uint64_t kMerged = 1; // `next` of an entry that is no longer used; not an address

private:
  bool link(EntryHeader& entry) noexcept;
  void free() noexcept;
};

template <class Entry>
class HashTable : public HashTableBase {
  static constexpr bool kWide = std::is_same_v<decltype(Entry::header), WideHeader>;
  static_assert(offsetof(Entry, header) == 0 && (kWide || std::is_same_v<decltype(Entry::header), EntryHeader>));

public:
  constexpr HashTable() {
    wide = kWide;
    if constexpr (Mergeable<Entry>)
      merge = [](EntryHeader& into, const EntryHeader& from) {
        Entry::merge(reinterpret_cast<Entry&>(into), reinterpret_cast<const Entry&>(from));
      };
  }

  /// Calls f(entry) for every entry of a table that is built.
  template <class F>
  void forEach(F&& f) const {
    forEachSpan(0, size(), [&](std::span<const Entry> entries) {
      for (const Entry& e : entries)
        if (e.header.next != kMerged) f(e);
    });
  }
  /// Calls f(entries) for spans that together hold the entries at positions [from, to).
  template <class F>
  void forEachSpan(uint64_t from, uint64_t to, F&& f) const {
    forEachRange(from, to, [&](const std::byte* first, const std::byte* last) {
      f(std::span(reinterpret_cast<const Entry*>(first), reinterpret_cast<const Entry*>(last)));
    });
  }
  Entry* find(uint64_t key) { return const_cast<Entry*>(reinterpret_cast<const Entry*>(HashTableBase::find(key))); }
  /// Appends an entry from C++.
  Entry& append(decltype(Entry::header.key) key, unsigned worker = 0) {
    std::byte* const p = runs[worker].end;
    Entry& e = *new (p) Entry{};
    e.header.key = key;
    publish(worker, p + sizeof(Entry));
    return e;
  }
};

} // namespace umb
