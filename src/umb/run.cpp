#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include "umb/codegen.h"
#include "umb/memory.h"

namespace umb {

namespace {
/// into = f(into, from) for each value of these aggregates.
template <class N, class F>
void combine(std::byte* into, const std::byte* from, const Cells& cells, F&& f) {
  for (uint32_t i = 0; i < cells.count; ++i, into += cells.stride, from += cells.stride)
    for (uint32_t at = 0; at < cells.bytes; at += sizeof(N)) {
      N a, b;
      std::memcpy(&a, into + at, sizeof a);
      std::memcpy(&b, from + at, sizeof b);
      a = f(a, b);
      std::memcpy(into + at, &a, sizeof a);
    }
}
} // namespace

bool addUpWrapping(std::byte* into, const std::byte* from, const Cells& cells) noexcept {
  combine<uint64_t>(into, from, cells, [](uint64_t a, uint64_t b) { return a + b; });
  return true;
}
bool addUpWide(std::byte* into, const std::byte* from, const Cells& cells) noexcept {
  combine<unsigned __int128>(into, from, cells, [](unsigned __int128 a, unsigned __int128 b) { return a + b; });
  return true;
}
bool addUpFloats(std::byte* into, const std::byte* from, const Cells& cells) noexcept {
  combine<double>(into, from, cells, [](double a, double b) { return a + b; });
  return true;
}
bool takeMaximum(std::byte* into, const std::byte* from, const Cells& cells) noexcept {
  combine<uint64_t>(into, from, cells, [](uint64_t a, uint64_t b) { return std::max(a, b); });
  return true;
}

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

/// The filters of a pipeline in one execution.
class Filters {
public:
  Filters(const PipelineCode& code, const std::byte* state) : all_(code.filters.data()), count_(code.filterCount) {
    for (const Guard& g : code.guards) {
      uint64_t v;
      std::memcpy(&v, state + g.at, sizeof v);
      none_ |= v < g.lo || v > g.hi;
    }
    if (!code.bounds.size()) return;
    std::ranges::copy(std::span(all_, count_), own_.begin());
    all_ = own_.data();
    for (const BoundFilter& b : code.bounds) {
      uint32_t lo, hi;
      if (!b.resolve(state, lo, hi)) none_ = true;
      if (none_) return;
      const auto same = std::ranges::find(own_.begin(), own_.begin() + count_, b.column, &ColumnFilter::column);
      if (same == own_.begin() + count_) {
        own_[count_++] = {b.column, b.bytes, lo, hi - lo};
        continue;
      }
      lo = std::max(lo, same->lo), hi = std::min(hi, same->lo + same->span);
      if (lo > hi) none_ = true;
      else same->lo = lo, same->span = hi - lo;
    }
  }
  Filters(const Filters&) = delete;
  std::span<const ColumnFilter> all() const { return {all_, count_}; }
  /// No row passes.
  bool none() const { return none_; }

private:
  const ColumnFilter* all_;
  uint32_t count_;
  bool none_ = false;
  std::array<ColumnFilter, PipelineCode::kMaxFilters> own_; // if some of them depend on the state
};

/// Also makes columns with the results of text tests, a vector at a time.
Status scanTexts(const PipelineCode& code, std::span<const ColumnFilter> filters, const void* const* columns, uint64_t begin, uint64_t end, std::byte* frame, void* const* own,
                 const std::byte* state) noexcept {
  std::array<const void*, PipelineCode::kMaxColumns> all;
  for (size_t i = 0; i < code.columnCount; ++i) all[i] = code.columns[i / 64] >> i % 64 & 1 ? columns[i] : nullptr;
  const auto results = std::make_unique_for_overwrite<uint8_t[]>(code.texts.size() * kVectorRows);
  const bool selects = !filters.empty() || std::ranges::any_of(code.texts, [](const TextFilter& t) { return t.into == TextFilter::kSelect; });
  alignas(kCacheLine) SelectionBuffer selection;
  for (; begin < end; begin += kVectorRows) {
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(kVectorRows, end - begin));
    Morsel morsel{.columns = all.data(), .begin = begin, .end = begin + n, .own = own, .state = state};
    if (selects) {
      const uint32_t selected = selectRows(columns, begin, n, filters, code.texts, selection);
      if (selected == 0) continue;
      morsel = {all.data(), 0, selected, selection.data(), begin, own, state};
    }
    for (size_t i = 0; i < code.texts.size(); ++i) {
      if (code.texts[i].into == TextFilter::kSelect) continue;
      uint8_t* const out = results.get() + i * kVectorRows;
      testRows(columns, begin, n, code.texts[i], out);
      all[code.texts[i].into] = reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(out) - begin); // the code adds the number of the row
    }
    if (const Status s = code.fn(&morsel, frame); s != Status::Ok) return s;
  }
  return Status::Ok;
}

