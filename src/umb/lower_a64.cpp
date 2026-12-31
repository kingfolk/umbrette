// Lowers the pipeline IR to one fused AArch64 loop. The strategies differ in how a Filter is lowered.
//
// Register plan. Generated code is a leaf function and touches caller-saved registers only.
//   x0       morsel, then scratch once its fields are loaded
//   x1       state
//   x2, x3   current row, end row; positions in the selection vector if there is one
//   x4-x11   column base addresses, accumulators and the selection vector, fixed for the whole loop
//   x12-x17  temporaries, each freed at the last use of its value
// x18 belongs to the platform on macOS.
#include <asmjit/a64.h>
#include <asmjit/core.h>

#include <algorithm>
#include <bit>
#include <format>
#include <iterator>
#include <optional>

#include "umb/codegen.h"

#if !defined(__aarch64__)
#error "umbrette generates AArch64 code only"
#endif

namespace umb {

namespace a64 = asmjit::a64;
using a64::CondCode;
using a64::Gp;
using ir::CompileError;
using ir::Inst;
using ir::Op;
using ir::Range;
using ir::ValueId;

namespace {

/// Remembers the first encoding error, so that emission needs no check per instruction.
class FirstError : public asmjit::ErrorHandler {
public:
  void handle_error(asmjit::Error, const char* message, asmjit::BaseEmitter*) override {
    if (message_.empty()) message_ = message;
  }
  void rethrow() const {
    if (!message_.empty()) throw CompileError("asmjit: " + message_);
  }
  void clear() { message_.clear(); }

private:
  std::string message_;
};

class Lowering {
public:
  Lowering(const ir::Function& fn, Strategy strategy, a64::Assembler& a, std::pmr::memory_resource* arena)
      : fn_(fn), strategy_(strategy), a_(a), slots_(fn.insts().size(), Slot{}, arena), filters_(arena) {
    for (uint32_t i = 0; i < slots_.size(); ++i) slots_[i].usesLeft = fn.insts()[i].uses;
  }

  void run() {
    const auto insts = fn_.insts();
    const auto isAccumulator = [](const Inst& i) { return i.op == Op::Sum || i.op == Op::Count; };
    const asmjit::Label loop = a_.new_label(), done = a_.new_label();
    if (std::ranges::any_of(insts, isAccumulator)) {
      if (strategy_ == Strategy::VectorFilter) pushDownFilter();
      const bool selects = !filters_.empty();
      Gp selection, base;
      if (selects) {
        selection = x(nextFixed());
        base = x(allocTemp());
        a_.ldp(selection, base, a64::ptr(morsel_, offsetof(Morsel, selection)));
      }
      a_.ldp(cursor_, end_, a64::ptr(morsel_, offsetof(Morsel, begin)));
      a_.ldr(morsel_, a64::ptr(morsel_, offsetof(Morsel, columns)));
      for (uint32_t i = 0; i < insts.size(); ++i) {
        if (insts[i].op == Op::Load && slots_[i].usesLeft) {
          slots_[i].fixed = nextFixed();
          const Gp column = x(slots_[i].fixed);
          a_.ldr(column, a64::ptr(morsel_, static_cast<int32_t>(insts[i].a * sizeof(void*))));
          if (selects) a_.add(column, column, base, a64::lsl(std::countr_zero(insts[i].bytes)));
        } else if (isAccumulator(insts[i])) {
          slots_[i].fixed = nextFixed();
          a_.mov(x(slots_[i].fixed), 0);
        }
      }
      if (selects) freeTemp(static_cast<uint8_t>(base.id()));
      a_.cmp(cursor_, end_);
      a_.b_hs(done);

      a_.bind(loop);
      if (selects) {
        row_ = x(allocTemp());
        a_.ldrh(row_.w(), a64::ptr(selection, cursor_, a64::lsl(1)));
      }
      for (uint32_t i = 0; i < insts.size(); ++i) emitRoot(i);
      if (mask_ != kNone) freeTemp(std::exchange(mask_, kNone));
      a_.bind(nextRow_);
      a_.add(cursor_, cursor_, 1);
      a_.cmp(cursor_, end_);
      a_.b_lo(loop);

      for (uint32_t i = 0; i < insts.size(); ++i)
        if (isAccumulator(insts[i])) flush(insts[i], x(slots_[i].fixed));
    }
    a_.bind(done);
    a_.mov(a64::w0, static_cast<uint32_t>(Status::Ok));
    a_.ret(a64::x30);
    if (overflowUsed_) {
      a_.bind(overflow_);
      a_.mov(a64::w0, static_cast<uint32_t>(Status::Overflow));
      a_.ret(a64::x30);
    }
  }

