#pragma once
// Typed code generation API. Mistakes that would generate wrong code are C++ type errors here:
//   Date, Dec<S>        known while generating code; ordinary C++ values
//   Val<Date>, Pred     known only when the generated code runs; not convertible to bool
//   Ref<L>              an aggregate in runtime memory; can only be accumulated into
//   Place<T>            a T in runtime memory, chosen by the current row, such as its group
#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <functional>
#include <limits>
#include <memory>
#include <type_traits>

#include "umb/abi.h"
#include "umb/dense_table.h"
#include "umb/few.h"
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
  friend Pred operator!=(Val a, L b) { return a.compare(ir::Relation::NotEqual, a.fn_->constant(b.raw)); }
  friend Pred operator<(Val a, L b) { return b.raw == 0 ? a.never() : a.in(0, b.raw - 1); }
  friend Pred operator>(Val a, L b) { return b.raw == ~0ull ? a.never() : a.in(b.raw + 1, ~0ull); }
  /// SQL BETWEEN: both ends included.
  friend Pred between(Val a, L lo, L hi) { return a.in(lo.raw, hi.raw); }
  friend Pred operator<(Val a, Val b) { return a.compare(ir::Relation::Less, b.id_); }
  friend Pred operator<=(Val a, Val b) { return a.compare(ir::Relation::LessEqual, b.id_); }
  friend Pred operator==(Val a, Val b) { return a.compare(ir::Relation::Equal, b.id_); }
  friend Pred operator!=(Val a, Val b) { return a.compare(ir::Relation::NotEqual, b.id_); }

private:
  Pred compare(ir::Relation relation, ir::ValueId b) const { return Pred(fn_->compare(relation, id_, b)); }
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

template <unsigned A, unsigned B>
Val<Dec<A + B>> operator*(Val<Dec<A>> a, Dec<B> b) {
  return a * Val<Dec<B>>(a.function(), a.function()->constant(b.raw));
}

template <unsigned S>
Val<Dec<S>> operator-(Dec<S> a, Val<Dec<S>> b) {
  return {b.function(), b.function()->sub(b.function()->constant(a.raw), b.id())};
}
template <unsigned S>
Val<Dec<S>> operator+(Dec<S> a, Val<Dec<S>> b) {
  return {b.function(), b.function()->add(b.function()->constant(a.raw), b.id())};
}

template <unsigned S>
Val<Dec<S>> operator+(Val<Dec<S>> a, Dec<S> b) {
  return b + a;
}

/// Whether there is a value.
template <class L>
Pred has(Val<Maybe<L>> v) {
  return v > Maybe<L>{};
}
template <class L>
Val<Maybe<L>> just(Val<L> v) {
  return {v.function(), v.function()->add(v.function()->constant(1), v.id())};
}
template <class A, class B>
Val<Pair<A, B>> pair(Val<A> a, Val<B> b) {
  ir::Function* const fn = a.function();
  if (std::max(fn->range(a.id()).hi, fn->range(b.id()).hi) > UINT32_MAX) throw ir::CompileError("value does not fit half a pair");
  return {fn, fn->add(fn->mul(a.id(), fn->constant(uint64_t{1} << 32)), b.id())};
}

