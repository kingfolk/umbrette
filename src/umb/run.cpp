#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include "umb/codegen.h"
#include "umb/memory.h"

namespace umb {

namespace {

Status scan(const PipelineCode& code, const void* const* columns, uint64_t begin, uint64_t end, void* state,
            void* const* own) noexcept {
  if (code.filterCount == 0 && !code.text) {
    const Morsel morsel{.columns = columns, .begin = begin, .end = end, .own = own};
    return code.fn(&morsel, state);
  }
  SelectionBuffer selection;
  const std::span filters(code.filters.data(), code.filterCount);
  for (; begin < end; begin += kVectorRows) {
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(kVectorRows, end - begin));
    const uint32_t selected = selectRows(columns, begin, n, filters, code.text, selection);
    if (selected == 0) continue;
    const Morsel morsel{columns, 0, selected, selection.data(), begin, own};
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

/// The arrays of all workers for one OwnSum.
class OwnArrays {
public:
  OwnArrays(const ir::OwnSum& sum, const DenseAccess& table, unsigned workers)
      : sum_(sum), table_(table), arrayBytes_((table.count * sum.bytes / kPage + 1) * kPage), filled_(workers),
        memory_(takeMemory(arrayBytes_ * workers)) {}
  OwnArrays(const OwnArrays&) = delete;
  ~OwnArrays() { giveMemory(memory_.data, arrayBytes_ * filled_.size()); }

  /// A worker clears its array when it gets its first rows, so one that comes too late costs nothing.
  std::byte* of(unsigned worker) {
    std::byte* const array = at(worker);
    if (!std::exchange(filled_[worker].yes, true) && !memory_.zeroed) std::memset(array, 0, arrayBytes_);
    return array;
  }

  /// Adds the arrays to the entries and returns whether every sum fits.
  bool addUp(WorkerPool& pool) const {
    std::atomic<bool> fits = true;
    constexpr uint64_t kEntries = 1 << 11; // stay in the first cache until all workers are added
    pool.parallelFor(table_.count, kEntries, [&](unsigned, uint64_t begin, uint64_t end) {
      for (; begin < end; begin += kEntries)
        for (unsigned worker = 0; worker < filled_.size(); ++worker) {
          if (!filled_[worker].yes) continue;
          const uint64_t last = std::min(begin + kEntries, end);
          if (!(sum_.bytes == 1 ? add<uint8_t>(at(worker), begin, last) : add<uint64_t>(at(worker), begin, last)))
            fits.store(false, std::memory_order_relaxed);
        }
    });
    return fits.load(std::memory_order_relaxed);
  }

private:
  static constexpr size_t kPage = 1 << 14;
  struct alignas(kCacheLine) Filled {
    bool yes = false;
  };
  std::byte* at(unsigned worker) const { return memory_.data + arrayBytes_ * worker; }
  template <class N>
  bool add(const std::byte* array, uint64_t begin, uint64_t end) const {
    uint64_t carry = 0;
    for (; begin < end; ++begin) {
      auto& to = *reinterpret_cast<uint64_t*>(table_.entries + begin * sum_.entryBytes + sum_.field);
      const uint64_t from = reinterpret_cast<const N*>(array)[begin];
      to += from;
      carry |= to < from;
    }
    return !carry;
  }

  const ir::OwnSum sum_;
  const DenseAccess table_;
  const size_t arrayBytes_; // of one worker
  std::vector<Filled> filled_;
  const Memory memory_;
};

} // namespace

Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, void* state, size_t stateBytes,
                   WorkerPool& pool) {
  const auto tables = std::span(code.tables).first(code.tableCount);
  const auto table = [&](const ir::Table& t) -> HashTableBase& {
    return *reinterpret_cast<HashTableBase*>(static_cast<std::byte*>(state) + t.stateOffset);
  };
  const auto sumBound = [&](const ir::Table& t) -> uint64_t& {
    return t.dense ? reinterpret_cast<DenseTableBase*>(static_cast<std::byte*>(state) + t.stateOffset)->sumBound : table(t).sumBound;
  };
  const LocalStates locals(stateBytes, pool.size());
  const auto access = [&](unsigned worker, const ir::Table& t) -> HashTableAccess& {
    return *reinterpret_cast<HashTableAccess*>(locals[worker] + t.stateOffset);
  };
  const auto denseAccess = [&](std::byte* s, const ir::Table& t) -> DenseAccess& {
    return *reinterpret_cast<DenseAccess*>(s + t.stateOffset);
  };
  for (const ir::Table& t : tables) {
    if (sumBound(t) > t.room) throw std::logic_error("sums in a table may be larger than the pipeline was compiled for");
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

  std::array<std::optional<OwnArrays>, PipelineCode::kMaxOwnSums> owned;
  const auto ownSums = std::span(owned).first(code.ownSumCount);
  for (size_t i = 0; i < ownSums.size(); ++i) {
    const ir::OwnSum& sum = code.ownSums[i];
    ownSums[i].emplace(sum, *reinterpret_cast<const DenseAccess*>(static_cast<std::byte*>(state) + sum.stateOffset), pool.size());
  }

  for (const ir::Table& t : tables) sumBound(t) = ir::addSaturating(sumBound(t), t.added); // from here on, entries change
  constexpr uint64_t kGrain = 8 * kVectorRows;
  std::atomic<bool> overflow = false;
  pool.parallelFor(rows, kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) {
    if (overflow.load(std::memory_order_relaxed)) return;
    std::array<void*, PipelineCode::kMaxOwnSums> own;
    std::ranges::transform(ownSums, own.begin(), [&](auto& arrays) { return arrays->of(worker); });
    if (scan(code, columns, begin, end, locals[worker], own.data()) != Status::Ok) overflow.store(true, std::memory_order_relaxed);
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
  for (const auto& arrays : ownSums) fits &= arrays->addUp(pool);
  if (!fits) return Status::Overflow;
  for (const ir::Table& t : tables)
    if (t.entryBytes && !t.dense) table(t).build(pool);
  return Status::Ok;
}

} // namespace umb