Status scan(const PipelineCode& code, std::span<const ColumnFilter> filters, const void* const* columns, uint64_t begin, uint64_t end, std::byte* frame,
            void* const* own, const std::byte* state) noexcept {
  if (code.columnCount) return scanTexts(code, filters, columns, begin, end, frame, own, state);
  if (filters.empty() && code.texts.empty()) {
    const Morsel morsel{.columns = columns, .begin = begin, .end = end, .own = own, .state = state};
    return code.fn(&morsel, frame);
  }
  alignas(kCacheLine) SelectionBuffer selection; // else Q6 takes up to 2% longer, depending on where the stack is
  for (; begin < end; begin += kVectorRows) {
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(kVectorRows, end - begin));
    const uint32_t selected = selectRows(columns, begin, n, filters, code.texts, selection);
    if (selected == 0) continue;
    const Morsel morsel{columns, 0, selected, selection.data(), begin, own, state};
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
      for (const ir::Merge& m : code_.merges)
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
    for (const ir::Merge& m : code_.merges)
      if (m.kind->initialize) m.kind->initialize(frame + m.frameOffset, m.cells);
    bind(frame);
    return frame;
  }

  /// Merges the aggregates of all frames into those of the state and returns whether every result fits.
  bool mergeInto(std::byte* state) {
    bool fits = true;
    forEachActive([&](const std::byte* frame) {
      for (const ir::Merge& m : code_.merges) fits &= m.kind->merge(state + m.stateOffset, frame + m.frameOffset, m.cells);
    });
    return fits;
  }

private:
  struct alignas(kCacheLine) Line {
    std::byte bytes[kCacheLine];
  };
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

/// One pipeline at work. Its steps have to come in this order, and after one that returns Overflow there is no next.
/// What it has allocated goes with it, however far it got.
class PipelineRun {
public:
  /// Setup: makes room in the tables that the pipeline fills and checks those that it uses.
  PipelineRun(const PipelineCode& code, uint64_t rows, std::byte* state, WorkerPool& pool)
      : code_(code), state_(state), pool_(pool), frames_(code, pool.size()) {
    for (const ir::Table& t : code_.tables) {
      if (t.rows) {
        rowStore(t).open(t.entryBytes, t.keys, pool.size(), t.parted, code_.rowMerges);
        continue;
      }
      if (sumBound(t) > t.room) throw std::logic_error("sums in a table may be larger than the pipeline was compiled for");
      if (t.dense) {
        if (!denseTable(t).access.entries) throw std::logic_error("a dense table has to be reserved before it is used");
      } else if (t.entryBytes) {
        hashTable(t).reserve(rows, t.entryBytes, pool.size());
      } else if (!hashTable(t).access.directory) {
        throw std::logic_error("lookup in a hash table that is not built yet");
      }
    }
    for (const ir::OwnSum& sum : code.ownSums) owned_.emplace_back(sum, reinterpret_cast<const DenseTableBase*>(state + sum.stateOffset)->access, pool.size());
    arrays_.resize(owned_.size() * pool.size());
  }