  /// Predicates left to the runtime.
  std::span<const ColumnFilter> filters() const { return filters_; }

private:
  static constexpr uint8_t kNone = 0xff;
  struct Slot {
    uint32_t usesLeft = 0;
    uint8_t reg = kNone;   // temporary that holds the value
    uint8_t fixed = kNone; // Load: column base; Sum, Count: accumulator
  };

  static Gp x(uint8_t id) { return a64::x(id); }
  static Gp w(uint8_t id) { return a64::w(id); }
  static bool is32(Range r) { return r.hi <= UINT32_MAX; }

  uint8_t nextFixed() {
    if (nextFixed_ > 11) throw CompileError("pipeline needs more than 8 columns and accumulators");
    return nextFixed_++;
  }
  uint8_t allocTemp() {
    if (!freeTemps_) throw CompileError("expression needs more than 6 temporaries");
    const auto id = static_cast<uint8_t>(std::countr_zero(freeTemps_));
    freeTemps_ &= freeTemps_ - 1;
    return id;
  }
  void freeTemp(uint8_t id) { freeTemps_ |= 1u << id; }

  /// Register of a value, computed at its first use.
  uint8_t get(ValueId v) {
    Slot& s = slots_[v.index];
    if (s.reg != kNone) return s.reg;
    const Inst& i = fn_[v];
    switch (i.op) {
    case Op::Const:
      s.reg = allocTemp();
      a_.mov(x(s.reg), fn_.range(v).lo);
      break;
    case Op::Load:
      s.reg = allocTemp();
      switch (i.bytes) {
      case 1: a_.ldrb(w(s.reg), a64::ptr(x(s.fixed), row_)); break;
      case 2: a_.ldrh(w(s.reg), a64::ptr(x(s.fixed), row_, a64::lsl(1))); break;
      case 4: a_.ldr(w(s.reg), a64::ptr(x(s.fixed), row_, a64::lsl(2))); break;
      default: throw CompileError("unsupported column width");
      }
      break;
    case Op::Mul: {
      const ValueId l{i.a}, r{i.b};
      const uint8_t rl = get(l), rr = get(r);
      const bool narrow = is32(fn_.range(l)) && is32(fn_.range(r));
      done(l);
      done(r);
      s.reg = allocTemp(); // may reuse an operand's register
      if (narrow) a_.umull(x(s.reg), w(rl), w(rr));
      else a_.mul(x(s.reg), x(rl), x(rr));
      break;
    }
    default: throw CompileError("value is not computable");
    }
    return s.reg;
  }

  /// Marks one use of `v` as finished.
  void done(ValueId v) {
    Slot& s = slots_[v.index];
    if (--s.usesLeft == 0) {
      freeTemp(s.reg);
      s.reg = kNone;
    }
  }

  void emitRoot(uint32_t index) {
    const Inst& i = fn_.insts()[index];
    switch (i.op) {
    case Op::Filter:
      if (strategy_ == Strategy::ShortCircuit) {
        for (ValueId p : fn_.operands(i)) a_.b(asmjit::arm::negate_cond(compare(test(p))), nextRow_);
      } else {
        mergeFilter(fn_.operands(i));
      }
      break;
    case Op::Count: {
      const Gp acc = x(slots_[index].fixed);
      if (mask_ == kNone) a_.add(acc, acc, 1);
      else a_.sub(acc, acc, x(mask_)); // the mask of a matching row is -1
      break;
    }
    case Op::Sum: accumulate(i, x(slots_[index].fixed)); break;
    default: break; // values are computed on demand
    }
  }

  /// Moves predicates on plain columns out of the first filter, unless an accumulator comes before it.
  void pushDownFilter() {
    const auto insts = fn_.insts();
    const auto root = std::ranges::find_if(insts, [](const Inst& i) { return i.op >= Op::Filter; });
    if (root->op != Op::Filter) return;
    for (ValueId p : fn_.operands(*root)) {
      const Inst& load = insts[fn_[p].a];
      if (fn_[p].op != Op::InRange || load.op != Op::Load || filters_.size() == PipelineCode::kMaxFilters) continue;
      const Range want = fn_.interval(fn_[p]);
      filters_.push_back({load.a, load.bytes, static_cast<uint32_t>(want.lo), static_cast<uint32_t>(want.hi - want.lo)});
      // Every selected row passes, so later filters need not test it either.
      slots_[fn_[p].a].usesLeft -= std::exchange(slots_[p.index].usesLeft, 0);
    }
  }

