#include "umb/hash_table.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <stdexcept>

#include "umb/memory.h"

namespace umb {

void HashTableBase::reserve(uint64_t rows, uint32_t entryBytes, unsigned workers) {
  if (memory) throw std::logic_error("a hash table can be filled only once");
  constexpr uint64_t kPage = 1 << 14; // workers share no page
  const uint64_t bytes = (rows * entryBytes / kPage + 1) * kPage;
  stride = entryBytes;
  runs = std::vector<Run>(workers);
  reservedBytes = workers * bytes;
  memory = reserveMemory(reservedBytes).data;
  for (unsigned w = 0; w < workers; ++w) runs[w].begin = runs[w].end = memory + w * bytes;
}

/// Returns false if there is another entry with the same key and they cannot be merged.
inline bool HashTableBase::link(EntryHeader& entry) noexcept {
  const uint64_t key = keyOf(entry), hash = key * kHashFactor;
  uint64_t& slot = access.directory[hash >> access.shift];
  const uint64_t old = slot;
  const uint16_t tag = tagOf(hash);
  if (!(tag & ~old) && !keepsAll) { // else the key is new
    for (auto* e = reinterpret_cast<EntryHeader*>(old >> 16); e; e = reinterpret_cast<EntryHeader*>(e->next)) {
      if (keyOf(*e) != key) continue;
      if (!merge) return false;
      merge(*e, entry);
      entry.next = kMerged;
      return true;
    }
  }
  entry.next = old >> 16;
  slot = reinterpret_cast<uint64_t>(&entry) << 16 | (old & 0xffff) | tag;
  return true;
}

void HashTableBase::build(WorkerPool& pool) {
  const uint64_t count = size();
  countMemory(usedBytes = count * stride);
  slots = std::bit_ceil(std::max<uint64_t>(count, kPartitions)); // a partition has at least one slot
  access.directory = reinterpret_cast<uint64_t*>(takeMemory(slots * sizeof(uint64_t)).data);
  access.shift = 64 - static_cast<uint64_t>(std::countr_zero(slots));

  std::atomic<uint64_t> duplicate = 0;
  std::atomic<bool> unique = true;
  const auto add = [&](EntryHeader& entry) {
    if (link(entry)) return;
    duplicate.store(keyOf(entry), std::memory_order_relaxed);
    unique.store(false, std::memory_order_relaxed);
  };
  const auto clear = [&](uint64_t partition, uint64_t count) {
    const uint64_t size = slots / kPartitions;
    std::memset(access.directory + partition * size, 0, count * size * sizeof(uint64_t));
  };
  if (runs.size() == 1) {
    clear(0, kPartitions);
    for (std::byte* p = runs[0].begin; p != runs[0].end; p += stride) add(*reinterpret_cast<EntryHeader*>(p));
  } else {
    const uint64_t grain = count < 4096 ? kPartitions : 1; // a small table is not worth waking anybody
    pool.parallelFor(kPartitions, grain, [&](unsigned, uint64_t partition, uint64_t end) {
      for (; partition < end; ++partition) {
        clear(partition, 1);
        for (const Run& run : runs)
          for (EntryHeader* entry : run.partitions[partition]) add(*entry);
      }
    });
  }
  if (!unique) throw std::runtime_error(std::format("join key {} is not unique", duplicate.load()));
}

void HashTableBase::free() noexcept {
  giveReserved(memory, reservedBytes, usedBytes);
  if (access.directory) giveMemory(access.directory, slots * sizeof(uint64_t));
}

} // namespace umb
