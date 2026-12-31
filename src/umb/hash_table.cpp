#include "umb/hash_table.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <mutex>
#include <new>
#include <stdexcept>
#include <sys/mman.h>

namespace umb {

namespace {
/// Memory for hash tables, with any content. The first touch of a page is slow, and workers that touch new
/// pages at the same time wait for each other in the kernel. So the regions that were freed last are kept
/// for the next table of the same size, which usually comes with the next run of the query.
class Regions {
public:
  void* take(size_t bytes) {
    {
      const std::lock_guard lock(mutex_);
      for (size_t i = count_; i-- > 0;)
        if (kept_[i].bytes == bytes) return remove(i);
    }
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
    return p;
  }
  void give(void* memory, size_t bytes) noexcept {
    const std::lock_guard lock(mutex_);
    if (count_ == kept_.size()) {
      const size_t oldest = kept_[0].bytes;
      ::munmap(remove(0), oldest);
    }
    kept_[count_++] = {memory, bytes};
  }

private:
  struct Region {
    void* memory;
    size_t bytes;
  };
  void* remove(size_t i) {
    void* const memory = kept_[i].memory;
    std::copy(kept_.begin() + i + 1, kept_.begin() + count_--, kept_.begin() + i);
    return memory;
  }
  std::mutex mutex_;
  std::array<Region, 8> kept_; // the oldest first
  size_t count_ = 0;
} regions;
} // namespace

void HashTableBase::reserve(uint64_t rows, uint32_t entryBytes, unsigned workers) {
  if (memory) throw std::logic_error("a hash table can be filled only once");
  constexpr uint64_t kPage = 1 << 14; // workers share no page
  const uint64_t bytes = (rows * entryBytes / kPage + 1) * kPage;
  stride = entryBytes;
  runs = std::vector<Run>(workers);
  reservedBytes = workers * bytes;
  memory = static_cast<std::byte*>(regions.take(reservedBytes));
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
  access.directory = static_cast<uint64_t*>(regions.take(slots * sizeof(uint64_t)));
  access.shift = 64 - static_cast<uint64_t>(std::countr_zero(slots));

  constexpr uint64_t kNone = ~0ull; // keys have 32 bits
  std::atomic<uint64_t> duplicate = kNone;
  const auto add = [&](EntryHeader& entry) {
    if (!link(entry)) duplicate.store(entry.key, std::memory_order_relaxed);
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
  if (duplicate != kNone) throw std::runtime_error(std::format("join key {} is not unique", duplicate.load()));
}

void HashTableBase::free() noexcept {
  regions.give(memory, reservedBytes);
  if (access.directory) regions.give(access.directory, slots * sizeof(uint64_t));
}

} // namespace umb
