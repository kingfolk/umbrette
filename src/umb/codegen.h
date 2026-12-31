#pragma once
// Typed code generation API. Mistakes that would generate wrong code are C++ type errors here:
//   Date, Dec<S>        known while generating code; ordinary C++ values
//   Val<Date>, Pred     known only when the generated code runs; not convertible to bool
//   Ref<L>              a field of the runtime state; can only be accumulated into
#include <array>
#include <concepts>
#include <memory>
#include <type_traits>

#include "umb/abi.h"
#include "umb/ir.h"
#include "umb/table.h"
#include "umb/types.h"
#include "umb/vector_filter.h"

namespace umb {

/// Outcome of a runtime comparison. Its only use is Scan::filter.
class Pred {
public:
  explicit Pred(ir::ValueId id) : id_(id) {}
  ir::ValueId id() const { return id_; }

private:
  ir::ValueId id_;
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

template <unsigned A, unsigned B>
Val<Dec<A + B>> operator*(Val<Dec<A>> a, Val<Dec<B>> b) {
  return {a.function(), a.function()->mul(a.id(), b.id())};
}

template <class L>
class Ref {
public:
  Ref(ir::Function* fn, uint32_t offset) : fn_(fn), offset_(offset) {}
  void operator+=(Val<L> v) { fn_->sum(offset_, v.id()); }
  void operator++()
    requires std::same_as<L, Count>
  {
    fn_->count(offset_);
  }

private:
  ir::Function* fn_;
  uint32_t offset_;
};

/// Builds the body of `for each row of Table: ...`, accumulating into a State.
template <class Table, class State>
class Scan {
public:
  explicit Scan(ir::Function* fn) : fn_(fn) {}

  template <class L, class T>
  Val<L> operator[](const Column<Table, L, T>& c) const {
    return {fn_, fn_->load(c.index, sizeof(T), {c.min, c.max})};
  }

  /// Rows that fail any predicate skip the rest of the pipeline.
  template <std::same_as<Pred>... P>
  void filter(P... predicates) const {
    fn_->filter(std::array{predicates.id()...});
  }

  template <class L>
  Ref<L> state(L State::*field) const {
    static_assert(std::is_standard_layout_v<State> && sizeof(L) == sizeof(uint64_t));
    static constexpr State probe{};
    const auto offset = reinterpret_cast<const char*>(&(probe.*field)) - reinterpret_cast<const char*>(&probe);
    return {fn_, static_cast<uint32_t>(offset)};
  }

private:
  ir::Function* fn_;
};

/// How a filter is lowered. The plan and the IR do not depend on it.
enum class Strategy : uint8_t {
  ShortCircuit, // A: one early exit per predicate
  MergedBranch, // B: evaluate all predicates, then take one branch
  Branchless,   // B': evaluate all predicates, then accumulate zero for rows that fail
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

/// Generated code and the filters that the runtime applies before calling it.
struct PipelineCode {
  static constexpr size_t kMaxFilters = 8; // further predicates stay in the generated code
  PipelineFn fn = nullptr;
  uint32_t filterCount = 0;
  std::array<ColumnFilter, kMaxFilters> filters{};
};

/// Runs the pipeline over rows [0, rows), one morsel or selection vector at a time.
Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, void* state) noexcept;

class Compiler;

/// Executable code of one pipeline. Must not outlive the Compiler that made it.
template <class Table, class State>
class Pipeline {
public:
  Pipeline(Pipeline&& o) noexcept : owner_(o.owner_), code_(std::exchange(o.code_, {})), maxRows_(o.maxRows_) {}
  Pipeline& operator=(Pipeline&&) = delete;
  inline ~Pipeline();

  /// Runs over the whole table.
  Status run(const TableView<Table>& table, State& state) const {
    if (table.rows() > maxRows_) throw std::invalid_argument("table has more rows than the pipeline was compiled for");
    state = {};
    return runPipeline(code_, table.pointers(), table.rows(), &state);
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

  /// Machine code of the last compilation, for disassembly.
  std::span<const uint32_t> lastCode() const;
  void release(PipelineFn fn) noexcept;

private:
  PipelineCode publish(const ir::Function& fn, Strategy strategy);
  struct Backend;
  std::array<std::byte, 8192> buffer_;
  std::pmr::monotonic_buffer_resource arena_{buffer_.data(), buffer_.size()};
  std::unique_ptr<Backend> backend_;
};

template <class Table, class State>
Pipeline<Table, State>::~Pipeline() {
  if (code_.fn) owner_->release(code_.fn);
}

} // namespace umb