/// f(v), looked up in a table that holds the result for every value that `v` can take. There may be at most
/// 4096 of these, and the results have to fit a byte.
template <class R, class L, class F>
Val<R> map(Val<L> v, F&& f) {
  const ir::Range r = v.function()->range(v.id());
  std::array<uint8_t, 4096> table;
  if (r.hi - r.lo >= table.size()) throw ir::CompileError("too many values for a map");
  for (uint64_t raw = r.lo; raw <= r.hi; ++raw) {
    const uint64_t result = R(f(fromRaw<L>(raw))).raw;
    if (result > UINT8_MAX) throw ir::CompileError("result does not fit the map");
    table[raw - r.lo] = static_cast<uint8_t>(result);
  }
  return {v.function(), v.function()->map(v.id(), std::span(table).first(r.hi - r.lo + 1))};
}
/// Whether f(v) holds, for the same kind of values.
template <class L, class F>
Pred where(Val<L> v, F&& f) {
  const ir::Range r = v.function()->range(v.id());
  if (r.hi - r.lo >= 4096) throw ir::CompileError("too many values to try");
  const auto holds = [&](uint64_t raw) { return static_cast<bool>(f(fromRaw<L>(raw))); };
  // Often these are neighbors, such as all types that begin with PROMO. Then a comparison is enough.
  uint64_t first = r.lo;
  while (first <= r.hi && !holds(first)) ++first;
  uint64_t last = first;
  while (last < r.hi && holds(last + 1)) ++last;
  for (uint64_t raw = last + 1; raw <= r.hi; ++raw)
    if (holds(raw)) return map<Flag>(v, [&](L value) { return Flag{static_cast<bool>(f(value))}; }) == Flag{1};
  return Pred(first > r.hi ? v.function()->constant(0) : v.function()->inRange(v.id(), {first, last}));
}
template <const auto& kNames>
Pred like(Val<Enum<kNames>> v, std::string_view pattern) {
  return where(v, [p = LikePattern(pattern)](Enum<kNames> e) { return p.matches(e.view()); });
}
template <const auto& kNames>
Pred notLike(Val<Enum<kNames>> v, std::string_view pattern) {
  return where(v, [p = LikePattern(pattern)](Enum<kNames> e) { return !p.matches(e.view()); });
}
/// The year of a date.
inline Val<Year> year(Val<Date> v) {
  static constexpr auto kYears = [] { // made by the C++ compiler, because it takes longer than compiling a query
    std::array<uint8_t, 4096> years{};
    size_t day = 0;
    for (uint64_t year = 0; year <= Year::kMax; ++year)
      for (const size_t end = year < Year::kMax ? date(static_cast<int>(1993 + year), 1, 1).raw : years.size(); day < end; ++day)
        years[day] = static_cast<uint8_t>(year);
    return years;
  }();
  return map<Year>(v, [](Date d) { return Year{kYears[d.raw]}; });
}

template <class L>
class Ref {
public:
  Ref(ir::Function* fn, ir::ValueId target, uint32_t offset, const Aggregation& kind = kAddition)
      : fn_(fn), target_(target), offset_(offset), kind_(&kind) {}
  void operator+=(Val<L> v) { fn_->sum(target_, offset_, v.id(), *kind_); }
  void operator++()
    requires std::same_as<L, Count>
  {
    fn_->count(target_, offset_, *kind_);
  }

private:
  ir::Function* fn_;
  ir::ValueId target_;
  uint32_t offset_;
  const Aggregation* kind_;
};

/// Writes a field of an entry that keeps an L as an N.
template <class L, class N>
void storeField(ir::Function* fn, ir::ValueId entry, uint32_t offset, Val<L> v) {
  if (fn->range(v.id()).hi > maxRaw<L>) throw ir::CompileError("value may not be valid for the field");
  fn->store(entry, offset, sizeof(N), v.id());
}
/// The field as it is now. A pipeline cannot read a field that it aggregates.
template <class L, class N>
Val<L> loadField(ir::Function* fn, ir::ValueId entry, uint32_t offset) {
  return {fn, fn->field(entry, offset, sizeof(N), {0, std::min<uint64_t>(maxRaw<L>, std::numeric_limits<N>::max())})};
}

/// Offset of a data member in bytes.
template <class T, class F>
uint32_t offsetOf(F T::*field) {
  static_assert(std::is_standard_layout_v<T>);
  static constexpr T probe{};
  return static_cast<uint32_t>(reinterpret_cast<const char*>(&(probe.*field)) - reinterpret_cast<const char*>(&probe));
}

/// A field of a table entry that keeps a logical value in a narrower type.
template <class L, class T>
struct Stored {
  T raw;
  L value() const { return fromRaw<L>(raw); }
};