  /// All workers run the generated code.
  Status work(const void* const* columns, uint64_t rows) {
    for (const ir::Table& t : code_.tables)
      if (!t.rows) sumBound(t) = ir::addSaturating(sumBound(t), t.added); // from here on, entries change
    const Filters filters(code_, state_);
    if (filters.none()) return Status::Ok;
    constexpr uint64_t kGrain = 8 * kVectorRows;
    std::atomic<Status> result = Status::Ok;
    pool_.parallelFor(rows, kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) {
      if (result.load(std::memory_order_relaxed) != Status::Ok) return;
      void** const own = arrays_.data() + worker * owned_.size();
      std::ranges::transform(owned_, own, [&](OwnArrays& arrays) { return arrays.of(worker); });
      std::byte* const frame = frames_.of(worker, [&](std::byte* f) { bind(worker, f); });
      if (const Status s = scan(code_, filters.all(), columns, begin, end, frame, own, state_); s != Status::Ok) result.store(s, std::memory_order_relaxed);
      for (const ir::Table& t : code_.tables)
        if (t.rows) rowStore(t).publish(rowAccess(frame, t));
        else if (fills(t)) hashTable(t).publish(worker, access(frame, t).cursor);
    });
    return result.load(std::memory_order_relaxed);
  }

  /// Adds what each worker has to the state.
  Status merge() {
    bool fits = frames_.mergeInto(state_);
    for (const OwnArrays& arrays : owned_) fits &= arrays.addUp(pool_);
    return fits ? Status::Ok : Status::Overflow;
  }

  /// Makes the filled tables ready for lookups.
  Status finalize() {
    for (const ir::Table& t : code_.tables) {
      if (fills(t)) hashTable(t).build(pool_);
      if (!t.rows) continue;
      if (const Status s = rowStore(t).finish(pool_); s != Status::Ok) return s;
    }
    return Status::Ok;
  }

private:
  HashTableBase& hashTable(const ir::Table& t) const { return *reinterpret_cast<HashTableBase*>(state_ + t.stateOffset); }
  DenseTableBase& denseTable(const ir::Table& t) const { return *reinterpret_cast<DenseTableBase*>(state_ + t.stateOffset); }
  uint64_t& sumBound(const ir::Table& t) const { return t.dense ? denseTable(t).sumBound : hashTable(t).sumBound; }
  static bool fills(const ir::Table& t) { return t.entryBytes && !t.dense && !t.rows; }
  RowStore& rowStore(const ir::Table& t) const { return *reinterpret_cast<RowStore*>(state_ + t.stateOffset); }
  static RowAccess& rowAccess(std::byte* frame, const ir::Table& t) { return *reinterpret_cast<RowAccess*>(frame + t.frameOffset); }
  static HashTableAccess& access(std::byte* frame, const ir::Table& t) { return *reinterpret_cast<HashTableAccess*>(frame + t.frameOffset); }
  void bind(unsigned worker, std::byte* frame) const {
    for (const ir::Table& t : code_.tables) {
      if (t.rows) {
        rowAccess(frame, t) = rowStore(t).accessOf(worker);
        continue;
      }
      if (t.dense) {
        *reinterpret_cast<DenseAccess*>(frame + t.frameOffset) = denseTable(t).access;
        continue;
      }
      access(frame, t) = hashTable(t).access;
      if (fills(t)) access(frame, t).cursor = hashTable(t).runs[worker].begin;
    }
  }

  const PipelineCode& code_;
  std::byte* const state_;
  WorkerPool& pool_;
  Frames frames_;
  std::deque<OwnArrays> owned_;
  std::vector<void*> arrays_; // for each worker those of `owned_`
};

} // namespace

Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, std::byte* state, WorkerPool& pool) {
  PipelineRun run(code, rows, state, pool);
  if (const Status s = run.work(columns, rows); s != Status::Ok) return s;
  if (const Status s = run.merge(); s != Status::Ok) return s;
  return run.finalize();
}

} // namespace umb
