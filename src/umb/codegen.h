#pragma once
// Typed code generation API. Mistakes that would generate wrong code are C++ type errors here:
//   Date, Dec<S>        known while generating code; ordinary C++ values
//   Val<Date>, Pred     known only when the generated code runs; not convertible to bool
//   Ref<L>              a field in runtime memory; can only be accumulated into
//   Place<T>            a T in runtime memory, chosen by the current row, such as its group
#include <algorithm>
#include <array>
#include <concepts>
#include <memory>
#include <type_traits>

#include "umb/abi.h"
#include "umb/hash_table.h"
#include "umb/ir.h"
#include "umb/table.h"
#include "umb/types.h"
#include "umb/vector_filter.h"
#include "umb/worker_pool.h"

namespace umb {

/// Outcome of a runtime comparison. Its only use is Scan::filter.
class Pred {
public:
  explicit Pred(ir::ValueId id) : ids_{id}, count_(1) {}
  Pred(ir::ValueId a, ir::ValueId b) : ids_{a, b}, count_(2) {} // both have to hold
  std::span<const ir::ValueId> ids() const { return std::span(ids_).first(count_); }

private:
  std::array<ir::ValueId, 2> ids_;
  size_t count_;
};

template <class L>
class Val {
public:
  Val(ir::Function* fn, ir::ValueId id) : fn_(fn), id_(id) {}
  ir::Function* function() const { return fn_; }
  ir::ValueId id() const { return id_; }

  friend Pred operator>=(Val a, L b) { return a.in(b.raw, ~0ull); }
  friend Pred operator<=(Val a, L b) { return a.in(0, b.raw); }
  friend Pred operator==(Val a, L b) { return a.in(b.raw, b.raw); }
  friend Pred operator<(Val a, L b) { return b.raw == 0 ? a.never() : a.in(0, b.raw - 1); }
  friend Pred operator>(Val a, L b) { return b.raw == ~0ull ? a.never() : a.in(b.raw + 1, ~0ull); }
  /// SQL BETWEEN: both ends included.
  friend Pred between(Val a, L lo, L hi) { return a.in(lo.raw, hi.raw); }

private:
  Pred in(uint64_t lo, uint64_t hi) const { return Pred(fn_->inRange(id_, {lo, hi})); }
  Pred never() const { return in(1, 0); }
  ir::Function* fn_;
  ir::ValueId id_;
};

/// A string is held as its two words.
template <>
class Val<ShortString> {
public:
  Val(ir::Function* fn, std::array<ir::ValueId, 2> words) : fn_(fn), words_(words) {}
  friend Pred operator==(Val a, ShortString b) {
    const auto [first, second] = b.words();
    return {a.fn_->inRange(a.words_[0], {first, first}), a.fn_->inRange(a.words_[1], {second, second})};
  }

private:
  ir::Function* fn_;
  std::array<ir::ValueId, 2> words_;
};

template <unsigned A, unsigned B>
Val<Dec<A + B>> operator*(Val<Dec<A>> a, Val<Dec<B>> b) {
  return {a.function(), a.function()->mul(a.id(), b.id())};
}

template <unsigned S>
Val<Dec<S>> operator-(Dec<S> a, Val<Dec<S>> b) {
  return {b.function(), b.function()->sub(b.function()->constant(a.raw), b.id())};
}
template <unsigned S>
Val<Dec<S>> operator+(Dec<S> a, Val<Dec<S>> b) {
  return {b.function(), b.function()->add(b.function()->constant(a.raw), b.id())};
}

template <class L>
class Ref {
public:
  Ref(ir::Function* fn, ir::ValueId target, uint32_t offset) : fn_(fn), target_(target), offset_(offset) {}
  void operator+=(Val<L> v) { fn_->sum(target_, offset_, v.id()); }
  void operator++()
    requires std::same_as<L, Count>
  {
    fn_->count(target_, offset_);
  }

private:
  ir::Function* fn_;
  ir::ValueId target_;
  uint32_t offset_;
};

/// Offset of a data member in bytes.
template <class T, class F>
uint32_t offsetOf(F T::*field) {
  static_assert(std::is_standard_layout_v<T>);
  static constexpr T probe{};
  return static_cast<uint32_t>(reinterpret_cast<const char*>(&(probe.*field)) - reinterpret_cast<const char*>(&probe));
}

/// A field of a hash table entry that keeps a logical value in a narrower type.
template <class L, class T>
struct Stored {
  T raw;
  L value() const { return {raw}; }
};

template <class T>
class Place {
public:
  Place(ir::Function* fn, ir::ValueId address) : fn_(fn), address_(address) {}
  template <class L, class N>
  void set(Stored<L, N> T::*field, Val<L> v) const {
    fn_->store(address_, offsetOf(field), sizeof(N), v.id());
  }
  template <class L>
  Ref<L> operator[](L T::*field) const {
    static_assert(sizeof(L) == sizeof(uint64_t));
    return {fn_, address_, offsetOf(field)};
  }
  ir::ValueId address() const { return address_; }

private:
  ir::Function* fn_;
  ir::ValueId address_;
};

/// How many combinations the schema bounds of some key columns allow.
template <class... C>
constexpr size_t groupCount(const C&... keys) {
  return (size_t{1} * ... * (size_t{keys.max} - keys.min + 1));
}

/// Builds the body of `for each row of Table: ...`, accumulating into a State.
template <class Table, class State>
class Scan {
public:
  explicit Scan(ir::Function* fn) : fn_(fn) {}

