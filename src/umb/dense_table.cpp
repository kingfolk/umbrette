#include "umb/dense_table.h"

#include <cstring>
#include <stdexcept>

#include "umb/memory.h"

namespace umb {

void DenseTableBase::reserve(uint64_t count, uint32_t entryBytes, WorkerPool& pool) {
  if (access.entries) throw std::logic_error("a dense table can be reserved only once");
  constexpr uint64_t kPage = 1 << 14;
  bytes = (count * entryBytes / kPage + 1) * kPage;
  const Memory memory = takeMemory(bytes);
  access = {memory.data, count};
  if (memory.zeroed) return;
  pool.parallelFor(bytes, 64 * kPage, [&](unsigned, uint64_t begin, uint64_t end) { std::memset(memory.data + begin, 0, end - begin); });
}

void DenseTableBase::free() noexcept { giveMemory(access.entries, bytes); }

} // namespace umb
