#include "umb/memory.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <new>
#include <sys/mman.h>

namespace umb {

namespace {
struct Block {
  void* data;
  size_t bytes;
};
std::mutex mutex;
std::array<Block, 16> kept; // the oldest first
size_t count = 0, inUse = 0;

void* remove(size_t i) {
  void* const data = kept[i].data;
  std::copy(kept.begin() + i + 1, kept.begin() + count--, kept.begin() + i);
  return data;
}
} // namespace

Memory takeMemory(size_t bytes) {
  {
    const std::lock_guard lock(mutex);
    inUse += bytes;
    for (size_t i = count; i-- > 0;)
      if (kept[i].bytes == bytes) return {static_cast<std::byte*>(remove(i)), false};
  }
  void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) {
    const std::lock_guard lock(mutex);
    inUse -= bytes;
    throw std::bad_alloc();
  }
  return {static_cast<std::byte*>(p), true};
}

void giveMemory(void* data, size_t bytes) noexcept {
  const std::lock_guard lock(mutex);
  inUse -= bytes;
  if (count == kept.size()) {
    const size_t oldest = kept[0].bytes;
    ::munmap(remove(0), oldest);
  }
  kept[count++] = {data, bytes};
}

size_t memoryInUse() {
  const std::lock_guard lock(mutex);
  return inUse;
}

} // namespace umb