  template <class L, class T>
  Val<L> operator[](const Column<Table, L, T>& c) const {
    if constexpr (std::same_as<T, ShortString>)
      return {fn_, {fn_->load(c.index, 8, {0, ~0ull}, 0), fn_->load(c.index, 8, {0, ~0ull}, 8)}};
    else
      return {fn_, fn_->load(c.index, sizeof(T), {c.min, c.max})};
  }

  /// Rows that fail any predicate skip the rest of the pipeline.
  template <std::same_as<Pred>... P>
  void filter(P... predicates) const {
    std::array<ir::ValueId, 2 * sizeof...(P)> all;
    auto out = all.begin();
    ((out = std::ranges::copy(predicates.ids(), out).out), ...);
    fn_->filter({all.begin(), out});
  }

  /// Adds an entry for the current row. Its other fields start as zero.
  template <class Entry>
  Place<Entry> insert(HashTable<Entry> State::*table, Val<typename Entry::Key> key) const {
    const Place<Entry> entry(fn_, fn_->insert(offsetOf(table), sizeof(Entry)));
    fn_->store(entry.address(), offsetof(EntryHeader, key), sizeof(EntryHeader::key), key.id());
    return entry;
  }

  /// The entry with this key. Rows without one skip the rest of the pipeline.
  template <class Entry>
  Place<Entry> lookup(HashTable<Entry> State::*table, Val<typename Entry::Key> key) const {
    return {fn_, fn_->lookup(offsetOf(table), key.id())};
  }

  template <class L>
  Ref<L> state(L State::*field) const {
    static_assert(sizeof(L) == sizeof(uint64_t));
    return {fn_, {ir::kState}, offsetOf(field)};
  }

