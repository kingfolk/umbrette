#pragma once
// A table with an entry for every key up to the largest one, found without a search.
//
// The keys of TPC-H are numbers without large gaps, so this suits most of its joins, and any GROUP BY such a
// key. All entries start as zero, and what is zero tells a query that a key has no partner or a group no row.
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include "umb/worker_pool.h"

namespace umb {

/// What generated code knows about the table. It relies on the member order.
struct DenseAccess {
  std::byte* entries = nullptr;
  uint64_t count = 0;
};

class DenseTableBase {
public:
  constexpr DenseTableBase() = default;
  DenseTableBase(const DenseTableBase&) = delete;
  DenseTableBase& operator=(const DenseTableBase&) = delete;
  constexpr ~DenseTableBase() {
    if (access.entries) free();
  }

  /// Makes zeroed entries. Can be called only once.
  void reserve(uint64_t count, uint32_t entryBytes, WorkerPool& pool);
  /// Gives the memory back. The table cannot be used after that.
  void release() noexcept {
    if (access.entries) free();
    access = {};
  }

  // Public like all data of a state, whose layout has to be standard.
  DenseAccess access;
  uint64_t bytes = 0;
  /// No sum in an entry is larger. Pipelines rely on it and raise it; C++ code that writes larger values has to, too.
  uint64_t sumBound = 0;

private:
  void free() noexcept;
};

template <class Entry>
class DenseTable : public DenseTableBase {
  static_assert(std::is_trivially_copyable_v<Entry> && std::is_standard_layout_v<Entry>);

public:
  /// Makes zeroed entries for the keys 0 to `largest`. Can be called only once.
  void reserve(uint64_t largest, WorkerPool& pool = WorkerPool::serial()) {
    DenseTableBase::reserve(largest + 1, sizeof(Entry), pool);
  }
  std::span<Entry> entries() const { return {reinterpret_cast<Entry*>(access.entries), access.count}; }
  Entry& operator[](uint64_t key) const { return entries()[key]; }
};

} // namespace umb