  /// A predicate reduced to one unsigned comparison: `reg <= imm` or `reg >= imm`.
  struct Test {
    uint8_t reg;
    bool narrow, atMost;
    uint64_t imm;
    std::optional<ValueId> value; // held by `reg`; if empty, `reg` is a temporary of the test
    CondCode passes() const { return atMost ? CondCode::kLS : CondCode::kHS; }
  };

  /// Computes the operand of a predicate's comparison, to be passed on to `compare` or `compareIf`.
  Test test(ValueId predicate) {
    const Inst& p = fn_[predicate];
    if (p.op != Op::InRange) throw CompileError("filter operand is not a predicate");
    const ValueId v{p.a};
    const Range known = fn_.range(v), want = fn_.interval(p);
    const bool narrow = is32(known);
    --slots_[predicate.index].usesLeft;
    const uint8_t r = get(v);
    if (want.lo == known.lo) return {r, narrow, true, want.hi, v};
    if (want.hi == known.hi) return {r, narrow, false, want.lo, v};
    // lo <= v <= hi  <=>  v - lo <= hi - lo, unsigned
    const uint8_t t = allocTemp();
    withImmediate(want.lo, [&](const auto& lo) {
      if (narrow) a_.sub(w(t), w(r), lo.w);
      else a_.sub(x(t), x(r), lo.x);
    });
    done(v);
    return {t, narrow, true, want.hi - want.lo, std::nullopt};
  }

  void release(const Test& t) {
    if (t.value) done(*t.value);
    else freeTemp(t.reg);
  }

  CondCode compare(const Test& t) {
    withImmediate(t.imm, [&](const auto& i) {
      if (t.narrow) a_.cmp(w(t.reg), i.w);
      else a_.cmp(x(t.reg), i.x);
    });
    release(t);
    return t.passes();
  }

  /// Compares if `condition` holds, else sets the flags so that the test fails.
  CondCode compareIf(CondCode condition, const Test& t) {
    const uint32_t failed = t.atMost ? 0b0010 : 0b0000; // carry set means higher or same
    if (t.imm < 32) {
      if (t.narrow) a_.ccmp(w(t.reg), t.imm, failed, condition);
      else a_.ccmp(x(t.reg), t.imm, failed, condition);
    } else {
      const uint8_t imm = allocTemp();
      a_.mov(x(imm), t.imm);
      if (t.narrow) a_.ccmp(w(t.reg), w(imm), failed, condition);
      else a_.ccmp(x(t.reg), x(imm), failed, condition);
      freeTemp(imm);
    }
    release(t);
    return t.passes();
  }

  /// Evaluates all predicates into the flags. Everything `test` emits leaves the flags alone.
  void mergeFilter(std::span<const ValueId> all) {
    std::pmr::vector<ValueId> predicates(filters_.get_allocator());
    std::ranges::copy_if(all, std::back_inserter(predicates), [&](ValueId p) { return slots_[p.index].usesLeft > 0; });
    if (predicates.empty()) return;
    // The first comparison takes 12-bit immediates and the others 5-bit ones, so start with the largest.
    const auto first = std::ranges::max_element(predicates, {}, [&](ValueId p) { return immediateOf(p); });
    CondCode passes = compare(test(*first));
    for (auto p = predicates.begin(); p != predicates.end(); ++p)
      if (p != first) passes = compareIf(passes, test(*p));

    if (strategy_ != Strategy::Branchless) {
      a_.b(asmjit::arm::negate_cond(passes), nextRow_);
    } else if (mask_ == kNone) {
      mask_ = allocTemp();
      a_.csetm(x(mask_), passes);
    } else {
      a_.csel(x(mask_), x(mask_), a64::xzr, passes);
    }
  }
  uint64_t immediateOf(ValueId predicate) const {
    const Inst& p = fn_[predicate];
    const Range known = fn_.range({p.a}), want = fn_.interval(p);
    return want.lo == known.lo ? want.hi : want.hi == known.hi ? want.lo : want.hi - want.lo;
  }

