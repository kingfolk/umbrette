#pragma once
// Rows that a pipeline leaves for others: results, intermediate results and the groups of an aggregation.
//
// Each worker appends to chunks of its own. How many rows come is not known before, because a join can pass on several
// matches for a row. So the generated code compares the cursor with the end of the chunk, and calls `grow` if there is
// no room; that is the only call it ever makes.
//
// Groups: a worker finds its own ones through a directory, as in a hash table. When that gets larger than the cache
// likes, it starts over with an empty one. So there can be several rows for a group, and `finish` merges them: it
// divides the rows by their hash, and then one worker looks at each part.
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "umb/abi.h"
#include "umb/aggregate.h"
#include "umb/memory.h"
#include "umb/worker_pool.h"

namespace umb {

class RowStore;

/// What generated code knows about a row store. It relies on the member order.
struct RowAccess {
  std::byte* cursor;   // where the worker's next row goes
  std::byte* limit;    // end of the chunk
  uint64_t* directory; // of groups: the address of the first one of a chain
  uint64_t shift;      // slot = hash >> shift
  RowStore* store;
  uint64_t worker;
};

/// Rows of groups begin with this link, and then come the keys.
inline constexpr uint32_t kGroupKeysAt = sizeof(uint64_t);

/// Aggregates of a row that are merged if the group has several rows.
struct RowMerge {
  uint32_t offset, bytes;
  const Aggregation* kind;
};

/// Addresses of rows, which another pipeline can scan as if they were a column.
class RowList {
public:
  RowList() = default;
  explicit RowList(uint64_t rows);
  RowList(RowList&& o) noexcept : data_(std::exchange(o.data_, nullptr)), size_(std::exchange(o.size_, 0)), capacity_(std::exchange(o.capacity_, 0)) {}
  RowList& operator=(RowList&& o) noexcept {
    std::swap(data_, o.data_), std::swap(size_, o.size_), std::swap(capacity_, o.capacity_);
    return *this;
  }
  ~RowList();
  const std::byte** data() { return data_; }
  const std::byte* const* data() const { return data_; }
  uint64_t size() const { return size_; }
  void shrink(uint64_t rows) { size_ = rows; }

private:
  const std::byte** data_ = nullptr;
  uint64_t size_ = 0, capacity_ = 0;
};

class RowStore {
public:
  static constexpr uint64_t kHashFactor = 0x9e3779b97f4a7c15;
  static constexpr uint32_t kHashTurn = 32; // the hash of several keys: turn it by this, flip it with the next key and multiply

  RowStore() = default;
  RowStore(const RowStore&) = delete;
  ~RowStore() { release(); }

  /// A store can be filled by one pipeline only. `keys` is how many a group has, or 0 if the rows are no groups.
  void open(uint32_t rowBytes, uint32_t keys, unsigned workers);
  RowAccess accessOf(unsigned worker);
  /// Takes note of how far the worker got.
  void publish(const RowAccess& access) { workers_[access.worker].cursor = access.cursor; }
  /// Makes room for at least one more row, or returns false if the query takes too much memory.
  bool grow(RowAccess& access) noexcept;

  /// Ends the filling. Returns Overflow if a merged aggregate does not fit.
  Status finish(std::span<const RowMerge> merges, WorkerPool& pool);
  /// All rows, one for each group. Those of one worker have the order in which they came.
  const RowList& rows() const { return rows_; }
  void release() noexcept;
  bool isOpen() const { return !workers_.empty(); }

private:
  static constexpr uint32_t kFirstChunk = 1 << 15, kLastChunk = 1 << 22;
  static constexpr uint32_t kFirstSlotBits = 10, kLastSlotBits = 16;
  struct Chunk {
    std::byte *begin, *end; // of the rows
    size_t bytes;           // of the memory
  };
  struct alignas(kCacheLine) Worker {
    std::vector<Chunk> chunks; // `end` of the last one is not up to date
    std::byte* cursor = nullptr;
    uint64_t* directory = nullptr;
    uint32_t slotBits = 0;
    uint64_t grouped = 0; // rows that the directory leads to, without those of the last chunk
    bool restarted = false;
  };
  uint64_t hashOf(const std::byte* row) const;
  Status mergeGroups(std::span<const RowMerge> merges, WorkerPool& pool);

  uint32_t rowBytes_ = 0, keys_ = 0;
  std::vector<Worker> workers_;
  RowList rows_;
};

/// For generated code.
bool growRows(RowAccess* access) noexcept;

} // namespace umb
