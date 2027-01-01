#include "umb/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <new>
#include <utility>
#include <sys/mman.h>
#include <sys/sysctl.h>

namespace umb {

namespace {
struct Block {
  void* data;
  size_t bytes;
};
constexpr size_t kSmall = 1 << 16; // such blocks come from the heap
std::mutex mutex;
std::array<Block, 16> kept; // the oldest first
size_t count = 0, inUse = 0, peak = 0;

void* remove(size_t i) {
  void* const data = kept[i].data;
  std::copy(kept.begin() + i + 1, kept.begin() + count--, kept.begin() + i);
  return data;
}
} // namespace

void countMemory(size_t bytes) noexcept {
  const std::lock_guard lock(mutex);
  inUse += bytes;
  peak = std::max(peak, inUse);
}

Memory reserveMemory(size_t bytes) {
  if (bytes < kSmall) {
    void* const p = std::malloc(bytes);
    if (!p) throw std::bad_alloc();
    return {static_cast<std::byte*>(p), false};
  }
  {
    const std::lock_guard lock(mutex);
    for (size_t i = count; i-- > 0;)
      if (kept[i].bytes == bytes) return {static_cast<std::byte*>(remove(i)), false};
  }
  void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) throw std::bad_alloc();
  return {static_cast<std::byte*>(p), true};
}

void giveReserved(void* data, size_t bytes, size_t counted) noexcept {
  if (bytes < kSmall) std::free(data);
  const std::lock_guard lock(mutex);
  inUse -= counted;
  if (bytes < kSmall) return;
  if (count == kept.size()) {
    const size_t oldest = kept[0].bytes;
    ::munmap(remove(0), oldest);
  }
  kept[count++] = {data, bytes};
}

Memory takeMemory(size_t bytes) {
  const Memory memory = reserveMemory(bytes);
  countMemory(bytes);
  return memory;
}

void giveMemory(void* data, size_t bytes) noexcept { giveReserved(data, bytes, bytes); }

namespace {
std::atomic<size_t> chosenLimit = 0;
}
void setMemoryLimit(size_t bytes) { chosenLimit = bytes; }

size_t memoryLimit() {
  if (const size_t chosen = chosenLimit.load(std::memory_order_relaxed)) return chosen;
  static const size_t limit = [] {
    uint64_t installed = 0;
    size_t size = sizeof installed;
    if (::sysctlbyname("hw.memsize", &installed, &size, nullptr, 0) != 0) installed = uint64_t{8} << 30;
    return static_cast<size_t>(installed / 4 * 3);
  }();
  return limit;
}

size_t memoryInUse() {
  const std::lock_guard lock(mutex);
  return inUse;
}

size_t memoryPeak(bool reset) {
  const std::lock_guard lock(mutex);
  return std::exchange(peak, reset ? inUse : peak);
}

} // namespace umb
