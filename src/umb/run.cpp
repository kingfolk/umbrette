#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <stdexcept>

#include "umb/codegen.h"

namespace umb {

namespace {

Status scan(const PipelineCode& code, const void* const* columns, uint64_t begin, uint64_t end, void* state) noexcept {
  if (code.filterCount == 0 && !code.text) {
    const Morsel morsel{columns, begin, end};
    return code.fn(&morsel, state);
  }
  SelectionBuffer selection;
  const std::span filters(code.filters.data(), code.filterCount);
  for (; begin < end; begin += kVectorRows) {
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(kVectorRows, end - begin));
    const uint32_t selected = selectRows(columns, begin, n, filters, code.text, selection);
    if (selected == 0) continue;
    const Morsel morsel{columns, 0, selected, selection.data(), begin};
    if (const Status s = code.fn(&morsel, state); s != Status::Ok) return s;
  }
  return Status::Ok;
}

/// A zeroed state per worker. No two of them share a cache line.
class LocalStates {
public:
  LocalStates(size_t stateBytes, unsigned workers)
      : lines_((stateBytes + sizeof(Line) - 1) / sizeof(Line)), memory_(std::make_unique<Line[]>(lines_ * workers)) {}
  std::byte* operator[](unsigned worker) const { return memory_[worker * lines_].bytes; }

private:
  struct alignas(kCacheLine) Line {
    std::byte bytes[kCacheLine];
  };
  size_t lines_;
  std::unique_ptr<Line[]> memory_;
};

/// Adds a worker's state to the result and returns whether every sum fits. This needs no description of
/// the state, because apart from its access to hash tables there are only 64-bit sums in it.
bool addState(std::byte* to, const std::byte* from, size_t bytes) {
  uint64_t carry = 0;
  for (size_t at = 0; at < bytes; at += sizeof(uint64_t)) {
    uint64_t a, b;
    std::memcpy(&a, to + at, sizeof a);
    std::memcpy(&b, from + at, sizeof b);
    a += b;
    carry |= a < b;
    std::memcpy(to + at, &a, sizeof a);
  }
  return !carry;
}

} // namespace

Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, void* state, size_t stateBytes,
                   WorkerPool& pool) {
  const auto tables = std::span(code.tables).first(code.tableCount);
  const auto table = [&](const ir::Table& t) -> HashTableBase& {
    return *reinterpret_cast<HashTableBase*>(static_cast<std::byte*>(state) + t.stateOffset);
  };
  const LocalStates locals(stateBytes, pool.size());
  const auto access = [&](unsigned worker, const ir::Table& t) -> HashTableAccess& {
    return *reinterpret_cast<HashTableAccess*>(locals[worker] + t.stateOffset);
  };
  const auto denseAccess = [&](std::byte* s, const ir::Table& t) -> DenseAccess& {
    return *reinterpret_cast<DenseAccess*>(s + t.stateOffset);
  };
  for (const ir::Table& t : tables) {
    if (t.dense) {
      const DenseAccess& shared = denseAccess(static_cast<std::byte*>(state), t);
      if (!shared.entries) throw std::logic_error("a dense table has to be reserved before it is used");
      for (unsigned worker = 0; worker < pool.size(); ++worker) denseAccess(locals[worker], t) = shared;
      continue;
    }
    if (t.entryBytes) table(t).reserve(rows, t.entryBytes, pool.size());
    else if (!table(t).access.directory) throw std::logic_error("lookup in a hash table that is not built yet");
    for (unsigned worker = 0; worker < pool.size(); ++worker) {
      access(worker, t) = table(t).access;
      if (t.entryBytes) access(worker, t).cursor = table(t).runs[worker].begin;
    }
  }

  constexpr uint64_t kGrain = 8 * kVectorRows;
  std::atomic<bool> overflow = false;
  pool.parallelFor(rows, kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) {
    if (overflow.load(std::memory_order_relaxed)) return;
    if (scan(code, columns, begin, end, locals[worker]) != Status::Ok) overflow.store(true, std::memory_order_relaxed);
    for (const ir::Table& t : tables)
      if (t.entryBytes && !t.dense) table(t).publish(worker, access(worker, t).cursor);
  });
  if (overflow.load(std::memory_order_relaxed)) return Status::Overflow;

  bool fits = true;
  for (unsigned worker = 0; worker < pool.size(); ++worker) {
    for (const ir::Table& t : tables) {
      if (t.dense) denseAccess(locals[worker], t) = {};
      else access(worker, t) = {};
    }
    fits &= addState(static_cast<std::byte*>(state), locals[worker], stateBytes);
  }
  if (!fits) return Status::Overflow;
  for (const ir::Table& t : tables)
    if (t.entryBytes && !t.dense) table(t).build(pool);
  return Status::Ok;
}

} // namespace umb
