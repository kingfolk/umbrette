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

bool addUp(std::byte* into, const std::byte* from, const Cells& cells) noexcept {
  uint64_t carry = 0;
  for (uint32_t i = 0; i < cells.count; ++i, into += cells.stride, from += cells.stride) {
    for (uint32_t at = 0; at < cells.bytes; at += sizeof(uint64_t)) {
      uint64_t a, b;
      std::memcpy(&a, into + at, sizeof a);
      std::memcpy(&b, from + at, sizeof b);
      a += b;
      carry |= a < b;
      std::memcpy(into + at, &a, sizeof a);
    }
  }
  return !carry;
}

namespace {

Status scan(const PipelineCode& code, const void* const* columns, uint64_t begin, uint64_t end, std::byte* frame,
            void* const* own) noexcept {
  if (code.filterCount == 0 && !code.text) {
    const Morsel morsel{.columns = columns, .begin = begin, .end = end, .own = own};
    return code.fn(&morsel, frame);
  }
  alignas(kCacheLine) SelectionBuffer selection; // else Q6 takes up to 2% longer, depending on where the stack is
  const std::span filters(code.filters.data(), code.filterCount);
  for (; begin < end; begin += kVectorRows) {
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(kVectorRows, end - begin));
    const uint32_t selected = selectRows(columns, begin, n, filters, code.text, selection);
    if (selected == 0) continue;
    const Morsel morsel{columns, 0, selected, selection.data(), begin, own};
    if (const Status s = code.fn(&morsel, frame); s != Status::Ok) return s;
  }
  return Status::Ok;
}

/// A frame for each worker that gets rows. No two of them share a cache line.
class Frames {
public:
  Frames(const PipelineCode& code, unsigned workers)
      : code_(code), workers_(workers), lines_(code.frameBytes / sizeof(Line) + 1),
        memory_(std::make_unique_for_overwrite<Line[]>(lines_ * workers)) {
    for (unsigned worker = 0; worker < workers; ++worker) active(worker) = false;
  }
  Frames(const Frames&) = delete;
  ~Frames() {
    forEachActive([&](std::byte* frame) {
      for (const ir::Merge& m : merges())
        if (m.kind->destroy) m.kind->destroy(frame + m.frameOffset, m.cells);
    });
  }

  /// A worker makes its frame when it gets its first rows, so one that comes too late costs nothing. `bind(frame)`
  /// adds the accesses to tables.
  template <class F>
  std::byte* of(unsigned worker, F&& bind) {
    std::byte* const frame = at(worker);
    if (std::exchange(active(worker), true)) return frame;
    std::memset(frame, 0, code_.frameBytes);
    for (const ir::Merge& m : merges())
      if (m.kind->initialize) m.kind->initialize(frame + m.frameOffset, m.cells);
    bind(frame);
    return frame;
  }

  /// Merges the aggregates of all frames into those of the state and returns whether every result fits.
  bool mergeInto(std::byte* state) {
    bool fits = true;
    forEachActive([&](const std::byte* frame) {
      for (const ir::Merge& m : merges()) fits &= m.kind->merge(state + m.stateOffset, frame + m.frameOffset, m.cells);
    });
    return fits;
  }

private:
  struct alignas(kCacheLine) Line {
    std::byte bytes[kCacheLine];
  };
  std::span<const ir::Merge> merges() const { return std::span(code_.merges).first(code_.mergeCount); }
  std::byte* at(unsigned worker) { return memory_[worker * lines_].bytes; }
  /// Kept in the last byte behind the frame, because nobody else writes to its cache line.
  bool& active(unsigned worker) { return reinterpret_cast<bool&>(at(worker)[lines_ * sizeof(Line) - 1]); }
  template <class F>
  void forEachActive(F&& f) {
    for (unsigned worker = 0; worker < workers_; ++worker)
      if (active(worker)) f(at(worker));
  }

  const PipelineCode& code_;
  const unsigned workers_;
  const size_t lines_; // of one frame
  const std::unique_ptr<Line[]> memory_;
};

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

Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, std::byte* state, WorkerPool& pool) {
  const auto tables = std::span(code.tables).first(code.tableCount);
  const auto hashTable = [&](const ir::Table& t) -> HashTableBase& { return *reinterpret_cast<HashTableBase*>(state + t.stateOffset); };
  const auto denseTable = [&](const ir::Table& t) -> DenseTableBase& { return *reinterpret_cast<DenseTableBase*>(state + t.stateOffset); };
  const auto sumBound = [&](const ir::Table& t) -> uint64_t& { return t.dense ? denseTable(t).sumBound : hashTable(t).sumBound; };
  const auto fills = [](const ir::Table& t) { return t.entryBytes && !t.dense; };
  const auto access = [](std::byte* frame, const ir::Table& t) -> HashTableAccess& {
    return *reinterpret_cast<HashTableAccess*>(frame + t.frameOffset);
  };
  for (const ir::Table& t : tables) {
    if (sumBound(t) > t.room) throw std::logic_error("sums in a table may be larger than the pipeline was compiled for");
    if (t.dense) {
      if (!denseTable(t).access.entries) throw std::logic_error("a dense table has to be reserved before it is used");
    } else if (t.entryBytes) {
      hashTable(t).reserve(rows, t.entryBytes, pool.size());
    } else if (!hashTable(t).access.directory) {
      throw std::logic_error("lookup in a hash table that is not built yet");
    }
  }
  Frames frames(code, pool.size());
  const auto bind = [&](unsigned worker, std::byte* frame) {
    for (const ir::Table& t : tables) {
      if (t.dense) {
        *reinterpret_cast<DenseAccess*>(frame + t.frameOffset) = denseTable(t).access;
        continue;
      }
      access(frame, t) = hashTable(t).access;
      if (fills(t)) access(frame, t).cursor = hashTable(t).runs[worker].begin;
    }
  };

  std::array<std::optional<OwnArrays>, PipelineCode::kMaxOwnSums> owned;
  const auto ownSums = std::span(owned).first(code.ownSumCount);
  for (size_t i = 0; i < ownSums.size(); ++i) {
    const ir::OwnSum& sum = code.ownSums[i];
    ownSums[i].emplace(sum, reinterpret_cast<const DenseTableBase*>(state + sum.stateOffset)->access, pool.size());
  }

  for (const ir::Table& t : tables) sumBound(t) = ir::addSaturating(sumBound(t), t.added); // from here on, entries change
  constexpr uint64_t kGrain = 8 * kVectorRows;
  std::atomic<bool> overflow = false;
  pool.parallelFor(rows, kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) {
    if (overflow.load(std::memory_order_relaxed)) return;
    std::array<void*, PipelineCode::kMaxOwnSums> own;
    std::ranges::transform(ownSums, own.begin(), [&](auto& arrays) { return arrays->of(worker); });
    std::byte* const frame = frames.of(worker, [&](std::byte* f) { bind(worker, f); });
    if (scan(code, columns, begin, end, frame, own.data()) != Status::Ok) overflow.store(true, std::memory_order_relaxed);
    for (const ir::Table& t : tables)
      if (fills(t)) hashTable(t).publish(worker, access(frame, t).cursor);
  });
  if (overflow.load(std::memory_order_relaxed)) return Status::Overflow;

  bool fits = frames.mergeInto(state);
  for (const auto& arrays : ownSums) fits &= arrays->addUp(pool);
  if (!fits) return Status::Overflow;
  for (const ir::Table& t : tables)
    if (fills(t)) hashTable(t).build(pool);
  return Status::Ok;
}

} // namespace umb
