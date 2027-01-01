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
/// How many bytes were taken and not given back yet.
size_t memoryInUse();
/// How many bytes intermediate results may take before a query gives up: most of what the machine has.
size_t memoryLimit();

} // namespace umb