template <class T>
class Place {
public:
  Place(ir::Function* fn, ir::ValueId address) : fn_(fn), address_(address) {}
  template <class L, class N>
  void set(Stored<L, N> T::*field, Val<L> v) const {
    storeField<L, N>(fn_, address_, offsetOf(field), v);
  }
  template <class L, class N>
  void set(Stored<L, N> T::*field, L v) const {
    set(field, Val<L>(fn_, fn_->constant(v.raw)));
  }
  template <class L>
    requires(sizeof(L) == sizeof(uint64_t))
  void set(L T::*field, L v) const {
    fn_->store(address_, offsetOf(field), sizeof(L), fn_->constant(v.raw));
  }
  template <class L, class N>
  Val<L> get(Stored<L, N> T::*field) const {
    return loadField<L, N>(fn_, address_, offsetOf(field));
  }
  template <class L>
    requires(sizeof(L) == sizeof(uint64_t))
  Val<L> get(L T::*field) const {
    return loadField<L, uint64_t>(fn_, address_, offsetOf(field));
  }
  template <class N>
  void mark(Stored<Flag, N> T::*field) const {
    set(field, Flag{1});
  }
  template <class N>
  Pred marked(Stored<Flag, N> T::*field) const {
    return get(field) == Flag{1};
  }
  template <class N>
  Pred unmarked(Stored<Flag, N> T::*field) const {
    return get(field) == Flag{0};
  }
  /// Aggregates into an entry that `lookup` or `at` found, together with all other workers.
  template <class L, class N>
  void min(Stored<L, N> T::*field, Val<L> v) const {
    fn_->extreme(ir::Op::Min, address_, offsetOf(field), sizeof(N), v.id());
  }
  template <class L, class N>
  void max(Stored<L, N> T::*field, Val<L> v) const {
    fn_->extreme(ir::Op::Max, address_, offsetOf(field), sizeof(N), v.id());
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

/// An entry whose sums can be added to, but not read.
template <class T>
class Sums {
public:
  explicit Sums(Place<T> place) : place_(place) {}
  template <class L>
  Ref<L> operator[](L T::*field) const { return place_[field]; }

private:
  Place<T> place_;
};

/// How many combinations the schema bounds of some key columns allow.
template <class... C>
constexpr size_t groupCount(const C&... keys) {
  return (size_t{1} * ... * (size_t{keys.max} - keys.min + 1));
}
/// The same for logical types.
template <class... L>
constexpr size_t kGroups = (size_t{1} * ... * (maxRaw<L> + 1));

/// Where a combination of values lies among all of them, the first being the most significant. This is
/// the position of its group in Scan::groupBy, if the smallest value of each type can occur.
template <class... L>
struct Combined {
  static constexpr uint64_t kMax = kGroups<L...> - 1;
  uint64_t raw = 0;
  template <size_t I>
  constexpr auto get() const {
    constexpr std::array<uint64_t, sizeof...(L)> kSizes{(maxRaw<L> + 1)...};
    uint64_t rest = raw;
    for (size_t i = sizeof...(L) - 1; i > I; --i) rest /= kSizes[i];
    return fromRaw<std::tuple_element_t<I, std::tuple<L...>>>(rest % kSizes[I]);
  }
};
template <class First, class... Rest>
Val<Combined<First, Rest...>> combined(Val<First> first, Val<Rest>... rest) {
  ir::Function* const fn = first.function();
  ir::ValueId index = first.id();
  ((index = fn->add(fn->mul(index, fn->constant(maxRaw<Rest> + 1)), rest.id())), ...);
  return {fn, index};
}

/// The rows of a pipeline: what it reads and which rows it drops.
template <class Table>
class TableScan {
public:
  explicit TableScan(ir::Function* fn) : fn_(fn) {}

  template <class L, class T>
    requires(!std::same_as<T, Text>)
  Val<L> operator[](const Column<Table, L, T>& c) const {
    if constexpr (std::same_as<T, ShortString>)
      return {fn_, {fn_->load(c.index, 16, {0, ~0ull}, 0), fn_->load(c.index, 16, {0, ~0ull}, 8)}};
    else
      return {fn_, fn_->load(c.index, sizeof(T), {c.min, c.max})};
  }

  Val<Row> row() const { return {fn_, fn_->rowId()}; }
  /// One character of a string that is known to be long enough.
  Val<Char> character(const Column<Table, Text, Text>& c, uint32_t position) const {
    if (position >= c.minLength) throw ir::CompileError("strings of the column may be shorter");
    return {fn_, fn_->textByte(c.index, position)};
  }

  /// Only rows whose text matches. The runtime applies this first, so a pipeline has to begin with it.
  void like(const Column<Table, Text, Text>& c, std::string_view pattern) const { fn_->filter(TextFilter{c.index, true, LikePattern(pattern)}); }
  void notLike(const Column<Table, Text, Text>& c, std::string_view pattern) const { fn_->filter(TextFilter{c.index, false, LikePattern(pattern)}); }

  /// Rows that fail any predicate skip the rest of the pipeline.
  template <std::same_as<Pred>... P>
  void filter(P... predicates) const {
    std::array<ir::ValueId, 2 * sizeof...(P)> all;
    auto out = all.begin();
    ((out = std::ranges::copy(predicates.ids(), out).out), ...);
    fn_->filter({all.begin(), out});
  }

protected:
  /// Where a combination of keys lies among all that their bounds allow, the first being the most significant.
  /// The offset of the smallest key is left to `element`.
  template <class First, class... Rest>
  ir::ValueId groupIndex(Val<First> first, Val<Rest>... rest) const {
    ir::ValueId index = first.id();
    const auto append = [&](ir::ValueId key) {
      const ir::Range r = fn_->range(key);
      const uint64_t width = r.hi - r.lo + 1;
      index = fn_->add(fn_->mul(index, fn_->constant(width)), key);
    };
    (append(rest.id()), ...);
    return index;
  }

  ir::Function* fn_;
};

/// Builds the body of `for each row of Table: ...`, accumulating into a State, which is a struct. For plans without
/// one see layout_scan.h.
template <class Table, class State>
class Scan : public TableScan<Table> {
  using TableScan<Table>::fn_;

public:
  using TableScan<Table>::TableScan;

  /// Adds an entry for the current row. Its other fields start as zero.
  template <class Entry>
  Place<Entry> insert(HashTable<Entry> State::*table, Val<typename Entry::Key> key) const {
    const Place<Entry> entry(fn_, fn_->insert(offsetOf(table), sizeof(Entry), kKeyBytes<Entry>, Mergeable<Entry>));
    fn_->store(entry.address(), offsetof(EntryHeader, key), kKeyBytes<Entry>, key.id());
    return entry;
  }

  /// The entry with this key. Rows without one skip the rest of the pipeline.
  template <class Entry>
  Place<Entry> lookup(HashTable<Entry> State::*table, Val<typename Entry::Key> key) const {
    return {fn_, fn_->lookup(offsetOf(table), sizeof(Entry), key.id(), kKeyBytes<Entry>)};
  }

  /// The entry of this key. Rows whose key lies beyond the last entry skip the rest of the pipeline.
  template <class Entry>
  Place<Entry> at(DenseTable<Entry> State::*table, Val<typename Entry::Key> key) const {
    return {fn_, fn_->at(offsetOf(table), sizeof(Entry), key.id())};
  }
  template <class Entry>
  Place<Entry> at(DenseTable<Entry> State::*table, typename Entry::Key key) const {
    return {fn_, fn_->at(offsetOf(table), sizeof(Entry), fn_->constant(key.raw))};
  }

  /// The same, but each worker adds to arrays of its own, which are added to the entries at the end. This is
  /// faster if there are many rows for each entry, because workers that add to the same entries wait for each
  /// other's cache lines. With few rows it is slower: the arrays have to be cleared and added up.
  template <class Entry>
  Sums<Entry> own(DenseTable<Entry> State::*table, Val<typename Entry::Key> key) const {
    return Sums<Entry>({fn_, fn_->at(offsetOf(table), sizeof(Entry), key.id(), true)});
  }

  template <class L>
  Ref<L> state(L State::*field) const {
    static_assert(sizeof(L) == sizeof(uint64_t));
    return {fn_, {ir::kFrame}, offsetOf(field)};
  }

  /// The current row's group. Groups are addressed directly by their keys and lie in key order, the
  /// first key being the most significant. The bounds of the keys prove that the array is large enough.
  template <class Group, size_t N, class First, class... Rest>
  Place<Group> groupBy(std::array<Group, N> State::*groups, Val<First> first, Val<Rest>... rest) const {
    return {fn_, fn_->element(this->groupIndex(first, rest...), offsetOf(groups), sizeof(Group), N)};
  }

private:
  template <class Entry>
  static constexpr uint8_t kKeyBytes = sizeof(decltype(Entry::header.key));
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

/// Generated code, the filters that the runtime applies before calling it, and what has to be in its frame.
struct PipelineCode {
  static constexpr size_t kMaxFilters = 8; // further predicates stay in the generated code
  static constexpr size_t kMaxColumns = 256;
  PipelineFn fn = nullptr;
  size_t entry = 0; // the distance of `fn` from the start of the block
  uint32_t filterCount = 0;
  uint32_t frameBytes = 0;
  uint32_t codeBytes = 0;
  uint32_t columnCount = 0; // with those that the runtime makes for the results of text tests, or 0 if there are none
  std::array<uint64_t, kMaxColumns / 64> columns{}; // one bit for each column that the pipeline reads
  std::array<ColumnFilter, kMaxFilters> filters{};
  Few<BoundFilter, 2> bounds; // also filters. There are at most kMaxFilters of both
  Few<Guard, 2> guards;       // no row passes unless all of them hold
  Few<ir::Table, 6> tables;
  Few<ir::OwnSum, 2> ownSums;
  Few<ir::Merge, 8> merges; // neighboring aggregates count as one
  std::vector<TextFilter> texts;
  std::vector<RowMerge> rowMerges; // of the groups that the pipeline makes
};

/// Runs the pipeline over rows [0, rows). `state` owns the tables and the aggregates. Each worker that gets rows
/// has a frame with aggregates of its own, which are merged into the state at the end. Reserves the hash tables that
/// the pipeline fills before and builds them after.
/// `columns` is not used if there are no rows.
Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, std::byte* state, WorkerPool& pool);

/// Where the state of a query begins.
template <class State>
std::byte* memoryOf(State& state) {
  static_assert(std::is_standard_layout_v<State>);
  return reinterpret_cast<std::byte*>(&state);
}

class Compiler;

/// Where machine code lies. It stays as long as some of it is in use.
class CodeMemory {
public:
  virtual ~CodeMemory() = default;
  virtual void release(void* code) noexcept = 0;
};

/// Owns a piece of machine code, or nothing.
class CodeBlock {
public:
  CodeBlock() = default;
  CodeBlock(std::shared_ptr<CodeMemory> owner, void* code) : owner_(std::move(owner)), code_(code) {}
  CodeBlock(CodeBlock&& o) noexcept : owner_(std::move(o.owner_)), code_(std::exchange(o.code_, nullptr)) {}
  CodeBlock& operator=(CodeBlock&& o) noexcept {
    std::swap(owner_, o.owner_), std::swap(code_, o.code_);
    return *this;
  }
  ~CodeBlock() {
    if (code_) owner_->release(code_);
  }
  std::byte* begin() const { return static_cast<std::byte*>(code_); }

private:
  std::shared_ptr<CodeMemory> owner_;
  void* code_ = nullptr;
};

/// Executable code of one pipeline.
class CompiledPipeline {
public:
  CompiledPipeline(CompiledPipeline&&) noexcept = default;
  CompiledPipeline& operator=(CompiledPipeline&&) = delete;

  /// Only for a pipeline from a Compiler::Batch: its code lies in this block, which has to outlive it.
  void place(const CodeBlock& block) { code_.fn = reinterpret_cast<PipelineFn>(block.begin() + code_.entry); }

  /// Runs over all rows of the table and adds to the state at `state`. Several pipelines may add to the same fields. If
  /// sums in the entries of a table could then exceed 64 bits without a check, this throws; see Compiler::compile.
  Status run(const void* const* columns, uint64_t rows, std::byte* state, WorkerPool& pool) const {
    if (!code_.fn) throw std::logic_error("the pipeline has not been published");
    for (size_t word = 0; rows && word < code_.columns.size(); ++word)
      for (uint64_t left = code_.columns[word]; left; left &= left - 1)
        if (!columns[word * 64 + static_cast<size_t>(std::countr_zero(left))]) throw std::logic_error("a column that the pipeline reads is not loaded");
    if (rows > maxRows_) throw std::invalid_argument("table has more rows than the pipeline was compiled for");
    return runPipeline(code_, columns, rows, state, pool);
  }
  const PipelineCode& code() const { return code_; }
  uint64_t maxRows() const { return maxRows_; }

private:
  friend class Compiler;
  inline CompiledPipeline(Compiler* owner, const ir::Function& fn, Strategy strategy);
  CodeBlock block_; // none in a batch
  PipelineCode code_;
  uint64_t maxRows_;
};

/// The same with the C++ types of the table and the state.
template <class Table, class State>
class Pipeline : public CompiledPipeline {
public:
  explicit Pipeline(CompiledPipeline&& p) : CompiledPipeline(std::move(p)) {}
  Status run(const TableView<Table>& table, State& state, WorkerPool& pool = WorkerPool::serial()) const {
    static_assert(columnCount<Table> <= PipelineCode::kMaxColumns);
    return CompiledPipeline::run(table.pointers(), table.rows(), memoryOf(state), pool);
  }
};

/// Reusable compilation context. All IR lives in one arena that is dropped after each compilation.
class Compiler {
public:
  Compiler();
  ~Compiler();
  Compiler(const Compiler&) = delete;

  /// `plan(Scan<Table, State>)` describes the pipeline. `bounds` tells how large sums can be after the pipelines
  /// that run before it, and takes note of this one. Without it, tables are taken to hold no sums yet.
  /// Further arguments go to the Scan.
  template <class Table, class State, class Plan, class... Args>
  Pipeline<Table, State> compile(uint64_t maxRows, Strategy strategy, Plan&& plan, ir::SumBounds* bounds = nullptr, const Args&... args) {
    return Pipeline<Table, State>(build(Table::kName, maxRows, strategy, bounds, [&](ir::Function& fn) { plan(Scan<Table, State>(&fn, args...)); }));
  }
  /// The same for a pipeline over a table with any name, whose IR is made by build(ir::Function&).
  template <class Build>
  CompiledPipeline build(const char* table, uint64_t maxRows, Strategy strategy, ir::SumBounds* bounds, Build&& build,
                         uint32_t headBytes = ir::Function::kHeadBytes) {
    arena_.release();
    ir::Function fn(&arena_, maxRows, headBytes);
    build(fn);
    fn.boundSums(bounds ? *bounds : ir::SumBounds{});
    fn.countUses();
    CompiledPipeline pipeline(this, fn, strategy);
    if (bounds) bounds->add(fn.tables());
    if (onCompile) onCompile(table, fn);
    return pipeline;
  }

  /// As long as there is one, compiled pipelines cannot run yet: they get their code all at once, which takes hardly
  /// longer than for a single one.
  class Batch {
  public:
    explicit Batch(Compiler& compiler) : compiler_(compiler) { compiler_.batch_.clear(), compiler_.batching_ = true; }
    ~Batch() { compiler_.batching_ = false; }
    Batch(const Batch&) = delete;
    /// For CompiledPipeline::place.
    CodeBlock publish() const { return compiler_.publishBatch(); }

  private:
    Compiler& compiler_;
  };

  /// Called after each compilation with the name of the scanned table, for looking at the code.
  std::function<void(const char* table, const ir::Function& fn)> onCompile;

  /// Machine code of the last compilation, for disassembly, and the index of its first instruction.
  std::span<const uint32_t> lastCode() const;
  size_t lastEntry() const;

private:
  friend class CompiledPipeline;
  /// Makes the code and publishes it in `block`, or adds it to the batch.
  PipelineCode generate(const ir::Function& fn, Strategy strategy, CodeBlock& block);
  CodeBlock publishBatch();
  struct Backend;
  std::array<std::byte, 8192> buffer_;
  std::pmr::monotonic_buffer_resource arena_{buffer_.data(), buffer_.size()};
  std::unique_ptr<Backend> backend_;
  bool batching_ = false;
  std::vector<std::byte> batch_; // the code so far
};

CompiledPipeline::CompiledPipeline(Compiler* owner, const ir::Function& fn, Strategy strategy)
    : code_(owner->generate(fn, strategy, block_)), maxRows_(fn.maxRows()) {}

} // namespace umb