  void accumulate(const Inst& i, const Gp& acc) {
    const ValueId v{i.a};
    const Inst& value = fn_[v];
    const Slot& s = slots_[i.a];
    if (!i.checked && value.op == Op::Mul && s.reg == kNone && s.usesLeft == 1 && is32(fn_.range({value.a})) &&
        is32(fn_.range({value.b}))) {
      const uint8_t l = get({value.a}), r = get({value.b});
      withMask(l, [&](uint8_t masked) { a_.umaddl(acc, w(masked), w(r), acc); });
      done({value.a});
      done({value.b});
      return;
    }
    withMask(get(v), [&](uint8_t masked) { add(acc, acc, x(masked), i.checked); });
    done(v);
  }

  /// Passes on a register with the value of `r`, or zero if a branchless filter rejected the row.
  template <class F>
  void withMask(uint8_t r, F&& f) {
    if (mask_ == kNone) return f(r);
    const uint8_t t = allocTemp();
    a_.and_(x(t), x(r), x(mask_));
    f(t);
    freeTemp(t);
  }

  void flush(const Inst& i, const Gp& acc) {
    const auto field = a64::ptr(state_, static_cast<int32_t>(i.b));
    a_.ldr(morsel_, field);
    add(morsel_, morsel_, acc, i.checked);
    a_.str(morsel_, field);
  }

  void add(const Gp& d, const Gp& l, const Gp& r, bool checked) {
    if (!checked) {
      a_.add(d, l, r);
      return;
    }
    if (!overflowUsed_) overflow_ = a_.new_label();
    overflowUsed_ = true;
    a_.adds(d, l, r);
    a_.b_hs(overflow_); // carry set
  }

  /// Passes `imm` as an instruction operand if it encodes as one, else in a temporary register.
  template <class F>
  void withImmediate(uint64_t imm, F&& f) {
    if (a64::Utils::is_add_sub_imm(imm)) {
      struct { asmjit::Imm w, x; } operand{imm, imm};
      f(operand);
      return;
    }
    const uint8_t t = allocTemp();
    a_.mov(x(t), imm);
    struct { Gp w, x; } operand{w(t), x(t)};
    f(operand);
    freeTemp(t);
  }

  const ir::Function& fn_;
  const Strategy strategy_;
  a64::Assembler& a_;
  std::pmr::vector<Slot> slots_;
  std::pmr::vector<ColumnFilter> filters_;
  const Gp morsel_ = a64::x0, state_ = a64::x1, cursor_ = a64::x2, end_ = a64::x3;
  Gp row_ = cursor_; // VectorFilter: a temporary with the selected row
  const asmjit::Label nextRow_ = a_.new_label();
  asmjit::Label overflow_;
  bool overflowUsed_ = false;
  uint8_t mask_ = kNone; // Branchless: all ones if the current row passed the filters, else zero
  uint8_t nextFixed_ = 4;
  uint32_t freeTemps_ = 0b111111u << 12; // x12-x17
};

} // namespace

struct Compiler::Backend {
  asmjit::JitRuntime runtime;
  asmjit::CodeHolder code;
  FirstError errors;
  a64::Assembler assembler;
};

Compiler::Compiler() : backend_(std::make_unique<Backend>()) {
  Backend& b = *backend_;
  b.code.init(b.runtime.environment(), b.runtime.cpu_features());
  b.code.set_error_handler(&b.errors);
  b.code.attach(&b.assembler);
}

Compiler::~Compiler() = default;

PipelineCode Compiler::publish(const ir::Function& fn, Strategy strategy) {
  Backend& b = *backend_;
  b.errors.clear();
  b.code.reinit(); // keeps buffers and the attached assembler
  Lowering lowering(fn, strategy, b.assembler, &arena_);
  lowering.run();
  b.errors.rethrow();
  PipelineCode result;
  result.filterCount = static_cast<uint32_t>(lowering.filters().size());
  std::ranges::copy(lowering.filters(), result.filters.begin());
  // Copies the code into MAP_JIT memory, toggling write permission and flushing the instruction cache.
  if (const auto err = b.runtime.add(&result.fn, &b.code); err != asmjit::Error::kOk)
    throw CompileError(std::format("asmjit: cannot publish code, error {}", static_cast<unsigned>(err)));
  return result;
}

void Compiler::release(PipelineFn fn) noexcept { backend_->runtime.release(fn); }

std::span<const uint32_t> Compiler::lastCode() const {
  const auto& text = backend_->code.text_section()->buffer();
  return {reinterpret_cast<const uint32_t*>(text.data()), text.size() / sizeof(uint32_t)};
}

} // namespace umb
