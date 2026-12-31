#include "umb/hash_table.h"

#include <algorithm>
#include <format>
#include <new>
#include <stdexcept>
#include <sys/mman.h>

namespace umb {

namespace {
/// Zeroed pages that take no memory until they are touched.
void* mapPages(size_t bytes) {
  void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) throw std::bad_alloc();
  return p;
}
} // namespace

void HashTableBase::reserve(uint64_t rows, uint32_t entryBytes) {
  if (begin) throw std::logic_error("a hash table can be filled only once");
  stride = entryBytes;
  reservedBytes = std::max<uint64_t>(rows, 1) * entryBytes;
  begin = cursor = static_cast<std::byte*>(mapPages(reservedBytes));
}

void HashTableBase::build() {
  const auto count = static_cast<uint64_t>(cursor - begin) / stride;
  slots = std::bit_ceil(std::max<uint64_t>(count, 2)); // a shift by 64 would not be a shift
  directory = static_cast<uint64_t*>(mapPages(slots * sizeof(uint64_t)));
  shift = 64 - static_cast<uint64_t>(std::countr_zero(slots));
  for (std::byte* p = begin; p != cursor; p += stride) {
    auto& entry = *reinterpret_cast<EntryHeader*>(p);
    if (find(entry.key)) throw std::runtime_error(std::format("join key {} is not unique", entry.key));
    const uint64_t hash = entry.key * kHashFactor;
    uint64_t& slot = directory[hash >> shift];
    entry.next = slot >> 16;
    slot = reinterpret_cast<uint64_t>(p) << 16 | (slot & 0xffff) | tagOf(hash);
  }
}

void HashTableBase::free() noexcept {
  ::munmap(begin, reservedBytes);
  if (directory) ::munmap(directory, slots * sizeof(uint64_t));
}

} // namespace umb
