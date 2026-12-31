#pragma once
// Typed code generation API. Mistakes that would generate wrong code are C++ type errors here:
//   Date, Dec<S>        known while generating code; ordinary C++ values
//   Val<Date>, Pred     known only when the generated code runs; not convertible to bool
//   Ref<L>              a field of the runtime state; can only be accumulated into
#include <algorithm>
#include <array>
#include <concepts>
#include <memory>
#include <type_traits>

#include "umb/abi.h"
#include "umb/ir.h"
#include "umb/table.h"
#include "umb/types.h"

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
};
inline constexpr std::array kStrategies{Strategy::ShortCircuit, Strategy::MergedBranch, Strategy::Branchless};
constexpr const char* name(Strategy s) {
  switch (s) {
  case Strategy::ShortCircuit: return "A, short-circuit";
  case Strategy::MergedBranch: return "B, merged branch";
  case Strategy::Branchless: return "B', branchless";
  }
  return "?";
}

class Compiler;

/// Executable code of one pipeline. Must not outlive the Compiler that made it.
template <class Table, class State>
class Pipeline {
public:
  Pipeline(Pipeline&& o) noexcept : owner_(o.owner_), fn_(std::exchange(o.fn_, nullptr)), maxRows_(o.maxRows_) {}
  Pipeline& operator=(Pipeline&&) = delete;
  inline ~Pipeline();

  /// Runs over the whole table, morsel by morsel.
  Status run(const TableView<Table>& table, State& state) const {
    static constexpr uint64_t kMorselRows = 1 << 16;
    if (table.rows() > maxRows_) throw std::invalid_argument("table has more rows than the pipeline was compiled for");
    state = {};
    for (uint64_t begin = 0; begin < table.rows(); begin += kMorselRows) {
      const Morsel morsel{table.pointers(), begin, std::min(begin + kMorselRows, table.rows())};
      if (const Status s = fn_(&morsel, &state); s != Status::Ok) return s;
    }
    return Status::Ok;
  }
  PipelineFn function() const { return fn_; }

private:
  friend class Compiler;
  Pipeline(Compiler* owner, PipelineFn fn, uint64_t maxRows) : owner_(owner), fn_(fn), maxRows_(maxRows) {}
  Compiler* owner_;
  PipelineFn fn_;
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
  PipelineFn publish(const ir::Function& fn, Strategy strategy);
  struct Backend;
  std::array<std::byte, 8192> buffer_;
  std::pmr::monotonic_buffer_resource arena_{buffer_.data(), buffer_.size()};
  std::unique_ptr<Backend> backend_;
};

template <class Table, class State>
Pipeline<Table, State>::~Pipeline() {
  if (fn_) owner_->release(fn_);
}

} // namespace umb
