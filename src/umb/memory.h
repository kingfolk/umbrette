#pragma once
// Large blocks of memory for the tables that a query builds.
#include <cstddef>

namespace umb {

struct Memory {
  std::byte* data;
  bool zeroed; // else it has any content
};

/// The first touch of a page is slow, and workers that touch new pages at the same time wait for each other in
/// the kernel. So the blocks that were given back last are kept for the next request of the same size, which
/// usually comes with the next run of the query.
Memory takeMemory(size_t bytes);
void giveMemory(void* data, size_t bytes) noexcept;
/// The same for a block of addresses of which only some will be used. They do not count before `countMemory` says so.
Memory reserveMemory(size_t bytes);
void countMemory(size_t bytes) noexcept;
void giveReserved(void* data, size_t bytes, size_t counted) noexcept;
/// How many bytes were taken and not given back yet, and the most that were at the same time since the last reset.
size_t memoryInUse();
size_t memoryPeak(bool reset = false);
/// How many bytes intermediate results may take before a query gives up: most of what the machine has, if nothing else is set.
size_t memoryLimit();
/// Zero goes back to most of what the machine has. Plans that are compiled already keep the tables they have decided on.
void setMemoryLimit(size_t bytes);

} // namespace umb