  /// The current row's group. Groups are addressed directly by their keys and lie in key order, the
  /// first key being the most significant. The bounds of the keys prove that the array is large enough.
  template <class Group, size_t N, class First, class... Rest>
  Place<Group> groupBy(std::array<Group, N> State::*groups, Val<First> first, Val<Rest>... rest) const {
    ir::ValueId index = first.id();
    const auto append = [&](ir::ValueId key) {
      const ir::Range r = fn_->range(key);
      const uint64_t width = r.hi - r.lo + 1;
      // index * width + key; the offset of the smallest key is left to `element`
      index = fn_->add(fn_->mul(index, fn_->constant(width)), key);
    };
    (append(rest.id()), ...);
    return {fn_, fn_->element(index, offsetOf(groups), sizeof(Group), N)};
  }

private:
  ir::Function* fn_;
};

/// How a filter is lowered. The plan and the IR do not depend on it.
enum class Strategy : uint8_t {
  ShortCircuit, // A: one early exit per predicate
  MergedBranch, // B: evaluate all predicates, then take one branch
  Branchless,   // B': evaluate all predicates, then accumulate zero for rows that fail; B if there are joins
  VectorFilter, // C: precompiled SIMD filters select the rows, generated code processes them
};
inline constexpr std::array kStrategies{Strategy::ShortCircuit, Strategy::MergedBranch, Strategy::Branchless,
                                        Strategy::VectorFilter};
constexpr const char* name(Strategy s) {
  switch (s) {
  case Strategy::ShortCircuit: return "A, short-circuit";
  case Strategy::MergedBranch: return "B, merged branch";
  case Strategy::Branchless: return "B', branchless";
  case Strategy::VectorFilter: return "C, vector filter";
  }
  return "?";
}

/// Generated code, the filters that the runtime applies before calling it, and the hash tables it uses.
struct PipelineCode {
  static constexpr size_t kMaxFilters = 8; // further predicates stay in the generated code
  static constexpr size_t kMaxTables = 4;
  PipelineFn fn = nullptr;
  void* memory = nullptr; // start of the allocation; `fn` may point behind it
  uint32_t filterCount = 0;
  uint32_t tableCount = 0;
  std::array<ColumnFilter, kMaxFilters> filters{};
  std::array<ir::Table, kMaxTables> tables{};
};

/// Runs the pipeline over rows [0, rows). Each worker adds to a state of its own, and these are added to
/// `state` at the end. Reserves the hash tables that the pipeline fills before and builds them after.
Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, void* state, size_t stateBytes,
                   WorkerPool& pool);

class Compiler;

/// Executable code of one pipeline. Must not outlive the Compiler that made it.
template <class Table, class State>
class Pipeline {
public:
  Pipeline(Pipeline&& o) noexcept : owner_(o.owner_), code_(std::exchange(o.code_, {})), maxRows_(o.maxRows_) {}
  Pipeline& operator=(Pipeline&&) = delete;
  inline ~Pipeline();

  /// Runs over the whole table and adds to `state`. Run a pipeline only once per state: the proof that
  /// its sums cannot overflow counts on it.
  Status run(const TableView<Table>& table, State& state, WorkerPool& pool = WorkerPool::serial()) const {
    static_assert(std::is_standard_layout_v<State> && sizeof(State) % sizeof(uint64_t) == 0);
    if (table.rows() > maxRows_) throw std::invalid_argument("table has more rows than the pipeline was compiled for");
    return runPipeline(code_, table.pointers(), table.rows(), &state, sizeof(State), pool);
  }
  const PipelineCode& code() const { return code_; }

private:
  friend class Compiler;
  Pipeline(Compiler* owner, const PipelineCode& code, uint64_t maxRows) : owner_(owner), code_(code), maxRows_(maxRows) {}
  Compiler* owner_;
  PipelineCode code_;
  uint64_t maxRows_;
};

/// Reusable compilation context. All IR lives in one arena that is dropped after each compilation.
class Compiler {
public:
  Compiler();
  ~Compiler();
  Compiler(const Compiler&) = delete;

  /// `plan(Scan<Table, State>)` describes the pipeline.
  template <class Table, class State, class Plan>
  Pipeline<Table, State> compile(uint64_t maxRows, Strategy strategy, Plan&& plan) {
    arena_.release();
    ir::Function fn(&arena_, maxRows);
    plan(Scan<Table, State>(&fn));
    fn.countUses();
    return {this, publish(fn, strategy), maxRows};
  }

  /// Machine code of the last compilation, for disassembly, and the index of its first instruction.
  std::span<const uint32_t> lastCode() const;
  size_t lastEntry() const;
  void release(const PipelineCode& code) noexcept;

private:
  PipelineCode publish(const ir::Function& fn, Strategy strategy);
  struct Backend;
  std::array<std::byte, 8192> buffer_;
  std::pmr::monotonic_buffer_resource arena_{buffer_.data(), buffer_.size()};
  std::unique_ptr<Backend> backend_;
};

template <class Table, class State>
Pipeline<Table, State>::~Pipeline() {
  if (code_.fn) owner_->release(code_);
}

} // namespace umb
