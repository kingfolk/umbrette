#pragma once
// Hash table for joins on a unique key, filled by one pipeline and then probed by others.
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
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <type_traits>
#include <vector>

#include "umb/worker_pool.h"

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

  /// Makes room for `rows` entries per worker, with any content. A table can be filled only once.
  void reserve(uint64_t rows, uint32_t entryBytes, unsigned workers = 1);
  /// Adds the entries that a worker has written behind its last one, up to `end`.
  void publish(unsigned worker, std::byte* end) {
    Run& run = runs[worker];
    if (runs.size() > 1)
      for (std::byte* p = run.end; p != end; p += stride) {
        auto* entry = reinterpret_cast<EntryHeader*>(p);
        run.partitions[entry->key * kHashFactor >> (64 - kPartitionBits)].push_back(entry);
      }
    run.end = end;
  }
  /// Links the entries. Throws if two of them have the same key.
  void build(WorkerPool& pool = WorkerPool::serial());

  uint64_t size() const {
    uint64_t bytes = 0;
    for (const Run& run : runs) bytes += run.bytes();
    return bytes / stride;
  }
  /// What generated code does for a lookup. Returns null if there is no such key.
  const EntryHeader* find(uint32_t key) const {
    const uint64_t hash = key * kHashFactor;
    const uint64_t slot = access.directory[hash >> access.shift];
    if (tagOf(hash) & ~slot) return nullptr;
    auto* entry = reinterpret_cast<const EntryHeader*>(slot >> 16);
    while (entry && entry->key != key) entry = reinterpret_cast<const EntryHeader*>(entry->next);
    return entry;
  }
  static uint16_t tagOf(uint64_t hash) { return kBloomTags[hash >> kTagShift & ((1u << kTagBits) - 1)]; }

  /// The entries of one worker.
  struct alignas(kCacheLine) Run {
    std::byte *begin = nullptr, *end = nullptr;
    std::array<std::vector<EntryHeader*>, kPartitions> partitions; // unused if there is only one worker
    uint64_t bytes() const { return static_cast<uint64_t>(end - begin); }
  };

  // All data is public: that keeps the layout standard. The access comes first, where generated code looks.
  HashTableAccess access; // without a cursor; every worker has its own copy in its state
  std::vector<Run> runs;
  std::byte* memory = nullptr;
  uint64_t reservedBytes = 0, slots = 0;
  uint32_t stride = 1;

private:
  bool link(EntryHeader& entry) noexcept;
  void free() noexcept;
};

template <class Entry>
class HashTable : public HashTableBase {
  static_assert(offsetof(Entry, header) == 0 && std::is_same_v<decltype(Entry::header), EntryHeader>);

public:
  /// Calls f(entries) for spans that together hold the entries at positions [from, to).
  template <class F>
  void forEachSpan(uint64_t from, uint64_t to, F&& f) const {
    for (const Run& run : runs) {
      const uint64_t count = run.bytes() / sizeof(Entry);
      if (from < count && from < to) f(std::span(reinterpret_cast<const Entry*>(run.begin), count).subspan(from, std::min(to, count) - from));
      from -= std::min(from, count);
      to -= std::min(to, count);
    }
  }
  Entry* find(uint32_t key) { return const_cast<Entry*>(reinterpret_cast<const Entry*>(HashTableBase::find(key))); }
  /// Appends an entry from C++.
  Entry& append(uint32_t key, unsigned worker = 0) {
    std::byte* const p = runs[worker].end;
    Entry& e = *new (p) Entry{};
    e.header.key = key;
    publish(worker, p + sizeof(Entry));
    return e;
  }
};

} // namespace umb
