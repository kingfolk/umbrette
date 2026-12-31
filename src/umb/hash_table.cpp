#include "umb/hash_table.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <new>
#include <stdexcept>
#include <sys/mman.h>

namespace umb {

namespace {
/// Zeroed pages that take no memory until they are touched.
void* mapPages(size_t bytes) {
  void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) throw std::bad_alloc();
  return p;
}
} // namespace

void HashTableBase::reserve(uint64_t rows, uint32_t entryBytes, unsigned workers) {
  if (memory) throw std::logic_error("a hash table can be filled only once");
  constexpr uint64_t kPage = 1 << 14; // workers share no page
  const uint64_t bytes = (rows * entryBytes / kPage + 1) * kPage;
  stride = entryBytes;
  runs = std::vector<Run>(workers);
  reservedBytes = workers * bytes;
  memory = static_cast<std::byte*>(mapPages(reservedBytes));
  for (unsigned w = 0; w < workers; ++w) runs[w].begin = runs[w].end = memory + w * bytes;
}

/// Returns false if there is another entry with the same key.
inline bool HashTableBase::link(EntryHeader& entry) noexcept {
  const uint64_t hash = entry.key * kHashFactor;
  uint64_t& slot = access.directory[hash >> access.shift];
  const uint64_t old = slot;
  entry.next = old >> 16;
  slot = reinterpret_cast<uint64_t>(&entry) << 16 | (old & 0xffff) | tagOf(hash);
  if (tagOf(hash) & ~old) return true; // the key is new
  for (auto* e = reinterpret_cast<const EntryHeader*>(entry.next); e; e = reinterpret_cast<const EntryHeader*>(e->next))
    if (e->key == entry.key) return false;
  return true;
}

void HashTableBase::build(WorkerPool& pool) {
  const uint64_t count = size();
  slots = std::bit_ceil(std::max<uint64_t>(count, kPartitions)); // a partition has at least one slot
  access.directory = static_cast<uint64_t*>(mapPages(slots * sizeof(uint64_t)));
  access.shift = 64 - static_cast<uint64_t>(std::countr_zero(slots));

  constexpr uint64_t kNone = ~0ull; // keys have 32 bits
  std::atomic<uint64_t> duplicate = kNone;
  const auto add = [&](EntryHeader& entry) {
    if (!link(entry)) duplicate.store(entry.key, std::memory_order_relaxed);
  };
  if (runs.size() == 1) {
    for (std::byte* p = runs[0].begin; p != runs[0].end; p += stride) add(*reinterpret_cast<EntryHeader*>(p));
  } else {
    const uint64_t grain = count < 4096 ? kPartitions : 1; // a small table is not worth waking anybody
    pool.parallelFor(kPartitions, grain, [&](unsigned, uint64_t partition, uint64_t end) {
      for (; partition < end; ++partition)
        for (const Run& run : runs)
          for (EntryHeader* entry : run.partitions[partition]) add(*entry);
    });
  }
  if (duplicate != kNone) throw std::runtime_error(std::format("join key {} is not unique", duplicate.load()));
}

void HashTableBase::free() noexcept {
  ::munmap(memory, reservedBytes);
  if (access.directory) ::munmap(access.directory, slots * sizeof(uint64_t));
}

} // namespace umb
